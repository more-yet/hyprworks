#include "../operation.hpp"
#include "../../native/hyprland/protocol.hpp"
#include "../../native/hyprland/windows.hpp"

namespace hyprworks::lua {
namespace {

int option(lua_State* lua) {
    const auto name = argument(lua, 1);
    luaL_argcheck(lua, name.size() <= 256 && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:-") == name.npos, 1, "invalid option");
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    return run_operation(lua, 2, [name = std::string(name)](Operation& job) { hyprland::inspect(job, "j/getoption " + name); });
}

void binds(Operation& job) { hyprland::inspect(job, "j/binds"); }
void reload(Operation& job) { hyprland::command(job, "/reload"); }

hyprland::WorkspaceKey workspace_target(lua_State* lua, int index) {
    if (lua_isinteger(lua, index)) {
        const auto number = lua_tointeger(lua, index);
        luaL_argcheck(lua, number > 0 && number <= INT32_MAX, index, "invalid workspace number");
        return {hyprland::WorkspaceType::normal, std::to_string(number)};
    }
    auto address = argument(lua, index);
    if (address == "special") address = "special:special";
    if (address.starts_with("special:")) return {hyprland::WorkspaceType::special, std::string(address)};
    if (address.starts_with("name:")) {
        address.remove_prefix(5);
        luaL_argcheck(lua, address.find_first_not_of("0123456789") != address.npos, index, "invalid workspace name");
    }
    return {hyprland::WorkspaceType::normal, std::string(address)};
}

int switch_workspace(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    auto request = hyprland::protocol::encode_switch(workspace_target(lua, 1));
    if (!request) throw std::runtime_error(request.error().message);
    return run_operation(lua, 2, [request = std::move(*request)](Operation& job) { hyprland::command(job, request); });
}

int window_action(lua_State* lua) {
    const auto address = argument(lua, 1);
    luaL_argcheck(lua, address.starts_with("0x") && address.size() > 2 && address.size() <= 18 &&
        address.find_first_not_of("0123456789abcdefABCDEF", 2) == address.npos, 1, "invalid window address");
    static const char* actions[]{"focus", "close", "move", "resize", "fullscreen", "workspace", nullptr};
    const auto action = check_option(lua, 2, actions);
    const char* dispatcher = nullptr;
    int callback = 3;
    std::string parameters;
    switch (action) {
    case 0: dispatcher = "focus"; break;
    case 1: dispatcher = "window.close"; break;
    case 2:
    case 3: {
        dispatcher = action == 2 ? "window.move" : "window.resize";
        const auto x = check_integer(lua, 3), y = check_integer(lua, 4);
        const auto minimum = action == 2 ? -1048576 : 1;
        luaL_argcheck(lua, x >= minimum && x <= 1048576 && y >= minimum && y <= 1048576, 3, "invalid geometry");
        callback = 5;
        parameters = ",x=" + std::to_string(x) + ",y=" + std::to_string(y);
        break;
    }
    case 4:
        dispatcher = "window.fullscreen";
        luaL_checktype(lua, 3, LUA_TBOOLEAN);
        parameters = lua_toboolean(lua, 3) ? ",action=\"set\"" : ",action=\"unset\"";
        callback = 4;
        break;
    case 5: {
        dispatcher = "window.move";
        const auto selector = hyprland::protocol::workspace_selector(workspace_target(lua, 3));
        if (!selector) throw std::runtime_error(selector.error().message);
        parameters = ",follow=false,workspace=" + *selector;
        callback = 4;
        break;
    }
    }
    if (!lua_isfunction(lua, callback)) throw std::runtime_error("expected completion callback");
    auto request = std::string("/dispatch hl.dsp.") + dispatcher + "({window=\"address:" + std::string(address) + "\"" + parameters + "})";
    return run_operation(lua, callback, [request = std::move(request)](Operation& job) { hyprland::command(job, request); });
}

}

void register_commands(lua_State* lua) {
    const luaL_Reg methods[] = {
        {"list_windows", operation_call<query<hyprland::list_windows>>},
        {"window_action", operation_call<window_action>}, {"switch_workspace", operation_call<switch_workspace>},
        {"option", operation_call<option>}, {"bindings", operation_call<query<binds>>},
        {"reload", operation_call<query<reload>>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, methods, 0);
}

}
