#pragma once

#include <hyprworks/action.hpp>
#include <lua.hpp>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hyprworks::lua {

void push_bytes(lua_State* lua, std::string&& bytes, std::string_view path = {});

inline std::string error_message(lua_State* lua) {
    std::size_t size;
    const char* text = lua_type(lua, -1) == LUA_TSTRING ? lua_tolstring(lua, -1, &size) : nullptr;
    return text ? std::string(text, size) : "unrecognized Lua error";
}

template<int (*Function)(lua_State*)>
int operation_call(lua_State* lua) {
    char message[1024];
    int result = 0; bool failed = false;
    try { result = Function(lua); }
    catch (const std::exception& error) { std::snprintf(message, sizeof(message), "%s", error.what()); failed = true; }
    if (failed) { lua_pushnil(lua); lua_pushstring(lua, message); return 2; }
    return result < 0 ? lua_error(lua) : result;
}

inline void string_field(lua_State* lua, const char* name, std::string_view value) {
    lua_pushlstring(lua, value.data(), value.size());
    lua_setfield(lua, -2, name);
}

inline void push_strings(lua_State* lua, std::span<const std::string> values) {
    lua_createtable(lua, static_cast<int>(values.size()), 0);
    lua_Integer index = 1;
    for (const auto& value : values) {
        lua_pushlstring(lua, value.data(), value.size());
        lua_rawseti(lua, -2, index++);
    }
}

inline void identifier(lua_State* lua, std::uint64_t id) {
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), id);
    lua_pushlstring(lua, buffer, static_cast<std::size_t>(result.ptr - buffer));
}

inline void push_action_result(lua_State* lua, const ActionResult& result) {
    static const char* outcomes[] = {"acknowledged", "rejected", "failed", "cancelled"};
    lua_createtable(lua, 0, 4);
    identifier(lua, result.id); lua_setfield(lua, -2, "id");
    lua_pushstring(lua, outcomes[static_cast<unsigned>(result.outcome)]); lua_setfield(lua, -2, "outcome");
    lua_pushboolean(lua, result.may_have_executed); lua_setfield(lua, -2, "may_have_executed");
    if (!result.error.empty()) string_field(lua, "error", result.error);
}

inline void unref(lua_State* lua, int& reference) noexcept {
    if (reference != LUA_NOREF)
        luaL_unref(lua, LUA_REGISTRYINDEX, std::exchange(reference, LUA_NOREF));
}

inline bool replace_callback(lua_State* lua, int argument, int& reference, const bool& closed) {
    if (!lua_isnoneornil(lua, argument)) luaL_checktype(lua, argument, LUA_TFUNCTION);
    if (lua_isnone(lua, argument)) lua_pushnil(lua); else lua_pushvalue(lua, argument);
    const int replacement = luaL_ref(lua, LUA_REGISTRYINDEX);
    if (closed) {
        luaL_unref(lua, LUA_REGISTRYINDEX, replacement);
        luaL_error(lua, "handle closed while setting callback");
    }
    luaL_unref(lua, LUA_REGISTRYINDEX, std::exchange(reference, replacement));
    return replacement >= 0;
}

inline bool callback_matches(lua_State* lua, int current, int original, int arguments) {
    if (current != original) return false;
    lua_rawgeti(lua, LUA_REGISTRYINDEX, current);
    const bool same = lua_rawequal(lua, -1, -2 - arguments);
    lua_pop(lua, 1);
    return same;
}

inline void field(lua_State* lua, int table, const char* name) {
    table = lua_absindex(lua, table);
    lua_pushstring(lua, name);
    lua_rawget(lua, table);
}

inline const char* check_string(lua_State* lua, int index, std::size_t* length = nullptr) {
    luaL_checktype(lua, index, LUA_TSTRING);
    return lua_tolstring(lua, index, length);
}

inline std::string_view check_view(lua_State* lua, int index) {
    std::size_t size;
    const char* text = check_string(lua, index, &size);
    return {text, size};
}

inline std::uint64_t check_uint64(lua_State* lua, int index, std::uint64_t minimum = 0) {
    if (lua_type(lua, index) != LUA_TSTRING) throw std::runtime_error("expected a uint64 decimal string");
    std::size_t size;
    const char* text = lua_tolstring(lua, index, &size);
    if (size > 20) throw std::runtime_error("uint64 decimal string exceeds 20 bytes");
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text, text + size, value);
    if (parsed.ec != std::errc{} || parsed.ptr != text + size || value < minimum)
        throw std::runtime_error("invalid uint64 decimal string");
    return value;
}

inline lua_Integer check_integer(lua_State* lua, int index) {
    if (!lua_isinteger(lua, index)) luaL_argerror(lua, index, "integer expected");
    return lua_tointeger(lua, index);
}

inline lua_Number check_number(lua_State* lua, int index) {
    luaL_checktype(lua, index, LUA_TNUMBER);
    return lua_tonumber(lua, index);
}

inline int check_option(lua_State* lua, int index, const char* const* choices, const char* name = nullptr) {
    if (name && lua_type(lua, index) != LUA_TSTRING) return luaL_error(lua, "%s must be a string", name);
    const auto value = check_view(lua, index);
    for (int i = 0; choices[i]; ++i)
        if (value == choices[i]) return i;
    if (name) return luaL_error(lua, "invalid %s", name);
    return luaL_argerror(lua, index, "invalid option");
}

inline lua_Integer integer_field(lua_State* lua, int table, const char* name, std::optional<lua_Integer> absent,
                          lua_Integer minimum = 0, lua_Integer maximum = 16384) {
    field(lua, table, name);
    const bool use_default = absent && lua_isnil(lua, -1);
    if (!use_default && !lua_isinteger(lua, -1)) luaL_error(lua, "%s must be an integer", name);
    const auto value = use_default ? *absent : lua_tointeger(lua, -1);
    if (value < minimum || value > maximum)
        luaL_error(lua, "%s is out of range", name);
    lua_pop(lua, 1);
    return value;
}

inline bool boolean_field(lua_State* lua, int table, const char* name, std::optional<bool> absent) {
    field(lua, table, name);
    const bool use_default = absent && lua_isnil(lua, -1);
    if (!use_default && !lua_isboolean(lua, -1)) luaL_error(lua, "%s must be a boolean", name);
    const bool value = use_default ? *absent : lua_toboolean(lua, -1);
    lua_pop(lua, 1);
    return value;
}

inline bool text_field(lua_State* lua, int table, const char* name, std::string& value, std::size_t limit = 16384) {
    field(lua, table, name);
    bool changed = false;
    if (!lua_isnil(lua, -1)) {
        if (lua_type(lua, -1) != LUA_TSTRING) luaL_error(lua, "%s must be a string", name);
        std::size_t size;
        const char* text = lua_tolstring(lua, -1, &size);
        if (size > limit || std::string_view(text, size).contains('\0'))
            luaL_error(lua, "%s is too long or contains NUL", name);
        changed = value != std::string_view(text, size);
        if (changed) value.assign(text, size);
    }
    lua_pop(lua, 1);
    return changed;
}

inline int enum_field(lua_State* lua, int table, const char* name, const char* const* choices) {
    field(lua, table, name);
    const int value = check_option(lua, -1, choices, name);
    lua_pop(lua, 1);
    return value;
}

inline void callback_field(lua_State* lua, int table, const char* name, int& reference) {
    field(lua, table, name);
    if (lua_isnil(lua, -1)) {
        lua_pop(lua, 1);
        return;
    }
    luaL_checktype(lua, -1, LUA_TFUNCTION);
    reference = luaL_ref(lua, LUA_REGISTRYINDEX);
}

inline void userdata_methods(lua_State* lua, const luaL_Reg* methods) {
    lua_newtable(lua);
    luaL_setfuncs(lua, methods, 0);
    lua_setfield(lua, -2, "__index");
}

inline char interrupted;

template<int (*Function)(lua_State*)>
int guarded(lua_State* lua) {
    char message[1024];
    int result = 0;
    bool native_error = false;
    try {
        result = Function(lua);
    } catch (const std::exception& error) {
        std::snprintf(message, sizeof(message), "%s", error.what());
        native_error = true;
    } catch (...) {
        std::snprintf(message, sizeof(message), "unexpected native exception");
        native_error = true;
    }
    if (native_error)
        return luaL_error(lua, "%s", message);
    return result < 0 ? lua_error(lua) : result;
}

template<typename Function>
int call_function(lua_State* lua) {
    return (*static_cast<Function*>(lua_touserdata(lua, 1)))(lua);
}

template<typename Function>
int protected_call(lua_State* lua, Function function, int results,
                   int error_handler = 0, int extra_arguments = 0) {
    if (!lua_checkstack(lua, 3))
        throw std::runtime_error("cannot grow Lua stack");
    lua_pushcfunction(lua, guarded<call_function<Function>>);
    lua_insert(lua, -1 - extra_arguments);
    lua_pushlightuserdata(lua, &function);
    lua_insert(lua, -1 - extra_arguments);
    return lua_pcall(lua, 1 + extra_arguments, results, error_handler) == LUA_OK ? results : -1;
}

template<typename Binding>
int retain_handle(lua_State* lua, Binding& binding, const char* metatable) {
    if (binding.handle >= 0) {
        lua_rawgeti(lua, LUA_REGISTRYINDEX, binding.handle);
        return 1;
    }
    if (binding.handle == LUA_REFNIL)
        throw std::runtime_error("handle is being opened");
    const int status = protected_call(lua, [&](lua_State* lua) {
        binding.handle = LUA_REFNIL;
        *static_cast<Binding**>(lua_newuserdatauv(lua, sizeof(Binding*), 0)) = &binding;
        luaL_setmetatable(lua, metatable);
        lua_pushvalue(lua, -1);
        binding.handle = luaL_ref(lua, LUA_REGISTRYINDEX);
        return 1;
    }, 1);
    if (status < 0) binding.handle = LUA_NOREF;
    return status;
}

inline int traceback(lua_State* lua) {
    if (lua_touserdata(lua, 1) == &interrupted) {
        lua_pushvalue(lua, 1);
        return 1;
    }
    const char* message = luaL_tolstring(lua, 1, nullptr);
    luaL_traceback(lua, lua, message, 1);
    return 1;
}

inline int call_no_args(lua_State* lua, int reference) {
    lua_pushcfunction(lua, traceback);
    lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
    if (lua_pcall(lua, 0, 0, -2) != LUA_OK) return -1;
    lua_pop(lua, 1);
    return 0;
}

inline int operation_error(lua_State* lua, std::string_view error) {
    return protected_call(lua, [&](lua_State* lua) {
        lua_pushnil(lua);
        lua_pushlstring(lua, error.data(), error.size());
        return 2;
    }, 2);
}

inline int operation_result(lua_State* lua, const std::expected<void, std::string>& result) {
    if (!result) return operation_error(lua, result.error());
    lua_pushboolean(lua, true);
    lua_pushnil(lua);
    return 2;
}

inline int request_result(lua_State* lua, const std::expected<std::uint64_t, std::string>& result) {
    if (!result) return operation_error(lua, result.error());
    return protected_call(lua, [&](lua_State* lua) {
        identifier(lua, *result);
        lua_pushnil(lua);
        return 2;
    }, 2);
}

inline int connection_status(lua_State* lua, const char* phase, std::string error, std::optional<bool> has_snapshot = {}) {
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 3);
        lua_pushstring(lua, phase); lua_setfield(lua, -2, "phase");
        if (has_snapshot) { lua_pushboolean(lua, *has_snapshot); lua_setfield(lua, -2, "has_snapshot"); }
        if (!error.empty()) string_field(lua, "error", error);
        return 1;
    }, 1);
}

}
