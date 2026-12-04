#include "../runtime/invocation.hpp"

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.brightness";

BrightnessBinding& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<BrightnessBinding**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "brightness connection is closed");
    return binding;
}
int open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (!state.brightness) {
        state.brightness.emplace();
        const auto started = state.brightness->connection.start();
        state.brightness->status_pending = !started;
    }
    return retain_handle(lua, *state.brightness, metatable);
}
int snapshot(lua_State* lua) {
    const auto snapshot = handle(lua, true).connection.snapshot();
    return protected_call(lua, [&](lua_State* lua) {
        if (!snapshot) { lua_pushnil(lua); return 1; }
        static const char* phases[] = {"unavailable", "synchronizing", "ready", "failed"};
        lua_createtable(lua, 0, 6);
        identifier(lua, snapshot->revision); lua_setfield(lua, -2, "revision");
        lua_pushstring(lua, phases[static_cast<unsigned>(snapshot->phase)]); lua_setfield(lua, -2, "phase");
        string_field(lua, "owner", snapshot->owner); string_field(lua, "error", snapshot->error);
        string_field(lua, "session_path", snapshot->session_path);
        lua_createtable(lua, static_cast<int>(snapshot->devices.size()), 0);
        lua_Integer index = 1;
        for (const auto& item : snapshot->devices) {
            lua_createtable(lua, 0, 7);
            identifier(lua, item.id); lua_setfield(lua, -2, "id");
            string_field(lua, "path", item.path); string_field(lua, "name", item.name);
            string_field(lua, "subsystem", item.subsystem);
            lua_pushinteger(lua, item.value); lua_setfield(lua, -2, "value");
            lua_pushinteger(lua, item.maximum); lua_setfield(lua, -2, "maximum");
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "devices");
        return 1;
    }, 1);
}
int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const auto& status = binding.connection.status();
    static const char* phases[] = {"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)],
        status.error, bool(binding.connection.snapshot()));
}
template<int BrightnessBinding::* callback>
int subscribe(lua_State* lua) {
    auto& binding = handle(lua);
    const auto installed = replace_callback(lua, 2, binding.*callback, binding.closed);
    if constexpr (callback == &BrightnessBinding::on_change) binding.change_pending = installed;
    if constexpr (callback == &BrightnessBinding::on_status) binding.status_pending = installed;
    return 0;
}
int close(lua_State* lua) {
    auto& binding = handle(lua, true);
    auto results = binding.connection.stop();
    for (auto& result : binding.results) results.push_back(std::move(result));
    binding.results.clear(); binding.closed = true; ++binding.generation;
    binding.change_pending = binding.status_pending = false;
    unref(lua, binding.on_change); unref(lua, binding.on_status); unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(results.size()), 0);
        lua_Integer index = 1;
        for (const auto& result : results) { push_action_result(lua, result); lua_rawseti(lua, -2, index++); }
        return 1;
    }, 1);
}
int restart(lua_State* lua) {
    auto& binding = handle(lua, true);
    if (!binding.results.empty()) return operation_result(lua, std::unexpected(std::string("brightness results await delivery")));
    const auto before = binding.connection.status();
    const bool published = bool(binding.connection.snapshot());
    const auto result = binding.connection.start();
    if (result || before != binding.connection.status()) {
        binding.closed = false; ++binding.generation; binding.status_pending = true;
    }
    binding.change_pending |= published && !binding.connection.snapshot();
    return operation_result(lua, result);
}
int refresh(lua_State* lua) { handle(lua).connection.refresh(); return 0; }
int set_brightness(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    const auto value = check_integer(lua, 3);
    luaL_argcheck(lua, value >= 0 && value <= UINT32_MAX, 3, "brightness requires a device level");
    auto& binding = handle(lua);
    if (!binding.results.empty()) return request_result(lua, std::unexpected(std::string("brightness results await delivery")));
    return request_result(lua, binding.connection.set_brightness(id, static_cast<std::uint32_t>(value)));
}
int cancel(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return operation_result(lua, handle(lua).connection.cancel(id));
}

}

void register_brightness(lua_State* lua) {
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[] = {
        {"snapshot", guarded<snapshot>}, {"status", guarded<status>},
        {"on_change", guarded<subscribe<&BrightnessBinding::on_change>>},
        {"on_status", guarded<subscribe<&BrightnessBinding::on_status>>},
        {"on_result", guarded<subscribe<&BrightnessBinding::on_result>>},
        {"refresh", guarded<refresh>}, {"restart", guarded<restart>}, {"close", guarded<close>},
        {"set_brightness", guarded<set_brightness>}, {"cancel", guarded<cancel>}, {nullptr, nullptr},
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks brightness connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "brightness");
}

}
