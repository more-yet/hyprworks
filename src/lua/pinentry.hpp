#pragma once

#include <hyprworks/pinentry.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct PinentryBinding {
    pinentry::Connection connection;
    pinentry::WaitSet wait;
    std::size_t offset = 0;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false, change_pending = false;
    bool pending() const { return status_pending || change_pending; }
    void retain(pinentry::Update update) {
        status_pending |= update.status_changed;
        change_pending |= update.request_changed;
    }
};

}
