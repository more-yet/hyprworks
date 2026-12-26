#pragma once

#include "binding.hpp"
#include <algorithm>
#include <memory>
#include <vector>

namespace hyprworks::lua {

template<class T>
auto& vacant_slot(std::vector<std::shared_ptr<T>>& active) {
    const auto slot = std::ranges::find(active, nullptr);
    if (slot != active.end()) return *slot;
    if (active.size() == T::limit) throw std::runtime_error("active handle limit reached (" + std::to_string(T::limit) + ")");
    if (active.empty()) active.reserve(T::limit);
    return active.emplace_back();
}

template<class T>
int release_userdata(lua_State* lua) {
    lua_pushnil(lua); lua_setmetatable(lua, 1);
    std::destroy_at(static_cast<std::shared_ptr<T>*>(lua_touserdata(lua, 1)));
    return 0;
}

template<class T>
int open_active(lua_State* lua, std::shared_ptr<T>& slot, const std::shared_ptr<T>& binding, const char* metatable,
                int* initial_callback = nullptr, int callback_index = 2) {
    if (!lua_checkstack(lua, 4)) throw std::runtime_error("cannot grow Lua stack");
    slot = binding;
    if (initial_callback) lua_pushvalue(lua, callback_index);
    const auto result = protected_call(lua, [&](lua_State* lua) {
        auto* handle = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<T>), 0)) std::shared_ptr<T>();
        luaL_setmetatable(lua, metatable);
        if (initial_callback) { lua_pushvalue(lua, 2); *initial_callback = luaL_ref(lua, LUA_REGISTRYINDEX); }
        lua_pushvalue(lua, -1); binding->handle = luaL_ref(lua, LUA_REGISTRYINDEX);
        *handle = binding;
        return 1;
    }, 1, 0, initial_callback ? 1 : 0);
    if (result < 0) {
        unref(lua, binding->handle);
        if (initial_callback) unref(lua, *initial_callback);
        slot.reset();
    }
    return result;
}

template<class T>
void untrack(lua_State* lua, std::vector<std::shared_ptr<T>>& active, T& binding) {
    unref(lua, binding.handle);
    for (auto& slot : active) if (slot.get() == &binding) { slot.reset(); break; }
    binding.closed = true;
}

template<class T>
int resume_handle(lua_State* lua, std::vector<std::shared_ptr<T>>& active, T& binding) {
    if (!binding.closed) return 0;
    auto& slot = vacant_slot(active);
    const auto& handle = *static_cast<std::shared_ptr<T>*>(lua_touserdata(lua, 1));
    lua_pushvalue(lua, 1);
    const auto generation = binding.generation;
    int ref;
    if (protected_call(lua, [&](lua_State* lua) { ref = luaL_ref(lua, LUA_REGISTRYINDEX); return 0; }, 0, 0, 1) < 0) return -1;
    if (slot || binding.generation != generation) {
        luaL_unref(lua, LUA_REGISTRYINDEX, ref);
        throw std::runtime_error("handle changed during restart");
    }
    slot = handle; binding.handle = ref; binding.closed = false;
    return 0;
}

}
