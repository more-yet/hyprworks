#include <hyprworks/host.hpp>
#include "file_watch.hpp"
#include "files.hpp"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <unistd.h>

namespace hyprworks::host {
namespace {

void close_fd(int& fd) noexcept { if (fd >= 0) ::close(std::exchange(fd, -1)); }

void check(int result, const char* operation) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), operation);
}

void valid_path(const std::string& path) {
    if (path.empty() || path.size() > 16384 || path.contains('\0')) throw std::runtime_error("invalid file path");
}

}

std::expected<std::string, std::string> read_file(const std::string& path, std::size_t limit) {
    return read_file(path, limit, {});
}

std::expected<std::string, std::string> read_file(const std::string& path, std::size_t limit,
    const std::function<void(std::size_t)>& reserve) {
    int fd = -1;
    try {
        valid_path(path);
        if (limit > 16 * 1024 * 1024) throw std::runtime_error("file read limit exceeds 16 MiB");
        fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK); check(fd, "open file");
        struct stat status{}; check(fstat(fd, &status), "stat file");
        if (!S_ISREG(status.st_mode)) throw std::runtime_error("file is not regular");
        std::string result;
        const auto expected = status.st_size > 0 ? static_cast<std::size_t>(
            std::min<std::uintmax_t>(static_cast<std::uintmax_t>(status.st_size), limit)) : 0;
        char buffer[16384];
        if (expected > sizeof(buffer)) {
            if (reserve) reserve(expected);
            int error = 0;
            result.resize_and_overwrite(expected, [&](char* data, std::size_t) noexcept {
                ssize_t count;
                do { count = ::read(fd, data, expected); } while (count < 0 && errno == EINTR);
                if (count < 0) error = errno;
                return static_cast<std::size_t>(std::max<ssize_t>(0, count));
            });
            if (error) throw std::system_error(error, std::generic_category(), "read file");
            if (result.empty()) { close_fd(fd); return result; }
        }
        for (;;) {
            const auto size = ::read(fd, buffer, sizeof(buffer));
            if (size < 0 && errno == EINTR) continue;
            check(static_cast<int>(size), "read file");
            if (!size) break;
            if (static_cast<std::size_t>(size) > limit - result.size()) throw std::runtime_error("file read limit exceeded");
            if (reserve) reserve(result.size() + static_cast<std::size_t>(size));
            result.append(buffer, static_cast<std::size_t>(size));
        }
        close_fd(fd); return result;
    } catch (const std::exception& error) { close_fd(fd); return std::unexpected(error.what()); }
}

AtomicFileWriter::AtomicFileWriter(const std::string& path) {
    valid_path(path);
    const auto target = std::filesystem::absolute(path);
    destination_ = target.filename().string();
    parent_ = open(target.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    check(parent_, "open destination directory");
    try {
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            std::uint64_t random;
            const auto count = getrandom(&random, sizeof(random), 0);
            if (count < 0 && errno == EINTR) continue;
            check(static_cast<int>(count), "temporary filename randomness");
            if (count != sizeof(random)) throw std::runtime_error("incomplete temporary filename randomness");
            temporary_ = ".hyprworks-" + std::to_string(random);
            fd_ = openat(parent_, temporary_.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
            if (fd_ >= 0) return;
            if (errno != EEXIST) check(-1, "create temporary file");
        }
        throw std::runtime_error("temporary filename attempts exhausted");
    } catch (...) { close_fd(parent_); throw; }
}

AtomicFileWriter::~AtomicFileWriter() {
    if (fd_ >= 0) unlinkat(parent_, temporary_.c_str(), 0);
    close_fd(fd_); close_fd(parent_);
}

void AtomicFileWriter::append(std::string_view bytes) {
    while (!bytes.empty()) {
        const auto count = ::write(fd_, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) check(-1, "write temporary file");
        if (!count) throw std::runtime_error("file write made no progress");
        bytes.remove_prefix(static_cast<std::size_t>(count));
    }
}

void AtomicFileWriter::commit(bool replace, std::optional<unsigned> mode) {
    if (mode) check(fchmod(fd_, *mode & 0777), "set destination permissions");
    check(fsync(fd_), "sync file");
    check(renameat2(parent_, temporary_.c_str(), parent_, destination_.c_str(), replace ? 0u : RENAME_NOREPLACE), "publish destination");
    close_fd(fd_);
    check(fsync(parent_), "file published, durability uncertain");
}

std::expected<void, std::string> write_file(const std::string& path, std::string_view contents, bool replace) {
    try {
        if (contents.size() > 16 * 1024 * 1024) throw std::runtime_error("file write exceeds 16 MiB");
        AtomicFileWriter file(path); file.append(contents); file.commit(replace); return {};
    } catch (const std::exception& e) { return std::unexpected(e.what()); }
}

std::expected<std::string, std::string> temporary(const std::string& parent, bool directory) {
    try {
        valid_path(parent);
        auto path = (std::filesystem::absolute(parent) / "hyprworks-XXXXXX").string();
        if (directory) { if (!mkdtemp(path.data())) check(-1, "create temporary directory"); }
        else { const int fd = mkostemp(path.data(), O_CLOEXEC); check(fd, "create temporary file"); close(fd); }
        return path;
    } catch (const std::exception& e) { return std::unexpected(e.what()); }
}

std::expected<void, std::string> make_directory(const std::string& path) {
    try {
        valid_path(path);
        if (mkdir(path.c_str(), 0700) < 0) {
            if (errno != EEXIST) check(-1, "create directory");
            const int fd = open(path.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_PATH);
            check(fd, "open existing directory"); close(fd);
        }
        return {};
    } catch (const std::exception& e) { return std::unexpected(e.what()); }
}

FileLock::~FileLock() { release(); }
void FileLock::release() noexcept { close_fd(fd_); }

std::expected<void, std::string> FileLock::acquire(const std::string& path) {
    if (fd_ >= 0) return std::unexpected("lock already held");
    int fd = -1;
    try {
        valid_path(path);
        fd = open(path.c_str(), O_CREAT | O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0600); check(fd, "open lock file");
        struct stat st{}; check(fstat(fd, &st), "stat lock file");
        if (!S_ISREG(st.st_mode)) throw std::runtime_error("lock requires a regular file");
        check(flock(fd, LOCK_EX | LOCK_NB), "acquire lock");
        fd_ = fd; return {};
    } catch (const std::exception& e) { close_fd(fd); return std::unexpected(e.what()); }
}

FileWatch::~FileWatch() { stop(); }
void FileWatch::stop() noexcept { close_fd(fd_); targets_.clear(); }

int watch_directory(int& fd, const char* path) {
    const bool opening = fd < 0;
    if (opening) {
        fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        check(fd, "create file watch");
    }
    const int descriptor = inotify_add_watch(fd, path, directory_events);
    if (descriptor < 0) {
        const int error = errno;
        if (opening) close_fd(fd);
        throw std::system_error(error, std::generic_category(), "watch directory");
    }
    return descriptor;
}

std::expected<void, std::string> FileWatch::start(const std::string& path, bool directory) {
    FileWatch next;
    if (auto result = next.add(path, directory); !result) return result;
    std::swap(fd_, next.fd_);
    targets_.swap(next.targets_);
    return {};
}

std::expected<void, std::string> FileWatch::add(const std::string& path, bool directory) {
    try {
        valid_path(path);
        const auto target = std::filesystem::absolute(path);
        const auto parent = directory ? target : target.parent_path();
        Target added{.path = target.string(), .name_offset = 0};
        added.name_offset = added.path.size() - (directory ? 0 : target.filename().native().size());
        for (const auto& existing : targets_)
            if (existing.path == added.path && existing.name_offset == added.name_offset) return {};
        if (targets_.size() == max_targets)
            throw std::runtime_error("file watch target limit reached (" + std::to_string(max_targets) + ")");
        if (targets_.size() == targets_.capacity())
            targets_.reserve(std::min(max_targets, std::max<std::size_t>(4, targets_.size() * 2)));
        added.descriptor = watch_directory(fd_, parent.c_str());
        targets_.push_back(std::move(added));
        return {};
    } catch (const std::exception& error) { return std::unexpected(error.what()); }
}

FileUpdate FileWatch::dispatch() {
    FileUpdate update;
    if (fd_ < 0) return update;
    update.overflow = read_file_events(fd_, [&](int descriptor, std::string_view name, bool invalidated) {
        if (invalidated) update.invalidated = update.changed = true;
        if (update.changed) return;
        for (const auto& target : targets_)
            if (target.descriptor == descriptor && (target.name_offset == target.path.size() ||
                std::string_view(target.path).substr(target.name_offset) == name)) {
                update.changed = true;
                break;
            }
    });
    update.changed |= update.overflow;
    if (update.invalidated) stop();
    return update;
}

}
