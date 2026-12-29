#include "filesystem.hpp"
#include <hyprworks/host.hpp>
#include <archive.h>
#include <archive_entry.h>
#include <filesystem>
#include <fcntl.h>
#include <unistd.h>

namespace hyprworks::fs {
namespace {

using Path = std::filesystem::path;
using Archive = std::unique_ptr<archive, decltype(&archive_free)>;

void checked(archive* archive, la_ssize_t result) {
    if (result >= 0) return;
    const char* message = archive_error_string(archive);
    throw std::runtime_error(message ? message : "archive operation failed");
}

void unpack(Operation& job, const std::string& path, const Path& directory) {
    Archive reader(archive_read_new(), archive_free);
    if (!reader) throw std::bad_alloc();
    auto* input = reader.get();
    checked(input, archive_read_support_filter_all(input));
    checked(input, archive_read_support_format_all(input));
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("expected a regular archive");
    checked(input, archive_read_open_filename(input, path.c_str(), 65536));
    if (!directory.empty() && mkdir(directory.c_str(), 0700) < 0)
        throw std::system_error(errno, std::generic_category(), "create extraction directory");
    std::uint64_t remaining = UINT64_C(8) << 30;
    for (unsigned count = 0;; ++count) {
        job.check();
        archive_entry* entry;
        const int result = archive_read_next_header(input, &entry);
        if (result == ARCHIVE_EOF) break;
        checked(input, result);
        const auto* name = archive_entry_pathname(entry);
        if (!name || std::string_view(name).size() > 4096 || count >= 100000)
            throw std::runtime_error("archive entry limit exceeded");
        const auto type = archive_entry_filetype(entry);
        const auto* kind = type == AE_IFDIR ? "directory" : type == AE_IFREG ? "file" : "other";
        if (directory.empty()) {
            job.send_entry(ArchiveEntry{name, archive_entry_size(entry), kind});
        } else {
            const Path relative(name);
            if (relative.empty() || relative.is_absolute() || std::ranges::find(relative, "..") != relative.end() ||
                archive_entry_hardlink(entry) || archive_entry_symlink(entry) || (type != AE_IFDIR && type != AE_IFREG))
                throw std::runtime_error("unsafe or unsupported archive member");
            const auto target = directory / relative;
            if (type == AE_IFDIR) std::filesystem::create_directories(target);
            else {
                std::filesystem::create_directories(target.parent_path());
                host::AtomicFileWriter writer(target);
                for (;;) {
                    job.check();
                    char data[65536];
                    const auto bytes = archive_read_data(input, data, sizeof(data));
                    checked(input, bytes);
                    if (!bytes) break;
                    const auto size = static_cast<std::size_t>(bytes);
                    if (size > remaining) throw std::runtime_error("expanded archive exceeds 8 GiB");
                    remaining -= size;
                    writer.append({data, size});
                }
                writer.commit(false, 0600 | (archive_entry_perm(entry) & 0100));
            }
            job.send({{"kind", "entry"}, {"path", name}, {"size", archive_entry_size(entry)}, {"type", kind}});
        }
    }
    checked(input, archive_read_close(input));
}

}

void list_archive(Operation& job, const std::string& path) { unpack(job, path, {}); }

void extract(Operation& job, const std::string& path, const std::string& directory) { unpack(job, path, directory); }

void archive_directory(Operation& job, const std::string& directory, const std::string& destination) {
    const auto root = std::filesystem::canonical(directory);
    const auto target = std::filesystem::weakly_canonical(std::filesystem::absolute(destination));
    if (std::mismatch(root.begin(), root.end(), target.begin(), target.end()).first == root.end())
        throw std::runtime_error("archive must be outside source directory");
    host::AtomicFileWriter writer(destination);
    Archive output(archive_write_new(), archive_free);
    std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(), archive_entry_free);
    if (!output || !entry) throw std::bad_alloc();
    auto* out = output.get();
    checked(out, archive_write_set_format_zip(out));
    checked(out, archive_write_set_bytes_in_last_block(out, 1));
    checked(out, archive_write_open(out, &writer, nullptr, [](archive* out, void* context, const void* data, std::size_t size) -> la_ssize_t {
        try {
            static_cast<host::AtomicFileWriter*>(context)->append({static_cast<const char*>(data), size});
            return static_cast<la_ssize_t>(size);
        } catch (const std::exception& error) {
            archive_set_error(out, EIO, "%s", error.what());
            return -1;
        }
    }, nullptr));
    for (const auto& file : std::filesystem::recursive_directory_iterator(root)) {
        job.check();
        const auto path = file.path().lexically_relative(root);
        struct stat info{};
        if (lstat(file.path().c_str(), &info) < 0) throw std::system_error(errno, std::generic_category(), path);
        if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) throw std::runtime_error("ZIP creation requires files and directories");
        archive_entry_clear(entry.get());
        archive_entry_set_pathname(entry.get(), path.c_str());
        archive_entry_copy_stat(entry.get(), &info);
        if (S_ISDIR(info.st_mode)) archive_entry_set_size(entry.get(), 0);
        checked(out, archive_write_header(out, entry.get()));
        if (S_ISREG(info.st_mode)) {
            struct Input {
                int fd;
                ~Input() { if (fd >= 0) close(fd); }
            } input{open(file.path().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
            if (input.fd < 0) throw std::system_error(errno, std::generic_category(), path);
            auto remaining = info.st_size;
            while (remaining > 0) {
                job.check();
                char data[65536];
                const auto count = read(input.fd, data, sizeof(data));
                if (count < 0 && errno == EINTR) continue;
                if (count < 0) throw std::system_error(errno, std::generic_category(), path);
                if (!count || count > remaining) throw std::runtime_error("file changed during compression");
                const auto written = archive_write_data(out, data, static_cast<std::size_t>(count));
                checked(out, written);
                if (written != count) throw std::runtime_error("incomplete archive write");
                remaining -= count;
            }
        }
        checked(out, archive_write_finish_entry(out));
        job.send({{"kind", "entry"}, {"path", path.string()}});
    }
    checked(out, archive_write_close(out));
    job.check();
    writer.commit(false);
}

}
