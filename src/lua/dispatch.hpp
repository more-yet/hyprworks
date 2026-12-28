#pragma once

#include "handles.hpp"
#include "../runtime/context.hpp"

namespace hyprworks::lua {

template<class Binding, class Arguments, class Admit = std::nullptr_t>
int dispatch_callback(lua_State* lua, Binding& binding, const int& callback,
    std::uint64_t generation, Arguments arguments, Admit admit = nullptr) {
    auto& state = context(lua);
    if (callback < 0 || binding.closed || binding.generation != generation ||
        state.requests.load(std::memory_order_relaxed)) return 0;
    const int reference = callback;
    lua_pushcfunction(lua, traceback);
    lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
    bool delivered = false;
    const int result = protected_call(lua, [&](lua_State* lua) {
        lua_rawgeti(lua, LUA_REGISTRYINDEX, binding.handle);
        const int count = arguments(lua);
        if (binding.closed || binding.generation != generation || state.requests.load(std::memory_order_relaxed) ||
            !callback_matches(lua, callback, reference, count + 1)) return 0;
        if constexpr (!std::is_same_v<Admit, std::nullptr_t>)
            if (!admit()) return 0;
        lua_call(lua, count + 1, 0);
        delivered = true;
        return 0;
    }, 0, 1, 1);
    if (result < 0) return -1;
    lua_settop(lua, 0);
    return delivered ? 1 : 0;
}

template<class Binding>
int deliver_observer(lua_State* lua, Binding& binding) {
    const auto generation = binding.generation;
    const auto no_args = [](lua_State*) { return 0; };
    if (std::exchange(binding.status_pending, false) &&
        dispatch_callback(lua, binding, binding.on_status, generation, no_args) < 0) return -1;
    if (binding.generation == generation && std::exchange(binding.change_pending, false) &&
        dispatch_callback(lua, binding, binding.on_change, generation, no_args) < 0) return -1;
    return 0;
}

}
