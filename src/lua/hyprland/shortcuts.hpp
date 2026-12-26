#pragma once

#include <hyprworks/hyprland/shortcuts.hpp>
#include <lua.hpp>
#include <deque>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

namespace shortcuts = hyprworks::hyprland::shortcuts;
struct ShortcutBinding {
    shortcuts::ShortcutConnection connection;
    shortcuts::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(shortcuts::Update update) {
        status_pending |= update.status_changed;
        if (update.events.size() > 256 - events.size()) throw std::length_error("shortcut event queue exceeds 256 entries");
        for (auto& event : update.events) events.push_back(std::move(event));
    }
    std::string app_id, display;
    std::vector<shortcuts::Shortcut> shortcuts;
    std::deque<shortcuts::Event> events;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false;
};

}
