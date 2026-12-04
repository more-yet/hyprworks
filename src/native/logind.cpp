#include <hyprworks/logind.hpp>
#include "dbus.hpp"
#include <algorithm>

namespace hyprworks::logind {
namespace {

using dbus::Body;
using dbus::Value;
using namespace std::chrono_literals;
constexpr char name[] = "org.freedesktop.login1";
constexpr char path[] = "/org/freedesktop/login1";
constexpr char manager[] = "org.freedesktop.login1.Manager";
constexpr char session_interface[] = "org.freedesktop.login1.Session";
constexpr char properties[] = "org.freedesktop.DBus.Properties";
constexpr std::array methods{"Suspend", "Hibernate", "HybridSleep", "SuspendThenHibernate", "Reboot", "PowerOff"};
constexpr std::size_t operation_limit = 16, session_limit = 64;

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
const Body& items(const Value& value) { return std::get<Body>(value.data); }
const std::string& string(const Value& value) { return std::get<std::string>(value.data); }
void signature(const Body& values, std::string_view expected) {
    for (const auto& value : values) {
        if (!expected.starts_with(value.signature)) throw std::runtime_error("unexpected logind reply signature");
        expected.remove_prefix(value.signature.size());
    }
    if (!expected.empty()) throw std::runtime_error("incomplete logind reply");
}
void bounded_text(std::string_view value, std::size_t limit = 4096) {
    if (value.size() > limit || value.contains('\0')) throw std::runtime_error("invalid logind text");
}
const Value* field(const Value& fields, std::string_view key, std::string_view type) {
    for (const auto& entry : items(fields)) {
        const auto& pair = items(entry);
        if (string(pair[0]) != key) continue;
        const auto& value = items(pair[1]).front();
        if (value.signature != type) throw std::runtime_error("invalid logind property: " + std::string(key));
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

}

struct Connection::State {
    enum class Step { manager, current, list, session, capability };
    struct Action {
        std::uint64_t id = 0, call = 0, object = 0, source = 0;
        Clock::time_point deadline{};
        std::optional<Inhibitor> inhibitor{};
    };
    struct Lease { Inhibitor info; dbus::FileDescriptor fd; };
    dbus::Connection bus;
    dbus::Status status;
    Options options;
    Snapshot data, pending;
    std::shared_ptr<const Snapshot> published;
    Step step = Step::manager;
    std::size_t index = 0;
    std::string current_path;
    std::vector<Action> actions;
    std::vector<ActionResult> results;
    std::vector<Lease> leases;
    std::uint64_t lookup = 0, read = 0, epoch = 0, read_epoch = 0, last_id = 0, generation = 0;
    unsigned retries = 0;
    std::optional<Clock::time_point> refresh_at, deadline;
    bool changed = false;

    State() { actions.reserve(operation_limit); results.reserve(operation_limit); leases.reserve(operation_limit); }
    std::uint64_t allocate_id() {
        if (last_id == UINT64_MAX) throw std::runtime_error("logind identities exhausted");
        return ++last_id;
    }
    std::uint64_t call(std::string object, std::string interface, std::string member,
        Body arguments = {}, std::chrono::milliseconds timeout = 5s, bool interactive = false) {
        return require(bus.call({data.owner, std::move(object), std::move(interface), std::move(member),
            std::move(arguments), timeout, interactive}));
    }
    void lookup_owner() {
        lookup = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", {text(name)}, 5s}));
    }
    void invalidate() {
        ++epoch;
        if (data.owner.empty() || data.phase == Phase::failed) return;
        data.phase = Phase::synchronizing;
        if (!refresh_at) refresh_at = Clock::now() + 25ms;
        changed = true;
    }
    void discard_read() {
        if (read) (void)bus.cancel(std::exchange(read, 0));
        deadline.reset(); pending = {};
    }
    void finish(std::size_t i, ActionOutcome outcome, bool executed, std::string error = {}) {
        const auto& action = actions[i];
        if (action.call) (void)bus.cancel(action.call);
        results.push_back({action.id, outcome, executed, std::move(error)});
        actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(i));
    }
    void reset(std::string owner) {
        discard_read();
        if (lookup) (void)bus.cancel(std::exchange(lookup, 0));
        for (std::size_t i = actions.size(); i-- > 0;) finish(i, ActionOutcome::failed, true, "Logind owner changed");
        leases.clear();
        const auto revision = data.revision;
        data = {}; data.revision = revision; data.owner = std::move(owner);
        data.phase = data.owner.empty() ? Phase::unavailable : Phase::synchronizing;
        refresh_at.reset(); retries = 0; ++epoch;
        if (!data.owner.empty()) refresh_at = Clock::now();
        changed = true;
    }
    void fail_read(std::string error, bool retry) {
        discard_read(); refresh_at.reset();
        data.phase = Phase::failed; data.error = std::move(error);
        if (retry && retries < 3) refresh_at = Clock::now() + std::chrono::seconds(1u << retries++);
        changed = true;
    }
    const Session& session(std::uint64_t id) const {
        const auto found = std::ranges::find(data.sessions, id, &Session::id);
        if (found == data.sessions.end()) throw std::runtime_error("session identity is stale");
        return *found;
    }
    const Session& current() const {
        if (!data.current) throw std::runtime_error("current session is unavailable");
        return session(*data.current);
    }
    const Session& same_seat(std::uint64_t id) const {
        const auto& source = current();
        const auto& target = session(id);
        if (source.id != target.id && (source.seat.empty() || source.seat != target.seat))
            throw std::runtime_error("target session is not on the current seat");
        return target;
    }
    std::uint64_t submit(Action action, std::string member, Body arguments = {}) {
        if (data.phase != Phase::ready) throw std::runtime_error("logind is not ready");
        if (actions.size() + results.size() >= operation_limit) throw std::runtime_error("logind action limit reached");
        action.id = allocate_id(); action.deadline = Clock::now() + 30s;
        action.call = call(path, manager, std::move(member), std::move(arguments), 30s, true);
        const auto id = action.id;
        actions.push_back(std::move(action));
        return id;
    }
    std::uint64_t hint(const char* member, bool value) {
        if (data.phase != Phase::ready) throw std::runtime_error("logind is not ready");
        if (actions.size() + results.size() >= operation_limit) throw std::runtime_error("logind action limit reached");
        const auto& source = current();
        Action action{.id = allocate_id(), .object = source.id, .source = source.id, .deadline = Clock::now() + 5s};
        action.call = call(source.path, session_interface, member, {{"b", value}}, 5s);
        const auto id = action.id;
        actions.push_back(std::move(action));
        return id;
    }
    void retire_session(const std::string& object) {
        const auto found = std::ranges::find(data.sessions, object, &Session::path);
        if (found == data.sessions.end()) return;
        const auto id = found->id;
        data.sessions.erase(found);
        if (data.current == id) data.current.reset();
        changed = true;
        for (std::size_t i = actions.size(); i-- > 0;)
            if (actions[i].object == id || actions[i].source == id)
                finish(i, ActionOutcome::failed, true, "Session disappeared");
    }
    void read_next();
    void read_reply(const dbus::Event& event);
    void event(const dbus::Event& event);
    void advance();
    void publish() {
        if (!changed) return;
        data.inhibitors.clear();
        for (const auto& lease : leases) data.inhibitors.push_back(lease.info);
        if (!published || data != *published) {
            if (data.revision == UINT64_MAX) throw std::runtime_error("logind revisions exhausted");
            ++data.revision; published = std::make_shared<const Snapshot>(data);
        }
        changed = false;
    }
};

void Connection::State::read_next() {
    switch (step) {
    case Step::manager:
        read = call(path, properties, "GetAll", {text(manager)});
        break;
    case Step::current:
        read = call(path, manager, "GetSession", {text(options.session)});
        break;
    case Step::list:
        read = call(path, manager, "ListSessions");
        break;
    case Step::session:
        if (index < pending.sessions.size()) {
            read = call(pending.sessions[index].path, properties, "GetAll", {text(session_interface)});
            break;
        }
        step = Step::capability; index = 0;
        [[fallthrough]];
    case Step::capability:
        if (index < methods.size()) {
            read = call(path, manager, "Can" + std::string(methods[index]));
            break;
        }
        for (std::size_t i = data.sessions.size(); i-- > 0;)
            if (std::ranges::find(pending.sessions, data.sessions[i].id, &Session::id) == pending.sessions.end())
                retire_session(data.sessions[i].path);
        for (const auto& item : pending.sessions) if (item.path == current_path) pending.current = item.id;
        pending.phase = Phase::ready; pending.owner = data.owner; pending.revision = data.revision;
        pending.last_sleep = data.last_sleep; pending.last_resume = data.last_resume;
        data = std::move(pending);
        deadline.reset(); retries = 0; changed = true;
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
            const auto found = std::ranges::find(data.sessions, item.path, &Session::path);
            item.id = found != data.sessions.end() && found->name == item.name && found->uid == item.uid &&
                found->seat == item.seat ? found->id : allocate_id();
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
        signature(arguments, "s"); bounded_text(string(arguments[0]), 32);
        pending.capabilities[index++] = string(arguments[0]);
        break;
    }
    read_next();
}

void Connection::State::event(const dbus::Event& event) {
    if (event.kind == dbus::EventKind::signal) {
        if (event.sender == "org.freedesktop.DBus" && event.interface == "org.freedesktop.DBus" && event.member == "NameOwnerChanged") {
            signature(event.arguments, "sss");
            if (string(event.arguments[0]) == name) reset(string(event.arguments[2]));
            return;
        }
        if (data.owner.empty() || event.sender != data.owner) return;
        if (event.interface == manager && event.path == path) {
            if (event.member == "SessionRemoved" || event.member == "SessionNew") {
                signature(event.arguments, "so"); retire_session(string(event.arguments[1]));
            } else if (event.member == "PrepareForSleep" || event.member == "PrepareForShutdown") {
                signature(event.arguments, "b");
                (event.member == "PrepareForSleep" ? data.preparing_sleep : data.preparing_shutdown) =
                    std::get<bool>(event.arguments[0].data);
                if (event.member == "PrepareForSleep")
                    (data.preparing_sleep ? data.last_sleep : data.last_resume) = allocate_id();
                changed = true;
            }
        }
        invalidate();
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
        try {
            if (epoch != read_epoch) {
                discard_read();
                if (!refresh_at) refresh_at = Clock::now() + 25ms;
                return;
            }
            if (!event.error.empty() && transient(event.error_name)) { fail_read(event.error, true); return; }
            if (!event.error.empty()) {
                if (step == Step::current && (event.error_name == "org.freedesktop.login1.NoSuchSession" ||
                    event.error_name == "org.freedesktop.login1.NoSessionForPID")) {
                    current_path.clear(); step = Step::list; read_next();
                } else fail_read(event.error, false);
                return;
            }
            read_reply(event);
        } catch (const std::exception& error) { fail_read(error.what(), false); }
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
    if (found->inhibitor) {
        signature(event.arguments, "h");
        found->inhibitor->id = found->id;
        leases.push_back({std::move(*found->inhibitor), std::get<dbus::FileDescriptor>(event.arguments[0].data)});
        changed = true;
    } else {
        signature(event.arguments, "");
        invalidate();
    }
    finish(i, ActionOutcome::acknowledged, true);
}

void Connection::State::advance() {
    const auto now = Clock::now();
    if (deadline && now >= *deadline) fail_read("Logind synchronization timed out", true);
    if (!read && !lookup && refresh_at && now >= *refresh_at) {
        refresh_at.reset(); read_epoch = epoch;
        if (data.owner.empty()) lookup_owner();
        else {
            deadline = now + 15s;
            pending = {}; step = Step::manager; read_next();
        }
    }
    for (std::size_t i = actions.size(); i-- > 0;)
        if (now >= actions[i].deadline) finish(i, ActionOutcome::failed, true, "Logind operation timed out");
}

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const dbus::Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> Connection::snapshot() const noexcept { return state_->published; }

std::vector<ActionResult> Connection::stop() noexcept {
    auto& state = *state_;
    for (std::size_t i = state.actions.size(); i-- > 0;) state.finish(i, ActionOutcome::cancelled, true);
    state.leases.clear(); state.bus.stop(); state.status = {};
    state.data = {}; state.published.reset(); state.pending = {};
    state.lookup = state.read = 0; state.refresh_at.reset(); state.deadline.reset(); state.retries = 0;
    state.current_path.clear(); state.changed = false; ++state.generation; ++state.epoch;
    return std::exchange(state.results, {});
}

std::expected<void, std::string> Connection::start(const Options& options) {
    auto& state = *state_;
    if (!state.actions.empty() || !state.results.empty() || !state.leases.empty())
        return std::unexpected("logind operations await completion");
    stop();
    const auto started = attempt([&] {
        bounded_text(options.session, 255);
        if (options.session.empty()) throw std::runtime_error("session selector is empty");
        state.options = options; state.results.reserve(operation_limit);
        require(state.bus.start(true, options.address)); state.status = state.bus.status();
        require(state.bus.subscribe("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.login1'"));
        require(state.bus.subscribe("type='signal',sender='org.freedesktop.login1'"));
        state.lookup_owner(); state.changed = true;
    });
    if (!started) { stop(); state.status = {dbus::Phase::failed, started.error()}; }
    return started;
}

void Connection::refresh() {
    auto& state = *state_;
    if (state.status.phase != dbus::Phase::ready) return;
    state.retries = 0; ++state.epoch; state.refresh_at = Clock::now();
    if (!state.data.owner.empty()) { state.data.phase = Phase::synchronizing; state.data.error.clear(); state.changed = true; }
}

WaitSet Connection::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation; wait.bus = state.bus.prepare_wait();
    wait.fd = wait.bus.fd; wait.deadline = wait.bus.deadline;
    const auto due = [&](Clock::time_point at) { if (!wait.deadline || at < *wait.deadline) wait.deadline = at; };
    if (!state.read && !state.lookup && state.refresh_at) due(*state.refresh_at);
    if (state.deadline) due(*state.deadline);
    for (const auto& action : state.actions) due(action.deadline);
    if (state.changed || !state.results.empty()) due(Clock::time_point::min());
    return wait;
}

Update Connection::dispatch(const WaitSet& ready) {
    auto& state = *state_;
    if (ready.generation != state.generation || state.status.phase == dbus::Phase::stopped || state.status.phase == dbus::Phase::failed) return {};
    ++state.generation;
    const auto before = state.status;
    const auto revision = state.published ? state.published->revision : 0;
    try {
        auto wait = ready.bus; wait.fd.revents = ready.fd.revents;
        auto update = state.bus.dispatch(wait); state.status = state.bus.status();
        if (state.status.phase == dbus::Phase::failed) throw std::runtime_error(state.status.error);
        for (const auto& event : update.events) state.event(event);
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
        if (index >= methods.size()) throw std::runtime_error("invalid logind operation");
        const auto& capability = state_->data.capabilities[index];
        if (capability != "yes" && capability != "challenge") throw std::runtime_error("logind operation is unavailable");
        return state_->submit({}, methods[index], {{"b", true}});
    });
}
std::expected<std::uint64_t, std::string> Connection::lock(std::optional<std::uint64_t> id) {
    return attempt([&] {
        const auto& source = state_->current();
        const auto& target = state_->same_seat(id.value_or(source.id));
        return state_->submit({.object = target.id, .source = source.id}, "LockSession", {text(target.name)});
    });
}
std::expected<std::uint64_t, std::string> Connection::set_locked(bool locked) {
    return attempt([&] { return state_->hint("SetLockedHint", locked); });
}
std::expected<std::uint64_t, std::string> Connection::set_idle(bool idle) {
    return attempt([&] { return state_->hint("SetIdleHint", idle); });
}
std::expected<std::uint64_t, std::string> Connection::activate(std::uint64_t id) {
    return attempt([&] {
        const auto& source = state_->current();
        const auto& target = state_->same_seat(id);
        if (source.seat.empty()) throw std::runtime_error("current session has no seat");
        return state_->submit({.object = target.id, .source = source.id}, "ActivateSessionOnSeat", {text(target.name), text(source.seat)});
    });
}
std::expected<std::uint64_t, std::string> Connection::terminate(std::uint64_t id) {
    return attempt([&] {
        const auto& target = state_->same_seat(id);
        return state_->submit({.object = target.id, .source = state_->current().id}, "TerminateSession", {text(target.name)});
    });
}
std::expected<std::uint64_t, std::string> Connection::inhibit(std::string_view what, std::string_view who,
    std::string_view why, std::string_view mode) {
    return attempt([&] {
        for (const auto value : {what, who, why, mode}) bounded_text(value);
        if (what.empty() || who.empty() || why.empty()) throw std::runtime_error("inhibitor requires scope, owner and reason");
        if (mode != "block" && mode != "delay") throw std::runtime_error("inhibitor mode requires block or delay");
        const auto waiting = std::ranges::count_if(state_->actions, [](const auto& action) { return action.inhibitor.has_value(); });
        if (state_->leases.size() + static_cast<std::size_t>(waiting) >= operation_limit) throw std::runtime_error("inhibitor limit reached");
        Inhibitor inhibitor{0, std::string(what), std::string(who), std::string(why), std::string(mode)};
        Body arguments{text(inhibitor.what), text(inhibitor.who), text(inhibitor.why), text(inhibitor.mode)};
        return state_->submit({.inhibitor = std::move(inhibitor)}, "Inhibit", std::move(arguments));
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
        if (found == state_->actions.end()) throw std::runtime_error("logind action is stale");
        state_->finish(static_cast<std::size_t>(found - state_->actions.begin()), ActionOutcome::cancelled, true);
    });
}

}
