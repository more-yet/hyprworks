#pragma once

#include <hyprworks/audio.hpp>
#include <hyprworks/desktop.hpp>
#include <hyprworks/mpris.hpp>
#include <hyprworks/tray.hpp>
#include <lua.hpp>
#include <optional>
#include <utility>

namespace hyprworks::lua {

template<class Connection>
struct ActionObserver {
    Connection connection;
    decltype(connection.prepare_wait()) wait;
    std::size_t offset = 0;
    std::optional<ActionResult> result;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;

    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }

    void retain(auto update) {
        status_pending |= update.status_changed;
        change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
};

struct AudioBinding : ActionObserver<audio::AudioConnection> {};
struct DesktopBinding : ActionObserver<desktop::DesktopEntries> {};
struct MediaBinding : ActionObserver<mpris::MediaConnection> {};
struct TrayBinding : ActionObserver<tray::TrayConnection> {
    bool own_watcher = false;
};

}
