#pragma once

#include "../native/operation.hpp"
#include "binding.hpp"
#include <memory>

namespace hyprworks::lua {

struct InvocationState;

struct OperationBinding {
    std::unique_ptr<Operation> job;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    explicit OperationBinding(int wake) : job(std::make_unique<Operation>(wake)) {}
    void close(lua_State* lua);
};

int run_operation(lua_State* lua, int callback, Operation::Work work);
void push_field(lua_State* lua, const Field& value);
void push_record(lua_State* lua, const FileEntry& entry);
void push_record(lua_State* lua, const ArchiveEntry& entry);
void push_record(lua_State* lua, const ProcessEntry& entry);
int dispatch_operations(InvocationState& state);
void register_operations(lua_State* lua);

inline std::string_view argument(lua_State* lua, int index) {
    const auto text = check_view(lua, index);
    luaL_argcheck(lua, !text.empty() && text.size() <= 16384 && !text.contains('\0'), index, "expected nonempty text without NUL (16 KiB maximum)");
    return text;
}

template<void (*Work)(Operation&)>
int query(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TFUNCTION);
    return run_operation(lua, 1, Work);
}

template<void (*Work)(Operation&, const std::string&)>
int one_argument(lua_State* lua) {
    const auto text = argument(lua, 1);
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    return run_operation(lua, 2, [value = std::string(text)](Operation& job) { Work(job, value); });
}

template<void (*Work)(Operation&, const std::string&, const std::string&)>
int two_arguments(lua_State* lua) {
    const auto first = argument(lua, 1), second = argument(lua, 2);
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    return run_operation(lua, 3, [a = std::string(first), b = std::string(second)](Operation& job) { Work(job, a, b); });
}

}
