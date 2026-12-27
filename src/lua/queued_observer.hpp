#pragma once

#include "binding.hpp"
#include <hyprworks/brightness.hpp>
#include <hyprworks/connectivity.hpp>
#include <hyprworks/logind.hpp>
#include <hyprworks/power_profiles.hpp>
#include <hyprworks/storage.hpp>
#include <utility>
#include <vector>

namespace hyprworks::lua {

template<class Connection, class Result>
struct QueuedObserver {
    Connection connection;
    decltype(connection.prepare_wait()) wait;
    std::size_t offset = 0;
    std::vector<Result> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;

    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }

    void retain(auto update) {
        status_pending |= update.status_changed;
        change_pending |= update.snapshot_changed;
        if (update.results.empty()) return;
        if (results.empty()) {
            results = std::move(update.results);
            return;
        }
        for (auto& result : update.results) results.push_back(std::move(result));
    }
};

struct BrightnessBinding : QueuedObserver<brightness::Connection, ActionResult> {};
struct ConnectivityBinding : QueuedObserver<connectivity::Connection, connectivity::Result> {};
struct LogindBinding : QueuedObserver<logind::Connection, ActionResult> {};
struct PowerProfilesBinding : QueuedObserver<power_profiles::Connection, ActionResult> {};
struct StorageBinding : QueuedObserver<storage::Connection, storage::Result> {};

void push_storage_result(lua_State* lua, const storage::Result& result);

template<auto Handle>
int queued_status(lua_State* lua) {
    const auto& binding = Handle(lua, true);
    const dbus::Status& status = binding.connection.status();
    static constexpr const char* phases[] = {"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)],
        status.error, bool(binding.connection.snapshot()));
}

}
