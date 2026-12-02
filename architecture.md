# Hyprworks architecture

This is the normative target architecture for `hyprworks` and
`hyprworks-config`. It defines the contracts the implementation must enforce;
the existing implementation does not yet satisfy all of them.

## Invariants

1. Every mutable resource and operation has one authoritative owner.
2. Views own presentation, subscriptions and disposable preparation work.
   Services own accepted operations and session state.
3. Closing or reloading a view releases only resources owned by that view.
4. Admission transfers ownership of operation inputs to the executing service.
   Completion and cancellation are explicit domain events.
5. Reconnection restores observation. It never replays a mutating command.
6. Resource capacity is reserved before admission. Work per event-loop turn,
   retained data and worker concurrency are bounded.
7. Validation occurs at trust boundaries. Internal code consumes established
   contracts and checks identities when mutable targets are resolved.
8. The product has one complete build and one required dependency profile.

## Process topology

```text
systemd user manager / graphical-session.target
├── hyprworks-desktop.service        desktop-service.lua, stable invocation
│   ├── desktop service interfaces
│   ├── portal backend
│   └── native connections, session state and accepted operations
├── hyprworks.service                main.lua, reloadable shell
├── hyprworks-polkit.service         polkit-agent.lua, stable authentication UI
└── Settings application             settings-window.lua, on demand

systemd system manager
└── hyprworks-package.service        privileged native transaction worker,
                                    activated on demand
```

Shell and Settings communicate directly with the desktop service over the
session bus. Settings communicates directly with the package worker over the
system bus. Applications communicate with the portal backend through
`xdg-desktop-portal`. Polkit communicates directly with the authentication agent.
Each process connects directly to Wayland when it needs display protocols.

The desktop service replaces the existing standalone portal host. It owns
`org.hyprworks.Desktop`, `org.freedesktop.impl.portal.desktop.hyprworks`,
`org.freedesktop.Notifications` and `org.kde.StatusNotifierWatcher`. Their D-Bus
activation records select the same user unit. Domain modules share a process
and event loop while retaining separate state and resource ownership. There is
one desktop owner per user session bus; name acquisition enforces this invariant.

The package worker owns `org.hyprworks.PackageTransaction` on the system bus.
It replaces the shell's update forwarding service and user-owned transaction
controller. Its lifetime follows the transaction, including across logout.
Installed worker code and policy are root-owned; it never loads user Lua.

These are the execution boundaries. Domain modules use direct calls within a
process. There are no per-feature daemons, forwarding brokers, generic service
registries or workflow engines.

## Ownership

| Owner | State and resources |
|---|---|
| Desktop connectivity module | NetworkManager/BlueZ connections, agents, device identities, interactions and credential requests |
| Desktop session module | logind, power profiles, brightness write queues, session actions and inhibitor leases |
| Desktop audio/media modules | Audio connection and write queues, MPRIS players, UPower observation and recovery |
| Desktop notification/tray modules | Notification records, timers and actions; tray watcher, item identities and menu protocol work |
| Desktop clipboard module | Selection ownership, transfers, bounded history and retained payloads |
| Desktop capture module | Admitted screenshots, saves, recordings, their inputs, workers and results |
| Desktop portal module | Frontend requests, consent records, sharing/input sessions, shortcut registrations, print/mail work and published screenshot results |
| Desktop configuration module | Validated preferences, revision, file watches, commits and generated application appearance |
| Shell and Settings | Surfaces, scenes, input/focus, drafts, subscriptions, file browsing, thumbnails and preview captures |
| Polkit agent | Authentication request, helper conversation, credential buffers and its dialog |
| Package worker | Authorization, pacman process group, terminal I/O, progress, questions and durable transaction result |

The operating-system daemons remain authoritative for their devices. Desktop
modules own their observation and outstanding requests, rather than independent
copies of device truth.

Application catalogs and compositor catalogs are bounded read-only observations
local to their consumer. Presentation captures stay local and end with their
view. Launching an application transfers its execution to an independent
systemd user scope. These paths do not require a desktop-service relay.

Each native connection implements its protocol state machine. Its owning Lua
module holds only additional desktop policy and composite workflows. Views
derive progress, prompts and enabled controls from published state.

## Code and dependency direction

```text
Lua entry point
├── presentation modules → desktop client → D-Bus → desktop domain modules
└── desktop domain modules → Lua bindings → native protocol/worker APIs

presentation modules → Lua bindings → native display/scene APIs
runtime → explicit resource polling, dispatch and shutdown
```

| Location | Responsibility |
|---|---|
| `include/hyprworks/` | Concrete native API contracts and public value types |
| `src/native/` | OS protocols, process/file primitives and native service state |
| `src/gui/` | Wayland resources, scenes, rendering, input, accessibility and capture/media implementations |
| `src/lua/` | Type conversion, handle ownership and protected callback delivery |
| `src/runtime/` | Invocation, event loop, resource registration and teardown |
| `hyprworks-config/shell/` | Explicit entry points, desktop policy and presentation |
| `tests/` | Lifecycle, concurrency, trust-boundary and transaction verification |

Native protocol implementations do not call presentation modules. Lua bindings
do not decide whether a user operation should survive a view. Its service
ownership already determines that lifetime.

Shell and Settings share a small desktop-client module for owner tracking,
snapshot caches and subscriptions. It contains concrete domain methods and
wire decoding, with no command routing language or second operation state machine.

Each invocation owns its Lua state, connections, display resources and workers.
Reload still destroys the entire invocation. The desktop and authentication
entries run without source watching; their resources therefore survive shell
invocation replacement.

## IPC and identity contracts

- Desktop interfaces are typed, domain-specific D-Bus methods. They expose
  commands, snapshots and change notifications, never arbitrary Lua/native calls.
- A remote identity is `(unique bus owner, domain, monotonically increasing ID)`.
  Replacement allocates a new ID. IDs are never recycled within an owner epoch.
  Reusable native storage slots use local generations to fence stale work.
- Snapshots are immutable, revisioned and scoped to a domain. Clients install
  their subscription before reading the initial snapshot and reread when a
  newer revision arrives during that read.
- Change notifications are coalesced invalidations. A slow or reconnecting
  client reads current state; the service does not retain an event log for it.
  Each client has at most one snapshot read in flight per domain and remembers
  the newest invalidation revision.
- A client pins calls and snapshots to the unique owner. Owner replacement
  invalidates cached identities, pending replies and consent decisions together.
- Descriptors are duplicated or adopted at admission and owned through use.
  Validate file type, size, access and required seals before accepting them.
  Pixels and document contents travel through descriptors or PipeWire, rather
  than large D-Bus value trees.
- Message sizes, item counts, descriptors and outstanding calls have fixed
  limits. Capacity failure returns an error before effects begin.

Runtime, configuration and wire contracts ship as a matched release. Clients
check the desktop interface version once when attaching and report an
incompatible installation. Compatibility adapters and feature negotiation are
outside this architecture.

## Operation contract

### Admission

The executing domain performs the following sequence:

1. Authenticate the caller and validate arguments and current target identity.
2. Reserve an operation slot, required memory and completion-record capacity.
3. Acquire the input descriptors, immutable payloads and other required resources.
4. Insert the operation into the owner's bounded table, then schedule execution.
5. Reply with its ID. Admission means responsibility has transferred.

A rejected request has no external effect. An admitted request survives loss of
the submitting view and its bus connection. A timeout or lost admission reply
means the caller does not know whether admission occurred; it must inspect
current state instead of automatically submitting again.

Service operations retain data and identities, never closures referencing
surfaces or client Lua objects.

### Progress and completion

An operation is admitted, active, then terminal. Each domain defines the active
phases required by its protocol, such as awaiting credentials or finalizing a
file. Terminal outcomes distinguish success, failure, confirmed cancellation
and an indeterminate external outcome.

The owner quiesces its local workers, classifies the outcome and makes one
terminal transition. It publishes the result before releasing the operation
slot. Delivery to a client does not consume the result. Each domain retains
terminal records for up to five minutes, with at most 64 records; oldest terminal
records are evicted first. An expired result is reported as unknown. Active
operations are never evicted to make room.

Persistent output remains independent of result retention. Preferences and
completed files survive process restart. Clipboard history and ordinary job
records are session-memory state. Backend failure ends that continuity; clients
must invalidate its epoch and expose interrupted or indeterminate work.

### Dismissal, cancellation and shutdown

| Event | Contract |
|---|---|
| View closes | Unsubscribe, close its surfaces and cancel its preparation work |
| Shell reloads or crashes | Service operations and session state continue; new shell reads snapshots |
| User requests cancellation | Domain checks the current phase and requests cancellation where supported |
| User stops a recording | Stop acquisition, drain admitted frames, finalize and publish the file |
| Target or daemon disappears | Retire dependent identities; publish failure or indeterminate outcome |
| Service shuts down | Stop admission and drain owners according to their domain shutdown contract |

Cancelling a local reply handler does not cancel a remote side effect. A
cancellation request is not a terminal outcome until the domain establishes it.
An irreversible phase rejects cancellation explicitly.

Caller-owned protocol leases, including portal sessions and inhibitors, retain
their protocol-defined owner. Closing their actual caller's session releases
them. A shell window displaying that lease is only an observer.

## Domain contracts

### Connectivity, session and devices

Agents are registered for the desktop-service lifetime. Credential requests are
bound to the authenticated daemon, target and interaction, including interactions
originating outside Hyprworks. The shell is the single prompt presenter; Settings
can initiate device operations without becoming an agent or prompt owner.

Prompt replies carry request identity and revision. Presentation loss keeps the
request pending until its existing deadline; it never accepts credentials or
consent implicitly. Credential bytes are excluded from snapshots, logs and
completion records and released after use.

Accepted session actions and device writes survive view dismissal. A user switch
locks the source and observes its locked state before activating the target.
Brightness and volume writes retain the latest desired value per target and
serialize writes through the domain owner.

### Capture, clipboard and portals

The service owns admitted screenshot pixels before returning a capture token.
A preview receives an immutable descriptor; `SaveScreenshot(token, destination)`
retains the service's input through file publication. Closing the preview cannot
invalidate that input. Unused capture tokens have bounded retention.

Recording owns acquisition, encoding and output in the desktop service.
Bounded frame queues drop excess capture input rather than grow. Graceful stop
and service shutdown finalize accepted frames. Finalization failure is reported
and never presented as a successfully saved recording.

Clipboard ownership and history remain in the service's Wayland connection.
Collections are bound to seat and selection revisions; all retained MIME
representations commit together. Password-manager exclusion hints are honored.
History is memory-only, bounded by bytes and entries, and explicitly clearable.

The portal backend authenticates its frontend independently of desktop clients.
Only the registered shell UI owner can submit portal decisions; Settings does
not acquire this authority. Decisions resolve request revision, application and
offered source identities before use. Frontend loss retires its requests and
leases; shell loss preserves them within their deadlines.

Print jobs pin document descriptors and consume application-bound, single-use
preparation tokens. Published portal screenshots have a separate bounded store
and expiry policy from user-requested permanent saves.

### Configuration and files

The desktop configuration module is the single in-product preference writer.
Settings submits validated edits with an expected revision. The owner locks,
checks the disk baseline, atomically replaces the file and publishes a new
revision. External editor changes enter through the same validation path.
Invalid input preserves the last valid state; conflicting edits are rejected.

Preferences and theme changes update data. Presentation clients apply the new
revision and rebuild affected scenes within their existing invocation. They do
not restart desktop services.

Generated files use Hyprworks-owned paths and application includes. An integration
that must edit a shared file has one format-specific, locked keyed updater that
preserves unrelated content. Installation follows the same ownership rule.

File replacement writes and syncs a temporary sibling, atomically publishes it,
then syncs the directory before reporting durable success. Creation uses
no-replace semantics. Overwriting an existing user destination requires an
explicit overwrite operation. Publication is irreversible; cleanup removes only
unpublished files owned by that operation. A post-publication sync failure
reports that the file was published but durability could not be confirmed.

### Processes and privileged updates

The process owner retains PID, pidfd, process-group identity and streams until
exit is observed and the child is reaped. Cancellation sends a signal and returns
to the event loop. Signal failure is observable. Reaping a potentially live child
must never block dispatch, callback delivery or invocation shutdown.

Output retention uses bounded buffers while continuing to drain streams.
Reaching a log limit truncates retained history, rather than terminating a
mutating operation. Deadlines report stalled work; termination policy belongs
to the operation owner.

The root-owned package worker authorizes each controlling caller through polkit,
accepts a fixed upgrade operation and bounded answers, and owns the pacman child
and its cgroup under systemd. Its interface cannot supply arbitrary executables,
environment variables, scripts or paths. It serializes transactions and persists
the final result outside a user's runtime directory.

The worker continues through client loss and logout. Questions and answers are
revision-bound. Once package mutation begins, UI cancellation and logging limits
cannot terminate it. The worker durably records transaction start before mutation
and completion afterward. An unfinished record at startup blocks new admission
until administrative reconciliation; startup never replays package mutation.

## Event loop, rendering and accessibility

Each process has one event-loop thread for its protocol state and callbacks;
runtime invocations also confine Lua and scene mutation to that thread.
A turn prepares a reusable poll set, waits, reads bounded native
events, advances operations, delivers callbacks and presents dirty surfaces.
Prepared readiness carries generations. Every prepared Wayland read completes
with either a read or cancellation.

Image decoding, MIME inspection, encoding, screenshot copying and CUPS work use
bounded workers. Owners specify queue length, resident-byte budget, item size,
concurrency and deadline behavior as named constants. Reserve capacity before
queueing; release it only after the worker and its consumers relinquish ownership.
Workers publish immutable results, wake the loop and never enter Lua or mutate
scenes. D-Bus calls advance asynchronously through the loop. Blocking third-party
calls execute outside the event-loop thread.

Expected device/protocol errors become domain state. A failed MPRIS player or
tray item cannot invalidate healthy peers. Recoverable connection loss schedules
one reconnect timer per owner with delays of 1, 2, 4, 8, 16, then 30 seconds;
success resets the delay. Permanent configuration errors wait for corrected
configuration. Recovery restores subscriptions and snapshots only.

Native/Lua delivery pins the binding and callback across argument construction,
then rechecks generation and callback identity before invocation. Lua allocation
can run finalizers; owning C++ locals remain outside longjmp-protected frames.
Removed subscriptions and retired scene identities cannot receive callbacks.

Scenes validate and stage changes before committing. Stable element identities
preserve input state; structural replacement retires stale events. Surfaces own
their popups and focus leases and close children first. Frame readiness permits
presentation; buffer release permits reuse. Images, capture buffers and
presentation buffers have explicit memory accounting.

The native scene exports an AT-SPI2 accessible tree, actions, text/value state,
focus and change events. Accessibility identities follow scene generations.
Password fields expose their role and state without exposing secret text.
All shell, Settings, portal and authentication controls use this same bridge.

## Startup, reload and shutdown

1. The graphical session supplies its Wayland and D-Bus environment to systemd.
2. The desktop service binds required protocols, loads validated configuration,
   creates its domain owners and exports its interfaces before announcing ready.
   Its unit uses `Type=notify`; every activation name selects that unit.
3. Shell, Settings and the authentication agent attach to current configuration
   and required service state. External daemon availability is published per domain.
   Shell startup is ordered after desktop readiness. Backend loss invalidates
   client state and triggers reattachment without restarting presentation.
4. Shell source reload replaces only the shell invocation. Desktop and
   authentication service code changes require explicit service restarts.
5. Graphical-session shutdown stops admission, closes presentation, releases
   protocol leases and asks domain owners to drain. Media finalizes and process
   termination/reaping advances through the event loop.
6. Completed workers are joined before their input storage, Lua binding storage,
   display and wake descriptor are released. The wake descriptor closes last.

User services have a finite systemd stop deadline of 15 seconds. If an external
call or child prevents draining, the process remains owned until exit or supervisor
termination; cleanup must not free resources beneath a running worker. Forced
termination is interruption, not successful completion. The independently
supervised package worker is outside graphical-session shutdown.

## Required platform and dependencies

Hyprworks targets Linux with systemd, a session/system D-Bus and Hyprland with
Lua configuration support. Every shipped build includes the native library,
Lua runtime, GUI, accessibility and every desktop integration described here.
Headless execution is a process role, not a separate build configuration.

| Layer | Required dependencies |
|---|---|
| Build | C++23 compiler and C compiler, CMake >= 4.5, Ninja, pkg-config, threads |
| Native protocols | json-c >= 0.19, libsystemd >= 262, wayland-client and wayland-scanner >= 1.26, wayland-protocols >= 1.50 |
| Lua and desktop integration | Lua >= 5.5.1, gio-unix-2.0 >= 2.90.1, libpulse >= 17, polkit-agent-1 >= 128 |
| Rendering and images | xkbcommon >= 1.13.2, Cairo, PangoCairo, libpng, librsvg, libturbojpeg >= 3, libwebp, Fontconfig |
| Capture and printing | PipeWire >= 1.4, FFmpeg libavcodec/libavformat/libavutil/libswscale with libx264 encoding, CUPS >= 2.4 |
| Session services | logind, NetworkManager, BlueZ, UPower, power-profiles-daemon, polkit, PipeWire/WirePlumber and pipewire-pulse, CUPS, AT-SPI2 bus/registry |
| Desktop services | xdg-desktop-portal, oo7 Secret portal, hyprlock, hypridle, hyprpaper |
| Helpers and assets | hyprctl, coreutils, util-linux, findutils, GIO tools, xdg-utils, pacman, pacman-contrib, Papirus icons and the fonts declared by the installed theme |

The display contract requires compositor v6, xdg-shell v6, seat v8, output v4,
layer-shell v4, xdg-output v3, data-device v3, text-input v3 and input-capture v2.
It also requires shared memory, viewporter, fractional scaling, cursor shape,
tablet v2, xdg-foreign v2, activation, dialogs, ext-data-control, ext-foreign-toplevel-list,
ext-image-capture-source, ext-image-copy-capture, ext-workspace and Hyprland
focus-grab, global-shortcuts and workspace-capture protocols. Bind the specified
interfaces once at their supported minimum versions; reject an incompatible
compositor before admitting dependent work.

Build discovery requires every library and generated protocol. Installed runtime
dependencies are package requirements. Feature-specific build options,
`HYPRWORKS_HAS_*` branches, stub implementations and alternate provider paths
are removed as the implementation adopts this contract.

Portal routing maps the interfaces in `share/hyprworks.portal` to Hyprworks and
Secret to oo7. There is no fallback provider chain.

Required software does not imply that hardware, printers, media players or
remote daemons are continuously present. Missing devices are empty domain state;
temporary disconnection is unavailable state with bounded recovery. Admission
checks that state once; views consume the published capabilities.

## Verification

Changes must preserve these observable contracts:

- Closing a view or reloading the shell during connection, save or recording
  leaves the accepted operation owned and observable.
- Clipboard content survives source-client exit and shell replacement; configured
  byte and entry limits remain enforced.
- Shell and Settings observe the same operation and device identities. Stale
  requests, owner replacement and late replies cannot affect replacement objects.
- Reconnection cannot duplicate a command; expired results remain distinguishable
  from success.
- Signal failure cannot block the event loop or prematurely release child
  ownership. Output truncation cannot terminate an update.
- File failures preserve the previous destination or accurately report committed
  publication. Preference conflicts cannot silently lose an edit.
- Failed peers remain isolated; worker queues and memory remain within budget.
- Surface teardown, Lua finalization and accessibility requests cannot access
  retired state or expose credentials.
- Portal decisions remain bound to frontend, application, request and UI owner.

Core checks exercise ownership, concurrency and transaction integrity.
Private-bus fixtures exercise identities and reconnects. Live Wayland fixtures
exercise display, focus, capture and sharing. Clipboard lifecycle checks require
an isolated compositor; authentication and package checks require isolated
service environments.

The existing build/test entry points are:

```sh
cmake -S . -B build/local -G Ninja -DCMAKE_BUILD_TYPE=Debug -DHYPRWORKS_BUILD_TESTS=ON
cmake --build build/local
ctest --test-dir build/local --output-on-failure
```

`tests/gui.lua`, `tests/windows.lua`, `tests/workspace_capture.lua`,
`tests/media.lua`, `tests/clipboard.lua`, `tests/portal.sh` and
`tests/portal_public.sh` provide the existing live fixtures. Passing the current
suite alone does not establish conformity with the target ownership contracts.
