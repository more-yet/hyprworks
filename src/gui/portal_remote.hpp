#pragma once

#include "virtual-keyboard-unstable-v1-client.h"
#include "wlr-virtual-pointer-unstable-v1-client.h"
#include <libeis.h>
#include <xkbcommon/xkbcommon.h>
#include <bitset>
#include <cstdint>

namespace hyprworks::lua {
struct Portal;
struct WaitSet;
struct PortalRemote {
    Portal& portal;
    std::uint32_t devices, seat = 0, zone_set = 0;
    zwp_virtual_keyboard_v1* keyboard = nullptr;
    zwlr_virtual_pointer_v1* pointer = nullptr;
    xkb_keymap* keymap = nullptr;
    xkb_state* state = nullptr;
    int keymap_fd = -1;
    std::uint32_t keymap_size = 0;
    eis* context = nullptr;
    eis_client* client = nullptr;
    eis_seat* eis_seat_handle = nullptr;
    eis_device* eis_keyboard = nullptr;
    eis_device* eis_pointer = nullptr;
    bool failed = false, keyboard_active = false, pointer_active = false;
    std::bitset<768> keys, buttons;
    double scroll_x = 0, scroll_y = 0;
    int origin_x = 0, origin_y = 0;
    std::uint32_t width = 0, height = 0;
    PortalRemote(Portal& portal, std::uint32_t devices);
    ~PortalRemote();
    int connect();
    void prepare(WaitSet& wait);
    void dispatch();
private:
    void clear();
    void release_keys();
    void release_buttons();
    void key(std::uint32_t code, bool pressed);
    void button(std::uint32_t code, bool pressed);
    void motion(double x, double y);
    void absolute(double x, double y);
    void scroll(double x, double y, bool discrete, bool stop_x = false, bool stop_y = false);
};
}
