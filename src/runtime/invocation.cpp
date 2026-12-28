#include "../lua/services.hpp"
#include "../gui/gui.hpp"
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <system_error>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace hyprworks::lua {

constexpr std::size_t max_script_bytes = 4 * 1024 * 1024;

Reload::Reload(const std::string& entry)
    : directory(std::filesystem::weakly_canonical(std::filesystem::path(entry).parent_path()).string()) {
    track(entry);
}

void Reload::track(std::string file) {
    if (std::ranges::contains(files, file)) return;
    if (files.size() == host::FileWatch::max_targets)
        throw std::runtime_error(file + ": reload watch target limit reached (" + std::to_string(files.size()) + ")");
    if (auto watched = watch.add(file); !watched)
        throw std::runtime_error(file + ": " + watched.error());
    files.push_back(std::move(file));
}

namespace {
int search_configuration_module(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    lua_settop(lua, 1);
    lua_pushvalue(lua, lua_upvalueindex(1));
    lua_pushvalue(lua, 1);
    lua_call(lua, 1, 2);
    if (lua_isfunction(lua, -2) && lua_type(lua, -1) == LUA_TSTRING) {
        auto& reload = *state.reload;
        const auto path = std::filesystem::absolute(check_view(lua, -1));
        const auto resolved = std::filesystem::weakly_canonical(path);
        const std::filesystem::path root(reload.directory);
        if (std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end()).first == root.end())
            reload.track(path.string());
    }
    return 2;
}

int quit(lua_State* lua) {
    const auto code = check_integer(lua, 1);
    luaL_argcheck(lua, code >= 0 && code <= 255, 1, "exit code must be between 0 and 255");
    auto& state = invocation(lua);
    state.exit_code = static_cast<int>(code);
    state.requests.fetch_or(SignalSource::quit, std::memory_order_release);
    return 0;
}

int reload(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (reload_blocked(state))
        return luaL_error(lua, "cannot reload an active session locker or pinentry connection");
    state.requests.fetch_or(SignalSource::reload, std::memory_order_release);
    wake(state);
    return 0;
}

int open_module(lua_State* lua) {
    lua_createtable(lua, 0, 3);
    string_field(lua, "version", HYPRWORKS_VERSION);
    lua_pushcfunction(lua, guarded<quit>);
    lua_setfield(lua, -2, "quit");
    lua_pushcfunction(lua, guarded<reload>); lua_setfield(lua, -2, "reload");
    register_operations(lua);
    register_host(lua);
    register_filesystem(lua);
    register_dbus(lua);
    lua_createtable(lua, 0, 2);
    register_workspaces(lua);
    register_windows(lua);
    register_commands(lua);
    register_shortcuts(lua);
    lua_setfield(lua, -2, "hyprland");
    register_upower(lua);
    register_connectivity(lua);
    register_keyring(lua);
    register_logind(lua);
    register_power_profiles(lua);
    register_storage(lua);
    register_brightness(lua);
    register_audio(lua);
    register_mpris(lua);
    register_notifications(lua);
    register_tray(lua);
    register_desktop(lua);
    register_gsettings(lua);
    register_system(lua);
    register_polkit(lua);
    register_pinentry(lua);
    open_gui(lua);
    return 1;
}

void interrupt_hook(lua_State* lua, lua_Debug*) {
    auto& state = invocation(lua);
    if (state.signals && state.signals->pending.load(std::memory_order_relaxed) && read_signals(state))
        luaL_error(lua, "cannot read runtime signal descriptor");
    if (reload_blocked(state))
        state.requests.fetch_and(~SignalSource::reload, std::memory_order_acq_rel);
    if (state.closing || state.requests.load(std::memory_order_relaxed)) {
        lua_pushlightuserdata(lua, &interrupted);
        lua_error(lua);
    }
}

void compile_entry(lua_State* lua, const std::string& filename) {
    auto source = host::read_file(filename, max_script_bytes);
    if (!source) throw std::runtime_error(filename + ": " + source.error());
    if (source->starts_with("\xef\xbb\xbf")) source->erase(0, 3);
    if (source->starts_with('#')) {
        const auto end = source->find('\n');
        std::fill_n(source->begin(), end == std::string::npos ? source->size() : end, ' ');
    }
    if (luaL_loadbufferx(lua, source->data(), source->size(), ("@" + filename).c_str(), "t") != LUA_OK)
        throw std::runtime_error(error_message(lua));
}

int execute_entry(lua_State* lua, const std::string& path, const std::string& module_path,
    std::span<const std::string> arguments) {
    luaL_openlibs(lua);
    lua_getglobal(lua, "package");
    lua_getfield(lua, -1, "preload");
    lua_pushcfunction(lua, open_module);
    lua_setfield(lua, -2, "hyprworks");
    lua_pop(lua, 1);
    lua_pushlstring(lua, module_path.data(), module_path.size());
    lua_getfield(lua, -2, "path");
    lua_concat(lua, 2);
    lua_setfield(lua, -2, "path");
    if (invocation(lua).reload) {
        lua_getfield(lua, -1, "searchers");
        lua_rawgeti(lua, -1, 2);
        lua_pushcclosure(lua, guarded<search_configuration_module>, 1);
        lua_rawseti(lua, -2, 2);
        lua_pop(lua, 1);
    }
    lua_pop(lua, 1);
    lua_createtable(lua, static_cast<int>(arguments.size()), 1);
    lua_pushlstring(lua, path.data(), path.size());
    lua_rawseti(lua, -2, 0);
    lua_Integer index = 1;
    for (const auto& argument : arguments) {
        lua_pushlstring(lua, argument.data(), argument.size());
        lua_rawseti(lua, -2, index++);
    }
    lua_setglobal(lua, "arg");
    lua_call(lua, 0, 0);
    return 0;
}

std::expected<void, std::string> check_sources(const std::string& entry, std::span<const std::string> modules) {
    try {
        std::unique_ptr<lua_State, decltype(&lua_close)> lua(luaL_newstate(), lua_close);
        if (!lua) return std::unexpected("cannot allocate Lua state");
        compile_entry(lua.get(), entry);
        for (const auto& module : modules) {
            lua_pop(lua.get(), 1);
            std::error_code error;
            if (!std::filesystem::is_regular_file(module, error))
                return std::unexpected(module + ": " + (error ? error.message() : "file is not regular"));
            if (luaL_loadfile(lua.get(), module.c_str()) != LUA_OK)
                return std::unexpected(error_message(lua.get()));
        }
        return {};
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

}

std::expected<void, std::string> check_entry(const std::string& entry_file) {
    return check_sources(entry_file, {});
}

std::expected<void, std::string> Reload::preflight() {
    if (rearm) {
        watch.stop();
        rearm = false;
        for (const auto& file : files) {
            std::filesystem::path target(file);
            for (;;) {
                const auto result = watch.add(target.native());
                if (result) {
                    std::error_code error;
                    if (target.native() != file && std::filesystem::is_directory(target, error))
                        deadline = host::Clock::now() + std::chrono::milliseconds(50);
                    break;
                }
                rearm = true;
                target = target.parent_path();
                std::error_code error;
                if (target == target.root_path() || std::filesystem::is_directory(target, error)) {
                    deadline = host::Clock::now() + std::chrono::seconds(1);
                    return std::unexpected(file + ": " + result.error());
                }
            }
        }
    }
    return check_sources(files.front(), std::span(files).subspan(1));
}

InvocationState::InvocationState() = default;
InvocationState::~InvocationState() = default;

Invocation::Invocation(EventLoop loop, SignalSource* signals) : state_(std::make_unique<InvocationState>()) {
    state_->loop = loop;
    if (signals) {
        const int flags = fcntl(signals->fd, F_GETFL);
        if (flags < 0 || !(flags & O_NONBLOCK)) throw std::invalid_argument("signal descriptor must be nonblocking");
    }
    state_->signals = signals;
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    static_assert(sizeof(lua_Integer) >= sizeof(std::int64_t));
    state_->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (state_->wake_fd < 0)
        throw std::system_error(errno, std::generic_category(), "invocation wake descriptor");
}

Invocation::~Invocation() {
    close();
    ::close(state_->wake_fd);
}

bool Invocation::reload_requested() const noexcept {
    const auto requests = state_->requests.load(std::memory_order_acquire);
    return (requests & SignalSource::reload) && !(requests & SignalSource::quit);
}

std::expected<void, std::string> Invocation::load(const std::string& entry_file, std::span<const std::string> arguments, bool watch) {
    auto& state = *state_;
    if (state.loaded || state.closing)
        return std::unexpected("an invocation can load only one entry script");
    if (entry_file.empty() || entry_file.contains('\0') || arguments.size() > 4096)
        return std::unexpected("invalid entry path or too many script arguments");
    try {
        const auto path = std::filesystem::absolute(entry_file);
        if (watch) state.reload = std::make_unique<Reload>(path.native());
        state.lua = luaL_newstate();
        if (!state.lua) throw std::runtime_error("cannot allocate Lua state");
        *static_cast<RuntimeContext**>(lua_getextraspace(state.lua)) = &state;
        lua_pushcfunction(state.lua, traceback);
        compile_entry(state.lua, path.native());
        if (state.loop == EventLoop::gui && !start_gui(state)) {
            state.loaded = true;
            return {};
        }
        const auto module_path = path.parent_path().string() + "/?.lua;" + path.parent_path().string() + "/?/init.lua;";
        lua_sethook(state.lua, interrupt_hook, LUA_MASKCOUNT, 10000);
        const int status = protected_call(state.lua, [&](lua_State* lua) {
            return execute_entry(lua, path.native(), module_path, arguments);
        }, 0, 1, 1);
        if (status < 0 && lua_touserdata(state.lua, -1) != &interrupted)
            throw std::runtime_error(error_message(state.lua));
        lua_settop(state.lua, 0);
        state.loaded = true;
        return {};
    } catch (const std::exception& error) {
        close();
        return std::unexpected(error.what());
    }
}

int Invocation::exit_code() const noexcept { return state_->exit_code; }

}
