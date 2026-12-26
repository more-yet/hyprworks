#include "desktop.hpp"
#include "operation.hpp"
#include "../native/applications.hpp"
#include "callback.hpp"

#include <utility>

namespace hyprworks::lua {
namespace {

constexpr char desktop_metatable[] = "hyprworks.desktop_entries";
constexpr char mime_type[] = "hyprworks.mime_lookup";

int mime_close(lua_State* lua) {
    close_mime(lua, **static_cast<std::shared_ptr<MimeBinding>*>(luaL_checkudata(lua, 1, mime_type)));
    return 0;
}

int mime_lookup(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE); luaL_checktype(lua, 2, LUA_TFUNCTION);
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    std::array<std::string_view, 256> paths;
    const auto count = lua_rawlen(lua, 1);
    luaL_argcheck(lua, count <= paths.size(), 1, "expected at most 256 paths");
    luaL_checkstack(lua, static_cast<int>(count), "MIME lookup paths");
    for (std::size_t i = 0; i < count; ++i) {
        lua_rawgeti(lua, 1, static_cast<lua_Integer>(i + 1));
        paths[i] = check_view(lua, -1);
    }
    const auto slot = std::ranges::find(state.mime_jobs, nullptr);
    if (slot == state.mime_jobs.end()) throw std::runtime_error("MIME lookup limit reached (4)");
    auto binding = std::make_shared<MimeBinding>(std::span(paths).first(count), state.wake_fd);
    return open_active(lua, *slot, binding, mime_type, &binding->callback);
}

DesktopBinding& desktop_handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<DesktopBinding**>(luaL_checkudata(lua, 1, desktop_metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "desktop entries are closed");
    return binding;
}

int desktop_open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (!state.desktop) {
        state.desktop = std::make_unique<DesktopBinding>();
        auto& binding = *state.desktop;
        const auto result = binding.entries.start();
        if (!result) {
            state.desktop.reset();
            return operation_result(lua, result);
        }
    }
    auto& binding = *state.desktop;
    const int result = retain_handle(lua, binding, desktop_metatable);
    if (result < 0) { binding.closed = true; binding.entries.stop(); }
    return result;
}

int desktop_status(lua_State* lua) {
    const auto& binding = desktop_handle(lua, true);
    const auto& status = binding.entries.status();
    static const char* phases[] = {"stopped", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)],
        status.error, bool(binding.entries.snapshot()));
}

int desktop_snapshot(lua_State* lua) {
    const auto snapshot = desktop_handle(lua, true).entries.snapshot();
    return protected_call(lua, [&](lua_State* lua) {
        if (!snapshot) { lua_pushnil(lua); return 1; }
        lua_createtable(lua, 0, 2); identifier(lua, snapshot->revision); lua_setfield(lua, -2, "revision");
        lua_createtable(lua, static_cast<int>(snapshot->entries.size()), 0); lua_Integer index = 0;
        for (const auto& entry : snapshot->entries) {
            lua_createtable(lua, 0, 16);
            for (const auto& [key, text] : {std::pair{"id", &entry.id}, {"name", &entry.name}, {"generic_name", &entry.generic_name},
                {"comment", &entry.comment}, {"icon", &entry.icon}, {"executable", &entry.executable}, {"filename", &entry.filename},
                {"startup_wm_class", &entry.startup_wm_class}}) string_field(lua, key, *text);
            for (const auto& [key, flag] : {std::pair{"visible", entry.visible}, {"terminal", entry.terminal},
                {"supports_files", entry.supports_files}, {"supports_uris", entry.supports_uris}}) { lua_pushboolean(lua, flag); lua_setfield(lua, -2, key); }
            for (const auto& [key, list] : {std::pair{"keywords", &entry.keywords}, {"categories", &entry.categories}, {"mime_types", &entry.mime_types}}) {
                push_strings(lua, *list);
                lua_setfield(lua, -2, key);
            }
            lua_createtable(lua, static_cast<int>(entry.actions.size()), 0); lua_Integer item = 0;
            for (const auto& action : entry.actions) {
                lua_createtable(lua, 0, 2); string_field(lua, "id", action.id); string_field(lua, "name", action.name); lua_rawseti(lua, -2, ++item);
            }
            lua_setfield(lua, -2, "actions"); lua_rawseti(lua, -2, ++index);
        }
        lua_setfield(lua, -2, "entries"); return 1;
    }, 1);
}

int desktop_on_status(lua_State* lua) {
    auto& binding = desktop_handle(lua);
    binding.status_pending = replace_callback(lua, 2, binding.on_status, binding.closed);
    return 0;
}

int desktop_on_change(lua_State* lua) {
    auto& binding = desktop_handle(lua);
    binding.change_pending = replace_callback(lua, 2, binding.on_change, binding.closed);
    return 0;
}

int desktop_on_result(lua_State* lua) {
    auto& binding = desktop_handle(lua);
    replace_callback(lua, 2, binding.on_result, binding.closed);
    return 0;
}

int desktop_refresh(lua_State* lua) {
    desktop_handle(lua).entries.refresh();
    return 0;
}

int desktop_restart(lua_State* lua) {
    auto& binding = desktop_handle(lua, true);
    if (binding.result) return operation_result(lua, std::unexpected(std::string("a desktop launch result awaits delivery")));
    const auto result = binding.entries.start();
    binding.closed = false; ++binding.generation;
    binding.status_pending = true; binding.change_pending = result.has_value();
    return operation_result(lua, result);
}

int desktop_close(lua_State* lua) {
    auto& binding = desktop_handle(lua, true);
    auto result = binding.entries.stop();
    if (binding.result) result = std::exchange(binding.result, {});
    binding.closed = true; ++binding.generation; binding.status_pending = binding.change_pending = false;
    unref(lua, binding.on_status);
    unref(lua, binding.on_change);
    unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        if (result) push_action_result(lua, *result); else lua_pushnil(lua);
        return 1;
    }, 1);
}

int desktop_launch(lua_State* lua) {
    const auto id = check_view(lua, 2);
    const auto action = lua_isnoneornil(lua, 4) ? std::string_view{} : check_view(lua, 4);
    const auto token = lua_isnoneornil(lua, 5) ? std::string_view{} : check_view(lua, 5);
    const auto scope = lua_isnoneornil(lua, 6) ? std::string_view{} : argument(lua, 6);
    std::array<std::string_view, 256> uris;
    std::size_t count = 0;
    if (!lua_isnoneornil(lua, 3)) {
        luaL_checktype(lua, 3, LUA_TTABLE); count = lua_rawlen(lua, 3);
        luaL_argcheck(lua, count <= uris.size(), 3, "expected at most 256 URIs");
        luaL_checkstack(lua, static_cast<int>(count), "desktop launch URIs");
        for (std::size_t i = 0; i < count; ++i) {
            lua_rawgeti(lua, 3, static_cast<lua_Integer>(i + 1));
            uris[i] = check_view(lua, -1);
        }
    }
    auto& binding = desktop_handle(lua);
    if (binding.result) return request_result(lua, std::unexpected(std::string("a desktop launch result awaits delivery")));
    return request_result(lua, binding.entries.launch(id, std::span(uris).first(count), action, token, scope));
}

int open_uri(lua_State* lua) {
    const auto uri = argument(lua, 1);
    const int callback = lua_isfunction(lua, 2) ? 2 : 3;
    const auto scope = callback == 2 || lua_isnil(lua, 2) ? std::string_view{} : argument(lua, 2);
    luaL_checktype(lua, callback, LUA_TFUNCTION);
    return run_operation(lua, callback, [uri = std::string(uri), scope = std::string(scope)](Operation& job) {
        desktop::open_uri(job, uri, scope);
    });
}

int desktop_cancel(lua_State* lua) {
    const auto action = check_uint64(lua, 2, 1);
    return operation_result(lua, desktop_handle(lua).entries.cancel(action));
}

}

void close_mime(lua_State* lua, MimeBinding& binding) {
    if (binding.closed) return;
    binding.closed = true; ++binding.generation;
    binding.job.cancel();
    unref(lua, binding.callback); unref(lua, binding.handle);
}

int dispatch_mime(lua_State* lua, InvocationState& state) {
    for (auto& slot : state.mime_jobs) {
        const auto binding = slot;
        if (!binding || !binding->job.done()) continue;
        const auto results = binding->job.take_results();
        slot.reset();
        if (dispatch_callback(lua, *binding, binding->callback, binding->generation, [&](lua_State* lua) {
            lua_createtable(lua, static_cast<int>(results.size()), 0);
            lua_Integer i = 0;
            for (const auto& result : results) {
                lua_createtable(lua, 0, 4);
                string_field(lua, "path", result.path); string_field(lua, "mime", result.mime);
                string_field(lua, "error", result.error);
                lua_pushboolean(lua, result.uncertain); lua_setfield(lua, -2, "uncertain");
                lua_rawseti(lua, -2, ++i);
            }
            return 1;
        }) < 0) return -1;
        close_mime(lua, *binding);
    }
    return 0;
}

void register_desktop(lua_State* lua) {
    const luaL_Reg apps[] = {
        {"handlers", operation_call<one_argument<desktop::handlers>>},
        {"associate", operation_call<two_arguments<desktop::associate>>},
        {"dissociate", operation_call<two_arguments<desktop::dissociate>>},
        {"set_default", operation_call<two_arguments<desktop::set_default>>},
        {"open_uri", operation_call<open_uri>},
        {"startup", operation_call<query<desktop::startup>>},
        {"enable_startup", operation_call<one_argument<desktop::enable_startup>>},
        {"disable_startup", operation_call<one_argument<desktop::disable_startup>>}, {nullptr, nullptr}};
    luaL_newlib(lua, apps);
    luaL_newmetatable(lua, mime_type);
    const luaL_Reg mime_methods[] = {{"close", guarded<mime_close>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, mime_methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<mime_close>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, release_userdata<MimeBinding>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks MIME lookup"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<mime_lookup>); lua_setfield(lua, -2, "mime_types");
    luaL_newmetatable(lua, desktop_metatable);
    const luaL_Reg desktop_methods[] = {{"status", guarded<desktop_status>}, {"snapshot", guarded<desktop_snapshot>},
        {"on_status", guarded<desktop_on_status>}, {"on_change", guarded<desktop_on_change>}, {"on_result", guarded<desktop_on_result>},
        {"refresh", guarded<desktop_refresh>}, {"restart", guarded<desktop_restart>},
        {"launch", guarded<desktop_launch>}, {"cancel", guarded<desktop_cancel>}, {"close", guarded<desktop_close>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, desktop_methods, 0); lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<desktop_close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks desktop entries"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<desktop_open>); lua_setfield(lua, -2, "entries");
    lua_setfield(lua, -2, "desktop");
}

}
