#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "portal.hpp"
#include "session_lock.hpp"
#include <glib.h>
#include <spa/param/video/format-utils.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include <sys/random.h>
#include <pwd.h>
#include <charconv>
#include <tuple>
#include <map>
#include <thread>
#include <fcntl.h>

namespace hyprworks::lua {
namespace {

using dbus::Value;
using dbus::Body;
using Clock = dbus::Clock;
constexpr char backend[] = "org.freedesktop.impl.portal.desktop.hyprworks";
constexpr char frontend_name[] = "org.freedesktop.portal.Desktop";
constexpr char path[] = "/org/freedesktop/portal/desktop";
constexpr char screencast[] = "org.freedesktop.impl.portal.ScreenCast";
constexpr char settings[] = "org.freedesktop.impl.portal.Settings";
constexpr char app_chooser[] = "org.freedesktop.impl.portal.AppChooser";
constexpr char access[] = "org.freedesktop.impl.portal.Access";
constexpr char file_chooser[] = "org.freedesktop.impl.portal.FileChooser";
constexpr char global_shortcuts[] = "org.freedesktop.impl.portal.GlobalShortcuts";
constexpr char input_capture[] = "org.freedesktop.impl.portal.InputCapture";
constexpr char inhibit[] = "org.freedesktop.impl.portal.Inhibit";
constexpr char account[] = "org.freedesktop.impl.portal.Account";
constexpr char launcher[] = "org.freedesktop.impl.portal.DynamicLauncher";
constexpr char background[] = "org.freedesktop.impl.portal.Background";
constexpr char wallpaper[] = "org.freedesktop.impl.portal.Wallpaper";
constexpr char usb[] = "org.freedesktop.impl.portal.Usb";
constexpr char clipboard[] = "org.freedesktop.impl.portal.Clipboard";
constexpr char remote_desktop[] = "org.freedesktop.impl.portal.RemoteDesktop";
constexpr char lockdown[] = "org.freedesktop.impl.portal.Lockdown";
constexpr char notification[] = "org.freedesktop.impl.portal.Notification";
constexpr char email[] = "org.freedesktop.impl.portal.Email";
constexpr char printing[] = "org.freedesktop.impl.portal.Print";
constexpr char screenshot[] = "org.freedesktop.impl.portal.Screenshot";
constexpr std::string_view appearance_namespace = "org.freedesktop.appearance";
constexpr std::array appearance_keys{"color-scheme", "accent-color", "contrast", "reduced-motion"};
constexpr std::array lockdown_keys{"disable-printing", "disable-save-to-disk", "disable-application-handlers",
    "disable-location", "disable-camera", "disable-microphone", "disable-sound-output"};
constexpr char session_interface[] = "org.freedesktop.impl.portal.Session";
constexpr char request_interface[] = "org.freedesktop.impl.portal.Request";
constexpr char portal_type[] = "hyprworks.portal";
constexpr auto request_timeout = std::chrono::minutes(3);
constexpr std::size_t stream_limit = 256 * 1024 * 1024;
std::atomic<unsigned> account_jobs{0};

Value number(std::uint64_t value, const char* signature = "u") { return {signature, value}; }
Value text(std::string value, const char* signature = "s") { return {signature, std::move(value)}; }
Value dictionary(std::initializer_list<std::pair<std::string, Value>> fields) {
    Body entries;
    for (const auto& [key, value] : fields)
        entries.push_back({"{sv}", Body{text(key), {"v", Body{value}}}});
    return {"a{sv}", std::move(entries)};
}
void add_field(Body& fields, std::string key, Value value) {
    fields.push_back({"{sv}", Body{text(std::move(key)), {"v", Body{std::move(value)}}}});
}
const Body& items(const Value& value) { return std::get<Body>(value.data); }
const std::string& string(const Value& value) { return std::get<std::string>(value.data); }
std::uint64_t integer(const Value& value) { return std::get<std::uint64_t>(value.data); }
template<class T>
T require(std::expected<T, std::string> result) {
    if (!result) throw std::runtime_error(result.error());
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}
Body response(std::uint32_t code) { return {number(code), dictionary({})}; }

const Value* lookup_option(const Value& options, std::string_view name) {
    for (const auto& entry : items(options)) {
        const auto& pair = items(entry);
        if (string(pair[0]) == name) return &items(pair[1]).front();
    }
    return nullptr;
}

const Value* option(const Value& options, std::string_view name, std::string_view signature) {
    const auto* value = lookup_option(options, name);
    return value && value->signature == signature ? value : nullptr;
}

const std::string& dialog_text(const Value& value, std::size_t& bytes, std::size_t limit = 16384) {
    const auto& result = string(value);
    if (result.size() > limit || result.size() > 65536 - bytes)
        throw std::runtime_error("portal dialog text exceeds its budget");
    if (value.signature != "ay" && (result.contains('\0') ||
        !g_utf8_validate(result.data(), static_cast<gssize>(result.size()), nullptr)))
        throw std::runtime_error("portal text must be valid UTF-8 without NUL");
    bytes += result.size();
    return result;
}

std::string dialog_option(const Value& options, std::string_view name, std::size_t& bytes) {
    const auto* value = option(options, name, "s");
    return value ? dialog_text(*value, bytes) : std::string{};
}

std::vector<std::string> application_choices(const Value& value) {
    const auto& values = items(value);
    if (values.size() > 256) throw std::runtime_error("portal application choice limit exceeded");
    std::vector<std::string> result;
    std::size_t bytes = 0;
    for (const auto& item : values) {
        const auto& id = dialog_text(item, bytes, 255);
        if (id.empty()) throw std::runtime_error("application ID is required");
        if (!std::ranges::contains(result, id)) result.push_back(id);
    }
    return result;
}

std::vector<PortalChoice> access_choices(const Value& value, std::size_t& bytes) {
    if (items(value).size() > 32) throw std::runtime_error("portal choice limit exceeded");
    std::vector<PortalChoice> result;
    std::size_t option_count = 0;
    for (const auto& entry : items(value)) {
        const auto& fields = items(entry);
        PortalChoice choice;
        choice.id = dialog_text(fields[0], bytes, 255);
        if (choice.id.empty()) throw std::runtime_error("choice ID is required");
        if (std::ranges::find(result, choice.id, &PortalChoice::id) != result.end()) continue;
        choice.label = dialog_text(fields[1], bytes);
        const auto& options = items(fields[2]);
        if (options.size() > 32) throw std::runtime_error("portal choice option limit exceeded");
        option_count += options.size();
        if (option_count > 512) throw std::runtime_error("portal choice options exceed 512 entries");
        for (const auto& item : options) {
            const auto& pair = items(item);
            const auto& id = dialog_text(pair[0], bytes, 255);
            if (id.empty()) throw std::runtime_error("choice option ID is required");
            if (std::ranges::find(choice.options, id, &PortalChoice::Option::id) == choice.options.end())
                choice.options.push_back({id, dialog_text(pair[1], bytes)});
        }
        choice.initial = dialog_text(fields[3], bytes, 255);
        if (!choice.accepts(choice.initial)) choice.initial.clear();
        result.push_back(std::move(choice));
    }
    return result;
}

std::string file_path(const Value& value, std::size_t& bytes, bool absolute) {
    auto path = dialog_text(value, bytes, 4096);
    if (path.empty() || path.back() != '\0') throw std::runtime_error("file path must be nul-terminated");
    path.pop_back();
    if (path.empty() || path.contains('\0') || (absolute && path.front() != '/') ||
        (!absolute && (path.contains('/') || path == "." || path == "..")))
        throw std::runtime_error("invalid file path");
    return path;
}

PortalFilter file_filter(const Value& value, std::size_t& bytes) {
    const auto& fields = items(value);
    PortalFilter filter;
    filter.name = dialog_text(fields[0], bytes, 255);
    if (items(fields[1]).empty() || items(fields[1]).size() > 64)
        throw std::runtime_error("file filter requires 1..64 rules");
    for (const auto& entry : items(fields[1])) {
        const auto& rule = items(entry);
        const auto type = integer(rule[0]);
        const auto& pattern = dialog_text(rule[1], bytes, 4096);
        if (type > 1 || pattern.empty()) throw std::runtime_error("invalid file filter rule");
        filter.rules.emplace_back(static_cast<std::uint32_t>(type), pattern);
    }
    return filter;
}

auto local_filename(const Value& value, std::size_t& bytes) {
    const auto& uri = dialog_text(value, bytes);
    gchar* hostname = nullptr;
    auto* decoded = g_filename_from_uri(uri.c_str(), &hostname, nullptr);
    const bool local = !hostname || !*hostname || std::string_view(hostname) == "localhost";
    g_free(hostname);
    std::unique_ptr<gchar, decltype(&g_free)> filename(decoded, g_free);
    if (!local || !decoded || decoded[0] != '/' || uri.contains('?') || uri.contains('#'))
        throw std::runtime_error("select a local file URI");
    return filename;
}

std::string file_uri(const Value& value, std::size_t& bytes) {
    const auto filename = local_filename(value, bytes);
    std::unique_ptr<gchar, decltype(&g_free)> encoded(g_filename_to_uri(filename.get(), nullptr, nullptr), g_free);
    if (!encoded) throw std::runtime_error("cannot normalize file URI");
    return encoded.get();
}

Value serialized_icon(const Value& value, std::size_t& bytes) {
    const auto& icon = items(value).front();
    if (icon.signature != "(sv)") throw std::runtime_error("invalid serialized icon");
    const auto& fields = items(icon);
    const auto& type = string(fields[0]);
    const auto& content = items(fields[1]).front();
    if (type == "bytes" && content.signature == "ay") dialog_text(content, bytes, 32768);
    else if (type == "themed" && content.signature == "as") {
        if (items(content).empty() || items(content).size() > 32) throw std::runtime_error("invalid icon name count");
        for (const auto& name : items(content)) dialog_text(name, bytes, 255);
    } else throw std::runtime_error("unsupported serialized icon");
    return value;
}

void action_parameter(const Value& value, std::size_t& nodes, std::size_t& bytes) {
    if (++nodes > 16) throw std::runtime_error("notification target exceeds 16 values");
    if (std::holds_alternative<dbus::FileDescriptor>(value.data))
        throw std::runtime_error("notification targets cannot retain descriptors");
    if (const auto* text = std::get_if<std::string>(&value.data)) {
        if (text->size() > 4096 - bytes) throw std::runtime_error("notification target exceeds 4096 bytes");
        bytes += text->size();
    }
    if (const auto* children = std::get_if<Body>(&value.data))
        for (const auto& child : *children) action_parameter(child, nodes, bytes);
}

Value print_values(const Value& input, bool page) {
    Body values;
    std::size_t bytes = 0;
    if (page) {
        for (const auto* key : {"PPDName", "Name", "DisplayName", "Orientation"})
            if (const auto* value = option(input, key, "s")) add_field(values, key, text(dialog_text(*value, bytes, 255)));
        for (const auto* key : {"Width", "Height", "MarginTop", "MarginBottom", "MarginLeft", "MarginRight"}) {
            const auto* value = option(input, key, "d");
            if (!value) continue;
            const auto number = std::get<double>(value->data);
            if (!std::isfinite(number) || number < 0 || number > 10000) throw std::runtime_error("invalid page dimension");
            add_field(values, key, *value);
        }
    } else {
        for (const auto* key : {"printer", "n-copies", "orientation", "paper-format", "paper-width", "paper-height",
            "resolution", "resolution-x", "resolution-y", "use-color", "duplex", "collate", "reverse", "media-type",
            "dither", "scale", "print-pages", "page-ranges", "page-set", "finishings", "number-up", "number-up-layout",
            "output-bin", "printer-lpi", "output-basename", "output-file-format", "output-uri", "default-source", "quality"})
            if (const auto* value = option(input, key, "s")) add_field(values, key, text(dialog_text(*value, bytes, 4096)));
    }
    return {"a{sv}", std::move(values)};
}

std::uint32_t print_number(std::string_view value, std::uint32_t low, std::uint32_t high) {
    std::uint32_t number;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || number < low || number > high)
        throw std::runtime_error("print setting is outside its supported range");
    return number;
}

PrintJob::Options print_options(const PortalDialog& dialog, const Value& settings, const Value& page) {
    PrintJob::Options options;
    options.title = dialog.title; options.document = dialog.print->document;
    const auto get = [&](const char* key) {
        const auto* value = lookup_option(settings, key);
        return value ? string(*value) : std::string{};
    };
    options.printer = get("printer");
    const auto output = get("output-uri");
    if (!output.empty()) {
        std::size_t bytes = 0;
        options.destination = local_filename(text(output), bytes).get();
    } else if (std::ranges::find(dialog.print->printers, options.printer, &Printer::name) == dialog.print->printers.end())
        throw std::runtime_error("select an offered printer or an output file");
    const auto add = [&](std::string key, std::string value) {
        if (!value.empty()) options.values.emplace_back(std::move(key), std::move(value));
    };
    for (const auto& [key, target, low, high] : {
        std::tuple{"n-copies", "copies", 1U, 999U}, {"resolution", "printer-resolution", 1U, 9600U},
        {"number-up", "number-up", 1U, 64U}, {"scale", "scaling", 1U, 1000U}}) {
        const auto value = get(key);
        if (!value.empty()) add(target, std::to_string(print_number(value, low, high)) + (std::string_view(key) == "resolution" ? "dpi" : ""));
    }
    for (const auto& [key, target, yes, no] : {
        std::tuple{"use-color", "print-color-mode", "color", "monochrome"}, {"collate", "Collate", "True", "False"},
        {"reverse", "outputorder", "reverse", "normal"}}) {
        const auto value = get(key);
        if (value.empty()) continue;
        if (value != "true" && value != "false") throw std::runtime_error("invalid boolean print setting");
        add(target, value == "true" ? yes : no);
    }
    auto orientation = get("orientation");
    if (const auto* value = lookup_option(page, "Orientation")) orientation = string(*value);
    if (!orientation.empty()) {
        static const std::array names{"portrait", "landscape", "reverse-landscape", "reverse-portrait"};
        const auto found = std::ranges::find(names, orientation);
        if (found == names.end()) throw std::runtime_error("invalid print orientation");
        add("orientation-requested", std::to_string(3 + (found - names.begin())));
    }
    const auto duplex = get("duplex");
    if (!duplex.empty()) {
        if (duplex != "simplex" && duplex != "horizontal" && duplex != "vertical") throw std::runtime_error("invalid duplex mode");
        add("sides", duplex == "simplex" ? "one-sided" : duplex == "horizontal" ? "two-sided-short-edge" : "two-sided-long-edge");
    }
    const auto* width = lookup_option(page, "Width");
    const auto* height = lookup_option(page, "Height");
    if (width && height) {
        const auto w = std::get<double>(width->data), h = std::get<double>(height->data);
        if (w < 1 || h < 1) throw std::runtime_error("paper size must be positive");
        add("media", "Custom." + std::to_string(w) + "x" + std::to_string(h) + "mm");
    } else add("media", get("paper-format"));
    add("media-source", get("default-source"));
    const auto quality = get("quality");
    if (!quality.empty()) {
        if (quality != "normal" && quality != "high" && quality != "low" && quality != "draft")
            throw std::runtime_error("invalid print quality");
        add("print-quality", quality == "high" ? "5" : quality == "normal" ? "4" : "3");
    }
    if (get("resolution").empty() && !get("resolution-x").empty() && !get("resolution-y").empty())
        add("printer-resolution", std::to_string(print_number(get("resolution-x"), 1, 9600)) + "x" +
            std::to_string(print_number(get("resolution-y"), 1, 9600)) + "dpi");
    for (const auto* key : {"media-type", "page-set", "finishings", "number-up-layout", "output-bin"}) add(key, get(key));
    const auto selection = get("print-pages");
    if (!selection.empty() && selection != "all" && selection != "selection" && selection != "current" && selection != "ranges")
        throw std::runtime_error("invalid print page selection");
    if (selection == "ranges") {
        auto ranges = get("page-ranges");
        if (ranges.empty()) throw std::runtime_error("page ranges are required");
        std::string converted;
        std::string_view rest = ranges;
        unsigned count = 0;
        while (!rest.empty()) {
            if (++count > 64) throw std::runtime_error("print page range count exceeds 64");
            const auto separator = rest.find(',');
            const auto range = rest.substr(0, separator);
            const auto dash = range.find('-');
            const auto first = print_number(range.substr(0, dash), 0, 999999);
            const auto last = dash == std::string_view::npos ? first : print_number(range.substr(dash + 1), first, 999999);
            if (!converted.empty()) converted += ',';
            converted += std::to_string(first + 1);
            if (last != first) converted += '-' + std::to_string(last + 1);
            if (separator == std::string_view::npos) break;
            rest.remove_prefix(separator + 1);
            if (rest.empty()) throw std::runtime_error("invalid print page range");
        }
        add("page-ranges", std::move(converted));
    }
    return options;
}

bool valid_barrier(const std::vector<Portal::Zone>& zones, const std::array<int, 4>& line) {
    const auto [x1, y1, x2, y2] = line;
    if ((x1 == x2) == (y1 == y2)) return false;
    const bool vertical = x1 == x2;
    const std::int64_t edge = vertical ? x1 : y1;
    const auto first = std::int64_t(vertical ? std::min(y1, y2) : std::min(x1, x2));
    const auto last = std::int64_t(vertical ? std::max(y1, y2) : std::max(x1, x2)) + 1;
    std::vector<std::int64_t> points{first, last};
    for (const auto& zone : zones) {
        const auto start = std::int64_t(vertical ? zone.y : zone.x);
        const auto end = start + (vertical ? zone.height : zone.width);
        if (start > first && start < last) points.push_back(start);
        if (end > first && end < last) points.push_back(end);
    }
    std::ranges::sort(points);
    for (std::size_t i = 1; i < points.size(); ++i) {
        if (points[i] == points[i - 1]) continue;
        bool before = false, after = false;
        for (const auto& zone : zones) {
            const auto start = std::int64_t(vertical ? zone.y : zone.x);
            const auto end = start + (vertical ? zone.height : zone.width);
            if (points[i - 1] < start || points[i - 1] >= end) continue;
            const auto low = std::int64_t(vertical ? zone.x : zone.y);
            const auto high = low + (vertical ? zone.width : zone.height);
            if (low < edge && high > edge) return false;
            before |= high == edge;
            after |= low == edge;
        }
        if (before == after) return false;
    }
    return true;
}

const hyprland_input_capture_v1_listener input_capture_listener{
    .eis_fd = [](void* data, hyprland_input_capture_v1*, int fd) {
        auto& input = *static_cast<PortalInput*>(data);
        if (input.fd >= 0 || input.connected) { close(fd); return; }
        input.fd = fd;
    },
    .disabled = [](void* data, hyprland_input_capture_v1*) {
        auto& input = *static_cast<PortalInput*>(data);
        protocol(input.owner.gui, [&] {
            input.enabled = false;
            input.activation.reset();
            for (auto& session : input.owner.sessions) if (session.path == input.path) session.clipboard.reset();
            require(input.owner.bus.emit(path, input_capture, "Disabled",
                {text(input.path, "o"), dictionary({})}, input.owner.frontend));
        });
    },
    .activated = [](void* data, hyprland_input_capture_v1*, std::uint32_t activation, wl_fixed_t x, wl_fixed_t y, std::uint32_t barrier) {
        auto& input = *static_cast<PortalInput*>(data);
        protocol(input.owner.gui, [&] {
            input.activation = activation;
            for (auto& session : input.owner.sessions)
                if (session.path == input.path && session.clipboard_granted)
                    session.clipboard = std::make_unique<PortalClipboard>(input.owner, input.path);
            require(input.owner.bus.emit(path, input_capture, "Activated", {text(input.path, "o"),
                dictionary({{"activation_id", number(activation)}, {"barrier_id", number(barrier)},
                    {"cursor_position", {"(dd)", Body{{"d", wl_fixed_to_double(x)}, {"d", wl_fixed_to_double(y)}}}}})},
                input.owner.frontend));
        });
    },
    .deactivated = [](void* data, hyprland_input_capture_v1*, std::uint32_t activation) {
        auto& input = *static_cast<PortalInput*>(data);
        protocol(input.owner.gui, [&] {
            input.activation.reset();
            for (auto& session : input.owner.sessions) if (session.path == input.path) session.clipboard.reset();
            require(input.owner.bus.emit(path, input_capture, "Deactivated", {text(input.path, "o"),
                dictionary({{"activation_id", number(activation)}})}, input.owner.frontend));
        });
    },
};

const pw_core_events core_events = [] {
    pw_core_events events{};
    events.version = PW_VERSION_CORE_EVENTS;
    events.error = [](void* data, std::uint32_t id, int, int result, const char*) {
        if (id == PW_ID_CORE || result == -EPIPE) static_cast<Portal*>(data)->pipewire_failed = true;
    };
    return events;
}();

const pw_stream_events stream_events = [] {
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = [](void* data, pw_stream_state, pw_stream_state state, const char*) {
        auto& stream = *static_cast<PortalStream*>(data);
        stream.state = state;
        if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) stream.failed = true;
        if (state == PW_STREAM_STATE_PAUSED &&
            (pw_properties_fetch_uint64(pw_stream_get_properties(stream.stream), PW_KEY_OBJECT_SERIAL, &stream.serial) < 0 || !stream.serial))
            stream.failed = true;
        if (state == PW_STREAM_STATE_STREAMING) stream.next_process = Clock::now();
        else stream.next_process.reset();
    };
    events.param_changed = [](void* data, std::uint32_t id, const spa_pod* parameter) {
        if (id != SPA_PARAM_Format || !parameter) return;
        auto& stream = *static_cast<PortalStream*>(data);
        spa_video_info_raw format{};
        if (spa_format_video_raw_parse(parameter, &format) < 0 || format.format != SPA_VIDEO_FORMAT_BGRA ||
            !format.size.width || !format.size.height || format.size.width > 4096 || format.size.height > 4096) {
            stream.failed = true; return;
        }
        const auto bytes = static_cast<std::size_t>(format.size.width) * format.size.height * 4 * 2;
        auto& owner = stream.owner;
        if (bytes > stream_limit - (owner.stream_bytes - stream.reserved)) { stream.failed = true; return; }
        owner.stream_bytes = owner.stream_bytes - stream.reserved + bytes;
        stream.reserved = bytes;
        stream.format_width = format.size.width; stream.format_height = format.size.height;
        std::uint8_t storage[512];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        const spa_pod* params[] = {
            static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
                SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(2),
                SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
                SPA_PARAM_BUFFERS_size, SPA_POD_Int(static_cast<int>(bytes / 2)),
                SPA_PARAM_BUFFERS_stride, SPA_POD_Int(static_cast<int>(format.size.width * 4)),
                SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd))),
            static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
                SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header)))),
        };
        if (pw_stream_update_params(stream.stream, params, 2) < 0) stream.failed = true;
    };
    events.process = [](void* data) {
        auto& stream = *static_cast<PortalStream*>(data);
        auto* buffer = pw_stream_dequeue_buffer(stream.stream);
        if (!buffer) return;
        auto* native = buffer->buffer;
        if (!native->n_datas || !native->datas[0].chunk) {
            stream.failed = true; pw_stream_queue_buffer(stream.stream, buffer); return;
        }
        auto& plane = native->datas[0];
        plane.chunk->size = 0;
        plane.chunk->flags = SPA_CHUNK_FLAG_CORRUPTED;
        const auto& image = stream.image;
        const auto size = static_cast<std::size_t>(stream.format_width) * stream.format_height * 4;
        if (image && image->width == static_cast<int>(stream.format_width) &&
            image->height == static_cast<int>(stream.format_height) && plane.data && plane.maxsize >= size) {
            const auto* source = cairo_image_surface_get_data(image->surface);
            const auto stride = cairo_image_surface_get_stride(image->surface);
            for (std::uint32_t row = 0; row < stream.format_height; ++row)
                std::memcpy(static_cast<char*>(plane.data) + row * stream.format_width * 4,
                    source + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride), stream.format_width * 4);
            plane.chunk->offset = 0; plane.chunk->size = static_cast<std::uint32_t>(size);
            plane.chunk->stride = static_cast<std::int32_t>(stream.format_width * 4); plane.chunk->flags = 0;
            if (auto* header = static_cast<spa_meta_header*>(spa_buffer_find_meta_data(native, SPA_META_Header, sizeof(spa_meta_header)))) {
                header->flags = 0; header->seq = stream.sequence++;
                header->pts = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
                header->dts_offset = 0;
            }
        }
        pw_stream_queue_buffer(stream.stream, buffer);
    };
    return events;
}();

PortalAppearance read_appearance(lua_State* lua, int index) {
    index = lua_absindex(lua, index);
    luaL_checktype(lua, index, LUA_TTABLE);
    PortalAppearance result;
    result.color_scheme = static_cast<std::uint32_t>(integer_field(lua, index, "color_scheme", {}, 0, 2));
    result.contrast = static_cast<std::uint32_t>(integer_field(lua, index, "contrast", {}, 0, 1));
    result.reduced_motion = static_cast<std::uint32_t>(integer_field(lua, index, "reduced_motion", {}, 0, 1));
    field(lua, index, "accent");
    luaL_checktype(lua, -1, LUA_TTABLE);
    if (lua_rawlen(lua, -1) != 3) throw std::runtime_error("accent requires three channels");
    for (std::size_t i = 0; i < 3; ++i) {
        lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1));
        result.accent[i] = check_number(lua, -1);
        lua_pop(lua, 1);
    }
    lua_pop(lua, 1);
    if (result.accent != std::array<double, 3>{-1, -1, -1} &&
        !std::ranges::all_of(result.accent, [](double value) { return value >= 0 && value <= 1; }))
        throw std::runtime_error("accent channels must be between zero and one, or all minus one");
    return result;
}

PortalLockdown read_lockdown(lua_State* lua, int index) {
    luaL_checktype(lua, index, LUA_TTABLE);
    return {boolean_field(lua, index, "disable_printing", {}),
        boolean_field(lua, index, "disable_save_to_disk", {}),
        boolean_field(lua, index, "disable_application_handlers", {}),
        boolean_field(lua, index, "disable_location", {}),
        boolean_field(lua, index, "disable_camera", {}),
        boolean_field(lua, index, "disable_microphone", {}),
        boolean_field(lua, index, "disable_sound_output", {})};
}

PortalHandle& portal_handle(lua_State* lua, bool allow_closed = false) {
    auto* handle = static_cast<std::shared_ptr<PortalHandle>*>(luaL_testudata(lua, 1, portal_type));
    if (!handle || !*handle) throw std::runtime_error("portal handle expected");
    if (invocation(lua).closing) throw std::runtime_error("invocation is shutting down");
    if ((*handle)->closed && !allow_closed) throw std::runtime_error("portal is closed");
    return **handle;
}

int open_portal(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE);
    auto& gui = gui_state(lua);
    if (gui.portal && gui.portal->handle->closed && gui.portal->stopped()) gui.portal.reset();
    if (gui.portal) throw std::runtime_error("portal is already running");
    int fps = 30;
    std::string directory;
    PortalAppearance appearance;
    PortalLockdown restrictions{};
    lua_pushvalue(lua, 1);
    if (protected_call(lua, [&](lua_State* lua) {
        fps = static_cast<int>(integer_field(lua, 2, "max_fps", 30, 1, 60));
        text_field(lua, 2, "screenshot_directory", directory, 4000);
        field(lua, 2, "appearance"); appearance = read_appearance(lua, -1); lua_pop(lua, 1);
        field(lua, 2, "lockdown"); restrictions = read_lockdown(lua, -1); lua_pop(lua, 1);
        return 0;
    }, 0, 0, 1) < 0) return -1;
    if (directory.empty()) {
        const auto* runtime = std::getenv("XDG_RUNTIME_DIR");
        if (!runtime) throw std::runtime_error("portal requires XDG_RUNTIME_DIR");
        directory = std::string(runtime) + "/hyprworks-screenshots";
    }
    if (gui.portal) throw std::runtime_error("portal changed while opening");
    gui.portal = std::make_unique<Portal>(gui, fps, std::move(directory), appearance, restrictions);
    auto handle = gui.portal->handle;
    const auto result = protected_call(lua, [&](lua_State* lua) {
        auto* value = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<PortalHandle>), 0)) std::shared_ptr<PortalHandle>();
        luaL_setmetatable(lua, portal_type);
        *value = handle;
        lua_pushvalue(lua, -1); handle->handle = luaL_ref(lua, LUA_REGISTRYINDEX);
        return 1;
    }, 1);
    if (result < 0) gui.portal.reset();
    return result;
}

}

Body PortalAppearance::values() const {
    return {number(color_scheme), {"(ddd)", Body{{"d", accent[0]}, {"d", accent[1]}, {"d", accent[2]}}},
        number(contrast), number(reduced_motion)};
}

std::array<bool, 7> PortalLockdown::values() const {
    return {printing, save_to_disk, application_handlers, location, camera, microphone, sound_output};
}

PortalInput::PortalInput(Portal& owner, std::string path, std::uint32_t capabilities)
    : owner(owner), path(std::move(path)), capabilities(capabilities) {
    if (!owner.gui.input_capture_manager) throw std::runtime_error("compositor input capture is unavailable");
    native = hyprland_input_capture_manager_v1_create_session(owner.gui.input_capture_manager, this->path.c_str());
    if (!native) throw std::runtime_error("cannot create input capture session");
    hyprland_input_capture_v1_add_listener(native, &input_capture_listener, this);
}

PortalInput::~PortalInput() {
    if (connect_request) (void)owner.bus.error(connect_request, "org.freedesktop.portal.Error.Failed", "Input capture session closed");
    if (fd >= 0) close(fd);
    hyprland_input_capture_v1_destroy(native);
}

PortalNotification::PortalNotification(const dbus::Event& event) {
    std::size_t bytes = 0;
    app = dialog_text(event.arguments[0], bytes, 255);
    id = dialog_text(event.arguments[1], bytes, 255);
    const auto& fields = event.arguments[2];
    title = dialog_option(fields, "title", bytes); body = dialog_option(fields, "body", bytes);
    priority = dialog_option(fields, "priority", bytes);
    if (priority.empty()) priority = "normal";
    if (priority != "low" && priority != "normal" && priority != "high" && priority != "urgent")
        throw std::runtime_error("invalid notification priority");
    if (const auto* value = option(fields, "icon", "v")) icon = serialized_icon(*value, bytes);
    const auto add = [&](const Value& fields, const char* action, const char* target, std::string label) {
        Action item;
        item.id = dialog_option(fields, action, bytes); item.label = std::move(label);
        if (item.id.empty()) return;
        if (const auto* value = option(fields, target, "v")) {
            std::size_t nodes = 0, target_bytes = 0;
            action_parameter(*value, nodes, target_bytes);
            if (target_bytes > 65536 - bytes) throw std::runtime_error("notification text budget exceeded");
            bytes += target_bytes; item.parameter.push_back(*value);
        }
        actions.push_back(std::move(item));
    };
    add(fields, "default-action", "default-action-target", {});
    if (const auto* buttons = option(fields, "buttons", "aa{sv}")) {
        if (items(*buttons).size() > 3) throw std::runtime_error("notification button limit reached");
        for (const auto& button : items(*buttons)) add(button, "action", "target", dialog_option(button, "label", bytes));
    }
}

Value PortalNotification::snapshot() const {
    Body buttons;
    for (std::size_t i = 0; i < actions.size(); ++i) buttons.push_back(dictionary({
        {"id", number(i + 1)}, {"label", text(actions[i].label)}, {"action", text(actions[i].id)}}));
    auto value = dictionary({{"id", number(token, "t")}, {"kind", text("notification")}, {"app_id", text(app)},
        {"notification_id", text(id)}, {"title", text(title)}, {"body", text(body)}, {"priority", text(priority)},
        {"actions", {"aa{sv}", std::move(buttons)}}});
    if (icon) add_field(std::get<Body>(value.data), "icon", *icon);
    return value;
}

bool PortalChoice::accepts(std::string_view value) const {
    if (options.empty()) return value == "true" || value == "false";
    return std::ranges::find(options, value, &Option::id) != options.end();
}

Value PortalFilter::value() const {
    Body entries;
    for (const auto& [type, pattern] : rules) entries.push_back({"(us)", Body{number(type), text(pattern)}});
    return {"(sa(us))", Body{text(name), {"a(us)", std::move(entries)}}};
}

PortalFiles::PortalFiles(const dbus::Event& event, std::size_t& bytes) {
    if (event.member == "SaveFile") mode = Mode::save;
    else if (event.member == "SaveFiles") mode = Mode::save_multiple;
    const auto& options = event.arguments.back();
    accept_label = dialog_option(options, "accept_label", bytes);
    if (mode == Mode::open) {
        if (const auto* value = option(options, "multiple", "b")) multiple = std::get<bool>(value->data);
        if (const auto* value = option(options, "directory", "b")) directory = std::get<bool>(value->data);
    }
    if (const auto* value = option(options, "current_folder", "ay")) current_folder = file_path(*value, bytes, true);
    if (mode == Mode::save) {
        current_name = dialog_option(options, "current_name", bytes);
        if (current_name.contains('/') || current_name == "." || current_name == "..")
            throw std::runtime_error("invalid suggested file name");
        if (const auto* value = option(options, "current_file", "ay")) current_file = file_path(*value, bytes, true);
    }
    if (mode == Mode::save_multiple) {
        const auto* value = option(options, "files", "aay");
        if (!value || items(*value).empty() || items(*value).size() > 256)
            throw std::runtime_error("SaveFiles requires 1..256 file names");
        for (const auto& entry : items(*value)) names.push_back(file_path(entry, bytes, false));
    } else {
        if (const auto* value = option(options, "filters", "a(sa(us))")) {
            if (items(*value).size() > 32) throw std::runtime_error("file filter limit exceeded");
            std::size_t rules = 0;
            for (const auto& entry : items(*value)) {
                auto filter = file_filter(entry, bytes);
                rules += filter.rules.size();
                if (rules > 128) throw std::runtime_error("file filters exceed 128 rules");
                filters.push_back(std::move(filter));
            }
        }
        if (const auto* value = option(options, "current_filter", "(sa(us))")) {
            auto filter = file_filter(*value, bytes);
            if (filters.empty() || std::ranges::contains(filters, filter))
                current_filter = std::move(filter);
        }
    }
}

void PortalFiles::snapshot(Body& fields) const {
    static const char* modes[] = {"open", "save", "save_multiple"};
    add_field(fields, "mode", text(modes[static_cast<unsigned>(mode)]));
    add_field(fields, "multiple", {"b", multiple});
    add_field(fields, "directory", {"b", directory});
    add_field(fields, "accept_label", text(accept_label));
    add_field(fields, "current_name", text(current_name));
    if (!current_folder.empty()) add_field(fields, "current_folder", text(current_folder + '\0', "ay"));
    if (!current_file.empty()) add_field(fields, "current_file", text(current_file + '\0', "ay"));
    Body offered;
    for (const auto& filter : filters) offered.push_back(filter.value());
    add_field(fields, "filters", {"a(sa(us))", std::move(offered)});
    if (current_filter) add_field(fields, "current_filter", current_filter->value());
    Body files;
    for (const auto& name : names) files.push_back(text(name + '\0', "ay"));
    add_field(fields, "files", {"aay", std::move(files)});
}

void PortalFiles::results(const Value& input, Body& fields) const {
    const auto* values = option(input, "uris", "as");
    const auto maximum = mode == Mode::save_multiple ? names.size() : (multiple ? 256U : 1U);
    if (!values || items(*values).empty() || items(*values).size() > maximum ||
        (mode == Mode::save_multiple && items(*values).size() != names.size()))
        throw std::runtime_error("invalid file selection count");
    Body uris;
    std::size_t bytes = 0;
    for (const auto& entry : items(*values)) {
        auto uri = file_uri(entry, bytes);
        uris.push_back(text(std::move(uri)));
    }
    add_field(fields, "uris", {"as", std::move(uris)});
    if (mode == Mode::open)
        if (const auto* value = option(input, "writable", "b")) add_field(fields, "writable", *value);
    if (const auto* value = option(input, "current_filter", "(sa(us))")) {
        auto filter = file_filter(*value, bytes);
        if (std::ranges::contains(filters, filter) || (current_filter && filter == *current_filter))
            add_field(fields, "current_filter", filter.value());
    }
}

PortalDialog::PortalDialog(const dbus::Event& event) : request(event.id) {
    const auto& args = event.arguments;
    std::size_t bytes = 0;
    if (event.interface == app_chooser) kind = Kind::application;
    else if (event.interface == file_chooser) kind = Kind::files;
    else if (event.interface == account) kind = Kind::account;
    else if (event.interface == launcher) kind = event.member == "RequestInstallToken" ? Kind::launcher_token : Kind::launcher;
    else if (event.interface == background) kind = Kind::background;
    else if (event.interface == wallpaper) kind = Kind::wallpaper;
    else if (event.interface == usb) kind = Kind::usb;
    else if (event.interface == printing) kind = Kind::print;
    else if (event.interface == screenshot) kind = event.member == "PickColor" ? Kind::color : Kind::screenshot;
    else kind = Kind::access;
    if (kind == Kind::launcher_token) {
        app = dialog_text(args[0], bytes, 255);
        return;
    }
    path = dialog_text(args[0], bytes, 1024);
    if (!path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid portal request identity");
    if (kind == Kind::background) {
        app = dialog_text(args[1], bytes, 255);
        title = dialog_text(args[2], bytes, 255);
        return;
    }
    app = dialog_text(args[kind == Kind::usb ? 2 : 1], bytes, 255);
    parent = dialog_text(args[kind == Kind::usb ? 1 : 2], bytes, 4096);
    const auto& options = args.back();
    if (const auto* value = option(options, "modal", "b")) modal = std::get<bool>(value->data);
    if (kind == Kind::wallpaper) {
        uri = file_uri(args[3], bytes);
        auto target = dialog_option(options, "set-on", bytes);
        if (target.empty()) target = "both";
        if (target != "background" && target != "lockscreen" && target != "both")
            throw std::runtime_error("invalid wallpaper target");
        const auto* preview = option(options, "show-preview", "b");
        details = dictionary({{"set-on", text(std::move(target))}, {"show-preview", {"b", preview && std::get<bool>(preview->data)}}});
    } else if (kind == Kind::usb) {
        if (items(args[3]).empty() || items(args[3]).size() > 64) throw std::runtime_error("expected 1..64 USB devices");
        Body devices;
        for (const auto& entry : items(args[3])) {
            const auto& fields = items(entry);
            const auto id = dialog_text(fields[0], bytes, 255);
            if (id.empty() || std::ranges::find(usb_devices, id, &UsbDevice::id) != usb_devices.end())
                throw std::runtime_error("invalid or duplicate USB device identity");
            const auto* writable = option(fields[2], "writable", "b");
            const bool write = writable && std::get<bool>(writable->data);
            usb_devices.push_back({id, write});
            devices.push_back({"(sa{sv}a{sv})", Body{text(id), fields[1], dictionary({{"writable", {"b", write}}})}});
        }
        details = dictionary({{"devices", {"a(sa{sv}a{sv})", std::move(devices)}}});
    } else if (kind == Kind::application) {
        applications = application_choices(args[3]);
        last_choice = dialog_option(options, "last_choice", bytes);
        content_type = dialog_option(options, "content_type", bytes);
        uri = dialog_option(options, "uri", bytes);
        filename = dialog_option(options, "filename", bytes);
        activation_token = dialog_option(options, "activation_token", bytes);
    } else if (kind == Kind::access) {
        title = dialog_text(args[3], bytes);
        subtitle = dialog_text(args[4], bytes);
        body = dialog_text(args[5], bytes);
        deny_label = dialog_option(options, "deny_label", bytes);
        grant_label = dialog_option(options, "grant_label", bytes);
        icon = dialog_option(options, "icon", bytes);
    } else if (kind == Kind::files) {
        title = dialog_text(args[3], bytes);
        files.emplace(event, bytes);
    } else if (kind == Kind::account) {
        body = dialog_option(options, "reason", bytes);
        details = dictionary({{"loading", {"b", true}}});
    } else if (kind == Kind::launcher) {
        title = dialog_text(args[3], bytes, 255);
        if (title.empty()) throw std::runtime_error("launcher requires a name");
        launcher_icon = serialized_icon(args[4], bytes);
        std::uint32_t type = 1;
        if (const auto* value = option(options, "launcher_type", "u")) type = static_cast<std::uint32_t>(integer(*value));
        if (type != 1 && type != 2) throw std::runtime_error("invalid launcher type");
        if (const auto* value = option(options, "editable_name", "b")) editable_name = std::get<bool>(value->data);
        auto target = dialog_option(options, "target", bytes);
        if (type == 2 && !(target.starts_with("https://") || target.starts_with("http://")))
            throw std::runtime_error("web launcher requires an HTTP or HTTPS target");
        details = dictionary({{"name", text(title)}, {"icon", launcher_icon}, {"launcher_type", number(type)},
            {"target", text(std::move(target))}, {"editable_name", {"b", editable_name}}, {"editable_icon", {"b", false}}});
    } else if (kind == Kind::print) {
        title = dialog_text(args[3], bytes, 255);
        print.emplace();
        auto& fields = std::get<Body>(details.data);
        for (const auto* key : {"has_current_page", "has_selected_pages"})
            if (const auto* value = option(options, key, "b")) add_field(fields, key, *value);
        if (const auto* value = option(options, "accept_label", "s"))
            add_field(fields, "accept_label", text(dialog_text(*value, bytes, 255)));
        if (const auto* formats = option(options, "supported_output_file_formats", "as")) {
            if (items(*formats).size() > 3 || !std::ranges::all_of(items(*formats), [](const auto& value) {
                return string(value) == "pdf" || string(value) == "ps" || string(value) == "svg";
            })) throw std::runtime_error("invalid print output format");
            add_field(fields, "supported_output_file_formats", *formats);
        }
        if (event.member == "PreparePrint") {
            print->settings = print_values(args[4], false); print->page = print_values(args[5], true);
        } else {
            print->document.emplace(std::get<dbus::FileDescriptor>(args[4].data));
        }
    } else if (kind == Kind::screenshot) {
        for (const auto* key : {"interactive", "permission_store_checked"})
            if (const auto* value = option(options, key, "b")) add_field(std::get<Body>(details.data), key, *value);
        if (const auto* target = option(options, "target", "u")) {
            if (integer(*target) != 1 && integer(*target) != 2 && integer(*target) != 4 && integer(*target) != 8)
                throw std::runtime_error("invalid screenshot target");
            add_field(std::get<Body>(details.data), "target", *target);
        }
    }
    if (kind == Kind::access || kind == Kind::files)
        if (const auto* value = option(options, "choices", "a(ssa(ss)s)")) choices = access_choices(*value, bytes);
}

Value PortalDialog::snapshot() const {
    auto options = dictionary({{"modal", {"b", modal}}});
    auto& fields = std::get<Body>(options.data);
    for (const auto& entry : items(details)) fields.push_back(entry);
    if (files) files->snapshot(fields);
    if (print) {
        add_field(fields, "settings", print->settings); add_field(fields, "page-setup", print->page);
        static const char* phases[] = {"loading", "choosing", "printing"};
        add_field(fields, "phase", text(phases[static_cast<unsigned>(print->phase)]));
        add_field(fields, "prepare", {"b", !print->document});
        Body printers;
        for (const auto& printer : print->printers) printers.push_back(dictionary({
            {"name", text(printer.name)}, {"description", text(printer.description)}, {"location", text(printer.location)},
            {"default", {"b", printer.default_printer}}}));
        add_field(fields, "printers", {"aa{sv}", std::move(printers)});
    }
    for (const auto& [name, value] : {std::pair{"last_choice", &last_choice}, {"content_type", &content_type},
        {"uri", &uri}, {"filename", &filename}, {"activation_token", &activation_token},
        {"deny_label", &deny_label}, {"grant_label", &grant_label}, {"icon", &icon}})
        if (!value->empty()) fields.push_back({"{sv}", Body{text(name), {"v", Body{text(*value)}}}});
    if (!choices.empty()) {
        Body offered;
        for (const auto& choice : choices) {
            Body entries;
            for (const auto& entry : choice.options) entries.push_back({"(ss)", Body{text(entry.id), text(entry.label)}});
            offered.push_back({"(ssa(ss)s)", Body{text(choice.id), text(choice.label),
                {"a(ss)", std::move(entries)}, text(choice.initial)}});
        }
        fields.push_back({"{sv}", Body{text("choices"), {"v", Body{{"a(ssa(ss)s)", std::move(offered)}}}}});
    }
    static const char* kinds[] = {"application", "access", "files", "account", "launcher", "print", "screenshot", "color",
        "background", "wallpaper", "usb", "launcher_token"};
    auto result = dictionary({{"id", number(token, "t")}, {"revision", number(revision, "t")},
        {"kind", text(kinds[static_cast<unsigned>(kind)])},
        {"app_id", text(app)}, {"request_path", text(path)}, {"parent_window", text(parent)}, {"options", std::move(options)}});
    auto& values = std::get<Body>(result.data);
    if (kind == Kind::application) {
        Body offered;
        for (const auto& app : applications) offered.push_back(text(app));
        values.push_back({"{sv}", Body{text("applications"), {"v", Body{{"as", std::move(offered)}}}}});
    } else {
        for (const auto& [name, value] : {std::pair{"title", &title}, {"subtitle", &subtitle}, {"body", &body}})
            values.push_back({"{sv}", Body{text(name), {"v", Body{text(*value)}}}});
    }
    return result;
}

Value PortalDialog::results(const Value& input) const {
    if (account_lookup) throw std::runtime_error("account information is still loading");
    if (kind == Kind::launcher_token || kind == Kind::wallpaper) return dictionary({});
    if (kind == Kind::background) {
        const auto* result = option(input, "result", "u");
        if (!result || integer(*result) > 2) throw std::runtime_error("background decision requires result 0, 1 or 2");
        return dictionary({{"result", *result}});
    }
    if (kind == Kind::usb) {
        const auto* devices = option(input, "devices", "a(sa{sv})");
        if (!devices || items(*devices).size() > usb_devices.size()) throw std::runtime_error("invalid USB device selection");
        Body selected;
        std::vector<std::string> seen;
        for (const auto& entry : items(*devices)) {
            const auto& fields = items(entry);
            const auto& id = string(fields[0]);
            const auto found = std::ranges::find(usb_devices, id, &UsbDevice::id);
            if (found == usb_devices.end() || std::ranges::contains(seen, id))
                throw std::runtime_error("USB selection contains an unavailable or duplicate device");
            const auto* writable = option(fields[1], "writable", "b");
            const bool write = writable && std::get<bool>(writable->data);
            if (write && !found->writable) throw std::runtime_error("USB selection escalates requested access");
            seen.push_back(id);
            selected.push_back({"(sa{sv})", Body{text(id), dictionary({{"writable", {"b", write}}})}});
        }
        return dictionary({{"devices", {"a(sa{sv})", std::move(selected)}}});
    }
    if (kind == Kind::color) {
        const auto* color = option(input, "color", "(ddd)");
        if (!color || !std::ranges::all_of(items(*color), [](const auto& channel) {
            const auto value = std::get<double>(channel.data);
            return std::isfinite(value) && value >= 0 && value <= 1;
        })) throw std::runtime_error("color requires RGB channels between zero and one");
        return dictionary({{"color", *color}});
    }
    if (kind == Kind::account) {
        Body fields;
        std::size_t bytes = 0;
        for (const auto* name : {"id", "name", "image"}) {
            const auto* value = option(input, name, "s");
            if (!value) throw std::runtime_error("account result requires id, name and image");
            add_field(fields, name, text(std::string_view(name) == "image" && !string(*value).empty() ?
                file_uri(*value, bytes) : dialog_text(*value, bytes)));
        }
        return {"a{sv}", std::move(fields)};
    }
    if (kind == Kind::launcher) {
        std::string name = title;
        if (editable_name) {
            std::size_t bytes = 0;
            name = dialog_option(input, "name", bytes);
            if (name.empty() || name.size() > 255) throw std::runtime_error("launcher requires a name within 255 bytes");
        }
        return dictionary({{"name", text(std::move(name))}, {"icon", launcher_icon}});
    }
    if (kind == Kind::application) {
        const auto* choice = option(input, "choice", "s");
        if (!choice || !std::ranges::contains(applications, string(*choice)))
            throw std::runtime_error("select an offered application");
        auto result = dictionary({{"choice", *choice}});
        if (const auto* token = option(input, "activation_token", "s")) {
            std::size_t bytes = 0;
            dialog_text(*token, bytes);
            std::get<Body>(result.data).push_back({"{sv}", Body{text("activation_token"), {"v", Body{*token}}}});
        }
        return result;
    }
    Body selected;
    if (!choices.empty()) {
        const auto* answers = option(input, "choices", "a(ss)");
        if (!answers) throw std::runtime_error("portal choice results are required");
        for (const auto& choice : choices) {
            const auto found = std::ranges::find_if(items(*answers),
                [&](const auto& answer) { return string(items(answer)[0]) == choice.id; });
            if (found == items(*answers).end() || !choice.accepts(string(items(*found)[1])))
                throw std::runtime_error("select an offered value for " + choice.id);
            selected.push_back(*found);
        }
    }
    auto result = dictionary({{"choices", {"a(ss)", std::move(selected)}}});
    if (files) files->results(input, std::get<Body>(result.data));
    return result;
}

void Portal::connect_pipewire() {
    if (loop) return;
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
    auto* new_loop = pw_loop_new(nullptr);
    if (!new_loop) throw std::runtime_error("cannot create PipeWire loop");
    pw_loop_enter(new_loop);
    pw_context* new_context = nullptr;
    pw_core* new_core = nullptr;
    try {
        new_context = pw_context_new(new_loop, nullptr, 0);
        if (!new_context) throw std::runtime_error("cannot create PipeWire context");
        new_core = pw_context_connect(new_context, nullptr, 0);
        if (!new_core) throw std::runtime_error("cannot connect to PipeWire");
    } catch (...) {
        if (new_context) pw_context_destroy(new_context);
        pw_loop_leave(new_loop); pw_loop_destroy(new_loop);
        throw;
    }
    loop = new_loop; context = new_context; core = new_core;
    pw_core_add_listener(core, &core_listener, &core_events, this);
}

PortalStream::PortalStream(Portal& owner, const PortalSource& source, bool cursor)
    : owner(owner), type(source.type), x(source.x), y(source.y), width(source.width), height(source.height), capture(owner.gui) {
    start_capture(capture, source.window, source.output, cursor, owner.fps);
    stream = pw_stream_new(owner.core, "Hyprworks ScreenCast",
        pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_MEDIA_ROLE, "Screen",
            PW_KEY_NODE_NAME, "hyprworks.screencast", PW_KEY_NODE_DESCRIPTION, source.title.c_str(), nullptr));
    if (!stream) throw std::runtime_error("cannot create PipeWire stream");
    pw_stream_add_listener(stream, &listener, &stream_events, this);
}

void PortalStream::publish(std::shared_ptr<Image> frame) {
    if (!image || image->width != frame->width || image->height != frame->height) {
        std::uint8_t storage[512];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        const spa_rectangle size{static_cast<std::uint32_t>(frame->width), static_cast<std::uint32_t>(frame->height)};
        const spa_fraction rate{static_cast<std::uint32_t>(owner.fps), 1};
        const spa_pod* params[] = {static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRA),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate)))};
        int result;
        if (!image)
            result = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                static_cast<pw_stream_flags>(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
        else result = pw_stream_update_params(stream, params, 1);
        if (result < 0) throw std::runtime_error("PipeWire format negotiation failed");
    }
    image = std::move(frame);
}

PortalStream::~PortalStream() {
    spa_hook_remove(&listener); pw_stream_destroy(stream);
    owner.stream_bytes -= reserved;
}

std::shared_ptr<PortalAccount> PortalAccount::start(int wake) {
    if (account_jobs.fetch_add(1) >= 8) {
        account_jobs.fetch_sub(1);
        throw std::runtime_error("account lookup limit reached");
    }
    std::shared_ptr<PortalAccount> job;
    try { job = std::make_shared<PortalAccount>(); }
    catch (...) { account_jobs.fetch_sub(1); throw; }
    job->wake_fd = fcntl(wake, F_DUPFD_CLOEXEC, 3);
    if (job->wake_fd < 0) throw std::runtime_error("cannot retain account lookup readiness");
    std::thread([job] {
        try {
            passwd record{}, *found = nullptr;
            std::array<char, 16384> buffer{};
            if (getpwuid_r(getuid(), &record, buffer.data(), buffer.size(), &found) || !found)
                job->failed = true;
            else {
                job->id = record.pw_name;
                job->name = record.pw_gecos ? record.pw_gecos : record.pw_name;
                if (const auto comma = job->name.find(','); comma != std::string::npos) job->name.resize(comma);
                job->failed = !g_utf8_validate(job->id.data(), static_cast<gssize>(job->id.size()), nullptr) ||
                    !g_utf8_validate(job->name.data(), static_cast<gssize>(job->name.size()), nullptr);
            }
        } catch (...) { job->failed = true; }
        job->done.store(true, std::memory_order_release);
        const std::uint64_t one = 1;
        while (write(job->wake_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }).detach();
    return job;
}
PortalAccount::~PortalAccount() {
    if (wake_fd >= 0) close(wake_fd);
    account_jobs.fetch_sub(1);
}

Portal::Portal(Gui& gui, int fps, std::string directory, PortalAppearance appearance, PortalLockdown restrictions)
    : gui(gui), fps(fps), screenshots(std::move(directory)), appearance(appearance), restrictions(restrictions) {
    sessions.reserve(8);
    dialogs.reserve(16);
    inhibitors.reserve(16);
    notifications.reserve(32); activations.reserve(16); results.reserve(16); failures.reserve(32);
    ssize_t count;
    do { count = getrandom(&next_token, sizeof(next_token), 0); } while (count < 0 && errno == EINTR);
    if (count != sizeof(next_token)) throw std::runtime_error("cannot allocate portal identity namespace");
    next_token >>= 1;
    require(bus.start(false));
    require(bus.export_interface(path, screencast,
        {{"CreateSession", "oosa{sv}", "ua{sv}"}, {"SelectSources", "oosa{sv}", "ua{sv}"},
         {"Start", "oossa{sv}", "ua{sv}"}}, {},
        {{"version", number(6), true}, {"AvailableSourceTypes", number(0), false},
         {"AvailableCursorModes", number(3), true}}, request_timeout));
    require(bus.export_interface(path, settings,
        {{"Read", "ss", "v"}, {"ReadAll", "as", "a{sa{sv}}"}}, {{"SettingChanged", "ssv"}},
        {{"version", number(1), true}}, std::chrono::seconds(5)));
    require(bus.export_interface(path, app_chooser,
        {{"ChooseApplication", "ossasa{sv}", "ua{sv}"}, {"UpdateChoices", "oas", ""}}, {},
        {{"version", number(2), true}}, request_timeout));
    require(bus.export_interface(path, access, {{"AccessDialog", "osssssa{sv}", "ua{sv}"}}, {}, {}, request_timeout));
    require(bus.export_interface(path, file_chooser,
        {{"OpenFile", "osssa{sv}", "ua{sv}"}, {"SaveFile", "osssa{sv}", "ua{sv}"}, {"SaveFiles", "osssa{sv}", "ua{sv}"}},
        {}, {{"version", number(4), true}}, request_timeout));
    require(bus.export_interface(path, global_shortcuts,
        {{"CreateSession", "oosa{sv}", "ua{sv}"}, {"BindShortcuts", "ooa(sa{sv})sa{sv}", "ua{sv}"},
         {"ListShortcuts", "oo", "ua{sv}"}},
        {{"Activated", "osta{sv}"}, {"Deactivated", "osta{sv}"}, {"ShortcutsChanged", "oa(sa{sv})"}},
        {{"version", number(1), true}}, request_timeout));
    require(bus.export_interface(path, input_capture,
        {{"CreateSession2", "osa{sv}", "a{sv}"},
         {"Start", "oossa{sv}", "ua{sv}"}, {"GetZones", "oosa{sv}", "ua{sv}"},
         {"SetPointerBarriers", "oosa{sv}aa{sv}u", "ua{sv}"}, {"Enable", "osa{sv}", "ua{sv}"},
         {"Disable", "osa{sv}", "ua{sv}"}, {"Release", "osa{sv}", "ua{sv}"}, {"ConnectToEIS", "osa{sv}", "h"}},
        {{"Activated", "oa{sv}"}, {"Deactivated", "oa{sv}"}, {"Disabled", "oa{sv}"}, {"ZonesChanged", "oa{sv}"}},
        {{"version", number(2), true}, {"SupportedCapabilities", number(gui.input_capture_manager ? 3 : 0), false}}, request_timeout));
    require(bus.export_interface(path, inhibit,
        {{"Inhibit", "ossua{sv}", ""}, {"CreateMonitor", "ooss", "u"}, {"QueryEndResponse", "o", ""}},
        {{"StateChanged", "oa{sv}"}}, {}, request_timeout));
    (void)login.start();
    require(bus.export_interface(path, account, {{"GetUserInformation", "ossa{sv}", "ua{sv}"}}, {},
        {{"version", number(1), true}}, request_timeout));
    require(bus.export_interface(path, launcher,
        {{"PrepareInstall", "osssva{sv}", "ua{sv}"}, {"RequestInstallToken", "sa{sv}", "u"}}, {},
        {{"version", number(1), true}, {"SupportedLauncherTypes", number(3), true}}, request_timeout));
    require(bus.export_interface(path, background,
        {{"GetAppState", "", "a{sv}"}, {"NotifyBackground", "oss", "ua{sv}"}},
        {{"RunningApplicationsChanged", ""}}, {}, request_timeout));
    require(bus.export_interface(path, wallpaper, {{"SetWallpaperURI", "osssa{sv}", "u"}}, {}, {}, request_timeout));
    require(bus.export_interface(path, usb, {{"AcquireDevices", "ossa(sa{sv}a{sv})a{sv}", "ua{sv}"}}, {},
        {{"version", number(1), true}}, request_timeout));
    require(bus.export_interface(path, clipboard,
        {{"RequestClipboard", "oa{sv}", ""}, {"SetSelection", "oa{sv}", ""}, {"SelectionWrite", "ou", "h"},
         {"SelectionWriteDone", "oub", ""}, {"SelectionRead", "os", "h"}},
        {{"SelectionOwnerChanged", "oa{sv}"}, {"SelectionTransfer", "osu"}},
        {{"version", number(1), true}}, std::chrono::seconds(10)));
    require(bus.export_interface(path, remote_desktop,
        {{"CreateSession", "oosa{sv}", "ua{sv}"}, {"SelectDevices", "oosa{sv}", "ua{sv}"},
         {"Start", "oossa{sv}", "ua{sv}"}, {"ConnectToEIS", "osa{sv}", "h"}}, {},
        {{"version", number(2), true}, {"AvailableDeviceTypes", number(0), false}}, request_timeout));
    std::vector<dbus::Property> properties;
    const auto values = restrictions.values();
    for (std::size_t i = 0; i < lockdown_keys.size(); ++i)
        properties.push_back({lockdown_keys[i], {"b", values[i]}, false});
    require(bus.export_interface(path, lockdown, {}, {}, properties, std::chrono::seconds(5)));
    require(bus.export_interface(path, notification,
        {{"AddNotification", "ssa{sv}", ""}, {"RemoveNotification", "ss", ""}}, {{"ActionInvoked", "sssav"}},
        {{"version", number(1), true}}, std::chrono::seconds(5)));
    require(bus.export_interface(path, email, {{"ComposeEmail", "ossa{sv}", "ua{sv}"}}, {},
        {{"version", number(4), true}}, request_timeout));
    require(bus.export_interface(path, printing,
        {{"PreparePrint", "osssa{sv}a{sv}a{sv}", "ua{sv}"}, {"Print", "osssha{sv}", "ua{sv}"}}, {},
        {{"version", number(3), true}}, request_timeout));
    require(bus.export_interface(path, screenshot,
        {{"Screenshot", "ossa{sv}", "ua{sv}"}, {"PickColor", "ossa{sv}", "ua{sv}"}}, {},
        {{"version", number(3), true}, {"AvailableTargets", number(0), false}}, request_timeout));
    require(bus.subscribe(std::string("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='") + frontend_name + "'"));
    frontend_query = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetNameOwner", {text(frontend_name)}, std::chrono::seconds(5)}));
    start_windows(gui);
    emails.reserve(4);
    print_jobs.reserve(4); print_tokens.reserve(16);
    handle->portal = this;
}

Portal::~Portal() {
    stop();
    print_jobs.clear();
    if (core) { spa_hook_remove(&core_listener); pw_core_disconnect(core); }
    if (context) pw_context_destroy(context);
    if (loop) { pw_loop_leave(loop); pw_loop_destroy(loop); }
}

void Portal::stop() {
    if (handle->closed) return;
    handle->closed = true;
    handle->portal = nullptr;
    ++handle->generation;
    unref(gui.owner.lua, handle->on_change); unref(gui.owner.lua, handle->handle);
    while (!sessions.empty()) close_session(0, 1);
    while (!dialogs.empty()) (void)close_dialog(0, 1);
    while (!inhibitors.empty()) close_inhibitor(0);
    for (auto& item : emails) close_email(*item);
    emails.clear();
    for (auto& job : print_jobs) job->cancelled = true;
    for (auto& job : screenshots.jobs) job->cancelled = true;
    notifications.clear(); activations.clear(); results.clear(); print_tokens.clear();
    login.stop();
    bus.stop();
}

bool Portal::stopped() const {
    return std::ranges::all_of(print_jobs, [](const auto& job) { return job->done.load(std::memory_order_acquire); }) &&
        std::ranges::all_of(screenshots.jobs, [](const auto& job) { return job->done.load(std::memory_order_acquire); });
}

void Portal::close_email(PortalEmail& email) {
    email.launch.cancel();
    if (!email.request) return;
    (void)bus.reply(email.request, response(1)); email.request = 0;
    (void)bus.unexport(email.path, request_interface);
}

void Portal::close_inhibitor(std::size_t index) {
    const auto& inhibitor = inhibitors[index];
    if (inhibitor.action) {
        if (inhibitor.acquired) (void)login.release(inhibitor.action);
        else (void)login.cancel(inhibitor.action);
    }
    if (inhibitor.request) (void)bus.error(inhibitor.request, "org.freedesktop.portal.Error.Cancelled", "Inhibitor closed");
    (void)bus.unexport(inhibitor.path, request_interface);
    inhibitors.erase(inhibitors.begin() + static_cast<std::ptrdiff_t>(index));
    changed = true;
}

void Portal::close_session(std::size_t index, std::uint32_t code, std::string_view error) {
    auto& session = sessions[index];
    if (!error.empty()) {
        if (failures.size() == 32) failures.erase(failures.begin());
        failures.push_back({session.token, std::string(error)});
    }
    if (session.request) (void)bus.reply(session.request, response(code));
    if (!session.request_path.empty()) (void)bus.unexport(session.request_path, request_interface);
    (void)bus.emit(session.path, session_interface, "Closed", {}, frontend);
    (void)bus.unexport(session.path, session_interface);
    sessions.erase(sessions.begin() + static_cast<std::ptrdiff_t>(index));
    changed = true;
}

std::expected<void, std::string> Portal::close_dialog(std::size_t index, std::uint32_t code, Value results) {
    const auto& dialog = dialogs[index];
    if (code) screenshots.cancel(dialog.token);
    for (auto& job : print_jobs) if (job->token == dialog.token) { job->cancelled = true; job->token = 0; }
    const bool simple = dialog.kind == PortalDialog::Kind::launcher_token || dialog.kind == PortalDialog::Kind::wallpaper;
    if (dialog.kind == PortalDialog::Kind::background && code) results = dictionary({{"result", number(0)}});
    const auto replied = bus.reply(dialog.request, simple ? Body{number(code)} : Body{number(code), std::move(results)});
    if (!dialog.path.empty()) (void)bus.unexport(dialog.path, request_interface);
    dialogs.erase(dialogs.begin() + static_cast<std::ptrdiff_t>(index));
    changed = true;
    return replied;
}

void Portal::refresh_sources() {
    const auto devices = gui.seats.empty() ? 0U : (gui.virtual_keyboard ? 1U : 0U) | (gui.virtual_pointer ? 2U : 0U);
    if (devices != available_devices) {
        require(bus.set_property(path, remote_desktop, "AvailableDeviceTypes", number(devices)));
        available_devices = devices;
    }
    std::vector<PortalSource> next;
    std::size_t text_bytes = 0;
    const auto add = [&](PortalSource source) {
        const auto bytes = source.id.size() + source.title.size() + source.app_id.size();
        if (next.size() == 512 || bytes > 2 * 1024 * 1024 - text_bytes) return;
        text_bytes += bytes;
        next.push_back(std::move(source));
    };
    std::uint32_t available = 0;
    if (gui.capture_manager && gui.output_capture_manager) {
        available |= 1;
        for (const auto& output : gui.outputs) if (output->ready)
            add({"output:" + std::to_string(output->id), output->state.description.empty() ? output->state.name : output->state.description,
                {}, {}, 1, output->id, output->state.x, output->state.y, output->state.width, output->state.height});
    }
    if (gui.capture_manager && gui.windows->capture_sources) {
        available |= 2;
        if (gui.windows->records) for (const auto& window : *gui.windows->records) {
            if (next.size() == 512) break;
            if (!window.mapped) continue;
            if (std::ranges::none_of(gui.windows->targets, [&](const auto& target) { return target->id == window.capture_id; })) continue;
            add({"window:" + window.id, window.title, window.id, window.app_class, 2, 0, 0, 0, window.width, window.height});
        }
    }
    if (available != types) {
        require(bus.set_property(path, screencast, "AvailableSourceTypes", number(available)));
        require(bus.set_property(path, screenshot, "AvailableTargets", number(((available & 1) ? 5U : 0U) | ((available & 2) ? 10U : 0U))));
        types = available;
    }
    if (next == sources) return;
    if (revision == UINT64_MAX) throw std::runtime_error("portal source revisions exhausted");
    ++revision; sources = std::move(next); changed = true;
}

Body Portal::snapshot() const {
    Body requests, offered, pending;
    for (const auto& session : sessions) {
        static const char* phases[] = {"created", "selected", "choosing", "starting", "streaming"};
        requests.push_back(dictionary({{"id", number(session.token, "t")}, {"app_id", text(session.app)},
            {"kind", text(session.kind == PortalSession::Kind::screen ? "screen" :
                session.kind == PortalSession::Kind::shortcuts ? "shortcuts" :
                session.kind == PortalSession::Kind::input ? "input" :
                session.kind == PortalSession::Kind::remote ? "remote" : "monitor")},
            {"revision", number(1, "t")}, {"capabilities", number(session.types)},
            {"session_path", text(session.path)}, {"request_path", text(session.request_path)},
            {"parent_window", text(session.parent)}, {"phase", text(phases[static_cast<unsigned>(session.phase)])},
            {"types", number(session.types)}, {"multiple", {"b", session.multiple}},
            {"clipboard_requested", {"b", session.clipboard_requested}},
            {"persist_mode", number(session.requested_persistence)}}));
        if (session.restore_data) add_field(std::get<Body>(requests.back().data), "restore_data", *session.restore_data);
        if (session.requested_devices) add_field(std::get<Body>(requests.back().data), "devices", number(*session.requested_devices));
    }
    for (const auto& source : sources)
        offered.push_back(dictionary({{"id", text(source.id)}, {"title", text(source.title)},
            {"app_id", text(source.app_id)}, {"type", number(source.type)},
            {"output", number(source.output)}, {"window", text(source.window)},
            {"x", {"i", std::int64_t(source.x)}}, {"y", {"i", std::int64_t(source.y)}},
            {"width", {"i", std::int64_t(source.width)}}, {"height", {"i", std::int64_t(source.height)}}}));
    for (const auto& dialog : dialogs) pending.push_back(dialog.snapshot());
    for (const auto& inhibitor : inhibitors) pending.push_back(dictionary({
        {"id", number(inhibitor.token, "t")}, {"kind", text("inhibitor")}, {"app_id", text(inhibitor.app)},
        {"request_path", text(inhibitor.path)}, {"reason", text(inhibitor.reason)},
        {"flags", number(inhibitor.flags)}, {"acquired", {"b", inhibitor.acquired}}}));
    for (const auto& notification : notifications) pending.push_back(notification.snapshot());
    return {number(revision, "t"), {"aa{sv}", std::move(requests)},
        {"aa{sv}", std::move(offered)}, {"aa{sv}", std::move(pending)}};
}

void Portal::method(const dbus::Event& event) {
    if (frontend.empty() || event.sender != frontend) throw std::runtime_error("caller does not own the desktop portal name");
    if (event.interface == settings) settings_method(event);
    else if (event.interface == global_shortcuts) shortcuts_method(event);
    else if (event.interface == input_capture) input_method(event);
    else if (event.interface == clipboard) clipboard_method(event);
    else if (event.interface == remote_desktop) remote_method(event);
    else if (event.interface == inhibit) inhibit_method(event);
    else if (event.interface == notification) notification_method(event);
    else if (event.interface == email) email_method(event);
    else if (event.interface == printing) print_method(event);
    else if (event.interface == app_chooser || event.interface == access || event.interface == file_chooser ||
        event.interface == account || event.interface == launcher || event.interface == screenshot ||
        event.interface == background || event.interface == wallpaper || event.interface == usb) dialog_method(event);
    else if (event.interface == request_interface || event.interface == session_interface) {
        const bool request = event.interface == request_interface;
        for (std::size_t i = 0; i < sessions.size(); ++i) {
            if ((request ? sessions[i].request_path : sessions[i].path) == event.path) {
                require(bus.reply(event.id, {}));
                close_session(i, 1);
                return;
            }
        }
        for (std::size_t i = 0; i < dialogs.size(); ++i) {
            if (dialogs[i].path == event.path) {
                require(bus.reply(event.id, {}));
                (void)close_dialog(i, 1);
                return;
            }
        }
        for (std::size_t i = 0; i < inhibitors.size(); ++i) if (inhibitors[i].path == event.path) {
            require(bus.reply(event.id, {})); close_inhibitor(i); return;
        }
        for (auto& email : emails) if (email->request && email->path == event.path) {
            require(bus.reply(event.id, {})); close_email(*email); return;
        }
        throw std::runtime_error("portal handle is closed");
    } else screencast_method(event);
}

void Portal::set_appearance(const PortalAppearance& next) {
    if (next.color_scheme > 2 || next.contrast > 1 || next.reduced_motion > 1 ||
        (next.accent != std::array<double, 3>{-1, -1, -1} &&
         !std::ranges::all_of(next.accent, [](double value) { return value >= 0 && value <= 1; })))
        throw std::runtime_error("invalid portal appearance values");
    const std::array changes{next.color_scheme != appearance.color_scheme, next.accent != appearance.accent,
        next.contrast != appearance.contrast, next.reduced_motion != appearance.reduced_motion};
    appearance = next;
    for (unsigned i = 0; i < changes.size(); ++i)
        if (changes[i]) appearance_changed |= 1U << i;
    changed |= appearance_changed != 0;
}

void Portal::set_lockdown(const PortalLockdown& next) {
    const auto values = next.values();
    const std::array fields{&restrictions.printing, &restrictions.save_to_disk, &restrictions.application_handlers,
        &restrictions.location, &restrictions.camera, &restrictions.microphone, &restrictions.sound_output};
    for (std::size_t i = 0; i < lockdown_keys.size(); ++i) {
        if (*fields[i] == values[i]) continue;
        require(bus.set_property(path, lockdown, lockdown_keys[i], {"b", values[i]}));
        *fields[i] = values[i];
        changed = true;
    }
}

void Portal::dismiss(std::uint64_t token) {
    const auto notification = std::ranges::find(notifications, token, &PortalNotification::token);
    if (notification != notifications.end()) {
        notifications.erase(notification); changed = true; return;
    }
    const auto inhibitor = std::ranges::find(inhibitors, token, &PortalInhibitor::token);
    if (inhibitor != inhibitors.end()) {
        close_inhibitor(static_cast<std::size_t>(inhibitor - inhibitors.begin()));
        return;
    }
    const auto dialog = std::ranges::find(dialogs, token, &PortalDialog::token);
    if (dialog != dialogs.end()) {
        require(close_dialog(static_cast<std::size_t>(dialog - dialogs.begin()), 1));
        return;
    }
    const auto found = std::ranges::find(sessions, token, &PortalSession::token);
    if (found == sessions.end()) throw std::runtime_error("portal request is no longer active");
    close_session(static_cast<std::size_t>(found - sessions.begin()), 1);
}

void Portal::choose(std::uint64_t token, std::uint64_t source_revision, const std::vector<std::string>& selected, std::uint32_t persistence) {
    const auto found = std::ranges::find(sessions, token, &PortalSession::token);
    if (found == sessions.end()) throw std::runtime_error("portal request is no longer active");
    auto& session = *found;
    if ((session.kind != PortalSession::Kind::screen && session.kind != PortalSession::Kind::remote) ||
        session.phase != PortalSession::Phase::choosing || source_revision != revision)
        throw std::runtime_error("selection is stale; refresh the source list");
    if ((selected.empty() && session.kind == PortalSession::Kind::screen) || selected.size() > (session.multiple ? 4U : 1U))
        throw std::runtime_error("select one source, or up to four when multiple sources are allowed");
    if (persistence > session.requested_persistence) throw std::runtime_error("persistence exceeds the application's request");
    std::vector<const PortalSource*> chosen;
    std::vector<std::string> restore_outputs;
    for (const auto& choice : selected) {
        const auto source = std::ranges::find(sources, choice, &PortalSource::id);
        if (source == sources.end() || !(session.types & source->type)) throw std::runtime_error("source is unavailable");
        if (session.kind == PortalSession::Kind::remote && source->type != 1)
            throw std::runtime_error("remote desktop sharing requires monitor sources");
        if (!std::ranges::contains(chosen, &*source)) chosen.push_back(&*source);
    }
    if (persistence) for (const auto* source : chosen) {
        if (source->type != 1) throw std::runtime_error("persistent screen sharing requires monitor sources");
        const auto output = std::ranges::find_if(gui.outputs, [&](const auto& value) { return value->id == source->output; });
        if (output == gui.outputs.end() || (*output)->state.name.empty()) throw std::runtime_error("monitor identity is unavailable");
        restore_outputs.push_back((*output)->state.name);
    }
    if (!chosen.empty()) connect_pipewire();
    std::vector<std::unique_ptr<PortalStream>> streams;
    for (const auto* source : chosen)
        streams.push_back(std::make_unique<PortalStream>(*this, *source, session.cursor == 2));
    session.streams = std::move(streams); session.phase = PortalSession::Phase::starting;
    session.persistence = persistence; session.restore_outputs = std::move(restore_outputs);
    session.deadline = Clock::now() + std::chrono::seconds(10); changed = true;
}

void Portal::settings_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto values = appearance.values();
    if (event.member == "Read") {
        for (std::size_t i = 0; i < appearance_keys.size(); ++i)
            if (string(args[0]) == appearance_namespace && string(args[1]) == appearance_keys[i]) {
                require(bus.reply(event.id, {{"v", Body{values[i]}}})); return;
            }
        require(bus.error(event.id, "org.freedesktop.portal.Error.NotFound", "Requested setting not found"));
        return;
    }
    const auto& patterns = items(args[0]);
    const bool matches = patterns.empty() || std::ranges::any_of(patterns, [](const auto& value) {
        const std::string_view pattern = string(value);
        return pattern.empty() || pattern == appearance_namespace ||
            (pattern.ends_with('*') && appearance_namespace.starts_with(pattern.substr(0, pattern.size() - 1)));
    });
    Body namespaces;
    if (matches) {
        Body entries;
        for (std::size_t i = 0; i < appearance_keys.size(); ++i)
            entries.push_back({"{sv}", Body{text(appearance_keys[i]), {"v", Body{values[i]}}}});
        namespaces.push_back({"{sa{sv}}", Body{text(std::string(appearance_namespace)), {"a{sv}", std::move(entries)}}});
    }
    require(bus.reply(event.id, {{"a{sa{sv}}", std::move(namespaces)}}));
}

void Portal::dialog_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.interface == background && event.member == "GetAppState") {
        if (gui.windows->phase != WindowCatalog::Phase::ready || !gui.windows->records)
            throw std::runtime_error("application window state is unavailable");
        std::map<std::string, std::uint32_t> apps;
        for (const auto& window : *gui.windows->records)
            if (window.mapped && !window.app_class.empty())
                apps[window.app_class] = std::max(apps[window.app_class], window.focused ? 2U : 1U);
        Body values;
        for (const auto& [app, state] : apps) add_field(values, app, number(state));
        require(bus.reply(event.id, {{"a{sv}", std::move(values)}}));
        return;
    }
    if (event.member == "UpdateChoices") {
        const auto found = std::ranges::find(dialogs, string(args[0]), &PortalDialog::path);
        if (found == dialogs.end() || found->kind != PortalDialog::Kind::application)
            throw std::runtime_error("application request is no longer active");
        auto next = application_choices(args[1]);
        if (found->revision == UINT64_MAX) throw std::runtime_error("portal request revisions exhausted");
        require(bus.reply(event.id, {}));
        found->applications = std::move(next);
        ++found->revision; changed = true;
        return;
    }
    if (dialogs.size() >= 16 || next_token == UINT64_MAX) throw std::runtime_error("portal dialog capacity reached");
    PortalDialog dialog(event);
    if (dialog.kind == PortalDialog::Kind::account) dialog.account_lookup = PortalAccount::start(gui.owner.wake_fd);
    dialog.token = ++next_token;
    if (!dialog.path.empty())
        require(bus.export_interface(dialog.path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
    dialogs.push_back(std::move(dialog));
    changed = true;
}

void Portal::respond(std::uint64_t token, std::uint64_t decision_revision, std::uint32_t code, const Value& input) {
    if (code > 2) throw std::runtime_error("invalid portal response code");
    const auto session = std::ranges::find(sessions, token, &PortalSession::token);
    if (session != sessions.end() && session->kind == PortalSession::Kind::remote) {
        if (session->phase != PortalSession::Phase::choosing || decision_revision != 1)
            throw std::runtime_error("remote desktop decision is stale");
        if (code) { close_session(static_cast<std::size_t>(session - sessions.begin()), code); return; }
        if (screen_locked || (gui.session_lock && gui.session_lock->active()))
            throw std::runtime_error("remote desktop is unavailable while the session is locked");
        const auto* devices = option(input, "devices", "u");
        if (!devices || !integer(*devices) || (integer(*devices) & ~*session->requested_devices))
            throw std::runtime_error("remote desktop decision must select requested devices");
        const auto* clipboard = option(input, "clipboard_enabled", "b");
        const bool enabled = clipboard && std::get<bool>(clipboard->data);
        if (enabled && (!session->clipboard_requested || !gui.data_control))
            throw std::runtime_error("clipboard access was not requested or is unavailable");
        std::vector<std::string> selected;
        if (const auto* sources = option(input, "sources", "as"))
            for (const auto& source : items(*sources)) selected.push_back(string(source));
        const auto* source_revision = option(input, "source_revision", "t");
        if (!selected.empty() && !source_revision) throw std::runtime_error("remote desktop selection requires a source revision");
        const auto* persistence = option(input, "persist_mode", "u");
        auto remote = std::make_unique<PortalRemote>(*this, static_cast<std::uint32_t>(integer(*devices)));
        choose(token, source_revision ? integer(*source_revision) : revision, selected,
            persistence ? static_cast<std::uint32_t>(integer(*persistence)) : 0);
        session->remote = std::move(remote); session->clipboard_granted = enabled;
        return;
    }
    if (session != sessions.end() && session->kind == PortalSession::Kind::input) {
        if (session->phase != PortalSession::Phase::choosing || decision_revision != 1)
            throw std::runtime_error("input capture decision is stale");
        if (code != 0) {
            close_session(static_cast<std::size_t>(session - sessions.begin()), code);
        } else {
            const auto* clipboard = option(input, "clipboard_enabled", "b");
            const bool enabled = clipboard && std::get<bool>(clipboard->data);
            if (enabled && (!session->clipboard_requested || !gui.data_control))
                throw std::runtime_error("clipboard access was not requested or is unavailable");
            auto input = std::make_unique<PortalInput>(*this, session->path, session->types);
            require(bus.reply(session->request, {number(0), dictionary({{"capabilities", number(session->types)},
                {"clipboard_enabled", {"b", enabled}}})}));
            session->clipboard_granted = enabled;
            session->input = std::move(input); session->request = 0;
            require(bus.unexport(session->request_path, request_interface)); session->request_path.clear();
            session->phase = PortalSession::Phase::streaming; session->deadline.reset(); changed = true;
        }
        return;
    }
    const auto found = std::ranges::find(dialogs, token, &PortalDialog::token);
    if (found == dialogs.end()) throw std::runtime_error("portal dialog is no longer active");
    if (decision_revision != found->revision) throw std::runtime_error("portal dialog response is stale");
    if (code == 0 && found->print) {
        print_decision(*found, input); return;
    }
    if (code == 0 && found->kind == PortalDialog::Kind::screenshot) {
        if (lookup_option(found->details, "saving")) throw std::runtime_error("screenshot decision is no longer pending");
        const auto* image = option(input, "image", "h");
        if (!image) throw std::runtime_error("screenshot decision requires an image descriptor");
        screenshots.admit(found->token, std::get<dbus::FileDescriptor>(image->data), gui.owner.wake_fd);
        ++found->revision;
        add_field(std::get<Body>(found->details.data), "saving", {"b", true});
        changed = true;
        return;
    }
    auto results = code == 0 ? found->results(input) : dictionary({});
    require(close_dialog(static_cast<std::size_t>(found - dialogs.begin()), code, std::move(results)));
}

PortalSession& Portal::create_session(const std::string& session_path, const std::string& app, PortalSession::Kind kind) {
    if (!session_path.starts_with("/org/freedesktop/portal/desktop/session/") ||
        session_path.size() > 1024 || app.size() > 255)
        throw std::runtime_error("invalid portal session identity");
    if (sessions.size() >= 8 || next_token == UINT64_MAX) throw std::runtime_error("portal session capacity reached");
    PortalSession session;
    session.kind = kind; session.path = session_path; session.app = app; session.token = ++next_token;
    session.deadline = Clock::now() + request_timeout;
    require(bus.export_interface(session_path, session_interface, {{"Close", "", ""}}, {{"Closed", ""}},
        {{"version", number(1), true}}, request_timeout));
    sessions.push_back(std::move(session)); changed = true;
    return sessions.back();
}

Value PortalSession::Shortcuts::value() const {
    Body values;
    for (const auto& shortcut : bindings)
        values.push_back({"(sa{sv})", Body{text(shortcut.id), dictionary({
            {"description", text(shortcut.description)}, {"trigger_description", text(shortcut.trigger_description)}})}});
    return {"a(sa{sv})", std::move(values)};
}

void Portal::refresh_zones() {
    std::vector<Zone> next;
    for (const auto& output : gui.outputs) {
        if (!output->ready || !output->state.logical) continue;
        const auto& state = output->state;
        next.push_back({state.x, state.y, state.width, state.height});
    }
    if (next == zones) return;
    if (zone_set == UINT32_MAX) throw std::runtime_error("input capture zone generations exhausted");
    const auto old_set = zone_set++;
    zones = std::move(next);
    for (auto& session : sessions) if (session.input) {
        auto& input = *session.input;
        hyprland_input_capture_v1_disable(input.native); input.enabled = false;
        input.activation.reset(); session.clipboard.reset();
        hyprland_input_capture_v1_clear_barriers(input.native);
        require(bus.emit(path, input_capture, "ZonesChanged",
            {text(session.path, "o"), dictionary({{"zone_set", number(old_set)}})}, frontend));
    }
}

void Portal::inhibit_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.member == "CreateMonitor") {
        auto& session = create_session(string(args[1]), string(args[2]), PortalSession::Kind::monitor);
        const auto replied = bus.reply(event.id, {number(0)});
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        session.deadline.reset(); session.phase = PortalSession::Phase::streaming; monitor_dirty = true;
        return;
    }
    if (event.member == "QueryEndResponse") {
        const auto found = std::ranges::find(sessions, string(args[0]), &PortalSession::path);
        if (found == sessions.end() || found->kind != PortalSession::Kind::monitor)
            throw std::runtime_error("unknown session monitor");
        require(bus.reply(event.id, {}));
        return;
    }
    if (inhibitors.size() == 16 || next_token == UINT64_MAX) throw std::runtime_error("portal inhibitor capacity reached");
    std::size_t bytes = 0;
    PortalInhibitor inhibitor;
    inhibitor.path = dialog_text(args[0], bytes, 1024);
    inhibitor.app = dialog_text(args[1], bytes, 255);
    if (!inhibitor.path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid inhibitor request identity");
    inhibitor.flags = static_cast<std::uint32_t>(integer(args[3]));
    if (!inhibitor.flags || (inhibitor.flags & ~15U)) throw std::runtime_error("invalid inhibition flags");
    inhibitor.reason = dialog_option(args[4], "reason", bytes);
    inhibitor.token = ++next_token; inhibitor.request = event.id;
    std::string what;
    if (inhibitor.flags & 4) what = "sleep";
    if (inhibitor.flags & 8) what += what.empty() ? "idle" : ":idle";
    require(bus.export_interface(inhibitor.path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
    try {
        if (!what.empty()) inhibitor.action = require(login.inhibit(what, inhibitor.app.empty() ? "Portal application" : inhibitor.app,
            inhibitor.reason.empty() ? "Application requested inhibition" : inhibitor.reason, "block"));
        else {
            require(bus.reply(event.id, {})); inhibitor.request = 0; inhibitor.acquired = true;
        }
    } catch (...) { (void)bus.unexport(inhibitor.path, request_interface); throw; }
    inhibitors.push_back(std::move(inhibitor)); changed = true;
}

void Portal::notification_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto found = std::ranges::find_if(notifications, [&](const auto& old) {
        return old.app == string(args[0]) && old.id == string(args[1]);
    });
    if (event.member == "RemoveNotification") {
        require(bus.reply(event.id, {}));
        if (found != notifications.end()) { notifications.erase(found); changed = true; }
        return;
    }
    if ((found == notifications.end() && notifications.size() == 32) || next_token == UINT64_MAX)
        throw std::runtime_error("portal notification capacity reached");
    PortalNotification next(event);
    next.token = ++next_token;
    require(bus.reply(event.id, {}));
    if (found == notifications.end()) notifications.push_back(std::move(next));
    else *found = std::move(next);
    changed = true;
}

std::uint64_t Portal::notification_action(std::uint64_t notification_token, std::size_t index, std::string token) {
    const auto found = std::ranges::find(notifications, notification_token, &PortalNotification::token);
    if (found == notifications.end() || index >= found->actions.size())
        throw std::runtime_error("notification action is stale");
    if (token.size() > 4096 || token.contains('\0') ||
        !g_utf8_validate(token.data(), static_cast<gssize>(token.size()), nullptr))
        throw std::runtime_error("invalid activation token");
    if (activations.size() + results.size() >= 16 || next_token == UINT64_MAX)
        throw std::runtime_error("notification activation limit reached; consume completed results");
    const auto id = ++next_token;
    auto platform = dictionary({});
    if (!token.empty()) add_field(std::get<Body>(platform.data), "activation-token", text(token));
    const auto& action = found->actions[index];
    if (action.id.starts_with("app.")) {
        std::string app_path = "/" + found->app;
        for (auto& character : app_path) {
            if (character == '.') character = '/';
            else if (character == '-') character = '_';
        }
        const auto call = require(bus.call({found->app, app_path, "org.freedesktop.Application", "ActivateAction",
            {text(action.id.substr(4)), {"av", action.parameter}, std::move(platform)}, std::chrono::seconds(5)}));
        activations.push_back({call, id});
    } else {
        auto parameters = action.parameter;
        parameters.push_back({"v", Body{std::move(platform)}});
        require(bus.emit(path, notification, "ActionInvoked",
            {text(found->app), text(found->id), text(action.id), {"av", std::move(parameters)}}, frontend));
        results.push_back({id, ActionOutcome::acknowledged, false, {}});
    }
    changed = true;
    return id;
}

void Portal::email_method(const dbus::Event& event) {
    if (emails.size() == 4) throw std::runtime_error("mail launch capacity reached");
    auto pending = std::make_unique<PortalEmail>();
    std::size_t bytes = 0;
    pending->path = dialog_text(event.arguments[0], bytes, 1024);
    if (!pending->path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid mail request identity");
    const auto& options = event.arguments.back();
    const auto* attachments = option(options, "attachments", "as");
    const auto* attachment_fds = option(options, "attachment_fds", "ah");
    if ((attachments && !items(*attachments).empty()) || (attachment_fds && !items(*attachment_fds).empty())) {
        require(bus.error(event.id, "org.freedesktop.portal.Error.NotSupported", "Email attachments are not supported"));
        return;
    }
    std::string uri = "mailto:";
    const auto escape = [](const std::string& value) {
        std::unique_ptr<char, decltype(&g_free)> encoded(g_uri_escape_string(value.c_str(), nullptr, false), g_free);
        if (!encoded) throw std::runtime_error("cannot encode mail parameter");
        return std::string(encoded.get());
    };
    const auto address = dialog_option(options, "address", bytes);
    if (!address.empty()) uri += escape(address);
    if (const auto* values = option(options, "addresses", "as")) {
        if (items(*values).size() > 64) throw std::runtime_error("mail recipient limit reached");
        for (const auto& value : items(*values)) {
            if (uri.size() > 7) uri += ',';
            uri += escape(dialog_text(value, bytes));
        }
    }
    uri += "?subject=" + escape(dialog_option(options, "subject", bytes));
    uri += "&body=" + escape(dialog_option(options, "body", bytes));
    for (const auto* name : {"cc", "bcc"}) {
        const auto* values = option(options, name, "as");
        if (!values) continue;
        if (items(*values).size() > 64) throw std::runtime_error("mail parameter list limit reached");
        for (const auto& value : items(*values)) {
            uri += "&" + std::string(name) + "=" + escape(dialog_text(value, bytes));
        }
    }
    const auto token = dialog_option(options, "activation_token", bytes);
    require(bus.export_interface(pending->path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
    const auto launched = pending->launch.start({hyprworks::native::LaunchKind::uri, uri, {}, {}, token});
    if (!launched) {
        (void)bus.unexport(pending->path, request_interface);
        require(launched);
    }
    pending->request = event.id;
    emails.push_back(std::move(pending));
}

void Portal::print_method(const dbus::Event& event) {
    if (dialogs.size() == 16 || print_jobs.size() == 4 || next_token == UINT64_MAX)
        throw std::runtime_error("print request capacity reached");
    PortalDialog dialog(event);
    dialog.token = ++next_token;
    auto prepared = print_tokens.end();
    if (event.member == "Print") if (const auto* value = option(event.arguments.back(), "token", "u")) {
        prepared = std::ranges::find_if(print_tokens, [&](const auto& token) {
            return token.id == integer(*value) && token.app == dialog.app && Clock::now() < token.deadline;
        });
    }
    PrintJob::Options options;
    if (prepared != print_tokens.end()) {
        options = prepared->options;
        options.title = dialog.title; options.document = dialog.print->document;
        dialog.print->phase = PortalDialog::Print::Phase::printing;
    }
    require(bus.export_interface(dialog.path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
    try { print_jobs.push_back(std::make_unique<PrintJob>(dialog.token, gui.owner.wake_fd, std::move(options))); }
    catch (...) { (void)bus.unexport(dialog.path, request_interface); throw; }
    if (prepared != print_tokens.end()) print_tokens.erase(prepared);
    dialogs.push_back(std::move(dialog)); changed = true;
}

void Portal::print_decision(PortalDialog& dialog, const Value& results) {
    auto& print = *dialog.print;
    if (print.phase != PortalDialog::Print::Phase::choosing) throw std::runtime_error("print decision is not pending");
    const auto* settings = option(results, "settings", "a{sv}");
    const auto* page = option(results, "page-setup", "a{sv}");
    if (!settings || !page) throw std::runtime_error("print decision requires settings and page setup");
    auto selected_settings = print_values(*settings, false), selected_page = print_values(*page, true);
    auto options = print_options(dialog, selected_settings, selected_page);
    if (!print.document) {
        std::erase_if(print_tokens, [](const auto& token) { return Clock::now() >= token.deadline; });
        if (print_tokens.size() == 16 || next_print_token == UINT32_MAX) throw std::runtime_error("print token capacity reached");
        PrintToken token{++next_print_token, dialog.app, std::move(options), Clock::now() + std::chrono::minutes(5)};
        auto response = dictionary({{"settings", std::move(selected_settings)}, {"page-setup", std::move(selected_page)}, {"token", number(token.id)}});
        print_tokens.push_back(std::move(token));
        const auto replied = close_dialog(static_cast<std::size_t>(&dialog - dialogs.data()), 0, std::move(response));
        if (!replied) { print_tokens.pop_back(); require(replied); }
        return;
    }
    if (print_jobs.size() == 4) throw std::runtime_error("print operation capacity reached");
    auto job = std::make_unique<PrintJob>(dialog.token, gui.owner.wake_fd, std::move(options));
    print_jobs.push_back(std::move(job)); print.phase = PortalDialog::Print::Phase::printing; changed = true;
}

void Portal::input_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.member == "CreateSession2") {
        if (!gui.input_capture_manager) throw std::runtime_error("compositor input capture is unavailable");
        create_session(string(args[0]), string(args[1]), PortalSession::Kind::input);
        const auto replied = bus.reply(event.id, {dictionary({})});
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    if (event.member == "Start") {
        if (!gui.input_capture_manager) throw std::runtime_error("compositor input capture is unavailable");
        std::size_t bytes = 0;
        const auto& request_path = dialog_text(args[0], bytes, 1024);
        if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/"))
            throw std::runtime_error("invalid input capture request identity");
        auto parent = dialog_text(args[3], bytes, 4096);
        const auto* capabilities = option(args[4], "capabilities", "u");
        if (!capabilities || !(integer(*capabilities) & 3)) throw std::runtime_error("input capture requires supported capabilities");
        const auto found = std::ranges::find(sessions, string(args[1]), &PortalSession::path);
        if (found == sessions.end() || found->kind != PortalSession::Kind::input || found->app != string(args[2]) ||
            found->phase != PortalSession::Phase::created) throw std::runtime_error("input capture session is not ready to start");
        require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
        found->request_path = request_path; found->request = event.id; found->parent = std::move(parent);
        found->types = static_cast<std::uint32_t>(integer(*capabilities)) & 3;
        found->phase = PortalSession::Phase::choosing; found->deadline = Clock::now() + request_timeout; changed = true;
        return;
    }
    const bool request = event.member == "GetZones" || event.member == "SetPointerBarriers";
    const auto found = std::ranges::find(sessions, string(args[request ? 1 : 0]), &PortalSession::path);
    if (found == sessions.end() || !found->input || found->app != string(args[request ? 2 : 1]))
        throw std::runtime_error("unknown input capture session");
    auto& input = *found->input;
    if (event.member == "GetZones") {
        Body values;
        for (const auto& zone : zones) values.push_back({"(uuii)", Body{
            number(static_cast<std::uint32_t>(zone.width)), number(static_cast<std::uint32_t>(zone.height)),
            {"i", std::int64_t(zone.x)}, {"i", std::int64_t(zone.y)}}});
        require(bus.reply(event.id, {number(0), dictionary({{"zones", {"a(uuii)", std::move(values)}}, {"zone_set", number(zone_set)}})}));
        return;
    }
    if (event.member == "SetPointerBarriers") {
        if (input.enabled || input.activation) throw std::runtime_error("disable input capture before replacing barriers");
        const auto& offered = items(args[4]);
        if (offered.size() > 64) throw std::runtime_error("pointer barrier limit reached");
        struct Barrier { std::uint32_t id; std::array<int, 4> line; };
        std::vector<Barrier> accepted;
        Body failed;
        for (const auto& value : offered) {
            const auto* id = option(value, "barrier_id", "u");
            const auto* position = option(value, "position", "(iiii)");
            if (!id || !integer(*id) || !position) throw std::runtime_error("barrier requires an identity and position");
            Barrier barrier{static_cast<std::uint32_t>(integer(*id)), {}};
            for (std::size_t i = 0; i < barrier.line.size(); ++i)
                barrier.line[i] = static_cast<int>(std::get<std::int64_t>(items(*position)[i].data));
            if (std::ranges::find(accepted, barrier.id, &Barrier::id) != accepted.end())
                throw std::runtime_error("duplicate pointer barrier identity");
            if (integer(args[5]) != zone_set || !valid_barrier(zones, barrier.line)) failed.push_back(*id);
            else accepted.push_back(barrier);
        }
        require(bus.reply(event.id, {number(0), dictionary({{"failed_barriers", {"au", std::move(failed)}}})}));
        hyprland_input_capture_v1_clear_barriers(input.native);
        for (const auto& barrier : accepted) {
            const auto [x1, y1, x2, y2] = barrier.line;
            hyprland_input_capture_v1_add_barrier(input.native, zone_set, barrier.id,
                static_cast<std::uint32_t>(x1), static_cast<std::uint32_t>(y1),
                static_cast<std::uint32_t>(x2), static_cast<std::uint32_t>(y2));
        }
        return;
    }
    if (event.member == "ConnectToEIS") {
        if (input.connected || input.connect_request) throw std::runtime_error("input capture transport already connected");
        input.connect_request = event.id; found->deadline = Clock::now() + std::chrono::seconds(5);
        return;
    }
    if (event.member == "Enable") {
        if (!input.connected) throw std::runtime_error("connect the input transport before enabling capture");
        if (!input.enabled) hyprland_input_capture_v1_enable(input.native);
        input.enabled = true;
    } else if (event.member == "Disable") {
        hyprland_input_capture_v1_disable(input.native); input.enabled = false;
        found->clipboard.reset();
    } else if (event.member == "Release") {
        const auto* id = option(args[2], "activation_id", "u");
        if (!id || !input.activation || integer(*id) != *input.activation)
            throw std::runtime_error("input capture activation is stale");
        double x = -1, y = -1;
        if (const auto* position = option(args[2], "cursor_position", "(dd)")) {
            x = std::get<double>(items(*position)[0].data); y = std::get<double>(items(*position)[1].data);
            if (!std::isfinite(x) || !std::isfinite(y) || x < -8388608 || x >= 8388608 || y < -8388608 || y >= 8388608 ||
                std::ranges::none_of(zones, [&](const auto& zone) {
                    return x >= zone.x && y >= zone.y && x < double(zone.x) + zone.width && y < double(zone.y) + zone.height;
                })) throw std::runtime_error("cursor position is outside the capture zones");
        }
        hyprland_input_capture_v1_release(input.native, *input.activation, wl_fixed_from_double(x), wl_fixed_from_double(y));
        input.activation.reset();
        found->clipboard.reset();
    }
    require(bus.reply(event.id, response(0)));
}

void Portal::shortcuts_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.member == "CreateSession") {
        create_session(string(args[1]), string(args[2]), PortalSession::Kind::shortcuts);
        const auto replied = bus.reply(event.id, response(0));
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    const auto found = std::ranges::find(sessions, string(args[1]), &PortalSession::path);
    if (found == sessions.end() || found->kind != PortalSession::Kind::shortcuts)
        throw std::runtime_error("unknown shortcuts session");
    auto& session = *found;
    if (event.member == "ListShortcuts") {
        require(bus.reply(event.id, {number(0), dictionary({{"shortcuts", session.shortcuts ?
            session.shortcuts->value() : Value{"a(sa{sv})", Body{}}}})}));
        return;
    }
    if (session.phase != PortalSession::Phase::created) throw std::runtime_error("shortcuts already bound");
    const auto& offered = items(args[2]);
    if (offered.empty() || offered.size() > 128) throw std::runtime_error("expected 1..128 shortcuts");
    auto shortcuts = std::make_unique<PortalSession::Shortcuts>();
    std::size_t bytes = 0;
    for (const auto& entry : offered) {
        const auto& fields = items(entry);
        const auto& id = dialog_text(fields[0], bytes, 255);
        if (id.empty() || std::ranges::find(shortcuts->bindings, id, &hyprland::shortcuts::Shortcut::id) != shortcuts->bindings.end())
            throw std::runtime_error("invalid or duplicate shortcut identity");
        auto description = dialog_option(fields[1], "description", bytes);
        shortcuts->bindings.push_back({id, std::move(description), session.app + ":" + id});
    }
    const auto& request_path = dialog_text(args[0], bytes, 1024);
    if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid portal request identity");
    auto parent = dialog_text(args[3], bytes, 4096);
    require(shortcuts->connection.attach(gui.display, session.app, shortcuts->bindings, [&state = gui.owner]() noexcept { wake(state); }));
    require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
    session.request_path = request_path; session.parent = std::move(parent); session.request = event.id;
    session.shortcuts = std::move(shortcuts); session.phase = PortalSession::Phase::starting;
    session.deadline = Clock::now() + std::chrono::seconds(5); changed = true;
}

void Portal::screencast_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto& session_path = string(args[1]);
    const auto& app = string(args[2]);
    const auto found = std::ranges::find(sessions, session_path, &PortalSession::path);
    if (event.member == "CreateSession") {
        create_session(session_path, app, PortalSession::Kind::screen);
        const auto replied = bus.reply(event.id, response(0));
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        changed = true; return;
    }
    if (found == sessions.end() || found->app != app ||
        (found->kind != PortalSession::Kind::screen && found->kind != PortalSession::Kind::remote))
        throw std::runtime_error("unknown screen-sharing session");
    auto& session = *found;
    if (event.member == "SelectSources") {
        if (session.phase != PortalSession::Phase::created) throw std::runtime_error("sources already selected");
        std::uint32_t source_types = 1, cursor_mode = 1;
        bool multiple = false;
        if (const auto* value = option(args[3], "types", "u")) source_types = static_cast<std::uint32_t>(integer(*value));
        if (const auto* value = option(args[3], "cursor_mode", "u")) cursor_mode = static_cast<std::uint32_t>(integer(*value));
        if (const auto* value = option(args[3], "multiple", "b")) multiple = std::get<bool>(value->data);
        std::uint32_t persistence = 0;
        if (const auto* value = option(args[3], "persist_mode", "u")) persistence = static_cast<std::uint32_t>(integer(*value));
        if (persistence > 2) throw std::runtime_error("invalid screen-sharing persistence");
        std::optional<Value> restored;
        if (const auto* value = option(args[3], "restore_data", "(suv)")) {
            const auto& fields = items(*value);
            if (string(fields[0]) == "hyprworks" && integer(fields[1]) == 1) {
                const auto& data = items(fields[2]).front();
                if (data.signature == "a{sv}") {
                    const auto* stored_app = option(data, "app_id", "s");
                    const auto* outputs = option(data, "outputs", "as");
                    if (stored_app && string(*stored_app) == app && outputs &&
                        !items(*outputs).empty() && items(*outputs).size() <= 4) {
                        bool valid = true;
                        for (const auto& output : items(*outputs)) valid &= !string(output).empty() && string(output).size() <= 255;
                        if (valid) restored = data;
                    }
                }
            }
        }
        if (!source_types || (source_types & ~types) || (cursor_mode != 1 && cursor_mode != 2)) {
            require(bus.reply(event.id, response(2)));
            close_session(static_cast<std::size_t>(found - sessions.begin())); return;
        }
        require(bus.reply(event.id, response(0)));
        session.types = source_types; session.cursor = cursor_mode; session.multiple = multiple;
        if (session.kind == PortalSession::Kind::screen) {
            session.requested_persistence = persistence; session.restore_data = std::move(restored);
        }
        session.phase = PortalSession::Phase::selected; changed = true; return;
    }
    if (session.kind != PortalSession::Kind::screen || session.phase != PortalSession::Phase::selected)
        throw std::runtime_error("session must be started through its owning portal interface");
    const auto& request_path = string(args[0]);
    if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/") || request_path.size() > 1024)
        throw std::runtime_error("invalid portal request identity");
    if (string(args[3]).size() > 1024) throw std::runtime_error("parent window identifier exceeds limit");
    std::string parent = string(args[3]), request_object = request_path;
    require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
    session.parent = std::move(parent); session.request = event.id; session.request_path = std::move(request_object);
    session.phase = PortalSession::Phase::choosing; session.deadline = Clock::now() + request_timeout;
    changed = true;
}

void Portal::remote_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const bool setup = event.member == "CreateSession" || event.member == "SelectDevices" || event.member == "Start";
    const auto& session_path = string(args[setup ? 1 : 0]);
    if (event.member == "CreateSession") {
        auto& session = create_session(session_path, string(args[2]), PortalSession::Kind::remote);
        session.types = 0;
        const auto replied = bus.reply(event.id, response(0));
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    const auto found = std::ranges::find(sessions, session_path, &PortalSession::path);
    if (found == sessions.end() || found->kind != PortalSession::Kind::remote ||
        (setup && found->app != string(args[2])))
        throw std::runtime_error("unknown remote desktop session");
    auto& session = *found;
    if (event.member == "SelectDevices") {
        if (session.requested_devices || (session.phase != PortalSession::Phase::created && session.phase != PortalSession::Phase::selected))
            throw std::runtime_error("remote desktop devices already selected");
        const auto available = gui.seats.empty() ? 0U : (gui.virtual_keyboard ? 1U : 0U) | (gui.virtual_pointer ? 2U : 0U);
        const auto* requested = option(args[3], "types", "u");
        const auto devices = requested ? integer(*requested) : available;
        if (!devices || (devices & ~available)) throw std::runtime_error("requested remote devices are unavailable");
        const auto* persistence = option(args[3], "persist_mode", "u");
        const auto mode = persistence ? integer(*persistence) : 0;
        if (mode > 2) throw std::runtime_error("invalid remote desktop persistence");
        std::optional<Value> restored;
        if (const auto* value = option(args[3], "restore_data", "(suv)")) {
            const auto& fields = items(*value);
            if (string(fields[0]) == "hyprworks" && integer(fields[1]) == 1) {
                const auto& data = items(fields[2]).front();
                if (data.signature == "a{sv}") {
                    const auto* app = option(data, "app_id", "s");
                    const auto* saved_devices = option(data, "devices", "u");
                    const auto* outputs = option(data, "outputs", "as");
                    if (app && string(*app) == session.app && saved_devices &&
                        integer(*saved_devices) && !(integer(*saved_devices) & ~devices) &&
                        outputs && items(*outputs).size() <= 4) {
                        bool valid = true;
                        for (const auto& output : items(*outputs)) valid &= !string(output).empty() && string(output).size() <= 255;
                        if (valid) restored = data;
                    }
                }
            }
        }
        require(bus.reply(event.id, response(0)));
        session.requested_devices = static_cast<std::uint32_t>(devices);
        session.requested_persistence = static_cast<std::uint32_t>(mode);
        session.restore_data = std::move(restored); changed = true;
        return;
    }
    if (event.member == "Start") {
        if (!session.requested_devices || (session.phase != PortalSession::Phase::created && session.phase != PortalSession::Phase::selected))
            throw std::runtime_error("remote desktop session is not ready to start");
        const auto& request_path = string(args[0]);
        if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/") || request_path.size() > 1024 ||
            string(args[3]).size() > 1024) throw std::runtime_error("invalid remote desktop request identity");
        require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}, request_timeout));
        session.parent = string(args[3]); session.request_path = request_path; session.request = event.id;
        session.phase = PortalSession::Phase::choosing; session.deadline = Clock::now() + request_timeout;
        changed = true;
        return;
    }
    if (!session.remote || session.remote->failed || session.phase != PortalSession::Phase::streaming ||
        session.remote->zone_set != zone_set || screen_locked || (gui.session_lock && gui.session_lock->active()))
        throw std::runtime_error("remote desktop session is inactive");
    auto& remote = *session.remote;
    if (string(args[1]) != session.app) throw std::runtime_error("remote desktop application identity differs");
    const int fd = remote.connect();
    const auto descriptor = dbus::FileDescriptor::duplicate(fd);
    close(fd);
    if (!descriptor) { remote.failed = true; throw std::runtime_error(descriptor.error()); }
    const auto replied = bus.reply(event.id, {{"h", *descriptor}});
    if (!replied) remote.failed = true;
    require(replied);
}

void prepare_portal(Portal& portal, WaitSet& wait) {
    if (portal.handle->closed) {
        if (portal.stopped()) wait.include_deadline(Clock::time_point::min());
        return;
    }
    for (auto& email : portal.emails) {
        if (!email->request) { wait.include_deadline(Clock::time_point::min()); continue; }
        email->wait = email->launch.prepare_wait();
        email->offset = wait.fds.size();
        for (const auto& fd : email->wait.fds) wait.append(fd);
        wait.include_deadline(email->wait.deadline);
    }
    wait.include_deadline(portal.screenshots.deadline());
    portal.bus_wait = portal.bus.prepare_wait();
    portal.bus_offset = wait.append(portal.bus_wait.fd);
    wait.include_deadline(portal.bus_wait.deadline);
    portal.login_wait = portal.login.prepare_wait();
    portal.login_offset = wait.append(portal.login_wait.fd);
    wait.include_deadline(portal.login_wait.deadline);
    if (portal.loop) wait.append({pw_loop_get_fd(portal.loop), POLLIN, 0});
    for (auto& session : portal.sessions) {
        wait.include_deadline(session.deadline);
        if (session.clipboard) session.clipboard->prepare(wait);
        if (session.remote) session.remote->prepare(wait);
        if (session.shortcuts) {
            session.shortcuts->wait = session.shortcuts->connection.prepare_wait();
            wait.include_deadline(session.shortcuts->wait.deadline);
        }
        for (const auto& stream : session.streams) wait.include_deadline(stream->next_process);
    }
    if (portal.changed || portal.appearance_changed || portal.handle->pending) wait.include_deadline(Clock::time_point::min());
}

void read_portal(Portal& portal, const WaitSet& wait) {
    if (portal.handle->closed) return;
    std::erase_if(portal.emails, [&](const auto& email) {
        if (!email->request) return true;
        for (std::size_t i = 0; i < email->wait.fds.size(); ++i)
            email->wait.fds[i].revents = wait.fds[email->offset + i].revents;
        const auto result = email->launch.dispatch(email->wait);
        if (!result) return false;
        (void)portal.bus.reply(email->request, response(result->outcome == ActionOutcome::acknowledged ? 0U : 2U));
        (void)portal.bus.unexport(email->path, request_interface);
        return true;
    });
    portal.login_wait.fd.revents = wait.fds[portal.login_offset].revents;
    const auto login_update = portal.login.dispatch(portal.login_wait);
    for (const auto& result : login_update.results) {
        const auto found = std::ranges::find(portal.inhibitors, result.id, &PortalInhibitor::action);
        if (found == portal.inhibitors.end()) {
            if (result.outcome == ActionOutcome::acknowledged) (void)portal.login.release(result.id);
            continue;
        }
        if (result.outcome != ActionOutcome::acknowledged) {
            (void)portal.bus.error(found->request, "org.freedesktop.portal.Error.Failed", result.error);
            found->request = 0;
            portal.close_inhibitor(static_cast<std::size_t>(found - portal.inhibitors.begin()));
        } else {
            found->acquired = true;
            const auto replied = portal.bus.reply(found->request, {});
            found->request = 0;
            if (!replied) portal.close_inhibitor(static_cast<std::size_t>(found - portal.inhibitors.begin()));
            portal.changed = true;
        }
    }
    if (login_update.snapshot_changed || login_update.status_changed) {
        const auto snapshot = portal.login.snapshot();
        for (std::size_t i = portal.inhibitors.size(); i-- > 0;) {
            const auto& inhibitor = portal.inhibitors[i];
            if (inhibitor.action && inhibitor.acquired && (!snapshot ||
                std::ranges::find(snapshot->inhibitors, inhibitor.action, &logind::Inhibitor::id) == snapshot->inhibitors.end()))
                portal.close_inhibitor(i);
        }
        bool locked = false;
        std::uint32_t state = 1;
        if (snapshot) {
            const auto& login = *snapshot;
            state = login.preparing_shutdown ? 3U : 1U;
            if (login.current) {
                const auto current = std::ranges::find(login.sessions, *login.current, &logind::Session::id);
                if (current != login.sessions.end()) locked = current->locked;
            }
        }
        portal.monitor_dirty |= portal.screen_locked != locked || portal.session_state != state;
        portal.screen_locked = locked; portal.session_state = state;
    }
    portal.bus_wait.fd.revents = wait.fds[portal.bus_offset].revents;
    const auto update = portal.bus.dispatch(portal.bus_wait);
    if (portal.bus.status().phase == dbus::Phase::failed) throw std::runtime_error(portal.bus.status().error);
    if (portal.loop && pw_loop_iterate(portal.loop, 0) < 0) portal.pipewire_failed = true;
    portal.refresh_sources();
    portal.refresh_zones();
    for (std::size_t i = portal.sessions.size(); i-- > 0;) {
        auto& session = portal.sessions[i];
        if (!session.shortcuts) continue;
        const auto update = session.shortcuts->connection.dispatch(session.shortcuts->wait);
        const auto& status = session.shortcuts->connection.status();
        if (status.phase == hyprland::shortcuts::Phase::failed) {
            portal.close_session(i, 2, status.error); continue;
        }
        if (status.phase == hyprland::shortcuts::Phase::ready && session.request) {
            if (!portal.bus.reply(session.request, {number(0), dictionary({{"shortcuts", session.shortcuts->value()}})})) {
                portal.close_session(i); continue;
            }
            require(portal.bus.unexport(session.request_path, request_interface));
            session.request_path.clear(); session.request = 0; session.deadline.reset();
            session.phase = PortalSession::Phase::streaming; portal.changed = true;
        }
        for (const auto& shortcut : update.events) {
            const auto timestamp = shortcut.seconds * 1000 + shortcut.nanoseconds / 1000000;
            require(portal.bus.emit(path, global_shortcuts, shortcut.pressed ? "Activated" : "Deactivated",
                {text(session.path, "o"), text(shortcut.id), number(timestamp, "t"), dictionary({})}, portal.frontend));
        }
    }
    for (const auto& event : update.events) {
        switch (event.kind) {
            case dbus::EventKind::name_acquired:
                portal.changed = true;
                break;
            case dbus::EventKind::name_failed:
            case dbus::EventKind::name_lost:
                throw std::runtime_error("portal backend name is unavailable");
            case dbus::EventKind::reply: {
                const auto activation = std::ranges::find(portal.activations, event.id, &Portal::Activation::call);
                if (activation != portal.activations.end()) {
                    portal.results.push_back({activation->id, event.error.empty() ? ActionOutcome::acknowledged : ActionOutcome::failed,
                        !event.error.empty(), event.error});
                    portal.activations.erase(activation); portal.changed = true; break;
                }
                if (portal.frontend_query && event.id == portal.frontend_query) {
                    portal.frontend_query = 0;
                    if (event.error.empty()) {
                        if (event.arguments.size() != 1 || event.arguments[0].signature != "s")
                            throw std::runtime_error("invalid portal owner reply");
                        portal.frontend = string(event.arguments[0]);
                    } else if (event.error_name != "org.freedesktop.DBus.Error.NameHasNoOwner")
                        throw std::runtime_error(event.error);
                }
                break;
            }
            case dbus::EventKind::signal:
                if (event.sender != "org.freedesktop.DBus" || event.interface != "org.freedesktop.DBus" ||
                    event.member != "NameOwnerChanged") break;
                if (string(event.arguments[0]) == frontend_name) {
                    if (portal.frontend_query) (void)portal.bus.cancel(std::exchange(portal.frontend_query, 0));
                    while (!portal.sessions.empty()) portal.close_session(0);
                    while (!portal.dialogs.empty()) (void)portal.close_dialog(0);
                    while (!portal.inhibitors.empty()) portal.close_inhibitor(0);
                    portal.notifications.clear(); portal.changed = true;
                    for (auto& email : portal.emails) portal.close_email(*email);
                    portal.print_tokens.clear();
                    for (const auto& activation : portal.activations) {
                        (void)portal.bus.cancel(activation.call);
                        portal.results.push_back({activation.id, ActionOutcome::cancelled, true, "Portal frontend changed"});
                    }
                    portal.activations.clear();
                    portal.frontend = string(event.arguments[2]);
                }
                break;
            case dbus::EventKind::expired:
                for (auto& email : portal.emails) if (email->request == event.id) portal.close_email(*email);
                for (std::size_t i = portal.sessions.size(); i-- > 0;)
                    if (portal.sessions[i].request == event.id ||
                        (portal.sessions[i].input && portal.sessions[i].input->connect_request == event.id)) portal.close_session(i);
                for (std::size_t i = portal.dialogs.size(); i-- > 0;)
                    if (portal.dialogs[i].request == event.id) (void)portal.close_dialog(i);
                for (std::size_t i = portal.inhibitors.size(); i-- > 0;)
                    if (portal.inhibitors[i].request == event.id) portal.close_inhibitor(i);
                break;
            case dbus::EventKind::method:
                try { portal.method(event); }
                catch (const std::exception& error) { (void)portal.bus.error(event.id, "org.freedesktop.DBus.Error.Failed", error.what()); }
                break;
            default: break;
        }
    }
}

int dispatch_portal(Portal& portal) {
    if (portal.handle->closed) return 0;
    if (portal.pipewire_failed) throw std::runtime_error("PipeWire connection failed");
    for (std::size_t i = portal.dialogs.size(); i-- > 0;) {
        auto& dialog = portal.dialogs[i];
        if (!dialog.account_lookup || !dialog.account_lookup->done.load(std::memory_order_acquire)) continue;
        const auto account = std::move(dialog.account_lookup);
        if (account->failed) { (void)portal.close_dialog(i, 2); continue; }
        dialog.details = dictionary({{"id", text(account->id)}, {"name", text(account->name)}, {"image", text({})}});
        ++dialog.revision; portal.changed = true;
    }
    {
        auto& store = portal.screenshots;
        store.expire();
        for (std::size_t i = store.jobs.size(); i-- > 0;) {
            if (!store.complete(i)) continue;
            const auto& job = *store.jobs[i];
            const auto found = std::ranges::find(portal.dialogs, job.token, &PortalDialog::token);
            bool published = false;
            if (found != portal.dialogs.end()) {
                if (job.error.empty()) {
                    published = portal.close_dialog(static_cast<std::size_t>(found - portal.dialogs.begin()), 0,
                        dictionary({{"uri", text(job.uri)}})).has_value();
                } else (void)portal.close_dialog(static_cast<std::size_t>(found - portal.dialogs.begin()), 2);
            }
            store.finish(i, published);
        }
    }
    for (std::size_t i = portal.print_jobs.size(); i-- > 0;) {
        if (!portal.print_jobs[i]->done.load(std::memory_order_acquire)) continue;
        auto completed = std::move(portal.print_jobs[i]);
        portal.print_jobs.erase(portal.print_jobs.begin() + static_cast<std::ptrdiff_t>(i));
        auto& job = *completed;
        const auto found = std::ranges::find(portal.dialogs, job.token, &PortalDialog::token);
        if (found != portal.dialogs.end()) {
            auto& print = *found->print;
            if (print.phase == PortalDialog::Print::Phase::printing) {
                (void)portal.close_dialog(static_cast<std::size_t>(found - portal.dialogs.begin()), job.error.empty() ? 0U : 2U);
            } else {
                print.printers = std::move(job.printers); print.phase = PortalDialog::Print::Phase::choosing;
                if (!job.error.empty()) add_field(std::get<Body>(found->details.data), "printer_error", text(job.error));
                ++found->revision; portal.changed = true;
            }
        }
    }
    if (std::exchange(portal.monitor_dirty, false)) for (const auto& session : portal.sessions)
        if (session.kind == PortalSession::Kind::monitor)
            require(portal.bus.emit(path, inhibit, "StateChanged", {text(session.path, "o"),
                dictionary({{"screensaver-active", {"b", portal.screen_locked}}, {"session-state", number(portal.session_state)}})},
                portal.frontend));
    if (portal.appearance_changed) {
        const auto values = portal.appearance.values();
        for (unsigned i = 0; i < appearance_keys.size(); ++i) {
            if (!(portal.appearance_changed & (1U << i))) continue;
            require(portal.bus.emit(path, settings, "SettingChanged",
                {text(std::string(appearance_namespace)), text(appearance_keys[i]), {"v", Body{values[i]}}}));
            portal.appearance_changed &= ~(1U << i);
        }
    }
    if (!portal.name_requested &&
        (portal.gui.windows->phase == WindowCatalog::Phase::ready || portal.gui.windows->phase == WindowCatalog::Phase::failed)) {
        require(portal.bus.request_name(backend));
        portal.name_requested = true;
    }
    for (std::size_t i = portal.sessions.size(); i-- > 0;) {
        auto& session = portal.sessions[i];
        if (session.deadline && Clock::now() >= *session.deadline) {
            portal.close_session(i, 2, "Portal session request timed out"); continue;
        }
        if (session.remote) {
            if (session.remote->zone_set != portal.zone_set || portal.screen_locked ||
                (portal.gui.session_lock && portal.gui.session_lock->active())) session.remote->failed = true;
            session.remote->dispatch();
            if (session.remote->failed) { portal.close_session(i, 2, "Remote desktop transport or output layout changed"); continue; }
        }
        if (session.clipboard) {
            if (session.clipboard->failed) { portal.close_session(i, 2, "Portal clipboard closed"); continue; }
            session.clipboard->dispatch();
        }
        if (session.input && session.input->connect_request && session.input->fd >= 0) {
            auto& input = *session.input;
            const auto descriptor = require(dbus::FileDescriptor::duplicate(input.fd));
            if (!portal.bus.reply(input.connect_request, {{"h", descriptor}})) { portal.close_session(i); continue; }
            close(std::exchange(input.fd, -1)); input.connected = true; input.connect_request = 0; session.deadline.reset();
        }
        if (session.kind != PortalSession::Kind::screen && session.kind != PortalSession::Kind::remote) continue;
        std::string failure;
        bool ready = session.kind == PortalSession::Kind::remote || !session.streams.empty();
        for (auto& stream : session.streams) {
            try {
                if (auto image = advance_capture(stream->capture)) stream->publish(std::move(image));
            } catch (const std::exception& error) { failure = error.what(); }
            if (stream->capture.error) failure = stream->capture.error;
            else if (stream->capture.closed) failure = "capture closed";
            else if (stream->failed) failure = "PipeWire stream failed";
            if (stream->next_process && Clock::now() >= *stream->next_process) {
                if (pw_stream_trigger_process(stream->stream) < 0) failure = "PipeWire frame submission failed";
                stream->next_process = Clock::now() + std::chrono::nanoseconds(1000000000 / portal.fps);
            }
            ready &= stream->state >= PW_STREAM_STATE_PAUSED && stream->serial != 0;
        }
        if (!failure.empty()) {
            portal.close_session(i, 2, failure); continue;
        }
        if (ready && session.phase == PortalSession::Phase::starting) {
            Body streams;
            for (const auto& stream : session.streams) {
                auto properties = dictionary({{"source_type", number(stream->type)}, {"pipewire-serial", number(stream->serial, "t")},
                    {"size", {"(ii)", Body{{"i", std::int64_t(stream->width)}, {"i", std::int64_t(stream->height)}}}}});
                if (stream->type == 1)
                    std::get<Body>(properties.data).push_back({"{sv}", Body{text("position"), {"v", Body{
                         {"(ii)", Body{{"i", std::int64_t(stream->x)}, {"i", std::int64_t(stream->y)}}}}}}});
                if (session.remote && stream->type == 1)
                    add_field(std::get<Body>(properties.data), "mapping_id", text("output:" + std::to_string(stream->capture.output)));
                streams.push_back({"(ua{sv})", Body{number(pw_stream_get_node_id(stream->stream)), std::move(properties)}});
            }
            auto results = dictionary({{"streams", {"a(ua{sv})", std::move(streams)}}, {"persist_mode", number(session.persistence)}});
            if (session.remote) {
                add_field(std::get<Body>(results.data), "devices", number(session.remote->devices));
                add_field(std::get<Body>(results.data), "clipboard_enabled", {"b", session.clipboard_granted});
                if (session.clipboard_granted) {
                    try { session.clipboard = std::make_unique<PortalClipboard>(portal, session.path); }
                    catch (const std::exception& error) { portal.close_session(i, 2, error.what()); continue; }
                }
            }
            if (session.persistence) {
                Body outputs;
                for (const auto& name : session.restore_outputs) outputs.push_back(text(name));
                auto restored = dictionary({{"app_id", text(session.app)}, {"outputs", {"as", std::move(outputs)}}});
                if (session.remote) add_field(std::get<Body>(restored.data), "devices", number(session.remote->devices));
                add_field(std::get<Body>(results.data), "restore_data", {"(suv)", Body{text("hyprworks"), number(1), {"v", Body{std::move(restored)}}}});
            }
            if (!portal.bus.reply(session.request, {number(0), std::move(results)})) {
                portal.close_session(i); continue;
            }
            session.request = 0;
            require(portal.bus.unexport(session.request_path, request_interface)); session.request_path.clear();
            session.phase = PortalSession::Phase::streaming; session.deadline.reset(); portal.changed = true;
        }
    }
    if (portal.background_revision != portal.gui.windows->revision || portal.background_phase != portal.gui.windows->phase) {
        require(portal.bus.emit(path, background, "RunningApplicationsChanged", {}));
        portal.background_revision = portal.gui.windows->revision;
        portal.background_phase = portal.gui.windows->phase;
    }
    portal.handle->pending |= std::exchange(portal.changed, false);
    auto handle = portal.handle;
    if (!std::exchange(handle->pending, false)) return 0;
    return dispatch_callback(portal.gui.owner.lua, *handle, handle->on_change, handle->generation,
        [](lua_State*) { return 0; });
}

namespace {

void push_portal_value(lua_State* lua, const Value& value) {
    if (!lua_checkstack(lua, 8)) throw std::runtime_error("cannot grow Lua stack");
    if (value.signature == "t") { identifier(lua, integer(value)); return; }
    if (value.signature == "v") { push_portal_value(lua, items(value).front()); return; }
    if (value.signature == "a{sv}") {
        lua_createtable(lua, 0, static_cast<int>(items(value).size()));
        for (const auto& entry : items(value)) {
            const auto& pair = items(entry);
            const auto& key = string(pair[0]);
            const auto& content = items(pair[1]).front();
            if (key == "options" || key == "icon") push_bus_value(lua, content);
            else push_portal_value(lua, content);
            lua_setfield(lua, -2, key.c_str());
        }
        return;
    }
    if (value.signature == "aa{sv}") {
        lua_createtable(lua, static_cast<int>(items(value).size()), 0);
        lua_Integer index = 1;
        for (const auto& entry : items(value)) {
            push_portal_value(lua, entry);
            lua_rawseti(lua, -2, index++);
        }
        return;
    }
    push_bus_value(lua, value);
}

int portal_snapshot(lua_State* lua) {
    const auto& portal = *portal_handle(lua).portal;
    const auto values = portal.snapshot();
    const auto appearance = portal.appearance;
    const auto restrictions = portal.restrictions.values();
    const auto failures = portal.failures;
    const auto results = portal.results;
    const auto pending = portal.activations.size();
    const bool ready = std::ranges::contains(portal.bus.owned_names(), backend);
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 9);
        lua_pushboolean(lua, ready); lua_setfield(lua, -2, "ready");
        static const char* names[] = {"source_revision", "sessions", "sources", "requests"};
        for (std::size_t i = 0; i < values.size(); ++i) {
            push_portal_value(lua, values[i]); lua_setfield(lua, -2, names[i]);
        }
        lua_createtable(lua, 0, 4);
        lua_pushinteger(lua, appearance.color_scheme); lua_setfield(lua, -2, "color_scheme");
        lua_pushinteger(lua, appearance.contrast); lua_setfield(lua, -2, "contrast");
        lua_pushinteger(lua, appearance.reduced_motion); lua_setfield(lua, -2, "reduced_motion");
        lua_createtable(lua, 3, 0);
        for (std::size_t i = 0; i < 3; ++i) {
            lua_pushnumber(lua, appearance.accent[i]); lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(lua, -2, "accent"); lua_setfield(lua, -2, "appearance");
        lua_createtable(lua, 0, 7);
        static const char* keys[] = {"disable_printing", "disable_save_to_disk", "disable_application_handlers",
            "disable_location", "disable_camera", "disable_microphone", "disable_sound_output"};
        for (std::size_t i = 0; i < restrictions.size(); ++i) {
            lua_pushboolean(lua, restrictions[i]); lua_setfield(lua, -2, keys[i]);
        }
        lua_setfield(lua, -2, "lockdown");
        lua_createtable(lua, static_cast<int>(failures.size()), 0);
        for (std::size_t i = 0; i < failures.size(); ++i) {
            lua_createtable(lua, 0, 2);
            identifier(lua, failures[i].id); lua_setfield(lua, -2, "id");
            string_field(lua, "error", failures[i].error);
            lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(lua, -2, "failures");
        lua_createtable(lua, static_cast<int>(results.size()), 0);
        for (std::size_t i = 0; i < results.size(); ++i) {
            push_action_result(lua, results[i]); lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(lua, -2, "results");
        lua_pushinteger(lua, static_cast<lua_Integer>(pending)); lua_setfield(lua, -2, "pending_actions");
        return 1;
    }, 1);
}

int portal_on_change(lua_State* lua) {
    auto& handle = portal_handle(lua);
    handle.pending = replace_callback(lua, 2, handle.on_change, handle.closed);
    return 0;
}

int portal_choose(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1), revision = check_uint64(lua, 3);
    auto& portal = *portal_handle(lua).portal;
    const auto session = std::ranges::find(portal.sessions, token, &PortalSession::token);
    if (session != portal.sessions.end() && session->kind != PortalSession::Kind::screen)
        throw std::runtime_error("choose requires a screen-sharing session; use respond for remote desktop");
    const auto persistence = lua_isnoneornil(lua, 5) ? 0 : check_integer(lua, 5);
    if (persistence < 0 || persistence > 2) throw std::runtime_error("invalid screen-sharing persistence");
    std::vector<std::string> sources;
    lua_pushvalue(lua, 4);
    if (protected_call(lua, [&](lua_State* lua) {
        luaL_checktype(lua, 2, LUA_TTABLE);
        const auto size = lua_rawlen(lua, 2);
        if (!size || size > 4) throw std::runtime_error("expected one to four sources");
        for (std::size_t i = 0; i < size; ++i) {
            lua_rawgeti(lua, 2, static_cast<lua_Integer>(i + 1));
            const auto source = check_view(lua, -1);
            if (source.size() > 1024 || source.contains('\0')) throw std::runtime_error("invalid source identity");
            sources.emplace_back(source); lua_pop(lua, 1);
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    portal_handle(lua).portal->choose(token, revision, sources, static_cast<std::uint32_t>(persistence));
    lua_pushboolean(lua, true); return 1;
}

int portal_respond(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1), revision = check_uint64(lua, 3, 1);
    const auto code = check_integer(lua, 4);
    if (code < 0 || code > 2) throw std::runtime_error("invalid portal response code");
    auto results = dictionary({});
    if (!lua_isnoneornil(lua, 5)) {
        lua_pushvalue(lua, 5);
        if (protected_call(lua, [&](lua_State* lua) {
            read_bus_value(lua, 2, "a{sv}", results); return 0;
        }, 0, 0, 1) < 0) return -1;
    }
    portal_handle(lua).portal->respond(token, revision, static_cast<std::uint32_t>(code), results);
    lua_pushboolean(lua, true); return 1;
}

int portal_dismiss(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1);
    portal_handle(lua).portal->dismiss(token);
    lua_pushboolean(lua, true); return 1;
}

int portal_appearance(lua_State* lua) {
    const auto appearance = read_appearance(lua, 2);
    portal_handle(lua).portal->set_appearance(appearance);
    lua_pushboolean(lua, true); return 1;
}

int portal_lockdown(lua_State* lua) {
    const auto restrictions = read_lockdown(lua, 2);
    portal_handle(lua).portal->set_lockdown(restrictions);
    lua_pushboolean(lua, true); return 1;
}

int portal_notification_action(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1);
    const auto index = check_integer(lua, 3);
    if (index < 1 || index > 4) throw std::runtime_error("invalid notification action index");
    const auto activation_token = lua_isnoneornil(lua, 4) ? std::string_view{} : check_view(lua, 4);
    const auto id = portal_handle(lua).portal->notification_action(token, static_cast<std::size_t>(index - 1),
        std::string(activation_token));
    identifier(lua, id);
    return 1;
}

int portal_take_results(lua_State* lua) {
    auto& handle = portal_handle(lua);
    const auto results = handle.portal->results;
    const auto status = protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(results.size()), 0);
        for (std::size_t i = 0; i < results.size(); ++i) {
            push_action_result(lua, results[i]); lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }, 1);
    if (status >= 0 && !handle.closed) std::erase_if(handle.portal->results, [&](const auto& result) {
        return std::ranges::find(results, result.id, &ActionResult::id) != results.end();
    });
    return status;
}

int portal_close(lua_State* lua) {
    auto& handle = portal_handle(lua, true);
    if (!handle.closed) handle.portal->stop();
    return 0;
}

}

void register_portal(lua_State* lua) {
    static const luaL_Reg methods[] = {
        {"snapshot", guarded<portal_snapshot>}, {"on_change", guarded<portal_on_change>},
        {"choose", guarded<portal_choose>}, {"respond", guarded<portal_respond>},
        {"dismiss", guarded<portal_dismiss>}, {"appearance", guarded<portal_appearance>},
        {"lockdown", guarded<portal_lockdown>}, {"notification_action", guarded<portal_notification_action>},
        {"take_results", guarded<portal_take_results>}, {"close", guarded<portal_close>}, {nullptr, nullptr}
    };
    luaL_newmetatable(lua, portal_type);
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, release_userdata<PortalHandle>); lua_setfield(lua, -2, "__gc");
    lua_pushcfunction(lua, guarded<portal_close>); lua_setfield(lua, -2, "__close");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open_portal>); lua_setfield(lua, -2, "portal");
}

}
