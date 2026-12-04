#include <hyprworks/power_profiles.hpp>
#include "dbus.hpp"
#include <algorithm>

namespace hyprworks::power_profiles {
namespace {

using dbus::Body;
using dbus::Value;
using namespace std::chrono_literals;
constexpr char name[] = "org.freedesktop.UPower.PowerProfiles";
constexpr char path[] = "/org/freedesktop/UPower/PowerProfiles";
constexpr char properties[] = "org.freedesktop.DBus.Properties";
constexpr std::size_t operation_limit = 16;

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
        if (!expected.starts_with(value.signature)) throw std::runtime_error("unexpected power profiles reply signature");
        expected.remove_prefix(value.signature.size());
    }
    if (!expected.empty()) throw std::runtime_error("incomplete power profiles reply");
}
const Value* field(const Value& fields, std::string_view key, std::string_view type) {
    for (const auto& entry : items(fields)) {
        const auto& pair = items(entry);
        if (string(pair[0]) != key) continue;
        const auto& value = items(pair[1]).front();
        if (value.signature != type) throw std::runtime_error("invalid power profiles property: " + std::string(key));
        return &value;
    }
    return nullptr;
}
std::string text_field(const Value& fields, std::string_view key) {
    const auto* value = field(fields, key, "s");
    if (!value) return {};
    if (string(*value).size() > 4096) throw std::runtime_error("power profiles text exceeds limit");
    return string(*value);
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
    struct Action {
        std::uint64_t id, call;
        Clock::time_point deadline;
    };
    dbus::Connection bus;
    dbus::Status status;
    Snapshot data;
    std::shared_ptr<const Snapshot> published;
    std::vector<Action> actions;
    std::vector<ActionResult> results;
    std::uint64_t lookup = 0, read = 0, epoch = 0, read_epoch = 0, last_id = 0, generation = 0;
    unsigned retries = 0;
    std::optional<Clock::time_point> refresh_at;
    bool changed = false;

    State() { actions.reserve(operation_limit); results.reserve(operation_limit); }
    void lookup_owner() {
        lookup = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", {text(name)}, 5s}));
    }
    void invalidate() {
        ++epoch;
        if (data.owner.empty() || data.phase == Phase::failed) return;
        if (!refresh_at) refresh_at = Clock::now() + 25ms;
        data.phase = Phase::synchronizing; changed = true;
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
        for (std::size_t i = actions.size(); i-- > 0;) finish(i, ActionOutcome::failed, true, "Power profiles owner changed");
        const auto revision = data.revision;
        data = {}; data.revision = revision; data.owner = std::move(owner);
        data.phase = data.owner.empty() ? Phase::unavailable : Phase::synchronizing;
        refresh_at.reset(); retries = 0; ++epoch;
        if (!data.owner.empty()) refresh_at = Clock::now();
        changed = true;
    }
    void fail_read(std::string error, bool retry) {
        if (read) (void)bus.cancel(std::exchange(read, 0));
        refresh_at.reset(); data.phase = Phase::failed; data.error = std::move(error);
        if (retry && retries < 3) refresh_at = Clock::now() + std::chrono::seconds(1u << retries++);
        changed = true;
    }
    void event(const dbus::Event& event) {
        if (event.kind == dbus::EventKind::signal) {
            if (event.sender == "org.freedesktop.DBus" && event.interface == "org.freedesktop.DBus" && event.member == "NameOwnerChanged") {
                signature(event.arguments, "sss");
                if (string(event.arguments[0]) == name) reset(string(event.arguments[2]));
            } else if (!data.owner.empty() && event.sender == data.owner && event.path == path) invalidate();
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
                    if (!refresh_at) refresh_at = Clock::now() + 25ms;
                    return;
                }
                if (!event.error.empty()) { fail_read(event.error, transient(event.error_name)); return; }
                signature(event.arguments, "a{sv}");
                const auto& props = event.arguments[0];
                Snapshot next;
                next.phase = Phase::ready; next.owner = data.owner; next.revision = data.revision;
                next.profile = text_field(props, "ActiveProfile");
                next.performance_degraded = text_field(props, "PerformanceDegraded");
                if (const auto* profiles = field(props, "Profiles", "aa{sv}")) {
                    if (items(*profiles).size() > 16) throw std::runtime_error("power profile limit reached");
                    for (const auto& profile : items(*profiles)) {
                        auto value = text_field(profile, "Profile");
                        if (!value.empty() && !std::ranges::contains(next.profiles, value)) next.profiles.push_back(std::move(value));
                    }
                }
                data = std::move(next); retries = 0; changed = true;
            } catch (const std::exception& error) { fail_read(error.what(), false); }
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
        invalidate(); finish(i, ActionOutcome::acknowledged, true);
    }
    void advance() {
        const auto now = Clock::now();
        if (!read && !lookup && refresh_at && now >= *refresh_at) {
            refresh_at.reset(); read_epoch = epoch;
            if (data.owner.empty()) lookup_owner();
            else read = require(bus.call({data.owner, path, properties, "GetAll", {text(name)}, 5s}));
        }
        for (std::size_t i = actions.size(); i-- > 0;)
            if (now >= actions[i].deadline) finish(i, ActionOutcome::failed, true, "Power profile operation timed out");
    }
    void publish() {
        if (!changed) return;
        if (!published || data != *published) {
            if (data.revision == UINT64_MAX) throw std::runtime_error("power profiles revisions exhausted");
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
    state.bus.stop(); state.status = {}; state.data = {}; state.published.reset();
    state.lookup = state.read = 0; state.refresh_at.reset(); state.retries = 0;
    state.changed = false; ++state.generation; ++state.epoch;
    return std::exchange(state.results, {});
}

std::expected<void, std::string> Connection::start(const Options& options) {
    auto& state = *state_;
    if (!state.actions.empty() || !state.results.empty()) return std::unexpected("power profiles operations await completion");
    stop();
    const auto started = attempt([&] {
        state.results.reserve(operation_limit);
        require(state.bus.start(true, options.address)); state.status = state.bus.status();
        require(state.bus.subscribe("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.UPower.PowerProfiles'"));
        require(state.bus.subscribe("type='signal',sender='org.freedesktop.UPower.PowerProfiles'"));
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

std::expected<std::uint64_t, std::string> Connection::set_profile(std::string_view profile) {
    return attempt([&] {
        auto& state = *state_;
        if (state.data.phase != Phase::ready) throw std::runtime_error("power profiles is not ready");
        if (!std::ranges::contains(state.data.profiles, profile)) throw std::runtime_error("power profile is unavailable");
        if (state.actions.size() + state.results.size() >= operation_limit) throw std::runtime_error("power profiles action limit reached");
        if (state.last_id == UINT64_MAX) throw std::runtime_error("power profiles identities exhausted");
        const auto id = ++state.last_id;
        const auto call = require(state.bus.call({state.data.owner, path, properties, "Set",
            {text(name), text("ActiveProfile"), {"v", Body{text(std::string(profile))}}}, 30s, true}));
        state.actions.push_back({id, call, Clock::now() + 30s});
        return id;
    });
}
std::expected<void, std::string> Connection::cancel(std::uint64_t id) {
    return attempt([&] {
        const auto found = std::ranges::find(state_->actions, id, &State::Action::id);
        if (found == state_->actions.end()) throw std::runtime_error("power profiles action is stale");
        state_->finish(static_cast<std::size_t>(found - state_->actions.begin()), ActionOutcome::cancelled, true);
    });
}

}
