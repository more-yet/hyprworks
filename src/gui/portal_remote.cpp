#include "../runtime/wait.hpp"
#include <algorithm>
#include "gui.hpp"
#include "portal.hpp"
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {
std::uint32_t timestamp() {
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        dbus::Clock::now().time_since_epoch()).count());
}
void coordinate(double value) {
    if (!std::isfinite(value) || std::abs(value) > 1000000)
        throw std::runtime_error("remote input coordinate exceeds limit");
}
}

PortalRemote::PortalRemote(Portal& owner, std::uint32_t granted) : portal(owner), devices(granted), zone_set(owner.zone_set) {
    try {
        auto& gui = portal.gui;
        if (!devices || (devices & ~3U) || gui.seats.empty() ||
            ((devices & 1) && !gui.virtual_keyboard) || ((devices & 2) && !gui.virtual_pointer))
            throw std::runtime_error("remote input devices are unavailable");
        auto& target = *gui.seats.front();
        seat = target.id;
        if (devices & 1) {
            const xkb_rule_names names{};
            auto* keymap = target.keys ? xkb_keymap_ref(xkb_state_get_keymap(target.keys)) :
                xkb_keymap_new_from_names(gui.xkb, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
            if (!keymap) throw std::runtime_error("cannot create remote keyboard map");
            state = xkb_state_new(keymap);
            xkb_keymap_unref(keymap);
            if (!state) throw std::runtime_error("cannot create remote keyboard state");
            std::unique_ptr<char, decltype(&free)> data(xkb_keymap_get_as_string(xkb_state_get_keymap(state), XKB_KEYMAP_FORMAT_TEXT_V1), free);
            if (!data) throw std::runtime_error("cannot serialize remote keyboard map");
            const auto size = std::strlen(data.get()) + 1;
            if (size > 1024 * 1024) throw std::runtime_error("remote keyboard map exceeds limit");
            keymap_size = static_cast<std::uint32_t>(size);
            keymap_fd = memfd_create("hyprworks-remote-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
            if (keymap_fd < 0 || ftruncate(keymap_fd, keymap_size) < 0)
                throw std::runtime_error("cannot allocate remote keyboard map");
            auto* mapping = mmap(nullptr, size, PROT_WRITE, MAP_SHARED, keymap_fd, 0);
            if (mapping == MAP_FAILED) throw std::runtime_error("cannot map remote keyboard map");
            std::memcpy(mapping, data.get(), size);
            munmap(mapping, size);
            if (fcntl(keymap_fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) < 0)
                throw std::runtime_error("cannot seal remote keyboard map");
            keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(gui.virtual_keyboard, target.native);
            if (!keyboard) throw std::runtime_error("cannot create remote keyboard");
            zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, keymap_fd, keymap_size);
        }
        if (devices & 2) {
            if (portal.zones.empty()) throw std::runtime_error("remote pointer has no outputs");
            origin_x = portal.zones.front().x; origin_y = portal.zones.front().y;
            std::int64_t right = origin_x, bottom = origin_y;
            for (const auto& zone : portal.zones) {
                origin_x = std::min(origin_x, zone.x); origin_y = std::min(origin_y, zone.y);
                right = std::max(right, std::int64_t(zone.x) + zone.width);
                bottom = std::max(bottom, std::int64_t(zone.y) + zone.height);
            }
            if (right <= origin_x || bottom <= origin_y || right - origin_x > 1000000 || bottom - origin_y > 1000000)
                throw std::runtime_error("remote pointer output geometry exceeds limit");
            width = static_cast<std::uint32_t>(right - origin_x); height = static_cast<std::uint32_t>(bottom - origin_y);
            pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(gui.virtual_pointer, target.native);
            if (!pointer) throw std::runtime_error("cannot create remote pointer");
        }
    } catch (...) { clear(); throw; }
}
PortalRemote::~PortalRemote() { clear(); }
void PortalRemote::release_keys() {
    if (!keyboard) return;
    for (std::uint32_t i = 0; i < keys.size(); ++i) if (keys[i]) key(i, false);
}
void PortalRemote::release_buttons() {
    if (!pointer) return;
    for (std::uint32_t i = 0; i < buttons.size(); ++i) if (buttons[i]) button(i, false);
    scroll_x = 0; scroll_y = 0;
}
void PortalRemote::clear() {
    release_keys(); release_buttons();
    if (eis_keyboard) { eis_device_remove(eis_keyboard); eis_keyboard = eis_device_unref(eis_keyboard); }
    if (eis_pointer) { eis_device_remove(eis_pointer); eis_pointer = eis_device_unref(eis_pointer); }
    if (eis_seat_handle) { eis_seat_remove(eis_seat_handle); eis_seat_handle = eis_seat_unref(eis_seat_handle); }
    if (client) { eis_client_disconnect(client); client = eis_client_unref(client); }
    if (context) context = eis_unref(context);
    if (keyboard) zwp_virtual_keyboard_v1_destroy(std::exchange(keyboard, nullptr));
    if (pointer) zwlr_virtual_pointer_v1_destroy(std::exchange(pointer, nullptr));
    if (state) xkb_state_unref(std::exchange(state, nullptr));
    if (keymap_fd >= 0) close(std::exchange(keymap_fd, -1));
}
int PortalRemote::connect() {
    if (context) throw std::runtime_error("remote input transport is already connected");
    context = eis_new(this);
    if (!context || eis_setup_backend_fd(context) < 0) {
        if (context) context = eis_unref(context);
        throw std::runtime_error("cannot create remote EIS transport");
    }
    const int fd = eis_backend_fd_add_client(context);
    if (fd < 0) { context = eis_unref(context); throw std::runtime_error("cannot connect remote EIS transport"); }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd); context = eis_unref(context);
        throw std::runtime_error("cannot protect remote EIS descriptor");
    }
    return fd;
}
void PortalRemote::key(std::uint32_t code, bool pressed) {
    if (!keyboard || code >= keys.size() || code + 8 > xkb_keymap_max_keycode(xkb_state_get_keymap(state)))
        throw std::runtime_error("remote keyboard key is unavailable");
    if (keys[code] == pressed) return;
    keys[code] = pressed;
    zwp_virtual_keyboard_v1_key(keyboard, timestamp(), code, pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    xkb_state_update_key(state, code + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    zwp_virtual_keyboard_v1_modifiers(keyboard, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED), xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
        xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE));
}
void PortalRemote::button(std::uint32_t code, bool pressed) {
    if (!pointer || code < BTN_MOUSE || code >= BTN_JOYSTICK)
        throw std::runtime_error("remote pointer button is unavailable");
    if (buttons[code] == pressed) return;
    buttons[code] = pressed;
    zwlr_virtual_pointer_v1_button(pointer, timestamp(), code, pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(pointer);
}
void PortalRemote::motion(double x, double y) {
    if (!pointer) throw std::runtime_error("remote pointer was not granted");
    coordinate(x); coordinate(y);
    zwlr_virtual_pointer_v1_motion(pointer, timestamp(), wl_fixed_from_double(x), wl_fixed_from_double(y));
    zwlr_virtual_pointer_v1_frame(pointer);
}
void PortalRemote::absolute(double x, double y) {
    if (!pointer) throw std::runtime_error("remote pointer was not granted");
    coordinate(x); coordinate(y);
    if (x < 0 || y < 0 || x >= width || y >= height ||
        std::ranges::none_of(portal.zones, [&](const auto& zone) {
            return x + origin_x >= zone.x && y + origin_y >= zone.y &&
                x + origin_x < double(zone.x) + zone.width && y + origin_y < double(zone.y) + zone.height;
        })) throw std::runtime_error("remote pointer position is outside the outputs");
    zwlr_virtual_pointer_v1_motion_absolute(pointer, timestamp(), static_cast<std::uint32_t>(x),
        static_cast<std::uint32_t>(y), width, height);
    zwlr_virtual_pointer_v1_frame(pointer);
}
void PortalRemote::scroll(double x, double y, bool discrete, bool stop_x, bool stop_y) {
    if (!pointer) throw std::runtime_error("remote pointer was not granted");
    coordinate(x); coordinate(y);
    if (discrete) {
        scroll_x += x; scroll_y += y;
        const auto dx = static_cast<std::int32_t>(scroll_x / 120), dy = static_cast<std::int32_t>(scroll_y / 120);
        scroll_x -= dx * 120; scroll_y -= dy * 120;
        if (dx) {
            zwlr_virtual_pointer_v1_axis_discrete(pointer, timestamp(), WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(dx * 10.0), dx);
            zwlr_virtual_pointer_v1_axis_source(pointer, WL_POINTER_AXIS_SOURCE_WHEEL);
        }
        if (dy) {
            zwlr_virtual_pointer_v1_axis_discrete(pointer, timestamp(), WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(dy * 10.0), dy);
            zwlr_virtual_pointer_v1_axis_source(pointer, WL_POINTER_AXIS_SOURCE_WHEEL);
        }
    } else {
        if (x) {
            zwlr_virtual_pointer_v1_axis(pointer, timestamp(), WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(x));
            zwlr_virtual_pointer_v1_axis_source(pointer, WL_POINTER_AXIS_SOURCE_FINGER);
        }
        if (y) {
            zwlr_virtual_pointer_v1_axis(pointer, timestamp(), WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(y));
            zwlr_virtual_pointer_v1_axis_source(pointer, WL_POINTER_AXIS_SOURCE_FINGER);
        }
        if ((stop_x || stop_y) && (x || y)) zwlr_virtual_pointer_v1_frame(pointer);
        if (stop_x) {
            zwlr_virtual_pointer_v1_axis_stop(pointer, timestamp(), WL_POINTER_AXIS_HORIZONTAL_SCROLL);
            zwlr_virtual_pointer_v1_axis_source(pointer, WL_POINTER_AXIS_SOURCE_FINGER);
        }
        if (stop_y) {
            zwlr_virtual_pointer_v1_axis_stop(pointer, timestamp(), WL_POINTER_AXIS_VERTICAL_SCROLL);
            zwlr_virtual_pointer_v1_axis_source(pointer, WL_POINTER_AXIS_SOURCE_FINGER);
        }
    }
    zwlr_virtual_pointer_v1_frame(pointer);
}
void PortalRemote::prepare(WaitSet& wait) {
    if (failed) wait.include_deadline(dbus::Clock::time_point::min());
    if (!context) return;
    wait.append({eis_get_fd(context), POLLIN, 0});
    if (auto* event = eis_peek_event(context)) {
        eis_event_unref(event);
        wait.include_deadline(dbus::Clock::time_point::min());
    }
}
void PortalRemote::dispatch() {
    if (!context || failed) return;
    eis_dispatch(context);
    for (unsigned count = 0; count < 256; ++count) {
        std::unique_ptr<eis_event, decltype(&eis_event_unref)> event(eis_get_event(context), eis_event_unref);
        if (!event) break;
        auto* value = event.get();
        auto* device = eis_event_get_device(value);
        const auto type = eis_event_get_type(value);
        try {
            switch (type) {
            case EIS_EVENT_CLIENT_CONNECT: {
                auto* incoming = eis_event_get_client(value);
                if (client || !eis_client_is_sender(incoming)) {
                    eis_client_disconnect(incoming); failed = true; break;
                }
                client = eis_client_ref(incoming);
                eis_client_connect(client);
                eis_seat_handle = eis_client_new_seat(client, "Hyprworks remote desktop");
                if (!eis_seat_handle) throw std::runtime_error("cannot create remote EIS seat");
                if (keyboard) eis_seat_configure_capability(eis_seat_handle, EIS_DEVICE_CAP_KEYBOARD);
                if (pointer) for (const auto capability : {EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_POINTER_ABSOLUTE,
                    EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL}) eis_seat_configure_capability(eis_seat_handle, capability);
                eis_seat_add(eis_seat_handle);
                break;
            }
            case EIS_EVENT_CLIENT_DISCONNECT:
                release_keys(); release_buttons(); failed = true;
                break;
            case EIS_EVENT_SEAT_BIND: {
                if (eis_keyboard) {
                    release_keys(); keyboard_active = false;
                    eis_device_remove(eis_keyboard); eis_keyboard = eis_device_unref(eis_keyboard);
                }
                if (eis_pointer) {
                    release_buttons(); pointer_active = false;
                    eis_device_remove(eis_pointer); eis_pointer = eis_device_unref(eis_pointer);
                }
                if (keyboard && eis_event_seat_has_capability(value, EIS_DEVICE_CAP_KEYBOARD)) {
                    eis_keyboard = eis_seat_new_device(eis_seat_handle);
                    if (!eis_keyboard) throw std::runtime_error("cannot create EIS keyboard");
                    eis_device_configure_type(eis_keyboard, EIS_DEVICE_TYPE_VIRTUAL);
                    eis_device_configure_name(eis_keyboard, "Hyprworks keyboard");
                    eis_device_configure_capability(eis_keyboard, EIS_DEVICE_CAP_KEYBOARD);
                    auto* map = eis_device_new_keymap(eis_keyboard, EIS_KEYMAP_TYPE_XKB, keymap_fd, keymap_size);
                    if (!map) throw std::runtime_error("cannot create EIS keyboard map");
                    eis_keymap_add(map); eis_keymap_unref(map);
                    eis_device_add(eis_keyboard); eis_device_resume(eis_keyboard);
                }
                bool has_pointer = false;
                for (const auto capability : {EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_POINTER_ABSOLUTE,
                    EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL}) has_pointer |= eis_event_seat_has_capability(value, capability);
                if (pointer && has_pointer) {
                    eis_pointer = eis_seat_new_device(eis_seat_handle);
                    if (!eis_pointer) throw std::runtime_error("cannot create EIS pointer");
                    eis_device_configure_type(eis_pointer, EIS_DEVICE_TYPE_VIRTUAL);
                    eis_device_configure_name(eis_pointer, "Hyprworks pointer");
                    for (const auto capability : {EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_POINTER_ABSOLUTE,
                        EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL})
                        if (eis_event_seat_has_capability(value, capability)) eis_device_configure_capability(eis_pointer, capability);
                    if (eis_event_seat_has_capability(value, EIS_DEVICE_CAP_POINTER_ABSOLUTE)) {
                        for (const auto& output : portal.gui.outputs) {
                            if (!output->ready || !output->state.logical) continue;
                            const auto& state = output->state;
                            auto* region = eis_device_new_region(eis_pointer);
                            if (!region) throw std::runtime_error("cannot create EIS output region");
                            eis_region_set_offset(region, static_cast<std::uint32_t>(state.x - origin_x),
                                static_cast<std::uint32_t>(state.y - origin_y));
                            eis_region_set_size(region, static_cast<std::uint32_t>(state.width), static_cast<std::uint32_t>(state.height));
                            eis_region_set_mapping_id(region, ("output:" + std::to_string(output->id)).c_str());
                            eis_region_add(region); eis_region_unref(region);
                        }
                    }
                    eis_device_add(eis_pointer); eis_device_resume(eis_pointer);
                }
                break;
            }
            case EIS_EVENT_DEVICE_CLOSED:
                if (device == eis_keyboard) {
                    release_keys(); keyboard_active = false; eis_keyboard = eis_device_unref(eis_keyboard);
                }
                if (device == eis_pointer) {
                    release_buttons(); pointer_active = false; eis_pointer = eis_device_unref(eis_pointer);
                }
                break;
            case EIS_EVENT_DEVICE_START_EMULATING:
            case EIS_EVENT_DEVICE_STOP_EMULATING:
                if (device == eis_keyboard) { release_keys(); keyboard_active = type == EIS_EVENT_DEVICE_START_EMULATING; }
                if (device == eis_pointer) { release_buttons(); pointer_active = type == EIS_EVENT_DEVICE_START_EMULATING; }
                break;
            case EIS_EVENT_KEYBOARD_KEY:
                if (device == eis_keyboard && keyboard_active)
                    key(eis_event_keyboard_get_key(value), eis_event_keyboard_get_key_is_press(value));
                break;
            case EIS_EVENT_POINTER_MOTION:
                if (device == eis_pointer && pointer_active) motion(eis_event_pointer_get_dx(value), eis_event_pointer_get_dy(value));
                break;
            case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
                if (device == eis_pointer && pointer_active)
                    absolute(eis_event_pointer_get_absolute_x(value), eis_event_pointer_get_absolute_y(value));
                break;
            case EIS_EVENT_BUTTON_BUTTON:
                if (device == eis_pointer && pointer_active) button(eis_event_button_get_button(value), eis_event_button_get_is_press(value));
                break;
            case EIS_EVENT_SCROLL_DELTA:
                if (device == eis_pointer && pointer_active) scroll(eis_event_scroll_get_dx(value), eis_event_scroll_get_dy(value), false);
                break;
            case EIS_EVENT_SCROLL_DISCRETE:
                if (device == eis_pointer && pointer_active)
                    scroll(eis_event_scroll_get_discrete_dx(value), eis_event_scroll_get_discrete_dy(value), true);
                break;
            case EIS_EVENT_SCROLL_STOP:
            case EIS_EVENT_SCROLL_CANCEL:
                if (device == eis_pointer && pointer_active)
                    scroll(0, 0, false, eis_event_scroll_get_stop_x(value), eis_event_scroll_get_stop_y(value));
                break;
            case EIS_EVENT_FRAME:
                if (device == eis_keyboard && keyboard_active)
                    eis_device_keyboard_send_xkb_modifiers(eis_keyboard, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
                        xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED), xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
                        xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE));
                break;
            default: break;
            }
        } catch (...) { release_keys(); release_buttons(); failed = true; break; }
        if (failed) break;
    }
}
}
