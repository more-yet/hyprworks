#pragma once

#include <hyprworks/desktop.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct MimeBinding {
    desktop::MimeJob job;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    MimeBinding(std::span<const std::string_view> paths, int wake) : job(paths, wake) {}
};

void close_mime(lua_State* lua, MimeBinding& binding);

struct DesktopBinding {
    desktop::DesktopEntries entries;
    desktop::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(desktop::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
    std::optional<ActionResult> result;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false, change_pending = false;
};

}
