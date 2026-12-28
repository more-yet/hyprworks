#include "operation.hpp"
#include "dispatch.hpp"
#include "../runtime/invocation.hpp"

namespace hyprworks::lua {

constexpr char operation_type[] = "hyprworks.operation";

int run_operation(lua_State* lua, int callback, Operation::Work work) {
    auto& state = invocation(lua);
    if (state.closing) throw std::runtime_error("invocation is shutting down");
    const auto slot = std::ranges::find(state.operations, nullptr);
    if (slot == state.operations.end()) throw std::runtime_error("operation limit reached (" + std::to_string(state.operations.size()) + ")");
    auto binding = std::make_shared<OperationBinding>(state.wake_fd);
    const int result = open_active(lua, *slot, binding, operation_type, &binding->callback, callback);
    if (result < 0) return result;
    try {
        binding->job.start(std::move(work));
    } catch (...) {
        binding->close(lua);
        slot->reset();
        throw;
    }
    return result;
}

void OperationBinding::close(lua_State* lua) {
    if (closed) return;
    closed = true;
    ++generation;
    job.cancel();
    unref(lua, callback);
    unref(lua, handle);
}

static int close_operation(lua_State* lua) {
    auto& binding = **static_cast<std::shared_ptr<OperationBinding>*>(luaL_checkudata(lua, 1, operation_type));
    binding.close(lua);
    return 0;
}

void register_operations(lua_State* lua) {
    luaL_newmetatable(lua, operation_type);
    const luaL_Reg methods[] = {{"cancel", guarded<close_operation>}, {nullptr, nullptr}};
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, guarded<close_operation>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, release_userdata<OperationBinding>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks operation"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
}

void push_field(lua_State* lua, const Field& value) {
    if (const auto* text = std::get_if<std::string>(&value)) lua_pushlstring(lua, text->data(), text->size());
    else if (const auto* flag = std::get_if<bool>(&value)) lua_pushboolean(lua, *flag);
    else if (const auto* number = std::get_if<double>(&value)) lua_pushnumber(lua, *number);
    else lua_pushinteger(lua, std::get<std::int64_t>(value));
}

int dispatch_operations(InvocationState& state) {
    for (auto& slot : state.operations) {
        const auto binding = slot;
        if (!binding) continue;
        const auto deliver = [&](const Record& event) {
            return dispatch_callback(state.lua, *binding, binding->callback, binding->generation, [&](lua_State* lua) {
                lua_createtable(lua, 0, static_cast<int>(event.size()));
                for (const auto& [name, value] : event) {
                    push_field(lua, value);
                    lua_setfield(lua, -2, name.c_str());
                }
                return 1;
            });
        };
        Record event;
        for (unsigned n = 0; n < 32 && !state.requests.load(); ++n) {
            if (binding->job.take(event)) {
                if (deliver(event) < 0) return -1;
                continue;
            }
            if (auto result = binding->job.join_if_finished()) {
                slot.reset();
                const int status = deliver(*result);
                binding->close(state.lua);
                if (status < 0) return -1;
            }
            break;
        }
    }
    return 0;
}

}
