#pragma once

#include <hyprworks/polkit.hpp>
#include <lua.hpp>
#include <algorithm>
#include <vector>

namespace hyprworks::lua {

struct PolkitBinding {
    polkit::Agent agent;
    polkit::Options options;
    polkit::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    bool current(const polkit::Event& event) const {
        if (event.kind == polkit::EventKind::request || event.kind == polkit::EventKind::prompt)
            return agent.pending(event.id, event.prompt);
        return true;
    }
    void retain(polkit::Update update) {
        status_pending |= update.status_changed;
        if (update.events.empty()) return;
        std::erase_if(events, [&](const auto& event) { return !current(event); });
        for (auto& event : update.events) if (current(event)) events.push_back(std::move(event));
    }
    std::vector<polkit::Event> events;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false;
};

}
