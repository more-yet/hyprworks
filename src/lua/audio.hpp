#pragma once

#include <hyprworks/audio.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct AudioBinding {
    audio::AudioConnection connection;
    audio::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(audio::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    bool closed = false, change_pending = false, status_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
};

}
