#include "operation.hpp"
#include <cerrno>
#include <stdexcept>
#include <utility>
#include <unistd.h>

namespace hyprworks {

constexpr std::size_t max_batches = 128 / Operation::batch_size;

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
    batches_.clear();
    writable_.notify_one();
}

template<class T>
std::vector<T>& Operation::writable_batch(std::unique_lock<std::mutex>& lock) {
    auto* batch = batches_.empty() ? nullptr : std::get_if<std::vector<T>>(&batches_.back());
    if (batch && batch->size() < batch_size) {
        check();
        if (batch->size() == 1) batch->reserve(batch_size);
        return *batch;
    }
    writable_.wait(lock, [&] { return batches_.size() < max_batches || g_cancellable_is_cancelled(cancel_); });
    check();
    batches_.emplace_back(std::vector<T>{});
    return std::get<std::vector<T>>(batches_.back());
}

void Operation::send(Record record) {
    std::unique_lock lock(mutex_);
    writable_batch<Record>(lock).push_back(std::move(record));
    if (!waiting_) return;
    waiting_ = false;
    lock.unlock();
    notify();
}

template<class T>
void Operation::send_entry(T entry) {
    std::unique_lock lock(mutex_);
    auto& batch = writable_batch<T>(lock);
    batch.push_back(std::move(entry));
    if (!waiting_ || batch.size() < batch_size) return;
    waiting_ = false;
    lock.unlock();
    notify();
}

template void Operation::send_entry(FileEntry);
template void Operation::send_entry(ProcessEntry);

bool Operation::ready_or_arm() {
    std::lock_guard lock(mutex_);
    waiting_ = !result_ && batches_.empty();
    return !waiting_;
}

std::optional<Record> Operation::join_if_finished() {
    {
        std::lock_guard lock(mutex_);
        if (!result_ || !batches_.empty()) return {};
    }
    thread_.join();
    return std::exchange(result_, {});
}

Operation::Batch Operation::take() {
    std::unique_lock lock(mutex_);
    if (batches_.empty()) return {};
    const bool full = batches_.size() == max_batches;
    auto batch = std::move(batches_.front());
    batches_.pop_front();
    lock.unlock();
    if (full) writable_.notify_one();
    return batch;
}

}
