#include "../operation.hpp"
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

int window(lua_State* lua) {
    const auto address = argument(lua, 1);
    luaL_argcheck(lua, address.starts_with("0x") && address.size() > 2 && address.size() <= 18 &&
        address.find_first_not_of("0123456789abcdefABCDEF", 2) == address.npos, 1, "invalid window address");
    static const char* actions[]{"focus", "close", "move", "resize", "fullscreen", "workspace", nullptr};
    const auto action = check_option(lua, 2, nullptr, actions);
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
        const auto number = check_integer(lua, 3);
        luaL_argcheck(lua, number > 0 && number <= INT32_MAX, 3, "invalid workspace number");
        parameters = ",follow=false,workspace=" + std::to_string(number);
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
        {"clients", operation_call<query<hyprland::list_windows>>}, {"window", operation_call<window>},
        {"option", operation_call<option>}, {"bindings", operation_call<query<binds>>},
        {"reload", operation_call<query<reload>>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, methods, 0);
}

}
