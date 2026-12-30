#include "host.hpp"
#include "../native/file_watch.hpp"
#include "../native/system.hpp"
#include "callback.hpp"

#include <algorithm>
#include <functional>
#include <utility>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <limits>
#include <memory>
#include <system_error>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <systemd/sd-daemon.h>
#include <unistd.h>

namespace hyprworks::lua {

constexpr int max_file_bytes = 16 * 1024 * 1024;
constexpr std::size_t string_pressure = 3 * max_file_bytes;
constexpr std::size_t reclaim_size = 256 * 1024;

namespace {

void collect_strings(lua_State* lua, InvocationState& state, std::size_t incoming) {
    const auto& used = state.external_string_bytes;
    if (used + incoming < string_pressure) {
        lua_gc(lua, LUA_GCSTEP, incoming);
        return;
    }

    auto& limit = state.string_gc_limit;
    auto heap = static_cast<std::size_t>(lua_gc(lua, LUA_GCCOUNT)) * 1024;
    const bool collect = used + heap + incoming >= limit;
    if (collect) {
        lua_gc(lua, LUA_GCCOLLECT);
        heap = static_cast<std::size_t>(lua_gc(lua, LUA_GCCOUNT)) * 1024;
    }
    const auto growth = std::min(2 * heap, string_pressure + incoming);
    const auto next = used + std::max<std::size_t>(max_file_bytes, heap + incoming + growth);
    limit = collect ? next : std::min(limit, next);
    if (!collect && used < string_pressure) lua_gc(lua, LUA_GCSTEP, incoming);
}

constexpr char file_copies[] = "hyprworks.file_copies";

bool same_bytes(std::string_view bytes, std::string_view previous, std::size_t& mismatch) {
    if (bytes.size() != previous.size() || !bytes.ends_with(previous.substr(previous.size() - 8))) return false;
    constexpr std::size_t block = 64 * 1024;
    if (mismatch < bytes.size() && bytes.substr(mismatch, block) != previous.substr(mismatch, block)) return false;
    for (std::size_t offset = 0; offset < bytes.size(); offset += block) {
        if (offset == mismatch) continue;
        if (bytes.substr(offset, block) != previous.substr(offset, block)) {
            mismatch = offset;
            return false;
        }
    }
    return true;
}

bool reuse_copy(lua_State* lua, InvocationState& state, int slot, std::string_view bytes) {
    const int top = lua_gettop(lua);
    if (lua_getfield(lua, LUA_REGISTRYINDEX, file_copies) == LUA_TTABLE &&
        lua_rawgeti(lua, -1, slot) == LUA_TTABLE) {
        lua_rawgeti(lua, -1, 1);
        const auto previous = check_view(lua, -1);
        if (same_bytes(bytes, previous, state.file_mismatch)) {
            collect_strings(lua, state, 0);
            lua_replace(lua, top + 1);
            lua_pop(lua, 1);
            return true;
        }
    }
    lua_settop(lua, top);
    return false;
}

void remember_copy(lua_State* lua, int slot) {
    if (!luaL_getsubtable(lua, LUA_REGISTRYINDEX, file_copies)) {
        lua_createtable(lua, 0, 1);
        lua_pushliteral(lua, "v"); lua_setfield(lua, -2, "__mode");
        lua_setmetatable(lua, -2);
    }
    lua_createtable(lua, 1, 0);
    lua_pushvalue(lua, -3);
    lua_rawseti(lua, -2, 1);
    lua_rawseti(lua, -2, slot);
    lua_pop(lua, 1);
}

}

void push_bytes(lua_State* lua, std::string&& bytes, std::string_view path) {
    auto& state = invocation(lua);
    auto& used = state.external_string_bytes;
    if (bytes.size() <= LUAL_BUFFERSIZE || bytes.capacity() > max_file_bytes) {
        lua_pushlstring(lua, bytes.data(), bytes.size());
        return;
    }
    std::optional<int> slot;
    if (lua_gc(lua, LUA_GCISRUNNING) > 0) {
        if (used >= string_pressure && !path.empty()) {
            slot = static_cast<int>(std::hash<std::string_view>{}(path) % 64) + 1;
            if (reuse_copy(lua, state, *slot, bytes)) return;
        }
        collect_strings(lua, state, bytes.capacity());
    }
    if (used >= string_pressure) {
        lua_pushlstring(lua, bytes.data(), bytes.size());
        if (slot) remember_copy(lua, *slot);
        return;
    }
    struct Storage {
        std::string bytes;
        InvocationState& state;
    };
    auto* storage = new Storage{std::move(bytes), state};
    used += storage->bytes.capacity();
    if (storage->bytes.size() >= reclaim_size) state.last_large_string = host::Clock::now();
    lua_pushexternalstring(lua, storage->bytes.data(), storage->bytes.size(), [](void* owner, void*, std::size_t, std::size_t) -> void* {
        auto* storage = static_cast<Storage*>(owner);
        auto size = storage->bytes.size();
        if (size >= reclaim_size && host::Clock::now() - storage->state.last_large_string >= std::chrono::milliseconds(250)) {
            const auto page = static_cast<std::size_t>(getpagesize());
            void* data = storage->bytes.data();
            if (std::align(page, page, data, size))
                (void)madvise(data, size - size % page, MADV_FREE);
        }
        storage->state.external_string_bytes -= storage->bytes.capacity();
        delete storage;
        return nullptr;
    }, storage);
}

namespace {

constexpr char timer_metatable[] = "hyprworks.timer";
constexpr char process_metatable[] = "hyprworks.process";
constexpr char watch_metatable[] = "hyprworks.watch";

int ready(lua_State* lua) {
    const auto result = sd_notify(0, "READY=1");
    if (result < 0) throw std::system_error(-result, std::generic_category(), "announce service readiness");
    lua_pushboolean(lua, true);
    return 1;
}

int monotonic(lua_State* lua) {
    lua_pushnumber(lua, std::chrono::duration<double>(host::Clock::now().time_since_epoch()).count());
    return 1;
}

void arm_clock_change(int fd) {
    itimerspec timer{};
    timer.it_value.tv_sec = std::numeric_limits<time_t>::max();
    if (timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &timer, nullptr) < 0)
        throw std::system_error(errno, std::generic_category(), "arm clock change notification");
}

int on_clock_change(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    state.clock_pending = replace_callback(lua, 1, state.on_clock_change, state.closing);
    if (state.on_clock_change < 0) {
        if (state.clock_fd >= 0) close(std::exchange(state.clock_fd, -1));
        state.timezone_watch.stop();
    } else if (state.clock_fd < 0) {
        state.clock_fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
        try {
            if (state.clock_fd < 0) throw std::system_error(errno, std::generic_category(), "watch clock changes");
            arm_clock_change(state.clock_fd);
            const auto watched = state.timezone_watch.start("/etc/localtime");
            if (!watched) throw std::runtime_error(watched.error());
        } catch (...) {
            if (state.clock_fd >= 0) close(std::exchange(state.clock_fd, -1));
            state.timezone_watch.stop();
            unref(lua, state.on_clock_change); state.clock_pending = false;
            throw;
        }
    }
    lua_pushboolean(lua, true);
    return 1;
}

TimerBinding& timer_handle(lua_State* lua) {
    auto& binding = **static_cast<std::shared_ptr<TimerBinding>*>(luaL_checkudata(lua, 1, timer_metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    return binding;
}

ProcessBinding& process_handle(lua_State* lua) {
    auto& binding = **static_cast<std::shared_ptr<ProcessBinding>*>(luaL_checkudata(lua, 1, process_metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    return binding;
}

WatchBinding& watch_handle(lua_State* lua) {
    auto& binding = **static_cast<std::shared_ptr<WatchBinding>*>(luaL_checkudata(lua, 1, watch_metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    return binding;
}

host::Timer read_timer(lua_State* lua, int delay) {
    const auto milliseconds = check_integer(lua, delay);
    if (!lua_isnoneornil(lua, 3)) luaL_checktype(lua, 3, LUA_TBOOLEAN);
    host::Timer timer;
    if (!timer.start(std::chrono::milliseconds(milliseconds), lua_toboolean(lua, 3)))
        luaL_argerror(lua, delay, "invalid timer interval");
    return timer;
}

int timer_open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    const auto timer = read_timer(lua, 1);
    auto& slot = vacant_slot(state.timers);
    auto binding = std::make_shared<TimerBinding>();
    binding->timer = timer;
    return open_active(lua, slot, binding, timer_metatable, &binding->callback);
}

int timer_start(lua_State* lua) {
    auto& binding = timer_handle(lua);
    const auto timer = read_timer(lua, 2);
    if (resume_handle(lua, invocation(lua).timers, binding) < 0) return -1;
    binding.timer = timer;
    ++binding.generation;
    lua_pushboolean(lua, true); return 1;
}

int timer_stop(lua_State* lua) {
    auto& binding = timer_handle(lua);
    binding.timer.stop(); ++binding.generation;
    return 0;
}

int timer_close(lua_State* lua) {
    auto& binding = timer_handle(lua);
    binding.timer.stop(); ++binding.generation;
    untrack(lua, invocation(lua).timers, binding);
    unref(lua, binding.callback);
    return 0;
}

int timer_callback(lua_State* lua) {
    auto& binding = timer_handle(lua);
    replace_callback(lua, 2, binding.callback, binding.closed); return 0;
}

void parse_arguments(lua_State* lua, int argument, std::vector<std::string>& arguments) {
    luaL_checktype(lua, argument, LUA_TTABLE);
    const auto size = lua_rawlen(lua, argument);
    luaL_argcheck(lua, size > 0 && size <= 256, argument, "expected 1..256 process arguments");
    arguments.reserve(size);
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < size; ++i) {
        lua_rawgeti(lua, argument, static_cast<lua_Integer>(i + 1));
        const auto value = check_view(lua, -1);
        if (!i && value.empty()) luaL_error(lua, "expected a nonempty executable");
        if (value.contains('\0')) luaL_error(lua, "process arguments cannot contain NUL");
        if (value.size() > 65536 || (bytes += value.size() + 1) > 1024 * 1024)
            luaL_error(lua, "process argument budget exceeded");
        arguments.emplace_back(value);
        lua_pop(lua, 1);
    }
}

void parse_process_options(lua_State* lua, int argument, host::ProcessOptions& options) {
    luaL_checktype(lua, argument, LUA_TTABLE);
    text_field(lua, argument, "directory", options.directory);
    options.timeout = std::chrono::milliseconds(integer_field(lua, argument, "timeout", std::nullopt, 0, 86'400'000));
    options.output_limit = static_cast<std::size_t>(integer_field(lua, argument, "output_limit", std::nullopt, 0, 16 * 1024 * 1024));
    options.input_limit = static_cast<std::size_t>(integer_field(lua, argument, "input_limit", 65536, 1, 1024 * 1024));
    field(lua, argument, "pty");
    if (!lua_isnil(lua, -1)) {
        luaL_checktype(lua, -1, LUA_TTABLE);
        auto& term = options.terminal.emplace();
        term.rows = static_cast<unsigned short>(integer_field(lua, -1, "rows", term.rows, 1, 65535));
        term.columns = static_cast<unsigned short>(integer_field(lua, -1, "columns", term.columns, 1, 65535));
        term.raw = boolean_field(lua, -1, "raw", false);
        term.echo = boolean_field(lua, -1, "echo", !term.raw);
    } else {
        text_field(lua, argument, "stdin_file", options.stdin_file);
        text_field(lua, argument, "stdout_file", options.stdout_file);
        text_field(lua, argument, "stderr_file", options.stderr_file);
    }
    lua_pop(lua, 1);
    field(lua, argument, "env");
    if (!lua_isnil(lua, -1)) {
        luaL_checktype(lua, -1, LUA_TTABLE);
        std::size_t bytes = 0;
        lua_pushnil(lua);
        while (lua_next(lua, -2)) {
            const auto key = check_view(lua, -2);
            const auto value = check_view(lua, -1);
            if (key.empty() || key.contains('=') || key.contains('\0') || value.contains('\0'))
                luaL_error(lua, "invalid process environment");
            if (options.environment.size() == 128 || key.size() > 255 || value.size() > 65536 ||
                (bytes += key.size() + value.size() + 2) > 1024 * 1024)
                luaL_error(lua, "process environment exceeds budget");
            options.environment.emplace_back(key, value);
            lua_pop(lua, 1);
        }
    }
    lua_pop(lua, 1);
}

void process_output_fields(lua_State* lua, const host::ProcessResult& result, lua_Integer generation) {
    const int table = lua_gettop(lua), handle = table - 1;
    if (!luaL_getsubtable(lua, LUA_REGISTRYINDEX, "hyprworks.process_outputs")) {
        lua_createtable(lua, 0, 1);
        lua_pushliteral(lua, "kv"); lua_setfield(lua, -2, "__mode");
        lua_setmetatable(lua, -2);
    }
    lua_pushvalue(lua, handle);
    bool current = false;
    if (lua_rawget(lua, -2) == LUA_TTABLE) {
        lua_rawgeti(lua, -1, 1);
        current = lua_tointeger(lua, -1) == generation;
        lua_pop(lua, 1);
    }
    if (!current) {
        lua_pop(lua, 1);
        lua_createtable(lua, 3, 0);
        lua_pushinteger(lua, generation); lua_rawseti(lua, -2, 1);
        lua_pushlstring(lua, result.stdout_text.data(), result.stdout_text.size()); lua_rawseti(lua, -2, 2);
        lua_pushlstring(lua, result.stderr_text.data(), result.stderr_text.size()); lua_rawseti(lua, -2, 3);
        lua_pushvalue(lua, handle); lua_pushvalue(lua, -2); lua_rawset(lua, -4);
    }
    lua_rawgeti(lua, -1, 2); lua_setfield(lua, table, "stdout");
    lua_rawgeti(lua, -1, 3); lua_setfield(lua, table, "stderr");
    lua_pop(lua, 2);
}

void push_process_result(lua_State* lua, const std::optional<host::ProcessResult>& result, std::uint64_t generation) {
    if (!result) { lua_pushnil(lua); return; }
    static const char* outcomes[] = {"exited", "signalled", "cancelled", "timed_out", "failed"};
    lua_createtable(lua, 0, 7);
    lua_pushstring(lua, outcomes[static_cast<unsigned>(result->outcome)]); lua_setfield(lua, -2, "outcome");
    lua_pushinteger(lua, result->exit_code); lua_setfield(lua, -2, "exit_code");
    lua_pushinteger(lua, result->signal); lua_setfield(lua, -2, "signal");
    lua_pushboolean(lua, result->truncated); lua_setfield(lua, -2, "truncated");
    lua_pushinteger(lua, static_cast<lua_Integer>(result->stdin_discarded)); lua_setfield(lua, -2, "stdin_discarded");
    if (result->stdout_text.size() > LUAL_BUFFERSIZE || result->stderr_text.size() > LUAL_BUFFERSIZE)
        process_output_fields(lua, *result, static_cast<lua_Integer>(generation));
    else {
        string_field(lua, "stdout", result->stdout_text); string_field(lua, "stderr", result->stderr_text);
    }
    if (!result->error.empty()) string_field(lua, "error", result->error);
}

int process_open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    std::vector<std::string> arguments;
    host::ProcessOptions options;
    lua_settop(lua, 2);
    lua_pushvalue(lua, 1);
    lua_pushvalue(lua, 2);
    if (protected_call(lua, [&](lua_State* lua) { parse_arguments(lua, 2, arguments); parse_process_options(lua, 3, options); return 0; }, 0, 0, 2) < 0) return -1;
    auto& slot = vacant_slot(state.processes);
    auto binding = std::make_shared<ProcessBinding>();
    const auto result = binding->child->start(arguments, options);
    if (!result) return operation_result(lua, result);
    return open_active(lua, slot, binding, process_metatable);
}

int process_start(lua_State* lua) {
    auto& binding = process_handle(lua);
    const auto generation = binding.generation;
    std::vector<std::string> arguments;
    host::ProcessOptions options;
    lua_settop(lua, 3);
    lua_pushvalue(lua, 2);
    lua_pushvalue(lua, 3);
    if (protected_call(lua, [&](lua_State* lua) { parse_arguments(lua, 2, arguments); parse_process_options(lua, 3, options); return 0; }, 0, 0, 2) < 0) return -1;
    if (binding.generation != generation) throw std::runtime_error("process changed while parsing options");
    const bool closed = binding.closed;
    if (closed && std::ranges::any_of(invocation(lua).processes, [&](const auto& p) { return p.get() == &binding; }))
        throw std::runtime_error("process is still draining");
    if (binding.child->running()) throw std::runtime_error("process is already running");
    auto child = std::make_shared<host::Process>();
    if (resume_handle(lua, invocation(lua).processes, binding) < 0) return -1;
    const auto result = child->start(arguments, options);
    if (result) {
        binding.child = std::move(child);
        binding.exit_pending = binding.drain_pending = false;
        binding.delivered = {}; binding.chunks = {}; ++binding.generation;
    } else if (closed) untrack(lua, invocation(lua).processes, binding);
    return operation_result(lua, result);
}

int process_result(lua_State* lua) {
    const auto& binding = process_handle(lua);
    const auto child = binding.child;
    const auto generation = binding.generation;
    lua_pushvalue(lua, 1);
    return protected_call(lua, [&](lua_State* lua) { push_process_result(lua, child->result(), generation); return 1; }, 1, 0, 1);
}

int process_running(lua_State* lua) {
    lua_pushboolean(lua, process_handle(lua).child->running()); return 1;
}

int process_callback(lua_State* lua) {
    auto& binding = process_handle(lua);
    binding.exit_pending = replace_callback(lua, 2, binding.on_exit, binding.closed) && binding.child->result();
    return 0;
}

int process_close(lua_State* lua) {
    auto& binding = process_handle(lua);
    const auto cancelled = binding.child->cancel();
    binding.exit_pending = binding.drain_pending = false; ++binding.generation;
    binding.chunks = {};
    if (binding.child->running()) {
        binding.closed = true;
        unref(lua, binding.handle);
    } else untrack(lua, invocation(lua).processes, binding);
    unref(lua, binding.on_exit); unref(lua, binding.on_output); unref(lua, binding.on_drain);
    return operation_result(lua, cancelled);
}

int on_output(lua_State* lua) {
    auto& binding = process_handle(lua);
    if (!replace_callback(lua, 2, binding.on_output, binding.closed)) binding.chunks = {};
    return 0;
}
int on_drain(lua_State* lua) {
    auto& binding = process_handle(lua);
    replace_callback(lua, 2, binding.on_drain, binding.closed); return 0;
}
int process_write(lua_State* lua) {
    const auto data = check_view(lua, 2);
    const auto result = process_handle(lua).child->write(data);
    if (!result) return operation_error(lua, result.error());
    lua_pushinteger(lua, static_cast<lua_Integer>(*result));
    lua_pushnil(lua);
    return 2;
}
int close_input(lua_State* lua) { return operation_result(lua, process_handle(lua).child->close_input()); }
int process_hangup(lua_State* lua) {
    auto& binding = process_handle(lua);
    const auto queued = binding.child->queued();
    const auto result = binding.child->hangup();
    if (result && queued) binding.drain_pending = true;
    return operation_result(lua, result);
}
int process_resize(lua_State* lua) {
    const auto rows = check_integer(lua, 2), columns = check_integer(lua, 3);
    luaL_argcheck(lua, rows > 0 && rows <= 65535 && columns > 0 && columns <= 65535, 2, "invalid terminal dimensions");
    return operation_result(lua, process_handle(lua).child->resize(static_cast<unsigned short>(rows), static_cast<unsigned short>(columns)));
}
int process_signal(lua_State* lua) {
    const auto n = check_integer(lua, 2);
    luaL_argcheck(lua, n > 0 && n < NSIG, 2, "invalid signal");
    return operation_result(lua, process_handle(lua).child->signal(static_cast<int>(n)));
}
int read_output(lua_State* lua) {
    static const char* streams[] = {"stdout", "stderr", nullptr};
    const bool error = check_option(lua, 2, streams) == 1;
    const auto offset = check_integer(lua, 3), limit = check_integer(lua, 4);
    luaL_argcheck(lua, offset >= 0 && limit >= 0 && limit <= 65536, 3, "invalid output range");
    const auto& child = process_handle(lua).child;
    luaL_argcheck(lua, static_cast<std::size_t>(offset) <= child->output(error).size(), 3, "offset exceeds stream size");
    return protected_call(lua, [child, error, offset, limit](lua_State* lua) {
        const auto chunk = child->output(error).substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(limit));
        lua_pushlstring(lua, chunk.data(), chunk.size()); return 1;
    }, 1);
}

int launch_application(lua_State* lua) {
    if (invocation(lua).closing) return luaL_error(lua, "invocation is shutting down");
    const auto name = check_view(lua, 1);
    std::vector<std::string> arguments;
    std::string directory;
    lua_settop(lua, 3);
    lua_pushvalue(lua, 2);
    lua_pushvalue(lua, 3);
    if (protected_call(lua, [&](lua_State* lua) {
        parse_arguments(lua, 2, arguments);
        if (!lua_isnil(lua, 3)) {
            const auto value = check_view(lua, 3);
            if (value.size() > 16384 || value.contains('\0')) luaL_error(lua, "directory is too long or contains NUL");
            directory = value;
        }
        return 0;
    }, 0, 0, 2) < 0) return -1;
    system::scope_command(name, arguments);
    return operation_result(lua, host::launch(arguments, directory));
}

std::string_view file_path(lua_State* lua, int index) {
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    const auto path = check_view(lua, index);
    luaL_argcheck(lua, path.size() <= 16384, index, "path exceeds 16 KiB");
    return path;
}

int read_file(lua_State* lua) {
    const auto path = file_path(lua, 1);
    const auto limit = check_integer(lua, 2);
    luaL_argcheck(lua, limit >= 0 && limit <= max_file_bytes, 2, "read limit must be 0..16 MiB");
    auto result = host::read_file(std::string(path), static_cast<std::size_t>(limit));
    if (!result) return operation_error(lua, result.error());
    return protected_call(lua, [&](lua_State* lua) { push_bytes(lua, std::move(*result), path); return 1; }, 2);
}

template<bool directory>
int temporary(lua_State* lua) {
    const auto result = host::temporary(std::string(file_path(lua, 1)), directory);
    if (!result) return operation_error(lua, result.error());
    const int status = protected_call(lua, [&](lua_State* lua) { lua_pushstring(lua, result->c_str()); return 1; }, 2);
    if (status < 0) { if (directory) rmdir(result->c_str()); else unlink(result->c_str()); }
    return status;
}
int make_directory(lua_State* lua) {
    return operation_result(lua, host::make_directory(std::string(file_path(lua, 1))));
}
template<bool replace>
int write_file(lua_State* lua) {
    const auto path = file_path(lua, 1);
    const auto contents = check_view(lua, 2);
    return operation_result(lua, host::write_file(std::string(path), contents, replace));
}

constexpr char lock_type[] = "hyprworks.file_lock";
int close_lock(lua_State* lua) {
    static_cast<host::FileLock*>(luaL_checkudata(lua, 1, lock_type))->release();
    return 0;
}
int gc_lock(lua_State* lua) {
    auto* lock = static_cast<host::FileLock*>(luaL_checkudata(lua, 1, lock_type));
    lua_pushnil(lua); lua_setmetatable(lua, 1);
    std::destroy_at(lock); return 0;
}
int lock_file(lua_State* lua) {
    const auto path = file_path(lua, 1);
    auto* lock = new (lua_newuserdatauv(lua, sizeof(host::FileLock), 0)) host::FileLock();
    luaL_setmetatable(lua, lock_type);
    const auto result = lock->acquire(std::string(path));
    if (result) return 1;
    return operation_error(lua, result.error());
}

int update_file(lua_State* lua) {
    const auto name = file_path(lua, 1);
    const auto limit = check_integer(lua, 2);
    luaL_argcheck(lua, limit >= 0 && limit <= max_file_bytes, 2, "file limit must be 0..16 MiB");
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    lua_pushvalue(lua, 3);
    const auto path = std::filesystem::absolute(name).string();
    host::FileLock lock;
    if (auto held = lock.acquire(path + ".lock"); !held) throw std::runtime_error(held.error());
    auto current = host::read_file(path, static_cast<std::size_t>(limit));
    if (!current) throw std::runtime_error(current.error());
    if (protected_call(lua, [&](lua_State* lua) {
        push_bytes(lua, std::move(*current), name);
        lua_insert(lua, 2);
        lua_pushvalue(lua, 2);
        lua_call(lua, 1, 1);
        if (!lua_isnil(lua, -1)) luaL_checktype(lua, -1, LUA_TSTRING);
        return 2;
    }, 2, 0, 1) < 0) return -1;
    std::size_t n = 0;
    const char* bytes = lua_tolstring(lua, -1, &n);
    if (n > static_cast<std::size_t>(limit)) throw std::runtime_error("edited file exceeds limit");
    const bool changed = bytes && bytes != lua_tostring(lua, -2) && !lua_rawequal(lua, -1, -2);
    if (changed) {
        host::AtomicFileWriter file(path);
        file.append({bytes, n}); file.commit(true);
    }
    lua_pushboolean(lua, changed); return 1;
}
}

void FileWatches::read(int queued) {
    const bool overflow = host::read_file_events(fd, [&](int descriptor, std::string_view name, bool invalidated) {
        for (const auto& watch : slots) {
            if (!watch || watch->descriptor != descriptor) continue;
            if (invalidated) {
                watch->detach();
                watch->pending.invalidated = watch->pending.changed = true;
            } else if (watch->name.empty() || watch->name == name) watch->pending.changed = true;
        }
        if (invalidated) inotify_rm_watch(fd, descriptor);
    }, queued);
    if (overflow) for (const auto& watch : slots) {
        if (!watch || watch->descriptor < 0) continue;
        watch->pending.overflow = watch->pending.changed = true;
        const int current = inotify_add_watch(fd, watch->parent.c_str(), host::directory_events);
        if (current == watch->descriptor) continue;
        release(current);
        release(watch->detach());
        watch->pending.invalidated = true;
    }
    if (fd >= 0 && std::ranges::none_of(slots, [](const auto& watch) { return watch && watch->descriptor >= 0; }))
        close(std::exchange(fd, -1));
}

void FileWatches::release(int descriptor) noexcept {
    if (descriptor < 0) return;
    bool active = false;
    for (const auto& watch : slots) if (watch && watch->descriptor >= 0) {
        if (watch->descriptor == descriptor) return;
        active = true;
    }
    if (active) inotify_rm_watch(fd, descriptor);
    else close(std::exchange(fd, -1));
}

void FileWatches::start(WatchBinding& binding, std::string_view path, bool directory) {
    if (path.empty() || path.contains('\0')) throw std::runtime_error("invalid file path");
    const auto target = std::filesystem::absolute(path);
    auto parent = directory ? target.string() : target.parent_path().string();
    auto name = directory ? std::string{} : target.filename().string();
    if (fd >= 0) {
        int queued = 0;
        if (ioctl(fd, FIONREAD, &queued) < 0) throw std::system_error(errno, std::generic_category(), "inspect file watch");
        if (queued > 0) read(queued);
    }
    const int descriptor = host::watch_directory(fd, parent.c_str());
    release(std::exchange(binding.descriptor, descriptor));
    binding.parent = std::move(parent);
    binding.name = std::move(name);
    binding.pending = {};
    ++binding.generation;
}

namespace {

int watch_open(lua_State* lua) {
    auto& state = invocation(lua);
    const auto path = file_path(lua, 1);
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    if (!lua_isnoneornil(lua, 3)) luaL_checktype(lua, 3, LUA_TBOOLEAN);
    const bool directory = lua_toboolean(lua, 3);
    auto& slot = vacant_slot(state.watches.slots);
    auto watch = std::make_shared<WatchBinding>();
    if (open_active(lua, slot, watch, watch_metatable, &watch->callback) < 0) return -1;
    try {
        state.watches.start(*watch, path, directory);
    } catch (...) {
        untrack(lua, state.watches.slots, *watch);
        unref(lua, watch->callback);
        throw;
    }
    return 1;
}

int watch_close(lua_State* lua) {
    auto& binding = watch_handle(lua);
    auto& watches = invocation(lua).watches;
    untrack(lua, watches.slots, binding);
    watches.release(binding.detach());
    binding.pending = {};
    ++binding.generation;
    unref(lua, binding.callback); return 0;
}

int watch_start(lua_State* lua) {
    auto& binding = watch_handle(lua);
    const auto path = file_path(lua, 2);
    if (!lua_isnoneornil(lua, 3)) luaL_checktype(lua, 3, LUA_TBOOLEAN);
    const bool closed = binding.closed;
    auto& watches = invocation(lua).watches;
    if (resume_handle(lua, watches.slots, binding) < 0) return -1;
    try {
        watches.start(binding, path, lua_toboolean(lua, 3));
    } catch (...) {
        if (closed) untrack(lua, watches.slots, binding);
        throw;
    }
    return operation_result(lua, {});
}

int watch_callback(lua_State* lua) {
    auto& binding = watch_handle(lua);
    replace_callback(lua, 2, binding.callback, binding.closed); return 0;
}

}

void read_clock_change(InvocationState& state) {
    std::uint64_t ticks;
    ssize_t count;
    do { count = read(state.clock_fd, &ticks, sizeof(ticks)); } while (count < 0 && errno == EINTR);
    if (count < 0 && errno == EAGAIN) return;
    if (count < 0 && errno != ECANCELED)
        throw std::system_error(errno, std::generic_category(), "read clock change notification");
    arm_clock_change(state.clock_fd);
    state.clock_pending = true;
}

int dispatch_utilities(InvocationState& state, host::Clock::time_point now) {
    auto* lua = state.lua;
    if (std::exchange(state.clock_pending, false) && state.on_clock_change >= 0 &&
        !state.requests.load(std::memory_order_relaxed)) {
        tzset();
        if (call_no_args(lua, state.on_clock_change) < 0) return -1;
    }
    for (const auto& slot : std::span(state.timers)) {
        if (!slot) continue;
        const auto deadline = slot->timer.deadline();
        if (!deadline || *deadline > now) continue;
        if (state.requests.load(std::memory_order_relaxed)) return 0;
        const auto timer = slot;
        const auto ticks = timer->timer.dispatch(now);
        if (dispatch_callback(lua, *timer, timer->callback, timer->generation, [&](lua_State* lua) {
            lua_pushinteger(lua, static_cast<lua_Integer>(ticks));
            return 1;
        }) < 0) return -1;
    }
    for (const auto& slot : std::span(state.processes)) {
        if (!slot || (!slot->closed && !slot->pending())) continue;
        if (state.requests.load(std::memory_order_relaxed)) return 0;
        const auto process = slot;
        auto& binding = *process;
        if (binding.closed) {
            if (!binding.child->running()) untrack(lua, state.processes, binding);
            continue;
        }
        const auto generation = binding.generation;
        for (unsigned i = 0; i < 2 && binding.on_output >= 0 && generation == binding.generation; ++i) {
            auto chunk = std::exchange(binding.chunks[i], {});
            if (chunk.empty()) {
                const auto offset = binding.child->output_offset(i != 0);
                binding.delivered[i] = std::max(binding.delivered[i], offset);
                const auto start = static_cast<std::size_t>(binding.delivered[i] - offset);
                chunk = binding.child->output(i != 0).substr(start, 65536);
                if (chunk.empty()) continue;
            }
            const int status = dispatch_callback(lua, binding, binding.on_output, generation, [&](lua_State* lua) {
                lua_pushstring(lua, i ? "stderr" : "stdout"); lua_pushlstring(lua, chunk.data(), chunk.size()); return 2;
            }, [&] {
                binding.delivered[i] += chunk.size(); return true;
            });
            if (status < 0) return -1;
            if (binding.generation == generation && binding.on_output >= 0 && (!status || binding.child->running())) {
                if (status) chunk.clear();
                binding.chunks[i] = std::move(chunk);
            }
        }
        if (generation != binding.generation) continue;
        if (std::exchange(binding.drain_pending, false) &&
            dispatch_callback(lua, binding, binding.on_drain, generation, [&](lua_State* lua) {
                lua_pushinteger(lua, static_cast<lua_Integer>(binding.child->input_discarded())); return 1;
            }) < 0) return -1;
        if (generation != binding.generation || binding.output_pending() || !std::exchange(binding.exit_pending, false) || binding.on_exit < 0) continue;
        const auto child = binding.child;
        if (dispatch_callback(lua, binding, binding.on_exit, generation, [&](lua_State* lua) {
            push_process_result(lua, child->result(), generation);
            return 1;
        }) < 0) return -1;
    }
    for (const auto& slot : std::span(state.watches.slots)) {
        if (!slot || !slot->pending.changed) continue;
        if (state.requests.load(std::memory_order_relaxed)) return 0;
        const auto watch = slot;
        const auto event = std::exchange(watch->pending, {});
        if (dispatch_callback(lua, *watch, watch->callback, watch->generation, [&](lua_State* lua) {
            lua_createtable(lua, 0, 2);
            lua_pushboolean(lua, event.overflow); lua_setfield(lua, -2, "overflow");
            lua_pushboolean(lua, event.invalidated); lua_setfield(lua, -2, "invalidated");
            return 1;
        }) < 0) return -1;
    }
    return 0;
}

void register_host(lua_State* lua) {
    luaL_newmetatable(lua, lock_type);
    const luaL_Reg locks[] = {{"close", close_lock}, {nullptr, nullptr}};
    userdata_methods(lua, locks);
    lua_pushcfunction(lua, close_lock); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, gc_lock); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks file lock"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    lua_newtable(lua);
    const luaL_Reg files[] = {{"temp_file", guarded<temporary<false>>}, {"temp_dir", guarded<temporary<true>>},
        {"mkdir", guarded<make_directory>}, {"create", guarded<write_file<false>>}, {"write", guarded<write_file<true>>},
        {"read", guarded<read_file>}, {"watch", operation_call<watch_open>},
        {"lock", guarded<lock_file>}, {"update", operation_call<update_file>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, files, 0);
    lua_setfield(lua, -2, "fs");
    lua_pushcfunction(lua, guarded<ready>); lua_setfield(lua, -2, "ready");
    lua_pushcfunction(lua, monotonic); lua_setfield(lua, -2, "monotonic");
    lua_pushcfunction(lua, operation_call<on_clock_change>); lua_setfield(lua, -2, "on_clock_change");
    lua_pushcfunction(lua, operation_call<timer_open>); lua_setfield(lua, -2, "timer");
    lua_newtable(lua);
    lua_pushcfunction(lua, operation_call<process_open>); lua_setfield(lua, -2, "start");
    lua_pushcfunction(lua, operation_call<launch_application>); lua_setfield(lua, -2, "scope");
    lua_setfield(lua, -2, "process");
    const luaL_Reg timer_methods[] = {{"start", operation_call<timer_start>}, {"stop", guarded<timer_stop>},
        {"close", guarded<timer_close>}, {"on_tick", guarded<timer_callback>}, {nullptr, nullptr}};
    const luaL_Reg process_methods[] = {{"start", operation_call<process_start>}, {"close", guarded<process_close>},
        {"running", guarded<process_running>}, {"result", guarded<process_result>}, {"on_exit", guarded<process_callback>},
        {"write", guarded<process_write>}, {"close_input", guarded<close_input>}, {"resize", guarded<process_resize>},
        {"signal", guarded<process_signal>}, {"hangup", guarded<process_hangup>}, {"on_output", guarded<on_output>}, {"on_drain", guarded<on_drain>},
        {"read_output", guarded<read_output>}, {nullptr, nullptr}};
    const luaL_Reg watch_methods[] = {{"close", guarded<watch_close>}, {"start", operation_call<watch_start>}, {"on_change", guarded<watch_callback>}, {nullptr, nullptr}};
    const struct { const char* name; const luaL_Reg* methods; lua_CFunction close, gc; } metatables[] = {
        {timer_metatable, timer_methods, guarded<timer_close>, release_userdata<TimerBinding>},
        {process_metatable, process_methods, guarded<process_close>, release_userdata<ProcessBinding>},
        {watch_metatable, watch_methods, guarded<watch_close>, release_userdata<WatchBinding>}
    };
    for (const auto& metatable : metatables) {
        luaL_newmetatable(lua, metatable.name);
        lua_pushcfunction(lua, metatable.gc); lua_setfield(lua, -2, "__gc");
        userdata_methods(lua, metatable.methods);
        lua_pushcfunction(lua, metatable.close); lua_setfield(lua, -2, "__close");
        lua_pushliteral(lua, "hyprworks host utility"); lua_setfield(lua, -2, "__metatable");
        lua_pop(lua, 1);
    }
}

}
