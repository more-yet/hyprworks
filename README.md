# Hyprworks

Hyprworks is a C++23 runtime for Lua applications on Linux and Hyprland.
It provides a command-line runner, an embeddable Lua runtime and a native
library that can be used independently of Lua.

## Capabilities

- Wayland windows, layers, popups, rendering, input, scrolling and AT-SPI accessibility.
- Hyprland window and workspace control, global shortcuts, display management and session locking.
- Image decoding, screenshots, audio and video recording, PipeWire sharing and remote input.
- D-Bus clients and services, XDG portal backends, notifications, tray menus and media controls.
- Audio, networking, Bluetooth, power, brightness, storage, printing and system settings.
- Application discovery and launching, file operations, trash, archives and clipboard transfers.
- Authentication, Secret Service, Polkit, GnuPG pinentry, processes, timers and file watches.

## Build and install

Hyprworks targets current Arch Linux with systemd. The build requires:

- A C++23 compiler, CMake 4.5+, Ninja and pkg-config.
- Lua, json-c, libsystemd, GIO, libsecret, libpulse, polkit-agent, PAM and libgpg-error.
- Wayland client, scanner and protocols; xkbcommon.
- Cairo, Pango, Fontconfig, libpng, librsvg, libturbojpeg, libwebp, GdkPixbuf and libarchive.
- AT-SPI2, PipeWire, libeis, FFmpeg with libx264 encoding, and CUPS.

[CMakeLists.txt](CMakeLists.txt) specifies minimum versions.

Service APIs require their corresponding providers at runtime. For example,
networking uses NetworkManager, Bluetooth uses BlueZ, and keyring operations use
the Secret Service on the session bus. Audio control and recording use the
PulseAudio protocol. Portal streaming uses PipeWire. See the [API guide](API.md)
for individual service requirements.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/etc
cmake --build build
sudo cmake --install build
```

The installation includes `hyprworks`, `hyprworks-clipboard`, private launch and
print helpers, libraries, headers, CMake targets, portal metadata, the `hyprworks`
PAM service and reference documentation. Packagers can stage it with `DESTDIR`.
Native clients must rebuild for each release because the library SONAMEs include
the full version.

## Command line

`hyprworks [OPTIONS] [-- ARGUMENT ...]` loads `main.lua` from the absolute
directory specified by `HYPRWORKS_CONFIG_DIR`. Local Lua modules take precedence
over the system search path.

| Option | Behavior |
|---|---|
| `--entry FILE` | Select a different filename in the entry directory |
| `--check` | Check entry syntax without executing Lua or connecting to Wayland |
| `--no-watch` | Disable automatic reload |
| `--headless` | Run without a display connection |
| `-v`, `--version` | Print the runtime version |
| `-h`, `--help` | Print usage |
| `-- ARGUMENT ...` | Pass arguments to Lua starting at `arg[1]` |

Automatic reload watches the entry and loaded local modules. An unreadable entry
or entry syntax error leaves the current invocation running. `--check` and the
reload preflight only compile the entry. Module and execution errors can still
stop a new invocation.

## Reference

- [API guide](API.md): Lua and C++ interfaces, requirements and limits.
- [Architecture](ARCHITECTURE.md): source layout, execution and ownership.
- [Road to 1.0](ROADMAP.md): compatibility goals and release criteria.
