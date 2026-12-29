#pragma once

#include "media.hpp"
#include <hyprworks/host.hpp>
#include <cerrno>
#include <fcntl.h>
#include <system_error>
#include <sys/mman.h>
#include <unistd.h>

namespace hyprworks::lua {

inline constexpr char source_disconnected[] = "recording source disconnected";

struct MediaOutput {
    MediaJob& job;
    std::optional<host::AtomicFileWriter> writer;
    int fd = -1;
    explicit MediaOutput(MediaJob& job) : job(job) {
        if (job.kind == MediaJob::Kind::encoded_png) {
            fd = memfd_create("hyprworks-image", MFD_CLOEXEC | MFD_ALLOW_SEALING);
            if (fd < 0) throw std::system_error(errno, std::generic_category(), "create encoded image");
        } else writer.emplace(job.path);
    }
    ~MediaOutput() { if (fd >= 0) close(fd); }
    void write(std::string_view data) {
        if (job.cancelled) throw std::runtime_error("media operation cancelled");
        constexpr std::uint64_t png_limit = 128 * 1024 * 1024, video_limit = UINT64_C(8) * 1024 * 1024 * 1024;
        const auto limit = job.kind == MediaJob::Kind::recording ? video_limit : png_limit;
        if (data.size() > limit - job.bytes.load(std::memory_order_relaxed))
            throw std::runtime_error("media file size limit reached");
        const auto size = data.size();
        if (writer) writer->append(data);
        else while (!data.empty()) {
            const auto count = ::write(fd, data.data(), data.size());
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::system_error(count < 0 ? errno : EIO, std::generic_category(), "write encoded image");
            data.remove_prefix(static_cast<std::size_t>(count));
        }
        job.bytes.fetch_add(size, std::memory_order_relaxed);
    }
    void commit() {
        if (job.cancelled) throw std::runtime_error("media operation cancelled");
        if (writer) writer->commit(false);
        else {
            if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
                throw std::system_error(errno, std::generic_category(), "seal encoded image");
            auto descriptor = dbus::FileDescriptor::duplicate(fd);
            if (!descriptor) throw std::runtime_error(descriptor.error());
            job.encoded = std::move(*descriptor);
        }
    }
};

extern "C" void hyprworks_record(MediaJob& job, int fps, const std::array<std::string, 2>& sources);

}
