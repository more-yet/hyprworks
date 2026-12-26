#include "gsettings.hpp"
#include "dispatch.hpp"
#include "operation.hpp"
#include "../runtime/invocation.hpp"

namespace hyprworks::lua {
namespace {

constexpr char watch_type[] = "hyprworks.gsettings_watch";
using ContextScope = std::unique_ptr<GMainContextPusher, decltype(&g_main_context_pusher_free)>;

Field setting_value(lua_State* lua) {
    switch (lua_type(lua, 3)) {
    case LUA_TSTRING: {
        const auto text = check_view(lua, 3);
        luaL_argcheck(lua, text.size() <= 16384 && !text.contains('\0'), 3, "invalid GSettings string");
        return std::string(text);
    }
    case LUA_TBOOLEAN: return lua_toboolean(lua, 3) != 0;
    case LUA_TNUMBER:
        if (lua_isinteger(lua, 3)) return std::int64_t(lua_tointeger(lua, 3));
        return lua_tonumber(lua, 3);
    default: throw std::runtime_error("expected a string, boolean or numeric GSettings value");
    }
}

int set(lua_State* lua) {
    const auto schema = argument(lua, 1), key = argument(lua, 2);
    luaL_checktype(lua, 4, LUA_TFUNCTION);
    auto value = setting_value(lua);
    return run_operation(lua, 4, [schema = std::string(schema), key = std::string(key), value = std::move(value)](Operation& job) {
        set_setting(job, schema, key, value);
    });
}

int watch(lua_State* lua) {
    const auto schema = argument(lua, 1), key = argument(lua, 2);
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    auto& state = invocation(lua);
    if (state.closing) throw std::runtime_error("invocation is shutting down");
    if (!state.settings) state.settings = std::make_unique<SettingsWatches>();
    auto& settings = *state.settings;
    auto& slot = vacant_slot(settings.watches);
    auto binding = std::make_shared<SettingWatch>();
    binding->setting.emplace(std::string(schema), std::string(key), settings.context.get());
    return open_active(lua, slot, binding, watch_type, &binding->callback, 3);
}

int close_watch(lua_State* lua) {
    auto& binding = **static_cast<std::shared_ptr<SettingWatch>*>(luaL_checkudata(lua, 1, watch_type));
    if (binding.closed) return 0;
    binding.setting.reset();
    unref(lua, binding.callback);
    untrack(lua, invocation(lua).settings->watches, binding);
    return 0;
}

}

void SettingsWatches::prepare(WaitSet& wait) {
    ContextScope scope(g_main_context_pusher_new(context.get()), g_main_context_pusher_free);
    const bool ready = g_main_context_prepare(context.get(), &priority);
    int timeout = -1;
    count = g_main_context_query(context.get(), priority, &timeout, polls.data(), static_cast<int>(polls.size()));
    if (count > static_cast<int>(polls.size())) throw std::runtime_error("GSettings descriptor limit exceeded");
    offset = wait.fds.size();
    for (const auto& fd : std::span(polls).first(static_cast<std::size_t>(count)))
        wait.append({fd.fd, static_cast<short>(fd.events), 0});
    if (timeout >= 0) wait.include_deadline(WaitSet::Clock::now() + std::chrono::milliseconds(timeout));
    if (ready || std::ranges::any_of(watches, [](const auto& watch) { return watch && watch->setting->changed; }))
        wait.include_deadline(WaitSet::Clock::time_point::min());
}

int SettingsWatches::dispatch(lua_State* lua, const WaitSet& wait) {
    {
        ContextScope scope(g_main_context_pusher_new(context.get()), g_main_context_pusher_free);
        for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i)
            polls[i].revents = static_cast<gushort>(wait.fds[offset + i].revents);
        if (g_main_context_check(context.get(), priority, polls.data(), count)) g_main_context_dispatch(context.get());
    }
    for (auto watch : std::span(watches)) {
        if (!watch || !std::exchange(watch->setting->changed, false)) continue;
        const auto value = watch->setting->read();
        if (dispatch_callback(lua, *watch, watch->callback, watch->generation, [&](lua_State* lua) {
            push_field(lua, value);
            return 1;
        }) < 0) return -1;
    }
    return 0;
}

void register_gsettings(lua_State* lua) {
    luaL_newmetatable(lua, watch_type);
    const luaL_Reg methods[] = {{"close", guarded<close_watch>}, {nullptr, nullptr}};
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, guarded<close_watch>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, release_userdata<SettingWatch>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks GSettings watch"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    const luaL_Reg settings[] = {
        {"get", operation_call<two_arguments<get_setting>>}, {"set", operation_call<set>},
        {"reset", operation_call<two_arguments<reset_setting>>}, {"watch", operation_call<watch>}, {nullptr, nullptr}};
    luaL_newlib(lua, settings);
    lua_setfield(lua, -2, "gsettings");
}

}
