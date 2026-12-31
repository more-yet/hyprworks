# Hyprworks

Hyprworks runs Lua applications on Linux and Hyprland. Use the `hyprworks`
command, embed the Lua runtime in C++23, or use the native library directly.
See the [API guide](API.md) for Lua functions and C++ integration.

## Version 2.0

Three Lua contracts changed in 2.0:

- [Input and element events](API.md#surfaces-and-elements) include only fields
  that apply to their kind. For example, a key event has no `x` or `y`.
- [One-shot Hyprland calls](API.md#headless-hyprland-ipc) are now named
  `list_windows`, `window_action` and `switch_workspace`. These replace
  `clients`, `window` and `workspace`, respectively. `windows()` and
  `workspaces()` still return observers.
- [Observers](API.md#native-state-and-operations) return `true` or `nil, error`
  from `refresh()`. Check the result before waiting for changes.

Use `surface:hit_id(x, y)`, `surface:focused_id()` and `element:contains(x, y)`
to query controls directly. Layers can omit dimensions that fill between
opposite edges. Scroll containers and sliders default to vertical.

Rebuild C++ clients for 2.0.1. The libraries use full-version SONAMEs and
the [CMake package](API.md#embedding) requires an exact version. Packagers
must include `hyprworks-record-2.0.1.so` and keep the FFmpeg dependency.

The documented Lua API and command-line options are the compatibility
contract for 2.x. Minor releases may add fields, methods and options.
Applications should ignore unfamiliar fields. Incompatible changes to
these contracts require a new major version.

Run `hyprworks --check` with `HYPRWORKS_CONFIG_DIR` set to check the entry,
then run the application to check its imports and services.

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
- Cairo, Pango, libpng, librsvg, libturbojpeg, libwebp, GdkPixbuf and libarchive.
- AT-SPI2, PipeWire, libeis, FFmpeg with libx264 encoding, and CUPS.

[CMakeLists.txt](CMakeLists.txt) specifies minimum versions.

Service APIs require their providers at runtime, such as NetworkManager for
networking and BlueZ for Bluetooth.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/etc
cmake --build build
sudo cmake --install build
```

Use `DESTDIR` to stage an installation. The private launch and print helpers
and the versioned recording module default to `lib/hyprworks` under the install
prefix. Set `CMAKE_INSTALL_LIBEXECDIR` to choose another directory. The native
library locates them relative to its own installed path. The recording worker
loads FFmpeg on first use.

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

Hyprworks watches the entry and loaded local modules by default. See
[entry and lifetime](API.md#entry-and-lifetime) for reload behavior.

## Known limitations

- Hyprland can omit preferred scale updates for mapped popups. A popup
  follows the last scale the compositor sent for that surface.
- For a GStreamer sink that accepts any media type, specify
  `video/x-raw,format=BGRA` after `pipewiresrc` to negotiate ScreenCast video.
- GVfs can temporarily omit an item restored and immediately trashed again.
- Under memory pressure from images or large file and descriptor reads,
  Lua may run a full collection, which can interrupt rendering on large heaps.
  Retained images still count toward the 128 MiB limit.
