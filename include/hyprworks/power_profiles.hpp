#pragma once

#include <hyprworks/action.hpp>
#include <hyprworks/dbus.hpp>
#include <string_view>

namespace hyprworks::power_profiles {

using Clock = std::chrono::steady_clock;
enum class Phase { unavailable, synchronizing, ready, failed };
struct Snapshot {
    std::uint64_t revision = 0;
    Phase phase = Phase::unavailable;
    std::string owner, error, profile, performance_degraded;
    std::vector<std::string> profiles;
    bool operator==(const Snapshot&) const = default;
};
struct Options {
    std::string address;
};
struct WaitSet {
    pollfd fd{-1, 0, 0};
    std::optional<Clock::time_point> deadline;
private:
    friend class Connection;
    dbus::WaitSet bus;
    std::uint64_t generation = 0;
};
struct Update {
    bool status_changed = false, snapshot_changed = false;
    std::vector<ActionResult> results;
};

class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    std::expected<void, std::string> start(const Options& options = {});
    std::vector<ActionResult> stop() noexcept;
    const dbus::Status& status() const noexcept;
    std::shared_ptr<const Snapshot> snapshot() const noexcept;
    std::expected<void, std::string> refresh();
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    std::expected<std::uint64_t, std::string> set_profile(std::string_view profile);
    std::expected<void, std::string> cancel(std::uint64_t action);
private:
    struct State;
    std::unique_ptr<State> state_;
};

}
