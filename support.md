# Supported desktop stack

## Platform

Hyprworks targets released Hyprland on fully updated Arch Linux, with systemd,
a user D-Bus session and native Wayland. The dependency versions in
`CMakeLists.txt` are the build baseline, not a claim that every desktop feature
is implemented.

Upstream Wayland protocols take precedence over compositor-specific interfaces.
Released Hyprland extensions remain necessary for global shortcuts, focus grabs,
workspace capture and input capture. Staging and unstable protocol designations
are recorded by their upstream XML locations; they are not relabelled stable.
There is no X11 GUI backend or older-compositor emulation.

GUI startup requires the window, layer-shell, scaling, cursor, text-input,
activation, dialog and parent-window protocols used by the toolkit. Capture,
window observation, workspace capture, background clipboard observation, focus
grabs and global shortcuts validate their own protocol availability. Missing
feature protocols do not prevent unrelated windows from opening.

The current baseline includes Hyprland 0.57.2, Wayland 1.26, wayland-protocols 1.50,
GLib 2.90.1, systemd 262 and Lua 5.5.1. Hyprworks does not require development
branches. Hardware, permissions and running services still determine availability.

## Mechanism ownership

| Capability | Provider or interface | Current boundary |
|---|---|---|
| Windows and panels | xdg-shell, layer-shell | Native GUI |
| Input methods | text-input-v3, external IME provider | Client support; application deployment supplies provider |
| Accessibility | AT-SPI2 | Native application accessibility |
| Clipboard | ext-data-control, Wayland data device | Explicit transfer/publication; Lua owns history |
| Applications | GIO, Desktop Entry, org.freedesktop.Application | Discovery and launch submission |
| Audio | libpulse, PipeWire, pipewire-pulse, WirePlumber | Native controls; dependency services own routing |
| Network and Bluetooth | NetworkManager, BlueZ | Native state, actions and credential requests |
| Power and brightness | logind, UPower, power-profiles-daemon, device discovery | Independent native connections |
| Notifications and tray | Desktop Notifications, StatusNotifierItem, D-Bus menus | Native providers and controls; Lua presents them |
| Privilege prompts | Polkit | Native authentication-agent lifecycle |
| Keyring storage | libsecret, oo7 Secret Service | Explicit asynchronous lookup/store/remove; Lua owns persistence policy |
| Sandboxed application secrets | oo7 Secret portal | Required external backend |
| Printing | CUPS | Native discovery/submission |
| Capture | ext-image-copy-capture, PipeWire | Native capture/streams; restoration remains incomplete |
| Secure locking | ext-session-lock, PAM | Not implemented |
| Compositor idle/display controls | Idle/output protocols | Not implemented |
| Removable storage | UDisks2 | Not implemented |

## oo7

The required `oo7` package provides `oo7-daemon.service`, `oo7-portal.service`,
the Secret Service and the Secret portal. Installing a package is not the same
as arranging its session lifetime. The desktop deployment must ensure that the
daemon runs and that another provider is not competing for
`org.freedesktop.secrets`.

Use oo7's Secret portal directly. In the application's portal selection file:

```ini
[preferred]
default=hyprworks
org.freedesktop.impl.portal.Secret=oo7-portal
```

The default selection does not add interfaces absent from `hyprworks.portal`.
Background, Wallpaper, RemoteDesktop, Clipboard and USB backend integration remain
incomplete. The portal frontend supplies its own interfaces; they do not all
require corresponding Hyprworks backends.

Session deployment owns login-time keyring unlocking and any PAM configuration.
Hyprworks must not edit the system PAM stack, unlock a keyring implicitly during a
noninteractive lookup, or manage a second encrypted credential database.

`hw.keyring()` uses libsecret's asynchronous API. Lookup defaults to
`unlock=false`; applications must preserve that setting for noninteractive
NetworkManager credential requests. NetworkManager save/delete requests do not
automatically call oo7. Their owner chooses the attributes and payload encoding,
waits for storage completion and then acknowledges the request.

## Deployment contract

The Lua application supplies entry points, service lifetimes and desktop policy.
Its deployment must arrange:

- A valid logind session and systemd user-service environment.
- Wayland and desktop environment propagation to D-Bus activation.
- Activation of required agents and portal backends.
- Portal selection for its desktop identity.
- An input-method provider and required fonts/cursors.
- Persistent service entry points where work must outlive UI reload.
- Any XDG autostart integration and session-specific settings.

Hyprworks installs its executable, libraries, native helpers and protocol metadata.
It is not a session supervisor and does not install application-specific session
units or preferences. External services are required dependencies; opening one
runtime handle does not implicitly open every integration.

## Validation boundary

Production compilation and installation are necessary but not sufficient.
Secure locking, suspend/resume, output hotplug, input methods, portals and
credential prompts require live validation. Performance claims require measured
idle wakeups, frame latency, memory and capture costs.
