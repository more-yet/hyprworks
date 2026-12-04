#pragma once

#include <hyprworks/action.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <poll.h>

struct _SecretValue;

namespace hyprworks::keyring {

using Clock = std::chrono::steady_clock;

struct Attribute {
    std::string_view name, value;
};

struct Options {
    std::chrono::milliseconds timeout{30000};
};

class Secret {
public:
    ~Secret();
    Secret(Secret&& other) noexcept;
    Secret& operator=(Secret&& other) noexcept;
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    std::span<const std::byte> bytes() const noexcept;
    std::string_view content_type() const noexcept;
private:
    friend class Connection;
    explicit Secret(_SecretValue* value) noexcept;
    _SecretValue* value_ = nullptr;
};

struct Result : ActionResult {
    std::optional<Secret> secret;
    std::optional<bool> found, locked;
};

enum class Phase { stopped, connecting, ready, failed };

struct Status {
    Phase phase = Phase::stopped;
    std::string error;
    bool operator==(const Status&) const = default;
};

struct WaitSet {
    pollfd fd{-1, POLLIN, 0};
    std::optional<Clock::time_point> deadline;
private:
    friend class Connection;
    std::uint64_t generation = 0;
};

struct Update {
    bool status_changed = false;
    std::optional<Result> result;
};

class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    std::expected<void, std::string> start();
    std::optional<Result> stop() noexcept;
    bool draining() const noexcept;
    const Status& status() const noexcept;
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    std::expected<std::uint64_t, std::string> lookup(std::span<const Attribute> attributes, bool unlock = false, const Options& options = {});
    std::expected<std::uint64_t, std::string> store(std::span<const Attribute> attributes, std::span<const std::byte> secret,
        std::string_view label, std::string_view content_type = "application/octet-stream",
        std::string_view collection = "default", const Options& options = {});
    std::expected<std::uint64_t, std::string> remove(std::span<const Attribute> attributes, const Options& options = {});
    std::expected<void, std::string> cancel(std::uint64_t id);
private:
    struct State;
    std::shared_ptr<State> state_;
    Status status_;
    std::uint64_t generation_ = 0, next_id_ = 0;
};

}
