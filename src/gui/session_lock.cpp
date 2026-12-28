#include "../lua/dispatch.hpp"
#include "gui.hpp"
#include "session_lock.hpp"

namespace hyprworks::lua {
namespace {
constexpr char metatable[] = "hyprworks.session_lock";

const ext_session_lock_v1_listener lock_listener{
    .locked = [](void* data, ext_session_lock_v1*) {
        auto& lock = *static_cast<SessionLock*>(data);
        lock.phase = SessionLock::Phase::locked;
        lock.desired_hint = true;
        lock.pending = true;
    },
    .finished = [](void* data, ext_session_lock_v1* native) {
        auto& lock = *static_cast<SessionLock*>(data);
        lock.cancel_authentication();
        if (lock.phase == SessionLock::Phase::locked) {
            ext_session_lock_v1_unlock_and_destroy(native);
            lock.desired_hint = false;
        } else {
            ext_session_lock_v1_destroy(native);
        }
        lock.native = nullptr;
        lock.phase = SessionLock::Phase::finished;
        lock.retire_surfaces();
        lock.pending = true;
    }
};

SessionLock& handle(lua_State* lua, bool allow_closed = false) {
    auto& lock = **static_cast<SessionLock**>(luaL_checkudata(lua, 1, metatable));
    if (context(lua).closing) throw std::runtime_error("invocation is shutting down");
    if (lock.closed && !allow_closed) throw std::runtime_error("session lock is closed");
    return lock;
}

int open(lua_State* lua) {
    auto& gui = gui_state(lua);
    if (!gui.session_lock) {
        if (gui.owner.reload) throw std::runtime_error("session locking requires a persistent --no-watch entry");
        std::string service = "hyprworks", session = "auto";
        if (!lua_isnoneornil(lua, 1)) {
            luaL_checktype(lua, 1, LUA_TTABLE);
            text_field(lua, 1, "pam_service", service, 128);
            text_field(lua, 1, "session", session, 256);
        }
        if (service.empty() || service.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            throw std::runtime_error("invalid PAM service name");
        auto lock = std::make_unique<SessionLock>(gui);
        lock->pam_service = std::move(service);
        const auto login = lock->login.start({.address = {}, .session = std::move(session)});
        if (!login) lock->report_error = login.error();
        lock->start();
        gui.session_lock = std::move(lock);
    }
    return retain_handle(lua, *gui.session_lock, metatable);
}

int status(lua_State* lua) {
    const auto& lock = handle(lua, true);
    static const char* phases[]{"locking", "locked", "unlocking", "unlocked", "finished"};
    const std::string phase = lock.closed ? "closed" : phases[static_cast<unsigned>(lock.phase)];
    const auto error = lock.report_error;
    const bool authorized = lock.authorized;
    const auto reported = lock.reported_hint;
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 3);
        string_field(lua, "phase", phase);
        lua_pushboolean(lua, authorized); lua_setfield(lua, -2, "authenticated");
        if (reported) { lua_pushboolean(lua, *reported); lua_setfield(lua, -2, "reported_locked"); }
        if (!error.empty()) string_field(lua, "report_error", error);
        return 1;
    }, 1);
}

template<int SessionLock::* member>
int subscribe(lua_State* lua) {
    auto& lock = handle(lua);
    const bool installed = replace_callback(lua, 2, lock.*member, lock.closed);
    if constexpr (member == &SessionLock::on_status) lock.pending |= installed;
    return 0;
}

int start(lua_State* lua) {
    handle(lua).start();
    lua_pushboolean(lua, true);
    return 1;
}

int authenticate(lua_State* lua) {
    auto& lock = handle(lua);
    if (lock.phase != SessionLock::Phase::locked) throw std::runtime_error("session is not locked");
    if (lock.result) throw std::runtime_error("authentication result awaits delivery");
    const auto started = lock.authentication.start(lock.pam_service);
    if (started && std::exchange(lock.authorized, false)) lock.pending = true;
    return operation_result(lua, started);
}

int respond(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    luaL_checktype(lua, 3, LUA_TTABLE);
    const auto count = lua_rawlen(lua, 3);
    if (count > 16) throw std::runtime_error("too many PAM responses");
    std::array<std::string_view, 16> responses;
    luaL_checkstack(lua, 16, "PAM responses");
    for (std::size_t i = 0; i < count; ++i) {
        lua_rawgeti(lua, 3, static_cast<lua_Integer>(i + 1));
        responses[i] = check_view(lua, -1);
    }
    auto& lock = handle(lua);
    const auto answered = lock.authentication.respond(id, std::span(responses).first(count));
    if (answered) lock.prompt.reset();
    return operation_result(lua, answered);
}

int cancel(lua_State* lua) {
    handle(lua).cancel_authentication();
    lua_pushboolean(lua, true);
    return 1;
}

int unlock(lua_State* lua) {
    handle(lua).unlock();
    lua_pushboolean(lua, true);
    return 1;
}

int close(lua_State* lua) {
    auto& lock = handle(lua, true);
    if (lock.active()) throw std::runtime_error("an active session lock cannot be closed");
    lock.authentication.cancel();
    lock.prompt.reset();
    lock.result.reset();
    lock.login.stop();
    lock.closed = true;
    ++lock.generation;
    for (auto* callback : {&lock.on_status, &lock.on_surface, &lock.on_prompt, &lock.on_result}) unref(lua, *callback);
    lua_pushboolean(lua, true);
    return 1;
}
}

SessionLock::SessionLock(Gui& owner) : gui(owner) {}
SessionLock::~SessionLock() {
    authentication.cancel();
    if (sync) wl_callback_destroy(sync);
    if (native) wl_proxy_destroy(reinterpret_cast<wl_proxy*>(native));
    for (auto* reference : {&handle, &on_status, &on_surface, &on_prompt, &on_result}) unref(gui.owner.lua, *reference);
}

bool SessionLock::active() const {
    return phase == Phase::locking || phase == Phase::locked || phase == Phase::unlocking;
}

void SessionLock::start() {
    if (active()) throw std::runtime_error("session lock is already active");
    if (!gui.lock_manager) throw std::runtime_error("compositor does not support session locking");
    if (authentication.busy() || result) throw std::runtime_error("authentication is still pending");
    for (auto& surface : gui.surfaces) if (surface && surface->lock && surface->closed) retire_surface(surface);
    native = ext_session_lock_manager_v1_lock(gui.lock_manager);
    if (!native) throw std::runtime_error("cannot create session lock");
    phase = Phase::locking;
    authorized = false;
    pending = true;
    ++generation;
    ext_session_lock_v1_add_listener(native, &lock_listener, this);
    for (auto& output : gui.outputs) add_output(*output);
}

void SessionLock::add_output(Output& output) {
    if (!native || (phase != Phase::locking && phase != Phase::locked)) return;
    auto& surface = create_lock_surface(gui, native, output);
    surfaces_pending.emplace_back(surface.id, output.id);
}

void SessionLock::retire_surfaces() {
    for (auto& surface : gui.surfaces) if (surface && surface->lock) close_surface(*surface);
    surfaces_pending.clear();
}

void SessionLock::cancel_authentication() {
    authentication.cancel();
    if (std::exchange(authorized, false)) pending = true;
    prompt.reset();
    if (result && result->outcome != authentication::Outcome::cancelled)
        result = std::make_shared<authentication::Result>(authentication::Outcome::cancelled, std::string{});
}

void SessionLock::unlock() {
    if (phase != Phase::locked || !authorized) throw std::runtime_error("unlock requires successful authentication for this lock");
    ext_session_lock_v1_unlock_and_destroy(std::exchange(native, nullptr));
    phase = Phase::unlocking;
    authorized = false;
    retire_surfaces();
    sync = wl_display_sync(gui.display);
    if (!sync) throw std::runtime_error("cannot synchronize session unlock");
    static const wl_callback_listener listener{
        .done = [](void* data, wl_callback* callback, std::uint32_t) {
            auto& lock = *static_cast<SessionLock*>(data);
            wl_callback_destroy(callback);
            lock.sync = nullptr;
            lock.phase = Phase::unlocked;
            lock.desired_hint = false;
            lock.pending = true;
        }
    };
    wl_callback_add_listener(sync, &listener, this);
    pending = true;
}

void prepare_session_lock(SessionLock& lock, WaitSet& wait) {
    lock.authentication_wait = lock.authentication.prepare_wait();
    if (lock.authentication_wait.fd.fd >= 0) lock.authentication_offset = wait.append(lock.authentication_wait.fd);
    lock.login_wait = lock.login.prepare_wait();
    if (lock.login_wait.fd.fd >= 0) lock.login_offset = wait.append(lock.login_wait.fd);
    wait.include_deadline(lock.login_wait.deadline);
    if ((lock.pending && lock.on_status >= 0) || (!lock.surfaces_pending.empty() && lock.on_surface >= 0) ||
        (lock.prompt && lock.on_prompt >= 0) || (lock.result && lock.on_result >= 0))
        wait.include_deadline(std::chrono::steady_clock::time_point::min());
}

void read_session_lock(SessionLock& lock, const WaitSet& wait) {
    if (lock.authentication_wait.fd.fd >= 0 && wait.fds[lock.authentication_offset].revents) {
        lock.authentication_wait.fd.revents = wait.fds[lock.authentication_offset].revents;
        auto update = lock.authentication.dispatch(lock.authentication_wait);
        if (update.prompt) lock.prompt = std::make_shared<authentication::Prompt>(std::move(*update.prompt));
        if (update.result) {
            lock.prompt.reset();
            lock.authorized = update.result->outcome == authentication::Outcome::authenticated &&
                lock.phase == SessionLock::Phase::locked;
            lock.result = std::make_shared<authentication::Result>(std::move(*update.result));
            lock.pending = true;
        }
    }
    if (lock.login_wait.fd.fd >= 0) {
        lock.login_wait.fd.revents = wait.fds[lock.login_offset].revents;
        auto update = lock.login.dispatch(lock.login_wait);
        for (const auto& result : update.results) if (result.id == lock.hint_action) {
            lock.hint_action = 0;
            if (result.outcome == ActionOutcome::acknowledged) {
                lock.reported_hint = lock.submitted_hint;
                lock.report_error.clear();
            } else {
                lock.report_error = result.error.empty() ? "logind locked-state reporting failed" : result.error;
            }
            lock.pending = true;
        }
    }
    const auto snapshot = lock.login.snapshot();
    const auto session = snapshot ? snapshot->current : std::nullopt;
    if (session != lock.report_session) {
        if (lock.hint_action) (void)lock.login.cancel(std::exchange(lock.hint_action, 0));
        lock.report_session = session;
        lock.pending |= lock.reported_hint.has_value() || !lock.report_error.empty();
        lock.reported_hint.reset();
        lock.report_error.clear();
        if (lock.phase == SessionLock::Phase::locked) lock.desired_hint = true;
        else lock.desired_hint.reset();
    }
    if (!lock.desired_hint) return;
    if (!snapshot || snapshot->phase == logind::Phase::failed || !session) {
        if (snapshot && snapshot->phase == logind::Phase::synchronizing) return;
        if (lock.report_error.empty()) {
            lock.report_error = "logind session reporting is unavailable";
            lock.pending = true;
        }
        return;
    }
    if (lock.hint_action) (void)lock.login.cancel(std::exchange(lock.hint_action, 0));
    lock.submitted_hint = *lock.desired_hint;
    lock.desired_hint.reset();
    const auto result = lock.login.set_locked(lock.submitted_hint);
    if (result) {
        lock.hint_action = *result;
    } else {
        lock.report_error = result.error();
        lock.pending = true;
    }
}

int dispatch_session_lock(SessionLock& lock) {
    auto* lua = lock.gui.owner.lua;
    const auto generation = lock.generation;
    if (std::exchange(lock.pending, false) &&
        dispatch_callback(lua, lock, lock.on_status, generation, [](lua_State*) { return 0; }) < 0) return -1;
    while (!lock.surfaces_pending.empty() && lock.on_surface >= 0) {
        const auto [surface, output] = lock.surfaces_pending.front();
        const auto status = dispatch_callback(lua, lock, lock.on_surface, generation, [&](lua_State* lua) {
            push_handle(lua, {surface, 0, -1}, surface_type);
            lua_pushinteger(lua, output);
            return 2;
        }, [&] {
            if (lock.surfaces_pending.empty()) return false;
            lock.surfaces_pending.erase(lock.surfaces_pending.begin());
            return true;
        });
        if (status <= 0) return status;
    }
    if (lock.prompt && lock.on_prompt >= 0) {
        const auto prompt = lock.prompt;
        if (dispatch_callback(lua, lock, lock.on_prompt, generation, [&](lua_State* lua) {
            identifier(lua, prompt->id);
            lua_createtable(lua, static_cast<int>(prompt->messages.size()), 0);
            lua_Integer index = 1;
            static const char* kinds[]{"secret", "text", "information", "error"};
            for (const auto& message : prompt->messages) {
                lua_createtable(lua, 0, 2);
                string_field(lua, "kind", kinds[static_cast<unsigned>(message.kind)]);
                string_field(lua, "text", message.text);
                lua_rawseti(lua, -2, index++);
            }
            return 2;
        }, [&] {
            if (lock.prompt != prompt) return false;
            lock.prompt.reset();
            return true;
        }) < 0) return -1;
    }
    if (lock.result && lock.on_result >= 0) {
        const auto result = lock.result;
        if (dispatch_callback(lua, lock, lock.on_result, generation, [&](lua_State* lua) {
            static const char* outcomes[]{"authenticated", "denied", "failed", "cancelled"};
            lua_createtable(lua, 0, 2);
            string_field(lua, "outcome", outcomes[static_cast<unsigned>(result->outcome)]);
            if (!result->error.empty()) string_field(lua, "error", result->error);
            return 1;
        }, [&] {
            if (lock.result != result) return false;
            lock.result.reset();
            return true;
        }) < 0) return -1;
    }
    return 0;
}

void register_session_lock(lua_State* lua) {
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[]{
        {"status", guarded<status>}, {"lock", operation_call<start>}, {"unlock", operation_call<unlock>},
        {"authenticate", operation_call<authenticate>}, {"respond", guarded<respond>}, {"cancel_authentication", guarded<cancel>},
        {"close", operation_call<close>}, {"on_status", guarded<subscribe<&SessionLock::on_status>>},
        {"on_surface", guarded<subscribe<&SessionLock::on_surface>>}, {"on_prompt", guarded<subscribe<&SessionLock::on_prompt>>},
        {"on_result", guarded<subscribe<&SessionLock::on_result>>}, {nullptr, nullptr}
    };
    userdata_methods(lua, methods);
    lua_pushliteral(lua, "hyprworks session lock"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, operation_call<open>); lua_setfield(lua, -2, "session_lock");
}

}
