#include "../runtime/invocation.hpp"
#include <unistd.h>

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.pinentry";

PinentryBinding& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<PinentryBinding**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) throw std::runtime_error("invocation is shutting down");
    if (binding.closed && !allow_closed) throw std::runtime_error("pinentry connection is closed");
    return binding;
}

int open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) throw std::runtime_error("invocation is shutting down");
    if (state.reload_watch.running()) throw std::runtime_error("pinentry requires a persistent --no-watch entry");
    if (!state.pinentry) {
        const auto timeout = lua_isnoneornil(lua, 1) ? 60 : check_integer(lua, 1);
        auto& binding = state.pinentry.emplace();
        const auto result = binding.connection.start(STDIN_FILENO, STDOUT_FILENO, std::chrono::seconds(timeout));
        if (!result) { state.pinentry.reset(); return operation_result(lua, result); }
    }
    return retain_handle(lua, *state.pinentry, metatable);
}

int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const auto& status = binding.connection.status();
    static const char* phases[]{"stopped", "ready", "finished", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)], status.error);
}

int request(lua_State* lua) {
    const auto request = handle(lua, true).connection.request();
    return protected_call(lua, [&](lua_State* lua) {
        if (!request) { lua_pushnil(lua); return 1; }
        lua_createtable(lua, 0, 4);
        identifier(lua, request->id); lua_setfield(lua, -2, "id");
        static const char* kinds[]{"secret", "confirm", "message"};
        lua_pushstring(lua, kinds[static_cast<unsigned>(request->kind)]); lua_setfield(lua, -2, "kind");
        for (const auto& [name, values] : {std::pair{"fields", &request->fields}, std::pair{"options", &request->options}}) {
            lua_createtable(lua, 0, static_cast<int>(values->size()));
            for (const auto& [key, value] : *values) string_field(lua, key.c_str(), value);
            lua_setfield(lua, -2, name);
        }
        return 1;
    }, 1);
}

template<int PinentryBinding::* callback>
int subscribe(lua_State* lua) {
    auto& binding = handle(lua);
    const auto installed = replace_callback(lua, 2, binding.*callback, binding.closed);
    if constexpr (callback == &PinentryBinding::on_change) binding.change_pending = installed;
    if constexpr (callback == &PinentryBinding::on_status) binding.status_pending = installed;
    return 0;
}

int respond(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    static const char* decisions[]{"accept", "reject", "cancel", nullptr};
    const auto decision = static_cast<pinentry::Decision>(check_option(lua, 3, nullptr, decisions));
    const auto secret = lua_isnoneornil(lua, 4) ? std::string_view{} : check_view(lua, 4);
    std::optional<std::string_view> repeated;
    if (!lua_isnoneornil(lua, 5)) repeated = check_view(lua, 5);
    return operation_result(lua, handle(lua).connection.respond(id, decision, secret, repeated));
}

int close(lua_State* lua) {
    auto& binding = handle(lua, true);
    binding.connection.stop(); binding.closed = true; ++binding.generation;
    binding.change_pending = binding.status_pending = false;
    unref(lua, binding.on_change); unref(lua, binding.on_status);
    return 0;
}

}

void register_pinentry(lua_State* lua) {
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[]{
        {"status", guarded<status>}, {"request", guarded<request>}, {"respond", guarded<respond>},
        {"on_status", guarded<subscribe<&PinentryBinding::on_status>>},
        {"on_change", guarded<subscribe<&PinentryBinding::on_change>>}, {"close", guarded<close>}, {nullptr, nullptr}
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks pinentry connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "pinentry");
}

}
