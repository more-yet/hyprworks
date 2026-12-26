#pragma once

#include <hyprworks/brightness.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct BrightnessBinding {
    brightness::Connection connection;
    brightness::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(brightness::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        for (auto& result : update.results) results.push_back(std::move(result));
    }
    std::vector<ActionResult> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

}
