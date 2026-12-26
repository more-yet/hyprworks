# Architecture

Hyprworks runs Lua desktop applications on Linux and Hyprland. Lua owns
presentation, configuration and policy. Native code owns protocols, rendering,
resource lifetimes and asynchronous work.

## Source layout

| Path | Responsibility |
|---|---|
| `include/hyprworks/` | Public C++ interfaces and value types |
| `src/native/` | OS services, protocol connections, processes and files |
| `src/native/hyprland/` | Workspace and window IPC, snapshot parsing and global shortcuts |
| `src/lua/` | Lua argument conversion, handles and callback delivery |
| `src/gui/` | Wayland, scenes, rendering, input, capture and portals |
| `src/runtime/` | Invocation, event loop, reload and shutdown |
| `src/runner.cpp` | Command-line entry point |
| `src/clipboard.cpp` | Standalone Wayland selection owner and client |
| `protocols/` | Compositor protocol definitions |
| `share/` | Portal metadata and PAM service |

CMake builds `libhyprworks`, `libhyprworks-lua`, `hyprworks`, `hyprworks-clipboard` and
the private `hyprworks-launch` and `hyprworks-print` helpers. The native library is independent of Lua.
The build tree mirrors the relative layout of the installed library and helper
directories. Each library locates its helper relative to its own loaded path.
All integrations and dependencies are part of the build. The exported CMake
targets are `hyprworks::hyprworks` and `hyprworks::lua`.

## Invocation and event loop

An invocation owns a Lua state, handles, connections, scenes and jobs. Its event
loop polls readiness, advances protocols, delivers callbacks and renders dirty
surfaces on one thread. Poll generations prevent retired resources from consuming
stale readiness.

`RuntimeContext` holds the Lua state, GUI, signal and wake descriptors, reload
watch and shutdown state. `InvocationState` adds the event loop and service
bindings. GUI code and callback dispatch use only `RuntimeContext`. Feature
headers in `src/lua` define their binding state, and only the runtime integration
units include `services.hpp`. The event loop owns descriptor ordering, callback
order and shutdown.

Native connections expose `prepare_wait()` and `dispatch()`. Lua bindings retain
their handles and translate native state into snapshots, events and action
results. Results and bounded event queues remain owned until callback admission
or retirement. Retained payloads schedule delivery only when a callback exists.
Callbacks recheck handle identity after Lua allocation because finalizers can
close resources.

Long-lived service connections retire pending calls on destination-owner changes.
For finite file, desktop, monitoring and administration operations, Lua validates
arguments and reserves a slot before `Operation` starts a worker. The worker
owns the work function and emits a terminal record on completion or failure.
A full queue blocks its producer. An empty-to-nonempty
transition and worker exit wake the invocation through eventfd. Cancellation
retires the Lua references, clears queued records and wakes the producer. Jobs
occupy a slot until the worker exits. Blocking system calls can delay shutdown.
One-shot Hyprland requests have a five-second deadline, and administrative
GDBus calls allow two minutes for authorization and completion.
Protocol-requested expiry, explicit child-process timeouts, temporary-file/token
retention, coalescing, frame pacing, keyboard repeat and idle timers retain their
distinct timing semantics.

Hyprland event subscription confirms a marker before publishing a snapshot.
Handshake attempts advance only after command replies and are bounded to 16;
there is no periodic retry timer. Wayland initialization polls the display,
runtime wake descriptor and signal source together so quit/reload interrupts it.

Workspace observers check snapshot membership at admission and before sending
a switch. Direct focus and window moves can target new workspaces. All three
paths use the same selector encoding and command size limit.

Input conversion checks the fields an operation consumes. Extra table fields
are ignored. Optional portal values of an unfamiliar type use the absent-value
behavior. Identity, permission, size and protocol checks protect actual resource
invariants at boundaries.

## Scenes, rendering and input

Surfaces own element trees. Scene replacement commits atomically and retires
old element handles; explicit element IDs can preserve focus and editing state.
Layout and rendering share scene geometry. Cairo draws shared-memory Wayland
buffers, Pango handles text, and frame callbacks schedule updates.
Geometry changes mark ancestors for measurement. Intrinsic sizing descends
only into marked branches. Each child is clipped to its parent's content area,
so painting can skip a whole subtree outside the damaged region.

Wayland seats route pointer, keyboard, touch and drag events. XKB handles keyboard
state and composition; text-input-v3 integrates the session's IME. AT-SPI2 exposes
scene identities, focus and actions, with password contents kept private.

Images are immutable shared sources. A decode thread handles PNG, JPEG, WebP,
SVG and icon-theme resolution. Capture protocols produce image sources used for
previews, screenshots, recording and PipeWire streams. The capture and recording
bindings use the same image userdata conversion. FFmpeg encoding and image
publication run in bounded background jobs. Recording uses a monotonic time
origin for video and latency-adjusted PulseAudio samples. The mixer keeps two
seconds of stereo samples and delays publication by 120 ms for input skew.
Audio source loss closes frame admission and drains the mixer and encoder
through the normal stop path. A warning accompanies successful publication.
Portal printing runs CUPS in a private child process;
the print worker polls its descriptors and a cancellation event. Cancellation
terminates the helper instead of waiting on blocking CUPS calls. CUPS owns printer
discovery and transport timing. Direct printer operations run in worker threads
and cancellation cannot interrupt an in-flight CUPS call. File output retains
atomic publication.

## Service boundaries

Audio, networking, Bluetooth, media players and power services publish native
state and explicit actions. Logind, brightness, power profiles and storage have
independent connections. Applications choose devices, profiles, mount policy
and automatic actions.

UDisks2 uses sd-bus managed-object snapshots and owner-bound device identities.
Unlock requests use sensitive messages. Local cancellation retires a reply;
explicit job cancellation requests a remote operation.

Notifications, tray watching, credential agents and Polkit implement their
provider protocols. Lua controls presentation and consent. NetworkManager
credential requests and keyring storage remain separate operations composed by
the application.

Desktop discovery uses GIO. Launching runs in a short-lived helper process so
blocking library work does not hold the invocation thread. The parent tracks the
helper through a pidfd; a shared reaper owns child cleanup. A launch result reports
submission, while the application owns its subsequent lifetime.
Both private helpers exit when their parent dies.

Managed child processes stay tracked while draining. Independent scope launches
execute `systemd-run --user --scope` without a shell. The user manager owns
the resulting scope and accepts resource changes over D-Bus.
For scoped desktop launches, systemd-run enters the scope and executes the
private helper before the parent authorizes GIO submission. The helper uses
the desktop command so spawned children inherit the scope.

GSettings reads and writes run on finite workers. Key watches share a private
GLib context polled by the invocation. Change signals mark a key for delivery;
Lua receives the latest typed value during callback dispatch.
GLib's keyfile backend binds its file monitor to the context that created it.
Hyprworks opens a fresh keyfile backend for each watch and finite operation
so reloads retire the old monitors. It serializes keyfile writes within the
process because each writer replaces the whole file.

The standalone clipboard client links only the Wayland client library and
uses ext-data-control. Its foreground process owns the offered bytes.

## Secrets and authentication

Keyring connections use libsecret's asynchronous service factory and a worker
GLib context. The service subclass implements prompt completion through
libsecret's prompt virtual methods, preserving dismissal and result errors.
Provider changes retire the connection and pending operations.

One operation chain runs per keyring handle. Lookup searches, optionally unlocks
and loads a secret; removal searches and deletes serially. Tracked asynchronous
lifetimes keep the worker alive through completion and cleanup. Cancellation runs
on the worker context outside the state mutex. Native secret values retain
libsecret's secure-memory ownership.

PAM conversations run in detached native workers. Prompt IDs associate responses
with a live conversation. Authentication ends through PAM completion or explicit
cancellation; Lua owns prompt presentation and cancellation policy. Response
storage is wiped after use. Workers publish prompts and results through readiness
descriptors; bindings retain them until callback admission or retirement.
Cancellation retires authorization immediately, while native worker resources
remain owned until PAM returns. Account defaults resolve NSS in detached jobs.
Workers never enter Lua, and admission remains bounded while dependency calls finish.

Polkit owns authority registration and helper sessions. Authentication ends
through helper completion, explicit cancellation or authority loss. Lua owns
identity selection, prompt presentation and explicit cancellation.

Pinentry owns a nonblocking Assuan connection over invocation stdin/stdout.
One immutable request is active at a time. Response IDs, repetition checks,
client-requested expiry, framing and disconnect handling belong to native code; Lua supplies
the prompt and decision. Native response buffers are bounded and wiped after
writing or closure. An open pinentry connection blocks reload.

Fcitx configuration composes the existing D-Bus client with Lua editors.
Script dialogs compose entry arguments, surfaces, stdout and exit codes.
These integrations use the existing invocation and resource lifetimes.

## Locking, idle and displays

Session locking uses ext-session-lock-v1 with output-owned opaque surfaces and
dedicated surface capacity. PAM success authorizes an explicit unlock. Unlock
completion waits for Wayland synchronization before clearing the logind hint.
Lockers use persistent invocations; an active lock suppresses reload.
Connection loss leaves compositor lock enforcement intact.

Idle notification and inhibition expose compositor observations and operations.
Display heads and modes publish atomically at transaction boundaries.
Configurations use snapshot revisions and complete head sets. Output power is
a separate protocol. Lua owns suspension, display persistence and idle policy.

## Portals

The backend exports standard D-Bus interfaces and accepts calls from the current
portal frontend owner. Lua receives request snapshots and submits decisions using
request identities and revisions. Frontend replacement retires its requests,
sessions, inhibitors, notifications and prepared operations.

`portal.cpp` manages the frontend connection and session lifetimes.
`portal_lua.cpp` converts Lua requests, decisions and snapshots.
`portal_dialog.cpp` validates dialog data and completes asynchronous jobs.
`portal_stream.cpp` owns the PipeWire connection, buffer budget and frame pacing.

ScreenCast connects capture sources to PipeWire. Restoration stores monitor
names and application identities for a fresh Lua decision. RemoteDesktop uses
libeis with consent-scoped Wayland virtual keyboards and pointers. Session
retirement releases held input; output-layout changes retire coordinate mappings.

Clipboard sessions own ext-data-control devices and descriptor transfers.
RemoteDesktop requires clipboard consent; InputCapture access follows active
capture. File, account, launcher, wallpaper, background, USB and printing dialogs
share the request lifecycle while retaining their own result types.

## Ownership and shutdown

Handles belong to an invocation. Connections own pending operations; resources
remain alive through their final asynchronous use. Reconnecting restores
observation, while applications decide which mutations to submit.

File publication writes a temporary sibling, synchronizes it and renames it
atomically. Child output is drained with bounded retention until the process is
reaped. Queues, buffers, descriptors and background work have admission limits.

Reload replaces the invocation. After 50 ms without another watched change,
the runtime compiles the entry in a temporary Lua state before requesting reload.
Read and syntax errors leave the current invocation active. Explicit reloads
bypass this check. The new invocation reads the files again, and only execution
resolves modules. Persistent entries use `--no-watch` and can communicate with
reloadable UI through D-Bus.

Shutdown stops admission, retires callbacks, cancels disposable work and drains
owned jobs through the event loop. Recording finalizes admitted frames. Detached
PAM, NSS and keyring work retains native state until its dependencies finish.
Worker completion and process descriptors wake shutdown; draining does not poll
on a periodic timer.
