#pragma once

#include "ext-idle-notify-v1-client.h"
#include <cstdint>
#include <cstddef>

struct lua_State;
namespace hyprworks::lua {
struct Gui;
struct IdleNotification {
    static constexpr std::size_t limit = 32;
    Gui& gui;
    ext_idle_notification_v1* native = nullptr;
    std::uint32_t seat = 0;
    std::uint64_t generation = 0;
    int handle = -2, on_change = -2;
    bool idle = false, pending = true, closed = false;
    explicit IdleNotification(Gui& owner);
    ~IdleNotification();
};
void register_idle(lua_State* lua);
int dispatch_idle(Gui& gui);
void remove_idle_seat(Gui& gui, std::uint32_t seat);
void close_idle(Gui& gui);
}
