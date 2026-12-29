#pragma once

#include <gio/gio.h>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <variant>
#include <vector>

namespace hyprworks {

using Field = std::variant<std::int64_t, std::string, bool, double>;
using Record = std::vector<std::pair<std::string, Field>>;

struct FileEntry {
    std::string path;
    struct stat info;
};

struct ArchiveEntry {
    std::string path;
    std::int64_t size;
    const char* type;
};

struct ProcessEntry {
    std::int64_t pid, ppid;
    std::string name;
    char state;
    std::int64_t user, system, threads, start, virtual_bytes, resident_bytes;
};

class Operation {
public:
    using Work = std::move_only_function<void(Operation&)>;
    using Batch = std::variant<std::vector<Record>, std::vector<FileEntry>, std::vector<ArchiveEntry>, std::vector<ProcessEntry>>;
    static constexpr std::size_t batch_size = 32;

    explicit Operation(int wake) : wake_(wake) {}
    ~Operation();
    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;

    void start(Work work);
    void send(Record record);
    template<class T> void send_entry(T entry);
    void check() const;
    void cancel();
    bool ready_or_arm();
    std::optional<Record> join_if_finished();
    Batch take();
    GCancellable* cancellation() const { return cancel_; }

private:
    template<class T> std::vector<T>& writable_batch(std::unique_lock<std::mutex>& lock);
    int wake_;
    std::mutex mutex_;
    std::condition_variable writable_;
    std::deque<Batch> batches_;
    bool waiting_ = false;
    GCancellable* cancel_ = g_cancellable_new();
    std::optional<Record> result_;
    std::thread thread_;
};

}
