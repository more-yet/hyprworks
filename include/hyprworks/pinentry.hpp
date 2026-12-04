#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <poll.h>

namespace hyprworks::pinentry {

using Clock = std::chrono::steady_clock;
enum class Phase { stopped, ready, finished, failed };
enum class Kind { secret, confirm, message };
enum class Decision { accept, reject, cancel };
struct Status {
    Phase phase = Phase::stopped;
    std::string error;
    bool operator==(const Status&) const = default;
};
struct Request {
    std::uint64_t id = 0;
    Kind kind = Kind::secret;
    std::map<std::string, std::string> fields, options;
};
struct WaitSet {
    std::array<pollfd, 2> fds{{{-1, 0, 0}, {-1, 0, 0}}};
    std::optional<Clock::time_point> deadline;
private:
    friend class Connection;
    std::uint64_t generation = 0;
};
struct Update { bool status_changed = false, request_changed = false; };

class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    std::expected<void, std::string> start(int input, int output, std::chrono::seconds timeout = std::chrono::seconds(60));
    void stop() noexcept;
    const Status& status() const noexcept;
    std::shared_ptr<const Request> request() const noexcept;
    std::expected<void, std::string> respond(std::uint64_t id, Decision decision,
        std::string_view secret = {}, std::optional<std::string_view> repeated = {});
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
private:
    struct State;
    std::unique_ptr<State> state_;
};

}
