#include <hyprworks/session.hpp>
#include "dbus.hpp"
#include <algorithm>
#include <charconv>
#include <systemd/sd-device.h>

namespace hyprworks::session {
namespace {

using dbus::Body;
using dbus::Value;
using namespace std::chrono_literals;
constexpr char login_name[] = "org.freedesktop.login1";
constexpr char login_path[] = "/org/freedesktop/login1";
constexpr char manager[] = "org.freedesktop.login1.Manager";
constexpr char session_interface[] = "org.freedesktop.login1.Session";
constexpr char power_name[] = "org.freedesktop.UPower.PowerProfiles";
constexpr char power_path[] = "/org/freedesktop/UPower/PowerProfiles";
constexpr char properties[] = "org.freedesktop.DBus.Properties";
constexpr std::array methods{"Suspend", "Hibernate", "HybridSleep", "SuspendThenHibernate", "Reboot", "PowerOff"};
constexpr std::array names{login_name, power_name};
constexpr std::size_t operation_limit = 16, session_limit = 64, brightness_limit = 32;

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
Value text(std::string value, const char* type = "s") { return {type, std::move(value)}; }
const Body& items(const Value& value) { return std::get<Body>(value.data); }
const std::string& string(const Value& value) { return std::get<std::string>(value.data); }
void signature(const Body& values, std::string_view expected) {
    for (const auto& value : values) {
        if (!expected.starts_with(value.signature)) throw std::runtime_error("unexpected session reply signature");
        expected.remove_prefix(value.signature.size());
    }
    if (!expected.empty()) throw std::runtime_error("incomplete session reply");
}
void bounded_text(std::string_view value, std::size_t limit = 4096) {
    if (value.size() > limit || value.contains('\0')) throw std::runtime_error("invalid session text");
}
const Value* field(const Value& fields, std::string_view key, std::string_view type) {
    for (const auto& entry : items(fields)) {
        const auto& pair = items(entry);
        if (string(pair[0]) != key) continue;
        const auto& value = items(pair[1]).front();
        if (value.signature != type) throw std::runtime_error("invalid session property: " + std::string(key));
        return &value;
    }
    return nullptr;
}
std::string text_field(const Value& fields, std::string_view key) {
    const auto* value = field(fields, key, "s");
    if (!value) return {};
    bounded_text(string(*value));
    return string(*value);
}
bool boolean(const Value& fields, std::string_view key) {
    const auto* value = field(fields, key, "b");
    return value && std::get<bool>(value->data);
}
bool transient(std::string_view error) {
    return error == "org.freedesktop.DBus.Error.NoReply" || error == "org.freedesktop.DBus.Error.Timeout" ||
        error == "org.freedesktop.DBus.Error.Failed" || error == "org.freedesktop.DBus.Error.LimitsExceeded";
}
bool uncertain(std::string_view error) {
    return error == "org.freedesktop.DBus.Error.NoReply" || error == "org.freedesktop.DBus.Error.Timeout" ||
        error == "org.freedesktop.DBus.Error.Disconnected";
}
std::uint32_t attribute(sd_device* device, const char* name) {
    const char* value;
    std::size_t length;
    dbus::check(sd_device_get_sysattr_value_with_size(device, name, &value, &length));
    while (length && (value[length - 1] == '\n' || value[length - 1] == '\0')) --length;
    std::uint32_t number;
    const auto parsed = std::from_chars(value, value + length, number);
    if (parsed.ec != std::errc{} || parsed.ptr != value + length) throw std::runtime_error("invalid brightness attribute");
    return number;
}
}

struct Connection::State {
    struct Peer {
        std::uint64_t lookup = 0, read = 0, epoch = 0, read_epoch = 0;
        unsigned retries = 0;
        std::optional<Clock::time_point> refresh_at, deadline;
    };
    enum class Step { manager, current, list, session, capability };
    enum class Kind { plain, brightness, inhibitor, switch_lock, switch_wait, switch_activate };
    struct Action {
        std::uint64_t id = 0, call = 0, object = 0, source = 0;
        unsigned peer = 0;
        Kind kind = Kind::plain;
        Clock::time_point deadline{};
        Inhibitor inhibitor{};
    };
    struct Lease { Inhibitor info; dbus::FileDescriptor fd; };
    dbus::Connection bus;
    dbus::Status status;
    Options options;
    std::array<Peer, 2> peers;
    Snapshot data;
    std::shared_ptr<const Snapshot> published;
    Login pending;
    Step step = Step::manager;
    std::size_t index = 0;
    std::string current_path;
    std::vector<Action> actions;
    std::vector<ActionResult> results;
    std::vector<Lease> leases;
    sd_device_monitor* monitor = nullptr;
    std::uint64_t next_id = 0, generation = 0;
    bool changed = false, brightness_dirty = false;

    State() { actions.reserve(operation_limit); results.reserve(operation_limit); leases.reserve(operation_limit); }
    ~State() { sd_device_monitor_unref(monitor); }
    Service& service(unsigned peer) { return peer == 0 ? static_cast<Service&>(data.login) : data.power; }
    std::uint64_t identity() {
        if (next_id == UINT64_MAX) throw std::runtime_error("session identities exhausted");
        return ++next_id;
    }
    std::uint64_t call(unsigned peer, std::string path, std::string interface, std::string member,
        Body arguments = {}, std::chrono::milliseconds timeout = 5s, bool interactive = false) {
        return require(bus.call({service(peer).owner, std::move(path), std::move(interface), std::move(member),
            std::move(arguments), timeout, interactive}));
    }
    void lookup(unsigned peer) {
        peers[peer].lookup = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", {text(names[peer])}, 5s}));
    }
    void invalidate(unsigned peer) {
        auto& state = peers[peer];
        ++state.epoch;
        if (!service(peer).owner.empty() && service(peer).phase != Phase::failed && !state.refresh_at)
            state.refresh_at = Clock::now() + 25ms;
    }
    void discard_read(unsigned peer) {
        auto& state = peers[peer];
        if (state.read) (void)bus.cancel(std::exchange(state.read, 0));
        state.deadline.reset();
        if (peer == 0) pending = {};
    }
    void finish(std::size_t i, ActionOutcome outcome, bool executed, std::string error = {}) {
        const auto& action = actions[i];
        if (action.call) (void)bus.cancel(action.call);
        results.push_back({action.id, outcome, executed, std::move(error)});
        actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(i));
    }
    void reset(unsigned peer, std::string owner) {
        discard_read(peer);
        if (peers[peer].lookup) (void)bus.cancel(peers[peer].lookup);
        for (std::size_t i = actions.size(); i-- > 0;)
            if (actions[i].peer == peer) finish(i, ActionOutcome::failed, true, "Session service changed");
        peers[peer] = {};
        if (peer == 0) { data.login = {}; leases.clear(); }
        else data.power = {};
        service(peer) = {owner.empty() ? Phase::unavailable : Phase::synchronizing, std::move(owner), {}};
        if (!service(peer).owner.empty()) peers[peer].refresh_at = Clock::now();
        changed = true;
    }
    void fail_read(unsigned peer, std::string error, bool retry) {
        discard_read(peer);
        auto& state = peers[peer];
        state.refresh_at.reset();
        service(peer).phase = Phase::failed; service(peer).error = std::move(error);
        if (retry && state.retries < 3) state.refresh_at = Clock::now() + std::chrono::seconds(1u << state.retries++);
        changed = true;
    }
    const Session& session(std::uint64_t id) const {
        const auto found = std::ranges::find(data.login.sessions, id, &Session::id);
        if (found == data.login.sessions.end()) throw std::runtime_error("session identity is stale");
        return *found;
    }
    std::uint64_t submit(Action action, std::string path, std::string interface, std::string member, Body arguments = {}) {
        if (service(action.peer).phase != Phase::ready) throw std::runtime_error("session service is not ready");
        if (actions.size() + results.size() == operation_limit) throw std::runtime_error("session action limit reached");
        if (action.kind == Kind::switch_lock && std::ranges::any_of(actions, [](const auto& old) {
            return old.kind == Kind::switch_lock || old.kind == Kind::switch_wait || old.kind == Kind::switch_activate;
        })) throw std::runtime_error("session switch is already active");
        action.id = identity(); action.deadline = Clock::now() + 30s;
        action.call = call(action.peer, std::move(path), std::move(interface), std::move(member), std::move(arguments), 30s, true);
        const auto id = action.id;
        actions.push_back(std::move(action));
        return id;
    }
    void retire_session(const std::string& path) {
        const auto found = std::ranges::find(data.login.sessions, path, &Session::path);
        if (found == data.login.sessions.end()) return;
        const auto id = found->id;
        data.login.sessions.erase(found);
        if (data.login.current == id) data.login.current = 0;
        changed = true;
        for (std::size_t i = actions.size(); i-- > 0;)
            if (actions[i].peer == 0 && (actions[i].object == id || actions[i].source == id))
                finish(i, ActionOutcome::failed, true, "Session disappeared");
    }
    void read_next();
    void read_reply(const dbus::Event& event);
    void read_brightness();
    void reconcile_switches();
    void event(const dbus::Event& event);
    void advance();
    void publish() {
        if (!changed) return;
        data.inhibitors.clear();
        for (const auto& lease : leases) data.inhibitors.push_back(lease.info);
        if (!published || data != *published) {
            if (data.revision == UINT64_MAX) throw std::runtime_error("session revisions exhausted");
            ++data.revision; published = std::make_shared<const Snapshot>(data);
        }
        changed = false;
    }
};

void Connection::State::read_next() {
    auto& peer = peers[0];
    switch (step) {
    case Step::manager:
        peer.read = call(0, login_path, properties, "GetAll", {text(manager)});
        break;
    case Step::current:
        peer.read = call(0, login_path, manager, "GetSession", {text(options.session)});
        break;
    case Step::list:
        peer.read = call(0, login_path, manager, "ListSessions");
        break;
    case Step::session:
        if (index < pending.sessions.size()) {
            peer.read = call(0, pending.sessions[index].path, properties, "GetAll", {text(session_interface)});
            break;
        }
        step = Step::capability; index = 0;
        [[fallthrough]];
    case Step::capability:
        if (index < methods.size()) {
            peer.read = call(0, login_path, manager, "Can" + std::string(methods[index]));
            break;
        }
        for (std::size_t i = data.login.sessions.size(); i-- > 0;)
            if (std::ranges::find(pending.sessions, data.login.sessions[i].path, &Session::path) == pending.sessions.end())
                retire_session(data.login.sessions[i].path);
        for (const auto& item : pending.sessions) if (item.path == current_path) pending.current = item.id;
        static_cast<Service&>(pending) = {Phase::ready, data.login.owner, {}};
        pending.last_sleep = data.login.last_sleep; pending.last_resume = data.login.last_resume;
        data.login = std::move(pending);
        peer.deadline.reset(); peer.retries = 0; changed = true;
        reconcile_switches();
        break;
    }
}

void Connection::State::read_reply(const dbus::Event& event) {
    const auto& arguments = event.arguments;
    switch (step) {
    case Step::manager: {
        signature(arguments, "a{sv}");
        const auto& props = arguments[0];
        pending.preparing_sleep = boolean(props, "PreparingForSleep");
        pending.preparing_shutdown = boolean(props, "PreparingForShutdown");
        pending.lid_closed = boolean(props, "LidClosed");
        pending.external_power = boolean(props, "OnExternalPower");
        if (const auto* value = field(props, "InhibitDelayMaxUSec", "t"))
            pending.inhibit_delay_us = std::get<std::uint64_t>(value->data);
        step = Step::current;
        break;
    }
    case Step::current:
        signature(arguments, "o"); current_path = string(arguments[0]); step = Step::list;
        break;
    case Step::list:
        signature(arguments, "a(susso)");
        if (items(arguments[0]).size() > session_limit) throw std::runtime_error("session limit reached (64)");
        for (const auto& entry : items(arguments[0])) {
            const auto& row = items(entry);
            Session item;
            item.name = string(row[0]); item.uid = static_cast<std::uint32_t>(std::get<std::uint64_t>(row[1].data));
            item.user = string(row[2]); item.seat = string(row[3]); item.path = string(row[4]);
            for (const auto* value : {&item.name, &item.user, &item.seat, &item.path}) bounded_text(*value);
            if (std::ranges::find(pending.sessions, item.path, &Session::path) != pending.sessions.end()) continue;
            const auto found = std::ranges::find(data.login.sessions, item.path, &Session::path);
            item.id = found == data.login.sessions.end() ? identity() : found->id;
            pending.sessions.push_back(std::move(item));
        }
        std::ranges::sort(pending.sessions, {}, &Session::path);
        step = Step::session; index = 0;
        break;
    case Step::session: {
        signature(arguments, "a{sv}");
        const auto& props = arguments[0];
        auto& item = pending.sessions[index++];
        item.type = text_field(props, "Type"); item.state = text_field(props, "State");
        item.session_class = text_field(props, "Class"); item.active = boolean(props, "Active");
        item.locked = boolean(props, "LockedHint"); item.idle = boolean(props, "IdleHint"); item.remote = boolean(props, "Remote");
        break;
    }
    case Step::capability:
        signature(arguments, "s");
        bounded_text(string(arguments[0]), 32);
        pending.capabilities[index++] = string(arguments[0]);
        break;
    }
    read_next();
}

void Connection::State::reconcile_switches() {
    for (std::size_t i = actions.size(); i-- > 0;) {
        auto& action = actions[i];
        if (action.kind != Kind::switch_wait) continue;
        const auto& source = session(action.source);
        const auto& target = session(action.object);
        if (!source.locked) continue;
        if (source.id != data.login.current || source.seat.empty() || source.seat != target.seat ||
            source.uid == target.uid || (target.type != "wayland" && target.type != "x11")) {
            finish(i, ActionOutcome::failed, true, "Session switch target changed");
            continue;
        }
        action.kind = Kind::switch_activate;
        action.call = call(0, login_path, manager, "ActivateSessionOnSeat", {text(target.name), text(target.seat)}, 5s);
    }
}

void Connection::State::read_brightness() {
    sd_device_enumerator* raw = nullptr;
    dbus::check(sd_device_enumerator_new(&raw));
    std::unique_ptr<sd_device_enumerator, decltype(&sd_device_enumerator_unref)> enumerator(raw, sd_device_enumerator_unref);
    dbus::check(sd_device_enumerator_add_match_subsystem(raw, "backlight", true));
    dbus::check(sd_device_enumerator_add_match_subsystem(raw, "leds", true));
    std::vector<Brightness> next;
    for (auto* device = sd_device_enumerator_get_device_first(raw); device; device = sd_device_enumerator_get_device_next(raw)) {
        const char *name, *subsystem, *path;
        dbus::check(sd_device_get_sysname(device, &name));
        dbus::check(sd_device_get_subsystem(device, &subsystem));
        if (std::string_view(subsystem) == "leds" && !std::string_view(name).ends_with(":kbd_backlight")) continue;
        if (next.size() == brightness_limit) throw std::runtime_error("brightness device limit reached (32)");
        dbus::check(sd_device_get_syspath(device, &path));
        Brightness item;
        item.path = path; item.name = name; item.subsystem = subsystem;
        try {
            item.maximum = attribute(device, "max_brightness");
            item.value = attribute(device, "brightness");
        } catch (const std::system_error& error) {
            if (error.code().value() == ENOENT || error.code().value() == ENODEV) continue;
            throw;
        }
        if (!item.maximum || item.value > item.maximum) throw std::runtime_error("invalid brightness range");
        const auto found = std::ranges::find(data.brightness, item.path, &Brightness::path);
        item.id = found == data.brightness.end() ? identity() : found->id;
        next.push_back(std::move(item));
    }
    std::ranges::sort(next, {}, &Brightness::path);
    data.brightness = std::move(next); brightness_dirty = false; changed = true;
}

void Connection::State::event(const dbus::Event& event) {
    if (event.kind == dbus::EventKind::signal) {
        if (event.sender == "org.freedesktop.DBus" && event.interface == "org.freedesktop.DBus" && event.member == "NameOwnerChanged") {
            signature(event.arguments, "sss");
            for (unsigned peer = 0; peer < peers.size(); ++peer)
                if (string(event.arguments[0]) == names[peer]) reset(peer, string(event.arguments[2]));
            return;
        }
        for (unsigned peer = 0; peer < peers.size(); ++peer) {
            if (service(peer).owner.empty() || event.sender != service(peer).owner) continue;
            if (peer == 0 && event.interface == manager) {
                if (event.member == "SessionRemoved") {
                    signature(event.arguments, "so"); retire_session(string(event.arguments[1]));
                } else if (event.member == "PrepareForSleep" || event.member == "PrepareForShutdown") {
                    signature(event.arguments, "b");
                    (event.member == "PrepareForSleep" ? data.login.preparing_sleep : data.login.preparing_shutdown) =
                        std::get<bool>(event.arguments[0].data);
                    if (event.member == "PrepareForSleep")
                        (data.login.preparing_sleep ? data.login.last_sleep : data.login.last_resume) = identity();
                    changed = true;
                }
            }
            invalidate(peer);
        }
        return;
    }
    if (event.kind != dbus::EventKind::reply) return;
    for (unsigned peer = 0; peer < peers.size(); ++peer) {
        auto& state = peers[peer];
        if (event.id == state.lookup) {
            state.lookup = 0;
            if (event.error.empty()) { signature(event.arguments, "s"); reset(peer, string(event.arguments[0])); }
            else if (event.error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") reset(peer, {});
            else fail_read(peer, event.error, transient(event.error_name));
            return;
        }
        if (event.id != state.read) continue;
        state.read = 0;
        try {
            if (!event.error.empty() && transient(event.error_name)) { fail_read(peer, event.error, true); return; }
            if (state.epoch != state.read_epoch) {
                discard_read(peer);
                if (!state.refresh_at) state.refresh_at = Clock::now() + 25ms;
                return;
            }
            if (!event.error.empty()) {
                if (peer == 0 && step == Step::current && event.error_name == "org.freedesktop.login1.NoSuchSession") {
                    current_path.clear(); step = Step::list; read_next();
                } else fail_read(peer, event.error, false);
                return;
            }
            if (peer == 0) read_reply(event);
            else {
                signature(event.arguments, "a{sv}");
                const auto& props = event.arguments[0];
                Power next;
                static_cast<Service&>(next) = {Phase::ready, data.power.owner, {}};
                next.profile = text_field(props, "ActiveProfile");
                next.performance_degraded = text_field(props, "PerformanceDegraded");
                if (const auto* profiles = field(props, "Profiles", "aa{sv}")) {
                    if (items(*profiles).size() > 16) throw std::runtime_error("power profile limit reached");
                    for (const auto& profile : items(*profiles)) {
                        auto name = text_field(profile, "Profile");
                        if (!name.empty() && !std::ranges::contains(next.profiles, name)) next.profiles.push_back(std::move(name));
                    }
                }
                data.power = std::move(next); state.deadline.reset(); state.retries = 0; changed = true;
            }
        } catch (const std::exception& error) { fail_read(peer, error.what(), false); }
        return;
    }
    const auto found = std::ranges::find(actions, event.id, &Action::call);
    if (found == actions.end()) return;
    const auto i = static_cast<std::size_t>(found - actions.begin());
    found->call = 0;
    if (!event.error.empty()) {
        const bool unknown = uncertain(event.error_name);
        finish(i, unknown ? ActionOutcome::failed : ActionOutcome::rejected, unknown, event.error);
        return;
    }
    if (found->kind == Kind::inhibitor) {
        signature(event.arguments, "h");
        found->inhibitor.id = found->id;
        leases.push_back({std::move(found->inhibitor), std::get<dbus::FileDescriptor>(event.arguments[0].data)});
        changed = true;
    } else signature(event.arguments, "");
    if (found->kind == Kind::switch_lock) {
        found->kind = Kind::switch_wait; invalidate(0);
        return;
    }
    if (found->kind == Kind::brightness) brightness_dirty = true;
    invalidate(found->peer);
    finish(i, ActionOutcome::acknowledged, true);
}

void Connection::State::advance() {
    const auto now = Clock::now();
    for (unsigned peer = 0; peer < peers.size(); ++peer) {
        auto& state = peers[peer];
        if (state.deadline && now >= *state.deadline) fail_read(peer, "Session synchronization timed out", true);
        if (!state.read && !state.lookup && state.refresh_at && now >= *state.refresh_at) {
            state.refresh_at.reset(); state.read_epoch = state.epoch;
            if (service(peer).owner.empty()) lookup(peer);
            else {
                state.deadline = now + 15s;
                if (peer == 0) { pending = {}; step = Step::manager; read_next(); }
                else state.read = call(1, power_path, properties, "GetAll", {text(power_name)});
            }
        }
    }
    for (std::size_t i = actions.size(); i-- > 0;)
        if (now >= actions[i].deadline) finish(i, ActionOutcome::failed, true, "Session operation timed out");
    if (brightness_dirty) read_brightness();
}

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const dbus::Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> Connection::snapshot() const noexcept { return state_->published; }

std::vector<ActionResult> Connection::stop() noexcept {
    auto& state = *state_;
    for (std::size_t i = state.actions.size(); i-- > 0;) state.finish(i, ActionOutcome::cancelled, true);
    state.leases.clear(); state.bus.stop(); state.status = {};
    state.monitor = sd_device_monitor_unref(state.monitor);
    state.data = {}; state.published.reset(); state.pending = {}; state.peers = {};
    state.current_path.clear();
    state.changed = state.brightness_dirty = false; ++state.generation;
    return std::exchange(state.results, {});
}

std::expected<void, std::string> Connection::start(const Options& options) {
    auto& state = *state_;
    if (!state.actions.empty() || !state.results.empty() || !state.leases.empty())
        return std::unexpected("session operations await completion");
    stop();
    const auto started = attempt([&] {
        bounded_text(options.session, 255);
        state.options = options; state.results.reserve(operation_limit);
        require(state.bus.start(true, options.address));
        state.status = state.bus.status();
        for (unsigned peer = 0; peer < names.size(); ++peer) {
            require(state.bus.subscribe("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" +
                std::string(names[peer]) + "'"));
            require(state.bus.subscribe("type='signal',sender='" + std::string(names[peer]) + "'"));
            state.lookup(peer);
        }
        dbus::check(sd_device_monitor_new(&state.monitor));
        dbus::check(sd_device_monitor_filter_add_match_subsystem_devtype(state.monitor, "backlight", nullptr));
        dbus::check(sd_device_monitor_filter_add_match_subsystem_devtype(state.monitor, "leds", nullptr));
        dbus::check(sd_device_monitor_start(state.monitor, nullptr, nullptr));
        state.brightness_dirty = state.changed = true;
    });
    if (!started) { stop(); state.status = {dbus::Phase::failed, started.error()}; }
    return started;
}

void Connection::refresh() {
    auto& state = *state_;
    if (state.status.phase != dbus::Phase::ready) return;
    for (auto& peer : state.peers) { peer.retries = 0; ++peer.epoch; peer.refresh_at = Clock::now(); }
    state.brightness_dirty = true;
}

WaitSet Connection::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation; wait.bus = state.bus.prepare_wait();
    wait.fds[0] = wait.bus.fd; wait.deadline = wait.bus.deadline;
    if (state.monitor) wait.fds[1] = {sd_device_monitor_get_fd(state.monitor), POLLIN, 0};
    const auto due = [&](Clock::time_point at) { if (!wait.deadline || at < *wait.deadline) wait.deadline = at; };
    for (const auto& peer : state.peers) {
        if (!peer.read && !peer.lookup && peer.refresh_at) due(*peer.refresh_at);
        if (peer.deadline) due(*peer.deadline);
    }
    for (const auto& action : state.actions) due(action.deadline);
    if (state.changed || state.brightness_dirty || !state.results.empty()) due(Clock::time_point::min());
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
        auto update = state.bus.dispatch(wait);
        state.status = state.bus.status();
        if (state.status.phase == dbus::Phase::failed) throw std::runtime_error(state.status.error);
        for (const auto& event : update.events) state.event(event);
        if (ready.fds[1].revents) {
            for (unsigned count = 0; count < 64; ++count) {
                sd_device* raw = nullptr;
                const auto received = sd_device_monitor_receive(state.monitor, &raw);
                if (received == -EAGAIN) break;
                dbus::check(received);
                if (!raw) break;
                std::unique_ptr<sd_device, decltype(&sd_device_unref)> device(raw, sd_device_unref);
                sd_device_action_t action;
                dbus::check(sd_device_get_action(raw, &action));
                if (action == SD_DEVICE_REMOVE) {
                    const char* path;
                    dbus::check(sd_device_get_syspath(raw, &path));
                    const auto found = std::ranges::find(state.data.brightness, path, &Brightness::path);
                    if (found != state.data.brightness.end()) {
                        for (std::size_t i = state.actions.size(); i-- > 0;)
                            if (state.actions[i].kind == State::Kind::brightness && state.actions[i].object == found->id)
                                state.finish(i, ActionOutcome::failed, true, "Brightness device disappeared");
                        state.data.brightness.erase(found); state.changed = true;
                    }
                }
                state.brightness_dirty = true;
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

std::expected<std::uint64_t, std::string> Connection::perform(Operation operation) {
    return attempt([&] {
        const auto index = static_cast<std::size_t>(operation);
        if (index >= methods.size()) throw std::runtime_error("invalid session operation");
        const auto& capability = state_->data.login.capabilities[index];
        if (capability != "yes" && capability != "challenge") throw std::runtime_error("session operation is unavailable");
        return state_->submit({}, login_path, manager, methods[index], {{"b", true}});
    });
}
std::expected<std::uint64_t, std::string> Connection::lock(std::uint64_t id) {
    return attempt([&] { return state_->submit({.object = id}, login_path, manager, "LockSession", {text(state_->session(id).name)}); });
}
std::expected<std::uint64_t, std::string> Connection::terminate(std::uint64_t id) {
    return attempt([&] { return state_->submit({.object = id}, login_path, manager, "TerminateSession", {text(state_->session(id).name)}); });
}
std::expected<std::uint64_t, std::string> Connection::switch_to(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& target = state.session(id);
        const auto& source = state.session(state.data.login.current);
        if (source.seat.empty() || source.seat != target.seat || source.uid == target.uid ||
            (target.type != "wayland" && target.type != "x11")) throw std::runtime_error("target session is not switchable");
        return state.submit({.object = id, .source = source.id, .kind = State::Kind::switch_lock},
            login_path, manager, "LockSession", {text(source.name)});
    });
}
std::expected<std::uint64_t, std::string> Connection::set_brightness(std::uint64_t id, std::uint32_t value) {
    return attempt([&] {
        auto& state = *state_;
        const auto found = std::ranges::find(state.data.brightness, id, &Brightness::id);
        if (found == state.data.brightness.end()) throw std::runtime_error("brightness identity is stale");
        if (value > found->maximum) throw std::runtime_error("brightness exceeds device maximum");
        const auto& current = state.session(state.data.login.current);
        return state.submit({.object = id, .source = current.id, .kind = State::Kind::brightness}, current.path, session_interface,
            "SetBrightness", {text(found->subsystem), text(found->name), {"u", static_cast<std::uint64_t>(value)}});
    });
}
std::expected<std::uint64_t, std::string> Connection::set_profile(std::string_view profile) {
    return attempt([&] {
        if (!std::ranges::contains(state_->data.power.profiles, profile)) throw std::runtime_error("power profile is unavailable");
        return state_->submit({.peer = 1}, power_path, properties, "Set",
            {text(power_name), text("ActiveProfile"), {"v", Body{text(std::string(profile))}}});
    });
}
std::expected<std::uint64_t, std::string> Connection::inhibit(std::string_view what, std::string_view who,
    std::string_view why, std::string_view mode) {
    return attempt([&] {
        for (const auto value : {what, who, why, mode}) bounded_text(value);
        if (what.empty() || who.empty() || why.empty()) throw std::runtime_error("inhibitor requires scope, owner and reason");
        if (mode != "block" && mode != "delay") throw std::runtime_error("inhibitor mode requires block or delay");
        const auto waiting = std::ranges::count(state_->actions, State::Kind::inhibitor, &State::Action::kind);
        if (state_->leases.size() + static_cast<std::size_t>(waiting) == operation_limit) throw std::runtime_error("inhibitor limit reached");
        Inhibitor inhibitor{0, std::string(what), std::string(who), std::string(why), std::string(mode)};
        Body arguments{text(inhibitor.what), text(inhibitor.who), text(inhibitor.why), text(inhibitor.mode)};
        return state_->submit({.kind = State::Kind::inhibitor, .inhibitor = std::move(inhibitor)},
            login_path, manager, "Inhibit", std::move(arguments));
    });
}
std::expected<void, std::string> Connection::release(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto found = std::ranges::find_if(state.leases, [&](const auto& lease) { return lease.info.id == id; });
        if (found == state.leases.end()) throw std::runtime_error("inhibitor is stale");
        state.leases.erase(found); state.changed = true;
    });
}
std::expected<void, std::string> Connection::cancel(std::uint64_t id) {
    return attempt([&] {
        const auto found = std::ranges::find(state_->actions, id, &State::Action::id);
        if (found == state_->actions.end()) throw std::runtime_error("session action is stale");
        state_->finish(static_cast<std::size_t>(found - state_->actions.begin()), ActionOutcome::cancelled, true);
    });
}

}
