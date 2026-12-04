#pragma once

#include <hyprworks/dbus.hpp>
#include <atomic>
#include <thread>

namespace hyprworks::lua {

std::uint64_t sealed_png_size(const dbus::FileDescriptor& input);

struct ScreenshotStore {
    using Clock = std::chrono::steady_clock;
    static constexpr auto lifetime = std::chrono::minutes(5);
    static constexpr std::uint64_t byte_limit = 256 * 1024 * 1024;
    static constexpr std::size_t file_limit = 32, job_limit = 4;
    struct Job {
        std::uint64_t token, bytes;
        std::string path, uri, error;
        std::atomic<bool> cancelled{false}, done{false};
        std::thread thread;
        Job(std::uint64_t token, std::uint64_t bytes, std::string path, dbus::FileDescriptor input, int wake);
        ~Job();
    };
    struct File {
        std::string path;
        std::uint64_t bytes;
        Clock::time_point expires;
    };
    std::vector<std::unique_ptr<Job>> jobs;
    explicit ScreenshotStore(std::string directory);
    ~ScreenshotStore();
    ScreenshotStore(const ScreenshotStore&) = delete;
    ScreenshotStore& operator=(const ScreenshotStore&) = delete;
    void admit(std::uint64_t token, dbus::FileDescriptor input, int wake);
    void cancel(std::uint64_t token);
    bool complete(std::size_t index);
    void finish(std::size_t index, bool published);
    void expire(Clock::time_point now = Clock::now());
    std::optional<Clock::time_point> deadline() const;
private:
    std::string directory_;
    int lock_fd_ = -1;
    std::vector<File> files_;
    std::uint64_t bytes_ = 0;
};

}
