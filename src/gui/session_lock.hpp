#pragma once

#include <hyprworks/authentication.hpp>
#include <hyprworks/logind.hpp>
#include <chrono>
#include "ext-session-lock-v1-client.h"

struct lua_State;

namespace hyprworks::lua {
struct Gui;
struct Output;
struct Surface;
struct WaitSet;

struct SessionLock {
    enum class Phase { locking, locked, unlocking, unlocked, finished };
    Gui& gui;
    ext_session_lock_v1* native = nullptr;
    wl_callback* sync = nullptr;
    Phase phase = Phase::finished;
    authentication::Session authentication;
    authentication::WaitSet authentication_wait;
    logind::Connection login;
    logind::WaitSet login_wait;
    std::size_t authentication_offset = 0, login_offset = 0;
    std::string pam_service, report_error;
    std::optional<std::uint64_t> report_session;
    std::shared_ptr<const authentication::Prompt> prompt;
    std::shared_ptr<const authentication::Result> result;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> surfaces_pending;
    std::optional<bool> desired_hint, reported_hint;
    std::uint64_t hint_action = 0, generation = 0;
    bool submitted_hint = false, authorized = false, pending = true, closed = false;
    int handle = -2, on_status = -2, on_surface = -2, on_prompt = -2, on_result = -2;
    explicit SessionLock(Gui& gui);
    ~SessionLock();
    void start();
    void cancel_authentication();
    void unlock();
    void add_output(Output& output);
    bool active() const;
    void retire_surfaces();
};

Surface& create_lock_surface(Gui& gui, ext_session_lock_v1* lock, Output& output);
void prepare_session_lock(SessionLock& lock, WaitSet& wait);
void read_session_lock(SessionLock& lock, const WaitSet& wait);
int dispatch_session_lock(SessionLock& lock);
void register_session_lock(lua_State* lua);

}
