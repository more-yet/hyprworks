#pragma once

#include <hyprworks/dbus.hpp>
#include <lua.hpp>
#include <string_view>

namespace hyprworks::lua {

void push_descriptor(lua_State* lua, const dbus::FileDescriptor& fd);
dbus::FileDescriptor& read_descriptor(lua_State* lua, int index);
void read_bus_value(lua_State* lua, int index, std::string_view signature, dbus::Value& value);
void push_bus_value(lua_State* lua, const dbus::Value& value);

}
