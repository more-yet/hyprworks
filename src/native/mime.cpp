#include <hyprworks/desktop.hpp>
#include "eventfd.hpp"
#include <gio/gio.h>
#include <array>
#include <cassert>
#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprworks::desktop {
namespace {

void detect(ContentType& result) {
    const int fd = open(result.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "open MIME source");
    struct File { int fd; ~File() { close(fd); } } file{fd};
    struct stat info{};
    if (fstat(fd, &info) < 0) throw std::system_error(errno, std::generic_category(), "stat MIME source");
    if (S_ISDIR(info.st_mode)) { result.mime = "inode/directory"; return; }
    if (!S_ISREG(info.st_mode)) throw std::runtime_error("MIME source must be a regular file or directory");
    std::array<guchar, 16384> prefix;
    std::size_t used = 0;
    for (unsigned attempt = 0; used < prefix.size() && attempt < 16; ++attempt) {
        const auto count = pread(fd, prefix.data() + used, prefix.size() - used, static_cast<off_t>(used));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::system_error(errno, std::generic_category(), "read MIME source");
        if (!count) break;
        used += static_cast<std::size_t>(count);
        if (static_cast<off_t>(used) == info.st_size) break;
    }
    gboolean uncertain = false;
    const std::unique_ptr<char, decltype(&g_free)> type(
        g_content_type_guess(result.path.c_str(), prefix.data(), used, &uncertain), g_free);
    const std::unique_ptr<char, decltype(&g_free)> mime(g_content_type_get_mime_type(type.get()), g_free);
    result.mime = mime ? mime.get() : "application/octet-stream";
    result.uncertain = uncertain;
}

}

MimeJob::MimeJob(std::span<const std::string_view> paths, int wake) {
    if (paths.empty() || paths.size() > 256) throw std::runtime_error("MIME lookup requires 1..256 paths");
    results_.reserve(paths.size());
    for (const auto path : paths) {
        if (path.empty() || path.size() > 4096 || path.contains('\0'))
            throw std::runtime_error("MIME path budget exceeded");
        results_.push_back({std::string(path), {}, {}, false});
    }
    thread_ = std::thread([this, wake] {
        for (auto& result : results_) {
            if (cancelled_) break;
            try { detect(result); }
            catch (const std::exception& error) { result.error = error.what(); }
        }
        done_.store(true, std::memory_order_release);
        signal_event(wake);
    });
}

MimeJob::~MimeJob() { cancel(); if (thread_.joinable()) thread_.join(); }
std::vector<ContentType> MimeJob::take_results() {
    assert(done() && thread_.joinable());
    thread_.join();
    return std::move(results_);
}

}
