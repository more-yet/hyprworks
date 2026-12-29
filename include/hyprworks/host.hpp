#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <poll.h>
#include <sys/types.h>

namespace hyprworks::host {

using Clock = std::chrono::steady_clock;

class Timer {
public:
    std::expected<void, std::string> start(std::chrono::milliseconds delay, bool repeat = false);
    void stop() noexcept;
    std::optional<Clock::time_point> deadline() const noexcept { return deadline_; }
    std::uint64_t dispatch(Clock::time_point now = Clock::now()) noexcept;
private:
    std::optional<Clock::time_point> deadline_;
    Clock::duration interval_{};
};

struct ProcessOptions {
    std::string directory;
    std::chrono::milliseconds timeout{};
    std::size_t output_limit = 0;
    std::size_t input_limit = 65536;
    bool terminate_on_io_error = true;
    std::string stdin_file, stdout_file, stderr_file;
    std::optional<int> stdin_fd;
    std::vector<std::pair<std::string, std::string>> environment;
    struct Terminal { unsigned short rows = 24, columns = 80; bool raw = false, echo = true; };
    std::optional<Terminal> terminal;
};

enum class ProcessOutcome { exited, signalled, cancelled, timed_out, failed };
struct ProcessResult {
    ProcessOutcome outcome = ProcessOutcome::exited;
    int exit_code = 0, signal = 0;
    std::string stdout_text, stderr_text, error;
    std::size_t stdin_discarded = 0;
    bool truncated = false;
};

struct ProcessWait {
    std::array<pollfd, 4> fds{{{-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}}};
    std::optional<Clock::time_point> deadline;
private:
    friend class Process;
    std::uint64_t generation = 0;
};

class Process {
public:
    Process();
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    std::expected<void, std::string> start(std::span<const std::string> arguments, const ProcessOptions& options);
    std::expected<void, std::string> cancel();
    bool running() const noexcept;
    std::expected<std::size_t, std::string> write(std::string_view data);
    std::expected<void, std::string> close_input();
    std::expected<void, std::string> hangup();
    std::expected<void, std::string> resize(unsigned short rows, unsigned short columns);
    std::expected<void, std::string> signal(int number);
    std::size_t queued() const noexcept;
    std::size_t input_discarded() const noexcept;
    std::string_view output(bool stderr_stream) const noexcept;
    std::uint64_t output_offset(bool stderr_stream) const noexcept;
    std::array<std::uint64_t, 2> output_counts() const noexcept;
    std::string_view error() const noexcept;
    const std::optional<ProcessResult>& result() const noexcept;
    ProcessWait prepare_wait();
    bool dispatch(const ProcessWait& ready, std::array<std::string, 2>* chunks = nullptr);
private:
    struct State;
    std::unique_ptr<State> state_;
};

std::expected<void, std::string> launch(std::span<const std::string> arguments, const std::string& directory = {});
std::expected<std::string, std::string> read_file(const std::string& path, std::size_t limit);
std::expected<void, std::string> write_file(const std::string& path, std::string_view contents, bool replace);
std::expected<std::string, std::string> temporary(const std::string& parent, bool directory);
std::expected<void, std::string> make_directory(const std::string& path);
class FileLock {
public:
    FileLock() = default;
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    std::expected<void, std::string> acquire(const std::string& path);
    void release() noexcept;
private:
    int fd_ = -1;
};

class AtomicFileWriter {
public:
    explicit AtomicFileWriter(const std::string& path);
    ~AtomicFileWriter();
    AtomicFileWriter(const AtomicFileWriter&) = delete;
    AtomicFileWriter& operator=(const AtomicFileWriter&) = delete;
    void append(std::string_view bytes);
    void commit(bool replace, std::optional<unsigned> mode = {});
private:
    int parent_ = -1, fd_ = -1;
    std::string destination_, temporary_;
};
ssize_t write_pipe(int fd, const char* data, std::size_t size);

struct FileUpdate {
    bool changed = false, overflow = false, invalidated = false;
};

class FileWatch {
public:
    static constexpr std::size_t max_targets = 256;
    FileWatch() = default;
    ~FileWatch();
    FileWatch(const FileWatch&) = delete;
    FileWatch& operator=(const FileWatch&) = delete;
    std::expected<void, std::string> start(const std::string& path, bool directory = false);
    std::expected<void, std::string> add(const std::string& path, bool directory = false);
    void stop() noexcept;
    pollfd prepare_wait() const noexcept { return {fd_, POLLIN, 0}; }
    FileUpdate dispatch();
    bool running() const noexcept { return fd_ >= 0; }
private:
    int fd_ = -1;
    struct Target {
        int descriptor = -1;
        std::string path;
        std::size_t name_offset;
    };
    std::vector<Target> targets_;
};

}
