#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hyprworks::authentication {

using Clock = std::chrono::steady_clock;
enum class MessageKind { secret, text, information, error };
struct Message {
    MessageKind kind;
    std::string text;
};
struct Prompt {
    std::uint64_t id = 0;
    std::vector<Message> messages;
};
enum class Outcome { authenticated, denied, failed, cancelled };
struct Result {
    Outcome outcome = Outcome::failed;
    std::string error;
};
struct WaitSet {
    pollfd fd{-1, POLLIN, 0};
    std::optional<Clock::time_point> deadline;
private:
    friend class Session;
    std::uint64_t generation = 0;
};
struct Update {
    std::optional<Prompt> prompt;
    std::optional<Result> result;
};
class Session {
public:
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    std::expected<void, std::string> start(std::string_view service,
        std::chrono::milliseconds timeout = std::chrono::seconds(60));
    std::expected<void, std::string> respond(std::uint64_t prompt, std::span<const std::string_view> responses);
    void cancel() noexcept;
    bool busy() const noexcept;
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& wait);
private:
    struct State;
    std::shared_ptr<State> state_;
    std::uint64_t generation_ = 0, previous_prompt_ = 0;
};

}
