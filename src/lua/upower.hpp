#pragma once

#include <hyprworks/upower.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct PowerBinding {
    upower::PowerConnection connection;
    upower::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending; }
    void retain(upower::Update update) { status_pending |= update.status_changed; change_pending |= update.snapshot_changed; }
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

}
