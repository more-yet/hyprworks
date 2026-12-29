#include "queued_observer.hpp"
#include "callback.hpp"

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.logind";
constexpr const char* operations[] = {"suspend", "hibernate", "hybrid_sleep", "suspend_then_hibernate", "reboot", "power_off", nullptr};

LogindBinding& handle(lua_State* lua, bool allow_closed = false) {
    return check_observer<LogindBinding>(lua, metatable, allow_closed, "logind connection is closed");
}
int open(lua_State* lua) {
    return open_observer(lua, invocation(lua).logind, metatable);
}
void id_field(lua_State* lua, const char* key, std::uint64_t value) {
    identifier(lua, value); lua_setfield(lua, -2, key);
}
void bool_field(lua_State* lua, const char* key, bool value) {
    lua_pushboolean(lua, value); lua_setfield(lua, -2, key);
}
int snapshot(lua_State* lua) {
    const auto snapshot = handle(lua, true).connection.snapshot();
    return protected_call(lua, [&](lua_State* lua) {
        if (!snapshot) { lua_pushnil(lua); return 1; }
        static const char* phases[] = {"unavailable", "synchronizing", "ready", "failed"};
        lua_createtable(lua, 0, 15);
        id_field(lua, "revision", snapshot->revision);
        const auto& login = *snapshot;
        lua_pushstring(lua, phases[static_cast<unsigned>(login.phase)]); lua_setfield(lua, -2, "phase");
        string_field(lua, "owner", login.owner); string_field(lua, "error", login.error);
        if (login.current) id_field(lua, "current", *login.current);
        id_field(lua, "inhibit_delay_us", login.inhibit_delay_us);
        id_field(lua, "last_sleep", login.last_sleep); id_field(lua, "last_resume", login.last_resume);
        bool_field(lua, "preparing_sleep", login.preparing_sleep); bool_field(lua, "preparing_shutdown", login.preparing_shutdown);
        bool_field(lua, "lid_closed", login.lid_closed); bool_field(lua, "external_power", login.external_power);
        lua_createtable(lua, 0, static_cast<int>(login.capabilities.size()));
        for (std::size_t i = 0; i < login.capabilities.size(); ++i) string_field(lua, operations[i], login.capabilities[i]);
        lua_setfield(lua, -2, "capabilities");
        lua_createtable(lua, static_cast<int>(login.sessions.size()), 0);
        lua_Integer index = 1;
        for (const auto& item : login.sessions) {
            lua_createtable(lua, 0, 13);
            id_field(lua, "id", item.id);
            string_field(lua, "path", item.path);
            string_field(lua, "name", item.name);
            string_field(lua, "user", item.user);
            string_field(lua, "seat", item.seat);
            string_field(lua, "type", item.type);
            string_field(lua, "state", item.state);
            string_field(lua, "class", item.session_class);
            lua_pushinteger(lua, item.uid); lua_setfield(lua, -2, "uid");
            bool_field(lua, "active", item.active); bool_field(lua, "locked", item.locked);
            bool_field(lua, "idle", item.idle); bool_field(lua, "remote", item.remote);
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "sessions");
        lua_createtable(lua, static_cast<int>(snapshot->inhibitors.size()), 0); index = 1;
        for (const auto& item : snapshot->inhibitors) {
            lua_createtable(lua, 0, 5); id_field(lua, "id", item.id);
            string_field(lua, "what", item.what); string_field(lua, "who", item.who);
            string_field(lua, "why", item.why); string_field(lua, "mode", item.mode);
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "inhibitors");
        return 1;
    }, 1);
}
int close(lua_State* lua) {
    return close_queued_observer(lua, handle(lua, true));
}
int restart(lua_State* lua) {
    return restart_queued_observer(lua, handle(lua, true), "logind results await delivery");
}
int refresh(lua_State* lua) { handle(lua).connection.refresh(); return 0; }
int perform(lua_State* lua) {
    const auto operation = static_cast<logind::Operation>(check_option(lua, 2, operations));
    auto& binding = handle(lua);
    if (!binding.results.empty()) return operation_error(lua, "logind results await delivery");
    return request_result(lua, binding.connection.perform(operation));
}
template<auto method> int object_action(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    auto& binding = handle(lua);
    if (!binding.results.empty()) return operation_error(lua, "logind results await delivery");
    return request_result(lua, (binding.connection.*method)(id));
}
int lock(lua_State* lua) {
    std::optional<std::uint64_t> id;
    if (!lua_isnoneornil(lua, 2)) id = check_uint64(lua, 2, 1);
    auto& binding = handle(lua);
    if (!binding.results.empty()) return operation_error(lua, "logind results await delivery");
    return request_result(lua, binding.connection.lock(id));
}
template<auto method> int hint(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TBOOLEAN);
    const bool value = lua_toboolean(lua, 2);
    auto& binding = handle(lua);
    if (!binding.results.empty()) return operation_error(lua, "logind results await delivery");
    return request_result(lua, (binding.connection.*method)(value));
}
int inhibit(lua_State* lua) {
    const auto what = check_view(lua, 2), who = check_view(lua, 3);
    const auto why = check_view(lua, 4), mode = check_view(lua, 5);
    auto& binding = handle(lua);
    if (!binding.results.empty()) return operation_error(lua, "logind results await delivery");
    return request_result(lua, binding.connection.inhibit(what, who, why, mode));
}
template<auto method> int retire(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return operation_result(lua, (handle(lua).connection.*method)(id));
}

}

void register_logind(lua_State* lua) {
    using Connection = logind::Connection;
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[] = {
        {"snapshot", guarded<snapshot>}, {"status", guarded<queued_status<handle>>},
        {"on_change", guarded<observe_change<handle>>}, {"on_status", guarded<observe_status<handle>>},
        {"on_result", guarded<observe_result<handle>>},
        {"refresh", guarded<refresh>}, {"restart", guarded<restart>}, {"close", guarded<close>},
        {"perform", guarded<perform>}, {"lock", guarded<lock>},
        {"set_locked", guarded<hint<&Connection::set_locked>>}, {"set_idle", guarded<hint<&Connection::set_idle>>},
        {"terminate", guarded<object_action<&Connection::terminate>>}, {"activate", guarded<object_action<&Connection::activate>>},
        {"inhibit", guarded<inhibit>},
        {"release", guarded<retire<&Connection::release>>}, {"cancel", guarded<retire<&Connection::cancel>>}, {nullptr, nullptr},
    };
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks logind connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "logind");
}

}
