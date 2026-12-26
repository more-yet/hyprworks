# Hyprworks

A native runtime for building your Hyprland desktop in Lua.

Build bars, docks, launchers, settings windows and desktop services. Lua defines
the layout, appearance and behavior; Hyprworks provides rendering, input and
connections to the operating system.

## Features

- Windows, panels, popups, text, images, controls, scrolling and accessibility.
- Workspace and window control, global shortcuts, previews and Hyprland inspection.
- Audio, networking, Bluetooth, power, brightness, displays and removable storage.
- PAM session locking, idle notifications and output power control.
- Notifications, tray menus, media controls, application launching, secrets, Polkit and GnuPG pinentry.
- Screenshots, mixed audio and video recording, PipeWire sharing, remote input and portal dialogs.
- Asynchronous file operations, trash, ZIP creation, archive extraction and thumbnails.
- Monitoring, systemd application scopes, startup entries, GSettings, printing, account and locale settings.
- Timers, processes, watches, clipboard transfers and D-Bus clients and services.

## Install

Hyprworks targets current Hyprland on Arch Linux with systemd and a user D-Bus
session. All build dependencies are required:

- A C++23 compiler, CMake 4.5+, Ninja and pkg-config.
- Lua, json-c, libsystemd, GIO, libsecret, libpulse, polkit-agent, PAM and libgpg-error.
- Wayland client, scanner and protocols; xkbcommon.
- Cairo, Pango, Fontconfig, libpng, librsvg, libturbojpeg, libwebp, GdkPixbuf and libarchive.
- AT-SPI2, PipeWire, libeis, FFmpeg with libx264 encoding, and CUPS.

[CMakeLists.txt](CMakeLists.txt) specifies minimum versions.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/etc
cmake --build build
sudo cmake --install build
```

The installation provides `hyprworks`, `hyprworks-clipboard`, C++ libraries and headers, portal metadata,
and the `hyprworks` PAM service.
Packagers can stage installation with `DESTDIR`.

Version 0.7.0 changes the Lua API. Files, processes, desktop integration, clipboard
and recording use `hw.fs`, `hw.process`, `hw.desktop`, `hw.clipboard` and
`hw.media`. See the [API guide](API.md) for current names and operation lifetimes.
Trash browsing requires the GVfs trash backend. User profiles use AccountsService,
and audio recording accepts PulseAudio sources, including PipeWire-Pulse sources.
`hw.gsettings` uses GIO and the schemas installed on the system. For GNOME
appearance keys such as `color-scheme`, install `gsettings-desktop-schemas`.

## Create an application

Create `~/.config/my-desktop/main.lua`:

```lua
local hw = require("hyprworks")

local bar = assert(hw.layer {
    edge = "top", layer = "top", keyboard = "none",
    width = 0, height = 32, exclusive = true,
})

assert(bar:set_content {
    kind = "text", id = "clock", font = "Sans 12",
    color = "#ffffff", background = "#202630",
})

local minute = assert(hw.timer(0, function(timer)
    assert(bar:find("clock"):set {text = os.date("%H:%M")})
    timer:start((60 - os.time() % 60) * 1000)
end))
assert(hw.on_clock_change(function() minute:start(0) end))
```

Run it inside Hyprland:

```sh
HYPRWORKS_CONFIG_DIR="$HOME/.config/my-desktop" hyprworks
```

`HYPRWORKS_CONFIG_DIR` is an absolute directory. Local modules load from that
directory, and editing them reloads the application. Run `hyprworks --check`
with the same environment to check the entry's Lua syntax before starting it.
The check does not execute code, follow `require` calls or connect to Wayland.
If the entry is unreadable or has a syntax error during automatic reload,
Hyprworks reports the error and keeps the current application running.
Module errors and runtime errors can still stop the new invocation.

| Option | Use |
|---|---|
| `--entry FILE` | Select an entry other than `main.lua` |
| `--check` | Check the selected entry and exit with 0 on success or 1 on failure |
| `--no-watch` | Run a persistent entry without source watching |
| `--headless` | Run a service entry without a display connection |
| `-- ARGUMENT ...` | Pass arguments to Lua |

Use separate persistent entries for portal dialogs, agents and locking so they
can run independently of UI reloads. Your application chooses the theme,
preferences, consent dialogs and automatic actions.

## Set up the desktop session

Install and configure the desktop providers:

| Integration | Provider |
|---|---|
| Audio and sharing | PipeWire, pipewire-pulse, WirePlumber |
| Network and Bluetooth | NetworkManager, BlueZ |
| Power and storage | logind, UPower, power-profiles-daemon, UDisks2 |
| Authentication | Polkit and the `hyprworks` PAM service |
| Secrets | oo7-daemon and oo7-portal |
| Application portals | xdg-desktop-portal and your Hyprworks portal entry |
| Printing | CUPS |
| Accessibility and input | AT-SPI2 and a Wayland IME such as Fcitx5 |

Run Hyprland in a logind session. A session manager such as UWSM can manage its
systemd user environment. Import the compositor environment before starting GUI
services:

```sh
dbus-update-activation-environment --systemd WAYLAND_DISPLAY XDG_CURRENT_DESKTOP HYPRLAND_INSTANCE_SIGNATURE
```

### Persistent services

For a portal entry at `~/.config/my-desktop/portal.lua`, create
`~/.config/systemd/user/my-desktop-portal.service`:

```ini
[Unit]
Description=My desktop portal
PartOf=graphical-session.target
After=graphical-session-pre.target

[Service]
Type=dbus
BusName=org.freedesktop.impl.portal.desktop.hyprworks
Environment=HYPRWORKS_CONFIG_DIR=%h/.config/my-desktop
ExecStart=/usr/bin/hyprworks --no-watch --entry portal.lua
Restart=on-failure

[Install]
WantedBy=graphical-session.target
```

The entry creates `hw.portal` and handles decisions in `on_change`; see the
[portal API](API.md#desktop-portals). Reload user units with
`systemctl --user daemon-reload`, then enable the unit with
`systemctl --user enable --now my-desktop-portal.service` inside the session.

For D-Bus activation, create
`~/.local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.hyprworks.service`:

```ini
[D-BUS Service]
Name=org.freedesktop.impl.portal.desktop.hyprworks
Exec=/usr/bin/systemctl --user start my-desktop-portal.service
SystemdService=my-desktop-portal.service
```

### Portals and secrets

Select the backends in `~/.config/xdg-desktop-portal/hyprland-portals.conf`:

```ini
[preferred]
default=hyprworks
org.freedesktop.impl.portal.Secret=oo7-portal
```

Use the desktop name from `XDG_CURRENT_DESKTOP` for the filename prefix. Arrange
for oo7's `oo7-daemon.service` and `oo7-portal.service` to run in the user session.
`hw.keyring()` accesses oo7 through libsecret; the portal frontend uses oo7's
Secret backend. Login-time keyring unlocking is configured in the login manager.

### Locking and idle policy

Run the locker entry with `--no-watch`. Create `hw.session_lock`, draw each
supplied output surface, answer PAM prompts, and call `unlock()` after successful
authentication. The installed PAM service uses Arch's `system-auth`; select
another configured service with `pam_service`.

For automatic suspension, wait for the lock's `locked` phase before suspending.
Use logind delay inhibitors during suspend preparation. A terminated locker
leaves the compositor locked, so configure the session's locker recovery.

### GnuPG pinentry

Create a `pinentry.lua` entry in your application directory using `hw.pinentry()`.
Handle requests and render prompts through the [pinentry API](API.md#gnupg-pinentry).
Create an executable launcher such as `~/.local/bin/hyprworks-pinentry`:

```sh
#!/bin/sh
export HYPRWORKS_CONFIG_DIR="$HOME/.config/my-desktop"
exec /usr/bin/hyprworks --no-watch --entry pinentry.lua -- "$@"
```

Set its absolute path in `~/.gnupg/gpg-agent.conf`:

```ini
pinentry-program /home/YOUR_USER/.local/bin/hyprworks-pinentry
```

Run `gpgconf --reload gpg-agent` after changing the configuration. The launcher
runs inside the graphical session and needs its Wayland environment. GnuPG's
arguments are passed to Lua. The entry
reserves stdin/stdout for the pinentry protocol and writes diagnostics to stderr.
Handle passphrase entry, repetition, confirmation and `MESSAGE` prompts in Lua.
GnuPG informational prompts sent as `CONFIRM --one-button` are rejected.

### Input-method settings and script dialogs

Fcitx5 settings are available through `hw.dbus`. Use the
[Fcitx configuration interface](API.md#fcitx-configuration) to edit global
preferences, groups, input methods and addon settings through the running engine.

Implement script dialogs as Lua entries run with `--no-watch`. Read caller
arguments from `arg`, render a window, write accepted values to stdout and use
`hw.quit(code)` to return the application's exit status.

## Reference

- [API.md](API.md): Lua UI, services, portals and C++ embedding.
- [ARCHITECTURE.md](ARCHITECTURE.md): source layout, execution and ownership.
- [Road to 1.0](ROADMAP.md): compatibility goals and release criteria.
