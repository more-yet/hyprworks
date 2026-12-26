#pragma once

#include <hyprworks/notifications.hpp>
#include <lua.hpp>
#include <deque>
#include <stdexcept>

namespace hyprworks::lua {

struct NotificationBinding {
    notifications::NotificationServer server;
    notifications::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(notifications::Update update) {
        status_pending |= update.status_changed;
        if (update.events.size() > 256 - events.size()) throw std::length_error("notification event queue exceeds 256 entries");
        for (auto& event : update.events) events.push_back(std::move(event));
    }
    notifications::Options options;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    bool closed = false, status_pending = false;
    std::uint64_t generation = 0;
    std::deque<notifications::Event> events;
};

}
