#include "../runtime/invocation.hpp"

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.logind";
constexpr std::array operations{"suspend", "hibernate", "hybrid_sleep", "suspend_then_hibernate", "reboot", "power_off"};

LogindBinding& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<LogindBinding**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "logind connection is closed");
    return binding;
}
int open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (!state.logind) {
        state.logind.emplace();
        const auto started = state.logind->connection.start();
        state.logind->status_pending = !started;
    }
    return retain_handle(lua, *state.logind, metatable);
}
void id_field(lua_State* lua, const char* key, std::uint64_t value) {
    identifier(lua, value); lua_setfield(lua, -2, key);
}
void bool_field(lua_State* lua, const char* key, bool value) {
    lua_pushboolean(lua, value); lua_setfield(lua, -2, key);
}
void number_field(lua_State* lua, const char* key, std::uint32_t value) {
    lua_pushinteger(lua, value); lua_setfield(lua, -2, key);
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
        lua_createtable(lua, 0, static_cast<int>(operations.size()));
        for (std::size_t i = 0; i < operations.size(); ++i) string_field(lua, operations[i], login.capabilities[i]);
        lua_setfield(lua, -2, "capabilities");
        lua_createtable(lua, static_cast<int>(login.sessions.size()), 0);
        lua_Integer index = 1;
        for (const auto& item : login.sessions) {
            lua_createtable(lua, 0, 13);
            id_field(lua, "id", item.id);
            for (const auto& [key, value] : {std::pair{"path", &item.path}, {"name", &item.name}, {"user", &item.user},
                {"seat", &item.seat}, {"type", &item.type}, {"state", &item.state}, {"class", &item.session_class}})
                string_field(lua, key, *value);
            number_field(lua, "uid", item.uid);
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
int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const auto& status = binding.connection.status();
    static const char* phases[] = {"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)],
        status.error, bool(binding.connection.snapshot()));
}
template<int LogindBinding::* callback>
int subscribe(lua_State* lua) {
    auto& binding = handle(lua);
    const auto installed = replace_callback(lua, 2, binding.*callback, binding.closed);
    if constexpr (callback == &LogindBinding::on_change) binding.change_pending = installed;
    if constexpr (callback == &LogindBinding::on_status) binding.status_pending = installed;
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
    if (!binding.results.empty()) return operation_result(lua, std::unexpected(std::string("logind results await delivery")));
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
template<class Submit> int action(lua_State* lua, Submit submit) {
    auto& binding = handle(lua);
    if (!binding.results.empty()) return request_result(lua, std::unexpected(std::string("logind results await delivery")));
    return request_result(lua, submit(binding.connection));
}
int perform(lua_State* lua) {
    static const char* names[] = {"suspend", "hibernate", "hybrid_sleep", "suspend_then_hibernate", "reboot", "power_off", nullptr};
    const auto operation = static_cast<logind::Operation>(check_option(lua, 2, nullptr, names));
    return action(lua, [&](auto& connection) { return connection.perform(operation); });
}
template<auto method> int object_action(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return action(lua, [&](auto& connection) { return (connection.*method)(id); });
}
int lock(lua_State* lua) {
    std::optional<std::uint64_t> id;
    if (!lua_isnoneornil(lua, 2)) id = check_uint64(lua, 2, 1);
    return action(lua, [&](auto& connection) { return connection.lock(id); });
}
template<auto method> int hint(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TBOOLEAN);
    const bool value = lua_toboolean(lua, 2);
    return action(lua, [&](auto& connection) { return (connection.*method)(value); });
}
int inhibit(lua_State* lua) {
    std::array<const char*, 4> values{};
    std::array<std::size_t, 4> lengths{};
    for (int i = 0; i < 4; ++i) {
        const auto index = static_cast<std::size_t>(i);
        values[index] = check_string(lua, i + 2, &lengths[index]);
    }
    return action(lua, [&](auto& connection) {
        return connection.inhibit({values[0], lengths[0]}, {values[1], lengths[1]},
            {values[2], lengths[2]}, {values[3], lengths[3]});
    });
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
        {"snapshot", guarded<snapshot>}, {"status", guarded<status>},
        {"on_change", guarded<subscribe<&LogindBinding::on_change>>},
        {"on_status", guarded<subscribe<&LogindBinding::on_status>>},
        {"on_result", guarded<subscribe<&LogindBinding::on_result>>},
        {"refresh", guarded<refresh>}, {"restart", guarded<restart>}, {"close", guarded<close>},
        {"perform", guarded<perform>}, {"lock", guarded<lock>},
        {"set_locked", guarded<hint<&Connection::set_locked>>}, {"set_idle", guarded<hint<&Connection::set_idle>>},
        {"terminate", guarded<object_action<&Connection::terminate>>}, {"activate", guarded<object_action<&Connection::activate>>},
        {"inhibit", guarded<inhibit>},
        {"release", guarded<retire<&Connection::release>>}, {"cancel", guarded<retire<&Connection::cancel>>}, {nullptr, nullptr},
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks logind connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "logind");
}

}
