#include <hyprworks/brightness.hpp>
#include "dbus.hpp"
#include <algorithm>
#include <charconv>
#include <systemd/sd-device.h>

namespace hyprworks::brightness {
namespace {

using dbus::Body;
using dbus::Value;
using namespace std::chrono_literals;
constexpr char name[] = "org.freedesktop.login1";
constexpr char path[] = "/org/freedesktop/login1";
constexpr char manager[] = "org.freedesktop.login1.Manager";
constexpr char session_interface[] = "org.freedesktop.login1.Session";
constexpr std::size_t operation_limit = 16, device_limit = 32;

template<class T> T require(std::expected<T, std::string> result) {
    if (!result) throw std::runtime_error(result.error());
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}
template<class F> auto attempt(F operation) -> std::expected<std::invoke_result_t<F>, std::string> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) { operation(); return {}; }
        else return operation();
    } catch (const std::exception& error) { return std::unexpected(error.what()); }
}
Value text(std::string value) { return {"s", std::move(value)}; }
const std::string& string(const Value& value) { return std::get<std::string>(value.data); }
void signature(const Body& values, std::string_view expected) {
    for (const auto& value : values) {
        if (!expected.starts_with(value.signature)) throw std::runtime_error("unexpected brightness reply signature");
        expected.remove_prefix(value.signature.size());
    }
    if (!expected.empty()) throw std::runtime_error("incomplete brightness reply");
}
bool transient(std::string_view error) {
    return error == "org.freedesktop.DBus.Error.NoReply" || error == "org.freedesktop.DBus.Error.Timeout" ||
        error == "org.freedesktop.DBus.Error.Failed" || error == "org.freedesktop.DBus.Error.LimitsExceeded";
}
bool uncertain(std::string_view error) {
    return error == "org.freedesktop.DBus.Error.NoReply" || error == "org.freedesktop.DBus.Error.Timeout" ||
        error == "org.freedesktop.DBus.Error.Disconnected";
}
std::uint32_t attribute(sd_device* device, const char* key) {
    const char* value;
    std::size_t length;
    dbus::check(sd_device_get_sysattr_value_with_size(device, key, &value, &length));
    while (length && (value[length - 1] == '\n' || value[length - 1] == '\0')) --length;
    std::uint32_t number;
    const auto parsed = std::from_chars(value, value + length, number);
    if (parsed.ec != std::errc{} || parsed.ptr != value + length) throw std::runtime_error("invalid brightness attribute");
    return number;
}

}

struct Connection::State {
    struct Action {
        std::uint64_t id, call, device;
        Clock::time_point deadline;
    };
    dbus::Connection bus;
    dbus::Status status;
    Options options;
    Snapshot data;
    std::shared_ptr<const Snapshot> published;
    std::vector<Action> actions;
    std::vector<ActionResult> results;
    sd_device_monitor* monitor = nullptr;
    std::uint64_t lookup = 0, read = 0, epoch = 0, read_epoch = 0, last_id = 0, generation = 0;
    unsigned retries = 0;
    std::optional<Clock::time_point> refresh_at;
    bool changed = false, devices_dirty = false;

    State() { actions.reserve(operation_limit); results.reserve(operation_limit); }
    ~State() { sd_device_monitor_unref(monitor); }
    std::uint64_t allocate_id() {
        if (last_id == UINT64_MAX) throw std::runtime_error("brightness identities exhausted");
        return ++last_id;
    }
    void lookup_owner() {
        lookup = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", {text(name)}, 5s}));
    }
    void finish(std::size_t i, ActionOutcome outcome, bool executed, std::string error = {}) {
        const auto& action = actions[i];
        (void)bus.cancel(action.call);
        results.push_back({action.id, outcome, executed, std::move(error)});
        actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(i));
    }
    void reset(std::string owner) {
        if (read) (void)bus.cancel(std::exchange(read, 0));
        if (lookup) (void)bus.cancel(std::exchange(lookup, 0));
        for (std::size_t i = actions.size(); i-- > 0;) finish(i, ActionOutcome::failed, true, "Brightness service owner changed");
        const auto revision = data.revision;
        data = {}; data.revision = revision; data.owner = std::move(owner);
        data.phase = data.owner.empty() ? Phase::unavailable : Phase::synchronizing;
        refresh_at.reset(); retries = 0; ++epoch;
        if (!data.owner.empty()) refresh_at = Clock::now();
        devices_dirty = changed = true;
    }
    void fail_read(std::string error, bool retry) {
        if (read) (void)bus.cancel(std::exchange(read, 0));
        refresh_at.reset(); data.phase = Phase::failed; data.error = std::move(error);
        if (retry && retries < 3) refresh_at = Clock::now() + std::chrono::seconds(1u << retries++);
        changed = true;
    }
    void retire_device(std::uint64_t id) {
        for (std::size_t i = actions.size(); i-- > 0;)
            if (actions[i].device == id) finish(i, ActionOutcome::failed, true, "Brightness device disappeared");
        std::erase_if(data.devices, [&](const auto& device) { return device.id == id; });
        changed = true;
    }
    void read_devices() {
        sd_device_enumerator* raw = nullptr;
        dbus::check(sd_device_enumerator_new(&raw));
        std::unique_ptr<sd_device_enumerator, decltype(&sd_device_enumerator_unref)> enumerator(raw, sd_device_enumerator_unref);
        dbus::check(sd_device_enumerator_add_match_subsystem(raw, "backlight", true));
        dbus::check(sd_device_enumerator_add_match_subsystem(raw, "leds", true));
        std::vector<Device> next;
        for (auto* device = sd_device_enumerator_get_device_first(raw); device; device = sd_device_enumerator_get_device_next(raw)) {
            const char *device_name, *subsystem, *device_path;
            dbus::check(sd_device_get_sysname(device, &device_name));
            dbus::check(sd_device_get_subsystem(device, &subsystem));
            if (std::string_view(subsystem) == "leds" && !std::string_view(device_name).ends_with(":kbd_backlight")) continue;
            if (next.size() == device_limit) throw std::runtime_error("brightness device limit reached (32)");
            dbus::check(sd_device_get_syspath(device, &device_path));
            Device item;
            item.path = device_path; item.name = device_name; item.subsystem = subsystem;
            try {
                item.maximum = attribute(device, "max_brightness");
                item.value = attribute(device, "brightness");
            } catch (const std::system_error& error) {
                if (error.code().value() == ENOENT || error.code().value() == ENODEV) continue;
                throw;
            }
            if (!item.maximum || item.value > item.maximum) throw std::runtime_error("invalid brightness range");
            const auto found = std::ranges::find(data.devices, item.path, &Device::path);
            item.id = found != data.devices.end() && found->name == item.name && found->subsystem == item.subsystem &&
                found->maximum == item.maximum ? found->id : allocate_id();
            next.push_back(std::move(item));
        }
        for (std::size_t i = data.devices.size(); i-- > 0;)
            if (std::ranges::find(next, data.devices[i].id, &Device::id) == next.end()) retire_device(data.devices[i].id);
        std::ranges::sort(next, {}, &Device::path);
        data.devices = std::move(next); devices_dirty = false; changed = true;
    }
    void event(const dbus::Event& event) {
        if (event.kind == dbus::EventKind::signal) {
            if (event.sender == "org.freedesktop.DBus" && event.interface == "org.freedesktop.DBus" && event.member == "NameOwnerChanged") {
                signature(event.arguments, "sss");
                if (string(event.arguments[0]) == name) reset(string(event.arguments[2]));
                return;
            }
            if (data.owner.empty() || event.sender != data.owner || event.interface != manager || event.path != path) return;
            if (event.member == "SessionRemoved") {
                signature(event.arguments, "so");
                const bool current = string(event.arguments[1]) == data.session_path;
                if (!current && !read) return;
                if (read) (void)bus.cancel(std::exchange(read, 0));
                ++epoch; refresh_at = Clock::now();
                if (!current) return;
                for (std::size_t i = actions.size(); i-- > 0;) finish(i, ActionOutcome::failed, true, "Brightness session disappeared");
                data.session_path.clear(); data.devices.clear(); data.phase = Phase::synchronizing;
                devices_dirty = changed = true;
            } else if (event.member == "SessionNew" && data.session_path.empty()) {
                ++epoch; retries = 0; refresh_at = Clock::now();
            }
            return;
        }
        if (event.kind != dbus::EventKind::reply) return;
        if (event.id == lookup) {
            lookup = 0;
            if (event.error.empty()) { signature(event.arguments, "s"); reset(string(event.arguments[0])); }
            else if (event.error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") reset({});
            else fail_read(event.error, transient(event.error_name));
            return;
        }
        if (event.id == read) {
            read = 0;
            if (epoch != read_epoch) {
                if (!refresh_at) refresh_at = Clock::now() + 25ms;
                return;
            }
            if (!event.error.empty()) {
                if (event.error_name == "org.freedesktop.login1.NoSuchSession" ||
                    event.error_name == "org.freedesktop.login1.NoSessionForPID") {
                    for (std::size_t i = actions.size(); i-- > 0;) finish(i, ActionOutcome::failed, true, "Brightness session disappeared");
                    data.session_path.clear(); data.phase = Phase::unavailable; data.error.clear(); changed = true;
                } else fail_read(event.error, transient(event.error_name));
                return;
            }
            signature(event.arguments, "o");
            if (data.session_path != string(event.arguments[0])) {
                for (std::size_t i = actions.size(); i-- > 0;) finish(i, ActionOutcome::failed, true, "Brightness session changed");
                data.devices.clear(); devices_dirty = true;
            }
            data.session_path = string(event.arguments[0]); data.phase = Phase::ready; data.error.clear();
            retries = 0; changed = true;
            return;
        }
        const auto found = std::ranges::find(actions, event.id, &Action::call);
        if (found == actions.end()) return;
        const auto i = static_cast<std::size_t>(found - actions.begin());
        if (!event.error.empty()) {
            const bool unknown = uncertain(event.error_name);
            finish(i, unknown ? ActionOutcome::failed : ActionOutcome::rejected, unknown, event.error);
            return;
        }
        signature(event.arguments, "");
        devices_dirty = true; finish(i, ActionOutcome::acknowledged, true);
    }
    void advance() {
        const auto now = Clock::now();
        if (!read && !lookup && refresh_at && now >= *refresh_at) {
            refresh_at.reset(); read_epoch = epoch;
            if (data.owner.empty()) lookup_owner();
            else read = require(bus.call({data.owner, path, manager, "GetSession", {text(options.session)}, 5s}));
        }
        for (std::size_t i = actions.size(); i-- > 0;)
            if (now >= actions[i].deadline) finish(i, ActionOutcome::failed, true, "Brightness operation timed out");
        if (devices_dirty) read_devices();
    }
    void publish() {
        if (!changed) return;
        if (!published || data != *published) {
            if (data.revision == UINT64_MAX) throw std::runtime_error("brightness revisions exhausted");
            ++data.revision; published = std::make_shared<const Snapshot>(data);
        }
        changed = false;
    }
};

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const dbus::Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> Connection::snapshot() const noexcept { return state_->published; }

std::vector<ActionResult> Connection::stop() noexcept {
    auto& state = *state_;
    for (std::size_t i = state.actions.size(); i-- > 0;) state.finish(i, ActionOutcome::cancelled, true);
    state.bus.stop(); state.status = {}; state.monitor = sd_device_monitor_unref(state.monitor);
    state.data = {}; state.published.reset();
    state.lookup = state.read = 0; state.refresh_at.reset(); state.retries = 0;
    state.devices_dirty = state.changed = false; ++state.generation; ++state.epoch;
    return std::exchange(state.results, {});
}

std::expected<void, std::string> Connection::start(const Options& options) {
    auto& state = *state_;
    if (!state.actions.empty() || !state.results.empty()) return std::unexpected("brightness operations await completion");
    stop();
    const auto started = attempt([&] {
        if (options.session.empty() || options.session.size() > 255 || options.session.contains('\0'))
            throw std::runtime_error("invalid brightness session selector");
        state.options = options; state.results.reserve(operation_limit);
        require(state.bus.start(true, options.address)); state.status = state.bus.status();
        require(state.bus.subscribe("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.login1'"));
        require(state.bus.subscribe("type='signal',sender='org.freedesktop.login1',interface='org.freedesktop.login1.Manager'"));
        state.lookup_owner();
        dbus::check(sd_device_monitor_new(&state.monitor));
        dbus::check(sd_device_monitor_filter_add_match_subsystem_devtype(state.monitor, "backlight", nullptr));
        dbus::check(sd_device_monitor_filter_add_match_subsystem_devtype(state.monitor, "leds", nullptr));
        dbus::check(sd_device_monitor_start(state.monitor, nullptr, nullptr));
        state.devices_dirty = state.changed = true;
    });
    if (!started) { stop(); state.status = {dbus::Phase::failed, started.error()}; }
    return started;
}

void Connection::refresh() {
    auto& state = *state_;
    if (state.status.phase != dbus::Phase::ready) return;
    state.retries = 0; ++state.epoch; state.refresh_at = Clock::now(); state.devices_dirty = true;
    if (!state.data.owner.empty()) { state.data.phase = Phase::synchronizing; state.data.error.clear(); state.changed = true; }
}

WaitSet Connection::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation; wait.bus = state.bus.prepare_wait();
    wait.fds[0] = wait.bus.fd; wait.deadline = wait.bus.deadline;
    if (state.monitor) wait.fds[1] = {sd_device_monitor_get_fd(state.monitor), POLLIN, 0};
    const auto due = [&](Clock::time_point at) { if (!wait.deadline || at < *wait.deadline) wait.deadline = at; };
    if (!state.read && !state.lookup && state.refresh_at) due(*state.refresh_at);
    for (const auto& action : state.actions) due(action.deadline);
    if (state.changed || state.devices_dirty || !state.results.empty()) due(Clock::time_point::min());
    return wait;
}

Update Connection::dispatch(const WaitSet& ready) {
    auto& state = *state_;
    if (ready.generation != state.generation || state.status.phase == dbus::Phase::stopped || state.status.phase == dbus::Phase::failed) return {};
    ++state.generation;
    const auto before = state.status;
    const auto revision = state.published ? state.published->revision : 0;
    try {
        auto wait = ready.bus; wait.fd.revents = ready.fds[0].revents;
        auto update = state.bus.dispatch(wait); state.status = state.bus.status();
        if (state.status.phase == dbus::Phase::failed) throw std::runtime_error(state.status.error);
        for (const auto& event : update.events) state.event(event);
        if (ready.fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) throw std::runtime_error("brightness monitor failed");
        if (ready.fds[1].revents & POLLIN) {
            for (unsigned count = 0; count < 64; ++count) {
                sd_device* raw = nullptr;
                const auto received = sd_device_monitor_receive(state.monitor, &raw);
                if (received == -EAGAIN) break;
                dbus::check(received);
                if (!raw) break;
                std::unique_ptr<sd_device, decltype(&sd_device_unref)> device(raw, sd_device_unref);
                sd_device_action_t action;
                dbus::check(sd_device_get_action(raw, &action));
                if (action == SD_DEVICE_REMOVE || action == SD_DEVICE_ADD) {
                    const char* device_path;
                    dbus::check(sd_device_get_syspath(raw, &device_path));
                    const auto found = std::ranges::find(state.data.devices, device_path, &Device::path);
                    if (found != state.data.devices.end()) state.retire_device(found->id);
                }
                state.devices_dirty = true;
            }
        }
        if (state.status.phase == dbus::Phase::ready) state.advance();
        state.publish();
    } catch (const std::exception& error) {
        const auto completed = state.results.size();
        auto results = stop();
        for (std::size_t i = completed; i < results.size(); ++i) {
            results[i].outcome = ActionOutcome::failed; results[i].error = error.what();
        }
        state.results = std::move(results); state.status = {dbus::Phase::failed, error.what()};
    }
    auto results = std::exchange(state.results, {});
    state.results.reserve(operation_limit);
    return {before != state.status, revision != (state.published ? state.published->revision : 0), std::move(results)};
}

std::expected<std::uint64_t, std::string> Connection::set_brightness(std::uint64_t id, std::uint32_t value) {
    return attempt([&] {
        auto& state = *state_;
        if (state.data.phase != Phase::ready || state.devices_dirty) throw std::runtime_error("brightness is not ready");
        const auto found = std::ranges::find(state.data.devices, id, &Device::id);
        if (found == state.data.devices.end()) throw std::runtime_error("brightness identity is stale");
        if (value > found->maximum) throw std::runtime_error("brightness exceeds device maximum");
        if (state.actions.size() + state.results.size() >= operation_limit) throw std::runtime_error("brightness action limit reached");
        const auto action = state.allocate_id();
        const auto call = require(state.bus.call({state.data.owner, state.data.session_path, session_interface, "SetBrightness",
            {text(found->subsystem), text(found->name), {"u", static_cast<std::uint64_t>(value)}}, 30s, true}));
        state.actions.push_back({action, call, id, Clock::now() + 30s});
        return action;
    });
}
std::expected<void, std::string> Connection::cancel(std::uint64_t id) {
    return attempt([&] {
        const auto found = std::ranges::find(state_->actions, id, &State::Action::id);
        if (found == state_->actions.end()) throw std::runtime_error("brightness action is stale");
        state_->finish(static_cast<std::size_t>(found - state_->actions.begin()), ActionOutcome::cancelled, true);
    });
}

}
