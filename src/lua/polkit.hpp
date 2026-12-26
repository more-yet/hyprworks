#pragma once

#include <hyprworks/polkit.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct PolkitBinding {
    polkit::Agent agent;
    polkit::Options options;
    polkit::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(polkit::Update update) {
        status_pending |= update.status_changed;
        if (update.events.size() > 32 - events.size()) throw std::length_error("Polkit event queue exceeds 32 entries");
        for (auto& event : update.events) events.push_back(std::move(event));
    }
    std::vector<polkit::Event> events;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false;
};

}
