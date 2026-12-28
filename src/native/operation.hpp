#pragma once

#include <gio/gio.h>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace hyprworks {

using Field = std::variant<std::int64_t, std::string, bool, double>;
using Record = std::vector<std::pair<std::string, Field>>;

class Operation {
public:
    using Work = std::move_only_function<void(Operation&)>;

    explicit Operation(int wake) : wake_(wake) {}
    ~Operation();
    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;

    void start(Work work);
    void send(Record record);
    void check() const;
    void cancel();
    bool ready_or_arm();
    std::optional<Record> join_if_finished();
    bool take(Record& event);
    GCancellable* cancellation() const { return cancel_; }

private:
    void notify() const;
    int wake_;
    std::mutex mutex_;
    std::condition_variable writable_;
    std::deque<Record> events_;
    bool waiting_ = false;
    GCancellable* cancel_ = g_cancellable_new();
    std::optional<Record> result_;
    std::thread thread_;
};

}
