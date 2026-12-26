#pragma once

#include <hyprworks/hyprland/workspaces.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct WorkspaceBinding {
    static constexpr std::size_t limit = 32;
    hyprland::SessionTarget target;
    hyprland::WorkspaceConnection connection;
    hyprland::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(hyprland::DispatchResult update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.switch_result) result = std::move(update.switch_result);
    }
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    bool status_pending = false, change_pending = false;
    std::optional<hyprland::SwitchResult> result;
};

}
