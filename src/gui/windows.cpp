#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "windows.hpp"
#include "media.hpp"
#include "../native/hyprland/protocol.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <cmath>
#include <json-c/json.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {

constexpr char window_type[] = "hyprworks.hyprland.windows";
constexpr char capture_type[] = "hyprworks.capture";
constexpr std::size_t max_reply = 4 * 1024 * 1024, max_windows = 4096;
constexpr std::size_t capture_limit = 128 * 1024 * 1024;
constexpr std::string_view request = "[[BATCH]]j/clients;j/activewindow";
using Clock = std::chrono::steady_clock;

void invalidate(WindowCatalog& catalog) {
    ++catalog.invalidation;
    if (!catalog.refresh_at) catalog.refresh_at = Clock::now() + std::chrono::milliseconds(16);
}

bool read_events(WindowCatalog& catalog, short events) {
    if (catalog.event_connecting) {
        if (!events) return false;
        const auto result = native::protocol::finish_connect(catalog.events);
        if (!result) throw std::runtime_error(result.error().message);
        catalog.event_connecting = false;
    }
    std::array<char, 4096> buffer;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const auto count = recv(catalog.events, buffer.data(), buffer.size(), 0);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && errno == EAGAIN && !(events & (POLLHUP | POLLERR | POLLNVAL)))
            return catalog.event_line.empty();
        if (count <= 0) throw std::runtime_error("window event stream disconnected");
        std::string_view remaining(buffer.data(), static_cast<std::size_t>(count));
        while (!remaining.empty()) {
            const auto newline = remaining.find('\n');
            const auto part = remaining.substr(0, newline);
            if (part.size() > 4096 - catalog.event_line.size()) throw std::runtime_error("window event exceeds 4096 bytes");
            catalog.event_line.append(part);
            if (newline == remaining.npos) break;
            const std::string_view line = catalog.event_line;
            const auto name = line.substr(0, line.find(">>"));
            constexpr std::array names{"movewindowv2", "openwindow", "closewindow", "activewindowv2",
                "windowtitlev2", "changefloatingmode", "pin", "fullscreen"};
            if (native::protocol::invalidates_workspaces(line) || std::ranges::find(names, name) != names.end())
                invalidate(catalog);
            if (line.starts_with("custom>>") && line.substr(8) == catalog.marker) {
                catalog.subscribed = true; catalog.subscription_deadline.reset();
            }
            catalog.event_line.clear();
            remaining.remove_prefix(newline + 1);
        }
    }
    return false;
}

void close_query(WindowCatalog& catalog) {
    if (catalog.fd >= 0) close(std::exchange(catalog.fd, -1));
    catalog.query = WindowCatalog::Query::idle;
    catalog.reply.clear();
}

void capture_error(Capture& capture, const char* message, bool unavailable = false);

void fail(WindowCatalog& catalog, std::string message) {
    for (auto* capture : catalog.gui->captures) if (capture && capture->catalog == &catalog) {
        capture_error(*capture, "window catalog disconnected", true);
        capture->catalog = nullptr;
    }
    close_windows(catalog);
    catalog.phase = WindowCatalog::Phase::failed;
    catalog.closed = false;
    catalog.error = std::move(message);
    catalog.change_pending = catalog.status_pending = true;
}

void release_buffer(Capture& capture) {
    if (capture.buffer) wl_buffer_destroy(std::exchange(capture.buffer, nullptr));
    if (capture.bytes) munmap(std::exchange(capture.pixels, nullptr), capture.bytes);
    capture.gui->capture_bytes -= capture.bytes;
    capture.bytes = 0;
}

void stop_capture(Capture& capture) {
    if (capture.frame) ext_image_copy_capture_frame_v1_destroy(std::exchange(capture.frame, nullptr));
    if (capture.session) ext_image_copy_capture_session_v1_destroy(std::exchange(capture.session, nullptr));
    release_buffer(capture);
    capture.next_frame.reset(); capture.deadline.reset();
    capture.ready = false; capture.error = nullptr;
}

void capture_error(Capture& capture, const char* message, bool unavailable) {
    if (!capture.session) return;
    stop_capture(capture);
    capture.workspace = nullptr;
    capture.error = message; capture.unavailable = unavailable;
}

const ext_foreign_toplevel_handle_v1_listener target_listener{
    .closed = [](void* data, auto* native) {
        auto& target = *static_cast<CaptureTarget*>(data);
        auto& catalog = *target.catalog;
        for (auto& capture : catalog.gui->captures)
            if (capture && capture->catalog == &catalog && capture->capture_id == target.id)
                capture_error(*capture, "window is no longer mapped", true);
        ext_foreign_toplevel_handle_v1_destroy(native);
        std::erase_if(catalog.targets, [data](const auto& entry) { return entry.get() == data; });
        invalidate(catalog);
    },
    .done = [](void* data, auto*) { invalidate(*static_cast<CaptureTarget*>(data)->catalog); },
    .title = [](void*, auto*, const char*) {},
    .app_id = [](void*, auto*, const char*) {},
    .identifier = [](void* data, auto*, const char* id) {
        auto& target = *static_cast<CaptureTarget*>(data);
        try {
            if (std::strlen(id) > 256) throw std::runtime_error("capture identity exceeds limit");
            target.id = id;
        } catch (...) { target.catalog->protocol_error = "cannot retain capture identity"; }
    },
};

const ext_foreign_toplevel_list_v1_listener target_list_listener{
    .toplevel = [](void* data, auto*, auto* native) {
        auto& catalog = *static_cast<WindowCatalog*>(data);
        try {
            if (catalog.targets.size() == max_windows) throw std::runtime_error("capture target limit exceeded");
            auto target = std::make_unique<CaptureTarget>();
            target->catalog = &catalog; target->native = native;
            ext_foreign_toplevel_handle_v1_add_listener(native, &target_listener, target.get());
            catalog.targets.push_back(std::move(target));
        } catch (...) {
            ext_foreign_toplevel_handle_v1_destroy(native);
            catalog.protocol_error = "cannot retain capture target";
        }
    },
    .finished = [](void* data, auto*) {
        auto& catalog = *static_cast<WindowCatalog*>(data);
        catalog.protocol_error = "capture target subscription ended";
    },
};

const ext_image_copy_capture_session_v1_listener capture_session_listener{
    .buffer_size = [](void* data, auto*, std::uint32_t width, std::uint32_t height) {
        auto& capture = *static_cast<Capture*>(data);
        if (std::exchange(capture.constraints, false)) capture.format = UINT32_MAX;
        if (capture.width != width || capture.height != height) capture.constraint_failures = 0;
        capture.width = width; capture.height = height;
    },
    .shm_format = [](void* data, auto*, std::uint32_t format) {
        auto& capture = *static_cast<Capture*>(data);
        if (std::exchange(capture.constraints, false)) capture.format = UINT32_MAX;
        if (format == WL_SHM_FORMAT_ARGB8888 || (format == WL_SHM_FORMAT_XRGB8888 && capture.format == UINT32_MAX))
            capture.format = format;
    },
    .dmabuf_device = [](void* data, auto*, wl_array*) {
        auto& capture = *static_cast<Capture*>(data);
        if (std::exchange(capture.constraints, false)) capture.format = UINT32_MAX;
    },
    .dmabuf_format = [](void* data, auto*, std::uint32_t, wl_array*) {
        auto& capture = *static_cast<Capture*>(data);
        if (std::exchange(capture.constraints, false)) capture.format = UINT32_MAX;
    },
    .done = [](void* data, auto*) {
        auto& capture = *static_cast<Capture*>(data);
        if (!capture.width || !capture.height || capture.width > 8192 || capture.height > 8192 ||
            static_cast<std::uint64_t>(capture.width) * capture.height * 4 > 64 * 1024 * 1024) {
            capture_error(capture, "capture buffer exceeds 64 MiB");
            return;
        }
        if (capture.format == UINT32_MAX) {
            capture_error(capture, "capture requires ARGB8888 or XRGB8888 shared memory", true);
            return;
        }
        capture.constraints = true;
        if (!capture.frame && !capture.ready && !capture.next_frame) capture.next_frame = Clock::now();
    },
    .stopped = [](void* data, auto*) { capture_error(*static_cast<Capture*>(data), "capture unavailable", true); },
};

const ext_image_copy_capture_frame_v1_listener capture_frame_listener{
    .transform = [](void* data, auto*, std::uint32_t transform) {
        auto& capture = *static_cast<Capture*>(data);
        if (transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) capture_error(capture, "unsupported capture transform");
        else capture.transform = transform;
    },
    .damage = [](void*, auto*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
    .presentation_time = [](void*, auto*, std::uint32_t, std::uint32_t, std::uint32_t) {},
    .ready = [](void* data, auto* frame) {
        auto& capture = *static_cast<Capture*>(data);
        ext_image_copy_capture_frame_v1_destroy(frame); capture.frame = nullptr;
        capture.ready = true; capture.constraint_failures = 0;
    },
    .failed = [](void* data, auto* frame, std::uint32_t reason) {
        auto& capture = *static_cast<Capture*>(data);
        ext_image_copy_capture_frame_v1_destroy(frame); capture.frame = nullptr;
        if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS && ++capture.constraint_failures <= 3)
            capture.next_frame = Clock::now() + capture.interval;
        else capture_error(capture, "frame capture failed", reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
    },
};

const ext_workspace_handle_v1_listener workspace_listener{
    .id = [](void*, auto*, const char*) {},
    .name = [](void* data, auto*, const char* name) {
        auto& target = *static_cast<WorkspaceCaptureTarget*>(data);
        target.gui->capture_workspaces_ready = false;
        protocol(*target.gui, [&] {
            if (std::strlen(name) > 4096) throw std::runtime_error("workspace name exceeds limit");
            target.name = name;
        });
    },
    .coordinates = [](void*, auto*, wl_array*) {},
    .state = [](void* data, auto*, std::uint32_t state) {
        auto& target = *static_cast<WorkspaceCaptureTarget*>(data);
        target.gui->capture_workspaces_ready = false;
        target.hidden = state & EXT_WORKSPACE_HANDLE_V1_STATE_HIDDEN;
    },
    .capabilities = [](void*, auto*, std::uint32_t) {},
    .removed = [](void* data, auto* native) {
        auto& gui = *static_cast<WorkspaceCaptureTarget*>(data)->gui;
        gui.capture_workspaces_ready = false;
        for (auto& capture : gui.captures)
            if (capture && capture->workspace == native) capture_error(*capture, "workspace removed", true);
        ext_workspace_handle_v1_destroy(native);
        std::erase_if(gui.capture_targets, [data](const auto& target) { return target.get() == data; });
    },
};

const ext_workspace_group_handle_v1_listener workspace_group_listener{
    .capabilities = [](void*, auto*, std::uint32_t) {},
    .output_enter = [](void* data, auto*, wl_output* output) {
        auto& group = *static_cast<WorkspaceCaptureGroup*>(data);
        group.gui->capture_workspaces_ready = false;
        protocol(*group.gui, [&] {
            if (std::ranges::find(group.outputs, output) != group.outputs.end()) return;
            if (group.outputs.size() == 128) throw std::runtime_error("workspace output limit exceeded");
            group.outputs.push_back(output);
        });
    },
    .output_leave = [](void* data, auto*, wl_output* output) {
        auto& group = *static_cast<WorkspaceCaptureGroup*>(data);
        group.gui->capture_workspaces_ready = false;
        std::erase(group.outputs, output);
    },
    .workspace_enter = [](void* data, auto*, ext_workspace_handle_v1* workspace) {
        auto& group = *static_cast<WorkspaceCaptureGroup*>(data);
        group.gui->capture_workspaces_ready = false;
        static_cast<WorkspaceCaptureTarget*>(ext_workspace_handle_v1_get_user_data(workspace))->group = &group;
    },
    .workspace_leave = [](void* data, auto*, ext_workspace_handle_v1* workspace) {
        auto& gui = *static_cast<WorkspaceCaptureGroup*>(data)->gui;
        gui.capture_workspaces_ready = false;
        static_cast<WorkspaceCaptureTarget*>(ext_workspace_handle_v1_get_user_data(workspace))->group = nullptr;
    },
    .removed = [](void* data, auto* native) {
        auto& gui = *static_cast<WorkspaceCaptureGroup*>(data)->gui;
        gui.capture_workspaces_ready = false;
        ext_workspace_group_handle_v1_destroy(native);
        std::erase_if(gui.capture_groups, [data](const auto& group) { return group.get() == data; });
    },
};

const ext_workspace_manager_v1_listener workspace_manager_listener{
    .workspace_group = [](void* data, auto*, ext_workspace_group_handle_v1* native) {
        auto& gui = *static_cast<Gui*>(data);
        gui.capture_workspaces_ready = false;
        try {
            if (gui.capture_groups.size() == 128) throw std::runtime_error("workspace group limit exceeded");
            auto group = std::make_unique<WorkspaceCaptureGroup>();
            group->gui = &gui; group->native = native;
            ext_workspace_group_handle_v1_add_listener(native, &workspace_group_listener, group.get());
            gui.capture_groups.push_back(std::move(group));
        } catch (...) {
            ext_workspace_group_handle_v1_destroy(native);
            gui.error = "cannot retain workspace capture group";
        }
    },
    .workspace = [](void* data, auto*, ext_workspace_handle_v1* native) {
        auto& gui = *static_cast<Gui*>(data);
        gui.capture_workspaces_ready = false;
        try {
            if (gui.capture_targets.size() == 4096) throw std::runtime_error("workspace target limit exceeded");
            auto target = std::make_unique<WorkspaceCaptureTarget>();
            target->gui = &gui; target->native = native;
            ext_workspace_handle_v1_add_listener(native, &workspace_listener, target.get());
            gui.capture_targets.push_back(std::move(target));
        } catch (...) {
            ext_workspace_handle_v1_destroy(native);
            gui.error = "cannot retain workspace capture target";
        }
    },
    .done = [](void* data, auto*) { static_cast<Gui*>(data)->capture_workspaces_ready = true; },
    .finished = [](void* data, auto* native) {
        auto& gui = *static_cast<Gui*>(data);
        ext_workspace_manager_v1_destroy(native); gui.capture_workspaces = nullptr;
        remove_capture_global(gui, gui.capture_workspaces_name);
    },
};

const wl_registry_listener registry_listener{
    .global = [](void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t) {
        auto& catalog = *static_cast<WindowCatalog*>(data);
        if (!std::strcmp(interface, ext_foreign_toplevel_list_v1_interface.name) && !catalog.capture_list) {
            catalog.capture_list_name = name;
            catalog.capture_list = static_cast<ext_foreign_toplevel_list_v1*>(wl_registry_bind(registry, name, &ext_foreign_toplevel_list_v1_interface, 1));
            if (catalog.capture_list) ext_foreign_toplevel_list_v1_add_listener(catalog.capture_list, &target_list_listener, &catalog);
            return;
        }
        if (!std::strcmp(interface, ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) && !catalog.capture_sources) {
            catalog.capture_sources_name = name;
            catalog.capture_sources = static_cast<ext_foreign_toplevel_image_capture_source_manager_v1*>(
                wl_registry_bind(registry, name, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1));
            return;
        }
    },
    .global_remove = [](void* data, wl_registry*, std::uint32_t name) {
        auto& catalog = *static_cast<WindowCatalog*>(data);
        if (name == catalog.capture_list_name || name == catalog.capture_sources_name)
            catalog.protocol_error = "window protocol removed";
    },
};

void synchronize(WindowCatalog& catalog);
const wl_callback_listener sync_listener{
    .done = [](void* data, wl_callback* callback, std::uint32_t) {
        auto& catalog = *static_cast<WindowCatalog*>(data);
        wl_callback_destroy(callback); catalog.sync = nullptr;
        if (catalog.phase != WindowCatalog::Phase::connecting) return;
        if (!catalog.capture_list) { catalog.protocol_error = "compositor lacks the foreign-toplevel list"; return; }
        if (!catalog.registered) {
            catalog.registered = true;
            synchronize(catalog);
            return;
        }
        catalog.phase = WindowCatalog::Phase::synchronizing;
        catalog.status_pending = true; catalog.deadline.reset();
        catalog.refresh_at = Clock::now();
    },
};

void synchronize(WindowCatalog& catalog) {
    catalog.sync = wl_display_sync(catalog.gui->display);
    if (!catalog.sync) catalog.protocol_error = "cannot synchronize window subscription";
    else wl_callback_add_listener(catalog.sync, &sync_listener, &catalog);
}

void start(WindowCatalog& catalog) {
    close_windows(catalog);
    catalog.closed = false;
    auto target = native::session_from_environment();
    if (!target) { fail(catalog, target.error().message); return; }
    catalog.socket_path = target->directory + "/.socket.sock";
    catalog.identity_prefix = target->directory + ":" + std::to_string(catalog.generation) + ":";
    catalog.phase = WindowCatalog::Phase::connecting;
    catalog.status_pending = true;
    catalog.deadline = Clock::now() + std::chrono::seconds(2);
    catalog.subscription_deadline = catalog.deadline;
    static std::atomic<std::uint64_t> subscription_id{0};
    catalog.marker = "hyprworks-windows:" + std::to_string(getpid()) + ":" + std::to_string(++subscription_id);
    const auto connected = native::protocol::connect_socket(catalog.events, target->directory + "/.socket2.sock");
    if (!connected) { fail(catalog, connected.error().message); return; }
    catalog.event_connecting = !*connected;
    catalog.registry = wl_display_get_registry(catalog.gui->display);
    if (!catalog.registry) { fail(catalog, "cannot create window registry"); return; }
    wl_registry_add_listener(catalog.registry, &registry_listener, &catalog);
    synchronize(catalog);
}

json_object* member(json_object* object, const char* key, json_type type) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(object, key, &value) || !json_object_is_type(value, type))
        throw std::runtime_error(std::string("invalid window field: ") + key);
    return value;
}

std::string text(json_object* object, const char* key) {
    auto* value = member(object, key, json_type_string);
    const std::string_view result(json_object_get_string(value), static_cast<std::size_t>(json_object_get_string_len(value)));
    if (result.size() > 16384 || result.contains('\0')) throw std::runtime_error("invalid window text");
    return std::string(result);
}

std::unique_ptr<json_object, decltype(&json_object_put)> parse(std::string_view input, json_type type) {
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> tokener(json_tokener_new_ex(32), json_tokener_free);
    if (!tokener) throw std::bad_alloc();
    json_tokener_set_flags(tokener.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    std::unique_ptr<json_object, decltype(&json_object_put)> value(
        json_tokener_parse_ex(tokener.get(), input.data(), static_cast<int>(input.size())), json_object_put);
    if (json_tokener_get_error(tokener.get()) != json_tokener_success ||
        json_tokener_get_parse_end(tokener.get()) != input.size() || !json_object_is_type(value.get(), type))
        throw std::runtime_error("invalid window snapshot JSON");
    return value;
}

std::vector<WindowRecord> snapshot(WindowCatalog& catalog) {
    constexpr std::string_view separator = "\n\n\n";
    const auto split = catalog.reply.find(separator);
    if (split == std::string::npos) throw std::runtime_error("missing active-window reply");
    auto clients = parse(std::string_view(catalog.reply).substr(0, split), json_type_array);
    auto active = parse(std::string_view(catalog.reply).substr(split + separator.size()), json_type_object);
    json_object* focused = nullptr;
    const std::string address = json_object_object_get_ex(active.get(), "address", &focused) ? text(active.get(), "address") : "";
    const auto count = json_object_array_length(clients.get());
    if (count > max_windows) throw std::runtime_error("window snapshot exceeds 4096 records");
    std::vector<WindowRecord> records;
    records.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto* object = json_object_array_get_idx(clients.get(), i);
        WindowRecord record;
        record.address = text(object, "address");
        record.capture_id = text(object, "stableId");
        if (!record.address.starts_with("0x") || record.address.size() <= 2 || record.address.size() > 18 ||
            record.address.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string::npos ||
            record.capture_id.empty() || record.capture_id.size() > 16 ||
            record.capture_id.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            throw std::runtime_error("invalid window identity");
        record.id = catalog.identity_prefix + record.capture_id;
        record.app_class = text(object, "class"); record.title = text(object, "title");
        record.mapped = json_object_get_boolean(member(object, "mapped", json_type_boolean));
        record.focused = record.mapped && record.address == address;
        auto* workspace = member(object, "workspace", json_type_object);
        if (!text(workspace, "address").empty()) {
            auto value = native::protocol::parse_workspace_identity(workspace);
            if (!value) throw std::runtime_error(value.error().message);
            record.workspace = std::move(*value);
        }
        record.output = json_object_get_int64(member(object, "monitor", json_type_int));
        if (record.output < -1 || record.output > INT32_MAX) throw std::runtime_error("invalid window output identity");
        auto* size = member(object, "size", json_type_array);
        if (json_object_array_length(size) != 2) throw std::runtime_error("invalid window dimensions");
        int* dimensions[] = {&record.width, &record.height};
        for (std::size_t axis = 0; axis < 2; ++axis) {
            auto* dimension = json_object_array_get_idx(size, axis);
            if (!json_object_is_type(dimension, json_type_int)) throw std::runtime_error("invalid window dimension");
            const auto pixels = json_object_get_int64(dimension);
            if (pixels < 0 || pixels > 1048576) throw std::runtime_error("window dimension out of range");
            *dimensions[axis] = static_cast<int>(pixels);
        }
        records.push_back(std::move(record));
    }
    std::ranges::sort(records, {}, &WindowRecord::id);
    for (std::size_t i = 1; i < records.size(); ++i)
        if (records[i].id == records[i - 1].id) throw std::runtime_error("duplicate window identity");
    return records;
}

WindowCatalog& catalog(lua_State* lua) {
    auto& owner = invocation(lua);
    if (owner.closing || !owner.gui) luaL_error(lua, "window subscription requires a live GUI");
    luaL_checkudata(lua, 1, window_type);
    return *owner.gui->windows;
}

int open(lua_State* lua) {
    auto& owner = invocation(lua);
    if (owner.closing || !owner.gui) return luaL_error(lua, "window subscription requires a live GUI");
    start_windows(*owner.gui);
    auto& value = *owner.gui->windows;
    return retain_handle(lua, value, window_type);
}

int get_snapshot(lua_State* lua) {
    auto& value = catalog(lua);
    if (!value.records) { lua_pushnil(lua); return 1; }
    const auto records = value.records;
    const auto revision = value.revision;
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 2);
        identifier(lua, revision); lua_setfield(lua, -2, "revision");
        lua_createtable(lua, static_cast<int>(records->size()), 0);
        lua_Integer index = 1;
        for (const auto& record : *records) {
            lua_createtable(lua, 0, 11);
            string_field(lua, "id", record.id); string_field(lua, "address", record.address);
            string_field(lua, "capture_id", record.capture_id);
            string_field(lua, "class", record.app_class); string_field(lua, "title", record.title);
            lua_pushinteger(lua, record.width); lua_setfield(lua, -2, "width");
            lua_pushinteger(lua, record.height); lua_setfield(lua, -2, "height");
            lua_pushboolean(lua, record.mapped); lua_setfield(lua, -2, "mapped");
            lua_pushboolean(lua, record.focused); lua_setfield(lua, -2, "focused");
            if (record.workspace) {
                lua_createtable(lua, 0, 4);
                string_field(lua, "address", record.workspace->key.address);
                string_field(lua, "name", record.workspace->name);
                string_field(lua, "type", record.workspace->key.type == native::WorkspaceType::normal ? "normal" : "special");
                if (record.workspace->number) {
                    lua_pushinteger(lua, *record.workspace->number); lua_setfield(lua, -2, "number");
                }
                lua_setfield(lua, -2, "workspace");
            }
            if (record.output >= 0) { lua_pushinteger(lua, record.output); lua_setfield(lua, -2, "output"); }
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "windows"); return 1;
    }, 1);
}

int get_status(lua_State* lua) {
    const auto& value = catalog(lua);
    const auto phase = value.phase;
    const auto error = value.error;
    const bool pending = value.refresh_at.has_value() || value.query != WindowCatalog::Query::idle, ready = bool(value.records);
    return protected_call(lua, [&](lua_State* lua) {
        static const char* phases[] = {"closed", "connecting", "synchronizing", "ready", "failed"};
        lua_createtable(lua, 0, 4); string_field(lua, "phase", phases[static_cast<unsigned>(phase)]);
        lua_pushboolean(lua, pending); lua_setfield(lua, -2, "refresh_pending");
        lua_pushboolean(lua, ready); lua_setfield(lua, -2, "has_snapshot");
        if (!error.empty()) string_field(lua, "error", error);
        return 1;
    }, 1);
}

int on_change(lua_State* lua) {
    auto& value = catalog(lua);
    value.change_pending = replace_callback(lua, 2, value.on_change, value.closed);
    return 0;
}
int on_status(lua_State* lua) {
    auto& value = catalog(lua);
    value.status_pending = replace_callback(lua, 2, value.on_status, value.closed);
    return 0;
}
int restart(lua_State* lua) { start(catalog(lua)); lua_pushboolean(lua, true); return 1; }
int shutdown(lua_State* lua) {
    auto& value = catalog(lua); close_windows(value);
    unref(lua, value.on_change); unref(lua, value.on_status);
    return 0;
}

void close_capture_binding(CaptureBinding& binding) {
    auto& gui = *binding.capture.gui;
    close_capture(binding.capture);
    unref(gui.owner.lua, binding.callback); unref(gui.owner.lua, binding.handle);
    for (auto& slot : gui.capture_bindings)
        if (slot.get() == &binding) { slot.reset(); break; }
}

int capture_close(lua_State* lua) {
    auto binding = *static_cast<std::shared_ptr<CaptureBinding>*>(luaL_checkudata(lua, 1, capture_type));
    close_capture_binding(*binding);
    return 0;
}

int capture_gc(lua_State* lua) {
    auto* binding = static_cast<std::shared_ptr<CaptureBinding>*>(luaL_checkudata(lua, 1, capture_type));
    if (*binding) close_capture_binding(**binding);
    lua_pushnil(lua); lua_setmetatable(lua, 1);
    std::destroy_at(binding);
    return 0;
}

void admit_capture(Capture& capture, ext_image_capture_source_v1* source, bool cursor) {
    const std::unique_ptr<ext_image_capture_source_v1, decltype(&ext_image_capture_source_v1_destroy)>
        owned_source(source, ext_image_capture_source_v1_destroy);
    if (!source) throw std::runtime_error("cannot create capture source");
    auto& gui = *capture.gui;
    if (!gui.capture_manager) throw std::runtime_error("image capture is unavailable");
    const auto slot = std::ranges::find(gui.captures, nullptr);
    if (slot == gui.captures.end()) throw std::runtime_error("at most eight captures may be active");
    capture.session = ext_image_copy_capture_manager_v1_create_session(gui.capture_manager, source,
        cursor ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
    if (!capture.session) throw std::runtime_error("cannot create capture session");
    ext_image_copy_capture_session_v1_add_listener(capture.session, &capture_session_listener, &capture);
    *slot = &capture;
}

ext_image_capture_source_v1* window_source(Capture& capture, WindowCatalog& catalog, std::string_view id) {
    if (!catalog.capture_sources || !catalog.records) throw std::runtime_error("window capture is unavailable");
    const auto record = std::ranges::lower_bound(*catalog.records, id, {}, &WindowRecord::id);
    if (record == catalog.records->end() || record->id != id || !record->mapped)
        throw std::runtime_error("window capture identity is unavailable");
    const auto target = std::ranges::find_if(catalog.targets, [&](const auto& item) { return item->id == record->capture_id; });
    if (target == catalog.targets.end()) throw std::runtime_error("window capture target is unavailable");
    capture.catalog = &catalog; capture.capture_id = record->capture_id;
    return ext_foreign_toplevel_image_capture_source_manager_v1_create_source(catalog.capture_sources, (*target)->native);
}

template<class ResolveSource>
int open_capture(lua_State* lua, Gui& gui, int options, int callback, ResolveSource resolve_source) {
    luaL_checktype(lua, options, LUA_TTABLE); luaL_checktype(lua, callback, LUA_TFUNCTION);
    const auto max_width = static_cast<int>(integer_field(lua, options, "max_width", 4096, 1, 8192));
    const auto max_height = static_cast<int>(integer_field(lua, options, "max_height", 4096, 1, 8192));
    const auto max_fps = integer_field(lua, options, "max_fps", 30, 1, 60);
    const bool cursor = boolean_field(lua, options, "cursor", false);
    const bool once = boolean_field(lua, options, "once", false);
    auto binding = std::make_shared<CaptureBinding>(gui);
    binding->once = once;
    auto& capture = binding->capture;
    capture.max_width = max_width; capture.max_height = max_height;
    capture.interval = std::chrono::milliseconds((1000 + max_fps - 1) / max_fps);
    lua_pushvalue(lua, callback);
    const int result = protected_call(lua, [&](lua_State* lua) {
        auto* handle = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<CaptureBinding>), 0)) std::shared_ptr<CaptureBinding>();
        luaL_setmetatable(lua, capture_type);
        *handle = binding;
        lua_pushvalue(lua, -1); binding->handle = luaL_ref(lua, LUA_REGISTRYINDEX);
        lua_pushvalue(lua, 2); binding->callback = luaL_ref(lua, LUA_REGISTRYINDEX);
        return 1;
    }, 1, 0, 1);
    if (result < 0) { close_capture_binding(*binding); return result; }
    try {
        admit_capture(capture, resolve_source(capture), cursor);
        capture.deadline = Clock::now() + std::chrono::seconds(2);
        const auto slot = std::ranges::find(gui.capture_bindings, nullptr);
        assert(slot != gui.capture_bindings.end());
        *slot = std::move(binding);
    } catch (...) { close_capture_binding(*binding); throw; }
    return 1;
}

int capture_window(lua_State* lua) {
    auto& value = catalog(lua);
    std::size_t length;
    const char* id = check_string(lua, 2, &length);
    return open_capture(lua, *value.gui, 3, 4, [&](Capture& capture) {
        return window_source(capture, value, {id, length});
    });
}

int capture_output(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE);
    auto& gui = gui_state(lua);
    field(lua, 1, "output");
    std::size_t length;
    const auto* name = check_string(lua, -1, &length);
    luaL_argcheck(lua, length && length <= 256, 1, "capture requires an output name");
    const auto found = std::ranges::find_if(gui.outputs, [&](const auto& output) {
        return output->state.name == std::string_view(name, length);
    });
    if (found == gui.outputs.end()) throw std::runtime_error("capture output is unavailable");
    const auto output = (*found)->id;
    return open_capture(lua, gui, 1, 2, [&](Capture& capture) {
        if (!gui.output_capture_manager) throw std::runtime_error("output capture is unavailable");
        capture.output = output;
        return ext_output_image_capture_source_manager_v1_create_source(gui.output_capture_manager, (*found)->native);
    });
}

int capture_workspace(lua_State* lua) {
    auto& gui = gui_state(lua);
    luaL_checktype(lua, 1, LUA_TTABLE);
    const auto target_field = [&](const char* key, std::size_t limit) {
        field(lua, 1, key);
        std::size_t size;
        const char* value = check_string(lua, -1, &size);
        if (!size || size > limit) luaL_error(lua, "invalid workspace %s", key);
        return std::string_view(value, size);
    };
    const auto name = target_field("name", 4096), output = target_field("output", 256);
    static const char* modes[] = {"windows_only", "everything", nullptr};
    const auto mode = static_cast<std::uint32_t>(enum_field(lua, 1, "mode", nullptr, modes));
    return open_capture(lua, gui, 1, 2, [&](Capture& capture) {
        if (!gui.workspace_capture_manager || !gui.capture_workspaces_ready)
            throw std::runtime_error("workspace capture targets are unavailable");
        const auto monitor = std::ranges::find_if(gui.outputs, [&](const auto& item) { return item->state.name == output; });
        if (monitor == gui.outputs.end()) throw std::runtime_error("workspace output is unavailable");
        for (const auto& target : gui.capture_targets) {
            if (target->hidden || target->name != name || !target->group ||
                !std::ranges::contains(target->group->outputs, (*monitor)->native)) continue;
            if (capture.workspace) throw std::runtime_error("workspace capture name is ambiguous on this output");
            capture.workspace = target->native;
        }
        if (!capture.workspace) throw std::runtime_error("workspace capture target is unavailable");
        return hyprland_workspace_image_capture_source_manager_v1_create_source(gui.workspace_capture_manager, capture.workspace, mode);
    });
}

}

void close_capture(Capture& capture) {
    if (capture.closed) return;
    stop_capture(capture); capture.closed = true;
    for (auto& slot : capture.gui->captures)
        if (slot == &capture) { slot = nullptr; break; }
}

Capture::~Capture() { close_capture(*this); }

void start_windows(Gui& gui) {
    if (!gui.windows) {
        gui.windows = std::make_unique<WindowCatalog>();
        gui.windows->gui = &gui;
        start(*gui.windows);
    }
}

void start_capture(Capture& capture, const std::string& window, std::uint32_t output, bool cursor, int fps) {
    auto& gui = *capture.gui;
    capture.output = output;
    capture.max_width = capture.max_height = 4096;
    capture.interval = std::chrono::milliseconds((1000 + fps - 1) / fps);
    ext_image_capture_source_v1* source = nullptr;
    if (output) {
        const auto target = std::ranges::find_if(gui.outputs, [&](const auto& item) { return item->id == output; });
        if (!gui.output_capture_manager || target == gui.outputs.end()) throw std::runtime_error("output is unavailable");
        source = ext_output_image_capture_source_manager_v1_create_source(gui.output_capture_manager, (*target)->native);
    } else {
        source = window_source(capture, *gui.windows, window);
    }
    admit_capture(capture, source, cursor);
    capture.deadline = Clock::now() + std::chrono::seconds(5);
}

std::shared_ptr<Image> advance_capture(Capture& capture) {
    if (!capture.session) return {};
    const auto now = Clock::now();
    if (capture.deadline && now >= *capture.deadline) {
        capture_error(capture, "initial capture frame timed out", true);
        return {};
    }
    try {
        if (std::exchange(capture.ready, false)) {
            if (!capture.constraints || capture.width != capture.buffer_width || capture.height != capture.buffer_height ||
                capture.format != capture.buffer_format) {
                capture.next_frame = now;
                return {};
            }
            auto image = std::make_shared<Image>(capture.gui->images);
            const double width = capture.buffer_width, height = capture.buffer_height;
            const bool rotated = capture.transform & 1;
            const double logical_width = rotated ? height : width, logical_height = rotated ? width : height;
            const double scale = std::min({1.0, capture.max_width / logical_width, capture.max_height / logical_height});
            image->width = std::max(1, static_cast<int>(std::floor(logical_width * scale)));
            image->height = std::max(1, static_cast<int>(std::floor(logical_height * scale)));
            image->allocate();
            std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> source(cairo_image_surface_create_for_data(
                static_cast<unsigned char*>(capture.pixels),
                capture.buffer_format == WL_SHM_FORMAT_ARGB8888 ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24,
                static_cast<int>(capture.buffer_width), static_cast<int>(capture.buffer_height),
                static_cast<int>(capture.buffer_width * 4)), cairo_surface_destroy);
            std::unique_ptr<cairo_t, decltype(&cairo_destroy)> paint(cairo_create(image->surface), cairo_destroy);
            cairo_scale(paint.get(), image->width / logical_width, image->height / logical_height);
            cairo_set_source_surface(paint.get(), source.get(), 0, 0);
            const cairo_matrix_t transforms[] = {
                {1, 0, 0, 1, 0, 0}, {0, -1, 1, 0, 0, height},
                {-1, 0, 0, -1, width, height}, {0, 1, -1, 0, width, 0},
                {-1, 0, 0, 1, width, 0}, {0, 1, 1, 0, 0, 0},
                {1, 0, 0, -1, 0, height}, {0, -1, -1, 0, width, height},
            };
            cairo_pattern_set_matrix(cairo_get_source(paint.get()), &transforms[capture.transform]);
            cairo_pattern_set_filter(cairo_get_source(paint.get()), CAIRO_FILTER_GOOD);
            cairo_set_operator(paint.get(), CAIRO_OPERATOR_SOURCE);
            cairo_paint(paint.get());
            if (cairo_status(paint.get()) != CAIRO_STATUS_SUCCESS) throw std::runtime_error("cannot scale captured frame");
            image->publish();
            capture.deadline.reset();
            capture.next_frame = now + capture.interval;
            return image;
        }
        if (!capture.constraints || capture.frame || !capture.next_frame || now < *capture.next_frame) return {};
        const bool replace = !capture.buffer || capture.buffer_width != capture.width || capture.buffer_height != capture.height ||
            capture.buffer_format != capture.format;
        if (replace) {
            release_buffer(capture);
            const auto bytes = static_cast<std::size_t>(capture.width) * capture.height * 4;
            if (bytes > capture_limit - capture.gui->capture_bytes) {
                capture_error(capture, "capture memory limit reached (128 MiB)");
                return {};
            }
            capture.buffer = create_shm_buffer(capture.gui->shm, static_cast<int>(capture.width), static_cast<int>(capture.height),
                capture.format, capture.pixels);
            capture.bytes = bytes; capture.gui->capture_bytes += bytes;
            capture.buffer_width = capture.width; capture.buffer_height = capture.height; capture.buffer_format = capture.format;
        }
        capture.frame = ext_image_copy_capture_session_v1_create_frame(capture.session);
        if (!capture.frame) throw std::runtime_error("cannot create capture frame");
        ext_image_copy_capture_frame_v1_add_listener(capture.frame, &capture_frame_listener, &capture);
        ext_image_copy_capture_frame_v1_attach_buffer(capture.frame, capture.buffer);
        if (replace || capture.constraint_failures)
            ext_image_copy_capture_frame_v1_damage_buffer(capture.frame, 0, 0,
                static_cast<int>(capture.buffer_width), static_cast<int>(capture.buffer_height));
        ext_image_copy_capture_frame_v1_capture(capture.frame);
        capture.next_frame.reset();
    } catch (const std::exception&) { capture_error(capture, "cannot allocate or scale captured frame"); }
    return {};
}

void bind_captures(Gui& gui, wl_registry* registry, std::uint32_t name, const char* interface) {
    if (!std::strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) && !gui.output_capture_manager) {
        gui.output_capture_manager = static_cast<ext_output_image_capture_source_manager_v1*>(
            wl_registry_bind(registry, name, &ext_output_image_capture_source_manager_v1_interface, 1));
        if (!gui.output_capture_manager) throw std::runtime_error("cannot bind output capture");
        gui.output_capture_manager_name = name;
    }
    if (!std::strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) && !gui.capture_manager) {
        gui.capture_manager = static_cast<ext_image_copy_capture_manager_v1*>(
            wl_registry_bind(registry, name, &ext_image_copy_capture_manager_v1_interface, 1));
        if (!gui.capture_manager) throw std::runtime_error("cannot bind image capture");
        gui.capture_manager_name = name;
    }
    if (!std::strcmp(interface, hyprland_workspace_image_capture_source_manager_v1_interface.name) && !gui.workspace_capture_manager) {
        gui.workspace_capture_manager = static_cast<hyprland_workspace_image_capture_source_manager_v1*>(
            wl_registry_bind(registry, name, &hyprland_workspace_image_capture_source_manager_v1_interface, 1));
        if (!gui.workspace_capture_manager) throw std::runtime_error("cannot bind workspace capture");
        gui.workspace_capture_manager_name = name;
    }
    if (!std::strcmp(interface, ext_workspace_manager_v1_interface.name) && !gui.capture_workspaces) {
        gui.capture_workspaces = static_cast<ext_workspace_manager_v1*>(wl_registry_bind(registry, name, &ext_workspace_manager_v1_interface, 1));
        if (!gui.capture_workspaces) throw std::runtime_error("cannot bind workspace capture targets");
        gui.capture_workspaces_name = name;
        ext_workspace_manager_v1_add_listener(gui.capture_workspaces, &workspace_manager_listener, &gui);
    }
}

void remove_capture_global(Gui& gui, std::uint32_t name) {
    for (auto& capture : gui.captures)
        if (capture && capture->output == name) capture_error(*capture, "output removed", true);
    if (name == gui.output_capture_manager_name) {
        for (auto& capture : gui.captures)
            if (capture && capture->output) capture_error(*capture, "output capture removed", true);
        ext_output_image_capture_source_manager_v1_destroy(std::exchange(gui.output_capture_manager, nullptr));
        gui.output_capture_manager_name = 0;
    }
    for (const auto& output : gui.outputs) if (output->id == name)
        for (auto& group : gui.capture_groups) std::erase(group->outputs, output->native);
    if (name != gui.capture_manager_name && name != gui.workspace_capture_manager_name && name != gui.capture_workspaces_name) return;
    for (auto& capture : gui.captures)
        if (capture && (name == gui.capture_manager_name || capture->workspace))
            capture_error(*capture, "capture protocol removed", true);
    if (name == gui.capture_manager_name) {
        ext_image_copy_capture_manager_v1_destroy(std::exchange(gui.capture_manager, nullptr));
        gui.capture_manager_name = 0;
    }
    if (name == gui.workspace_capture_manager_name) {
        hyprland_workspace_image_capture_source_manager_v1_destroy(std::exchange(gui.workspace_capture_manager, nullptr));
        gui.workspace_capture_manager_name = 0;
    }
    if (name == gui.capture_workspaces_name) {
        if (gui.capture_workspaces) {
            ext_workspace_manager_v1_stop(gui.capture_workspaces);
            ext_workspace_manager_v1_destroy(std::exchange(gui.capture_workspaces, nullptr));
        }
        for (auto& target : gui.capture_targets) ext_workspace_handle_v1_destroy(target->native);
        for (auto& group : gui.capture_groups) ext_workspace_group_handle_v1_destroy(group->native);
        gui.capture_targets.clear(); gui.capture_groups.clear();
        gui.capture_workspaces_ready = false; gui.capture_workspaces_name = 0;
    }
}

void close_captures(Gui& gui) noexcept {
    for (auto binding : gui.capture_bindings) if (binding) close_capture_binding(*binding);
    for (auto& capture : gui.captures) if (capture) close_capture(*capture);
    if (gui.output_capture_manager_name) remove_capture_global(gui, gui.output_capture_manager_name);
    if (gui.capture_manager_name) remove_capture_global(gui, gui.capture_manager_name);
    if (gui.workspace_capture_manager_name) remove_capture_global(gui, gui.workspace_capture_manager_name);
    if (gui.capture_workspaces_name) remove_capture_global(gui, gui.capture_workspaces_name);
}

void close_windows(WindowCatalog& catalog) noexcept {
    for (auto binding : catalog.gui->capture_bindings)
        if (binding && binding->capture.catalog == &catalog) close_capture_binding(*binding);
    for (auto& capture : catalog.gui->captures)
        if (capture && capture->catalog == &catalog) close_capture(*capture);
    for (auto& target : catalog.targets) ext_foreign_toplevel_handle_v1_destroy(target->native);
    catalog.targets.clear();
    if (catalog.capture_list) ext_foreign_toplevel_list_v1_destroy(std::exchange(catalog.capture_list, nullptr));
    if (catalog.capture_sources) ext_foreign_toplevel_image_capture_source_manager_v1_destroy(std::exchange(catalog.capture_sources, nullptr));
    close_query(catalog);
    if (catalog.events >= 0) close(std::exchange(catalog.events, -1));
    catalog.event_line.clear(); catalog.marker.clear();
    catalog.event_connecting = catalog.events_drained = catalog.subscribed = catalog.marking = false;
    catalog.subscription_deadline.reset();
    if (catalog.sync) wl_callback_destroy(std::exchange(catalog.sync, nullptr));
    if (catalog.registry) wl_registry_destroy(std::exchange(catalog.registry, nullptr));
    catalog.capture_list_name = catalog.capture_sources_name = 0;
    catalog.protocol_error = nullptr; catalog.error.clear();
    catalog.registered = false;
    catalog.change_pending = catalog.status_pending = false;
    catalog.records.reset(); catalog.refresh_at.reset(); catalog.deadline.reset();
    catalog.closed = true; catalog.phase = WindowCatalog::Phase::stopped; ++catalog.generation;
}

void prepare_windows(WindowCatalog& catalog, WaitSet& wait) {
    catalog.wait_offset = wait.append({catalog.fd, static_cast<short>(catalog.query == WindowCatalog::Query::reading ? POLLIN : POLLOUT), 0});
    catalog.event_offset = wait.append({catalog.events, static_cast<short>(catalog.event_connecting ? POLLOUT : POLLIN), 0});
    wait.include_deadline(catalog.subscription_deadline);
    if (catalog.protocol_error || catalog.change_pending || catalog.status_pending ||
        (catalog.query == WindowCatalog::Query::complete && !catalog.sync && catalog.events_drained))
        wait.include_deadline(Clock::time_point::min());
    wait.include_deadline(catalog.deadline);
    if (catalog.query == WindowCatalog::Query::idle) wait.include_deadline(catalog.refresh_at);
}

void prepare_captures(Gui& gui, WaitSet& wait) {
    for (auto* capture : gui.captures) if (capture) {
        if (capture->ready || capture->error) wait.include_deadline(Clock::time_point::min());
        if (capture->constraints) wait.include_deadline(capture->next_frame);
        wait.include_deadline(capture->deadline);
    }
}

void read_windows(WindowCatalog& catalog, const WaitSet& wait) {
    if (catalog.protocol_error) { fail(catalog, catalog.protocol_error); return; }
    const auto now = Clock::now();
    if (catalog.deadline && now >= *catalog.deadline) { fail(catalog, "window subscription timed out"); return; }
    if (catalog.subscription_deadline && now >= *catalog.subscription_deadline) { fail(catalog, "window event subscription timed out"); return; }
    if (catalog.events >= 0) {
        assert(catalog.event_offset < wait.fds.size() && wait.fds[catalog.event_offset].fd == catalog.events);
        try { catalog.events_drained = read_events(catalog, wait.fds[catalog.event_offset].revents); }
        catch (const std::exception& error) { fail(catalog, error.what()); return; }
    }
    if (catalog.phase != WindowCatalog::Phase::synchronizing && catalog.phase != WindowCatalog::Phase::ready) return;
    if (catalog.sync || !catalog.events_drained) return;
    if (catalog.query == WindowCatalog::Query::complete) {
        try {
            if (catalog.marking) {
                if (catalog.reply != "ok") throw std::runtime_error("window event subscription marker failed");
                catalog.refresh_at = now + std::chrono::milliseconds(catalog.subscribed ? 0 : 20);
            } else if (catalog.queried_invalidation == catalog.invalidation) {
                auto records = snapshot(catalog);
                if (!catalog.records || records != *catalog.records) {
                    catalog.records = std::make_shared<const std::vector<WindowRecord>>(std::move(records));
                    ++catalog.revision; catalog.change_pending = true;
                }
                if (catalog.phase != WindowCatalog::Phase::ready) catalog.status_pending = true;
                catalog.phase = WindowCatalog::Phase::ready;
            } else catalog.refresh_at = now + std::chrono::milliseconds(16);
            close_query(catalog); catalog.deadline.reset();
        } catch (const std::exception& error) { fail(catalog, error.what()); }
        return;
    }
    if (catalog.fd < 0) {
        if (!catalog.refresh_at || now < *catalog.refresh_at) return;
        catalog.refresh_at.reset();
        catalog.marking = !catalog.subscribed;
        catalog.queried_invalidation = catalog.invalidation;
        const auto connected = native::protocol::connect_socket(catalog.fd, catalog.socket_path);
        if (!connected) { fail(catalog, connected.error().message); return; }
        catalog.query = *connected ? WindowCatalog::Query::sending : WindowCatalog::Query::connecting;
        catalog.deadline = now + std::chrono::seconds(2);
        return;
    }
    assert(catalog.wait_offset < wait.fds.size() && wait.fds[catalog.wait_offset].fd == catalog.fd);
    const auto events = wait.fds[catalog.wait_offset].revents;
    if (!events) return;
    const auto command = catalog.marking ? "/dispatch hl.dsp.event(\"" + catalog.marker + "\")" : std::string(request);
    const auto next = native::protocol::advance_request(catalog.fd, events, catalog.query, command, catalog.reply, max_reply);
    if (!next) { fail(catalog, next.error().message); return; }
    catalog.query = *next;
    if (catalog.query == WindowCatalog::Query::complete) {
        close(std::exchange(catalog.fd, -1));
        synchronize(catalog);
    }
}

int dispatch_captures(Gui& gui) {
    auto* lua = gui.owner.lua;
    for (auto binding : gui.capture_bindings) {
        if (!binding) continue;
        auto& capture = binding->capture;
        if (gui.owner.requests.load(std::memory_order_relaxed)) break;
        const auto image = advance_capture(capture);
        const char* error = std::exchange(capture.error, nullptr);
        if (!image && !error) continue;
        const int reference = binding->callback;
        lua_pushcfunction(lua, traceback);
        if (protected_call(lua, [&](lua_State* lua) {
            lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
            lua_rawgeti(lua, LUA_REGISTRYINDEX, binding->handle);
            lua_createtable(lua, 0, 6);
            string_field(lua, "kind", error ? (capture.unavailable ? "unavailable" : "error") : "frame");
            if (error) string_field(lua, "error", error);
            else {
                push_image(lua, image); lua_setfield(lua, -2, "source");
                lua_pushinteger(lua, image->width); lua_setfield(lua, -2, "width");
                lua_pushinteger(lua, image->height); lua_setfield(lua, -2, "height");
                lua_pushinteger(lua, capture.buffer_width); lua_setfield(lua, -2, "source_width");
                lua_pushinteger(lua, capture.buffer_height); lua_setfield(lua, -2, "source_height");
            }
            if (capture.closed || binding->callback != reference) return 0;
            if (binding->once || error) close_capture_binding(*binding);
            lua_call(lua, 2, 0); return 0;
        }, 0, 1) < 0) return -1;
        lua_settop(lua, 0);
    }
    return 0;
}

void register_windows(lua_State* lua) {
    luaL_newmetatable(lua, window_type);
    const luaL_Reg methods[] = {{"snapshot", guarded<get_snapshot>}, {"status", guarded<get_status>},
        {"on_change", guarded<on_change>}, {"on_status", guarded<on_status>},
        {"restart", guarded<restart>}, {"close", guarded<shutdown>}, {"capture", operation_call<capture_window>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, methods, 0); lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<shutdown>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks window catalog"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "windows");
    lua_pushcfunction(lua, operation_call<capture_workspace>); lua_setfield(lua, -2, "capture_workspace");
    lua_pushcfunction(lua, operation_call<capture_output>); lua_setfield(lua, -2, "capture_output");
    luaL_newmetatable(lua, capture_type);
    const luaL_Reg capture_methods[] = {{"close", guarded<capture_close>}, {nullptr, nullptr}};
    userdata_methods(lua, capture_methods);
    lua_pushcfunction(lua, guarded<capture_close>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, guarded<capture_gc>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks capture"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
}

}
