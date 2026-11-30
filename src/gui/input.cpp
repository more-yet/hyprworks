#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "media.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/input-event-codes.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace hyprworks::lua {

using Clock = std::chrono::steady_clock;

static Seat* find_seat(Gui& gui, std::uint32_t id) {
    for (auto& seat : gui.seats) if (seat->id == id) return seat.get();
    return nullptr;
}

static std::uint64_t surface_id(wl_surface* native) {
    auto* surface = native ? static_cast<Surface*>(wl_surface_get_user_data(native)) : nullptr;
    return surface ? surface->id : 0;
}

void enqueue(Seat& seat, Input event) {
    auto& gui = *seat.gui;
    if (gui.event_count == gui.events.size()) {
        gui.error = "Wayland input queue limit reached";
        return;
    }
    event.seat = seat.id;
    event.keyboard_generation = seat.keyboard_generation;
    if (const auto* surface = find_surface(gui, event.surface)) event.generation = surface->input_generation;
    gui.events[gui.event_count++] = std::move(event);
}

static Input key_event(Seat& seat, std::uint32_t key, bool pressed, std::uint32_t serial) {
    Input event;
    event.type = Input::Type::key; event.surface = seat.keyboard_surface; event.code = key;
    event.serial = serial; event.pressed = pressed;
    if (!seat.keys) return event;
    event.key = xkb_state_key_get_one_sym(seat.keys, key + 8);
    event.shift = xkb_state_mod_name_is_active(seat.keys, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
    event.ctrl = xkb_state_mod_name_is_active(seat.keys, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    event.alt = xkb_state_mod_name_is_active(seat.keys, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
    if (!pressed || event.ctrl || event.alt) return event;
    char text[128]{};
    if (seat.compose) {
        xkb_compose_state_feed(seat.compose, event.key);
        const auto status = xkb_compose_state_get_status(seat.compose);
        if (status == XKB_COMPOSE_COMPOSING) return event;
        if (status == XKB_COMPOSE_COMPOSED) {
            xkb_compose_state_get_utf8(seat.compose, text, sizeof(text));
            xkb_compose_state_reset(seat.compose);
        } else {
            if (status == XKB_COMPOSE_CANCELLED) xkb_compose_state_reset(seat.compose);
            else xkb_state_key_get_utf8(seat.keys, key + 8, text, sizeof(text));
        }
    } else xkb_state_key_get_utf8(seat.keys, key + 8, text, sizeof(text));
    if (static_cast<unsigned char>(text[0]) >= 32 && text[0] != 127) event.text = text;
    return event;
}

const wl_keyboard_listener keyboard_listener{
    .keymap = [](void* data, wl_keyboard*, std::uint32_t format, int fd, std::uint32_t size) {
        auto& seat = *static_cast<Seat*>(data);
        ++seat.keyboard_generation;
        if (auto* surface = find_surface(*seat.gui, seat.keyboard_surface);
            surface && surface->key_seat == seat.id) surface->key_pressed = -1;
        if (format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
            close(fd);
            if (seat.keys) xkb_state_unref(std::exchange(seat.keys, nullptr));
            if (seat.keymap) xkb_keymap_unref(std::exchange(seat.keymap, nullptr));
            seat.repeat_at.reset();
            if (seat.compose) xkb_compose_state_reset(seat.compose);
            return;
        }
        if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !size || size > 8 * 1024 * 1024) {
            close(fd); seat.gui->error = "unsupported keyboard keymap"; return;
        }
        struct stat status{};
        if (fstat(fd, &status) < 0 || status.st_size < static_cast<off_t>(size)) {
            close(fd); seat.gui->error = "truncated keyboard keymap"; return;
        }
        void* memory = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (memory == MAP_FAILED) { seat.gui->error = "cannot map keyboard keymap"; return; }
        xkb_keymap* map = nullptr;
        if (static_cast<char*>(memory)[size - 1] == '\0')
            map = xkb_keymap_new_from_buffer(seat.gui->xkb, static_cast<char*>(memory), size - 1,
                XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        munmap(memory, size);
        if (!map) { seat.gui->error = "invalid keyboard keymap"; return; }
        if (seat.keys) xkb_state_unref(seat.keys);
        if (seat.keymap) xkb_keymap_unref(seat.keymap);
        seat.keymap = map; seat.keys = xkb_state_new(map);
        if (!seat.keys) seat.gui->error = "cannot create keyboard state";
        seat.repeat_at.reset();
        if (seat.compose) xkb_compose_state_reset(seat.compose);
    },
    .enter = [](void* data, wl_keyboard*, std::uint32_t serial, wl_surface* native, wl_array*) {
        auto& seat = *static_cast<Seat*>(data);
        seat.serial = serial; seat.keyboard_surface = surface_id(native);
        seat.keyboard_tree.fill(0);
        std::size_t depth = 0;
        for (auto* surface = native ? static_cast<Surface*>(wl_surface_get_user_data(native)) : nullptr;
            surface; surface = find_surface(*seat.gui, surface->parent)) {
            seat.keyboard_tree[depth++] = surface->id;
            surface->focus_seen = true;
        }
        enqueue(seat, {.type = Input::Type::focus, .surface = seat.keyboard_surface});
    },
    .leave = [](void* data, wl_keyboard*, std::uint32_t, wl_surface*) {
        auto& seat = *static_cast<Seat*>(data);
        ++seat.keyboard_generation;
        seat.keyboard_tree.fill(0);
        enqueue(seat, {.type = Input::Type::blur, .surface = seat.keyboard_surface});
        seat.keyboard_surface = 0; seat.repeat_at.reset();
        if (seat.compose) xkb_compose_state_reset(seat.compose);
    },
    .key = [](void* data, wl_keyboard*, std::uint32_t serial, std::uint32_t, std::uint32_t key, std::uint32_t state) {
        auto& seat = *static_cast<Seat*>(data); seat.serial = serial;
        protocol(*seat.gui, [&] { enqueue(seat, key_event(seat, key, state == WL_KEYBOARD_KEY_STATE_PRESSED, serial)); });
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED && seat.keymap && seat.repeat_rate > 0 && xkb_keymap_key_repeats(seat.keymap, key + 8)) {
            seat.repeat_key = key; seat.repeat_at = Clock::now() + std::chrono::milliseconds(seat.repeat_delay);
        } else if (key == seat.repeat_key) seat.repeat_at.reset();
    },
    .modifiers = [](void* data, wl_keyboard*, std::uint32_t, std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
        auto& seat = *static_cast<Seat*>(data);
        if (seat.keys) xkb_state_update_mask(seat.keys, depressed, latched, locked, 0, 0, group);
    },
    .repeat_info = [](void* data, wl_keyboard*, int rate, int delay) {
        auto& seat = *static_cast<Seat*>(data);
        seat.repeat_rate = std::clamp(rate, 0, 100); seat.repeat_delay = std::clamp(delay, 0, 5000);
        if (!rate) seat.repeat_at.reset();
    },
};

const wl_pointer_listener pointer_listener{
    .enter = [](void* data, wl_pointer*, std::uint32_t serial, wl_surface* native, wl_fixed_t x, wl_fixed_t y) {
        auto& seat = *static_cast<Seat*>(data);
        seat.pointer_surface = surface_id(native); seat.x = wl_fixed_to_double(x); seat.y = wl_fixed_to_double(y);
        if (seat.cursor_shape) wp_cursor_shape_device_v1_set_shape(seat.cursor_shape, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        enqueue(seat, {.type = Input::Type::motion, .surface = seat.pointer_surface, .x = seat.x, .y = seat.y});
    },
    .leave = [](void* data, wl_pointer*, std::uint32_t, wl_surface*) {
        auto& seat = *static_cast<Seat*>(data);
        enqueue(seat, {.type = Input::Type::leave, .surface = seat.pointer_surface});
        seat.pointer_surface = 0;
    },
    .motion = [](void* data, wl_pointer*, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
        auto& seat = *static_cast<Seat*>(data); seat.x = wl_fixed_to_double(x); seat.y = wl_fixed_to_double(y);
        enqueue(seat, {.type = Input::Type::motion, .surface = seat.pointer_surface, .x = seat.x, .y = seat.y});
    },
    .button = [](void* data, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t button, std::uint32_t state) {
        auto& seat = *static_cast<Seat*>(data); seat.serial = serial;
        enqueue(seat, {.type = Input::Type::button, .surface = seat.pointer_surface, .serial = serial,
            .key = button, .x = seat.x, .y = seat.y, .pressed = state == WL_POINTER_BUTTON_STATE_PRESSED});
    },
    .axis = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t axis, wl_fixed_t value) {
        auto& seat = *static_cast<Seat*>(data);
        enqueue(seat, {.type = Input::Type::axis, .surface = seat.pointer_surface,
            .x = seat.x, .y = seat.y, .delta = wl_fixed_to_double(value), .horizontal = axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL});
    },
    .frame = [](void*, wl_pointer*) {},
    .axis_source = [](void*, wl_pointer*, std::uint32_t) {},
    .axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) {},
    .axis_discrete = [](void*, wl_pointer*, std::uint32_t, int) {},
    .axis_value120 = [](void*, wl_pointer*, std::uint32_t, int) {},
    .axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) {},
    .warp = nullptr,
};

const wl_touch_listener touch_listener{
    .down = [](void* data, wl_touch*, std::uint32_t serial, std::uint32_t, wl_surface* native, int id, wl_fixed_t x, wl_fixed_t y) {
        auto& seat = *static_cast<Seat*>(data);
        if (seat.touch_id >= 0) return;
        seat.touch_id = id; seat.touch_surface = surface_id(native); seat.serial = serial;
        seat.touch_x = wl_fixed_to_double(x); seat.touch_y = wl_fixed_to_double(y);
        enqueue(seat, {.type = Input::Type::button, .surface = seat.touch_surface, .serial = serial,
            .key = BTN_LEFT, .x = seat.touch_x, .y = seat.touch_y, .pressed = true, .touch = true});
    },
    .up = [](void* data, wl_touch*, std::uint32_t serial, std::uint32_t, int id) {
        auto& seat = *static_cast<Seat*>(data);
        if (seat.touch_id != id) return;
        seat.serial = serial;
        enqueue(seat, {.type = Input::Type::button, .surface = seat.touch_surface, .serial = serial,
            .key = BTN_LEFT, .x = seat.touch_x, .y = seat.touch_y, .touch = true});
        seat.touch_id = -1;
    },
    .motion = [](void* data, wl_touch*, std::uint32_t, int id, wl_fixed_t x, wl_fixed_t y) {
        auto& seat = *static_cast<Seat*>(data);
        if (seat.touch_id != id) return;
        seat.touch_x = wl_fixed_to_double(x); seat.touch_y = wl_fixed_to_double(y);
        enqueue(seat, {.type = Input::Type::motion, .surface = seat.touch_surface, .x = seat.touch_x, .y = seat.touch_y, .touch = true});
    },
    .frame = [](void*, wl_touch*) {},
    .cancel = [](void* data, wl_touch*) {
        auto& seat = *static_cast<Seat*>(data); seat.touch_id = -1;
        enqueue(seat, {.type = Input::Type::leave, .surface = seat.touch_surface, .touch = true});
    },
    .shape = [](void*, wl_touch*, int, wl_fixed_t, wl_fixed_t) {},
    .orientation = [](void*, wl_touch*, int, wl_fixed_t) {},
};

const wl_seat_listener seat_listener{
    .capabilities = [](void* data, wl_seat*, std::uint32_t capabilities) {
        auto& seat = *static_cast<Seat*>(data);
        if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !seat.pointer) {
            seat.pointer = wl_seat_get_pointer(seat.native);
            if (!seat.pointer) { seat.gui->error = "cannot create pointer"; return; }
            wl_pointer_add_listener(seat.pointer, &pointer_listener, &seat);
            if (seat.gui->cursors) seat.cursor_shape = wp_cursor_shape_manager_v1_get_pointer(seat.gui->cursors, seat.pointer);
        } else if (!(capabilities & WL_SEAT_CAPABILITY_POINTER) && seat.pointer) {
            if (seat.cursor_shape) wp_cursor_shape_device_v1_destroy(std::exchange(seat.cursor_shape, nullptr));
            wl_pointer_release(std::exchange(seat.pointer, nullptr));
            enqueue(seat, {.type = Input::Type::leave, .surface = seat.pointer_surface});
            seat.pointer_surface = 0;
        }
        if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !seat.keyboard) {
            seat.keyboard = wl_seat_get_keyboard(seat.native);
            if (!seat.keyboard) { seat.gui->error = "cannot create keyboard"; return; }
            wl_keyboard_add_listener(seat.keyboard, &keyboard_listener, &seat);
        } else if (!(capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && seat.keyboard) {
            ++seat.keyboard_generation;
            seat.keyboard_tree.fill(0);
            wl_keyboard_release(std::exchange(seat.keyboard, nullptr));
            enqueue(seat, {.type = Input::Type::blur, .surface = seat.keyboard_surface});
            seat.keyboard_surface = 0; seat.repeat_at.reset();
            if (seat.compose) xkb_compose_state_reset(seat.compose);
        }
        if ((capabilities & WL_SEAT_CAPABILITY_TOUCH) && !seat.touch) {
            seat.touch = wl_seat_get_touch(seat.native);
            if (!seat.touch) { seat.gui->error = "cannot create touch input"; return; }
            wl_touch_add_listener(seat.touch, &touch_listener, &seat);
        } else if (!(capabilities & WL_SEAT_CAPABILITY_TOUCH) && seat.touch) {
            enqueue(seat, {.type = Input::Type::leave, .surface = seat.touch_surface, .touch = true});
            wl_touch_release(std::exchange(seat.touch, nullptr)); seat.touch_id = -1;
        }
    },
    .name = [](void*, wl_seat*, const char*) {},
};

const zwp_text_input_v3_listener ime_listener{
    .enter = [](void* data, zwp_text_input_v3*, wl_surface* native) {
        auto& seat = *static_cast<Seat*>(data); seat.ime_surface = surface_id(native);
    },
    .leave = [](void* data, zwp_text_input_v3* ime, wl_surface*) {
        auto& seat = *static_cast<Seat*>(data);
        if (seat.ime_enabled) {
            enqueue(seat, {.type = Input::Type::ime_leave, .surface = seat.ime_surface,
                .revision = seat.ime_revision, .element = seat.ime_element});
            zwp_text_input_v3_disable(ime); zwp_text_input_v3_commit(ime); ++seat.ime_serial;
        }
        seat.ime_enabled = false; seat.ime_surface = 0; seat.ime_element = -1;
        seat.preedit.clear(); seat.commit.clear(); seat.commit_set = seat.preedit_set = false;
        seat.delete_before = seat.delete_after = 0;
    },
    .preedit_string = [](void* data, zwp_text_input_v3*, const char* text, int begin, int end) {
        auto& seat = *static_cast<Seat*>(data);
        protocol(*seat.gui, [&] {
            if (text && std::strlen(text) > max_text) { seat.gui->error = "IME preedit exceeds 16 KiB"; return; }
            seat.preedit = text ? text : ""; seat.preedit_cursor = begin; seat.preedit_end = end; seat.preedit_set = true;
        });
    },
    .commit_string = [](void* data, zwp_text_input_v3*, const char* text) {
        auto& seat = *static_cast<Seat*>(data);
        protocol(*seat.gui, [&] {
            if (text && std::strlen(text) > max_text) { seat.gui->error = "IME commit exceeds 16 KiB"; return; }
            seat.commit = text ? text : ""; seat.commit_set = true;
        });
    },
    .delete_surrounding_text = [](void* data, zwp_text_input_v3*, std::uint32_t before, std::uint32_t after) {
        auto& seat = *static_cast<Seat*>(data); seat.delete_before = before; seat.delete_after = after;
    },
    .done = [](void* data, zwp_text_input_v3*, std::uint32_t serial) {
        auto& seat = *static_cast<Seat*>(data);
        protocol(*seat.gui, [&] {
            if (seat.ime_enabled) {
                Input event{.type = Input::Type::ime, .surface = seat.ime_surface, .revision = seat.ime_revision};
                event.serial = serial;
                event.element = seat.ime_element;
                event.text = std::move(seat.commit); event.preedit = std::move(seat.preedit);
                event.commit_set = seat.commit_set; event.preedit_set = seat.preedit_set;
                event.preedit_cursor = seat.preedit_cursor;
                event.preedit_end = seat.preedit_end;
                event.before = seat.delete_before; event.after = seat.delete_after;
                enqueue(seat, std::move(event));
            }
            seat.preedit.clear(); seat.commit.clear(); seat.preedit_set = seat.commit_set = false;
            seat.delete_before = seat.delete_after = 0;
        });
    },
    .action = nullptr,
    .language = nullptr,
    .preedit_hint = nullptr,
};

Offer::~Offer() {
    if (native) wl_data_offer_destroy(native);
    if (control) ext_data_control_offer_v1_destroy(control);
}

static void offer_type(Offer& offer, const char* mime) {
    protocol(*offer.gui, [&] {
        if (offer.types.size() < 64 && strnlen(mime, 256) < 256 && !std::ranges::contains(offer.types, mime))
            offer.types.emplace_back(mime);
    });
}

static void send_payload(Gui& gui, const std::vector<ClipboardFormat>& formats, const char* mime, int fd) {
    const auto found = std::ranges::find(formats, mime, &ClipboardFormat::mime);
    if (found == formats.end() || gui.clipboard.transfers.size() == 16) { close(fd); return; }
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) { close(fd); return; }
    protocol(gui, [&] {
        Transfer transfer; transfer.source = found->payload;
        transfer.deadline = Clock::now() + std::chrono::seconds(5);
        gui.clipboard.transfers.push_back(std::move(transfer));
        gui.clipboard.transfers.back().fd = fd; fd = -1;
    });
    if (fd >= 0) close(fd);
}

static void clear_drag(Seat& seat) {
    std::erase_if(seat.offers, [&](const auto& offer) { return offer.get() == seat.drag_offer; });
    seat.drag_offer = nullptr; seat.drag_surface = 0;
    seat.drag_dropped = false; seat.drag_accepted = false;
}

const wl_data_offer_listener offer_listener{
    .offer = [](void* data, wl_data_offer*, const char* mime) {
        auto& offer = *static_cast<Offer*>(data);
        offer_type(offer, mime);
    },
    .source_actions = [](void* data, wl_data_offer*, std::uint32_t actions) { static_cast<Offer*>(data)->actions = actions; },
    .action = [](void* data, wl_data_offer*, std::uint32_t action) { static_cast<Offer*>(data)->action = action; },
};
const wl_data_device_listener data_listener{
    .data_offer = [](void* data, wl_data_device*, wl_data_offer* native) {
        auto& seat = *static_cast<Seat*>(data);
        protocol(*seat.gui, [&] {
            if (seat.offers.size() >= 64) { seat.gui->error = "clipboard offer limit reached"; return; }
            auto offer = std::make_unique<Offer>(); offer->native = std::exchange(native, nullptr); offer->gui = seat.gui;
            wl_data_offer_add_listener(offer->native, &offer_listener, offer.get());
            seat.offers.push_back(std::move(offer));
        });
        if (native) wl_data_offer_destroy(native);
    },
    .enter = [](void* data, wl_data_device*, std::uint32_t serial, wl_surface* surface, wl_fixed_t x, wl_fixed_t y, wl_data_offer* native) {
        auto& seat = *static_cast<Seat*>(data);
        clear_drag(seat);
        for (auto& offer : seat.offers) if (offer->native == native) seat.drag_offer = offer.get();
        seat.drag_surface = surface_id(surface); seat.drag_serial = serial; ++seat.drag_revision;
        enqueue(seat, {.type = Input::Type::drag_enter, .surface = seat.drag_surface,
            .x = wl_fixed_to_double(x), .y = wl_fixed_to_double(y), .offer = seat.drag_revision});
    },
    .leave = [](void* data, wl_data_device*) {
        auto& seat = *static_cast<Seat*>(data);
        enqueue(seat, {.type = Input::Type::drag_leave, .surface = seat.drag_surface, .offer = seat.drag_revision});
        if (!seat.drag_dropped) clear_drag(seat);
    },
    .motion = [](void* data, wl_data_device*, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
        auto& seat = *static_cast<Seat*>(data);
        enqueue(seat, {.type = Input::Type::drag_motion, .surface = seat.drag_surface,
            .x = wl_fixed_to_double(x), .y = wl_fixed_to_double(y), .offer = seat.drag_revision});
    },
    .drop = [](void* data, wl_data_device*) {
        auto& seat = *static_cast<Seat*>(data);
        seat.drag_dropped = true;
        enqueue(seat, {.type = Input::Type::drop, .surface = seat.drag_surface, .offer = seat.drag_revision});
    },
    .selection = [](void* data, wl_data_device*, wl_data_offer* native) {
        auto& seat = *static_cast<Seat*>(data);
        auto* previous = seat.selection;
        seat.selection = nullptr;
        for (auto& offer : seat.offers) if (offer->native == native) seat.selection = offer.get();
        std::erase_if(seat.offers, [&](const auto& offer) { return offer.get() == previous && offer.get() != seat.selection; });
    },
};

const wl_data_source_listener source_listener{
    .target = [](void*, wl_data_source*, const char*) {},
    .send = [](void* data, wl_data_source* source, const char* mime, int fd) {
        auto& seat = *static_cast<Seat*>(data);
        send_payload(*seat.gui, source == seat.drag_source ? seat.drag_formats : seat.clipboard, mime, fd);
    },
    .cancelled = [](void* data, wl_data_source* source) {
        auto& seat = *static_cast<Seat*>(data);
        wl_data_source_destroy(source);
        if (seat.source == source) { seat.source = nullptr; seat.clipboard.clear(); }
        if (seat.drag_source == source) { seat.drag_source = nullptr; seat.drag_formats.clear(); }
    },
    .dnd_drop_performed = [](void*, wl_data_source*) {},
    .dnd_finished = [](void* data, wl_data_source* source) {
        auto& seat = *static_cast<Seat*>(data);
        wl_data_source_destroy(source);
        seat.drag_source = nullptr; seat.drag_formats.clear();
    },
    .action = [](void*, wl_data_source*, std::uint32_t) {},
};

static void receive_offer(Offer& offer, const std::string& mime, Transfer transfer);
static void capture_selection(Seat& seat, bool primary);
static void retire_collection(Seat& seat, bool primary) {
    auto& selection = seat.selections[primary];
    ++selection.revision; selection.collection.reset();
    for (auto& transfer : seat.gui->clipboard.transfers)
        if (transfer.history_seat == seat.id && transfer.primary == primary && transfer.fd >= 0)
            close(std::exchange(transfer.fd, -1));
}

static void clear_control(Seat& seat) {
    for (const bool primary : {false, true}) {
        auto& selection = seat.selections[primary];
        if (selection.source) ext_data_control_source_v1_destroy(selection.source);
        selection.source = nullptr; selection.offer = nullptr;
        selection.formats.clear(); retire_collection(seat, primary);
    }
    seat.control_offers.clear();
    if (seat.control) ext_data_control_device_v1_destroy(seat.control);
    seat.control = nullptr; seat.primary_available = false;
    seat.gui->clipboard.pending = true;
}

const ext_data_control_offer_v1_listener control_offer_listener{
    .offer = [](void* data, ext_data_control_offer_v1*, const char* mime) { offer_type(*static_cast<Offer*>(data), mime); },
};

static void control_selection(Seat& seat, ext_data_control_offer_v1* native, bool primary) {
    protocol(*seat.gui, [&] {
        auto& selection = seat.selections[primary];
        auto* previous = selection.offer;
        selection.offer = nullptr;
        for (auto& offer : seat.control_offers) if (offer->control == native) selection.offer = offer.get();
        std::erase_if(seat.control_offers, [&](const auto& offer) { return offer.get() == previous && offer.get() != selection.offer; });
        retire_collection(seat, primary);
        if (primary) seat.primary_available = true;
        seat.gui->clipboard.pending = true;
        capture_selection(seat, primary);
    });
}

const ext_data_control_device_v1_listener control_listener{
    .data_offer = [](void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* native) {
        auto& seat = *static_cast<Seat*>(data);
        protocol(*seat.gui, [&] {
            if (seat.control_offers.size() == 64) throw std::runtime_error("clipboard offer limit reached");
            auto offer = std::make_unique<Offer>(); offer->gui = seat.gui; offer->control = std::exchange(native, nullptr);
            ext_data_control_offer_v1_add_listener(offer->control, &control_offer_listener, offer.get());
            seat.control_offers.push_back(std::move(offer));
        });
        if (native) ext_data_control_offer_v1_destroy(native);
    },
    .selection = [](void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
        control_selection(*static_cast<Seat*>(data), offer, false);
    },
    .finished = [](void* data, ext_data_control_device_v1*) { clear_control(*static_cast<Seat*>(data)); },
    .primary_selection = [](void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
        control_selection(*static_cast<Seat*>(data), offer, true);
    },
};

const ext_data_control_source_v1_listener control_source_listener{
    .send = [](void* data, ext_data_control_source_v1* source, const char* mime, int fd) {
        auto& seat = *static_cast<Seat*>(data);
        for (auto& selection : seat.selections) if (selection.source == source) {
            send_payload(*seat.gui, selection.formats, mime, fd); return;
        }
        close(fd);
    },
    .cancelled = [](void* data, ext_data_control_source_v1* source) {
        auto& seat = *static_cast<Seat*>(data);
        for (auto& selection : seat.selections) if (selection.source == source) {
            selection.source = nullptr; selection.formats.clear();
        }
        ext_data_control_source_v1_destroy(source);
    },
};

void attach_seat_services(Seat& seat) {
    if (seat.gui->clipboard.active && seat.gui->data_control && !seat.control) {
        seat.control = ext_data_control_manager_v1_get_data_device(seat.gui->data_control, seat.native);
        if (!seat.control) throw std::runtime_error("cannot create clipboard control");
        ext_data_control_device_v1_add_listener(seat.control, &control_listener, &seat);
    }
    if (seat.gui->text_input && !seat.ime) {
        seat.ime = zwp_text_input_manager_v3_get_text_input(seat.gui->text_input, seat.native);
        if (!seat.ime) throw std::runtime_error("cannot create text input");
        zwp_text_input_v3_add_listener(seat.ime, &ime_listener, &seat);
    }
    if (seat.gui->data && !seat.data_device) {
        seat.data_device = wl_data_device_manager_get_data_device(seat.gui->data, seat.native);
        if (!seat.data_device) throw std::runtime_error("cannot create clipboard device");
        wl_data_device_add_listener(seat.data_device, &data_listener, &seat);
    }
    if (seat.gui->cursors && seat.pointer && !seat.cursor_shape)
        seat.cursor_shape = wp_cursor_shape_manager_v1_get_pointer(seat.gui->cursors, seat.pointer);
}

void destroy_seat(Seat& seat) {
    clear_control(seat);
    if (seat.source) wl_data_source_destroy(seat.source);
    if (seat.drag_source) wl_data_source_destroy(seat.drag_source);
    seat.offers.clear();
    if (seat.data_device) wl_data_device_release(seat.data_device);
    if (seat.ime) zwp_text_input_v3_destroy(seat.ime);
    if (seat.cursor_shape) wp_cursor_shape_device_v1_destroy(seat.cursor_shape);
    if (seat.pointer) wl_pointer_release(seat.pointer);
    if (seat.keyboard) wl_keyboard_release(seat.keyboard);
    if (seat.touch) wl_touch_release(seat.touch);
    if (seat.keys) xkb_state_unref(seat.keys);
    if (seat.keymap) xkb_keymap_unref(seat.keymap);
    if (seat.compose) xkb_compose_state_unref(seat.compose);
    if (seat.native) wl_seat_release(seat.native);
}

int dispatch_scroll(Surface& surface) {
    while (!surface.closed && !surface.gui->owner.requests.load(std::memory_order_relaxed)) {
        layout(surface);
        const auto found = std::ranges::find_if(surface.scroll_elements,
            [&](int index) { return surface.elements[static_cast<std::size_t>(index)].scroll_origin.has_value(); });
        if (found == surface.scroll_elements.end()) break;
        const int index = *found;
        auto& element = surface.elements[static_cast<std::size_t>(index)];
        const double origin = *std::exchange(element.scroll_origin, {});
        if (origin == element.scroll) continue;
        if (notify_element(surface, index, "change") < 0) return -1;
    }
    return 0;
}

void update_ime(Seat& seat) {
    if (!seat.ime) return;
    auto* surface = find_surface(*seat.gui, seat.ime_surface);
    Element* element = surface && surface->focused >= 0 ? &surface->elements[static_cast<std::size_t>(surface->focused)] : nullptr;
    if (!element || element->kind != Kind::input || element->password) {
        if (seat.ime_enabled) {
            zwp_text_input_v3_disable(seat.ime); zwp_text_input_v3_commit(seat.ime); ++seat.ime_serial;
        }
        seat.ime_enabled = false; seat.ime_element = -1; return;
    }
    layout(*surface);
    const auto cursor = input_cursor(*element);
    const std::array<int, 4> rectangle{
        static_cast<int>(element->box.x + element->padding - element->scroll) + cursor.x / PANGO_SCALE,
        static_cast<int>(element->box.y + element->padding) + cursor.y / PANGO_SCALE,
        1, std::max(1, cursor.height / PANGO_SCALE)};
    const int selection_begin = std::min(element->cursor, element->anchor), selection_end = std::max(element->cursor, element->anchor);
    const bool surrounding = selection_end - selection_begin <= 3999;
    const bool target_changed = !seat.ime_enabled || seat.ime_revision != surface->revision ||
        seat.ime_element != surface->focused;
    if (!target_changed && seat.ime_blocked) return;
    const bool reset = target_changed || seat.ime_surrounding != surrounding;
    if (reset) {
        if (seat.ime_enabled) zwp_text_input_v3_disable(seat.ime);
        zwp_text_input_v3_enable(seat.ime);
        zwp_text_input_v3_set_content_type(seat.ime, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
        seat.ime_enabled = true; seat.ime_blocked = false;
    } else if (seat.ime_edit == element->edit_revision && seat.ime_cursor == rectangle) return;
    if (surrounding) {
        int begin = std::max(0, selection_begin - (3999 - (selection_end - selection_begin)) / 2);
        while (begin < selection_begin && (static_cast<unsigned char>(element->text[static_cast<std::size_t>(begin)]) & 0xc0) == 0x80) ++begin;
        int end = std::min(static_cast<int>(element->text.size()), begin + 3999);
        while (end > begin && end < static_cast<int>(element->text.size()) && (static_cast<unsigned char>(element->text[static_cast<std::size_t>(end)]) & 0xc0) == 0x80) --end;
        const auto text = element->text.substr(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin));
        zwp_text_input_v3_set_surrounding_text(seat.ime, text.c_str(), element->cursor - begin, element->anchor - begin);
    }
    const auto cause = reset || (seat.ime_edit != element->edit_revision && seat.ime_applied_edit != element->edit_revision) ?
        ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER : ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD;
    zwp_text_input_v3_set_text_change_cause(seat.ime, cause);
    zwp_text_input_v3_set_cursor_rectangle(seat.ime, rectangle[0], rectangle[1], rectangle[2], rectangle[3]);
    zwp_text_input_v3_commit(seat.ime); ++seat.ime_serial;
    seat.ime_revision = surface->revision; seat.ime_element = surface->focused; seat.ime_edit = element->edit_revision;
    seat.ime_cursor = rectangle;
    seat.ime_surrounding = surrounding;
}

bool replace_text(Surface& surface, Element& element, int begin, int end, std::string_view inserted) {
    if (!valid_text(inserted) || begin < 0 || end < begin || end > static_cast<int>(element.text.size())) return false;
    const auto boundary = [&](int index) { return index == static_cast<int>(element.text.size()) || (static_cast<unsigned char>(element.text[static_cast<std::size_t>(index)]) & 0xc0) != 0x80; };
    if (!boundary(begin) || !boundary(end)) return false;
    const auto size = element.text.size() - static_cast<std::size_t>(end - begin) + inserted.size();
    if (size > max_text || surface.content_bytes - element.text.size() + size > max_content) return false;
    const auto previous = element.text.size();
    element.text.replace(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin), inserted);
    surface.content_bytes = surface.content_bytes - previous + size;
    element.cursor = element.anchor = begin + static_cast<int>(inserted.size());
    element.preedit.clear(); ++element.edit_revision;
    invalidate_element(surface, static_cast<int>(&element - surface.elements.data()), shaping_changed);
    return true;
}

static int adjacent_cursor(Element& element, int position, int direction) {
    int count = 0;
    std::vector<PangoLogAttr> password_attrs;
    const PangoLogAttr* attrs;
    if (element.password) {
        count = static_cast<int>(g_utf8_strlen(element.text.c_str(), -1)) + 1;
        password_attrs.resize(static_cast<std::size_t>(count));
        pango_get_log_attrs(element.text.c_str(), static_cast<int>(element.text.size()), -1,
            pango_context_get_language(pango_layout_get_context(element.layout)), password_attrs.data(), count);
        attrs = password_attrs.data();
    } else attrs = pango_layout_get_log_attrs_readonly(element.layout, &count);
    int character = static_cast<int>(g_utf8_pointer_to_offset(element.text.c_str(), element.text.c_str() + position));
    for (character += direction; character >= 0 && character < count; character += direction) {
        if (attrs[character].is_cursor_position)
            return static_cast<int>(g_utf8_offset_to_pointer(element.text.c_str(), character) - element.text.c_str());
    }
    return direction < 0 ? 0 : static_cast<int>(element.text.size());
}

ClipboardPayload::~ClipboardPayload() { if (file >= 0) close(file); }

Clipboard::Clipboard() : marker("application/x-hyprworks-owner-" + std::to_string(getpid()) + "-" +
    std::to_string(reinterpret_cast<std::uintptr_t>(this))) {}

static void publish_selection(Seat& seat, std::vector<ClipboardFormat> formats, bool primary = false, bool retained = false) {
    if (seat.control) {
        if (primary && !seat.primary_available) throw std::runtime_error("primary selection is unavailable");
        auto* source = ext_data_control_manager_v1_create_data_source(seat.gui->data_control);
        if (!source) throw std::runtime_error("cannot create clipboard source");
        ext_data_control_source_v1_add_listener(source, &control_source_listener, &seat);
        for (const auto& format : formats) ext_data_control_source_v1_offer(source, format.mime.c_str());
        if (retained) ext_data_control_source_v1_offer(source, seat.gui->clipboard.marker.c_str());
        if (primary) ext_data_control_device_v1_set_primary_selection(seat.control, source);
        else ext_data_control_device_v1_set_selection(seat.control, source);
        auto& selection = seat.selections[primary];
        if (selection.source) ext_data_control_source_v1_destroy(selection.source);
        selection.source = source; selection.formats = std::move(formats);
        return;
    }
    if (primary) throw std::runtime_error("primary selection requires clipboard control");
    if (!seat.data_device || !seat.serial) throw std::runtime_error("clipboard write requires an input serial for this seat");
    auto* source = wl_data_device_manager_create_data_source(seat.gui->data);
    if (!source) throw std::runtime_error("cannot create clipboard source");
    wl_data_source_add_listener(source, &source_listener, &seat);
    for (const auto& format : formats) wl_data_source_offer(source, format.mime.c_str());
    wl_data_device_set_selection(seat.data_device, source, seat.serial);
    if (seat.source) wl_data_source_destroy(seat.source);
    seat.source = source; seat.clipboard = std::move(formats);
}

static void copy_selection(Seat& seat, std::string_view text) {
    auto payload = std::make_shared<ClipboardPayload>();
    payload->data = text; payload->size = text.size();
    publish_selection(seat, {{"text/plain;charset=utf-8", payload}, {"text/plain", payload}});
}

static const std::string& offered_mime(const Offer& offer, std::string_view mime) {
    const auto type = std::ranges::find(offer.types, mime);
    if (type == offer.types.end()) throw std::runtime_error("clipboard MIME type is unavailable");
    return *type;
}

static void receive_offer(Offer& offer, const std::string& mime, Transfer transfer) {
    auto& transfers = offer.gui->clipboard.transfers;
    if (transfers.size() == 16) throw std::runtime_error("clipboard transfer limit reached");
    transfer.deadline = Clock::now() + std::chrono::seconds(5);
    transfers.push_back(std::move(transfer));
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC) < 0) { transfers.pop_back(); throw std::runtime_error("cannot create clipboard pipe"); }
    if (fcntl(pipe[0], F_SETFL, O_NONBLOCK) < 0) {
        close(pipe[0]); close(pipe[1]); transfers.pop_back(); throw std::runtime_error("cannot make clipboard reader nonblocking");
    }
    transfers.back().fd = pipe[0];
    if (offer.control) ext_data_control_offer_v1_receive(offer.control, mime.c_str(), pipe[1]);
    else wl_data_offer_receive(offer.native, mime.c_str(), pipe[1]);
    close(pipe[1]);
}

static Offer* selection_offer(Seat& seat, bool primary) {
    return seat.control ? seat.selections[primary].offer : primary ? nullptr : seat.selection;
}

static void collect_next(Seat& seat, bool primary) {
    auto& selection = seat.selections[primary];
    assert(selection.offer && selection.collection);
    const auto& collection = *selection.collection;
    assert(collection.formats.size() < selection.offer->types.size() && collection.bytes <= 16 * 1024 * 1024);
    Transfer transfer;
    transfer.limit = std::min<std::size_t>(8 * 1024 * 1024, 16 * 1024 * 1024 - collection.bytes);
    transfer.history_seat = seat.id; transfer.primary = primary; transfer.history_revision = selection.revision;
    try {
        receive_offer(*selection.offer, selection.offer->types[collection.formats.size()], std::move(transfer));
    } catch (const std::exception&) { selection.collection.reset(); }
}

static void capture_selection(Seat& seat, bool primary) {
    auto& clipboard = seat.gui->clipboard;
    auto& selection = seat.selections[primary];
    const auto* offer = selection.offer;
    if ((!clipboard.history && !clipboard.persist) || selection.collection || !offer ||
        offer->types.empty() || offer->types.size() > 16 ||
        std::ranges::contains(offer->types, clipboard.marker) ||
        std::ranges::contains(offer->types, "x-kde-passwordManagerHint") ||
        std::ranges::contains(offer->types, "application/x-keepassxc")) return;
    selection.collection.emplace();
    collect_next(seat, primary);
}

static void finish_history(Gui& gui, Transfer& transfer) {
    auto& clipboard = gui.clipboard;
    auto* seat = find_seat(gui, transfer.history_seat);
    if (!seat) return;
    auto& selection = seat->selections[transfer.primary];
    if (!selection.collection || selection.revision != transfer.history_revision) return;
    if (!transfer.error.empty()) {
        selection.collection.reset(); return;
    }
    auto& collection = *selection.collection;
    auto payload = std::make_shared<ClipboardPayload>();
    payload->data = std::move(transfer.data); payload->size = payload->data.size();
    collection.bytes += payload->size;
    collection.formats.push_back({selection.offer->types[collection.formats.size()], std::move(payload)});
    if (collection.formats.size() < selection.offer->types.size()) { collect_next(*seat, transfer.primary); return; }
    if (clipboard.history) {
        while (!clipboard.entries.empty() &&
            (clipboard.entries.size() == 32 || collection.bytes > 32 * 1024 * 1024 - clipboard.bytes)) {
            clipboard.bytes -= clipboard.entries.front().bytes;
            clipboard.entries.erase(clipboard.entries.begin());
        }
        if (clipboard.next_id == UINT64_MAX) throw std::runtime_error("clipboard identity limit reached");
        clipboard.entries.push_back({++clipboard.next_id, seat->id, transfer.primary, collection.formats, collection.bytes});
        clipboard.bytes += collection.bytes;
    }
    if (clipboard.persist) publish_selection(*seat, std::move(collection.formats), transfer.primary, true);
    selection.collection.reset(); clipboard.pending = true;
}

static void paste(Seat& seat, Surface& surface) {
    auto* offer = selection_offer(seat, false);
    if (!offer) return;
    for (const auto mime : {"text/plain;charset=utf-8", "text/plain"}) {
        const auto type = std::ranges::find(offer->types, mime);
        if (type == offer->types.end()) continue;
        Transfer transfer;
        transfer.surface = surface.id; transfer.revision = surface.revision; transfer.element = surface.focused;
        transfer.edit_revision = surface.elements[static_cast<std::size_t>(surface.focused)].edit_revision;
        transfer.limit = max_text;
        receive_offer(*offer, *type, std::move(transfer)); return;
    }
}

static Seat& clipboard_seat(lua_State* lua) {
    const auto id = check_integer(lua, 1);
    auto* seat = id > 0 && id <= UINT32_MAX ? find_seat(gui_state(lua), static_cast<std::uint32_t>(id)) : nullptr;
    if (!seat) throw std::runtime_error("clipboard seat is unavailable");
    return *seat;
}

static int clipboard_types(lua_State* lua) {
    auto& seat = clipboard_seat(lua);
    if (!lua_isnoneornil(lua, 2)) luaL_checktype(lua, 2, LUA_TBOOLEAN);
    const bool primary = lua_toboolean(lua, 2);
    const auto* offer = selection_offer(seat, primary);
    const auto types = offer ? offer->types : std::vector<std::string>{};
    return protected_call(lua, [&](lua_State* lua) { push_strings(lua, types); return 1; }, 1);
}

static int clipboard_read(lua_State* lua) {
    std::size_t size;
    const char* mime = check_string(lua, 2, &size);
    luaL_checktype(lua, 3, LUA_TTABLE); luaL_checktype(lua, 4, LUA_TFUNCTION);
    field(lua, 3, "file");
    std::size_t length = 0;
    const char* path = lua_isnil(lua, -1) ? nullptr : check_string(lua, -1, &length);
    luaL_argcheck(lua, length <= 16384, 3, "clipboard destination path exceeds limit");
    const auto limit = integer_field(lua, 3, "limit", std::nullopt, 0, (path ? 256 : 16) * 1024 * 1024);
    const bool primary = boolean_field(lua, 3, "primary", false);
    auto& seat = clipboard_seat(lua);
    lua_pushvalue(lua, 4); int callback = luaL_ref(lua, LUA_REGISTRYINDEX);
    try {
        auto* offer = selection_offer(seat, primary);
        if (!offer) throw std::runtime_error("seat has no selection");
        const auto& type = offered_mime(*offer, {mime, size});
        Transfer transfer; transfer.callback = callback; transfer.limit = static_cast<std::size_t>(limit);
        if (path) transfer.destination = std::make_unique<host::FileWriter>(std::string(path, length));
        receive_offer(*offer, type, std::move(transfer));
    } catch (...) { unref(lua, callback); throw; }
    lua_pushboolean(lua, true); return 1;
}

static int read_clipboard_formats(lua_State* lua, std::vector<ClipboardFormat>& formats) {
    lua_pushvalue(lua, 2);
    return protected_call(lua, [&](lua_State* lua) {
        luaL_checktype(lua, 2, LUA_TTABLE);
        const auto count = lua_rawlen(lua, 2);
        if (count == 0 || count > 16) return luaL_error(lua, "clipboard needs 1..16 representations");
        std::size_t memory = 0;
        for (std::size_t i = 1; i <= count; ++i) {
            lua_rawgeti(lua, 2, static_cast<lua_Integer>(i)); luaL_checktype(lua, -1, LUA_TTABLE);
            auto& format = formats.emplace_back();
            text_field(lua, -1, "mime", format.mime, 255);
            if (format.mime.empty() || std::ranges::count(formats, format.mime, &ClipboardFormat::mime) != 1)
                return luaL_error(lua, "clipboard MIME types must be nonempty and unique");
            format.payload = std::make_shared<ClipboardPayload>(); auto& payload = *format.payload;
            field(lua, -1, "file");
            if (!lua_isnil(lua, -1)) {
                std::size_t length; const char* path = check_string(lua, -1, &length);
                if (length > 16384 || std::string_view(path, length).contains('\0')) return luaL_error(lua, "invalid clipboard source path");
                payload.file = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                struct stat st{};
                if (payload.file < 0 || fstat(payload.file, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 256 * 1024 * 1024)
                    return luaL_error(lua, "clipboard file must be readable, regular and at most 256 MiB");
                payload.size = static_cast<std::size_t>(st.st_size);
            } else {
                field(lua, -2, "image");
                if (!lua_isnil(lua, -1)) {
                    const auto& image = *static_cast<std::shared_ptr<Image>*>(luaL_checkudata(lua, -1, image_type));
                    if (format.mime != "image/png") return luaL_error(lua, "image sources provide image/png");
                    struct Sink { std::string& data; std::size_t limit; } sink{payload.data, 16 * 1024 * 1024 - memory};
                    const auto status = cairo_surface_write_to_png_stream(image->surface,
                        [](void* closure, const unsigned char* bytes, unsigned int n) noexcept {
                            auto& sink = *static_cast<Sink*>(closure);
                            if (n > sink.limit - sink.data.size()) return CAIRO_STATUS_WRITE_ERROR;
                            try { sink.data.append(reinterpret_cast<const char*>(bytes), n); }
                            catch (...) { return CAIRO_STATUS_NO_MEMORY; }
                            return CAIRO_STATUS_SUCCESS;
                        }, &sink);
                    if (status != CAIRO_STATUS_SUCCESS) return luaL_error(lua, "cannot encode clipboard PNG: %s", cairo_status_to_string(status));
                } else {
                    lua_pop(lua, 1); field(lua, -2, "data");
                    std::size_t length; const char* data = check_string(lua, -1, &length);
                    if (length > 16 * 1024 * 1024 - memory) return luaL_error(lua, "clipboard representations exceed 16 MiB");
                    payload.data.assign(data, length);
                }
                memory += payload.data.size(); payload.size = payload.data.size(); lua_pop(lua, 1);
            }
            lua_pop(lua, 2);
        }
        return 0;
    }, 0, 0, 1);
}

static int clipboard_write(lua_State* lua) {
    auto& seat = clipboard_seat(lua);
    if (!lua_isnoneornil(lua, 3)) luaL_checktype(lua, 3, LUA_TBOOLEAN);
    const bool primary = lua_toboolean(lua, 3);
    std::vector<ClipboardFormat> formats;
    if (read_clipboard_formats(lua, formats) < 0) return -1;
    publish_selection(seat, std::move(formats), primary);
    lua_pushboolean(lua, true); return 1;
}

static int drag_start(lua_State* lua) {
    auto& seat = clipboard_seat(lua);
    std::vector<ClipboardFormat> formats;
    if (read_clipboard_formats(lua, formats) < 0) return -1;
    auto& gui = *seat.gui;
    auto* surface = find_surface(gui, gui.event_surface);
    if (gui.event_seat != &seat || !gui.event_serial || !gui.event_press || !surface || !seat.data_device)
        throw std::runtime_error("drag must start during a pointer or touch press callback");
    if (seat.drag_source) throw std::runtime_error("drag already active");
    auto* source = wl_data_device_manager_create_data_source(gui.data);
    if (!source) throw std::runtime_error("cannot create drag source");
    wl_data_source_add_listener(source, &source_listener, &seat);
    for (const auto& format : formats) wl_data_source_offer(source, format.mime.c_str());
    wl_data_source_set_actions(source, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    seat.drag_source = source; seat.drag_formats = std::move(formats);
    wl_data_device_start_drag(seat.data_device, source, surface->native, nullptr, gui.event_serial);
    lua_pushboolean(lua, true); return 1;
}

static int drag_accept(lua_State* lua) {
    auto& seat = clipboard_seat(lua);
    std::size_t size = 0;
    const char* mime = lua_isnil(lua, 2) ? nullptr : check_string(lua, 2, &size);
    if (seat.gui->event_seat != &seat || seat.gui->event_surface != seat.drag_surface || !seat.drag_offer || seat.drag_dropped)
        throw std::runtime_error("drag offer is no longer pending");
    if (mime && !std::ranges::contains(seat.drag_offer->types, std::string_view(mime, size)))
        throw std::runtime_error("drag MIME type is unavailable");
    const auto action = mime ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    wl_data_offer_accept(seat.drag_offer->native, seat.drag_serial, mime);
    wl_data_offer_set_actions(seat.drag_offer->native, action, action);
    seat.drag_accepted = mime != nullptr;
    return 0;
}

static int drag_read(lua_State* lua) {
    auto& seat = clipboard_seat(lua);
    std::size_t size;
    const char* mime = check_string(lua, 2, &size);
    luaL_checktype(lua, 3, LUA_TTABLE); luaL_checktype(lua, 4, LUA_TFUNCTION);
    const auto limit = integer_field(lua, 3, "limit", std::nullopt, 0, 16 * 1024 * 1024);
    if (!seat.drag_dropped || !seat.drag_accepted || !seat.drag_offer ||
        seat.drag_offer->action != WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY ||
        seat.gui->event_seat != &seat || seat.gui->event_surface != seat.drag_surface)
        throw std::runtime_error("drop is no longer available");
    lua_pushvalue(lua, 4); int callback = luaL_ref(lua, LUA_REGISTRYINDEX);
    try {
        Transfer transfer; transfer.callback = callback; transfer.limit = static_cast<std::size_t>(limit);
        receive_offer(*seat.drag_offer, offered_mime(*seat.drag_offer, {mime, size}), std::move(transfer));
        const auto found = std::ranges::find_if(seat.offers, [&](const auto& offer) { return offer.get() == seat.drag_offer; });
        seat.gui->clipboard.transfers.back().drop = std::move(*found);
        seat.offers.erase(found); seat.drag_offer = nullptr;
    } catch (...) { unref(lua, callback); throw; }
    return 0;
}

static int clipboard_snapshot(lua_State* lua) {
    auto& gui = gui_state(lua);
    struct Record {
        std::uint32_t id;
        bool background, primary;
        std::array<std::uint64_t, 2> revisions;
        std::array<std::vector<std::string>, 2> types;
    };
    std::vector<Record> seats;
    for (auto& seat : gui.seats) {
        Record record{seat->id, seat->control != nullptr, seat->primary_available, {}, {}};
        for (bool primary : {false, true}) {
            record.revisions[primary] = seat->selections[primary].revision;
            if (const auto* offer = selection_offer(*seat, primary)) record.types[primary] = offer->types;
        }
        seats.push_back(std::move(record));
    }
    const auto entries = gui.clipboard.entries;
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 2);
        lua_createtable(lua, static_cast<int>(seats.size()), 0);
        lua_Integer index = 1;
        for (const auto& seat : seats) {
            lua_createtable(lua, 0, 5);
            lua_pushinteger(lua, seat.id); lua_setfield(lua, -2, "id");
            lua_pushboolean(lua, seat.background); lua_setfield(lua, -2, "background");
            lua_pushboolean(lua, seat.primary); lua_setfield(lua, -2, "primary_available");
            for (const bool primary : {false, true}) {
                lua_createtable(lua, 0, 2);
                identifier(lua, seat.revisions[primary]); lua_setfield(lua, -2, "revision");
                push_strings(lua, seat.types[primary]);
                lua_setfield(lua, -2, "types");
                lua_setfield(lua, -2, primary ? "primary" : "clipboard");
            }
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "seats");
        lua_createtable(lua, static_cast<int>(entries.size()), 0);
        index = 1;
        for (const auto& entry : entries) {
            lua_createtable(lua, 0, 5);
            identifier(lua, entry.id); lua_setfield(lua, -2, "id");
            lua_pushinteger(lua, entry.seat); lua_setfield(lua, -2, "seat");
            lua_pushboolean(lua, entry.primary); lua_setfield(lua, -2, "primary");
            lua_pushinteger(lua, static_cast<lua_Integer>(entry.bytes)); lua_setfield(lua, -2, "bytes");
            lua_createtable(lua, static_cast<int>(entry.formats.size()), 0);
            lua_Integer format_index = 1;
            for (const auto& format : entry.formats) {
                lua_pushlstring(lua, format.mime.data(), format.mime.size()); lua_rawseti(lua, -2, format_index++);
            }
            lua_setfield(lua, -2, "types"); lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "history"); return 1;
    }, 1);
}

static int on_clipboard(lua_State* lua) {
    auto& gui = gui_state(lua);
    auto& clipboard = gui.clipboard;
    if (!gui.data_control) throw std::runtime_error("background clipboard protocol is unavailable");
    bool history = false, persist = false;
    if (!lua_isnoneornil(lua, 2)) {
        luaL_checktype(lua, 2, LUA_TTABLE);
        history = boolean_field(lua, 2, "history", false); persist = boolean_field(lua, 2, "persist", false);
    }
    clipboard.pending = replace_callback(lua, 1, clipboard.callback, gui.owner.closing);
    clipboard.history = history; clipboard.persist = persist; clipboard.active = true;
    for (auto& seat : gui.seats) {
        attach_seat_services(*seat);
        for (bool primary : {false, true}) {
            if (history || persist) capture_selection(*seat, primary);
            else retire_collection(*seat, primary);
        }
    }
    return 0;
}

static int clipboard_restore(lua_State* lua) {
    auto& gui = gui_state(lua);
    const auto id = check_uint64(lua, 1, 1);
    const auto found = std::ranges::find(gui.clipboard.entries, id, &ClipboardEntry::id);
    if (found == gui.clipboard.entries.end()) throw std::runtime_error("clipboard history entry is unavailable");
    auto* seat = find_seat(gui, found->seat);
    if (!seat || !seat->control) throw std::runtime_error("clipboard history seat is unavailable");
    publish_selection(*seat, found->formats, found->primary, true);
    return 0;
}

static int clipboard_forget(lua_State* lua) {
    auto& clipboard = gui_state(lua).clipboard;
    const auto id = lua_isnoneornil(lua, 1) ? 0 : check_uint64(lua, 1, 1);
    std::erase_if(clipboard.entries, [&](const auto& entry) {
        if (id && entry.id != id) return false;
        clipboard.bytes -= entry.bytes; return true;
    });
    clipboard.pending = true;
    return 0;
}

static int clipboard_history_read(lua_State* lua) {
    auto& clipboard = gui_state(lua).clipboard;
    const auto id = check_uint64(lua, 1, 1);
    std::size_t size;
    const auto* mime = check_string(lua, 2, &size);
    const auto found = std::ranges::find(clipboard.entries, id, &ClipboardEntry::id);
    if (found == clipboard.entries.end()) throw std::runtime_error("clipboard history entry is unavailable");
    const auto format = std::ranges::find(found->formats, std::string_view(mime, size), &ClipboardFormat::mime);
    if (format == found->formats.end()) throw std::runtime_error("clipboard history MIME type is unavailable");
    const auto payload = format->payload;
    return protected_call(lua, [&](lua_State* lua) {
        lua_pushlstring(lua, payload->data.data(), payload->data.size()); return 1;
    }, 1);
}

void transfer_io(Transfer& transfer, short events) {
    if (transfer.fd < 0) return;
    try {
        if (Clock::now() >= transfer.deadline) throw std::runtime_error("clipboard transfer timed out");
        if (events & POLLNVAL) throw std::runtime_error("invalid clipboard descriptor");
        if (!events) return;
        for (unsigned batch = 0;; ++batch) {
            if (transfer.source && transfer.offset == transfer.source->size) break;
            if (batch == 8) return;
            char bytes[8192]; ssize_t count;
            if (transfer.source) {
                const auto& source = *transfer.source;
                auto size = std::min(sizeof(bytes), source.size - transfer.offset);
                const char* data = bytes;
                if (source.file >= 0) {
                    const auto n = pread(source.file, bytes, size, static_cast<off_t>(transfer.offset));
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) throw std::runtime_error("clipboard source file changed or became unreadable");
                    size = static_cast<std::size_t>(n);
                } else data = source.data.data() + transfer.offset;
                count = host::write_pipe(transfer.fd, data, size);
            } else count = read(transfer.fd, bytes, sizeof(bytes));
            if (count < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                throw std::system_error(errno, std::generic_category(), "clipboard transfer");
            }
            if (!count) {
                if (transfer.source) throw std::runtime_error("clipboard write made no progress");
                if (transfer.destination) transfer.destination->commit(false);
                break;
            }
            const auto size = static_cast<std::size_t>(count);
            if (!transfer.source) {
                if (size > transfer.limit - transfer.offset) throw std::runtime_error("clipboard read limit exceeded");
                if (transfer.destination) transfer.destination->append({bytes, size}); else transfer.data.append(bytes, size);
            }
            transfer.offset += size;
        }
    } catch (const std::exception& e) { transfer.error = e.what(); }
    close(std::exchange(transfer.fd, -1));
}

void Clipboard::prepare(WaitSet& wait) {
    wait_offset = wait.fds.size(); wait_count = transfers.size();
    for (const auto& transfer : transfers) {
        wait.append({transfer.fd, static_cast<short>(transfer.source ? POLLOUT : POLLIN), 0});
        wait.due(transfer.fd < 0 ? Clock::time_point::min() : transfer.deadline);
    }
    if (pending) wait.due(Clock::time_point::min());
}

void Clipboard::read(const WaitSet& wait) {
    assert(wait_count <= transfers.size() && wait_offset + wait_count <= wait.fds.size());
    for (std::size_t i = 0; i < wait_count; ++i)
        transfer_io(transfers[i], wait.fds[wait_offset + i].revents);
}

void Clipboard::close(lua_State* lua) {
    for (auto& transfer : transfers) {
        if (transfer.fd >= 0) ::close(transfer.fd);
        unref(lua, transfer.callback);
    }
    transfers.clear(); entries.clear(); bytes = 0;
    unref(lua, callback);
}

static void position_input_cursor(Surface& surface, Element& element, double x, double y, bool select) {
    const int target = static_cast<int>(&element - surface.elements.data());
    if (!element.preedit.empty()) {
        element.preedit.clear();
        invalidate_element(surface, target, shaping_changed); layout(surface);
    }
    int index = 0, trailing = 0;
    const auto units = [](double value) {
        return static_cast<int>(std::clamp(value * PANGO_SCALE,
            static_cast<double>(std::numeric_limits<int>::min()), static_cast<double>(std::numeric_limits<int>::max())));
    };
    pango_layout_xy_to_index(element.layout,
        units(x - element.box.x - element.padding + element.scroll),
        units(y - element.box.y - element.padding), &index, &trailing);
    index = std::clamp(index, 0, layout_index(element, static_cast<int>(element.text.size())));
    const auto* point = element.password ?
        g_utf8_offset_to_pointer(element.text.c_str(), index / static_cast<int>(element.mask.size())) : element.text.c_str() + index;
    while (trailing-- > 0 && *point) point = g_utf8_next_char(point);
    element.cursor = static_cast<int>(point - element.text.c_str());
    if (!select) element.anchor = element.cursor;
    ++element.edit_revision; invalidate_element(surface, target);
}

static bool change_range(Surface& surface, int index, double value) {
    auto& element = surface.elements[static_cast<std::size_t>(index)];
    value = std::clamp(value, 0.0, 1.0);
    if (value == element.value) return false;
    if (element.target_index >= 0) {
        auto& target = surface.elements[static_cast<std::size_t>(element.target_index)];
        if (!target.enabled || target.scroll_limit == 0) return false;
        if (!target.scroll_origin) target.scroll_origin = target.scroll;
        target.scroll = value * target.scroll_limit;
        invalidate_element(surface, element.target_index, placement_changed);
    }
    element.value = value;
    invalidate_element(surface, index, placement_changed);
    return true;
}

int process_input(Surface& s, Input& event) {
    auto& gui = *s.gui;
    const bool owns_press = s.press_seat == event.seat && s.press_touch == event.touch;
    if (event.type == Input::Type::blur) {
        if (s.press_seat == event.seat) s.pressed = -1;
        if (s.key_seat == event.seat) s.key_pressed = -1;
        if (s.focused >= 0) {
            auto& element = s.elements[static_cast<std::size_t>(s.focused)];
            if (element.preedit.empty() || element.preedit_seat == event.seat) {
                const bool composing = !element.preedit.empty();
                element.preedit.clear(); ++element.edit_revision;
                invalidate_element(s, s.focused, composing ? shaping_changed : paint_changed);
            }
        }
        return -1;
    }
    if (event.type == Input::Type::leave) {
        if (owns_press) s.pressed = -1;
        return -1;
    }
    if (event.type == Input::Type::focus) {
        if (s.focused >= 0) reveal_focus(s, true);
        invalidate_element(s, s.focused); return -1;
    }
    if (event.generation != s.input_generation) return -1;
    if (event.type == Input::Type::key && event.pressed && !event.repeated && event.key == XKB_KEY_Escape) {
        for (auto* current = &s; current; current = find_surface(gui, current->parent)) {
            if (!current->dismiss_escape) continue;
            request_surface_close(*current, "escape");
            return -1;
        }
    }
    layout(s);
    if (event.type == Input::Type::axis) {
        int target = -1;
        for (int i = static_cast<int>(s.elements.size()) - 1; i >= 0; --i) {
            if (s.elements[static_cast<std::size_t>(i)].clip.contains(event.x, event.y)) {
                target = i; break;
            }
        }
        for (int i = target; i >= 0; i = s.elements[static_cast<std::size_t>(i)].parent) {
            const auto& element = s.elements[static_cast<std::size_t>(i)];
            if (element.kind == Kind::slider && element.target_index >= 0) { target = element.target_index; break; }
        }
        double remaining = event.delta;
        for (int i = target; i >= 0 && remaining != 0; i = s.elements[static_cast<std::size_t>(i)].parent) {
            auto& element = s.elements[static_cast<std::size_t>(i)];
            if (element.kind != Kind::scroll || !element.enabled || element.horizontal != event.horizontal) continue;
            const double next = std::clamp(element.scroll + remaining, 0.0, element.scroll_limit);
            if (next == element.scroll) continue;
            if (!element.scroll_origin) element.scroll_origin = element.scroll;
            remaining -= next - element.scroll;
            element.scroll = next;
            invalidate_element(s, i, placement_changed);
        }
        layout(s);
        return -1;
    }
    if (event.type == Input::Type::button && event.key == BTN_LEFT) {
        int target = -1;
        for (int i = static_cast<int>(s.elements.size()) - 1; i >= 0; --i)
            if (focusable(s.elements[static_cast<std::size_t>(i)]) && s.elements[static_cast<std::size_t>(i)].clip.contains(event.x, event.y)) { target = i; break; }
        if (event.pressed) {
            if (s.pressed >= 0 && !owns_press) return -1;
            if (target >= 0) {
                const auto& element = s.elements[static_cast<std::size_t>(target)];
                if (element.kind == Kind::slider) {
                    if (element.target_index >= 0 && !s.elements[static_cast<std::size_t>(element.target_index)].enabled)
                        return -1;
                    const auto thumb = element.thumb_index >= 0 ?
                        s.elements[static_cast<std::size_t>(element.thumb_index)].box : Box{};
                    const bool grabbed = thumb.contains(event.x, event.y);
                    if (!grabbed && !element.jump) return -1;
                    const double length = element.horizontal ? thumb.w : thumb.h;
                    s.drag_offset = grabbed && length > 0 ?
                        (element.horizontal ? event.x - thumb.x : event.y - thumb.y) / length : 0.5;
                }
            }
            s.pressed = target; s.press_seat = event.seat; s.press_touch = event.touch;
            focus(s, target); s.press_serial = event.serial;
            if (target >= 0) {
                auto& element = s.elements[static_cast<std::size_t>(target)];
                if (element.kind == Kind::input) position_input_cursor(s, element, event.x, event.y, false);
            }
        } else {
            if (!owns_press) return -1;
            const int pressed = std::exchange(s.pressed, -1);
            if (pressed < 0 || pressed != target) return -1;
            auto& element = s.elements[static_cast<std::size_t>(target)];
            gui.event_serial = s.press_serial;
            if (element.kind == Kind::button) return target;
            if (element.kind == Kind::toggle) { element.value = element.value == 0 ? 1 : 0; return target; }
        }
    }
    if (((event.type == Input::Type::motion && owns_press) ||
        (event.type == Input::Type::button && event.key == BTN_LEFT && event.pressed)) && s.pressed >= 0) {
        auto& element = s.elements[static_cast<std::size_t>(s.pressed)];
        if (element.kind == Kind::slider) {
            const auto thumb = element.thumb_index >= 0 ?
                s.elements[static_cast<std::size_t>(element.thumb_index)].box : Box{};
            const double length = element.horizontal ? thumb.w : thumb.h;
            const double travel = (element.horizontal ? element.box.w : element.box.h) - 2 * element.padding - length;
            if (travel <= 0) return -1;
            const double position = (element.horizontal ? event.x - element.box.x : event.y - element.box.y) - element.padding;
            if (change_range(s, s.pressed, (position - s.drag_offset * length) / travel)) return s.pressed;
        } else if (element.kind == Kind::input && event.type == Input::Type::motion) {
            position_input_cursor(s, element, event.x, event.y, true);
        }
    }
    if (event.type == Input::Type::key && event.pressed && (event.key == XKB_KEY_Tab || event.key == XKB_KEY_ISO_Left_Tab)) {
        const int count = static_cast<int>(s.elements.size()), direction = event.shift || event.key == XKB_KEY_ISO_Left_Tab ? -1 : 1;
        const int start = s.focused >= 0 ? s.focused : direction > 0 ? -1 : 0;
        for (int i = 1; i <= count; ++i) {
            const int next = (start + direction * i + count * 2) % count;
            if (focusable(s.elements[static_cast<std::size_t>(next)])) {
                focus(s, next);
                reveal_focus(s, true);
                break;
            }
        }
        return -1;
    }
    if (s.focused < 0) return -1;
    auto& element = s.elements[static_cast<std::size_t>(s.focused)];
    if (event.type == Input::Type::ime_leave) {
        if (event.revision == s.revision && event.element == s.focused &&
            !element.preedit.empty() && element.preedit_seat == event.seat) {
            element.preedit.clear(); invalidate_element(s, s.focused, shaping_changed);
        }
        return -1;
    }
    if (event.type == Input::Type::ime) {
        if (event.revision != s.revision || event.element != s.focused || element.kind != Kind::input || element.password) return -1;
        auto* seat = find_seat(gui, event.seat);
        if (seat) seat->ime_blocked = event.serial != seat->ime_serial;
        bool changed = false;
        const int selection_begin = std::min(element.cursor, element.anchor), selection_end = std::max(element.cursor, element.anchor);
        if (event.before > static_cast<std::uint32_t>(selection_begin) || event.after > element.text.size() - static_cast<std::size_t>(selection_end) ||
            (event.preedit_set && !valid_text(event.preedit))) return -1;
        if (event.preedit_set) {
            const auto boundary = [&](int index) {
                return index == -1 || (index >= 0 && index <= static_cast<int>(event.preedit.size()) &&
                    (index == static_cast<int>(event.preedit.size()) || (static_cast<unsigned char>(event.preedit[static_cast<std::size_t>(index)]) & 0xc0) != 0x80));
            };
            if (!boundary(event.preedit_cursor) || !boundary(event.preedit_end)) return -1;
        }
        const bool replace_selection = event.commit_set ||
            (event.preedit_set && !event.preedit.empty() && selection_begin != selection_end);
        if (replace_selection || event.before || event.after) {
            const bool backwards = element.cursor < element.anchor;
            const auto insertion = event.commit_set ? std::string_view(event.text) : replace_selection ? std::string_view{} :
                std::string_view(element.text).substr(static_cast<std::size_t>(selection_begin), static_cast<std::size_t>(selection_end - selection_begin));
            const int start = selection_begin - static_cast<int>(event.before);
            changed = replace_text(s, element, start, selection_end + static_cast<int>(event.after), insertion);
            if (!changed) return -1;
            if (!replace_selection) {
                element.cursor = backwards ? start : start + static_cast<int>(insertion.size());
                element.anchor = backwards ? start + static_cast<int>(insertion.size()) : start;
            }
        }
        element.preedit = event.preedit_set ? event.preedit : "";
        element.preedit_seat = event.seat;
        element.preedit_cursor = event.preedit_cursor; element.preedit_end = event.preedit_end;
        invalidate_element(s, s.focused, shaping_changed);
        if (changed && seat) seat->ime_applied_edit = element.edit_revision;
        return changed ? s.focused : -1;
    }
    if (event.type != Input::Type::key) return -1;
    if (!event.pressed) {
        if (s.key_pressed < 0 || s.key_seat != event.seat || s.key_code != event.code) return -1;
        const int pressed = std::exchange(s.key_pressed, -1);
        if (pressed != s.focused) return -1;
        gui.event_serial = s.key_serial;
        if (element.kind == Kind::button) return pressed;
        if (element.kind == Kind::toggle) {
            element.value = element.value == 0 ? 1 : 0;
            return pressed;
        }
        return -1;
    }
    if ((element.kind == Kind::button && (event.key == XKB_KEY_space || event.key == XKB_KEY_Return)) ||
        (element.kind == Kind::toggle && event.key == XKB_KEY_space)) {
        if (!event.repeated && s.key_pressed < 0) {
            s.key_pressed = s.focused; s.key_seat = event.seat;
            s.key_code = event.code; s.key_serial = event.serial;
        }
        return -1;
    }
    if (element.kind == Kind::slider && element.step > 0) {
        const xkb_keysym_t backward = element.horizontal ? XKB_KEY_Left : XKB_KEY_Up;
        const xkb_keysym_t forward = element.horizontal ? XKB_KEY_Right : XKB_KEY_Down;
        if (event.key == backward || event.key == forward)
            return change_range(s, s.focused, element.value + (event.key == backward ? -element.step : element.step)) ? s.focused : -1;
    }
    if (element.kind != Kind::input) return -1;
    const int begin = std::min(element.cursor, element.anchor), end = std::max(element.cursor, element.anchor);
    auto* seat = find_seat(gui, event.seat);
    if (event.ctrl && (event.key == XKB_KEY_a || event.key == XKB_KEY_A)) {
        const bool composing = !element.preedit.empty();
        element.preedit.clear();
        element.anchor = 0; element.cursor = static_cast<int>(element.text.size()); ++element.edit_revision;
        invalidate_element(s, s.focused, composing ? shaping_changed : paint_changed); return -1;
    }
    if (event.ctrl && seat) {
        if (event.key == XKB_KEY_c || event.key == XKB_KEY_C || event.key == XKB_KEY_x || event.key == XKB_KEY_X) {
            if (element.password) return -1;
            if (begin != end) {
                copy_selection(*seat, std::string_view(element.text).substr(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin)));
                if (event.key == XKB_KEY_x || event.key == XKB_KEY_X)
                    return replace_text(s, element, begin, end, "") ? s.focused : -1;
            }
            return -1;
        }
        if (event.key == XKB_KEY_v || event.key == XKB_KEY_V) {
            paste(*seat, s);
            return -1;
        }
    }
    if (!element.preedit.empty()) return -1;
    if (event.key == XKB_KEY_BackSpace || event.key == XKB_KEY_Delete) {
        const int start = begin != end ? begin : event.key == XKB_KEY_BackSpace ? adjacent_cursor(element, begin, -1) : begin;
        const int finish = begin != end ? end : event.key == XKB_KEY_Delete ? adjacent_cursor(element, end, 1) : end;
        return start != finish && replace_text(s, element, start, finish, "") ? s.focused : -1;
    }
    if (event.key == XKB_KEY_Left || event.key == XKB_KEY_Right || event.key == XKB_KEY_Home || event.key == XKB_KEY_End) {
        if (event.key == XKB_KEY_Home) element.cursor = 0;
        else if (event.key == XKB_KEY_End) element.cursor = static_cast<int>(element.text.size());
        else if (element.password) element.cursor = adjacent_cursor(element, element.cursor, event.key == XKB_KEY_Left ? -1 : 1);
        else {
            int position = 0, trailing = 0;
            pango_layout_move_cursor_visually(element.layout, true, element.cursor, 0, event.key == XKB_KEY_Left ? -1 : 1, &position, &trailing);
            position = std::clamp(position, 0, static_cast<int>(element.text.size()));
            const char* point = element.text.c_str() + position;
            while (trailing-- > 0 && *point) point = g_utf8_next_char(point);
            element.cursor = static_cast<int>(point - element.text.c_str());
        }
        if (!event.shift) element.anchor = element.cursor;
        ++element.edit_revision; invalidate_element(s, s.focused); return -1;
    }
    return !event.text.empty() && replace_text(s, element, begin, end, event.text) ? s.focused : -1;
}

int dispatch_input(Gui& gui) {
    auto& state = gui.owner;
    for (auto& seat : gui.seats) {
        if (seat->repeat_at && Clock::now() >= *seat->repeat_at) {
            auto event = key_event(*seat, seat->repeat_key, true, 0);
            event.repeated = true;
            enqueue(*seat, std::move(event));
            seat->repeat_at = Clock::now() + std::chrono::milliseconds(1000 / std::max(1, seat->repeat_rate));
        }
    }
    for (std::size_t i = 0; i < gui.event_count && !state.requests.load(std::memory_order_relaxed); ++i) {
        auto& event = gui.events[i];
        const bool lifecycle = event.type == Input::Type::leave ||
            event.type == Input::Type::focus || event.type == Input::Type::blur || event.type == Input::Type::ime_leave;
        auto* recipient = find_surface(gui, event.surface);
        if (!recipient || recipient->close_pending || (!lifecycle && event.generation != recipient->input_generation)) continue;
        auto* event_seat = find_seat(gui, event.seat);
        const bool drag = event.type >= Input::Type::drag_enter;
        if (drag && event.type != Input::Type::drag_leave &&
            (!event_seat || event.offer != event_seat->drag_revision)) continue;
        if (!lifecycle && (!event_seat || ((event.type == Input::Type::key || event.type == Input::Type::ime) &&
            event.keyboard_generation != event_seat->keyboard_generation))) continue;
        gui.event_seat = event_seat;
        gui.event_serial = event.type == Input::Type::key || event.type == Input::Type::button ? event.serial : 0;
        gui.event_surface = event.surface;
        gui.event_press = event.type == Input::Type::button && event.pressed;
        const auto revision = recipient->revision;
        const auto focused = recipient->focused;
        const auto focus_edit = focused < 0 ? 0 : recipient->elements[static_cast<std::size_t>(focused)].edit_revision;
        if (lifecycle) process_input(*recipient, event);
        bool consumed = false;
        if (event.pressed && (event.type == Input::Type::key || event.type == Input::Type::button)) {
            const bool visible = event.type == Input::Type::key;
            if (recipient->focus_visible != visible) {
                recipient->focus_visible = visible;
                invalidate_element(*recipient, recipient->focused);
            }
        }
        if (recipient->on_input >= 0 && (event.type <= Input::Type::blur || drag)) {
            const int reference = recipient->on_input;
            lua_pushcfunction(state.lua, traceback);
            const int result = protected_call(state.lua, [&](lua_State* lua) {
                lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
                push_handle(lua, {event.surface, 0, -1}, surface_type);
                lua_createtable(lua, 0, 10);
                static const char* kinds[] = {"motion", "leave", "button", "axis", "key", "focus", "blur",
                    "ime", "ime_leave", "drag_enter", "drag_motion", "drag_leave", "drop"};
                lua_pushstring(lua, kinds[static_cast<unsigned>(event.type)]); lua_setfield(lua, -2, "kind");
                char key[128]{};
                if (event.type == Input::Type::key) xkb_keysym_get_name(event.key, key, sizeof(key));
                lua_pushstring(lua, key); lua_setfield(lua, -2, "key");
                lua_pushinteger(lua, event.key); lua_setfield(lua, -2, "button");
                lua_pushinteger(lua, event.seat); lua_setfield(lua, -2, "seat");
                lua_pushnumber(lua, event.x); lua_setfield(lua, -2, "x");
                lua_pushnumber(lua, event.y); lua_setfield(lua, -2, "y");
                lua_pushnumber(lua, event.delta); lua_setfield(lua, -2, "delta");
                lua_pushboolean(lua, event.pressed); lua_setfield(lua, -2, "pressed");
                lua_pushboolean(lua, event.repeated); lua_setfield(lua, -2, "repeated");
                lua_pushboolean(lua, event.ctrl); lua_setfield(lua, -2, "ctrl");
                lua_pushboolean(lua, event.alt); lua_setfield(lua, -2, "alt");
                lua_pushboolean(lua, event.shift); lua_setfield(lua, -2, "shift");
                lua_pushboolean(lua, event.touch); lua_setfield(lua, -2, "touch");
                lua_pushboolean(lua, event.horizontal); lua_setfield(lua, -2, "horizontal");
                if (drag && event_seat && event_seat->drag_offer && event.offer == event_seat->drag_revision) {
                    push_strings(lua, event_seat->drag_offer->types); lua_setfield(lua, -2, "types");
                    lua_pushinteger(lua, event_seat->drag_offer->actions); lua_setfield(lua, -2, "actions");
                }
                const auto* live = find_surface(gui, event.surface);
                if (!live || live->close_pending || !callback_matches(lua, live->on_input, reference, 2) ||
                    (!lifecycle && event.generation != live->input_generation) ||
                    state.requests.load(std::memory_order_relaxed)) return 0;
                lua_call(lua, 2, 1);
                if (!lua_isnil(lua, -1)) luaL_checktype(lua, -1, LUA_TBOOLEAN);
                consumed = lua_toboolean(lua, -1);
                return 0;
            }, 0, 1);
            if (result < 0) {
                gui.event_seat = nullptr; gui.event_serial = 0; gui.event_surface = 0; return -1;
            }
            lua_settop(state.lua, 0);
        }
        auto* surface = find_surface(gui, event.surface);
        if (surface && consumed) {
            if ((event.type == Input::Type::motion || (event.type == Input::Type::button && event.key == BTN_LEFT)) &&
                surface->press_seat == event.seat && surface->press_touch == event.touch)
                surface->pressed = -1;
            if (event.type == Input::Type::key && surface->key_seat == event.seat && surface->key_code == event.code)
                surface->key_pressed = -1;
        }
        if (surface && event.type == Input::Type::key && surface->focused >= 0 &&
            (event.key == XKB_KEY_space || event.key == XKB_KEY_Return)) {
            const auto& control = surface->elements[static_cast<std::size_t>(surface->focused)];
            if ((control.kind == Kind::button || control.kind == Kind::toggle) &&
                (surface->revision != revision || surface->focused != focused || control.edit_revision != focus_edit))
                consumed = true;
        }
        const int target = !surface || surface->close_pending || lifecycle || drag || consumed || state.requests.load(std::memory_order_relaxed) ?
            -1 : process_input(*surface, event);
        if (target >= 0 && notify_element(*surface, target,
            surface->elements[static_cast<std::size_t>(target)].kind == Kind::button ? "activate" : "change") < 0) {
            gui.event_seat = nullptr; gui.event_serial = 0; gui.event_surface = 0; return -1;
        }
        gui.event_seat = nullptr; gui.event_serial = 0; gui.event_surface = 0;
        for (auto& seat : gui.seats) update_ime(*seat);
    }
    gui.event_count = 0;
    for (auto& seat : gui.seats) if (seat->drag_dropped) clear_drag(*seat);
    return 0;
}

int dispatch_clipboard(Gui& gui) {
    auto& state = gui.owner;
    auto& clipboard = gui.clipboard;
    auto& transfers = clipboard.transfers;
    for (std::size_t i = 0; i < transfers.size();) {
        if (transfers[i].fd >= 0) { ++i; continue; }
        auto transfer = std::move(transfers[i]); transfers.erase(transfers.begin() + static_cast<std::ptrdiff_t>(i));
        if (transfer.source) continue;
        if (transfer.drop) {
            if (transfer.error.empty()) wl_data_offer_finish(transfer.drop->native);
            transfer.drop.reset();
        }
        if (transfer.history_seat) { finish_history(gui, transfer); continue; }
        if (transfer.surface) {
            if (!transfer.error.empty()) continue;
            auto* surface = find_surface(gui, transfer.surface);
            if (surface && !surface->close_pending && surface->revision == transfer.revision && surface->focused == transfer.element) {
                auto& element = surface->elements[static_cast<std::size_t>(transfer.element)];
                if (element.edit_revision == transfer.edit_revision &&
                    replace_text(*surface, element, std::min(element.cursor, element.anchor), std::max(element.cursor, element.anchor), transfer.data) &&
                    notify_element(*surface, transfer.element, "change") < 0) return -1;
            }
        } else if (transfer.callback >= 0) {
            lua_pushcfunction(state.lua, traceback);
            const int result = protected_call(state.lua, [&](lua_State* lua) {
                lua_rawgeti(lua, LUA_REGISTRYINDEX, transfer.callback);
                if (!transfer.error.empty()) lua_pushnil(lua);
                else if (transfer.destination) lua_pushinteger(lua, static_cast<lua_Integer>(transfer.offset));
                else lua_pushlstring(lua, transfer.data.data(), transfer.data.size());
                if (transfer.error.empty()) lua_pushnil(lua); else lua_pushlstring(lua, transfer.error.data(), transfer.error.size());
                if (!state.closing && !state.requests.load(std::memory_order_relaxed)) lua_call(lua, 2, 0);
                return 0;
            }, 0, 1);
            unref(state.lua, transfer.callback);
            if (result < 0) return -1;
            lua_settop(state.lua, 0);
        }
    }
    if (std::exchange(clipboard.pending, false)) {
        const int reference = clipboard.callback;
        if (reference >= 0) {
            lua_pushcfunction(state.lua, traceback);
            const auto result = protected_call(state.lua, [&](lua_State* lua) {
                lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
                lua_pushcfunction(lua, operation_call<clipboard_snapshot>); lua_call(lua, 0, 1);
                if (callback_matches(lua, clipboard.callback, reference, 1) && !state.requests.load())
                    lua_call(lua, 1, 0);
                return 0;
            }, 0, 1);
            if (result < 0) return result;
            lua_settop(state.lua, 0);
        }
    }
    return 0;
}

void register_clipboard(lua_State* lua) {
    const luaL_Reg functions[] = {
        {"clipboard_types", operation_call<clipboard_types>}, {"clipboard_read", operation_call<clipboard_read>},
        {"clipboard_write", operation_call<clipboard_write>}, {"on_clipboard", operation_call<on_clipboard>},
        {"clipboard_snapshot", operation_call<clipboard_snapshot>}, {"clipboard_restore", operation_call<clipboard_restore>},
        {"clipboard_forget", operation_call<clipboard_forget>}, {"clipboard_history_read", operation_call<clipboard_history_read>},
        {"drag_start", operation_call<drag_start>}, {"drag_accept", operation_call<drag_accept>}, {"drag_read", operation_call<drag_read>},
        {nullptr, nullptr}
    };
    luaL_setfuncs(lua, functions, 0);
}

}
