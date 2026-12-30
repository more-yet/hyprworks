#pragma once

#include <hyprworks/action.hpp>
#include <hyprworks/dbus.hpp>
#include <string_view>

namespace hyprworks::storage {
using Clock = std::chrono::steady_clock;
enum class Phase { unavailable, synchronizing, ready, failed };
struct Drive {
    std::uint64_t id = 0;
    std::string path, vendor, model, serial, connection_bus;
    bool removable = false, media_available = false, ejectable = false, can_power_off = false;
    bool operator==(const Drive&) const = default;
};
struct Filesystem {
    std::vector<std::string> mount_points;
    bool operator==(const Filesystem&) const = default;
};
struct Block {
    std::uint64_t id = 0, size = 0;
    std::string path, device, label, uuid, type, usage, hint_name, hint_icon;
    std::optional<std::string> drive, crypto_backing, cleartext;
    std::optional<Filesystem> filesystem;
    bool encrypted = false, read_only = false, hint_ignore = false, hint_system = false, hint_auto = false;
    bool operator==(const Block&) const = default;
};
struct Job {
    std::uint64_t id = 0;
    std::string path, operation;
    std::vector<std::string> objects;
    std::uint32_t started_by_uid = 0;
    std::optional<double> progress;
    bool cancelable = false;
    bool operator==(const Job&) const = default;
};
struct Snapshot {
    std::uint64_t revision = 0;
    Phase phase = Phase::unavailable;
    std::string owner, error;
    std::vector<Drive> drives;
    std::vector<Block> blocks;
    std::vector<Job> jobs;
    bool operator==(const Snapshot&) const = default;
};
struct Result : ActionResult {
    std::optional<std::string> value;
};
struct Options { std::string address; };
struct MountOptions {
    std::string filesystem, options;
    bool interactive = false;
};
struct WaitSet {
    pollfd fd{-1, 0, 0};
    std::optional<Clock::time_point> deadline;
private:
    friend class Connection;
    std::uint64_t generation = 0;
};
struct Update {
    bool status_changed = false, snapshot_changed = false;
    std::vector<Result> results;
};
class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    std::expected<void, std::string> start(const Options& options = {});
    std::vector<Result> stop() noexcept;
    const dbus::Status& status() const noexcept;
    std::shared_ptr<const Snapshot> snapshot() const noexcept;
    std::expected<void, std::string> refresh();
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    std::expected<std::uint64_t, std::string> mount(std::uint64_t block, const MountOptions& options = {});
    std::expected<std::uint64_t, std::string> unmount(std::uint64_t block, bool interactive = false);
    std::expected<std::uint64_t, std::string> set_label(std::uint64_t block, std::string_view label, bool interactive = false);
    std::expected<std::uint64_t, std::string> unlock(std::uint64_t block, std::string_view passphrase, bool interactive = false);
    std::expected<std::uint64_t, std::string> lock(std::uint64_t block, bool interactive = false);
    std::expected<std::uint64_t, std::string> eject(std::uint64_t drive, bool interactive = false);
    std::expected<std::uint64_t, std::string> power_off(std::uint64_t drive, bool interactive = false);
    std::expected<std::uint64_t, std::string> cancel_job(std::uint64_t job, bool interactive = false);
    std::expected<void, std::string> cancel(std::uint64_t action);
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
