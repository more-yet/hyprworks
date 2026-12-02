# Hyprworks API guide

See [README.md](README.md) for setup and the [target architecture](architecture.md)
for the ownership and execution contracts.

## Surfaces and elements

Surfaces host element descriptions. `set_content` and `replace_children` commit
validated replacements; `{preserve_state = true}` retains matching explicit-ID
and kind focus, selection and scrolling. Explicit property values take
precedence. Reacquire element handles after structural changes.

Buttons activate on Space or Enter release; toggles change on Space release.
Focus and tree changes cancel pending presses. `on_input` exposes key repetition.
Nested scroll containers pass remaining movement to their ancestors and report
clamped offsets through `on_change`.

### Authored appearance and range controls

Descriptions supply `kind`; text and inputs supply a Pango `font` with family
and size. Appearance is authored through colors, spacing, borders, focus, selection
and caret properties. Element dimensions default to content and parent layout.
Windows and popups require integer `width` and `height`; layers additionally
require `edge`, `layer` and `keyboard`. A layer dimension of zero asks the
compositor to allocate that axis. Titles and application IDs are optional strings.

Inputs expose `selection_color`, `caret_color`, `caret_width` and
`placeholder_color`; focus outlines use `focus_color` and `focus_width`.
Password inputs require a one-character UTF-8 `mask`. Text clips at its bounds;
`wrap = true` enables wrapping, and `ellipsize = true` enables end ellipsis for
unwrapped text. Image sources select `path`, `icon` or `data` in that order.
Icons require `theme` and logical `pixels`; themes are resolved through
`$XDG_DATA_HOME/icons` and `$XDG_DATA_DIRS/icons`. The runtime uses compositor
surface-scale events for output scaling.
SVGs use intrinsic dimensions or explicit `pixels`, with `viewBox` aspect ratio.
Percentage-sized SVGs require `pixels`.

Sliders and scroll containers require a boolean `horizontal`. A slider owns
normalized range state and positions its direct child marked `thumb = true`.
Its children are drawing/layout elements: boxes, rows, columns, text and images.
Other children draw the track or labels. `step` supplies the keyboard
increment; `jump = true` enables track-click positioning.
A scrollbar is a slider whose `scroll_target` names a scroll container:

```lua
assert(surface:set_content {
    kind = "row", gap = 8,
    children = {
        {kind = "scroll", id = "content", horizontal = false, grow = 1,
            children = {{kind = "box", height = 1200, background = "#202630"}}},
        {kind = "slider", id = "scrollbar", horizontal = false,
            scroll_target = "content", width = 12, jump = true, step = 0.05,
            background = "#141a22",
            children = {{kind = "box", thumb = true, background = "#8ab4f8", radius = 6}}},
    },
})
```

The target belongs to a separate tree branch. Scrollbar thumb length defaults to
the viewport/content ratio; explicit dimensions override it. Scroll containers own
offsets and coalesce `on_change`. `element:state()` exposes range, press, focus,
text and geometry. Preserved sliders retain drag state while their relationships
remain compatible.

Elements accept `accessibility = {name, description, hidden, role}`. Roles are
`auto`, `group`, `label`, `image`, `button`, `checkbox`, `slider`, `textbox`,
`heading`, `link`, `list`, `list_item`, `menu` and `menu_item`. `auto` derives the
role from the element kind. `element:accessibility()` returns effective metadata,
inherited visibility and control state.

### External windows and activation

`hw.window` accepts optional `parent_window = "wayland:HANDLE"`, `modal = true`
and `activation_token = "TOKEN"` hints. It applies the hints supported by the
compositor. `hw.capabilities()` exposes `external_parent`, `modal` and `activation`.
The compositor controls placement, modality and focus.

`surface:state()` reports the live `external_parent` import and applied `modal`
hint. Parent withdrawal clears the relationship and schedules `on_configure`.
`window:activate(token)` requests focus; a token supplied before mapping is
submitted after the first buffer commit.

Call `surface:activation_token(app_id, callback)` to obtain a token for another
application. The runtime includes the requesting surface and, during an input
callback, that event's seat and serial. An empty app ID leaves the target open.
One request may be pending per surface, with a five-second deadline.
`callback(token, error)` delivers completion once. Keep the surface open until
the callback forwards the token; closing the surface cancels delivery.

## Native state and operations

Observers such as `hw.audio()`, `hw.upower()` and `hw.hyprland.workspaces()`
publish snapshots. Read them in `on_change`; use `on_status` for connection
lifecycle and `on_result` for action completion. Each setter replaces one
callback, and `nil` removes it. Status/change subscriptions also schedule an
initial delivery.

Action results stay with their binding until callback admission or `close()`,
which consumes an outstanding result once.

Use native events to update state and timers for debounce, retry and display
deadlines. Lua callbacks run serially on the invocation thread. Operational
failures return `nil, error`; malformed arguments raise Lua errors.

Lua readers check declared types at ingress and use stored table fields. Omitted
properties retain their current values. Element kinds consume their own properties
and ignore extra fields; structural properties belong to tree descriptions.
Input callbacks return a boolean or `nil`.

`hw.notifications {name = ..., vendor = ..., version = ...}` supplies the
server identity. Optional `capabilities` are strings; optional `default_timeout`
is an integer number of milliseconds used when a sender delegates expiry.
Omit it or set it to zero to keep delegated notifications until dismissal.
Positive sender timeouts take precedence.
`notifications:close(id, reason)` requires the protocol close reason.

### Window catalog

`hw.hyprland.windows()` publishes `snapshot()`, `status()`, `on_change(callback)`,
`on_status(callback)`, `restart()` and `close()`. Snapshots contain `revision` and
`windows`. Each window has `id`, `address`, `capture_id`, `class`, `title`, `width`,
`height`, `mapped` and `focused`.

The optional `workspace = {address, type, name, number}` identifies its workspace;
`address` and `type` join the workspace observer's records. `output` is the
compositor's numeric monitor ID when assigned; `number` is present for numbered
workspaces. Native events refresh membership, renames, focus and window lifetime.
Retain `id` for capture operations and resolve
relationships from the current snapshot.

### Desktop entries

`hw.desktop_entries():snapshot()` contains `revision` and `entries`.
Each entry exposes `startup_wm_class`, the desktop file's `StartupWMClass` value,
for matching window classes to applications. It preserves the declared spelling
and is an empty string when absent. Metadata changes update the snapshot revision.

`entries:launch(id, uris, action)` launches a published entry. Omit `action` for
a normal launch with up to 256 URIs; supplying an action ID selects that desktop
action and ignores `uris`.

### Content types

With `HYPRWORKS_BUILD_DESKTOP`, `hw.mime_types(paths, callback)` detects content
types asynchronously. The callback receives `(operation, results)` in input order;
each result contains `path`, `mime`, `uncertain` and `error`.

An invocation admits four operations, each with 1–256 paths of up to 4096 bytes.
Detection combines the filename with up to 16 KiB of file content. Directories
report `inode/directory`. Per-path failures populate `error`. `close()` cancels
delivery; completion closes the operation after its callback.

### Connectivity

`hw.connectivity()` observes NetworkManager and BlueZ through one system-bus
connection. It provides `snapshot`, `status`, `on_change`, `on_status`,
`on_result`, `refresh`, `restart` and `close`. Enable it with
`HYPRWORKS_BUILD_CONNECTIVITY` (requires D-Bus support).

The snapshot contains `revision`, `network`, `bluetooth`, `interactions` and `requests`.
Each service reports `phase` (`unavailable`, `synchronizing`, `ready`, `failed`),
`owner`, `error` and `agent`. Daemon replacement clears its state and pending
interactions, then synchronizes with the new owner. A failed bus connection can
be restarted. Transient synchronization failures retain the last snapshot and retry
after one, two and four seconds. Success and daemon replacement reset the retry
budget; `refresh()` starts a fresh synchronization cycle.

Object, action, request and revision IDs are decimal strings. Object dictionaries
include `id` and `path`; relationships use IDs, with `"0"` for an absent object.
Use IDs from the current snapshot for operations. Removed objects, replaced
daemons and edited connection profiles retire their old IDs.

| Snapshot | Fields |
|---|---|
| `network` | `enabled`, `wireless`, `wireless_hardware`, `state`, `connectivity`, `primary`, `devices`, `access_points`, `profiles`, `active` |
| Network device | `interface`, `address`, `type`, `state`, `reason`, `managed`, `active`, `access_point`, `profiles`, `access_points` |
| Access point | `ssid` (bytes), `address`, `strength` (0–100), `frequency`, `flags`, `wpa_flags`, `rsn_flags` |
| Saved profile | `name`, `uuid`, `type`, optional `wifi` settings |
| Active connection | `name`, `uuid`, `type`, `profile`, `devices`, `state`, `default_ipv4`, `default_ipv6` |
| `bluetooth` | `adapters`, `devices` |
| Bluetooth adapter | `name`, `address`, `powered`, `discovering`, `discoverable`, `pairable`, `discovery_owned` |
| Bluetooth device | `adapter`, `name`, `address`, `icon`, `paired`, `connected`, `trusted`, `blocked`, `services_resolved`, `uuids`, optional `rssi` and `battery` |

State codes and wireless flags retain their NetworkManager values. The shell
chooses labels, grouping, sorting and preferred devices.

#### Operations

These methods return an action ID or `nil, error`:

| Method | Operation |
|---|---|
| `set_networking(enabled)`, `set_wireless(enabled)` | Set NetworkManager networking or Wi-Fi radio state |
| `scan(device)` | Request a Wi-Fi scan |
| `activate(device, profile [, access_point])` | Activate an existing connection |
| `connect_wifi(device, settings [, access_point])` | Create a persistent, user-scoped Wi-Fi profile and activate it |
| `update_wifi(profile, settings)` | Replace wireless authentication settings while retaining other settings groups |
| `deactivate(active)`, `forget_network(profile)` | Disconnect or delete a saved profile |
| `set_bluetooth_powered(adapter, enabled)` | Set adapter power |
| `discover(adapter [, seconds])` | Acquire a discovery session for 1–300 seconds; default 30 |
| `pair(device)`, `connect_bluetooth(device)`, `disconnect_bluetooth(device)` | Pair or change device connection state |
| `set_trusted(device, trusted)`, `forget_bluetooth(device)` | Set trust or remove the device |

`on_result(connection, result)` receives `id`, `outcome`, `may_have_executed`,
`error` and `path`. Outcomes are `acknowledged`, `rejected`, `failed` and `cancelled`.
Activation results include the active connection's path. Acknowledgment means
the daemon accepted the operation; observe the snapshot for connection state.

Activation, pairing and Bluetooth connection actions own interactions. Each entry
in `interactions` contains the action `id`, `service`, device `object`, profile
`uuid` and active-connection path `active`. Wi-Fi interactions remain live through
connection establishment, including credentials requested after acknowledgment.
Each action delivers one result; snapshots describe the remaining interaction.
Results remain queued until callback admission or close.

`cancel(id)` retires an action or live interaction and its prompts. Activation
cancellation deactivates its connection, including one returned by a late reply.
Pairing sends `CancelPairing`; Bluetooth connection cancellation sends `Disconnect`.
Targets stay reserved through daemon cleanup. Each connection serializes Bluetooth
interactions and Wi-Fi interactions sharing a device or profile.

`stop_discovery(adapter)` releases the owned discovery session, including a start
awaiting its reply. Closing releases agents, prompts and discovery ownership, and
returns undelivered action results. Established connections belong to the daemons.

Wi-Fi settings accept `name`, `ssid` (1–32 bytes), `security` (`open`, `owe`,
`wpa-psk`, `sae`, `wpa-eap`), `password`, `hidden` and `autoconnect`.
Enterprise settings add `eap` (`peap`, `ttls`, `tls`), `identity`,
`anonymous_identity`, `domain`, `inner`, `ca_certificate`, `client_certificate`
and `private_key`. Certificate fields are absolute file paths. An empty CA path
uses system CAs. Defaults are open security, autoconnect enabled, PEAP and
MSCHAPv2. Empty credentials allow NetworkManager to request them through an agent.
Snapshot Wi-Fi settings contain public profile metadata.

#### Credential and pairing requests

Call `agent("network" | "bluetooth", enabled)` to register or withdraw an agent.
The snapshot's `agent` flag reports successful registration. Each native connection
uses a unique NetworkManager agent identifier. Bluetooth pairing
requires that flag; registration uses `KeyboardDisplay`. The native owner
authenticates the daemon and binds each request to its live interaction. Wi-Fi
credentials match the profile UUID; new profiles receive their UUID before submission.

Each request contains `id`, `interaction`, `service`, `kind`, device `object` and
`name`. Kinds are:

- `secrets`: `setting`, profile `uuid`, NetworkManager `flags` and required
  credential names in `fields`.
- `pin`, `passkey`: request a PIN or numeric passkey.
- `confirmation`: confirm the numeric `passkey`.
- `authorization`, `service`: authorize pairing or the service in `uuid`.
- `display_pin`, `display_passkey`: display `value`, or `passkey` and `entered`.

Respond with `respond(id, {accept = false})` to reject or dismiss, or
`{accept = true, secrets = {psk = "..."}}` for credentials,
`{accept = true, value = "123456"}` for PIN/passkey input, and
`{accept = true}` for confirmation. Passkeys use up to six digits; display them
with leading zeroes. Display requests acknowledge the daemon immediately and
remain available for presentation.

Responses validate before completing once. Interaction completion, cancellation,
expiry and object or daemon departure retire requests. Interactions last up to two
minutes; prompts share that deadline. Each connection bounds retained operations
and results to 16 and agent requests to eight.

### Session, power and brightness

`hw.session()` shares the invocation's native system-bus connection. Build with
`HYPRWORKS_BUILD_SESSION`. Its `snapshot()`, `status()`, `on_change`, `on_status`,
`on_result`, `refresh`, `restart` and `close` follow the connectivity observer contract.

The snapshot contains:

- `login`: service `phase`, `owner`, `error`, current session ID, `sessions`,
  `capabilities`, `preparing_sleep`, `preparing_shutdown`, `lid_closed`,
  `external_power`, `inhibit_delay_us`, `last_sleep` and `last_resume`. The last
  two fields are monotonic event identities, including transitions between snapshots.
- Each session: generation-bound `id`, logind `name` and `path`, `uid`, `user`,
  `seat`, `type`, `class`, `state`, `active`, `locked`, `idle` and `remote`.
- `power`: service state, active `profile`, available `profiles` and
  `performance_degraded`, from UPower PowerProfiles.
- `brightness`: backlight and keyboard-backlight devices with `id`, `name`,
  `path`, `subsystem`, `value` and `maximum`.
- `inhibitors`: acquired leases with `id`, `what`, `who`, `why` and `mode`.

Methods returning action IDs:

| Method | Operation |
|---|---|
| `perform(operation)` | `suspend`, `hibernate`, `hybrid_sleep`, `suspend_then_hibernate`, `reboot`, `power_off` |
| `lock(session)` | Request the session's locker |
| `terminate(session)` | End the selected session |
| `switch_to(session)` | Lock the current session, observe its locked hint, then activate another user's graphical session on the same seat |
| `set_brightness(device, value)` | Set an integer device level through logind |
| `set_profile(profile)` | Select an advertised power profile |
| `inhibit(what, who, why, mode)` | Acquire a logind `block` or `delay` inhibitor |

`cancel(action)` retires an outstanding action; `release(inhibitor)` closes an
acquired lease. An inhibitor's ID is its acquisition action ID. Release delay
inhibitors after handling the preparation signal. Owner loss and shutdown release
all leases. Cancellation retires local tracking and pending continuations;
the service owns operations it has already received.

Actions and retained results share a 16-entry budget; acquired inhibitors have a
separate 16-entry budget. Session/device removal retires identities immediately.
Switch cancellation prevents activation while waiting for the lock observation.

### D-Bus services

`hw.dbus {bus = "session"}` (or `"system"`) opens an asynchronous connection.
The C++ API is in [`include/hyprworks/dbus.hpp`](include/hyprworks/dbus.hpp).
Register `bus:on_event(function(bus, event) ... end)` before requesting a name.

- `bus:request_name(name)` starts acquisition of an available name.
  `name_acquired`, `name_failed` and `name_lost` events identify the name
  in `event.member`; failures include `error_name` and `error`.
- `bus:owned_names()` returns ownership acknowledged through these name operations.
  `bus:release_name(name)` completes asynchronously
  with `name_lost`; an operation already pending on that name must complete first.
  Connection closure releases its names.
- `bus:export {path, interface, timeout, methods, signals, properties}` declares
  one interface and generates introspection. Supply `timeout` (1–300000 ms) and
  at least one member:

  ```lua
  assert(bus:export {
      path = "/org/example/Service", interface = "org.example.Service", timeout = 30000,
      methods = {{name = "Stop", input = "o", output = ""}},
      signals = {{name = "Stopped", signature = "o"}},
      properties = {{name = "Version", signature = "u", value = 1, constant = true}},
  })
  ```

- Incoming `method` events contain request `id`, `sender`, address and decoded
  `arguments`. The protocol owner authorizes callers. `bus:reply(id, signature,
  arguments)` or `bus:error(id, error_name, message)` consumes a request on success.
- `bus:emit {path, interface, member, signature, arguments, destination}` sends
  a declared signal. Omit `destination` for broadcast. Arguments must match the
  declared signature.
- Remote callers read properties through `Get`/`GetAll`.
  `bus:set_property(path, interface, name, signature, value)` updates a mutable
  property and publishes `PropertiesChanged`.
- `bus:unexport(path, interface)` retires that interface's pending requests with
  `UnknownObject`. Request IDs remain unique across connection restarts.
- `expired` events include the request ID and reason for timeout, removal or
  caller disappearance. `peer_gone` identifies departed unique names for session
  cleanup. `bus:cancel(id)` cancels local reply tracking; each exported protocol
  defines remote cancellation.

Signature `h` uses owned descriptor userdata. `hw.dbus_fd(integer_fd)` and received
FDs hold close-on-exec duplicates. `fd:fileno()` borrows the number;
`fd:close()`, garbage collection and Lua `<close>` release ownership. Messages and
properties retain their own duplicates. C++ `FileDescriptor` copies share ownership.

Connections bound requests, queues, retained properties and message sizes at
admission. Observe `on_status` for transport failure and release client state.

### Desktop portals

Start the backend with `assert(hw.portal {max_fps = 30})`. It owns
`org.freedesktop.impl.portal.desktop.hyprworks` and accepts protocol calls from
the current owner of `org.freedesktop.portal.Desktop`. The desktop portal
frontend owns the application-facing API, permission policy and application launch.
`screenshot_directory` selects an absolute, private result directory; its default
is `$XDG_RUNTIME_DIR/hyprworks-screenshots`.

The shell owns `org.hyprworks.PortalUI`. Subscribe to `Changed`, then `Attach`
when the backend becomes available. Attachment publishes appearance and returns
one snapshot containing the source revision, sessions, sources and pending dialogs.

The Settings backend provides `Read`, `ReadAll` and `SettingChanged` for four keys
in `org.freedesktop.appearance`:

| Key | Type | Values |
|---|---|---|
| `color-scheme` | `u` | 0: no preference, 1: dark, 2: light |
| `accent-color` | `(ddd)` | sRGB channels in `[0,1]`; `(-1,-1,-1)` means unset |
| `contrast` | `u` | 0: no preference, 1: higher contrast |
| `reduced-motion` | `u` | 0: no preference, 1: reduced motion |

The backend retains appearance across shell reloads and frontend reconnections.
Initial values are no preference and an unset accent. Changed keys emit signals.
`ReadAll` accepts exact namespaces or trailing `*`; an empty array or string matches all.
`Read` returns `org.freedesktop.portal.Error.NotFound` for unknown namespaces or keys.

The authored UI uses the backend's `org.hyprworks.Portal` control interface
at `/org/freedesktop/portal/desktop`:

| Method | Input → output |
|---|---|
| `Attach` | `u(ddd)uu`: color scheme, accent RGB, contrast, reduced motion → `taa{sv}aa{sv}aa{sv}`: source revision, sessions, sources, dialogs |
| `Snapshot` | `""` → the same snapshot, after attaching |
| `Choose` | `ttas`: session ID, source revision, source IDs |
| `Close` | `t`: session or dialog ID; cancels a pending request or stops streaming |
| `Respond` | `ttua{sv}`: dialog or input-session ID, decision revision, response code, results |
| `NotificationAction` | `tus`: notification ID, action index, activation token |

`Changed` schedules a fresh `Snapshot`; `Failed(ts)` identifies a session and its
failure message. Signals and decisions belong to the attached UI owner.
IDs survive UI reconnection; revisions bind decisions to the displayed choices.
`parent_window` can be passed directly to `hw.window`.

#### ScreenCast

ScreenCast version 6 provides monitor and window capture, single or multiple
selection, and hidden or embedded cursors. Session dictionaries contain `id` (`t`),
`app_id`, `parent_window`, `phase`, `types` and `multiple`. Source dictionaries
contain `id`, `title`, `app_id` and `type`. Each start requires explicit selection.

The frontend returns a permission-scoped PipeWire remote. Target streams using
their `pipewire-serial` (`t`) property with `PW_KEY_TARGET_OBJECT`.
Sessions return `persist_mode = 0`. Streams deliver BGRA
frames within 4096×4096 and renegotiate dimensions on resize. `max_fps` accepts
1–60. Each invocation supports eight sessions and captures, with up to four
sources per selection. Snapshots publish up to 512 sources within a 2 MiB metadata budget.
Closing, caller departure, source loss and shutdown release sessions and streams.
Pending requests expire after three minutes; stream startup has a ten-second deadline.

#### AppChooser and Access

AppChooser version 2 implements `ChooseApplication` and `UpdateChoices`; Access
implements `AccessDialog`. The snapshot's fourth value contains pending dialog
dictionaries:

| Field | Type | Meaning |
|---|---|---|
| `id`, `revision` | `t` | Request identity and decision revision |
| `kind` | `s` | `application` or `access` |
| `app_id`, `parent_window` | `s` | Requesting application and parent identifier |
| `options` | `a{sv}` | Recognized, validated options; `modal` always present |
| `applications` | `as` | AppChooser application IDs |
| `title`, `subtitle`, `body` | `s` | Access text |

AppChooser options are `last_choice`, `content_type`, `uri`, `filename`,
`activation_token` (strings) and `modal` (boolean). Resolve IDs against
`hw.desktop_entries()` entries, including entries with `visible = false`.
Portal IDs use the desktop filename stem. `UpdateChoices` replaces the offered
applications and advances the dialog revision.

Access options are `deny_label`, `grant_label`, `icon` (strings), `modal` (boolean)
and `choices` (`a(ssa(ss)s)`). Each choice contains an ID, label, option ID/label
pairs and initial option ID. An empty options array denotes a boolean choice
using `"true"`/`"false"`; an empty initial ID leaves the initial selection to the UI.

`Respond` codes are 0 (accepted), 1 (cancelled/denied), and 2 (other failure).
Accepted AppChooser results require `choice` (`s`) from the current application
list and may include `activation_token` (`s`). Access results supply `choices`
(`a(ss)`) with a valid ID/value pair for each offered choice. Admission consumes
the recognized fields; completion projects results onto the offered choices.
Extra fields and selections are ignored.

A decision validates before replying once and retiring the request. Failed
admission leaves it pending. UI reconnection preserves requests; `Request.Close`,
UI `Close`, frontend departure and the three-minute deadline retire them.
Each invocation holds up to 16 dialogs.

#### FileChooser

FileChooser version 4 implements `OpenFile`, `SaveFile` and `SaveFiles`.
Dialogs have `kind = "files"` and a title. Options contain `mode`
(`open`, `save`, `save_multiple`), `multiple`, `directory`, `accept_label`,
`current_name`, `current_folder`, `current_file`, `filters`, `current_filter`,
`files` and choices. Filesystem byte arrays retain their terminating NUL.

Accepted results contain `uris` (`as`), choice answers and an optional offered
`current_filter`; opening may also return `writable`. Native admission normalizes
local file URIs and rejects duplicate selections. SaveFile returns one URI;
SaveFiles returns one URI per suggested name, in the same order. The UI owns
browsing, naming and overwrite decisions.

#### GlobalShortcuts and InputCapture

Sessions include `kind`, `revision` and `capabilities`. GlobalShortcuts version 1
binds up to 128 Hyprland shortcuts per session. The trigger description is
`app_id:shortcut_id`, usable in Hyprland `global` bindings. Registration completes
asynchronously; closing destroys the session's shortcut proxies.

InputCapture uses the version 2 `CreateSession2`/`Start` lifecycle and compositor
protocol version 2. Start requests appear as `kind = "input"`, `phase = "choosing"`
sessions. `Respond(id, revision, 0, {})`
grants the requested keyboard/pointer capabilities; other response codes close
the request. The backend owns zones, up to 64 validated pointer barriers, enable/
disable/release transitions and the EIS connection. `ConnectToEIS` transfers the
client endpoint once. Output changes invalidate barriers and advance `zone_set`.
Session closure destroys the compositor session and releases pending descriptors.

#### Inhibit and Notification

Inhibit reservations appear in the fourth snapshot array with `kind = "inhibitor"`,
`id`, `app_id`, `reason`, `flags` and `acquired`. Flags 1/2 reserve logout/user
switching for the shell's policy; flags 4/8 also hold native logind sleep/idle
inhibitors. Request closure, frontend departure and service loss release leases.
Monitor sessions report the current locked hint and shutdown state.

Notification version 1 publishes `kind = "notification"`, native `id`,
`notification_id`, `app_id`, title, body, priority, optional serialized icon and
actions in the fourth snapshot array. Action indexes are zero-based. Replacement
retires the previous native ID. `NotificationAction` forwards application actions
or emits the portal action signal; `Close` dismisses the notification.
The backend retains up to 32 notifications with three buttons each.

#### Account, launchers, email, printing and screenshots

- Account dialogs (`account`) supply current `id`, `name` and `image` defaults in
  options. Accepted results return those three strings after user review.
- DynamicLauncher dialogs (`launcher`) expose name, icon, launcher type, target
  and name-editability. Accepted results supply the selected `name`. Native code
  retains the validated icon; installation is performed by the portal frontend.
- Email launches the registered mail application asynchronously with escaped
  recipients, subject, body and attachment URIs. Four launches may be outstanding;
  cancellation drains native callbacks before releasing their owners.
- Print dialogs (`print`) expose `settings`, `page-setup`, `printers`, `prepare`
  and `phase` (`loading`, `choosing`, `printing`) in options. Accepted results
  provide settings and page setup. Native CUPS work runs off the invocation
  thread, with four bounded jobs and 256 MiB documents. Admission retains the
  document descriptor and its byte extent. Print-to-file publishes a new file
  atomically. PreparePrint tokens retain the selected native operation, are
  application-bound and single-use, and expire after five minutes.
- Screenshot dialogs (`screenshot`) expose interactive/target hints. Accepted
  decisions provide `image` (`h`), a sealed PNG descriptor from `source:encode`.
  The backend retains the descriptor, copies it asynchronously and returns the
  published file `uri` to the frontend. During copying, options include
  `saving = true`. The UI can close its descriptor after submitting the decision.
- Screenshot storage admits four workers within 32 files/256 MiB. Each input
  is bounded to 128 MiB and the image dimension budget. Successful results remain
  available for five minutes; reopening the backend restores their remaining
  lifetime. Expiry unlinks files while existing readers retain their descriptors.
  Cancellation and failed delivery remove owned output. Capacity is reserved
  before copying and released after worker joining or file expiry.
- Color dialogs (`color`) return `color` (`(ddd)`) with RGB channels in `[0,1]`.
- Lockdown publishes the desktop's unrestricted default policy.

### Interactive children

`hw.process(argv, options)` starts a child with nonblocking parent-side pipes.
`timeout` (1 ms–24 h) and `output_limit` (0–16 MiB **per captured stream**) are
required. Exceeding the output limit ends the job with a truncated result.
`directory` selects the working directory; `env = {KEY = "value"}` overrides
the child's inherited environment, including `PATH`.

```lua
local p = assert(hw.process({"cat"}, {timeout = 5000, output_limit = 65536}))
p:on_output(function(_, stream, bytes) print(stream, #bytes) end)
assert(p:write("one\0two") == 7)
assert(p:close_input())
```

- `write(bytes)` returns the number **queued**, possibly zero. Retry the
  unaccepted suffix in `on_drain(function(p, discarded) ... end)`. `input_limit`
  defaults to 64 KiB and can be set to 1 byte–1 MiB. `discarded` is zero on a
  successful drain, or the unsent byte count if the child closed its input.
  `close_input()` sends pipe EOF after queued bytes drain.
- `on_output(p, "stdout"|"stderr", bytes)` delivers binary chunks as they arrive,
  before `on_exit`. `read_output(stream, offset, limit)` returns a slice of the
  retained stream (zero-based offset, up to 64 KiB).
- `stdin_file` redirects input from a path; `stdout_file` and `stderr_file`
  send output directly to **new**, mode-0600 files. Paths are relative to the
  child's working directory. The capture limit applies to pipe and PTY output.
  A spawn failure can leave a created output file.
- Set `pty = {rows = 24, columns = 80, raw = false, echo = true}` to start a
  new session with a controlling terminal for all three streams. Output arrives
  on `stdout`; file redirections apply in pipe mode.
  `pty = {}` uses those defaults; raw mode defaults to echo off. `resize(rows,
  columns)` updates the terminal; `signal(number)` targets its foreground
  process group (the child's group in pipe mode). For canonical terminal EOF,
  send the configured EOF character (normally `"\4"`). `hangup()` closes the
  master immediately and continues watching
  the child until exit or timeout. Timeout, `close()` and invocation shutdown
  reap the owned child.

Use independent systemd user scopes for desktop applications. Persistent
background work can use a dedicated service entry that owns its child, lock and
session-bus name. `--no-watch` keeps that invocation running across file edits.

### Clipboard and files

Use `event.seat` from an input callback or a seat ID from `clipboard_snapshot()`.
Foreground writes require an input serial; background writes use clipboard control.

```lua
assert(hw.clipboard_write(seat, {{mime = "image/png", image = capture_event.source}}))
local types = assert(hw.clipboard_types(seat))
assert(hw.clipboard_read(seat, types[1], {file = destination, limit = 32 * 1024 * 1024},
    function(count, err) assert(count, err) end))
```

Representations also accept `{mime = "...", file = path}` or
`{mime = "...", data = bytes}`.

One write publishes up to 16 MIME representations. Captured frames encode as
PNG; inline data is binary (16 MiB total). File offers pin an open regular
file up to 256 MiB: unlinking or renaming it is safe; leave its contents
unchanged. The seat serves the selection and in-flight transfers after the
preview closes, for the lifetime of the Wayland invocation.
Omit `file` on a read to receive a byte string (up to 16 MiB); file reads
stream to a new destination (up to 256 MiB), published only at complete EOF.
Errors are delivered as `callback(nil, reason)`.

#### Background clipboard and primary selection

`hw.capabilities().background_clipboard` reports `ext-data-control-v1` support.
`hw.on_clipboard(callback, {history = true, persist = true})` attaches background
devices and delivers selection snapshots across the desktop.
Both options default to false. Passing `nil` removes the callback; omit the
options to stop history collection and persistence.

`hw.clipboard_snapshot()` returns `seats` and `history`. Seats contain `id`,
`background`, `primary_available`, and `clipboard`/`primary` records with a
generation `revision` and offered `types`. History records contain decimal-string
`id`, `seat`, `primary`, `bytes` and `types`.

- `hw.clipboard_history_read(id, mime)` returns retained bytes.
- `hw.clipboard_restore(id)` republishes an entry to its original seat/selection.
- `hw.clipboard_forget(id)` removes an entry; omit `id` to clear history.
- `hw.clipboard_types(seat, true)` queries primary selection.
- `hw.clipboard_read(seat, mime, {primary = true, limit = ...}, callback)` reads it.
- `hw.clipboard_write(seat, formats, true)` publishes it.

History retains 32 entries within 32 MiB. Collection admits up to 16
representations, 8 MiB per representation and 16 MiB per selection. Persistence
reclaims ownership only after every representation is received successfully.
History includes fresh local writes. Persistence and restoration suppress duplicate
collection. Selection replacement and disabling collection cancel pending reads.
Password-manager hints exclude collection.
History is invocation-local; Lua can use file primitives for longer-term storage.
All clipboard reads and writes share 16 transfers with five-second deadlines.

#### Drag-and-drop

Surface `on_input` receives `drag_enter`, `drag_motion`, `drag_leave` and `drop`,
including seat, coordinates and offered `types`. During enter/motion,
`hw.drag_accept(seat, mime)` accepts copy delivery; pass `nil` to reject.
During drop, `hw.drag_read(seat, mime, {limit = bytes}, callback)` receives up to
16 MiB and finishes the protocol transaction after successful EOF.
`hw.drag_start(seat, formats)` starts a copy drag during a pointer/touch press
callback. Formats use the clipboard representation contract. In-flight sends
retain their payload after the drag source is retired.

`hw.temp_file(parent)` and `hw.temp_dir(parent)` securely create a private file
or directory and return its path; the caller removes it. `hw.mkdir(path)`
creates one directory. `hw.create_file(path, bytes)` and `hw.copy_file(from,
to, byte_limit)` require a new destination.
`hw.write_file(path, bytes)` atomically replaces it.

For existing preferences use `hw.update_file(path, limit, edit)`. It takes
an exclusive, nonblocking lock on `path .. ".lock"` **before reading**, passes
the current bytes to `edit`, and keeps the lock through comparison and atomic
replacement. Return new bytes to commit, or `nil` to skip. The result is
`true` for a change, `false` for no change, or `nil, error` on operational
failure. An error raised by `edit` preserves the original file and releases the lock.
For a longer session, `local lock <close> = assert(hw.lock_file(lock_path))`
holds the lock until scope exit or `lock:close()`. All participants must use
the same lock path; leave the lock file in place between acquisitions.

### Polkit authentication

`hw.polkit()` opens the login session's authentication agent. Hyprworks verifies
the authority and owns the helper and retries; Lua supplies the prompt and the
user's choice of identity. Build with `HYPRWORKS_BUILD_POLKIT=ON`.

```lua
local agent = assert(hw.polkit())
agent:on_status(function(handle)
    local status = handle:status()
    if status.phase == "failed" then show_agent_error(status.error) end
end)
agent:on_event(function(handle, event)
    if event.kind == "request" then
        show_authentication(event.message, event.icon, event.identities,
            function(uid) assert(handle:authenticate(event.id, uid)) end,
            function() assert(handle:cancel(event.id)) end)
    elseif event.kind == "prompt" then
        show_prompt(event.text, event.echo, function(response)
            assert(handle:respond(event.id, event.prompt, response))
        end)
    elseif event.kind == "info" or event.kind == "error" then
        show_authentication_message(event.text)
    elseif event.kind == "completed" then
        hide_authentication(event.authorized, event.cancelled)
    end
end)
```

`hw.polkit` accepts optional `session` and `locale`. Request and prompt IDs are
opaque decimal strings. Choose one of the offered
`{uid, name}` identities. Each response belongs to one prompt and accepts up
to 4095 bytes of single-line text (NUL, CR and LF are invalid). Mask input
when `echo` is false and clear the editor after submission or dismissal.
`completed` reports authentication; Polkit returns the authorization decision
to the requesting application.

The agent admits one request at a time, with five seconds for registration
and five minutes per request including identity selection and retries.
`cancel(id)` dismisses it. `close()` releases the registration and callbacks;
`restart()` registers with the original options.

### Workspace captures

`hw.capabilities().workspace_capture` reports native workspace-capture support.
In a GUI invocation, capture a normal workspace by its display name and output:

```lua
local capture = assert(hw.hyprland.capture_workspace({
    name = "1", output = "DP-1", mode = "everything",
    max_width = 320, max_height = 180, max_fps = 1,
}, function(handle, event)
    if event.kind == "frame" then
        preview:set {source = event.source}
    else
        handle:close()
    end
end))
```

The compositor renders active and inactive workspaces. Required `mode = "windows_only"`
includes windows and decorations over transparency; `"everything"`
also includes the output's wallpaper, panels, pinned windows and layer surfaces.
Matching requires a unique workspace name on the selected output. The capture
keeps the native workspace identity across renames and moves.

Frames use the same immutable image sources and event fields as window captures:
`source`, `width`, `height`, `source_width`, `source_height`. Terminal events are
`"unavailable"` or `"error"` with an `error` string. `capture:close()` cancels
delivery and releases the session; already delivered image sources remain valid.
Workspace removal ends capture with `"unavailable"`. Workspace captures remain
active across window-catalog restarts and closure.

Each invocation allows eight active window, workspace, output, recording or portal captures and 128 MiB of capture
buffers per invocation, with a 64 MiB per-buffer limit. Integer
`max_width` and `max_height` default to 4096 and accept 1–8192;
`max_fps` defaults to 30 and accepts 1–60. `once = true` closes after the first
frame; `cursor = true` includes the pointer.
Frames preserve aspect ratio and are downscaled after capture: these dimensions
bound delivered images, while compositor buffers retain their native size.
Retained frame sources share the image subsystem's separate 128 MiB budget.
Release captures when their previews leave the viewport.

### Images

Image sources support PNG, JPEG, WebP and SVG. `hw.load_image(options, callback)`
loads a source independently of a surface:

```lua
local operation = assert(hw.load_image({
    path = wallpaper, max_width = 512, max_height = 512,
}, function(_, result)
    if result.success then preview:set {source = result.source} end
end))
```

Options accept `path` or encoded `data`. `max_width` and `max_height` default to
8192 and preserve aspect ratio while reducing larger images. SVGs can supply
`pixels` for their rasterization width. Completion receives `(operation, result)`
with `success`, `error` and, on success, `source`, `width` and `height`.
The operation closes after delivery; `close()` cancels delivery and discards
unfinished work. Delivered sources retain their own pixels.

An invocation admits 16 loads through the shared 32-entry decode queue.
Encoded input is bounded to 8 MiB; raster images to 8192 per axis and 16 million
pixels. Inputs, decoded pixels and resize buffers share the 128 MiB image budget.
JPEG and WebP decoding can reduce dimensions before allocating output pixels.

### Screenshots and recording

`hw.hyprland.capture_output({output = name, once = true}, callback)` captures
an output using the same options, handle and events as window/workspace capture.
Delivered sources are immutable and provide:

- `source:crop(x, y, width, height)` → cropped source in image pixel coordinates.
- `source:pixel(x, y)` → RGB numbers in `[0,1]`.
- `source:save(path, callback)` → asynchronous PNG operation.
- `source:encode(callback)` → asynchronous PNG operation returning an owned,
  sealed D-Bus descriptor in `result.fd` when D-Bus support is enabled.

`hw.compose_images{width = ..., height = ..., layers = {
{source = image, x = ..., y = ..., width = ..., height = ...}, ...}}`
composes 1–8 images over black, with scaling and clipping. Dimensions are at most
8192 per axis and 16 million pixels in total; all sources share the image budget.

With `HYPRWORKS_BUILD_RECORDING`, `hw.record({path = ..., output = name,
max_fps = 30, crop = {x = ..., y = ..., width = ..., height = ...}}, callback)`
records H.264 video in Matroska. Select an output with `output = name` or a window
with `window = catalog_id`. Crop is optional and uses captured pixel coordinates.
Capture dimensions are limited to 4096 per axis, preserving aspect ratio.

PNG and recording operations expose `status()`, `stop()` and `close()`.
`stop()` finalizes a recording; `close()` cancels and suppresses delivery.
Completion calls `callback(operation, result)` with `success`, `path`, `error`,
`bytes` and `frames`. Status also includes `phase` and `dropped` frames.
An invocation admits four media operations. Recording queues two frames, drops
excess frames, and stops after four hours or fails at 8 GiB.
File operations atomically publish a new file; cancellation and failure remove
the temporary sibling. Encoded descriptors remain valid until their last owner
closes them.

Workspace capture uses `ext-workspace-v1`,
`hyprland-workspace-image-capture-source-v1` and `ext-image-copy-capture-v1`.

## Embedding

Use `find_package(hyprworks CONFIG REQUIRED)` and link `hyprworks::hyprworks`.
For Lua execution, request `COMPONENTS lua` and link `hyprworks::lua`.
Both targets support `add_subdirectory`.

An embedder owns `hyprworks::lua::Invocation`, calls `load()` and `run()`, and
keeps it alive through cross-thread quit/reload requests. Native-only hosts
drive each connection's `prepare_wait()` and `dispatch()` themselves.
