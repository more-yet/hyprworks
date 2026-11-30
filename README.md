# Hyprworks

A C++ runtime for building Hyprland desktop shells in Lua.

Lua defines the desktop, theme and interaction policy. Hyprworks provides native
services, windows, input, rendering and asynchronous work in a shared event loop.

[API guide](API.md) · [Architecture](ARCHITECTURE.md)

## Build and run

Use a C++23 compiler, CMake, Ninja and pkg-config. Dependencies and feature
options are listed in [CMakeLists.txt](CMakeLists.txt).

```sh
cmake -S . -B build/local -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DHYPRWORKS_BUILD_TESTS=ON
cmake --build build/local
ctest --test-dir build/local --output-on-failure
HYPRWORKS_CONFIG_DIR=/path/to/shell build/local/hyprworks
```

`HYPRWORKS_BUILD_GUI=OFF` builds a headless runtime;
`HYPRWORKS_BUILD_LUA=OFF` builds the native library.
Desktop integrations have individual `HYPRWORKS_BUILD_<FEATURE>` options.
GUI image loading uses libpng, librsvg, libjpeg-turbo and libwebp.
`SESSION` adds logind, brightness and power-profile integration. `PORTAL` uses
CUPS for printing; `RECORDING` uses FFmpeg (`libavcodec`, `libavformat`,
`libavutil`, `libswscale`) and its libx264 encoder.

## Author a shell

Keep entries, dialogs, preferences and themes in your configuration directory.
Set `HYPRWORKS_CONFIG_DIR` to its absolute path. Hyprworks loads `main.lua`;
`--entry FILE` selects another entry. Modules resolve relative to the entry,
and local file edits reload the invocation.

For example, a simple clock bar:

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

The [API guide](API.md) covers elements, native observers, D-Bus services,
processes, clipboard, authentication and capture.

## Desktop services

Install with `cmake --install build/local` using your chosen
`CMAKE_INSTALL_PREFIX`. Packages can stage the install with `DESTDIR`.
GUI builds install services for the enabled features:

| Service | Configuration entry |
|---|---|
| `hyprworks.service` | `main.lua` |
| `hyprworks-polkit.service` | `polkit-agent.lua` |
| `hyprworks-portal.service` | `portal-service.lua` |

These belong to `graphical-session.target` and read `HYPRWORKS_CONFIG_DIR`
from the user manager. The packaged environment generator defaults it to
`$XDG_CONFIG_HOME/hyprworks` when `XDG_CONFIG_HOME` is absolute.
After providing the entries, enable the services you use:

```sh
systemctl --user daemon-reload
systemctl --user enable --now hyprworks.service hyprworks-polkit.service hyprworks-portal.service
```

### Portals

Hyprworks provides capture, file and application selection, printing, shortcuts,
input capture and desktop-service portals. The shell supplies appearance, dialogs
and decisions through the backend control API. The backend retains requests and
resources across shell reloads. [hyprworks.portal](share/hyprworks.portal) lists
the implemented interfaces.

Start it from `portal-service.lua`:

```lua
assert(require("hyprworks").portal {max_fps = 30})
```

Select it in your desktop's `xdg-desktop-portal` configuration:

```ini
[preferred]
default=hyprworks;
```

Restart `xdg-desktop-portal.service` after changing routes.
See the [portal API](API.md#desktop-portals) for shell integration.

## Development

CTest covers resource lifetimes, transaction integrity, reentrant callbacks and
bounded work. [tests/](tests/) owns the test targets and live Wayland/portal fixtures.
Run live fixtures in a Hyprland session; [Verification](ARCHITECTURE.md#verification)
lists the commands.

For C++ embedding, link `hyprworks::hyprworks` or `hyprworks::lua` through CMake.
See [Embedding](API.md#embedding) for the host lifecycle.
