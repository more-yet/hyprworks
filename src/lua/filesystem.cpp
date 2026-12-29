#include "operation.hpp"
#include "../native/filesystem.hpp"

namespace hyprworks::lua {
namespace {

int permissions(lua_State* lua) {
    const auto path = argument(lua, 1);
    const auto mode = check_integer(lua, 2);
    luaL_argcheck(lua, mode >= 0 && mode <= 07777, 2, "invalid permission bits");
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    return run_operation(lua, 3, [path = std::string(path), mode](Operation& job) {
        fs::permissions(job, path, static_cast<unsigned>(mode));
    });
}

}

void push_record(lua_State* lua, const FileEntry& entry) {
    const auto& info = entry.info;
    const auto type = S_ISREG(info.st_mode) ? "file" : S_ISDIR(info.st_mode) ? "directory" :
        S_ISLNK(info.st_mode) ? "symlink" : "special";
    const std::string_view path = entry.path;
    const auto slash = path.rfind('/');
    lua_createtable(lua, 0, 12);
    string_field(lua, "kind", "entry");
    string_field(lua, "path", path);
    string_field(lua, "name", slash == path.npos ? path : path.substr(slash + 1));
    string_field(lua, "type", type);
    lua_pushinteger(lua, info.st_mode & 07777U); lua_setfield(lua, -2, "mode");
    lua_pushinteger(lua, info.st_uid); lua_setfield(lua, -2, "uid");
    lua_pushinteger(lua, info.st_gid); lua_setfield(lua, -2, "gid");
    lua_pushinteger(lua, info.st_size); lua_setfield(lua, -2, "size");
    lua_pushinteger(lua, info.st_mtim.tv_sec); lua_setfield(lua, -2, "modified");
    lua_pushinteger(lua, info.st_mtim.tv_nsec); lua_setfield(lua, -2, "modified_ns");
    identifier(lua, info.st_dev); lua_setfield(lua, -2, "device");
    identifier(lua, info.st_ino); lua_setfield(lua, -2, "inode");
}

void push_record(lua_State* lua, const ArchiveEntry& entry) {
    lua_createtable(lua, 0, 4);
    string_field(lua, "kind", "entry");
    string_field(lua, "path", entry.path);
    string_field(lua, "type", entry.type);
    lua_pushinteger(lua, entry.size); lua_setfield(lua, -2, "size");
}

void register_filesystem(lua_State* lua) {
    lua_getfield(lua, -1, "fs");
    const luaL_Reg files[] = {
        {"enumerate", operation_call<one_argument<fs::enumerate>>}, {"metadata", operation_call<one_argument<fs::metadata>>},
        {"usage", operation_call<one_argument<fs::usage>>}, {"copy", operation_call<two_arguments<fs::copy>>},
        {"move", operation_call<two_arguments<fs::move>>}, {"remove", operation_call<one_argument<fs::remove>>},
        {"thumbnail", operation_call<one_argument<fs::thumbnail>>}, {"chmod", operation_call<permissions>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, files, 0);
    lua_pop(lua, 1);
    const luaL_Reg trash[] = {
        {"put", operation_call<one_argument<fs::trash>>}, {"enumerate", operation_call<query<fs::list_trash>>},
        {"restore", operation_call<one_argument<fs::restore>>}, {"remove", operation_call<one_argument<fs::remove_trash>>},
        {"empty", operation_call<query<fs::empty_trash>>}, {nullptr, nullptr}};
    luaL_newlib(lua, trash);
    lua_setfield(lua, -2, "trash");
    const luaL_Reg archive[] = {
        {"enumerate", operation_call<one_argument<fs::list_archive>>}, {"create_zip", operation_call<two_arguments<fs::archive_directory>>},
        {"extract", operation_call<two_arguments<fs::extract>>}, {nullptr, nullptr}};
    luaL_newlib(lua, archive);
    lua_setfield(lua, -2, "archive");
}

}
