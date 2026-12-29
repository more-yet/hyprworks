#pragma once

#include <cerrno>
#include <cstdint>
#include <unistd.h>

namespace hyprworks {

inline void signal_event(int fd) noexcept {
    const int saved = errno;
    const std::uint64_t one = 1;
    while (::write(fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    errno = saved;
}

inline void clear_event(int fd) noexcept {
    std::uint64_t value;
    while (::read(fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
}

}
