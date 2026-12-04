#pragma once

#include <hyprworks/action.hpp>
#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <poll.h>

namespace hyprworks::native {

enum class LaunchKind : std::uint32_t { desktop, uri };

struct LaunchRequest {
    LaunchKind kind = LaunchKind::desktop;
    std::string_view target;
    std::span<const std::string_view> uris;
    std::string_view action, activation_token;
};

struct LaunchWait {
    std::array<pollfd, 2> fds{};
    std::optional<std::chrono::steady_clock::time_point> deadline;
private:
    friend class LaunchJob;
    std::uint64_t generation = 0;
};

class LaunchJob {
public:
    LaunchJob() = default;
    ~LaunchJob();
    LaunchJob(const LaunchJob&) = delete;
    LaunchJob& operator=(const LaunchJob&) = delete;
    std::expected<void, std::string> start(const LaunchRequest& request);
    LaunchWait prepare_wait();
    std::optional<ActionResult> dispatch(const LaunchWait& ready);
    void cancel() noexcept;
    bool may_have_executed() const noexcept { return authorized_; }
private:
    void release() noexcept;
    int pidfd_ = -1, channel_ = -1, reaper_slot_ = -1;
    bool authorized_ = false;
    std::uint64_t generation_ = 0;
    std::chrono::steady_clock::time_point deadline_{};
};

}
