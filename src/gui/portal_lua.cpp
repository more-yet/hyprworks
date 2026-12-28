#include "../lua/handles.hpp"
#include "../lua/dbus_value.hpp"
#include "gui.hpp"
#include "portal.hpp"
#include "portal_dbus.hpp"
#include <algorithm>

namespace hyprworks::lua {
namespace {
using namespace portal_dbus;
constexpr char portal_type[] = "hyprworks.portal";
constexpr std::array lockdown_fields{"disable_printing", "disable_save_to_disk", "disable_application_handlers",
    "disable_location", "disable_camera", "disable_microphone", "disable_sound_output"};
static_assert(lockdown_fields.size() == lockdown_keys.size());

PortalAppearance read_appearance(lua_State* lua, int index) {
    index = lua_absindex(lua, index);
    luaL_checktype(lua, index, LUA_TTABLE);
    PortalAppearance result;
    result.color_scheme = static_cast<std::uint32_t>(integer_field(lua, index, "color_scheme", {}, 0, 2));
    result.contrast = static_cast<std::uint32_t>(integer_field(lua, index, "contrast", {}, 0, 1));
    result.reduced_motion = static_cast<std::uint32_t>(integer_field(lua, index, "reduced_motion", {}, 0, 1));
    field(lua, index, "accent");
    luaL_checktype(lua, -1, LUA_TTABLE);
    if (lua_rawlen(lua, -1) != 3) throw std::runtime_error("accent requires three channels");
    for (std::size_t i = 0; i < 3; ++i) {
        lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1));
        result.accent[i] = check_number(lua, -1);
        lua_pop(lua, 1);
    }
    lua_pop(lua, 1);
    if (result.accent != std::array<double, 3>{-1, -1, -1} &&
        !std::ranges::all_of(result.accent, [](double value) { return value >= 0 && value <= 1; }))
        throw std::runtime_error("accent channels must be between zero and one, or all minus one");
    return result;
}

PortalLockdown read_lockdown(lua_State* lua, int index) {
    luaL_checktype(lua, index, LUA_TTABLE);
    PortalLockdown values;
    for (std::size_t i = 0; i < values.size(); ++i) values[i] = boolean_field(lua, index, lockdown_fields[i], {});
    return values;
}

PortalHandle& portal_handle(lua_State* lua, bool allow_closed = false) {
    auto* handle = static_cast<std::shared_ptr<PortalHandle>*>(luaL_testudata(lua, 1, portal_type));
    if (!handle || !*handle) throw std::runtime_error("portal handle expected");
    if (context(lua).closing) throw std::runtime_error("invocation is shutting down");
    if ((*handle)->closed && !allow_closed) throw std::runtime_error("portal is closed");
    return **handle;
}

int open_portal(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE);
    auto& gui = gui_state(lua);
    if (gui.portal && gui.portal->handle->closed && gui.portal->stopped()) gui.portal.reset();
    if (gui.portal) throw std::runtime_error("portal is already running");
    int fps = 30;
    std::string directory;
    PortalAppearance appearance;
    PortalLockdown restrictions{};
    lua_pushvalue(lua, 1);
    if (protected_call(lua, [&](lua_State* lua) {
        fps = static_cast<int>(integer_field(lua, 2, "max_fps", 30, 1, 60));
        text_field(lua, 2, "screenshot_directory", directory, 4000);
        field(lua, 2, "appearance"); appearance = read_appearance(lua, -1); lua_pop(lua, 1);
        field(lua, 2, "lockdown"); restrictions = read_lockdown(lua, -1); lua_pop(lua, 1);
        return 0;
    }, 0, 0, 1) < 0) return -1;
    if (directory.empty()) {
        const auto* runtime = std::getenv("XDG_RUNTIME_DIR");
        if (!runtime) throw std::runtime_error("portal requires XDG_RUNTIME_DIR");
        directory = std::string(runtime) + "/hyprworks-screenshots";
    }
    if (gui.portal) throw std::runtime_error("portal changed while opening");
    gui.portal = std::make_unique<Portal>(gui, fps, std::move(directory), appearance, restrictions);
    auto handle = gui.portal->handle;
    const auto result = protected_call(lua, [&](lua_State* lua) {
        auto* value = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<PortalHandle>), 0)) std::shared_ptr<PortalHandle>();
        luaL_setmetatable(lua, portal_type);
        *value = handle;
        lua_pushvalue(lua, -1); handle->handle = luaL_ref(lua, LUA_REGISTRYINDEX);
        return 1;
    }, 1);
    if (result < 0) gui.portal.reset();
    return result;
}

void push_portal_value(lua_State* lua, const Value& value) {
    if (!lua_checkstack(lua, 8)) throw std::runtime_error("cannot grow Lua stack");
    if (value.signature == "t") { identifier(lua, integer(value)); return; }
    if (value.signature == "v") { push_portal_value(lua, items(value).front()); return; }
    if (value.signature == "a{sv}") {
        lua_createtable(lua, 0, static_cast<int>(items(value).size()));
        for (const auto& entry : items(value)) {
            const auto& pair = items(entry);
            const auto& key = string(pair[0]);
            const auto& content = items(pair[1]).front();
            if (key == "options" || key == "icon") push_bus_value(lua, content);
            else push_portal_value(lua, content);
            lua_setfield(lua, -2, key.c_str());
        }
        return;
    }
    if (value.signature == "aa{sv}") {
        lua_createtable(lua, static_cast<int>(items(value).size()), 0);
        lua_Integer index = 1;
        for (const auto& entry : items(value)) {
            push_portal_value(lua, entry);
            lua_rawseti(lua, -2, index++);
        }
        return;
    }
    push_bus_value(lua, value);
}

int portal_snapshot(lua_State* lua) {
    const auto& portal = *portal_handle(lua).portal;
    const auto revision = portal.revision;
    const auto sources = portal.sources;
    const auto sessions = portal.session_snapshot();
    const auto requests = portal.request_snapshot();
    const auto appearance = portal.appearance;
    const auto restrictions = portal.restrictions;
    const auto failures = portal.failures;
    const auto results = portal.results;
    const auto pending = portal.activations.size();
    const bool ready = std::ranges::contains(portal.bus.owned_names(), Portal::backend);
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 10);
        lua_pushboolean(lua, ready); lua_setfield(lua, -2, "ready");
        identifier(lua, revision); lua_setfield(lua, -2, "source_revision");
        push_portal_value(lua, sessions); lua_setfield(lua, -2, "sessions");
        push_portal_value(lua, requests); lua_setfield(lua, -2, "requests");
        lua_createtable(lua, static_cast<int>(sources.size()), 0);
        lua_Integer index = 0;
        for (const auto& source : sources) {
            lua_createtable(lua, 0, 10);
            string_field(lua, "id", source.id); string_field(lua, "title", source.title);
            string_field(lua, "app_id", source.app_id); string_field(lua, "window", source.window);
            lua_pushinteger(lua, source.type); lua_setfield(lua, -2, "type");
            lua_pushinteger(lua, source.output); lua_setfield(lua, -2, "output");
            lua_pushinteger(lua, source.x); lua_setfield(lua, -2, "x");
            lua_pushinteger(lua, source.y); lua_setfield(lua, -2, "y");
            lua_pushinteger(lua, source.width); lua_setfield(lua, -2, "width");
            lua_pushinteger(lua, source.height); lua_setfield(lua, -2, "height");
            lua_rawseti(lua, -2, ++index);
        }
        lua_setfield(lua, -2, "sources");
        lua_createtable(lua, 0, 4);
        lua_pushinteger(lua, appearance.color_scheme); lua_setfield(lua, -2, "color_scheme");
        lua_pushinteger(lua, appearance.contrast); lua_setfield(lua, -2, "contrast");
        lua_pushinteger(lua, appearance.reduced_motion); lua_setfield(lua, -2, "reduced_motion");
        lua_createtable(lua, 3, 0);
        for (std::size_t i = 0; i < 3; ++i) {
            lua_pushnumber(lua, appearance.accent[i]); lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(lua, -2, "accent"); lua_setfield(lua, -2, "appearance");
        lua_createtable(lua, 0, static_cast<int>(restrictions.size()));
        for (std::size_t i = 0; i < restrictions.size(); ++i) {
            lua_pushboolean(lua, restrictions[i]); lua_setfield(lua, -2, lockdown_fields[i]);
        }
        lua_setfield(lua, -2, "lockdown");
        lua_createtable(lua, static_cast<int>(failures.size()), 0);
        for (std::size_t i = 0; i < failures.size(); ++i) {
            lua_createtable(lua, 0, 2);
            identifier(lua, failures[i].id); lua_setfield(lua, -2, "id");
            string_field(lua, "error", failures[i].error);
            lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(lua, -2, "failures");
        lua_createtable(lua, static_cast<int>(results.size()), 0);
        for (std::size_t i = 0; i < results.size(); ++i) {
            push_action_result(lua, results[i]); lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(lua, -2, "results");
        lua_pushinteger(lua, static_cast<lua_Integer>(pending)); lua_setfield(lua, -2, "pending_actions");
        return 1;
    }, 1);
}

int portal_on_change(lua_State* lua) {
    auto& handle = portal_handle(lua);
    if (replace_callback(lua, 2, handle.on_change, handle.closed)) handle.portal->changed = true;
    return 0;
}

int portal_choose(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1), revision = check_uint64(lua, 3);
    const auto persistence = lua_isnoneornil(lua, 5) ? 0 : check_integer(lua, 5);
    if (persistence < 0 || persistence > 2) throw std::runtime_error("invalid screen-sharing persistence");
    std::vector<std::string> sources;
    lua_pushvalue(lua, 4);
    if (protected_call(lua, [&](lua_State* lua) {
        luaL_checktype(lua, 2, LUA_TTABLE);
        const auto size = lua_rawlen(lua, 2);
        if (!size || size > 4) throw std::runtime_error("expected one to four sources");
        for (std::size_t i = 0; i < size; ++i) {
            lua_rawgeti(lua, 2, static_cast<lua_Integer>(i + 1));
            const auto source = check_view(lua, -1);
            if (source.size() > 1024 || source.contains('\0')) throw std::runtime_error("invalid source identity");
            sources.emplace_back(source); lua_pop(lua, 1);
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    portal_handle(lua).portal->choose(token, revision, sources, static_cast<std::uint32_t>(persistence));
    lua_pushboolean(lua, true); return 1;
}

int portal_respond(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1), revision = check_uint64(lua, 3, 1);
    const auto code = check_integer(lua, 4);
    if (code < 0 || code > 2) throw std::runtime_error("invalid portal response code");
    auto results = dictionary({});
    if (!lua_isnoneornil(lua, 5)) {
        lua_pushvalue(lua, 5);
        if (protected_call(lua, [&](lua_State* lua) {
            read_bus_value(lua, 2, "a{sv}", results); return 0;
        }, 0, 0, 1) < 0) return -1;
    }
    portal_handle(lua).portal->respond(token, revision, static_cast<std::uint32_t>(code), results);
    lua_pushboolean(lua, true); return 1;
}

int portal_dismiss(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1);
    portal_handle(lua).portal->dismiss(token);
    lua_pushboolean(lua, true); return 1;
}

int portal_appearance(lua_State* lua) {
    const auto appearance = read_appearance(lua, 2);
    portal_handle(lua).portal->set_appearance(appearance);
    lua_pushboolean(lua, true); return 1;
}

int portal_lockdown(lua_State* lua) {
    const auto restrictions = read_lockdown(lua, 2);
    portal_handle(lua).portal->set_lockdown(restrictions);
    lua_pushboolean(lua, true); return 1;
}

int portal_notification_action(lua_State* lua) {
    const auto token = check_uint64(lua, 2, 1);
    const auto index = check_integer(lua, 3);
    if (index < 1 || index > 4) throw std::runtime_error("invalid notification action index");
    const auto activation_token = lua_isnoneornil(lua, 4) ? std::string_view{} : check_view(lua, 4);
    const auto id = portal_handle(lua).portal->notification_action(token, static_cast<std::size_t>(index - 1),
        std::string(activation_token));
    identifier(lua, id);
    return 1;
}

int portal_take_results(lua_State* lua) {
    auto& handle = portal_handle(lua);
    const auto results = handle.portal->results;
    const auto status = protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(results.size()), 0);
        for (std::size_t i = 0; i < results.size(); ++i) {
            push_action_result(lua, results[i]); lua_rawseti(lua, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }, 1);
    if (status >= 0 && !handle.closed) std::erase_if(handle.portal->results, [&](const auto& result) {
        return std::ranges::find(results, result.id, &ActionResult::id) != results.end();
    });
    return status;
}

int portal_close(lua_State* lua) {
    auto& handle = portal_handle(lua, true);
    if (!handle.closed) handle.portal->stop();
    return 0;
}

}

void register_portal(lua_State* lua) {
    static const luaL_Reg methods[] = {
        {"snapshot", guarded<portal_snapshot>}, {"on_change", guarded<portal_on_change>},
        {"choose", guarded<portal_choose>}, {"respond", guarded<portal_respond>},
        {"dismiss", guarded<portal_dismiss>}, {"appearance", guarded<portal_appearance>},
        {"lockdown", guarded<portal_lockdown>}, {"notification_action", guarded<portal_notification_action>},
        {"take_results", guarded<portal_take_results>}, {"close", guarded<portal_close>}, {nullptr, nullptr}
    };
    luaL_newmetatable(lua, portal_type);
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, release_userdata<PortalHandle>); lua_setfield(lua, -2, "__gc");
    lua_pushcfunction(lua, guarded<portal_close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks portal"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open_portal>); lua_setfield(lua, -2, "portal");
}

}
