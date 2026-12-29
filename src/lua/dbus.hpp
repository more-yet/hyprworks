#pragma once

#include <hyprworks/dbus.hpp>
#include <lua.hpp>
#include <deque>
#include <stdexcept>

namespace hyprworks::lua {

struct BusBinding {
    static constexpr std::size_t limit = 8;
    dbus::Connection connection;
    dbus::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(dbus::Update update);
    std::deque<std::shared_ptr<const dbus::Event>> events;
    int handle = LUA_NOREF, on_event = LUA_NOREF, on_status = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = true;
};

}
