#include "../lua/services.hpp"
#include "../gui/gui.hpp"
#include "../gui/session_lock.hpp"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace hyprworks::lua {

namespace {
template<class Visit>
void active_connections(InvocationState& state, Visit visit) {
    for (auto& b : state.workspaces) if (b) visit(*b, b->connection);
    for (auto& b : state.buses) if (b) visit(*b, b->connection);
    if (auto& b = state.power; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.connectivity; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.keyring; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.logind; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.power_profiles; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.storage; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.brightness; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.audio; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.media; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.notifications; b && !b->closed) visit(*b, b->server);
    if (auto& b = state.tray; b && !b->closed) visit(*b, b->connection);
    for (auto& b : state.menus) if (b) visit(*b, b->connection);
    if (auto& b = state.shortcuts; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.desktop; b && !b->closed) visit(*b, b->connection);
    if (auto& b = state.polkit; b && !b->closed) visit(*b, b->agent);
    if (auto& b = state.pinentry; b && !b->closed) visit(*b, b->connection);
}

template<class Prepared>
auto descriptors(Prepared& wait) {
    if constexpr (requires { wait.fd; }) return std::span(&wait.fd, 1);
    else return std::span(wait.fds);
}

template<class Binding, class Push>
int deliver_events(lua_State* lua, Binding& binding, Push push_event) {
    const auto generation = binding.generation;
    if (std::exchange(binding.status_pending, false) &&
        dispatch_callback(lua, binding, binding.on_status, generation, [](lua_State*) { return 0; }) < 0) return -1;
    while (binding.on_event >= 0 && !binding.events.empty()) {
        const auto event = binding.events.front();
        const int status = dispatch_callback(lua, binding, binding.on_event, generation, [&](lua_State* lua) {
            push_event(lua, event); return 1;
        }, [&] {
            binding.events.pop_front(); return true;
        });
        if (status <= 0) return status;
    }
    return 0;
}

int dispatch_callbacks(InvocationState& state) {
    auto* lua = state.lua;
    if (state.settings && state.settings->dispatch(lua, state.wait) < 0) return -1;
    if (dispatch_workspaces(lua, state) < 0) return -1;
    for (auto bus : std::span(state.buses))
        if (bus && deliver_events(lua, *bus, push_bus_event) < 0) return -1;
    if (state.power && deliver_observer(lua, *state.power) < 0) return -1;
    if (state.connectivity && dispatch_connectivity(lua, *state.connectivity) < 0) return -1;
    if (state.keyring && dispatch_keyring(lua, *state.keyring) < 0) return -1;
    if (state.logind && deliver_results(lua, *state.logind, push_action_result) < 0) return -1;
    if (state.power_profiles && deliver_results(lua, *state.power_profiles, push_action_result) < 0) return -1;
    if (state.storage && deliver_results(lua, *state.storage, push_storage_result) < 0) return -1;
    if (state.brightness && deliver_results(lua, *state.brightness, push_action_result) < 0) return -1;
    if (state.audio && deliver_action(lua, *state.audio) < 0) return -1;
    if (state.media && deliver_action(lua, *state.media) < 0) return -1;
    if (state.notifications && deliver_events(lua, *state.notifications, push_notification_event) < 0) return -1;
    if (state.tray && deliver_action(lua, *state.tray) < 0) return -1;
    for (auto menu : std::span(state.menus))
        if (menu && dispatch_menu(lua, *menu) < 0) return -1;
    if (state.shortcuts && deliver_events(lua, *state.shortcuts, push_shortcut_event) < 0) return -1;
    if (dispatch_mime(lua, state) < 0) return -1;
    if (dispatch_operations(state) < 0) return -1;
    if (state.desktop && deliver_action(lua, *state.desktop) < 0) return -1;
    if (state.polkit && dispatch_polkit(lua, *state.polkit) < 0) return -1;
    if (state.pinentry && deliver_observer(lua, *state.pinentry) < 0) return -1;
    if (dispatch_utilities(lua, state) < 0) return -1;
    if (state.gui && !state.requests.load(std::memory_order_relaxed)) return dispatch_gui(*state.gui);
    return 0;
}

}

bool reload_blocked(const InvocationState& state) {
    return (state.gui && state.gui->session_lock && state.gui->session_lock->active()) ||
        (state.pinentry && state.pinentry->connection.status().phase == pinentry::Phase::ready);
}

bool InvocationState::stopping() noexcept {
    if (closing) return true;
    const auto pending = requests.load(std::memory_order_acquire);
    if ((pending & SignalSource::reload) && reload_blocked(*this))
        return requests.fetch_and(~SignalSource::reload, std::memory_order_acq_rel) & SignalSource::quit;
    return pending != 0;
}

bool Invocation::running() const noexcept {
    return state_->lua && !state_->stopping();
}

void Invocation::close() noexcept {
    auto& state = *state_;
    if (state.closing) return;
    state.closing = true;
    wake(state);
    state.reload.reset();
    if (state.clock_fd >= 0) ::close(std::exchange(state.clock_fd, -1));
    state.timezone_watch.stop();
    state.clock_pending = false;
    active_connections(state, [](auto& binding, auto& connection) { binding.closed = true; connection.stop(); });
    if (state.keyring) state.keyring->result.reset();
    for (auto& timer : state.timers) if (timer) timer->timer.stop();
    for (auto& process : state.processes) if (process) {
        try { (void)process->child->cancel(); } catch (...) {}
    }
    for (auto& watch : state.watches) if (watch) watch->watch.stop();
    for (auto& binding : state.mime_jobs) if (binding) close_mime(state.lua, *binding);
    for (auto& binding : state.operations) if (binding) binding->close(state.lua);
    if (state.gui) begin_gui_shutdown(*state.gui);
    for (;;) {
        bool drained = !state.gui || advance_gui_shutdown(*state.gui);
        for (auto& binding : state.operations) if (binding) {
            if (binding->job.join_if_finished()) binding.reset();
            else drained = false;
        }
        for (auto& binding : state.mime_jobs) if (binding) drained &= binding->job.done();
        std::array<pollfd, 1 + 4 * ProcessBinding::limit> fds{};
        std::size_t count = 1;
        fds[0] = {state.wake_fd, POLLIN, 0};
        for (auto& binding : state.processes) if (binding && binding->child->running()) {
            drained = false;
            binding->wait = binding->child->prepare_wait();
            binding->offset = count;
            for (const auto& fd : binding->wait.fds) fds[count++] = fd;
        }
        if (drained) break;
        if (poll(fds.data(), count, -1) < 0) {
            if (errno == EINTR) continue;
            state.exit_code = 1;
            break;
        }
        if (fds[0].revents) {
            std::uint64_t value;
            while (read(state.wake_fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
        }
        for (auto& binding : state.processes) if (binding && binding->child->running()) {
            for (std::size_t i = 0; i < binding->wait.fds.size(); ++i)
                binding->wait.fds[i].revents = fds[binding->offset + i].revents;
            try { (void)binding->child->dispatch(binding->wait); } catch (...) {}
        }
    }
    for (auto& binding : state.mime_jobs) binding.reset();
    for (auto& binding : state.operations) binding.reset();
    if (state.gui) close_gui(*state.gui);
    if (state.lua)
        lua_close(std::exchange(state.lua, nullptr));
    state.gui.reset();
    state.workspaces.clear();
    state.polkit.reset();
    state.buses.clear();
    state.timers.clear(); state.processes.clear(); state.watches.clear();
    state.desktop.reset();
    state.settings.reset();
    state.shortcuts.reset();
    state.tray.reset(); state.menus.clear();
    state.notifications.reset();
    state.media.reset();
    state.audio.reset();
    state.power.reset();
    state.connectivity.reset();
    state.keyring.reset();
    state.logind.reset();
    state.power_profiles.reset();
    state.storage.reset();
    state.brightness.reset();
    state.pinentry.reset();
}

std::expected<void, std::string> Invocation::run() {
    try {
        while (running()) {
            prepare_wait();
            auto& wait = state_->wait;
            timespec timeout{};
            if (wait.deadline) {
                const auto now = std::chrono::steady_clock::now();
                const auto remaining = *wait.deadline <= now ? std::chrono::steady_clock::duration::zero() : *wait.deadline - now;
                const auto ns = std::chrono::ceil<std::chrono::nanoseconds>(remaining);
                const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(ns);
                timeout = {seconds.count(), (ns - seconds).count()};
            }
            if (ppoll(wait.fds.data(), wait.fds.size(), wait.deadline ? &timeout : nullptr, nullptr) < 0) {
                if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "ppoll");
                for (auto& fd : wait.fds) fd.revents = 0;
            }
            dispatch();
        }
        close();
        return {};
    } catch (const std::exception& error) {
        close();
        return std::unexpected(error.what());
    }
}

void Invocation::prepare_wait() {
    auto& state = *state_;
    auto& wait = state.wait;
    wait.fds.clear(); wait.deadline.reset();
    wait.fds.push_back({state.wake_fd, POLLIN, 0});
    if (state.signals) wait.fds.push_back({state.signals->fd, POLLIN, 0});
    if (state.settings) state.settings->prepare(wait);
    const auto append_wait = [&](auto& binding, auto& connection) {
        if constexpr (std::is_same_v<std::decay_t<decltype(binding)>, NotificationBinding>)
            binding.wait = connection.prepare_wait(binding.events.size());
        else
            binding.wait = connection.prepare_wait();
        binding.offset = wait.fds.size();
        for (const auto& fd : descriptors(binding.wait)) if (fd.fd >= 0) wait.append(fd);
        wait.include_deadline(binding.wait.deadline);
    };
    active_connections(state, [&](auto& binding, auto& connection) {
        append_wait(binding, connection);
        if (binding.pending()) wait.include_deadline(WaitSet::Clock::time_point::min());
    });
    for (const auto& timer : state.timers) if (timer) {
        wait.include_deadline(timer->timer.deadline());
        if (timer->pending) wait.include_deadline(WaitSet::Clock::time_point::min());
    }
    for (const auto& process : state.processes) if (process) {
        if (process->child->running()) append_wait(*process, *process->child);
        if (process->exit_pending || process->drain_pending || process->output_pending()) wait.include_deadline(WaitSet::Clock::time_point::min());
    }
    for (const auto& watch : state.watches) if (watch) {
        if (watch->watch.running()) watch->offset = wait.append(watch->watch.prepare_wait());
        if (watch->pending.changed) wait.include_deadline(WaitSet::Clock::time_point::min());
    }
    if (state.clock_fd >= 0) state.clock_offset = wait.append({state.clock_fd, POLLIN, 0});
    if (state.timezone_watch.running()) state.timezone_offset = wait.append(state.timezone_watch.prepare_wait());
    if (state.clock_pending) wait.include_deadline(WaitSet::Clock::time_point::min());
    if (auto& reload = state.reload) {
        if (reload->watch.running()) reload->offset = wait.append(reload->watch.prepare_wait());
        wait.include_deadline(reload->deadline);
    }
    for (const auto& binding : state.operations)
        if (binding && binding->job.ready_or_arm()) wait.include_deadline(WaitSet::Clock::time_point::min());
    for (const auto& binding : state.mime_jobs)
        if (binding && binding->job.done()) wait.include_deadline(WaitSet::Clock::time_point::min());
    if (state.gui) prepare_gui(*state.gui, wait);
}

void Invocation::dispatch() {
    auto& state = *state_;
    const auto& ready = state.wait;
    if (state.gui) read_gui(*state.gui, ready);
    if (ready.fds[0].revents) {
        std::uint64_t wake;
        while (::read(state.wake_fd, &wake, sizeof(wake)) < 0 && errno == EINTR) {}
    }
    if (state.signals && ready.fds[1].revents) {
        if (const int error = read_signals(state))
            throw std::system_error(error, std::generic_category(), "read runtime signals");
    }
    if (!running()) return;
    const auto now = WaitSet::Clock::now();
    const auto consume_wait = [&](auto& binding) {
        auto offset = binding.offset;
        bool due = binding.wait.deadline && *binding.wait.deadline <= now;
        for (auto& fd : descriptors(binding.wait)) if (fd.fd >= 0) {
            assert(offset < ready.fds.size() && ready.fds[offset].fd == fd.fd);
            fd.revents = ready.fds[offset++].revents;
            due |= fd.revents != 0;
        }
        return due;
    };
    active_connections(state, [&](auto& binding, auto& connection) {
        const bool due = consume_wait(binding);
        using Binding = std::decay_t<decltype(binding)>;
        if (!due && !std::is_same_v<Binding, ShortcutBinding>) return;
        if constexpr (std::is_same_v<Binding, PolkitBinding> || std::is_same_v<Binding, ShortcutBinding>)
            binding.retain(connection.dispatch(binding.wait, binding.events.size()));
        else if constexpr (std::is_same_v<Binding, MenuBinding>)
            binding.retain(connection.dispatch(binding.wait, binding.activations.size()));
        else
            binding.retain(connection.dispatch(binding.wait));
    });
    for (auto& timer : state.timers) if (timer) timer->pending += timer->timer.dispatch(now);
    for (auto& process : state.processes)
        if (process && process->child->running() && !process->output_pending() && consume_wait(*process)) {
            const auto queued = process->child->queued();
            process->exit_pending |= process->child->dispatch(process->wait, process->on_output >= 0 ? &process->chunks : nullptr);
            process->drain_pending |= queued && !process->child->queued();
        }
    for (auto& watch : state.watches) {
        if (watch && watch->watch.running() && ready.fds[watch->offset].revents) {
            const auto update = watch->watch.dispatch();
            watch->pending.changed |= update.changed; watch->pending.overflow |= update.overflow; watch->pending.invalidated |= update.invalidated;
        }
    }
    if (state.clock_fd >= 0 && ready.fds[state.clock_offset].revents) read_clock_change(state);
    if (state.timezone_watch.running() && ready.fds[state.timezone_offset].revents) {
        const auto update = state.timezone_watch.dispatch();
        state.clock_pending |= update.changed;
        if (update.invalidated) {
            const auto watched = state.timezone_watch.start("/etc/localtime");
            if (!watched) throw std::runtime_error(watched.error());
        }
    }
    if (auto& reload = state.reload) {
        if (reload->watch.running() && ready.fds[reload->offset].revents) {
            const auto update = reload->watch.dispatch();
            reload->rearm |= update.invalidated || update.overflow;
            if (update.changed) reload->deadline = now + std::chrono::milliseconds(50);
        }
        if (reload->deadline && now >= *reload->deadline) {
            reload->deadline.reset();
            if (auto checked = reload->preflight(); !checked) {
                std::fprintf(stderr, "hyprworks: skipping reload: %s\n", checked.error().c_str());
            } else {
                request_reload();
                return;
            }
        }
    }

    if (dispatch_callbacks(state) < 0 && lua_touserdata(state.lua, -1) != &interrupted)
        throw std::runtime_error(error_message(state.lua));
}

}
