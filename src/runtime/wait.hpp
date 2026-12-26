#pragma once

#include <chrono>
#include <optional>
#include <vector>
#include <poll.h>

namespace hyprworks::lua {

struct WaitSet {
    using Clock = std::chrono::steady_clock;
    std::vector<pollfd> fds;
    std::optional<Clock::time_point> deadline;
    void include_deadline(std::optional<Clock::time_point> at) {
        if (at && (!deadline || at < deadline)) deadline = at;
    }
    std::size_t append(pollfd fd) {
        const auto index = fds.size();
        fds.push_back(fd);
        return index;
    }
};

}
