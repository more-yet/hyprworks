#pragma once

#include <hyprworks/tray.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>
#include <hyprworks/dbusmenu.hpp>

namespace hyprworks::lua {

struct TrayBinding {
    tray::TrayConnection connection;
    tray::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(tray::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF;
    bool closed = false, own_watcher = false, status_pending = false, change_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
};
struct MenuBinding {
    static constexpr std::size_t limit = 32;
    dbusmenu::MenuConnection connection;
    dbusmenu::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const {
        return status_pending || change_pending || (on_result >= 0 && result) || (on_activation >= 0 && !activations.empty());
    }
    void retain(dbusmenu::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
        if (update.activations.size() > 128 - activations.size()) throw std::length_error("menu activation queue exceeds 128 entries");
        for (auto& activation : update.activations) activations.push_back(std::move(activation));
    }
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF, on_activation = LUA_NOREF;
    bool closed = false, status_pending = false, change_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
    std::vector<dbusmenu::Activation> activations;
};

}
