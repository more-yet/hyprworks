#pragma once

#include <hyprworks/action.hpp>
#include <hyprworks/dbus.hpp>
#include <array>

namespace hyprworks::brightness {

using Clock = std::chrono::steady_clock;
enum class Phase { unavailable, synchronizing, ready, failed };
struct Device {
    std::uint64_t id = 0;
    std::string path, name, subsystem;
    std::uint32_t value = 0, maximum = 0;
    bool operator==(const Device&) const = default;
};
struct Snapshot {
    std::uint64_t revision = 0;
    Phase phase = Phase::unavailable;
    std::string owner, error, session_path;
    std::vector<Device> devices;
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
    std::expected<void, std::string> refresh();
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    std::expected<std::uint64_t, std::string> set_brightness(std::uint64_t device, std::uint32_t value);
    std::expected<void, std::string> cancel(std::uint64_t action);
private:
    struct State;
    std::unique_ptr<State> state_;
};

}
