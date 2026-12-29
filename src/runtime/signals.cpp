#include "invocation.hpp"
#include <cerrno>
#include <unistd.h>

namespace hyprworks::lua {

void Invocation::request_quit() noexcept {
    state_->requests.fetch_or(SignalSource::quit, std::memory_order_release);
    signal_event(state_->wake_fd);
}

void Invocation::request_reload() noexcept {
    state_->requests.fetch_or(SignalSource::reload, std::memory_order_release);
    signal_event(state_->wake_fd);
}

int read_signals(RuntimeContext& state) noexcept {
    if (!state.signals) return 0;
    for (unsigned i = 0; i < 16; ++i) {
        char wake[256];
        const auto bytes = ::read(state.signals->fd, wake, sizeof(wake));
        if (bytes < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return errno;
        }
        if (!bytes) return EPIPE;
    }
    auto pending = state.signals->pending.exchange(0, std::memory_order_relaxed);
    state.requests.fetch_or(pending, std::memory_order_release);
    return 0;
}

}
