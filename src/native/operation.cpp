#include "operation.hpp"
#include <cerrno>
#include <stdexcept>
#include <utility>
#include <unistd.h>

namespace hyprworks {

constexpr std::size_t queue_limit = 128;

Operation::~Operation() {
    if (thread_.joinable()) {
        cancel();
        thread_.join();
    }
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
    writable_.wait(lock, [&] { return events_.size() < queue_limit || g_cancellable_is_cancelled(cancel_); });
    check();
    events_.push_back(std::move(record));
    if (std::exchange(waiting_, false)) {
        lock.unlock();
        notify();
    }
}

bool Operation::ready_or_arm() {
    std::lock_guard lock(mutex_);
    waiting_ = !result_ && events_.empty();
    return !waiting_;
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
    if (events_.size() == queue_limit - 1) writable_.notify_one();
    return true;
}

}
