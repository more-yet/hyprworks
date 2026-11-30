#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "media.hpp"
#ifdef HYPRWORKS_HAS_PORTAL
#include "portal.hpp"
#endif

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <unistd.h>

namespace hyprworks::lua {

namespace {

using Clock = std::chrono::steady_clock;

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
            for (auto& surface : output.gui->surfaces) if (surface) update_scale(*surface);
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
            const auto bind = [&]<class T>(T*& target, const wl_interface& type, std::uint32_t maximum, std::uint32_t minimum = 1) {
                if (target || std::strcmp(interface, type.name) || version < minimum) return false;
                target = static_cast<T*>(wl_registry_bind(registry, name, &type, std::min(version, maximum)));
                if (!target) throw std::runtime_error("cannot bind Wayland global");
                return true;
            };
            bind(gui.compositor, wl_compositor_interface, 6, 4);
            bind(gui.shm, wl_shm_interface, 1);
            if (bind(gui.shell, xdg_wm_base_interface, 6, 3))
                xdg_wm_base_add_listener(gui.shell, &shell_listener, &gui);
            bind(gui.layers, zwlr_layer_shell_v1_interface, 4, 4);
            bind(gui.importer, zxdg_importer_v2_interface, 1);
            bind(gui.activation, xdg_activation_v1_interface, 1);
            bind(gui.dialogs, xdg_wm_dialog_v1_interface, 1);
            bind(gui.viewporter, wp_viewporter_interface, 1);
            bind(gui.fractions, wp_fractional_scale_manager_v1_interface, 1);
            bind(gui.cursors, wp_cursor_shape_manager_v1_interface, 1);
            bind(gui.text_input, zwp_text_input_manager_v3_interface, 1);
            bind(gui.data, wl_data_device_manager_interface, 3, 3);
            bind(gui.data_control, ext_data_control_manager_v1_interface, 1);
            bind(gui.focus_grabs, hyprland_focus_grab_manager_v1_interface, 1);
            bind(gui.output_manager, zxdg_output_manager_v1_interface, 3, 3);
#ifdef HYPRWORKS_HAS_PORTAL
            if (bind(gui.input_capture_manager, hyprland_input_capture_manager_v1_interface, 2, 2))
                gui.input_capture_manager_name = name;
#endif
            bind_captures(gui, registry, name, interface);
            if (!std::strcmp(interface, wl_output_interface.name) && version >= 4) {
                if (gui.outputs.size() >= 128) throw std::runtime_error("output limit reached");
                auto& output = gui.outputs.emplace_back(std::make_unique<Output>());
                output->gui = &gui; output->id = name;
                output->native = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, 4));
                if (!output->native) throw std::runtime_error("cannot bind output");
                wl_output_add_listener(output->native, &output_listener, output.get());
            }
            if (!std::strcmp(interface, wl_seat_interface.name) && version >= 5) {
                if (gui.seats.size() >= 8) throw std::runtime_error("seat limit reached");
                auto& seat = gui.seats.emplace_back(std::make_unique<Seat>());
                seat->gui = &gui; seat->id = name;
                seat->native = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 8u)));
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
#ifdef HYPRWORKS_HAS_PORTAL
        if (name == gui.input_capture_manager_name) {
            if (gui.portal) for (std::size_t i = gui.portal->sessions.size(); i-- > 0;)
                if (gui.portal->sessions[i].kind == PortalSession::Kind::input) gui.portal->close_session(i);
            hyprland_input_capture_manager_v1_destroy(gui.input_capture_manager);
            gui.input_capture_manager = nullptr; gui.input_capture_manager_name = 0;
        }
#endif
        remove_capture_global(gui, name);
        const auto removed_outputs = std::erase_if(gui.outputs, [&](auto& output) {
            if (output->id != name) return false;
            for (auto& surface : gui.surfaces) if (surface) {
                if (surface->layer && surface->output == name) request_surface_close(*surface, "output_removed");
                if (std::erase(surface->outputs, name)) surface->configure_pending = true;
            }
            if (output->logical) zxdg_output_v1_destroy(output->logical);
            wl_output_release(output->native); gui.outputs_pending = true; return true;
        });
        if (removed_outputs)
            for (auto& surface : gui.surfaces) if (surface) update_scale(*surface);
        std::erase_if(gui.seats, [&](auto& seat) {
            if (seat->id != name) return false;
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

void synchronize(Gui& gui) {
    bool done = false;
    auto* sync = wl_display_sync(gui.display);
    if (!sync) throw std::runtime_error("cannot synchronize Wayland");
    const wl_callback_listener listener{
        .done = [](void* data, wl_callback*, std::uint32_t) { *static_cast<bool*>(data) = true; }
    };
    wl_callback_add_listener(sync, &listener, &done);
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    try {
        while (!done) {
            wl_display_dispatch_pending(gui.display);
            check_display(gui);
            if (done) break;
            if (Clock::now() >= deadline) throw std::runtime_error("Wayland initialization timed out");
            if (wl_display_prepare_read(gui.display) < 0) continue;
            gui.read_prepared = true;
            pollfd fd{wl_display_get_fd(gui.display), POLLIN, 0};
            if (wl_display_flush(gui.display) < 0) {
                if (errno == EAGAIN) fd.events |= POLLOUT;
                else { wl_display_cancel_read(gui.display); gui.read_prepared = false; check_display(gui); }
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            const int result = poll(&fd, 1, static_cast<int>(std::max<std::int64_t>(remaining, 0)));
            if (result > 0 && (fd.revents & POLLIN)) wl_display_read_events(gui.display);
            else wl_display_cancel_read(gui.display);
            gui.read_prepared = false;
            if (result < 0 && errno != EINTR) throw std::runtime_error("poll Wayland initialization failed");
            check_display(gui);
        }
    } catch (...) {
        if (gui.read_prepared) { wl_display_cancel_read(gui.display); gui.read_prepared = false; }
        wl_callback_destroy(sync); throw;
    }
    wl_callback_destroy(sync);
}

int outputs(lua_State* lua) {
    auto& gui = gui_state(lua);
    struct Record { std::uint32_t id; OutputState state; };
    std::vector<Record> records;
    for (const auto& output : gui.outputs) if (output->ready) records.push_back({output->id, output->state});
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(records.size()), 0);
        for (std::size_t i = 0; i < records.size(); ++i) {
            const auto& record = records[i];
            const auto& value = record.state;
            lua_createtable(lua, 0, 16);
            string_field(lua, "name", value.name); string_field(lua, "description", value.description);
            string_field(lua, "make", value.make); string_field(lua, "model", value.model);
            lua_pushinteger(lua, record.id); lua_setfield(lua, -2, "id");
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

int capabilities(lua_State* lua) {
    auto& gui = gui_state(lua);
    const bool layer = gui.layers, fraction = gui.fractions && gui.viewporter, ime = gui.text_input, clipboard = gui.data, grab = gui.focus_grabs;
    const bool logical = gui.output_manager;
    const bool workspace_capture = gui.capture_manager && gui.workspace_capture_manager && gui.capture_workspaces;
    const bool external_parent = gui.importer, activation = gui.activation, modal = gui.dialogs;
    lua_createtable(lua, 0, 10);
    lua_pushboolean(lua, external_parent); lua_setfield(lua, -2, "external_parent");
    lua_pushboolean(lua, activation); lua_setfield(lua, -2, "activation");
    lua_pushboolean(lua, modal); lua_setfield(lua, -2, "modal");
    lua_pushboolean(lua, workspace_capture); lua_setfield(lua, -2, "workspace_capture");
    lua_pushboolean(lua, layer); lua_setfield(lua, -2, "layer_shell");
    lua_pushboolean(lua, fraction); lua_setfield(lua, -2, "fractional_scale");
    lua_pushboolean(lua, ime); lua_setfield(lua, -2, "text_input");
    lua_pushboolean(lua, clipboard); lua_setfield(lua, -2, "clipboard");
    lua_pushboolean(lua, gui.data_control != nullptr); lua_setfield(lua, -2, "background_clipboard");
    lua_pushboolean(lua, grab); lua_setfield(lua, -2, "focus_grab");
    lua_pushboolean(lua, logical); lua_setfield(lua, -2, "logical_outputs");
    return 1;
}

}

Gui::Gui(InvocationState& state) : owner(state) {}

void start_gui(InvocationState& state) {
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
    synchronize(gui); synchronize(gui);
    if (!gui.compositor || !gui.shm || !gui.shell) throw std::runtime_error("compositor requires wl_compositor v4, wl_shm and xdg-shell v3");
    gui.images.start(state.wake_fd);
}

void close_gui(Gui& gui) noexcept {
    if (gui.stopping) return;
    gui.stopping = true;
    auto& state = gui.owner;
    if (gui.read_prepared) { wl_display_cancel_read(gui.display); gui.read_prepared = false; }
    close_media(gui);
    gui.images.stop();
#ifdef HYPRWORKS_HAS_PORTAL
    gui.portal.reset();
    if (gui.input_capture_manager) hyprland_input_capture_manager_v1_destroy(gui.input_capture_manager);
#endif
    if (gui.windows) {
        close_windows(*gui.windows);
        unref(state.lua, gui.windows->on_change); unref(state.lua, gui.windows->on_status);
    }
    close_captures(gui);
    for (auto& surface : gui.surfaces) if (surface) retire_surface(surface);
    for (auto& transfer : gui.transfers) {
        if (transfer.fd >= 0) close(transfer.fd);
        unref(state.lua, transfer.callback);
    }
    gui.transfers.clear();
    for (auto& seat : gui.seats) destroy_seat(*seat);
    gui.seats.clear();
    for (auto& output : gui.outputs) {
        if (output->logical) zxdg_output_v1_destroy(output->logical);
        if (output->native) wl_output_release(output->native);
    }
    gui.outputs.clear();
    unref(state.lua, gui.on_outputs);
    unref(state.lua, gui.on_clipboard);
    if (gui.data_control) ext_data_control_manager_v1_destroy(gui.data_control);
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
    if (gui.display) wl_display_disconnect(gui.display);
    gui.display = nullptr;
    if (gui.text_context) g_object_unref(gui.text_context);
    if (gui.fonts) g_object_unref(gui.fonts);
    if (gui.compose) xkb_compose_table_unref(gui.compose);
    if (gui.xkb) xkb_context_unref(gui.xkb);
}

Gui::~Gui() { close_gui(*this); }

void prepare_gui(Gui& gui, WaitSet& wait) {
    assert(!gui.read_prepared);
    wl_display_dispatch_pending(gui.display);
    check_display(gui);
    gui.wait_offset = wait.append({wl_display_get_fd(gui.display), POLLIN, 0});
    gui.transfer_wait_count = gui.transfers.size();
    for (const auto& transfer : gui.transfers) {
        wait.fds.push_back({transfer.fd, static_cast<short>(transfer.source ? POLLOUT : POLLIN), 0});
        wait.due(transfer.fd < 0 ? Clock::time_point::min() : transfer.deadline);
    }
    if (gui.event_count || gui.outputs_pending || gui.focus_pending || gui.clipboard_pending) wait.due(Clock::time_point::min());
    for (const auto& seat : gui.seats) wait.due(seat->repeat_at);
    for (const auto& surface : gui.surfaces) if (surface) {
        if (surface->activation)
            wait.due(surface->activation->native ? surface->activation->deadline : Clock::time_point::min());
        if (surface->closed || surface->close_pending || (surface->configured && surface->configure_pending) || surface->grab_pending ||
            (surface->mapped && surface->popup_reposition_pending) ||
            (surface->dirty && surface->configured && !surface->frame && !surface->waiting_buffer))
            wait.due(Clock::time_point::min());
        for (const int index : surface->image_elements) {
            const auto& element = surface->elements[static_cast<std::size_t>(index)];
            if (element.image && !element.image_notified && element.image->ready.load(std::memory_order_acquire))
                wait.due(Clock::time_point::min());
        }
    }
    if (gui.windows) prepare_windows(*gui.windows, wait);
    prepare_captures(gui, wait);
    prepare_media(gui, wait);
#ifdef HYPRWORKS_HAS_PORTAL
    if (gui.portal) prepare_portal(*gui.portal, wait);
#endif
    if (wl_display_prepare_read(gui.display) == 0) gui.read_prepared = true;
    else wait.due(Clock::time_point::min());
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
    for (std::size_t i = 0; i < gui.transfer_wait_count; ++i)
        transfer_io(gui.transfers[i], wait.fds[gui.wait_offset + 1 + i].revents);
    wl_display_dispatch_pending(gui.display);
    check_display(gui);
    if (gui.windows) read_windows(*gui.windows, wait);
#ifdef HYPRWORKS_HAS_PORTAL
    if (gui.portal) read_portal(*gui.portal, wait);
#endif
}

int dispatch_gui(Gui& gui) {
    auto& state = gui.owner;
    check_display(gui);
#ifdef HYPRWORKS_HAS_PORTAL
    if (gui.portal) dispatch_portal(*gui.portal);
#endif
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
            if (!element.image->submitted) gui.images.submit(element.image);
            if (element.image_notified || !element.image->ready.load(std::memory_order_acquire)) continue;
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
#ifdef HYPRWORKS_HAS_PORTAL
    register_portal(lua);
#endif
    register_surfaces(lua);
    register_input(lua);
    register_media(lua);
    const luaL_Reg functions[] = {
        {"outputs", operation_call<outputs>}, {"on_outputs", operation_call<on_outputs>}, {"capabilities", operation_call<capabilities>},
        {nullptr, nullptr}
    };
    luaL_setfuncs(lua, functions, 0);
}

}
