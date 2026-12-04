# Runtime architecture

Hyprworks executes Lua desktop applications on Linux and Hyprland. Lua owns
presentation, configuration and desktop policy. Native code owns protocol
connections, rendering, resource lifetimes and asynchronous work.

## Layout

| Directory | Responsibility |
|---|---|
| `include/hyprworks/` | Public C++ APIs and value types |
| `src/native/` | OS protocols, processes, files and service connections |
| `src/gui/` | Wayland, scenes, input, accessibility, clipboard and media |
| `src/lua/` | Lua conversion, handles and callback delivery |
| `src/runtime/` | Invocation, event loop and shutdown |
| `tests/` | Resource lifetime, concurrency and transaction checks |

## Backend boundaries

- Audio, MPRIS, UPower, NetworkManager and BlueZ expose backend state and explicit
  operations. Applications choose devices, players, connection settings and
  automatic actions.
- Logind owns session identities, power actions and inhibitor descriptors.
  Power profiles owns its daemon connection. Brightness owns device discovery
  and authorized writes. None requires another handle to be running.
- Desktop entries use GIO for discovery, monitoring and asynchronous launch.
  Launch completion reports submission, not application readiness.
- Notifications, tray watching, credential agents, Polkit and portals implement
  their standard provider protocols. Applications decide which process owns a
  provider and how its requests are presented.
- Wayland surfaces, rendering, input, accessibility, clipboard transfers and
  capture belong to the GUI runtime. Applications own layout, appearance,
  history, save choices and workflows.
- D-Bus, processes, files, watches and timers are general primitives, not an
  application supervisor or privileged command service.

## Execution

An invocation owns its Lua state, connections, surfaces and asynchronous jobs. One
event-loop thread advances protocols, delivers callbacks and renders dirty
surfaces. Poll results carry generations so retired resources cannot consume
stale readiness.

Image decoding runs on a dedicated thread. Media encoding, file copying, MIME
detection, desktop actions and CUPS calls run as bounded background jobs. These threads publish
results and wake the event loop; they never enter Lua or mutate scenes. Queues,
retained output and resident memory have explicit limits.

Lua arguments and protocol messages are validated at ingestion. Internal
consumers use the validated data. Callback delivery retains its owner and
rechecks identity after allocation, because Lua finalizers may close or replace
resources.

## Ownership

Handles belong to their invocation. Closing a handle retires callbacks and
releases its resources after outstanding native work has stopped. Descriptors
and immutable payloads are retained through their last use.

Scene replacements commit atomically. Structural changes retire old element
handles; stable element IDs can preserve focus and editing state. Accessibility
uses the same scene identities and excludes password contents.

Connections own their pending operations. Remote-owner replacement retires
dependent identities. Reconnecting restores observation without replaying
mutations. Cancellation of a local reply does not undo a remote side effect.

Applications select profile settings, session-switch sequencing, clipboard
retention and portal policy. Native bindings preserve backend data rather than
reconstructing it from desktop forms. Logind, power profiles and brightness have
independent connections and failure boundaries.

The portal exposes requests and decisions directly to its Lua owner. Standard
portal protocols and caller authentication stay native; an application chooses
whether to forward requests to another process. No private UI service is required.

File publication uses a temporary sibling, synchronization and atomic rename.
Failures distinguish unpublished output from output whose durability could not
be confirmed. Child processes retain their identities and streams until reaped;
output limits bound retention while reads continue.

## Reload and shutdown

Reload replaces the entire invocation. Applications choose separate process
lifetimes for work that must survive a presentation reload, using D-Bus for
communication and `--no-watch` for persistent entries.

Shutdown stops admission, cancels disposable work and drains background jobs through
the event loop. Recording finalizes admitted frames. Job inputs and wake
descriptors remain alive until completion. A failed shutdown is reported through
the process exit status. A running GIO desktop-action call cannot be interrupted;
its cancellation suppresses delivery while teardown waits for the call to return.

## Build

Every build includes the native and Lua libraries, GUI and desktop integrations.
GUI startup requires the supported Wayland protocols; `--headless` runs without
a display connection. CMake exports `hyprworks::hyprworks` and `hyprworks::lua`.

The retained checks include pre-rewrite API references and are not all compatible
with this API. Live Wayland, capture and portal validation requires an isolated
desktop session.
