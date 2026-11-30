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
       ├─ Seats: input, IME, selection protocols and drag offers
       ├─ Clipboard: transfers, polling, history, persistence and Lua delivery
      ├─ Window catalog: subscription, IPC query and published identities
      ├─ Capture bindings: Lua references and an owned native capture
      ├─ Portal: bus ownership, appearance, requests, sessions and PipeWire connection
       │  ├─ Dialogs and sessions: admitted options, identities and protocol resources
       │  ├─ Screenshot store: copy workers and retained results
       │  └─ Print/mail jobs: retained inputs and completion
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

Validation belongs to the boundary that owns the input:

- Lua readers translate types, pin borrowed values and bound allocation.
- Public native entry points admit operation inputs.
- Wire readers establish protocol types, framing and resource bounds.
- Internal operations consume admitted records.

Readers consume recognized fields and ignore extensions. Native entry points
validate borrowed inputs before copying or submitting work. Internal operations
resolve mutable identities at use: targets, revisions and callback registrations.

Observers publish changed immutable snapshots; Lua pins them while building tables.
The window catalog subscribes before querying. Events invalidate in-flight queries,
and publication follows event draining and Wayland synchronization.

Surface updates stage properties and validate the combined content before mutation.
Tree commits resolve IDs, slider links and preserved editor state before transferring
resources. Structural commits advance the revision. Layout supplies geometry to
painting, hit testing, scrolling and IME.

## Lua delivery

Lua allocation can run author finalizers. Owning C++ locals stay outside the
`protected_call` frame whose Lua errors use longjmp. Delivery pins its binding
and callback across argument construction, then checks identity before calling Lua.

Observers deliver status, change, then result. A result stays with the binding
until callback admission or `close()`, which consumes it once. Event batches move
into local storage before delivery. The dispatcher reports admission or failure
so queues advance at the point ownership transfers to Lua.

Singleton bindings live through Lua shutdown. Multi-instance bindings are pinned
by active slots and Lua userdata; closing releases the slot and registry root.
Restart acquires an active slot for the same userdata identity.

## Protocol resources

D-Bus connections own calls, subscriptions, names, exports and requests. Exports
retain vtables and borrowed strings. Sealed property messages own descriptor
duplicates; replacement commits after admission and signal submission. Requests
retain messages until reply or retirement. Received descriptors are duplicated
before message release.

Connectivity binds daemon calls and authentication prompts to operation/device
identities. Cancellation retires prompts and drains calls before releasing targets.
Daemon replacement invalidates dependent work; retries are delayed and bounded.

Session/power owns system-bus observation and inhibitor descriptors. Switching waits
for the current session's locked hint; cancellation releases pending activation
and leases. Polkit owns authority registration, helpers, identities and prompts.

Portal admission authenticates bus ownership and converts options into native
records before exporting requests. Decisions resolve request revisions and offered
choices. Completion replies and retires the export together. Shell reconnection
preserves requests; frontend departure retires them.

The shell owns presentation. The persistent backend owns sessions across shell
reloads. Capture selection admits all streams before committing; PipeWire runs
alongside D-Bus and Wayland. Sessions retain their captures, protocol proxies and
leases.

Printing retains settings in application-bound, single-use tokens and pins document
descriptors through worker completion. Email drains its private GLib context after
cancellation.

Screenshot admission validates sealed PNG descriptors and reserves capacity. The
store owns workers, staging files and expiring results under a directory lock.
Failure retires output; successful delivery retains its path. Startup recovers
results and cleans abandoned staging files.

Surfaces own imported parents, modal hints and activation requests. Token delivery
detaches its request before calling Lua and resolves surface lifetime after
argument allocation.

## Buffers, images and transfers

Presentation and capture own mapped Wayland buffers within separate budgets.
A frame callback permits presentation; buffer release permits reuse. Busy buffers
accumulate damage for later repair. Capture constraint batches establish dimensions
and formats before allocation; completed frames publish independent images.

Images charge input, pixels and resize storage to a shared budget. One worker
serves surface sources and explicit loads. Format readers establish dimensions
before allocation. Images progress from pending through decoding to ready;
capture, crop and composition publish directly.

Publication releases encoded input and failed surfaces, settles accounting, then
publishes immutable pixels with release/acquire synchronization. Shared image
userdata retains pixels; accounting outlives Lua finalization.

MIME jobs admit bounded path batches, inspect regular-file prefixes off-thread and
publish ordered per-path results. Cancellation suppresses delivery; active slots
remain owned through worker joining.

Clipboard owns transfer polling, callbacks, history and shutdown. Transfers pin
payloads through completion; file reads own a temporary sibling until EOF.
Seat/selection revisions bind partial background collections to their source.
Replacement or disabling collection retires pending reads. Receiving every
representation commits history and optional persistent ownership together.
History and snapshots retain immutable payloads. Drop transfers own offers until
completion and finish successful protocol transactions before destroying them.

Media slots retain jobs through joining and release the slot before Lua delivery.
Bindings own capture and callbacks; workers consume immutable pixels. Recording
bounds queued frames and drops excess input. PNG, print-to-file and video share
the atomic file writer.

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
build="$HOME/tmp/hyprworks"
HYPRWORKS_CONFIG_DIR="$PWD/tests" "$build/hyprworks" --entry gui.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" "$build/hyprworks" --entry windows.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" "$build/hyprworks" --entry workspace_capture.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" "$build/hyprworks" --entry media.lua
HYPRWORKS_CONFIG_DIR="$PWD/tests" dbus-run-session -- sh tests/portal.sh \
  "$build/hyprworks" "$build/tests/hyprworks-pipewire-capture"
dbus-run-session -- sh tests/portal_public.sh \
  "$build/hyprworks" "$build/tests/hyprworks-pipewire-capture"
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
