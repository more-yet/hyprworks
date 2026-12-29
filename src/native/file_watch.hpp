#pragma once

#include <cerrno>
#include <cstddef>
#include <string_view>
#include <system_error>
#include <sys/inotify.h>
#include <unistd.h>

namespace hyprworks::host {

inline constexpr auto directory_events = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_MODIFY |
    IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;

int watch_directory(int& fd, const char* path);

template<class Receive>
bool read_file_events(int fd, Receive receive, int queued = 0) {
    alignas(inotify_event) char buffer[16384];
    bool overflow = false;
    for (int count = 0; count < 4 || queued > 0; ++count) {
        const auto size = ::read(fd, buffer, sizeof(buffer));
        if (size < 0 && errno == EINTR) continue;
        if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (size < 0) throw std::system_error(errno, std::generic_category(), "read file watch");
        if (!size) break;
        queued -= static_cast<int>(size);
        for (std::size_t offset = 0; offset < static_cast<std::size_t>(size);) {
            const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
            const bool invalidated = event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT);
            if (event->mask & IN_Q_OVERFLOW) overflow = true;
            else if (event->len || invalidated)
                receive(event->wd, event->len ? std::string_view(event->name) : std::string_view{}, invalidated);
            offset += sizeof(inotify_event) + event->len;
        }
    }
    return overflow;
}

}
