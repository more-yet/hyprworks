#pragma once

#include "callback.hpp"
#include "operation.hpp"
#include "host.hpp"
#include "desktop.hpp"
#include "gsettings.hpp"
#include "hyprland/shortcuts.hpp"
#include "hyprland/workspaces.hpp"
#include "tray.hpp"
#include "notifications.hpp"
#include "mpris.hpp"
#include "audio.hpp"
#include "upower.hpp"
#include "connectivity.hpp"
#include "polkit.hpp"
#include "pinentry.hpp"
#include "keyring.hpp"
#include "logind.hpp"
#include "power_profiles.hpp"
#include "storage.hpp"
#include "brightness.hpp"
#include "dbus.hpp"

namespace hyprworks::lua {

void register_filesystem(lua_State* lua);
void register_commands(lua_State* lua);
void register_system(lua_State* lua);
void register_workspaces(lua_State* lua);
int dispatch_workspaces(lua_State* lua, InvocationState& state);
void register_host(lua_State* lua);
int dispatch_utilities(lua_State* lua, InvocationState& state);
void read_clock_change(InvocationState& state);
void register_polkit(lua_State* lua);
void register_pinentry(lua_State* lua);
int dispatch_polkit(lua_State* lua, PolkitBinding& binding);
void register_dbus(lua_State* lua);
void push_bus_event(lua_State* lua, const dbus::Event& event);

void register_upower(lua_State* lua);
void register_connectivity(lua_State* lua);
int dispatch_connectivity(lua_State* lua, ConnectivityBinding& binding);
void register_keyring(lua_State* lua);
int dispatch_keyring(lua_State* lua, KeyringBinding& binding);
void register_logind(lua_State* lua);
void register_power_profiles(lua_State* lua);
void register_storage(lua_State* lua);
void register_brightness(lua_State* lua);

void register_audio(lua_State* lua);

void register_mpris(lua_State* lua);

void register_notifications(lua_State* lua);
void push_notification_event(lua_State* lua, const notifications::Event& event);

void register_tray(lua_State* lua);
int dispatch_menu(lua_State* lua, MenuBinding& binding);

void register_desktop(lua_State* lua);
int dispatch_mime(lua_State* lua, InvocationState& state);

void register_shortcuts(lua_State* lua);
void push_shortcut_event(lua_State* lua, const shortcuts::Event& event);

}
