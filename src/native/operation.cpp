#include "operation.hpp"
#include <cerrno>
#include <stdexcept>
#include <utility>
#include <unistd.h>

namespace hyprworks {

Operation::~Operation() {
    cancel();
    if (thread_.joinable()) thread_.join();
    g_object_unref(cancel_);
}

void Operation::start(Work work) {
    thread_ = std::thread([this, work = std::move(work)]() mutable {
        Record result;
        try {
            check();
            work(*this);
            result = {{"kind", "complete"}};
        } catch (const std::exception& error) {
            if (!g_cancellable_is_cancelled(cancel_)) {
                try {
                    result = {{"kind", "error"}, {"error", error.what()}};
                } catch (...) {
                    cancel();
                }
            }
        }
        {
            std::lock_guard lock(mutex_);
            result_ = std::move(result);
        }
        notify();
    });
}

void Operation::notify() const {
    const std::uint64_t one = 1;
    while (write(wake_, &one, sizeof(one)) < 0 && errno == EINTR) {}
}

void Operation::check() const {
    if (g_cancellable_is_cancelled(cancel_)) throw std::runtime_error("operation cancelled");
}

void Operation::cancel() {
    g_cancellable_cancel(cancel_);
    std::lock_guard lock(mutex_);
    events_.clear();
    writable_.notify_one();
}

void Operation::send(Record record) {
    std::unique_lock lock(mutex_);
    writable_.wait(lock, [&] { return events_.size() < 128 || g_cancellable_is_cancelled(cancel_); });
    check();
    const bool empty = events_.empty();
    events_.push_back(std::move(record));
    if (empty) notify();
}

bool Operation::pending() {
    std::lock_guard lock(mutex_);
    return result_ || !events_.empty();
}

std::optional<Record> Operation::join_if_finished() {
    {
        std::lock_guard lock(mutex_);
        if (!result_ || !events_.empty()) return {};
    }
    thread_.join();
    return std::exchange(result_, {});
}

bool Operation::take(Record& event) {
    std::lock_guard lock(mutex_);
    if (events_.empty()) return false;
    event = std::move(events_.front());
    events_.pop_front();
    writable_.notify_one();
    return true;
}

}
