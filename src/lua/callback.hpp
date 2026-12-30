#pragma once

#include "../runtime/invocation.hpp"
#include "dispatch.hpp"

namespace hyprworks::connectivity { struct Result; }
namespace hyprworks::storage { struct Result; }
namespace hyprworks::hyprland { struct SwitchResult; }

namespace hyprworks::lua {

void push_action_result(lua_State* lua, const connectivity::Result& result);
void push_action_result(lua_State* lua, const storage::Result& result);
void push_action_result(lua_State* lua, const hyprland::SwitchResult& result);

template<class Binding>
Binding& check_observer(lua_State* lua, const char* metatable, bool allow_closed, const char* closed_error) {
    auto& binding = **static_cast<Binding**>(luaL_checkudata(lua, 1, metatable));
    if (context(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "%s", closed_error);
    return binding;
}

template<auto Handle>
int refresh_observer(lua_State* lua) {
    return operation_result(lua, Handle(lua, false).connection.refresh());
}

template<auto Handle>
int observe_status(lua_State* lua) {
    auto& binding = Handle(lua, false);
    binding.status_pending = replace_callback(lua, 2, binding.on_status, binding.closed);
    return 0;
}

template<auto Handle>
int observe_change(lua_State* lua) {
    auto& binding = Handle(lua, false);
    binding.change_pending = replace_callback(lua, 2, binding.on_change, binding.closed);
    return 0;
}

template<auto Handle>
int observe_result(lua_State* lua) {
    auto& binding = Handle(lua, false);
    replace_callback(lua, 2, binding.on_result, binding.closed);
    return 0;
}

template<auto Handle>
int observe_event(lua_State* lua) {
    auto& binding = Handle(lua, false);
    replace_callback(lua, 2, binding.on_event, binding.closed);
    return 0;
}

template<class Binding>
int open_observer(lua_State* lua, std::unique_ptr<Binding>& slot, const char* metatable) {
    if (invocation(lua).closing) return luaL_error(lua, "invocation is shutting down");
    if (!slot) {
        auto binding = std::make_unique<Binding>();
        binding->status_pending = !binding->connection.start();
        slot = std::move(binding);
    }
    return retain_handle(lua, *slot, metatable);
}

template<class Binding, class... Options>
std::expected<void, std::string> start_observer(Binding& binding, const Options&... options) {
    const auto before = binding.connection.status();
    const bool published = bool(binding.connection.snapshot());
    const auto result = binding.connection.start(options...);
    if (result || before != binding.connection.status()) {
        binding.closed = false;
        ++binding.generation;
        binding.status_pending = true;
    }
    binding.change_pending |= published && !binding.connection.snapshot();
    return result;
}

template<class Binding, class... Options>
std::expected<void, std::string> restart_observer(Binding& binding, const Options&... options) {
    if (binding.result) return std::unexpected("a result awaits delivery");
    return start_observer(binding, options...);
}

template<class Binding>
int restart_queued_observer(lua_State* lua, Binding& binding, const char* pending_error) {
    if (!binding.results.empty()) return operation_error(lua, pending_error);
    return operation_result(lua, start_observer(binding));
}

template<class Binding>
void close_observer(lua_State* lua, Binding& binding) {
    binding.closed = true;
    ++binding.generation;
    binding.change_pending = binding.status_pending = false;
    unref(lua, binding.on_change);
    unref(lua, binding.on_status);
}

template<class Binding>
int close_queued_observer(lua_State* lua, Binding& binding) {
    const auto stopped = binding.connection.stop();
    const auto queued = std::exchange(binding.results, {});
    close_observer(lua, binding);
    unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(stopped.size() + queued.size()), 0);
        lua_Integer index = 1;
        for (const auto& result : stopped) { push_action_result(lua, result); lua_rawseti(lua, -2, index++); }
        for (const auto& result : queued) { push_action_result(lua, result); lua_rawseti(lua, -2, index++); }
        return 1;
    }, 1);
}

template<class Binding>
int deliver_action(lua_State* lua, Binding& binding) {
    const auto generation = binding.generation;
    if (deliver_observer(lua, binding) < 0) return -1;
    if (!binding.result || binding.on_result < 0) return 0;
    const auto result = *binding.result;
    return dispatch_callback(lua, binding, binding.on_result, generation, [&](lua_State* lua) {
        push_action_result(lua, result); return 1;
    }, [&] {
        binding.result.reset(); return true;
    });
}

template<class Binding>
int deliver_results(lua_State* lua, Binding& binding) {
    const auto generation = binding.generation;
    if (deliver_observer(lua, binding) < 0) return -1;
    for (std::size_t count = 0; count < 16 && binding.on_result >= 0 && !binding.results.empty(); ++count) {
        const auto result = binding.results.front();
        const int status = dispatch_callback(lua, binding, binding.on_result, generation, [&](lua_State* lua) {
            push_action_result(lua, result); return 1;
        }, [&] {
            binding.results.erase(binding.results.begin()); return true;
        });
        if (status <= 0) return status;
    }
    return 0;
}

template<class Binding>
int close_action_observer(lua_State* lua, Binding& binding) {
    auto result = binding.connection.stop();
    if (binding.result) result = std::exchange(binding.result, {});
    close_observer(lua, binding);
    unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        if (result) push_action_result(lua, *result); else lua_pushnil(lua);
        return 1;
    }, 1);
}

}
