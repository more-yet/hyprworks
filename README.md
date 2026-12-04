# Hyprworks

A native runtime for building your own Hyprland desktop in Lua.

Create bars, docks, launchers, settings windows and desktop services. Lua defines
the layout, appearance and behavior; Hyprworks provides rendering, input and
connections to the operating system.

## What you can build with it

- **Desktop UI:** windows, layer-shell panels, popups, text, images, buttons,
  inputs, scrolling, keyboard focus and AT-SPI2 accessibility.
- **Compositor tools:** workspace and window observers, global shortcuts,
  previews and focus control.
- **System controls:** audio, networking, Bluetooth, power, brightness and
  login-session actions.
- **Desktop services:** notifications, tray menus, media controls, application
  discovery, clipboard transfers, keyring access and Polkit authentication.
- **Capture and sharing:** screenshots, recordings, PipeWire streams and an
  `xdg-desktop-portal` backend with Lua-driven dialogs.
- **Application infrastructure:** timers, asynchronous processes, file watching,
  atomic file updates and D-Bus clients and services.

## Requirements

Use Linux with systemd, D-Bus and a current Hyprland session. GUI startup checks
the required Wayland protocols.

Building requires a C++23 compiler, CMake 4.5+, pkg-config and these development
libraries:

- Lua, json-c, libsystemd, GIO, libsecret, libpulse and polkit-agent
- Wayland client, scanner and protocols; xkbcommon
- Cairo, Pango, Fontconfig, libpng, librsvg, libturbojpeg and libwebp
- AT-SPI2, PipeWire, FFmpeg with libx264 encoding, and CUPS

[CMakeLists.txt](CMakeLists.txt) specifies minimum versions. All integrations are
built together. Runtime integrations use NetworkManager, BlueZ, UPower,
power-profiles-daemon, logind, Polkit, PulseAudio-compatible audio, PipeWire, CUPS
and the AT-SPI2 bus. Keyring integration requires oo7's Secret Service.
Portal integration uses `xdg-desktop-portal`, the Hyprworks backend and oo7's
Secret backend. See the [supported stack](support.md) for service activation and
portal selection.

## Build and install

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
```

Set `CMAKE_INSTALL_PREFIX` when configuring to choose an installation directory.
The installation includes the `hyprworks` executable, C++ libraries and headers,
the private launch helper, and portal metadata.

## Create your desktop

Create a directory for your Lua files and save this as `main.lua`:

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

Run it inside Hyprland with an absolute configuration path:

```sh
HYPRWORKS_CONFIG_DIR="$HOME/my-desktop" hyprworks
```

Modules resolve from your configuration directory. Local Lua edits reload the
application automatically. Use `--entry FILE` for another entry point,
`--no-watch` to disable source watching, and `--headless` for services that do
not need Wayland.

Your Lua code chooses the process layout, theme, preferences and service
lifetimes. Work that must survive UI reloads belongs in a separate persistent
process; D-Bus connects it to your UI.

## Learn more

- [API guide](API.md): UI elements, native services, portals and asynchronous work.
- [Runtime architecture](architecture.md): ownership, execution and shutdown.
- [Supported stack](support.md): providers, deployment requirements and remaining gaps.
- [C++ embedding](API.md#embedding): use `hyprworks::hyprworks` or
  `hyprworks::lua` from CMake.
