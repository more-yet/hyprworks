#include "screenshots.hpp"
#include <hyprworks/host.hpp>
#include <glib.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {

void check(bool okay, const char* operation) {
    if (!okay) throw std::system_error(errno, std::generic_category(), operation);
}

}

std::uint64_t sealed_png_size(const dbus::FileDescriptor& input) {
    constexpr int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
    const int actual = fcntl(input.get(), F_GET_SEALS);
    if (actual < 0 || (actual & seals) != seals)
        throw std::runtime_error("screenshot requires a sealed PNG descriptor");
    struct stat info{};
    check(fstat(input.get(), &info) == 0, "stat screenshot");
    if (!S_ISREG(info.st_mode) || info.st_size < 24 || info.st_size > 128 * 1024 * 1024)
        throw std::runtime_error("screenshot requires a sealed PNG descriptor within 128 MiB");
    std::array<unsigned char, 24> header{};
    ssize_t count;
    do { count = pread(input.get(), header.data(), header.size(), 0); } while (count < 0 && errno == EINTR);
    if (count != static_cast<ssize_t>(header.size()) || std::memcmp(header.data(), "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16))
        throw std::runtime_error("screenshot requires a PNG header");
    const auto number = [&](std::size_t offset) {
        return std::uint32_t(header[offset]) << 24 | std::uint32_t(header[offset + 1]) << 16 |
            std::uint32_t(header[offset + 2]) << 8 | header[offset + 3];
    };
    const auto width = number(16), height = number(20);
    if (!width || !height || width > 8192 || height > 8192 || std::uint64_t(width) * height > 16 * 1024 * 1024)
        throw std::runtime_error("screenshot dimensions exceed the image budget");
    return static_cast<std::uint64_t>(info.st_size);
}

namespace {

std::string filename() {
    std::array<unsigned char, 16> random{};
    ssize_t count;
    do { count = getrandom(random.data(), random.size(), 0); } while (count < 0 && errno == EINTR);
    check(count == static_cast<ssize_t>(random.size()), "screenshot filename randomness");
    std::string name;
    for (const auto byte : random) {
        name += "0123456789abcdef"[byte >> 4]; name += "0123456789abcdef"[byte & 15];
    }
    return name + ".png";
}

bool result_name(std::string_view name) {
    return name.size() == 36 && name.ends_with(".png") &&
        name.substr(0, 32).find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

}

ScreenshotStore::Job::Job(std::uint64_t token, std::uint64_t bytes, std::string path, dbus::FileDescriptor input, int wake)
    : token(token), bytes(bytes), path(std::move(path)) {
    const int reserved = open(this->path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    check(reserved >= 0, "reserve screenshot result");
    close(reserved);
    try { thread = std::thread([this, input = std::move(input), wake] {
        try {
            host::AtomicFileWriter writer(this->path);
            std::array<char, 65536> buffer;
            std::uint64_t offset = 0;
            while (offset < this->bytes) {
                if (cancelled) throw std::runtime_error("screenshot cancelled");
                const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), this->bytes - offset));
                const auto count = pread(input.get(), buffer.data(), size, static_cast<off_t>(offset));
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) throw std::runtime_error("cannot read screenshot extent");
                writer.append({buffer.data(), static_cast<std::size_t>(count)});
                offset += static_cast<std::uint64_t>(count);
            }
            if (cancelled) throw std::runtime_error("screenshot cancelled");
            writer.commit(true);
        } catch (const std::exception& failure) { error = failure.what(); }
        done.store(true, std::memory_order_release);
        const std::uint64_t one = 1;
        while (write(wake, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }); } catch (...) { unlink(this->path.c_str()); throw; }
}

ScreenshotStore::Job::~Job() {
    cancelled = true;
    if (thread.joinable()) thread.join();
    if (!path.empty()) unlink(path.c_str());
}

ScreenshotStore::ScreenshotStore(std::string directory) : directory_(std::move(directory)) {
    if (directory_.empty() || directory_[0] != '/' || directory_.size() > 4000 || directory_.contains('\0'))
        throw std::runtime_error("screenshot directory must be an absolute path within 4000 bytes");
    if (mkdir(directory_.c_str(), 0700) < 0 && errno != EEXIST) check(false, "create screenshot directory");
    const int fd = open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    check(fd >= 0, "open screenshot directory");
    struct Directory { int fd; ~Directory() { close(fd); } } owner{fd};
    struct stat info{};
    check(fstat(fd, &info) == 0, "stat screenshot directory");
    if (info.st_uid != getuid() || (info.st_mode & 0777) != 0700)
        throw std::runtime_error("screenshot directory must be owned by this user with mode 0700");
    lock_fd_ = openat(fd, ".lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    try {
        check(lock_fd_ >= 0, "open screenshot lock");
        check(flock(lock_fd_, LOCK_EX | LOCK_NB) == 0, "lock screenshot directory");
        files_.reserve(file_limit); jobs.reserve(job_limit);
        const auto now = Clock::now();
        const auto wall = std::chrono::system_clock::now();
        unsigned count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
            if (++count > 4096) throw std::runtime_error("screenshot directory scan limit reached");
            const auto name = entry.path().filename().string();
            if (name.starts_with(".hyprworks-")) {
                check(unlinkat(fd, name.c_str(), 0) == 0, "remove abandoned screenshot staging file");
                continue;
            }
            if (!result_name(name)) continue;
            check(fstatat(fd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0, "stat retained screenshot");
            if (!S_ISREG(info.st_mode) || info.st_size < 0) throw std::runtime_error("invalid retained screenshot");
            const auto modified = std::chrono::system_clock::from_time_t(info.st_mtim.tv_sec) +
                std::chrono::nanoseconds(info.st_mtim.tv_nsec);
            const auto remaining = std::min<std::chrono::system_clock::duration>(lifetime, modified + lifetime - wall);
            if (!info.st_size || remaining <= decltype(remaining)::zero()) {
                check(unlinkat(fd, name.c_str(), 0) == 0, "expire screenshot");
                continue;
            }
            const auto bytes = static_cast<std::uint64_t>(info.st_size);
            if (files_.size() == file_limit || bytes > byte_limit - bytes_)
                throw std::runtime_error("retained screenshot quota exceeded");
            files_.push_back({entry.path().string(), bytes, now + remaining});
            bytes_ += bytes;
        }
    } catch (...) {
        if (lock_fd_ >= 0) close(std::exchange(lock_fd_, -1));
        throw;
    }
}

ScreenshotStore::~ScreenshotStore() {
    for (auto& job : jobs) job->cancelled = true;
    jobs.clear();
    if (lock_fd_ >= 0) close(lock_fd_);
}

void ScreenshotStore::admit(std::uint64_t token, dbus::FileDescriptor input, int wake) {
    expire();
    const auto bytes = sealed_png_size(input);
    if (jobs.size() == job_limit || jobs.size() + files_.size() == file_limit || bytes > byte_limit - bytes_)
        throw std::runtime_error("screenshot storage quota reached");
    if (std::ranges::any_of(jobs, [&](const auto& job) { return job->token == token; }))
        throw std::runtime_error("screenshot is already saving");
    auto job = std::make_unique<Job>(token, bytes, directory_ + "/" + filename(), std::move(input), wake);
    jobs.push_back(std::move(job));
    bytes_ += bytes;
}

void ScreenshotStore::cancel(std::uint64_t token) {
    for (auto& job : jobs) if (job->token == token) job->cancelled = true;
}

bool ScreenshotStore::complete(std::size_t index) {
    auto& job = *jobs[index];
    if (!job.done.load(std::memory_order_acquire)) return false;
    job.thread.join();
    if (job.cancelled) job.error = "screenshot cancelled";
    if (job.error.empty()) {
        try {
            check(utimensat(AT_FDCWD, job.path.c_str(), nullptr, 0) == 0, "timestamp screenshot result");
            const std::unique_ptr<char, decltype(&g_free)> uri(g_filename_to_uri(job.path.c_str(), nullptr, nullptr), g_free);
            if (!uri) throw std::runtime_error("cannot encode screenshot result URI");
            job.uri = uri.get();
        } catch (const std::exception& error) { job.error = error.what(); }
    }
    return true;
}

void ScreenshotStore::finish(std::size_t index, bool published) {
    auto& job = *jobs[index];
    assert(job.done.load(std::memory_order_acquire) && !job.thread.joinable());
    if (published) {
        assert(job.error.empty() && !job.uri.empty());
        files_.push_back({std::move(job.path), job.bytes, Clock::now() + lifetime});
        job.path.clear();
    } else bytes_ -= job.bytes;
    jobs.erase(jobs.begin() + static_cast<std::ptrdiff_t>(index));
}

void ScreenshotStore::expire(Clock::time_point now) {
    for (std::size_t i = files_.size(); i-- > 0;) {
        const auto& file = files_[i];
        if (file.expires > now) continue;
        check(unlink(file.path.c_str()) == 0 || errno == ENOENT, "expire screenshot");
        bytes_ -= file.bytes;
        files_.erase(files_.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

std::optional<ScreenshotStore::Clock::time_point> ScreenshotStore::deadline() const {
    if (std::ranges::any_of(jobs, [](const auto& job) { return job->done.load(std::memory_order_acquire); }))
        return Clock::time_point::min();
    if (files_.empty()) return {};
    return std::ranges::min_element(files_, {}, &File::expires)->expires;
}

}
