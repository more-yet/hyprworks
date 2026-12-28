#include "filesystem.hpp"
#include <hyprworks/host.hpp>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace hyprworks::fs {
namespace {

using Path = std::filesystem::path;

void check(int result, const Path& path) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), path);
}

struct File {
    int fd;
    File(int parent, const Path& name, int flags) :
        fd(openat(parent, name.c_str(), flags | O_CLOEXEC | O_NOFOLLOW)) { check(fd, name); }
    File(const File&) = delete;
    ~File() { close(fd); }
};

void children(Operation& job, int parent, const Path& path, auto visit) {
    const int fd = openat(parent, path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    check(fd, path);
    const auto release = [](DIR* dir) { closedir(dir); };
    std::unique_ptr<DIR, decltype(release)> dir(fdopendir(fd));
    if (!dir) {
        const int error = errno;
        close(fd);
        throw std::system_error(error, std::generic_category(), path);
    }
    for (;;) {
        job.check();
        errno = 0;
        auto* entry = readdir(dir.get());
        if (!entry) {
            if (errno) check(-1, path);
            return;
        }
        const std::string_view name(entry->d_name);
        if (name != "." && name != "..") visit(fd, entry->d_name);
    }
}

struct stat status(int parent, const Path& name) {
    struct stat info{};
    check(fstatat(parent, name.c_str(), &info, AT_SYMLINK_NOFOLLOW), name);
    return info;
}

void describe(Operation& job, const std::string& path, const char* name, const struct stat& info) {
    const auto type = S_ISREG(info.st_mode) ? "file" : S_ISDIR(info.st_mode) ? "directory" :
        S_ISLNK(info.st_mode) ? "symlink" : "special";
    Record entry;
    entry.reserve(12);
    entry.emplace_back("kind", "entry");
    entry.emplace_back("path", path);
    entry.emplace_back("name", name);
    entry.emplace_back("type", type);
    entry.emplace_back("mode", info.st_mode & 07777U);
    entry.emplace_back("uid", info.st_uid);
    entry.emplace_back("gid", info.st_gid);
    entry.emplace_back("size", info.st_size);
    entry.emplace_back("modified", info.st_mtim.tv_sec);
    entry.emplace_back("modified_ns", info.st_mtim.tv_nsec);
    entry.emplace_back("device", std::to_string(info.st_dev));
    entry.emplace_back("inode", std::to_string(info.st_ino));
    job.send(std::move(entry));
}

Path target(const Path& input) {
    auto path = input;
    while (path.has_relative_path() && path.filename().empty()) path = path.parent_path();
    if (path.filename().empty() || path.filename() == "." || path.filename() == "..")
        throw std::runtime_error("expected a named filesystem entry");
    return path;
}

void erase(Operation& job, int parent, const Path& name, unsigned depth) {
    job.check();
    if (depth > 128) throw std::runtime_error("directory nesting exceeds 128");
    const bool directory = S_ISDIR(status(parent, name).st_mode);
    if (directory) children(job, parent, name, [&](int fd, const char* child) { erase(job, fd, child, depth + 1); });
    job.check();
    check(unlinkat(parent, name.c_str(), directory ? AT_REMOVEDIR : 0), name);
    job.send({{"kind", "removed"}, {"name", name.string()}});
}

void copy_contents(Operation& job, int parent, const Path& name, const Path& destination, const struct stat& info) {
    File file(parent, name, O_RDONLY | O_NONBLOCK);
    struct stat opened{};
    check(fstat(file.fd, &opened), name);
    if (opened.st_dev != info.st_dev || opened.st_ino != info.st_ino || !S_ISREG(opened.st_mode))
        throw std::runtime_error("source changed before copy");
    host::AtomicFileWriter writer(destination);
    std::int64_t bytes = 0;
    char buffer[65536];
    for (;;) {
        job.check();
        const auto count = read(file.fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) check(-1, name);
        if (!count) break;
        writer.append({buffer, static_cast<std::size_t>(count)});
        bytes += count;
        if (bytes % (1024 * 1024) < count)
            job.send({{"kind", "progress"}, {"name", name.string()}, {"bytes", bytes}, {"total", info.st_size}});
    }
    if (bytes != info.st_size) throw std::runtime_error("source size changed during copy");
    job.check();
    writer.commit(false, info.st_mode & 0777);
}

void duplicate(Operation& job, int parent, const Path& name, const Path& destination, unsigned depth, bool moving) {
    job.check();
    if (depth > 128) throw std::runtime_error("directory nesting exceeds 128");
    const auto info = status(parent, name);
    if (S_ISDIR(info.st_mode)) {
        if (!depth) {
            const auto root = std::filesystem::canonical(name);
            const auto path = std::filesystem::weakly_canonical(std::filesystem::absolute(destination));
            if (std::mismatch(root.begin(), root.end(), path.begin(), path.end()).first == root.end())
                throw std::runtime_error("cannot copy a directory inside itself");
        }
        check(mkdir(destination.c_str(), 0700), destination);
        File dir(AT_FDCWD, destination, O_DIRECTORY | O_RDONLY);
        const Path base("/proc/self/fd/" + std::to_string(dir.fd));
        children(job, parent, name, [&](int fd, const char* child) { duplicate(job, fd, child, base / child, depth + 1, moving); });
        check(fchmod(dir.fd, info.st_mode & 0777), destination);
    } else if (S_ISLNK(info.st_mode)) {
        char link[4097];
        const auto length = readlinkat(parent, name.c_str(), link, sizeof(link));
        if (length < 0) check(-1, name);
        if (length == sizeof(link)) throw std::runtime_error("symlink target too long");
        link[length] = 0;
        check(symlink(link, destination.c_str()), destination);
    } else if (S_ISREG(info.st_mode)) {
        copy_contents(job, parent, name, destination, info);
    } else throw std::runtime_error("cannot copy a special file");
    if (moving) {
        job.check();
        const auto now = status(parent, name);
        if (now.st_dev != info.st_dev || now.st_ino != info.st_ino || (S_ISREG(info.st_mode) &&
            (now.st_size != info.st_size || now.st_mtim.tv_sec != info.st_mtim.tv_sec || now.st_mtim.tv_nsec != info.st_mtim.tv_nsec)))
            throw std::runtime_error("source changed during move");
        check(unlinkat(parent, name.c_str(), S_ISDIR(info.st_mode) ? AT_REMOVEDIR : 0), name);
    }
    job.send({{"kind", moving ? "moved" : "copied"}, {"name", name.string()}, {"bytes", S_ISREG(info.st_mode) ? info.st_size : 0}});
}

template<class T>
using Object = std::unique_ptr<T, decltype(&g_object_unref)>;

void check_error(GError* error) {
    if (!error) return;
    std::unique_ptr<GError, decltype(&g_error_free)> owned(error, g_error_free);
    throw std::runtime_error(error->message);
}

Object<GFile> trash_item(const std::string& name) {
    if (name.empty() || name == "." || name == ".." || name.contains('/') || name.contains('\0'))
        throw std::runtime_error("invalid trash item name");
    Object<GFile> root(g_file_new_for_uri("trash:///"), g_object_unref);
    return {g_file_get_child(root.get(), name.c_str()), g_object_unref};
}

void delete_item(Operation& job, GFile* file, const std::string& name) {
    GError* error = nullptr;
    g_file_delete(file, job.cancellation(), &error);
    check_error(error);
    job.send({{"kind", "removed"}, {"name", name}});
}

void trash_entries(Operation& job, bool empty) {
    Object<GFile> root(g_file_new_for_uri("trash:///"), g_object_unref);
    GError* error = nullptr;
    Object<GFileEnumerator> entries(g_file_enumerate_children(root.get(), "standard::name,standard::size,trash::*",
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job.cancellation(), &error), g_object_unref);
    check_error(error);
    for (;;) {
        GFileInfo* info = nullptr;
        GFile* file = nullptr;
        if (!g_file_enumerator_iterate(entries.get(), &info, &file, job.cancellation(), &error)) check_error(error);
        if (!info) return;
        const std::string name = g_file_info_get_name(info);
        if (empty) {
            delete_item(job, file, name);
        } else {
            const auto* original = g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH);
            const auto* date = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_TRASH_DELETION_DATE);
            job.send({{"kind", "entry"}, {"name", name}, {"original", original ? original : ""},
                {"deleted", date ? date : ""}, {"size", g_file_info_get_size(info)}});
        }
    }
}

}

void enumerate(Operation& job, const std::string& path) {
    auto child = path;
    if (!child.ends_with('/')) child += '/';
    const auto prefix = child.size();
    children(job, AT_FDCWD, path, [&](int fd, const char* name) {
        struct stat info{};
        if (fstatat(fd, name, &info, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno == ENOENT) return;
            check(-1, name);
        }
        child.replace(prefix, std::string::npos, name);
        describe(job, child, name, info);
    });
}

void metadata(Operation& job, const std::string& path) {
    const Path target(path);
    describe(job, path, target.filename().c_str(), status(AT_FDCWD, target));
}

void usage(Operation& job, const std::string& path) {
    struct statvfs info{};
    check(statvfs(path.c_str(), &info), path);
    const auto bytes = [&](auto blocks) { return static_cast<std::int64_t>(info.f_frsize * blocks); };
    job.send({{"kind", "usage"}, {"total", bytes(info.f_blocks)}, {"free", bytes(info.f_bfree)},
        {"available", bytes(info.f_bavail)}, {"files", std::to_string(info.f_files)}, {"free_files", std::to_string(info.f_ffree)}});
}

void copy(Operation& job, const std::string& from, const std::string& to) {
    duplicate(job, AT_FDCWD, target(from), target(to), 0, false);
}

void move(Operation& job, const std::string& from, const std::string& to) {
    const auto source = target(from), destination = target(to);
    if (renameat2(AT_FDCWD, source.c_str(), AT_FDCWD, destination.c_str(), RENAME_NOREPLACE) == 0) return;
    if (errno != EXDEV) check(-1, from);
    duplicate(job, AT_FDCWD, source, destination, 0, true);
}

void remove(Operation& job, const std::string& path) {
    erase(job, AT_FDCWD, target(path), 0);
}

void permissions(Operation&, const std::string& path, unsigned mode) {
    check(fchmodat(AT_FDCWD, target(path).c_str(), mode, AT_SYMLINK_NOFOLLOW), path);
}

void trash(Operation& job, const std::string& path) {
    Object<GFile> file(g_file_new_for_path(target(path).c_str()), g_object_unref);
    GError* error = nullptr;
    g_file_trash(file.get(), job.cancellation(), &error);
    check_error(error);
}

void list_trash(Operation& job) { trash_entries(job, false); }
void empty_trash(Operation& job) { trash_entries(job, true); }

void remove_trash(Operation& job, const std::string& name) {
    const auto file = trash_item(name);
    delete_item(job, file.get(), name);
}

void restore(Operation& job, const std::string& name) {
    const auto file = trash_item(name);
    GError* error = nullptr;
    Object<GFileInfo> info(g_file_query_info(file.get(), G_FILE_ATTRIBUTE_TRASH_ORIG_PATH,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job.cancellation(), &error), g_object_unref);
    check_error(error);
    const char* path = g_file_info_get_attribute_byte_string(info.get(), G_FILE_ATTRIBUTE_TRASH_ORIG_PATH);
    if (!path || *path != '/') throw std::runtime_error("no original path for trash item");
    Object<GFile> original(g_file_new_for_path(path), g_object_unref);
    g_file_move(file.get(), original.get(), G_FILE_COPY_NOFOLLOW_SYMLINKS, job.cancellation(), nullptr, nullptr, &error);
    check_error(error);
}

}
