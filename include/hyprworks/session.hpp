#pragma once

#include <hyprworks/action.hpp>
#include <hyprworks/dbus.hpp>
#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <poll.h>

namespace hyprworks::session {

using Clock = std::chrono::steady_clock;
enum class Phase { unavailable, synchronizing, ready, failed };
enum class Operation { suspend, hibernate, hybrid_sleep, suspend_then_hibernate, reboot, power_off };
struct Service {
    Phase phase = Phase::unavailable;
    std::string owner, error;
    bool operator==(const Service&) const = default;
};
struct Session {
    std::uint64_t id = 0;
    std::string path, name, user, seat, type, state, session_class;
    std::uint32_t uid = 0;
    bool active = false, locked = false, idle = false, remote = false;
    bool operator==(const Session&) const = default;
};
struct Login : Service {
    std::uint64_t current = 0, inhibit_delay_us = 0, last_sleep = 0, last_resume = 0;
    bool preparing_sleep = false, preparing_shutdown = false, lid_closed = false, external_power = false;
    std::array<std::string, 6> capabilities;
    std::vector<Session> sessions;
    bool operator==(const Login&) const = default;
};
struct Power : Service {
    std::string profile, performance_degraded;
    std::vector<std::string> profiles;
    bool operator==(const Power&) const = default;
};
struct Brightness {
    std::uint64_t id = 0;
    std::string path, name, subsystem;
    std::uint32_t value = 0, maximum = 0;
    bool operator==(const Brightness&) const = default;
};
struct Inhibitor {
    std::uint64_t id = 0;
    std::string what, who, why, mode;
    bool operator==(const Inhibitor&) const = default;
};
struct Snapshot {
    std::uint64_t revision = 0;
    Login login;
    Power power;
    std::vector<Brightness> brightness;
    std::vector<Inhibitor> inhibitors;
    bool operator==(const Snapshot&) const = default;
};
struct Options {
    std::string address, session = "auto";
};
struct WaitSet {
    std::array<pollfd, 2> fds{{{-1, 0, 0}, {-1, 0, 0}}};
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
    void refresh();
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    std::expected<std::uint64_t, std::string> perform(Operation operation);
    std::expected<std::uint64_t, std::string> lock(std::uint64_t session);
    std::expected<std::uint64_t, std::string> terminate(std::uint64_t session);
    std::expected<std::uint64_t, std::string> switch_to(std::uint64_t session);
    std::expected<std::uint64_t, std::string> set_brightness(std::uint64_t device, std::uint32_t value);
    std::expected<std::uint64_t, std::string> set_profile(std::string_view profile);
    std::expected<std::uint64_t, std::string> inhibit(std::string_view what, std::string_view who,
        std::string_view why, std::string_view mode);
    std::expected<void, std::string> release(std::uint64_t inhibitor);
    std::expected<void, std::string> cancel(std::uint64_t action);
private:
    struct State;
    std::unique_ptr<State> state_;
};

}
