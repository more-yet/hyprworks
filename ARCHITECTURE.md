# Hyprworks architecture

Lua owns desktop composition, appearance and application decisions. Native code
owns protocols, rendering, asynchronous work and resource lifetimes. Authored
entries, dialogs, preferences and themes live in the configuration directory.

## Ownership

```text
CLI: signals and reload loop
└─ Invocation: Lua state, wake descriptor, poll set and configuration watch
   ├─ Bindings: native connections, callbacks and pending delivery
   ├─ MIME operations: bounded prefix reads, worker and Lua delivery
   └─ Gui: Wayland display, protocol globals and memory budgets
      ├─ Surfaces: element trees, layout, interaction state and activation requests
      ├─ Seats: input, IME, selections, clipboard control and drag offers
      ├─ Window catalog: subscription, IPC query and published identities
      ├─ Capture bindings: Lua references and an owned native capture
      ├─ Portal: bus ownership, appearance, requests, sessions and PipeWire connection
      │  ├─ Dialogs: admitted metadata, document extents and offered choices
      │  ├─ Streams: an owned native capture, latest image and PipeWire node
      │  ├─ Print tokens: admitted native settings and application identity
      │  ├─ Screenshot store: sealed inputs, copy workers and retained results
      │  └─ Print/mail jobs: retained resources, cancellation and completion
      ├─ Media: capture, encoding jobs and Lua delivery
      └─ Images: pixel ownership, accounting, crop and bounded decoding
```

Each capture has one owner. The GUI indexes active captures for protocol events,
capacity accounting and shutdown; closing a capture removes it from that index.
Delivered images have independent shared ownership.

Public C++ contracts live in `include/hyprworks/`, protocol implementations in
`src/native/`, Lua translation in `src/lua/`, and display operations in `src/gui/`.
`src/runtime/` owns the event loop. `tests/` owns verification and its build targets.
Native connections also support C++ hosts.

## Execution and shutdown

Lua, protocol dispatch and PipeWire callbacks run on the invocation thread.
Image decoding, MIME detection, screenshot copying, PNG/video encoding and CUPS
operations use bounded workers.
Each job publishes completion with release/acquire ordering, wakes the invocation,
and is joined before releasing its resource owner.

Each event-loop turn prepares active resources into one reusable poll vector,
waits, reads native events, then delivers Lua callbacks and presents dirty surfaces.
Prepared descriptors and deadlines belong to that turn. Public native wait sets
carry generations to reject readiness from a replaced resource. Every prepared
Wayland read completes through `read_events` or `cancel_read`.

Quit and reload producers publish request bits before waking the invocation.
A Lua instruction hook observes requests during scripts; quit takes precedence.
Reload creates a fresh invocation.

Shutdown stops native connections and children, cancels and joins workers, closes portal
streams and captures, retires surfaces child-first, and releases the display.
Lua finalizers run while binding storage and image accounting are alive.
The wake descriptor closes after producers have finished.

## Admission and publication

Each boundary establishes the guarantees its consumers need:

- Lua readers translate types and bound allocations.
- Public native entry points admit operation inputs.
- Wire readers establish protocol types, framing and resource bounds.
- Internal operations consume admitted records.

Property readers consume recognized fields; the shared D-Bus reader skips extensions.
State that changes asynchronously is resolved at use: action targets, source
identities, editor revisions and callback registrations.

Observers assemble candidates and publish changed immutable snapshots. Lua pins
the publication while building tables. The window catalog confirms its compositor
event subscription before querying. Events invalidate in-flight queries; publication
follows event draining and Wayland synchronization. Each window record carries its
workspace relationship. Workspace snapshots cross-check workspace and output identities.

Surface updates stage properties and validate the combined content before mutation.
Tree commits resolve IDs, slider links and preserved editor state before transferring
resources. Structural commits advance the revision. Layout supplies geometry to
painting, hit testing, scrolling and IME.

## Lua delivery

Lua allocation can run author finalizers. Owning C++ locals stay outside the
`protected_call` frame whose Lua errors use longjmp. Delivery pins its binding
and callback across argument construction, then checks identity before calling Lua.

The callback dispatcher reports delivery, skipped admission or failure. Result
queues use that outcome to advance or stop. Observers deliver status, change,
then result. A result stays with the binding until callback admission or `close()`,
which consumes it once. Event batches move into local storage before delivery.
Polkit resolves prompt identity and process output advances its offset at admission.

Singleton bindings live through Lua shutdown. Multi-instance bindings are pinned
by active slots and Lua userdata; closing releases the slot and registry root.
Restart acquires an active slot for the same userdata identity.

## Protocol resources

D-Bus connections own calls, subscriptions, names, exports and incoming requests.
Exports retain vtables and their borrowed strings. Properties are encoded into
sealed messages that own descriptor duplicates; replacement commits after
admission and signal submission. Requests retain their messages until reply,
expiry, interface removal or caller departure. Received FDs are duplicated before
message release, and delivered values retain their own ownership.

Connectivity owns system-bus synchronization and a bounded operation table for
daemon calls and authentication. Prompts bind to operation and device identities.
Cancellation retires prompts, drains calls and cleanup, then releases the target.
Daemon replacement invalidates dependent work. Reads carry invalidation generations
and transient failures use delayed, budgeted retries.

Session/power owns logind, power profiles, backlight observation and inhibitor
descriptors. Session switching waits for the current session's locked hint.
Cancellation and identity replacement retire pending activation and release leases.

Portal routing authenticates bus ownership and dispatches protocol operations.
Dialog admission converts recognized fields into native records before exporting
the request. Snapshots serialize those records; decisions check the request
revision and offered choices. Completion replies and retires the export in one
operation. UI reconnection preserves requests; frontend departure retires them.

The shell owns presentation and attaches appearance in one transaction. The
persistent backend owns sessions across shell reloads. Capture selection admits
all streams before committing; PipeWire runs alongside D-Bus and Wayland.
Shortcut and input-capture sessions own their proxies, barriers and EIS handoff.
Inhibitors own logind leases; notifications own generation-bound action targets.

Print preparation retains admitted settings in application-bound, single-use
tokens. Document admission pins a descriptor and extent through worker completion.
Email callbacks use a private GLib context drained after cancellation.

Screenshot decisions transfer sealed PNG descriptors. Admission validates the
header and extent and reserves file/byte capacity. The store owns copy workers,
staging files and successful results under an exclusive directory lock. Failed
delivery and cancellation retire the output; successful delivery transfers the
path into expiring storage. Startup recovers retained results and cleans abandoned
staging files. UI reloads preserve the store and its deadlines.

Surfaces own imported parents, modal hints and activation requests. Token delivery
detaches its request before calling Lua and resolves surface lifetime after
argument allocation.

Polkit owns authority registration, helpers, offered identities and prompts.
Its private GLib context contributes descriptors to the invocation's poll set.

## Buffers, images and transfers

Presentation and capture own mapped Wayland buffers within separate budgets.
A frame callback permits presentation; buffer release permits reuse. Busy buffers
accumulate damage for later repair. Capture constraint batches establish dimensions
and formats before allocation; completed frames publish independent images.

Images charge input, pixels and resize storage to a shared budget. One worker
serves surface sources and explicit loads. Format readers establish dimensions
before allocation; JPEG decodes directly into Cairo's native opaque pixel format.
Images progress from pending through decoding to ready; capture, crop and
composition publish directly.

Image publication releases encoded input and failed surfaces, settles accounting,
then transfers immutable pixels with release/acquire synchronization. Crop belongs
to the image owner. Media exposes completed sources through shared Lua userdata.
Image accounting outlives Lua finalization.

MIME jobs admit bounded path batches, inspect regular-file prefixes off-thread and
publish ordered per-path results. Cancellation suppresses delivery; active slots
remain owned through worker joining.

Each clipboard transfer pins its selected bytes or file descriptor through
completion. Incoming file transfers own a temporary sibling until EOF.
Concurrent transfers retain the selection they started with.
Background collection owns partial representations and their aggregate byte count
under a seat/selection revision. Eligibility is checked at admission; each completed
transfer advances collection. Receiving every representation commits history and
optional persistent ownership together.
History and snapshots pin immutable payloads. A drop transfer owns its offer until
EOF, then finishes and destroys it; rejected or abandoned offers are destroyed.

Media slots retain jobs through worker joining, then release the slot before Lua
delivery. Bindings own capture and callbacks; jobs own finish, cancellation and
completion state. Workers consume immutable pixels through independent Cairo
wrappers or FFmpeg conversion. Recording uses a fixed queue and monotonic timestamps,
dropping excess frames under backpressure. PNG, print-to-file and video share the
atomic file writer.

## Processes and files

A process owns its child, pidfd, streams, bounded input queue and retained output.
Startup failure closes temporary descriptors and reaps a spawned child.
The unreaped leader reserves its process-group identity through cancellation.
Lua receives output before exit delivery.

File replacement syncs a temporary sibling and publishes it by rename.
Preference transactions hold a stable lock inode through reading, the Lua edit
callback, replacement and directory sync. Callback failure preserves the original file
and releases the lock. File watches follow atomic replacement.

## Verification

Core checks protect reentrancy, stale identities, transaction integrity, bounded
queues and resource lifetimes. Private-bus fixtures exercise ownership, request
retirement and descriptor transport. Live fixtures exercise Wayland teardown and
portal reconnection. `image-worker` isolates cross-thread publication and shutdown.

Build with `HYPRWORKS_BUILD_TESTS=ON` and run CTest. Live checks use the running
Hyprland session:

```sh
HYPRWORKS_CONFIG_DIR="$PWD/tests" build/local/hyprworks --entry gui.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" build/local/hyprworks --entry windows.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" build/local/hyprworks --entry workspace_capture.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" build/local/hyprworks --entry media.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" dbus-run-session -- sh tests/portal.sh \
  build/local/hyprworks build/local/tests/hyprworks-pipewire-capture
dbus-run-session -- sh tests/portal_public.sh \
  build/local/hyprworks build/local/tests/hyprworks-pipewire-capture
```

Portal fixtures use private D-Bus sessions and the running Wayland/PipeWire servers.
The media fixture creates temporary PNG/video files. Run the clipboard fixture
on an isolated compositor: start `tests/clipboard.lua`, then start a second
invocation with `HYPRWORKS_CLIPBOARD_SOURCE=1`. It checks both selections after
the publishing client exits.
The public fixture also requires `/usr/lib/xdg-desktop-portal`.
`tests/polkit.lua` exercises real authentication with `pkcheck`; stop the existing
session agent before running it and restore that agent afterward.
Sanitizer builds accept compiler and linker flags through CMake.
