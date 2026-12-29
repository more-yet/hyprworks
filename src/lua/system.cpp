#include "operation.hpp"
#include "../native/system.hpp"

namespace hyprworks::lua {
namespace {

int limit(lua_State* lua) {
    const auto scope = argument(lua, 1);
    static const char* keys[] = {"MemoryMax", "CPUWeight", "TasksMax", nullptr};
    const auto key = keys[check_option(lua, 2, keys)];
    const auto value = check_integer(lua, 3);
    luaL_argcheck(lua, value > 0 && (std::string_view(key) != "CPUWeight" || value <= 10000), 3, "invalid resource limit");
    luaL_checktype(lua, 4, LUA_TFUNCTION);
    return run_operation(lua, 4, [scope = std::string(scope), key, value](Operation& job) {
        system::limit(job, scope, key, static_cast<std::uint64_t>(value));
    });
}

int cancel_print(lua_State* lua) {
    const auto printer = argument(lua, 1);
    const auto id = check_integer(lua, 2);
    luaL_argcheck(lua, id > 0 && id <= INT32_MAX, 2, "invalid print job");
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    return run_operation(lua, 3, [printer = std::string(printer), id](Operation& job) {
        system::cancel_print(job, printer, static_cast<int>(id));
    });
}

}

void push_record(lua_State* lua, const ProcessEntry& entry) {
    lua_createtable(lua, 0, 11);
    string_field(lua, "kind", "process");
    lua_pushinteger(lua, entry.pid); lua_setfield(lua, -2, "pid");
    lua_pushinteger(lua, entry.ppid); lua_setfield(lua, -2, "ppid");
    string_field(lua, "name", entry.name);
    lua_pushlstring(lua, &entry.state, 1); lua_setfield(lua, -2, "state");
    lua_pushinteger(lua, entry.user); lua_setfield(lua, -2, "user");
    lua_pushinteger(lua, entry.system); lua_setfield(lua, -2, "system");
    lua_pushinteger(lua, entry.threads); lua_setfield(lua, -2, "threads");
    lua_pushinteger(lua, entry.start); lua_setfield(lua, -2, "start");
    lua_pushinteger(lua, entry.virtual_bytes); lua_setfield(lua, -2, "virtual_bytes");
    lua_pushinteger(lua, entry.resident_bytes); lua_setfield(lua, -2, "resident_bytes");
}

void register_system(lua_State* lua) {
    const luaL_Reg monitor[] = {
        {"sample", operation_call<query<system::sample>>}, {"processes", operation_call<query<system::processes>>}, {nullptr, nullptr}};
    luaL_newlib(lua, monitor);
    lua_setfield(lua, -2, "monitor");
    const luaL_Reg printers[] = {
        {"printers", operation_call<query<system::printers>>}, {"jobs", operation_call<query<system::jobs>>},
        {"submit", operation_call<two_arguments<system::print>>}, {"cancel", operation_call<cancel_print>},
        {"pause", operation_call<one_argument<system::pause_printer>>}, {"resume", operation_call<one_argument<system::resume_printer>>},
        {"set_default", operation_call<one_argument<system::set_printer>>}, {nullptr, nullptr}};
    luaL_newlib(lua, printers);
    lua_setfield(lua, -2, "printing");
    const luaL_Reg accounts[] = {
        {"create", operation_call<two_arguments<system::create_user>>},
        {"lock", operation_call<one_argument<system::lock_user>>}, {"unlock", operation_call<one_argument<system::unlock_user>>},
        {"users", operation_call<query<system::accounts>>}, {"set_real_name", operation_call<two_arguments<system::set_real_name>>},
        {"set_icon", operation_call<two_arguments<system::set_icon>>}, {nullptr, nullptr}};
    luaL_newlib(lua, accounts);
    lua_setfield(lua, -2, "accounts");
    const luaL_Reg locale[] = {
        {"settings", operation_call<query<system::locale>>}, {"set_language", operation_call<one_argument<system::set_language>>},
        {"set_timezone", operation_call<one_argument<system::set_timezone>>}, {nullptr, nullptr}};
    luaL_newlib(lua, locale);
    lua_setfield(lua, -2, "locale");
    const luaL_Reg resources[] = {
        {"scopes", operation_call<query<system::scopes>>}, {"limit", operation_call<limit>},
        {"stop", operation_call<one_argument<system::stop>>}, {nullptr, nullptr}};
    lua_getfield(lua, -1, "process");
    luaL_setfuncs(lua, resources, 0);
    lua_pop(lua, 1);
}

}
