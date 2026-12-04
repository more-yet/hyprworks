#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "accessibility.hpp"
#include "media.hpp"
#include "portal.hpp"
#include "session_lock.hpp"
#include "idle.hpp"
#include "displays.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <unistd.h>

namespace hyprworks::lua {

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::pair<const char*, std::uint32_t> required_protocols[]{
    {"wl_compositor", 6}, {"xdg_wm_base", 6}, {"wl_seat", 8}, {"wl_output", 4},
    {"zwlr_layer_shell_v1", 4}, {"zxdg_output_manager_v1", 3}, {"wl_data_device_manager", 3},
    {"zwp_text_input_manager_v3", 1},
    {"wl_shm", 1}, {"wp_viewporter", 1}, {"wp_fractional_scale_manager_v1", 1},
    {"wp_cursor_shape_manager_v1", 1}, {"zxdg_importer_v2", 1},
    {"xdg_activation_v1", 1}, {"xdg_wm_dialog_v1", 1},
};
static_assert(std::size(required_protocols) < 32);

const xdg_wm_base_listener shell_listener{
    .ping = [](void*, xdg_wm_base* shell, std::uint32_t serial) { xdg_wm_base_pong(shell, serial); }
};

const wl_output_listener output_listener{
    .geometry = [](void* data, wl_output*, int, int, int width, int height, int, const char* make, const char* model, int transform) {
        auto& output = *static_cast<Output*>(data);
        protocol(*output.gui, [&] {
            output.pending.make = make; output.pending.model = model;
            output.pending.physical_width = width; output.pending.physical_height = height;
            output.pending.transform = transform;
        });
    },
    .mode = [](void* data, wl_output*, std::uint32_t flags, int width, int height, int refresh) {
        if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
        auto& pending = static_cast<Output*>(data)->pending;
        pending.pixel_width = width; pending.pixel_height = height; pending.refresh_mhz = refresh;
    },
    .done = [](void* data, wl_output*) {
        auto& output = *static_cast<Output*>(data);
        protocol(*output.gui, [&] {
            if (output.ready && output.state == output.pending) return;
            output.state = output.pending; output.ready = true;
            output.gui->outputs_pending = true;
        });
    },
    .scale = [](void* data, wl_output*, int scale) {
        auto& output = *static_cast<Output*>(data);
        if (scale < 1 || scale > 8) { output.gui->error = "unsupported output scale"; return; }
        output.pending.scale = scale;
    },
    .name = [](void* data, wl_output*, const char* name) {
        auto& output = *static_cast<Output*>(data);
        protocol(*output.gui, [&] { output.pending.name = name; });
    },
    .description = [](void* data, wl_output*, const char* text) {
        auto& output = *static_cast<Output*>(data);
        protocol(*output.gui, [&] { output.pending.description = text; });
    },
};

const zxdg_output_v1_listener logical_output_listener{
    .logical_position = [](void* data, zxdg_output_v1*, int x, int y) {
        auto& pending = static_cast<Output*>(data)->pending;
        pending.x = x; pending.y = y;
    },
    .logical_size = [](void* data, zxdg_output_v1*, int width, int height) {
        auto& pending = static_cast<Output*>(data)->pending;
        pending.width = width; pending.height = height; pending.logical = width > 0 && height > 0;
    },
    .done = [](void*, zxdg_output_v1*) {},
    .name = [](void*, zxdg_output_v1*, const char*) {},
    .description = [](void*, zxdg_output_v1*, const char*) {},
};

const wl_registry_listener registry_listener{
    .global = [](void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version) {
        auto& gui = *static_cast<Gui*>(data);
        protocol(gui, [&] {
            for (std::size_t i = 0; i < std::size(required_protocols); ++i)
                if (!std::strcmp(interface, required_protocols[i].first) && version >= required_protocols[i].second)
                    gui.protocols |= UINT32_C(1) << i;
            const auto bind = [&]<class T>(T*& target, const wl_interface& type, std::uint32_t required) {
                if (target || std::strcmp(interface, type.name) || version < required) return false;
                target = static_cast<T*>(wl_registry_bind(registry, name, &type, required));
                if (!target) throw std::runtime_error("cannot bind Wayland global");
                return true;
            };
            bind(gui.compositor, wl_compositor_interface, 6);
            bind(gui.shm, wl_shm_interface, 1);
            if (bind(gui.shell, xdg_wm_base_interface, 6))
                xdg_wm_base_add_listener(gui.shell, &shell_listener, &gui);
            bind(gui.layers, zwlr_layer_shell_v1_interface, 4);
            bind(gui.importer, zxdg_importer_v2_interface, 1);
            bind(gui.activation, xdg_activation_v1_interface, 1);
            bind(gui.dialogs, xdg_wm_dialog_v1_interface, 1);
            bind(gui.viewporter, wp_viewporter_interface, 1);
            bind(gui.fractions, wp_fractional_scale_manager_v1_interface, 1);
            bind(gui.cursors, wp_cursor_shape_manager_v1_interface, 1);
            bind(gui.text_input, zwp_text_input_manager_v3_interface, 1);
            bind(gui.data, wl_data_device_manager_interface, 3);
            if (bind(gui.data_control, ext_data_control_manager_v1_interface, 1)) gui.data_control_name = name;
            if (bind(gui.virtual_keyboard, zwp_virtual_keyboard_manager_v1_interface, 1)) gui.virtual_keyboard_name = name;
            if (bind(gui.virtual_pointer, zwlr_virtual_pointer_manager_v1_interface, 2)) gui.virtual_pointer_name = name;
            bind(gui.focus_grabs, hyprland_focus_grab_manager_v1_interface, 1);
            bind(gui.output_manager, zxdg_output_manager_v1_interface, 3);
            if (bind(gui.lock_manager, ext_session_lock_manager_v1_interface, 1)) gui.lock_manager_name = name;
            if (bind(gui.idle_notifier, ext_idle_notifier_v1_interface, 1)) gui.idle_notifier_name = name;
            if (bind(gui.idle_inhibit_manager, zwp_idle_inhibit_manager_v1_interface, 1)) gui.idle_inhibit_manager_name = name;
            if (bind(gui.input_capture_manager, hyprland_input_capture_manager_v1_interface, 2)) {
                gui.input_capture_manager_name = name;
                if (gui.portal && !gui.portal->handle->closed) {
                    const auto updated = gui.portal->bus.set_property("/org/freedesktop/portal/desktop",
                        "org.freedesktop.impl.portal.InputCapture", "SupportedCapabilities", {"u", std::uint64_t{3}});
                    if (!updated) gui.error = "cannot publish input capture capabilities";
                }
            }
            bind_captures(gui, registry, name, interface);
            bind_displays(gui, registry, name, interface, version);
            if (!std::strcmp(interface, wl_output_interface.name) && version >= 4) {
                if (gui.outputs.size() >= 128) throw std::runtime_error("output limit reached");
                auto& output = gui.outputs.emplace_back(std::make_unique<Output>());
                output->gui = &gui; output->id = name;
                output->native = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, 4));
                if (!output->native) throw std::runtime_error("cannot bind output");
                wl_output_add_listener(output->native, &output_listener, output.get());
                attach_output_power(*output);
                if (gui.session_lock) gui.session_lock->add_output(*output);
            }
            if (!std::strcmp(interface, wl_seat_interface.name) && version >= 8) {
                if (gui.seats.size() >= 8) throw std::runtime_error("seat limit reached");
                auto& seat = gui.seats.emplace_back(std::make_unique<Seat>());
                seat->gui = &gui; seat->id = name;
                seat->native = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, 8));
                if (!seat->native) throw std::runtime_error("cannot bind seat");
                if (gui.compose) seat->compose = xkb_compose_state_new(gui.compose, XKB_COMPOSE_STATE_NO_FLAGS);
                wl_seat_add_listener(seat->native, &seat_listener, seat.get());
            }
            for (auto& output : gui.outputs) if (gui.output_manager && !output->logical) {
                output->logical = zxdg_output_manager_v1_get_xdg_output(gui.output_manager, output->native);
                if (!output->logical) throw std::runtime_error("cannot create logical output");
                zxdg_output_v1_add_listener(output->logical, &logical_output_listener, output.get());
            }
            for (auto& seat : gui.seats) attach_seat_services(*seat);
        });
    },
    .global_remove = [](void* data, wl_registry*, std::uint32_t name) {
        auto& gui = *static_cast<Gui*>(data);
        if (name == gui.virtual_keyboard_name || name == gui.virtual_pointer_name) {
            if (gui.portal) for (auto& session : gui.portal->sessions)
                if (session.remote) session.remote->failed = true;
            if (name == gui.virtual_keyboard_name) {
                zwp_virtual_keyboard_manager_v1_destroy(std::exchange(gui.virtual_keyboard, nullptr));
                gui.virtual_keyboard_name = 0;
            }
            if (name == gui.virtual_pointer_name) {
                zwlr_virtual_pointer_manager_v1_destroy(std::exchange(gui.virtual_pointer, nullptr));
                gui.virtual_pointer_name = 0;
            }
        }
        if (name == gui.data_control_name) {
            if (gui.portal) for (auto& session : gui.portal->sessions)
                if (session.clipboard) session.clipboard->failed = true;
            ext_data_control_manager_v1_destroy(std::exchange(gui.data_control, nullptr));
            gui.data_control_name = 0;
        }
        if (name == gui.idle_notifier_name) {
            ext_idle_notifier_v1_destroy(std::exchange(gui.idle_notifier, nullptr));
            gui.idle_notifier_name = 0;
        }
        if (name == gui.idle_inhibit_manager_name) {
            zwp_idle_inhibit_manager_v1_destroy(std::exchange(gui.idle_inhibit_manager, nullptr));
            gui.idle_inhibit_manager_name = 0;
        }
        if (name == gui.lock_manager_name) {
            ext_session_lock_manager_v1_destroy(gui.lock_manager);
            gui.lock_manager = nullptr;
            gui.lock_manager_name = 0;
        }
        if (name == gui.input_capture_manager_name) {
            if (gui.portal) for (std::size_t i = gui.portal->sessions.size(); i-- > 0;)
                if (gui.portal->sessions[i].kind == PortalSession::Kind::input) gui.portal->close_session(i);
            hyprland_input_capture_manager_v1_destroy(gui.input_capture_manager);
            gui.input_capture_manager = nullptr; gui.input_capture_manager_name = 0;
            if (gui.portal && !gui.portal->handle->closed) {
                const auto updated = gui.portal->bus.set_property("/org/freedesktop/portal/desktop",
                    "org.freedesktop.impl.portal.InputCapture", "SupportedCapabilities", {"u", std::uint64_t{0}});
                if (!updated) gui.error = "cannot publish input capture capabilities";
            }
        }
        remove_capture_global(gui, name);
        remove_display_global(gui, name);
        std::erase_if(gui.outputs, [&](auto& output) {
            if (output->id != name) return false;
            for (auto& surface : gui.surfaces) if (surface) {
                if ((surface->layer || surface->lock) && surface->output == name) request_surface_close(*surface, "output_removed");
                if (std::erase(surface->outputs, name)) surface->configure_pending = true;
            }
            if (output->logical) zxdg_output_v1_destroy(output->logical);
            if (output->power) zwlr_output_power_v1_destroy(output->power);
            wl_output_release(output->native); gui.outputs_pending = true; return true;
        });
        std::erase_if(gui.seats, [&](auto& seat) {
            if (seat->id != name) return false;
            remove_idle_seat(gui, name);
            if (gui.portal) for (auto& session : gui.portal->sessions)
                if (session.remote && session.remote->seat == name) session.remote->failed = true;
            if (gui.portal) for (auto& session : gui.portal->sessions)
                if (session.clipboard && session.clipboard->seat == name) session.clipboard->failed = true;
            for (auto& surface : gui.surfaces)
                if (surface && surface->popup_grab_seat == name) request_surface_close(*surface, "seat_removed");
            enqueue(*seat, {.type = Input::Type::blur, .surface = seat->keyboard_surface});
            enqueue(*seat, {.type = Input::Type::leave, .surface = seat->pointer_surface});
            enqueue(*seat, {.type = Input::Type::leave, .surface = seat->touch_surface, .touch = true});
            enqueue(*seat, {.type = Input::Type::ime_leave, .surface = seat->ime_surface,
                .revision = seat->ime_revision, .element = seat->ime_element});
            destroy_seat(*seat); return true;
        });
    },
};

void check_display(Gui& gui) {
    if (gui.error) throw std::runtime_error(gui.error);
    if (const int error = wl_display_get_error(gui.display)) {
        const wl_interface* interface = nullptr; std::uint32_t id = 0;
        const auto code = wl_display_get_protocol_error(gui.display, &interface, &id);
        throw std::runtime_error(std::string("Wayland: ") + std::strerror(error) +
            (interface ? " (" + std::string(interface->name) + " object " + std::to_string(id) + ", code " + std::to_string(code) + ")" : ""));
    }
}

bool synchronize(Gui& gui) {
    bool done = false;
    auto* sync = wl_display_sync(gui.display);
    if (!sync) throw std::runtime_error("cannot synchronize Wayland");
    const wl_callback_listener listener{
        .done = [](void* data, wl_callback*, std::uint32_t) { *static_cast<bool*>(data) = true; }
    };
    wl_callback_add_listener(sync, &listener, &done);
    try {
        while (!done) {
            if (read_signals(gui.owner)) throw std::runtime_error("cannot read runtime signal descriptor");
            if (gui.owner.requests.load(std::memory_order_acquire)) {
                wl_callback_destroy(sync);
                return false;
            }
            wl_display_dispatch_pending(gui.display);
            check_display(gui);
            if (done) break;
            if (wl_display_prepare_read(gui.display) < 0) continue;
            gui.read_prepared = true;
            std::array<pollfd, 3> fds{{
                {wl_display_get_fd(gui.display), POLLIN, 0},
                {gui.owner.wake_fd, POLLIN, 0},
                {gui.owner.signals ? gui.owner.signals->fd : -1, POLLIN, 0}
            }};
            if (wl_display_flush(gui.display) < 0) {
                if (errno == EAGAIN) fds[0].events |= POLLOUT;
                else throw std::runtime_error("cannot flush Wayland initialization");
            }
            const int result = poll(fds.data(), fds.size(), -1);
            if (result > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) wl_display_read_events(gui.display);
            else wl_display_cancel_read(gui.display);
            gui.read_prepared = false;
            if (result < 0 && errno != EINTR) throw std::runtime_error("poll Wayland initialization failed");
            if (fds[0].revents & POLLNVAL) throw std::runtime_error("Wayland initialization descriptor closed");
            if (fds[1].revents) {
                std::uint64_t value;
                while (read(gui.owner.wake_fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
            }
            check_display(gui);
        }
    } catch (...) {
        if (gui.read_prepared) { wl_display_cancel_read(gui.display); gui.read_prepared = false; }
        wl_callback_destroy(sync); throw;
    }
    wl_callback_destroy(sync);
    return true;
}

int outputs(lua_State* lua) {
    auto& gui = gui_state(lua);
    struct Record { std::uint32_t id; OutputState state; bool power_available; std::optional<bool> powered; };
    std::vector<Record> records;
    for (const auto& output : gui.outputs) if (output->ready)
        records.push_back({output->id, output->state, output->power != nullptr, output->powered});
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(records.size()), 0);
        for (std::size_t i = 0; i < records.size(); ++i) {
            const auto& record = records[i];
            const auto& value = record.state;
            lua_createtable(lua, 0, 16);
            string_field(lua, "name", value.name); string_field(lua, "description", value.description);
            string_field(lua, "make", value.make); string_field(lua, "model", value.model);
            lua_pushinteger(lua, record.id); lua_setfield(lua, -2, "id");
            lua_pushboolean(lua, record.power_available); lua_setfield(lua, -2, "power_available");
            if (record.powered) { lua_pushboolean(lua, *record.powered); lua_setfield(lua, -2, "powered"); }
            lua_pushinteger(lua, value.scale); lua_setfield(lua, -2, "scale");
            lua_pushinteger(lua, value.transform); lua_setfield(lua, -2, "transform");
            lua_pushinteger(lua, value.pixel_width); lua_setfield(lua, -2, "pixel_width");
            lua_pushinteger(lua, value.pixel_height); lua_setfield(lua, -2, "pixel_height");
            lua_pushinteger(lua, value.refresh_mhz); lua_setfield(lua, -2, "refresh_mhz");
            lua_pushinteger(lua, value.physical_width); lua_setfield(lua, -2, "physical_width_mm");
            lua_pushinteger(lua, value.physical_height); lua_setfield(lua, -2, "physical_height_mm");
            if (value.logical) {
                lua_pushinteger(lua, value.x); lua_setfield(lua, -2, "x");
                lua_pushinteger(lua, value.y); lua_setfield(lua, -2, "y");
                lua_pushinteger(lua, value.width); lua_setfield(lua, -2, "width");
                lua_pushinteger(lua, value.height); lua_setfield(lua, -2, "height");
            }
            lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }, 1);
}

int on_outputs(lua_State* lua) {
    auto& gui = gui_state(lua);
    gui.outputs_pending = replace_callback(lua, 1, gui.on_outputs, gui.owner.closing);
    lua_pushboolean(lua, true); return 1;
}

}

Gui::Gui(InvocationState& state) : owner(state), displays(std::make_unique<Displays>(*this)) {}

bool start_gui(InvocationState& state) {
    state.gui = std::make_unique<Gui>(state);
    auto& gui = *state.gui;
    gui.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!gui.xkb) throw std::runtime_error("cannot initialize xkbcommon");
    const char* locale = std::getenv("LC_ALL");
    if (!locale || !*locale) locale = std::getenv("LC_CTYPE");
    if (!locale || !*locale) locale = std::getenv("LANG");
    gui.compose = xkb_compose_table_new_from_locale(gui.xkb, locale && *locale ? locale : "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
    gui.fonts = pango_cairo_font_map_new();
    if (!gui.fonts) throw std::runtime_error("cannot initialize Pango font map");
    gui.text_context = pango_font_map_create_context(gui.fonts);
    if (!gui.text_context) throw std::runtime_error("cannot initialize Pango");
    gui.display = wl_display_connect(nullptr);
    if (!gui.display) throw std::runtime_error("cannot connect to Wayland");
    gui.registry = wl_display_get_registry(gui.display);
    if (!gui.registry) throw std::runtime_error("cannot create Wayland registry");
    wl_registry_add_listener(gui.registry, &registry_listener, &gui);
    if (!synchronize(gui) || !synchronize(gui)) return false;
    for (std::size_t i = 0; i < std::size(required_protocols); ++i)
        if (!(gui.protocols & (UINT32_C(1) << i)))
            throw std::runtime_error(std::string("compositor requires ") + required_protocols[i].first +
                " v" + std::to_string(required_protocols[i].second));
    gui.images.start(state.wake_fd);
    gui.accessibility = std::make_unique<Accessibility>(gui);
    return true;
}

void close_gui(Gui& gui) noexcept {
    if (gui.stopping) return;
    gui.stopping = true;
    gui.accessibility.reset();
    auto& state = gui.owner;
    if (gui.read_prepared) { wl_display_cancel_read(gui.display); gui.read_prepared = false; }
    close_media(gui);
    gui.images.stop();
    gui.portal.reset();
    if (gui.input_capture_manager) hyprland_input_capture_manager_v1_destroy(gui.input_capture_manager);
    if (gui.windows) {
        close_windows(*gui.windows);
        unref(state.lua, gui.windows->on_change); unref(state.lua, gui.windows->on_status);
    }
    close_captures(gui);
    close_idle(gui);
    if (gui.idle_notifier) ext_idle_notifier_v1_destroy(gui.idle_notifier);
    if (gui.idle_inhibit_manager) zwp_idle_inhibit_manager_v1_destroy(gui.idle_inhibit_manager);
    for (auto& surface : gui.surfaces) if (surface) retire_surface(surface);
    gui.session_lock.reset();
    if (gui.lock_manager) ext_session_lock_manager_v1_destroy(gui.lock_manager);
    gui.clipboard.close(state.lua);
    for (auto& seat : gui.seats) destroy_seat(*seat);
    gui.seats.clear();
    for (auto& output : gui.outputs) {
        if (output->power) zwlr_output_power_v1_destroy(output->power);
        if (output->logical) zxdg_output_v1_destroy(output->logical);
        if (output->native) wl_output_release(output->native);
    }
    gui.outputs.clear();
    gui.displays.reset();
    unref(state.lua, gui.on_outputs);
    if (gui.data_control) ext_data_control_manager_v1_destroy(gui.data_control);
    if (gui.virtual_keyboard) zwp_virtual_keyboard_manager_v1_destroy(gui.virtual_keyboard);
    if (gui.virtual_pointer) zwlr_virtual_pointer_manager_v1_destroy(gui.virtual_pointer);
    if (gui.focus_grabs) hyprland_focus_grab_manager_v1_destroy(gui.focus_grabs);
    if (gui.output_manager) zxdg_output_manager_v1_destroy(gui.output_manager);
    if (gui.data) wl_data_device_manager_destroy(gui.data);
    if (gui.text_input) zwp_text_input_manager_v3_destroy(gui.text_input);
    if (gui.cursors) wp_cursor_shape_manager_v1_destroy(gui.cursors);
    if (gui.fractions) wp_fractional_scale_manager_v1_destroy(gui.fractions);
    if (gui.viewporter) wp_viewporter_destroy(gui.viewporter);
    if (gui.layers) zwlr_layer_shell_v1_destroy(gui.layers);
    if (gui.importer) zxdg_importer_v2_destroy(gui.importer);
    if (gui.activation) xdg_activation_v1_destroy(gui.activation);
    if (gui.dialogs) xdg_wm_dialog_v1_destroy(gui.dialogs);
    if (gui.shell) xdg_wm_base_destroy(gui.shell);
    gui.buffers.clear();
    if (gui.shm) wl_shm_destroy(gui.shm);
    if (gui.compositor) wl_compositor_destroy(gui.compositor);
    if (gui.registry) wl_registry_destroy(gui.registry);
    if (gui.display) {
        wl_display_flush(gui.display);
        wl_display_disconnect(gui.display);
    }
    gui.display = nullptr;
    if (gui.text_context) g_object_unref(gui.text_context);
    if (gui.fonts) g_object_unref(gui.fonts);
    if (gui.compose) xkb_compose_table_unref(gui.compose);
    if (gui.xkb) xkb_context_unref(gui.xkb);
}

void begin_gui_shutdown(Gui& gui) {
    if (gui.read_prepared) { wl_display_cancel_read(gui.display); gui.read_prepared = false; }
    for (auto& binding : gui.media) if (binding && !binding->closed) binding->stop();
    for (auto& binding : gui.image_loads) if (binding) binding->image->cancelled = true;
    gui.images.request_stop();
    if (gui.accessibility) gui.accessibility->stop();
    if (gui.portal) gui.portal->stop();
    if (gui.session_lock) gui.session_lock->authentication.cancel();
}

bool advance_gui_shutdown(Gui& gui) {
    bool ready = gui.images.stopped.load(std::memory_order_acquire);
    for (auto& binding : gui.media) if (binding) ready &= binding->job.done.load(std::memory_order_acquire);
    if (gui.portal) {
        auto& portal = *gui.portal;
        for (auto& job : portal.print_jobs) ready &= job->done.load(std::memory_order_acquire);
        for (auto& job : portal.screenshots.jobs) ready &= job->done.load(std::memory_order_acquire);
    }
    return ready;
}

Gui::~Gui() { close_gui(*this); }

void prepare_gui(Gui& gui, WaitSet& wait) {
    assert(!gui.read_prepared);
    wl_display_dispatch_pending(gui.display);
    check_display(gui);
    gui.wait_offset = wait.append({wl_display_get_fd(gui.display), POLLIN, 0});
    gui.clipboard.prepare(wait);
    if (gui.accessibility) gui.accessibility->prepare(wait);
    if (gui.event_count || gui.outputs_pending || gui.focus_pending) wait.include_deadline(Clock::time_point::min());
    for (const auto& idle : gui.idle_notifications)
        if (idle && idle->pending) wait.include_deadline(Clock::time_point::min());
    for (const auto& seat : gui.seats) wait.include_deadline(seat->repeat_at);
    for (const auto& surface : gui.surfaces) if (surface) {
        if (surface->activation && !surface->activation->native)
            wait.include_deadline(Clock::time_point::min());
        if (surface->closed || surface->close_pending || (surface->configured && surface->configure_pending) || surface->grab_pending ||
            (surface->mapped && surface->popup_reposition_pending) ||
            (surface->dirty && surface->configured && !surface->frame && !surface->waiting_buffer))
            wait.include_deadline(Clock::time_point::min());
        for (const int index : surface->image_elements) {
            const auto& element = surface->elements[static_cast<std::size_t>(index)];
            if (element.image && !element.image_notified && element.image->ready())
                wait.include_deadline(Clock::time_point::min());
        }
    }
    if (gui.windows) prepare_windows(*gui.windows, wait);
    prepare_displays(*gui.displays, wait);
    prepare_captures(gui, wait);
    prepare_media(gui, wait);
    if (gui.portal) prepare_portal(*gui.portal, wait);
    if (gui.session_lock && !gui.session_lock->closed) prepare_session_lock(*gui.session_lock, wait);
    if (wl_display_prepare_read(gui.display) == 0) gui.read_prepared = true;
    else wait.include_deadline(Clock::time_point::min());
    if (wl_display_flush(gui.display) < 0) {
        if (errno == EAGAIN) wait.fds[gui.wait_offset].events |= POLLOUT;
        else {
            if (gui.read_prepared) { wl_display_cancel_read(gui.display); gui.read_prepared = false; }
            check_display(gui);
            throw std::runtime_error("cannot flush Wayland connection");
        }
    }
}

void read_gui(Gui& gui, const WaitSet& wait) {
    assert(gui.wait_offset < wait.fds.size() && wait.fds[gui.wait_offset].fd == wl_display_get_fd(gui.display));
    const auto events = wait.fds[gui.wait_offset].revents;
    if (gui.read_prepared) {
        if (events & POLLIN) wl_display_read_events(gui.display);
        else wl_display_cancel_read(gui.display);
        gui.read_prepared = false;
    }
    if (events & (POLLERR | POLLHUP | POLLNVAL)) {
        check_display(gui); throw std::runtime_error("Wayland display disconnected");
    }
    gui.clipboard.read(wait);
    wl_display_dispatch_pending(gui.display);
    check_display(gui);
    if (gui.windows) read_windows(*gui.windows, wait);
    if (gui.portal) read_portal(*gui.portal, wait);
    if (gui.session_lock && !gui.session_lock->closed) read_session_lock(*gui.session_lock, wait);
}

int dispatch_gui(Gui& gui) {
    auto& state = gui.owner;
    check_display(gui);
    if (gui.session_lock && !gui.session_lock->closed && dispatch_session_lock(*gui.session_lock) < 0) return -1;
    if (dispatch_idle(gui) < 0) return -1;
    if (dispatch_displays(*gui.displays) < 0) return -1;
    if (gui.portal && dispatch_portal(*gui.portal) < 0) return -1;
    if (gui.portal && gui.portal->handle->closed && gui.portal->stopped()) gui.portal.reset();
    for (auto& surface : gui.surfaces)
        if (surface && !surface->closed && !surface->close_pending && surface->dismiss_focus_loss &&
            surface->focus_seen && !surface_focus(*surface).within)
            request_surface_close(*surface, "focus_lost");
    for (auto& surface : gui.surfaces)
        if (surface && surface->close_pending && dispatch_close(*surface) < 0) return -1;
    for (auto& surface : gui.surfaces) {
        if (!surface || surface->closed || !std::exchange(surface->grab_pending, false)) continue;
        const auto generation = surface->grab_generation;
        if (notify_surface(*surface, surface->on_grab_cleared, generation) < 0) return -1;
        if (!surface->closed && !surface->grab && surface->grab_generation == generation && surface->dismiss_grab_cleared)
            request_surface_close(*surface, "grab_cleared");
    }
    for (auto& surface : gui.surfaces)
        if (surface && surface->close_pending && dispatch_close(*surface) < 0) return -1;
    if (gui.windows && deliver_observer(state.lua, *gui.windows) < 0) return -1;
    if (dispatch_captures(gui) < 0) return -1;
    if (dispatch_media(gui) < 0) return -1;
    if (std::exchange(gui.outputs_pending, false) && gui.on_outputs >= 0 && !state.requests.load(std::memory_order_relaxed) &&
        call_no_args(state.lua, gui.on_outputs) < 0) return -1;
    if (dispatch_input(gui) < 0) return -1;
    if (dispatch_clipboard(gui) < 0) return -1;
    if (gui.accessibility && gui.accessibility->dispatch() < 0) return -1;
    for (auto& surface : gui.surfaces)
        if (surface && surface->close_pending && dispatch_close(*surface) < 0) return -1;
    for (auto& surface : gui.surfaces) {
        if (!surface || surface->closed) continue;
        if (dispatch_activation(*surface) < 0) return -1;
        if (surface->closed) continue;
        if (surface->configured && std::exchange(surface->configure_pending, false) &&
            notify_surface(*surface, surface->on_configure) < 0) return -1;
        if (surface->closed) continue;
        const auto revision = surface->revision;
        layout(*surface);
        for (std::size_t i = 0; !surface->closed && surface->revision == revision && i < surface->image_elements.size(); ++i) {
            const int index = surface->image_elements[i];
            auto& element = surface->elements[static_cast<std::size_t>(index)];
            if (!element.image) continue;
            if (!element.image->icon.empty()) {
                const auto pixels = static_cast<int>(std::clamp(std::ceil(element.image->icon_size * surface->scale), 1.0, 4096.0));
                if (element.image->pixels != pixels) {
                    auto image = std::make_shared<Image>(gui.images);
                    image->icon = element.image->icon; image->theme = element.image->theme; image->pixels = pixels;
                    image->icon_size = element.image->icon_size;
                    element.image = std::move(image); element.image_notified = false;
                }
            }
            gui.images.submit(element.image);
            if (element.image_notified || !element.image->ready()) continue;
            element.image_notified = true; invalidate_element(*surface, index, geometry_changed);
            if (notify_element(*surface, index, "loaded", element.image) < 0) return -1;
        }
    }
    for (auto& surface : gui.surfaces)
        if (surface && !surface->closed && dispatch_scroll(*surface) < 0) return -1;
    gui.focus_pending = false;
    for (auto& surface : gui.surfaces) {
        if (!surface || surface->closed || surface->close_pending) continue;
        const auto current = surface_focus(*surface);
        if (current != std::exchange(surface->reported_focus, current) &&
            notify_surface(*surface, surface->on_focus_change) < 0) return -1;
    }
    for (auto& seat : gui.seats) update_ime(*seat);
    for (auto& surface : gui.surfaces) if (surface && surface->closed) retire_surface(surface);
    std::erase_if(gui.buffers, [&](const auto& buffer) { return !buffer->busy && !find_surface(gui, buffer->surface); });
    for (auto& surface : gui.surfaces)
        if (surface && !state.requests.load(std::memory_order_relaxed)) render(*surface);
    for (auto& surface : gui.surfaces)
        if (surface && !state.requests.load(std::memory_order_relaxed)) initialize_popup(*surface);
    for (auto& surface : gui.surfaces)
        if (surface && !state.requests.load(std::memory_order_relaxed)) reposition_popup(*surface);
    return 0;
}

void open_gui(lua_State* lua) {
    register_portal(lua);
    register_surfaces(lua);
    register_session_lock(lua);
    register_idle(lua);
    register_displays(lua);
    register_clipboard(lua);
    register_media(lua);
    const luaL_Reg functions[] = {
        {"outputs", operation_call<outputs>}, {"on_outputs", operation_call<on_outputs>},
        {nullptr, nullptr}
    };
    luaL_setfuncs(lua, functions, 0);
}

}
