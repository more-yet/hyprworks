#pragma once

#include <gio/gio.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <poll.h>
#include <system_error>

namespace hyprworks {

class WorkerWait {
public:
    explicit WorkerWait(GCancellable* cancel) : cancel_(cancel), fd_(g_cancellable_get_fd(cancel)) {
        if (fd_ < 0) throw std::runtime_error("cannot acquire cancellation descriptor");
    }
    ~WorkerWait() { g_cancellable_release_fd(cancel_); }
    WorkerWait(const WorkerWait&) = delete;
    WorkerWait& operator=(const WorkerWait&) = delete;

    template<std::size_t N>
    bool wait(std::array<pollfd, N>& descriptors, int timeout = -1) const {
        std::array<pollfd, N + 1> fds;
        std::ranges::copy(descriptors, fds.begin());
        fds.back() = {fd_, POLLIN, 0};
        const int ready = poll(fds.data(), fds.size(), timeout);
        if (!ready || (ready < 0 && errno == EINTR)) return false;
        if (ready < 0) throw std::system_error(errno, std::generic_category(), "poll worker descriptors");
        if (fds.back().revents) throw std::runtime_error("operation cancelled");
        std::copy_n(fds.begin(), N, descriptors.begin());
        return true;
    }

private:
    GCancellable* cancel_;
    int fd_;
};

}
