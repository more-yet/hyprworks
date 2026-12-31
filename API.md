# Hyprworks API guide

See [README.md](README.md) for installation, command-line options and
[changes in 2.0](README.md#version-20).

## Entry and lifetime

`local hw = require("hyprworks")` loads the runtime API. `hw.version` is the
runtime version string, also printed by `hyprworks --version`.
`arg[0]` is the absolute entry path. Arguments following `--` start at `arg[1]`.
The entry must be a regular Lua source file of at most 4 MiB. Local module
lookup tries `?.lua` and `?/init.lua` under the entry directory first.

Returning from the entry starts the event loop. `hw.quit(code)` requests
shutdown with an integer status from 0 to 255. `hw.reload()` requests a fresh
invocation with the same entry and arguments. Handles and Lua state belong to
one invocation. An active session lock or pinentry connection prevents reload.
`--no-watch` disables automatic reloads; SIGHUP still requests a reload.
SIGINT and SIGTERM request shutdown. Shutdown takes precedence over reload.

Automatic reload compiles the entry and previously loaded local modules
(256 paths total). Read or syntax errors leave the current invocation running.
After deleting a module, remove its import and use SIGHUP or `hw.reload()` to
bypass this check. New imports and execution errors can stop the replacement.

### Choosing an asynchronous API

| Task | Return value | Delivery |
|---|---|---|
| [Run a finite operation](#finite-operations) | Operation handle | A final callback argument receives records and completion. `cancel()` stops delivery. |
| [Observe state](#native-state-and-operations) | Observer handle | `on_change` signals when to read `snapshot()`. `on_status` tracks the connection. |
| [Submit an observer action](#native-state-and-operations) | Action ID | Match the ID in `on_result` to the submitted request. |
| [Capture frames](#workspace-captures) | Capture handle | The callback receives frames until completion or `close()`. |
| [Record media](#screenshots-and-recording) | Media handle | `stop()` finalizes the file and delivers a result. `close()` cancels delivery. |

## Finite operations

The asynchronous functions in this section take a final callback and return
an operation or `nil, error` on admission failure. The callback receives
`(operation, event)`. `event.kind` identifies a record, followed by one
`complete` or `error` event. The latter carries `event.error`. `op:cancel()`
suppresses further callbacks and requests cancellation. It cannot roll back
published changes or recall requests already submitted to other services.
The operation also supports Lua's `<close>`. Keep that variable in scope until
the work should stop. The invocation retains active handles automatically.

An invocation accepts eight concurrent operations, each with a 128-record
queue. It delivers up to 32 events per operation per turn. The slot is free
before the `complete` or `error` callback runs. A cancelled worker occupies
its slot until it finishes.

Directory, archive and process listings can wait for up to 32 entries or the
end of the scan before waking an idle event loop. This can delay the first
result, especially on slow filesystems. Each entry gets its own callback in
scan order.

### Files, trash and archives

For example, this headless directory listing accepts a path after `--`:

```lua
local hw = require("hyprworks")
assert(hw.fs.enumerate(arg[1] or ".", function(_, event)
    if event.kind == "entry" then
        print(event.type, event.size, event.name)
    elseif event.kind == "error" then
        io.stderr:write(event.error, "\n")
        hw.quit(1)
    elseif event.kind == "complete" then
        hw.quit(0)
    end
end))
```

The table omits the final callback. Paths are Linux byte strings without NUL.

| Function | Records and behavior |
|---|---|
| `hw.fs.enumerate(path)` | Immediate children in filesystem order. Each `entry` has `path`, `name`, `type`, `mode`, `uid`, `gid`, `size`, `modified`, `modified_ns`, `device` and `inode`. The last two are decimal strings. |
| `hw.fs.metadata(path)` | One `entry`, using the link's own metadata for symlinks. |
| `hw.fs.usage(path)` | `usage` with `total`, `free` and `available` bytes, `files` and `free_files` counts as strings. |
| `hw.fs.copy(from, to)` | Recursive, new destination only. `progress` gives `name`, `bytes` and `total` for the current file; `copied` gives `name` and `bytes`. |
| `hw.fs.move(from, to)` | No-replace rename. Across filesystems, copy and remove each successful entry, emitting `moved` and file progress. |
| `hw.fs.remove(path)` | Permanent recursive removal. `removed` gives `name`. |
| `hw.fs.chmod(path, mode)` | Set numeric permission bits on one entry without following the final link. |
| `hw.trash.put(path)` | Move to the desktop trash through GIO. |
| `hw.trash.enumerate()` | `entry` with opaque `name`, `original`, `deleted` and `size`. |
| `hw.trash.restore(name)` | Return an entry to its original location without replacing existing files. |
| `hw.trash.remove(name)` | Permanently delete one item using its opaque `name` from `enumerate()`. Emits `removed` with `name`. |
| `hw.trash.empty()` | Permanently delete all trash entries, emitting `removed` with `name`. |
| `hw.archive.enumerate(path)` | `entry` with `path`, `type` and `size` for formats recognized by libarchive. |
| `hw.archive.create_zip(directory, path)` | Write a new ZIP outside the source tree, emitting `entry` with `path`. |
| `hw.archive.extract(path, directory)` | Extract into a new private directory, emitting `entry`. Reject links, special files, absolute paths and `..` components. Limit: 100,000 entries and 8 GiB expanded. |
| `hw.fs.thumbnail(path)` | `thumbnail` with cached PNG `path`, `width` and `height` in the XDG large thumbnail cache. GdkPixbuf input up to 128 MiB and 64 megapixels. |

Recursive operations have a depth limit of 128. Copies preserve symlinks and
ordinary permission bits. Ownership, ACLs, hard-link relationships and extended
attributes are outside this copy contract. Regular file publication is atomic;
tree changes can be partial after cancellation or failure. Trash browsing,
restoration and permanent deletion require a working `trash:///` backend such as GVfs.
Pass the exact entry name to `restore` and `remove`, never the original path or a URI.

### Applications, system settings and monitoring

These functions also take the final operation callback:

| Function | Records and behavior |
|---|---|
| `hw.desktop.handlers(type)` | `handler` with desktop file `id`, `name` and boolean `default`. Use a MIME type or `x-scheme-handler/SCHEME`. |
| `hw.desktop.associate(type, id)`, `dissociate(type, id)`, `set_default(type, id)` | Update the user's GIO application associations. |
| `hw.desktop.open_uri(uri [, scope])` | Submit an absolute URI to its registered handler. An optional short scope name launches the handler in its own systemd user scope. |
| `hw.desktop.startup()` | XDG autostart `startup` entries with `id`, `path` and boolean `hidden`, in directory precedence order. |
| `hw.desktop.enable_startup(id)`, `disable_startup(id)` | Write the user autostart entry with `Hidden` cleared or set. Existing desktop conditions still apply. |
| `hw.monitor.sample()` | Linux `cpu`, `memory`, `disk`, `network` and `gpu` records. CPU values are cumulative ticks, with `ticks_per_second`. Memory keys follow `/proc/meminfo` in bytes. Disk and network counters include `read_bytes`/`written_bytes` and `rx_bytes`/`tx_bytes`. DRM exposes driver-specific fields such as `gpu_busy_percent` and `mem_info_vram_used` when available. |
| `hw.monitor.processes()` | `process` with `pid`, `ppid`, `start`, `name`, `state`, `user`, `system`, `threads`, `resident_bytes` and `virtual_bytes`. Time values are ticks. Use `pid` and `start` together for identity. |
| `hw.printing.printers()`, `set_default(printer)` | CUPS `printer` records with `name`, boolean `default` and available IPP properties; set the user's default destination. |
| `hw.printing.pause(printer)`, `resume(printer)` | Pause or resume a CUPS queue using IPP. |
| `hw.printing.jobs()`, `submit(printer, path)`, `cancel(printer, id)` | Active user `job` records, submit a local file for a `submitted` record with `id`, or request cancellation. |
| `hw.accounts.users()` | AccountsService cached `user` records including `uid`, `locked`, `administrator`, `UserName`, `RealName`, `HomeDirectory`, `IconFile`, `Shell` and `Language` when available. |
| `hw.accounts.create(user, name)`, `lock(user)`, `unlock(user)` | Create a standard account with a login and display name, returning `created` with its D-Bus `path`, or change account lock status. |
| `hw.accounts.set_real_name(user, name)`, `set_icon(user, path)` | Update a profile by login name. |
| `hw.locale.settings()`, `set_language(locale)`, `set_timezone(zone)` | Read `locale` values and `timezone` name or change the system locale and timezone via localed and timedated. `set_language` changes `LANG` while retaining other locale settings. |
| `hw.process.scopes()` | Hyprworks `scope` records with short `name`, `unit`, `state` and available systemd accounting properties as decimal strings. |
| `hw.process.limit(name, property, value)`, `stop(name)` | Set a runtime `MemoryMax` in bytes, `TasksMax` or `CPUWeight` (1–10000), or request scope shutdown. Use the short scope name. |

Sample counters at a chosen interval with `hw.timer` and compute rates from
successive readings using `hw.monotonic()`. System settings follow the service's
authorization policy and can trigger an interactive authorization prompt.

`hw.printing` runs CUPS in the private `hyprworks-print` helper. The helper
does not prompt for a CUPS password. Printer records
include `printer-info`, `printer-location`, `printer-state` and
`printer-is-accepting-jobs` as strings when available. Job records include
`printer`, `id`, `title`, `state` and `size_kib`. Printer names are limited to
255 bytes and each property and job title to 1023 bytes. Oversized metadata
produces an error. `op:cancel()` stops the helper.
Use `hw.printing.cancel(printer, id, callback)` to cancel a job already accepted
by CUPS.

### GSettings

`hw.gsettings.get(schema, key, callback)` emits a `setting` record with the
current `value`. `hw.gsettings.set(schema, key, value, callback)` and
`hw.gsettings.reset(schema, key, callback)` flush pending writes before
completion. Reset removes the user override. Wait for completion before
submitting another write that depends on it.

Use an installed, fixed-path schema and a string, boolean, signed or unsigned
32-bit integer, or double key. Pass strings directly without GVariant quoting.
The schema defines allowed ranges and enum values.

`hw.gsettings.watch(schema, key, callback)` returns a persistent watch or
`nil, error`. It calls `callback(watch, value)` initially and on changes,
coalescing notifications to the latest value. `watch:close()` or Lua `<close>`
ends delivery. Up to 64 watches share the invocation's event loop.

### Headless Hyprland IPC

These one-shot operations work without a GUI. Supply the final callback as
above. For ongoing changes, use the [window catalog](#window-catalog) or
[workspace observer](#hyprland-workspaces).

- `hw.hyprland.list_windows()` emits `window` records with `address`, `stable_id`,
  `class`, `title`, `width`, `height`, `output`, optional `workspace`, and
  boolean `mapped` and `focused` flags. Use current addresses for commands;
  addresses can be reused after a window closes.
- `hw.hyprland.switch_workspace(target)` focuses a workspace, asking Hyprland to
  create it if absent. `workspaces:switch(type, address)` requires
  an existing workspace in the observer snapshot.
- `hw.hyprland.window_action(address, action, ...)` accepts `"focus"`, `"close"`,
  `"move", x, y`, `"resize", width, height`, `"fullscreen", boolean` or
  `"workspace", target`. Coordinates are absolute. Workspace moves leave
  focus on the current workspace. Completion reports the compositor reply.
- Both commands accept an integer from 1 through 2147483647, a numeric address such as
  `"3"`, a name such as `"dev"` or `"name:dev"`, or a special workspace such
  as `"special:notes"` or `"special"`. Names are literal; `name:` disambiguates
  names that start with a reserved prefix. All-digit names are reserved for
  numbered workspaces. Hyprland controls how long an empty workspace survives.
- `hw.hyprland.option(name)` emits `option`; `hw.hyprland.bindings()` emits
  `binding` for each binding. Scalar fields use the compositor's names such
  as `option`, `int`, `set`, `key`, `modmask`, `dispatcher` and `arg`.
  Two-dimensional values expose `x` and `y`.
  `hw.hyprland.reload()` requests a compositor configuration reload.

## Surfaces and elements

Create up to 32 surfaces per invocation. Specify integer `width` and
`height` in logical units. Windows and popups require both dimensions.

- `hw.window(options)` accepts `title` and `app_id`.
- `hw.layer(options)` requires `edge` (`top`, `bottom`, `left`, `right`, `all`),
  `layer` (`background`, `bottom`, `top`, `overlay`) and `keyboard` (`none`,
  `exclusive`, `on_demand`). Set `output` by name. Omit a dimension or set
  it to zero to fill the axis between opposite anchored edges. Top and bottom
  layers require a positive `height`; left and right layers require a positive
  `width`. An `all` layer can omit both. `margin` applies to all edges.
  Use `exclusive_zone` to set a reservation explicitly or `exclusive = true`
  to reserve the layer's thickness plus its margin. An `all` layer cannot
  reserve space.
- `hw.popup(options)` requires a configured `parent`. Use `x` and `y` relative
  to the parent. `popup:reposition{ x = ..., y = ..., width = ..., height = ... }`
  updates placement. Each parent can have one popup at a time. Request
  `grab = true` during a parent input callback with a valid seat and serial.
  Nested grabs require the same seat and a grabbed parent popup.

Set these callbacks at creation or use the method of the same name, such as
`surface:on_frame(callback)`. Pass `nil` to unsubscribe.

| Callback | Delivery |
|---|---|
| `on_configure(surface)` | After configuration or a size, scale or output change. Read `surface:state()` for current values. |
| `on_frame(surface)` | After pending configuration, before drawing. The compositor sets the pace and may pause hidden surfaces. Use `hw.monotonic()` for elapsed time. |
| `on_focus_change(surface)` | When keyboard focus changes. `focused` refers to the surface; `focus_within` includes its popups. |
| `on_grab_cleared(surface)` | When the compositor clears the root's focus grab or another root takes it. |
| `on_input(surface, event)` | Return `true` to consume a key, button, motion or axis event. `false` or `nil` allows default handling. |
| `on_close(surface)` | Before compositor closure or dismissal, children first. Read `surface:state().close_reason` here. Explicit `surface:close()` skips this callback. |

On a configured root surface, `surface:grab_focus()` includes its popups.
`surface:release_focus()` releases it without calling back.
An XDG popup grab and a root focus grab are mutually exclusive.
Set `dismiss_on_escape`, `dismiss_on_focus_loss` or `dismiss_on_grab_cleared`
at creation to request automatic dismissal. All default to `false`.

`surface:set_input_region(rectangles)` sets the surface's pointer and touch
input area at the next commit. Pass up to 256 `{x, y, width, height}` records
with integer fields in surface-local logical units. An empty array makes
the surface ignore pointer and touch input. Pass `nil` to restore the full
surface. This region controls compositor delivery; `hit_id` and `contains`
query the element tree independently.

Each `on_input` event has `kind` and `seat`. Other fields depend on the
kind. An absent field is `nil`. Coordinates are in surface-local logical units.

| Kind | Additional fields |
|---|---|
| `motion` | `x`, `y`, `touch` |
| `button` | `x`, `y`, `touch`, numeric `button`, `pressed` |
| `leave` | `touch` |
| `axis` | `x`, `y`, `delta`, `horizontal` |
| `key` | `key` (XKB name), `pressed`, `repeated`, `ctrl`, `alt`, `shift` |
| `focus`, `blur`, `drag_leave` | None |
| `drag_enter`, `drag_motion` | `x`, `y` and, for a data offer, `types` and `actions` |
| `drop` | `types` and `actions` when a data offer is present |

`surface:hit_id(x, y)` uses the same clipped bounds and drawing order as
a primary-button press. It returns the ID of the topmost enabled button,
toggle, slider or input at that point. `surface:focused_id()` returns the
ID of the surface's focused control. Both return `nil` if there is no
such control or it has no ID. A closed surface returns `nil, error`.
`element:contains(x, y)` checks the element's clipped rectangle, including
the left and top edges and excluding the right and bottom edges. It does
not check whether another element covers the point.

```lua
surface:on_input(function(s, event)
    if event.kind == "motion" then
        local id = s:hit_id(event.x, event.y)
        if id then print(id, id == s:focused_id()) end
    end
end)
```

`hw.on_outputs(callback)` calls `callback()` initially and on changes.
`hw.outputs()` returns records with a name, numeric `id` and integer `scale`.
`surface:state().scale` starts at 1 and follows the compositor's preferred
fractional scale for that surface. A popup can retain its previous scale
when its parent changes scale. `surface:state().outputs` lists the output
IDs reported by Wayland and can be empty.

`surface:set_content(root)` sets the tree. Use `surface:find(id)` to get an
element and `element:set(properties)` to update it. `element:replace_children(children)`
replaces a container's children. Both `set_content` and `replace_children`
invalidate all element handles on the surface. Reacquire them by ID.
Missing IDs and stale element handles return `nil, error`.

Pass `{preserve_state = true}` as the second argument to either structural
operation to retain focus, text, selection, values and scrolling for matching
IDs and kinds. Explicit values take precedence. Each tree allows 2,048 elements,
32 levels and 1 MiB of strings. Nonempty IDs must be unique within the tree.

Element callbacks receive `(element, event)`. The event has a `kind` and,
when dispatched during seat input, `seat`.

| Element | Callback | `event.kind` | Additional fields |
|---|---|---|---|
| Button | `on_activate` | `activate` | None |
| Input | `on_change` | `change` | `text` |
| Toggle, slider | `on_change` | `change` | `value` |
| Scroll container | `on_change` | `change` | `scroll` |
| Image | `on_loaded` | `loaded` | `error` on failure |

Buttons activate on Space or Enter release; toggles change on Space release.
Focus and tree changes cancel pending activations. `on_input` reports key
repetition in `event.repeated`. The first touch per seat produces button and
motion events with `touch = true`. Cancellation sends `leave` instead of release.

An image element can take raw pixels as `source = {data = bytes, width = w,
height = h, channels = 4}`. Use 3 channels for RGB or 4 for RGBA with
straight alpha. Supply tightly packed rows, one byte per channel, up to
4096 pixels per axis and 8 MiB total. RGBA input and output share one
allocation in the [image budget](#images).

Within one `set_content` or `replace_children` call, image elements with
identical encoded `data` and `pixels` can share a decode. Each element
keeps its own `on_loaded` callback. This does not apply to raw pixels,
file paths, themed icons or separate `hw.media.load_image` calls.

### Appearance and range controls

Set `kind` to `row`, `column`, `scroll`, `box`, `text`, `image`, `button`,
`toggle`, `slider` or `input`. Containers take a `children` array. Dimensions
default to content and parent layout. Colors use `#RRGGBB` or `#RRGGBBAA`.
Inputs and elements with text require a Pango `font` with family and size.

Inputs expose `selection_color`, `caret_color`, `caret_width` and
`placeholder_color`; focus outlines use `focus_color` and `focus_width`.
`multiline = true` enables wrapping, newline insertion, vertical cursor movement,
line Home/End and scrolling to keep the caret visible. Ctrl+Home/End moves to
the document edges. The input limit remains 16 KiB. Passwords are single line.
Password inputs use `password = true` and a one-character UTF-8 `mask`. Text clips at its bounds;
`wrap = true` enables wrapping, and `ellipsize = true` enables end ellipsis for
unwrapped text. Image sources select `path`, `icon` or `data` in that order.
Icons require `theme` and logical `pixels`; themes are resolved through
`$XDG_DATA_HOME/icons` and `$XDG_DATA_DIRS/icons`.
SVGs use intrinsic dimensions or explicit `pixels`, with `viewBox` aspect ratio.
Percentage-sized SVGs require `pixels`.

When `set_content` or `replace_children` changes an input between plain and
password mode, `preserve_state = true` keeps compatible focus but resets the
editing state. The new input starts empty unless it supplies `text` explicitly.

Input `element:state()` includes `anchor` and `cursor`. Both are zero-based
byte offsets into the committed UTF-8 text. `0` is before the first character
and `#text` is after the last. Either end can come first.

- `input:set_selection(anchor [, cursor])` selects between offsets. Omitting
  `cursor` moves the caret to `anchor` and clears the selection.
- `input:replace_selection(text)` replaces the selected bytes or inserts at the
  caret, then collapses the selection after the inserted text. Use `""` to delete.

Both methods clear IME preedit without taking focus or calling `on_change`.
They return `true` or `nil, error` for a stale handle, a non-input element,
an invalid UTF-8 boundary, invalid text or an exceeded size limit. Failed edits
leave the input unchanged.

Sliders and scroll containers are vertical by default. Set `horizontal = true`
for a horizontal axis. A slider owns
normalized range state and positions its direct child marked `thumb = true`.
Its children are drawing/layout elements: boxes, rows, columns, text and images.
Other children draw the track or labels. `step` supplies the keyboard
increment; `jump = true` enables track-click positioning.
A scrollbar is a slider whose `scroll_target` names a scroll container in a
separate tree branch. Scrollbar thumb length defaults to
the viewport/content ratio; explicit dimensions override it. Nested scroll
containers pass remaining movement to ancestors and coalesce `on_change`
with clamped offsets. Preserved sliders retain drag state while their
relationships remain compatible.

`element:state()` returns a snapshot with `x`, `y`, `width`, `height`,
`text`, `value`, `scroll`, `scroll_limit`, `pressed` and `focused`.
Inputs also include `anchor` and `cursor`.

Elements accept `accessibility = {name, description, hidden, role}`. Roles are
`auto`, `group`, `label`, `image`, `button`, `checkbox`, `slider`, `textbox`,
`heading`, `link`, `list`, `list_item`, `menu` and `menu_item`. `auto` derives the
role from the element kind. `element:accessibility()` returns effective metadata,
inherited visibility and control state.

GUI invocations export the scene through AT-SPI2, including actions, focus,
text selection, editable text and slider values. Scene replacement retires its
accessible paths. Password fields expose role and state without text interfaces.
The bridge reconnects to the accessibility bus and registry independently.

### External windows and activation

`hw.window` accepts optional `parent_window = "wayland:HANDLE"`, `modal = true`
and `activation_token = "TOKEN"` hints through xdg-foreign, xdg-dialog and
xdg-activation.
The compositor controls placement, modality and focus.

`surface:state()` reports the live `external_parent` import and applied `modal`
hint. Parent withdrawal clears the relationship and schedules `on_configure`.
`window:activate(token)` requests focus; a token supplied before mapping is
submitted after the first buffer commit.

Call `surface:activation_token(app_id, callback)` to obtain a token for another
application. The runtime includes the requesting surface and, during an input
callback, that event's seat and serial. An empty app ID leaves the target open.
One request may be pending per surface until completion or closure.
`callback(token, error)` delivers completion once. Keep the surface open until
the callback forwards the token; closing the surface cancels delivery.

## Native state and operations

Observers such as `hw.audio()`, `hw.upower()` and `hw.hyprland.workspaces()`
publish snapshots. Read them in `on_change`; use `on_status` for connection
lifecycle and `on_result` for action completion. Each setter replaces one
callback, and `nil` removes it. Status/change subscriptions also schedule an
initial delivery.

Observers deliver pending status, change and action callbacks in that order.
Each action result is consumed once, by its callback or by `close()`.

On an open observer that supports `refresh()`, the method returns `true`
when the connection accepts a refresh request or `nil, error` if it cannot.
Requests can coalesce. An unchanged snapshot may produce no `on_change`
callback. Use `restart()` to reconnect. Calling `refresh()` on a closed
handle raises a Lua error.

`hw.upower()` is read-only. Its snapshot contains `revision`, `on_battery`,
`lid_present`, `lid_closed`, the aggregate `display` device and `devices`.
Check `status().phase` for `ready`: the last snapshot can outlive the connection.

One-shot Hyprland requests time out after five seconds. Administrative GDBus
calls allow two minutes for authorization and completion. Other service calls
can remain pending until cancellation, closure or peer loss.

Queued D-Bus, shortcut, notification, Polkit and menu events remain owned until
callback admission or retirement. An absent callback pauses delivery; installing
one resumes it. Retained queues allow 256 D-Bus, shortcut or notification events,
32 Polkit events and 128 menu activations per handle. Retained D-Bus events also
share a 16 MiB payload budget and a 256-descriptor limit. Overflow fails only
the affected D-Bus, shortcut or menu connection. Notifications and Polkit
reject new requests while full. Drain pending events before restarting a handle.

Lua callbacks run serially on the invocation thread. Operational
failures return `nil, error`; malformed arguments raise Lua errors.

Property updates preserve omitted values and ignore extra fields.

`hw.notifications {name = ..., vendor = ..., version = ...}` supplies the
server identity. Call `hw.notifications()` to share it. `capabilities` is an
optional list of strings. `default_timeout` sets the expiry in milliseconds
when the sender delegates it.
Omit it or set it to zero to keep delegated notifications until dismissal.
Positive sender timeouts take precedence.
`on_event` receives `(server, event)` with `id` and `kind`: `received` carries
`replaced`, `action` carries `action`, and `closed` carries `reason`. Use
`get(id)` or `snapshot()` for current notifications. `invoke(id, action, token?)`
also dismisses nonresident notifications. Expiry waits for space in the queue.
`dismiss(id, reason)` closes one notification. The protocol
reasons are `1` (expired), `2` (dismissed by the user), `3` (requested by the
sender) and `4` (undefined). `notifications:close()` stops the server and
clears all notifications and pending events.

### Audio, media players and tray items

These observers provide `snapshot`, `status`, `on_status`, `on_change`,
`on_result`, `refresh`, `restart` and `close`. Pass identities from the
current snapshot to actions. Each observer accepts one action at a time.

- `hw.audio()` lists `inputs` and `outputs`. Use `set_volume(direction, id,
  volumes)`, `set_mute(direction, id, boolean)` and `set_default(direction, id)`.
  Direction is `"input"` or `"output"`; supply volumes in device channel order.
- `hw.mpris()` lists `players`. `action(player, name)` accepts `play`, `pause`,
  `play_pause`, `stop`, `next`, `previous`, `raise` and `quit`. `seek(player,
  offset)` and `set_position(player, track_id, position)` use microseconds.
  `set_volume`, `set_rate`, `set_shuffle`, `set_loop_status` and `open_uri`
  take the player followed by the new value or URI.
- `hw.tray {own_watcher = false}` lists StatusNotifier `items`. Use
  `action(item, name, x, y)` with `activate`, `secondary_activate` or
  `context_menu`, and `scroll(item, delta, direction)` with `"vertical"` or
  `"horizontal"`.
- `hw.dbusmenu {owner = item.owner, path = item.menu_path}` opens one of 32 menus.
  Its `items` carry `id` and `parent`. Use `about_to_show(id)` and
  `event(id, name, timestamp)` with `clicked`, `hovered`, `opened` or `closed`.
  `on_activation` receives `(menu, {id, timestamp})`.

### Hyprland workspaces

`hw.hyprland.workspaces([directory])` shares one observer per normalized
session path, up to 32 per invocation. It defaults to the current Hyprland
session. Explicit paths must be absolute. Repeated separators and `.` are
ignored; Linux resolves `..` after following any preceding symlink.
`snapshot()` returns `nil` until available, then `revision`,
`workspaces`, `outputs` and optional `focused_output` in a table.

Pass a workspace's `type` and `address` to `switch(type, address)`. It returns
a decimal request ID or `nil, error`. `on_result` receives `(observer, result)`
with `id`, `outcome`, `may_have_executed` and optional `error`. `restart()`
cannot reclaim a closed handle's directory while another observer owns it.
Workspace errors have `code`, `operation`, `message` and optional `system_error`.

### Hyprland global shortcuts

`hw.hyprland.shortcuts {app_id = ..., shortcuts = {...}}` registers 1–128
entries with `id`, `description` and `trigger_description`. A headless
invocation can supply `display`. Call `hw.hyprland.shortcuts()` to share the
existing handle. `on_event` receives `(handle, event)` with `id`, `pressed`,
`seconds` (a decimal string) and `nanoseconds`. Use `status`, `on_status`,
`restart` and `close` to manage the connection.

### Window catalog

`hw.hyprland.windows()` publishes `snapshot()`, `status()`, `on_change(callback)`,
`on_status(callback)`, `restart()` and `close()`. `snapshot()` returns `nil`
until the catalog is ready. Snapshots contain `revision` and
`windows`. Each window has `id`, `address`, `capture_id`, `class`, `title`, `width`,
`height`, `mapped` and `focused`. If a tight layout makes Hyprland report a
negative width or height, Hyprworks reports zero for that dimension.

The optional `workspace = {address, type, name, number}` identifies its workspace;
`address` and `type` join the workspace observer's records. `output` is the
compositor's numeric monitor ID when assigned; `number` is present for numbered
workspaces. Native events refresh membership, renames, focus and window lifetime.
Use `catalog:capture(id, options, callback)` with the window's `id` and the
same options and events as [workspace captures](#workspace-captures).
Closing or restarting the catalog cancels its window previews and ends
window recordings. Refresh IDs from the new snapshot after a restart.

### Desktop entries

`hw.desktop.entries():snapshot()` contains `revision` and `entries`.
Each entry exposes `startup_wm_class`, the desktop file's `StartupWMClass` value,
for matching window classes to applications. It preserves the declared spelling
and is an empty string when absent. Metadata changes update the snapshot revision.

GIO tracks entries, including hidden ones, sorted by desktop ID.

`entries:launch(id [, uris, action, activation_token, scope])` returns an asynchronous action ID. Omit
`action` for a normal launch with up to 256 URIs. A desktop action accepts no URIs.
`entries:on_result(callback)` delivers `(entries, result)` using the action-result
contract. Acknowledgment means GIO completed launch submission, not that a window
appeared. Desktop actions cannot report execution success through GIO's void API.
The optional token comes from `surface:activation_token`; it is forwarded as
`XDG_ACTIVATION_TOKEN` for spawned applications and `activation-token` for D-Bus
application activation.

Pass a unique short scope name to `entries:launch(id, nil, nil, token, scope)`
or `hw.desktop.open_uri(uri, scope, callback)` to run the desktop command in
`app-hyprworks-NAME.scope`. The name follows `hw.process.scope` rules and
works with `hw.process.scopes()`, `limit()` and `stop()`. The scope survives
the launcher while it has processes. Scoped launches use the desktop entry's
`Exec` command, including for D-Bus activatable apps. Those apps use an
in-memory desktop entry, so the `%k` desktop filename is unavailable.
An already-running single-instance application can handle the request in its
existing process, which stays in its original scope. Omit the scope for normal
GIO activation.

Only one launch or undelivered result is allowed. `cancel(id)` stops the
helper. Once `may_have_executed` is true, the launch may already have been
submitted. `close()` returns the outstanding result or `nil`.

### Content types

`hw.desktop.mime_types(paths, callback)` detects content
types asynchronously. The callback receives `(operation, results)` in input order;
each result contains `path`, `mime`, `uncertain` and `error`.

An invocation admits four operations, each with 1–256 paths of up to 4096 bytes.
At capacity, `mime_types` returns `nil, error`.
Detection combines the filename with up to 16 KiB of file content. Directories
report `inode/directory`. Per-path failures populate `error`. `close()` cancels
delivery; completion closes the operation after its callback.

### Connectivity

`hw.connectivity()` observes NetworkManager and BlueZ through one system-bus
connection. It provides `snapshot`, `status`, `on_change`, `on_status`,
`on_result`, `refresh`, `restart` and `close`.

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
| Saved profile | `name`, `uuid`, `type` |
| Active connection | `name`, `uuid`, `type`, `profile`, `devices`, `state`, `default_ipv4`, `default_ipv6` |
| `bluetooth` | `adapters`, `devices` |
| Bluetooth adapter | `name`, `address`, `powered`, `discovering`, `discoverable`, `pairable`, `discovery_owned` |
| Bluetooth device | `adapter`, `name`, `address`, `icon`, `paired`, `connected`, `trusted`, `blocked`, `services_resolved`, `uuids`, optional `rssi` and `battery` |

State codes and wireless flags retain their NetworkManager values.

#### Operations

These methods return an action ID or `nil, error`:

| Method | Operation |
|---|---|
| `set_networking(enabled)`, `set_wireless(enabled)` | Set NetworkManager networking or Wi-Fi radio state |
| `scan(device)` | Request a Wi-Fi scan |
| `activate(device, profile [, access_point])` | Activate an existing connection |
| `add_and_activate(device, settings, options [, access_point])` | Forward settings and explicit activation options to NetworkManager |
| `update_profile(profile, settings, flags)` | Replace the complete profile using NetworkManager `Update2` flags |
| `deactivate(active)`, `forget_network(profile)` | Disconnect or delete a saved profile |
| `set_bluetooth_powered(adapter, enabled)` | Set adapter power |
| `discover(adapter)` | Acquire discovery until `stop_discovery`, closure or adapter/service departure |
| `pair(device)`, `connect_bluetooth(device)`, `disconnect_bluetooth(device)` | Pair or change device connection state |
| `set_trusted(device, trusted)`, `forget_bluetooth(device)` | Set trust or remove the device |

`on_result(connection, result)` receives `id`, `outcome`, `may_have_executed`,
`path` and optional `error`. Outcomes are `acknowledged`, `rejected`, `failed` and `cancelled`.
Activation results include the active connection's path. Acknowledgment means
the daemon accepted the operation; observe the snapshot for connection state.

Activation, pairing and Bluetooth connection actions own interactions. Each entry
in `interactions` contains the action `id`, `service`, device `object`, profile
`uuid` and active-connection path `active`. Wi-Fi interactions remain live through
connection establishment, including credentials requested after acknowledgment.
Each action delivers one result; snapshots describe the remaining interaction.
Undelivered results block new actions and restart until callback admission or close.

`cancel(id)` retires an action or live interaction and its prompts. It returns
`true` once, then `nil, error` for the retired ID. Activation
cancellation deactivates its connection, including one returned by a late reply.
Pairing sends `CancelPairing`; Bluetooth connection cancellation sends `Disconnect`.
Targets stay reserved through daemon cleanup. Each connection serializes Bluetooth
interactions and Wi-Fi interactions sharing a device or profile.

`stop_discovery(adapter)` releases the owned discovery session, including a start
awaiting its reply. Closing releases agents, prompts and discovery ownership, and
returns undelivered action results. Established connections belong to the daemons.

`profile_settings(profile)` returns the cached, secret-free `GetSettings` result
as an `a{sa{sv}}` table. Property values use `{signature = "...", value = ...}`;
byte arrays use byte strings. Read the complete settings, edit only the intended
fields, and pass the complete table to `update_profile`. Settings are bounded to
2048 values and 64 KiB. An edited or replaced profile retires its old ID.

`add_and_activate` requires an explicit `connection.uuid` to correlate agent
requests. Its `a{sv}` options require typed strings `persist` (`disk`, `memory`,
`volatile`) and `bind-activation` (`none`, `dbus-client`). Settings and options
are forwarded unchanged.

#### Credential and pairing requests

Once `status().phase` is `ready`, call `agent("network" | "bluetooth", enabled)`
to register or withdraw an agent.
The snapshot's `agent` flag reports successful registration. Each native connection
uses a unique NetworkManager agent identifier. Bluetooth pairing
requires that flag; registration uses `KeyboardDisplay`. The native owner
authenticates the daemon and binds each request to its live interaction. Wi-Fi
credentials match the profile UUID supplied before submission.

Each request contains `id`, `interaction`, `service`, `kind`, device `object` and
`name`. Kinds are:

- `secrets`: `setting`, profile `uuid`, NetworkManager `flags` and the daemon's
  unmodified `hints`. Requests without `ALLOW_INTERACTION` still reach the
  application for noninteractive keyring lookup.
- `save_secrets`, `delete_secrets`: profile `uuid`; complete storage work before
  acknowledging the request.
- `pin`, `passkey`: request a PIN or numeric passkey.
- `confirmation`: confirm the numeric `passkey`.
- `authorization`, `service`: authorize pairing or the service in `uuid`.
- `display_pin`, `display_passkey`: display `value`, or `passkey` and `entered`.

Respond with `respond(id, {accept = false})` to reject or dismiss, or
`{accept = true, secrets = settings}` for credentials, where `settings` is a typed
`a{sa{sv}}` table, for example
`{["802-11-wireless-security"] = {psk = {signature = "s", value = "..."}}}`,
`{accept = true, value = "123456"}` for PIN/passkey input, and
`{accept = true}` for confirmation or successful save/delete work.
Passkeys use up to six digits; display them
with leading zeroes. Display requests acknowledge the daemon immediately and
remain available for presentation.

`request_settings(id)` returns the authenticated request's complete typed
NetworkManager settings. Unlike `profile_settings`, these may contain secrets.
They are retained privately until retirement, not copied into recurring
snapshots. VPN dictionaries and binary credentials retain their backend types.
The application chooses which agent-owned secrets to store and honors
NetworkManager secret flags; Hyprworks does not persist them automatically.
Do not prompt or unlock a keyring interactively when the request forbids it.

Responses validate before completing once. Interaction completion, cancellation
and object or daemon departure retire requests. Each connection bounds retained operations
and results to 16 and agent requests to eight.
Save/delete requests are independent; `CancelGetSecrets` retires only matching
GetSecrets requests. Automatic retirement uses `AgentCanceled`; explicit rejection
uses `UserCanceled`, so capacity limits or resource retirement do not masquerade as a user
decision. Native request-owned secret strings are wiped on retirement;
transport copies and strings returned to Lua are not guaranteed to be erased.

### Keyring

`hw.keyring()` opens an asynchronous connection to the Secret Service through
libsecret. It works in headless entries using the session D-Bus connection.

| Method | Operation |
|---|---|
| `status()` | Connection phase (`connecting`, `ready`, `failed`, `closed`) and error |
| `on_status(callback)` | Deliver `(keyring)` when connection status changes |
| `on_result(callback)` | Deliver `(keyring, result)` for an admitted operation |
| `lookup(attributes, options)` | Find a matching secret; noninteractive by default |
| `store(attributes, secret, label, options)` | Store or replace a matching item |
| `remove(attributes)` | Delete matching unlocked items across collections |
| `cancel(id)` | Cancel local waiting; cannot undo a remote mutation |
| `close()` | Retire callbacks and cancel work; return result metadata or `nil` |
| `restart()` | Reconnect after outstanding native work has drained |

`lookup`, `store` and `remove` return a decimal-string action ID or `nil, error`.
`cancel` and `restart` return `true` or `nil, error`. Use a nonempty table of
application-specific UTF-8 string keys and values as public lookup metadata.

Lookup options accept
`unlock` (default `false`). Store accepts `content_type` (default
`application/octet-stream`) and `collection` (default `default`, a collection
alias or object path). Store can invoke Secret Service unlocking or collection
creation. Remove does not unlock items, but deletion can prompt.
Lookup with `unlock=false` never requests unlocking or prompting.

Results use the action-result contract. A successful lookup has `found=false`
when absent, or `found=true`, `locked=false`, `secret` and `content_type` when
available. `secret` is a binary Lua string, including an empty string for a
present empty secret. A matching locked item yields a rejected result with
`found=true`, `locked=true`, not an absent or empty secret. Lookup returns one
matching item; it does not enumerate the keyring. Remove's `found` reports whether
an unlocked matching item was removed, not whether locked matches exist.

Dismissed prompts report `cancelled`. Remove deletes up to 32 unlocked matches
per operation; `locked=true` indicates a remaining locked match. Cancellation,
failure or the deletion limit can leave earlier deletions applied.

One active operation or undelivered result is admitted per handle. The limits are
32 attributes, 16 KiB aggregate attribute data and 1 MiB secret data. Secret
Service owner replacement fails the connection; use `restart()` to reconnect.
`close()` consumes any pending result without returning the secret or content
type. Cancellation ends local waiting; reuse requires result delivery and
completion of native cleanup.

Keep secret strings only as long as needed. Lua strings cannot be reliably wiped.

### Logind, power profiles and brightness

These are independent, invocation-owned connections:

```lua
local login = hw.logind()
local profiles = hw.power_profiles()
local brightness = hw.brightness()
```

Each constructor returns the invocation's retained handle for that service.
Opening one does not open the others. Each handle provides `snapshot()`,
`status()`, `on_change(callback)`, `on_status(callback)`, `on_result(callback)`,
`refresh()`, `restart()`, `cancel(action_id)` and `close()`.

Status/change callbacks receive the handle and schedule an initial delivery.
Result callbacks receive `(handle, result)`, where `result` contains decimal-string
`id`, `outcome` (`acknowledged`, `rejected`, `failed` or `cancelled`),
`may_have_executed` and an optional `error`. Passing `nil` removes a callback.
Install `on_result` before submitting actions: undelivered results prevent new
submissions and restart. `close()` removes callbacks, releases native resources,
and returns the list of cancellation and undelivered results. Lua `<close>` also
closes a handle; use `restart()` to reopen a closed connection.

Action methods return a decimal-string action ID or `nil, error`.
`restart()` and `cancel()` return `true` or `nil, error`; `refresh()` schedules a
read. Acknowledgment is not an observed state change: read the next snapshot to
observe effects. Cancellation or transport failure cannot undo a request
already received by the service. Mutations are not replayed after owner replacement.
Each connection admits up to 16 outstanding actions and retained results combined.

`status()` reports connection `phase` (`stopped`, `connecting`, `ready`, `failed`
or `closed`), optional `error` and `has_snapshot`. `snapshot()` is `nil` until a
snapshot is published. Each service snapshot has decimal-string `revision`,
service `phase` (`unavailable`, `synchronizing`, `ready` or `failed`), `owner` and
`error`. A connected bus does not imply that its service is available.

#### Logind

`login:snapshot()` directly contains `current` (omitted when unresolved),
`sessions`, `capabilities`, `preparing_sleep`, `preparing_shutdown`, `lid_closed`,
`external_power`, `inhibit_delay_us`, `last_sleep`, `last_resume` and `inhibitors`.
IDs, the delay in microseconds, and sleep/resume event identities are decimal
strings. `last_sleep` and `last_resume` identify observed transitions even when
both occur between snapshots.

Sessions contain generation-bound `id`, logind `name` and `path`, numeric `uid`,
`user`, `seat`, `type`, `class`, `state`, and boolean `active`, `locked`, `idle`
and `remote`. `capabilities` maps the six operation names below to logind's
capability strings.

| Action method | Operation |
|---|---|
| `login:perform(operation)` | `suspend`, `hibernate`, `hybrid_sleep`, `suspend_then_hibernate`, `reboot`, `power_off`; requires capability `yes` or `challenge` |
| `login:lock(session_id?)` | Request the selected session's locker; omission selects the current session |
| `login:activate(session_id)` | Request `ActivateSessionOnSeat` for a session on the current seat |
| `login:terminate(session_id)` | End the selected session |
| `login:inhibit(what, who, why, mode)` | Acquire a logind inhibitor with nonempty scope, owner and reason; mode is `block` or `delay` |
| `login:set_locked(boolean)` | Publish the current session's locked hint |
| `login:set_idle(boolean)` | Publish the current session's idle hint |

Session-targeting methods require a current session and reject stale or
cross-seat identities. `activate` does not lock the current session.

Acquired `inhibitors` contain `id`, `what`, `who`, `why` and `mode`; their IDs equal
their acquisition action IDs. `login:release(id)` closes an acquired lease and
returns `true` or `nil, error`. Use `cancel(id)` for an acquisition still pending.
Acquired and pending leases share a separate 16-entry budget and block restart.
Release delay inhibitors after handling preparation; owner loss and close release
all leases. Session removal retires its identity and associated outstanding actions.

#### Power profiles

`profiles:snapshot()` contains active `profile`, advertised `profiles` and
`performance_degraded`, from `org.freedesktop.UPower.PowerProfiles`.
`profiles:set_profile(name)` submits an action only for an advertised profile.

#### Brightness

`brightness:snapshot()` contains `session_path` and `devices`. Devices contain
generation-bound decimal-string `id`, `path`, `name`, `subsystem`, and integer
`value` and `maximum`. Discovery covers up to 32 backlights and keyboard-backlight
LEDs. Devices with missing or invalid levels are omitted until a device event
or `refresh()` finds a valid range and level. They reappear with a new ID.
`brightness:set_brightness(device_id, value)` submits a logind action using
an integer level in `[0, maximum]`, not a percentage. Device removal, replacement
or a changed device range retires the old identity.

The separate C++ connections are declared in
[`logind.hpp`](include/hyprworks/logind.hpp),
[`power_profiles.hpp`](include/hyprworks/power_profiles.hpp) and
[`brightness.hpp`](include/hyprworks/brightness.hpp). Each exposes its own
`start`, `stop`, `status`, `snapshot`, `refresh`, `prepare_wait` and `dispatch`;
`dispatch` returns change flags and action results. C++ options accept an optional
bus `address`; logind and brightness also accept `session`, defaulting to `"auto"`.
The Lua constructors use the default connection options.

### Session locking and authentication

`hw.session_lock {pam_service = "hyprworks", session = "auto"}` returns the
invocation's locker and immediately requests an `ext-session-lock-v1` lock.
Both options are optional. Run this GUI entry with `--no-watch`.

| Method | Contract |
|---|---|
| `lock:status()` | `phase`, `authenticated`, optional `reported_locked` and `report_error` |
| `lock:on_status(callback)` | `(lock)` on state changes, with an initial delivery |
| `lock:on_surface(callback)` | `(lock, surface, output_id)` for each output, including hotplug |
| `lock:on_prompt(callback)` | `(lock, prompt_id, messages)` for a PAM conversation |
| `lock:on_result(callback)` | `(lock, result)` for authentication completion |
| `lock:authenticate()` | Begin authentication of the current UID |
| `lock:respond(prompt_id, responses)` | One string per message, in order |
| `lock:cancel_authentication()` | Cancel local authentication; retain the compositor lock |
| `lock:unlock()` | Explicit unlock after successful authentication for this lock |
| `lock:lock()` | Acquire another lock after the preceding one ended |
| `lock:close()` | Close an inactive locker |

Operational methods return `true` or `nil, error`. Callbacks may be removed with
`nil`. Phases are `locking`, `locked`, `unlocking`, `unlocked`, `finished`, `closed`.
Only `locked` confirms compositor acceptance. Unlock reaches `unlocked` after a
Wayland synchronization round trip. Logind reporting has a separate result;
`reported_locked` is the last acknowledgment for the current logind session.
It is absent until logind acknowledges a hint for that session.

Lock surfaces use the [surface API](#surfaces-and-elements) and always render
an opaque background. They cannot be closed independently. Output removal
retires its surface.

PAM messages contain `kind` (`secret`, `text`, `information`, `error`) and `text`.
Pass `""` for information and error messages. Prompt IDs are decimal
strings identifying the current conversation. A conversation contains at most 16 messages,
each message/response at most 4096 bytes. Results have `outcome` (`authenticated`,
`denied`, `failed`, `cancelled`) and optional `error`. Install prompt/result callbacks
before authenticating. Native response copies are wiped; Lua strings cannot be
reliably wiped.

Authentication has no runtime-imposed timeout. It ends with a PAM result or
explicit cancellation. Cancellation retires a waiting prompt and revokes unlock
authorization while keeping the compositor locked. A queued authentication result
becomes `cancelled` and remains available for delivery. Prompts and results are
retained until their callbacks are admitted or the locker closes.
Cancellation cannot interrupt a PAM module already running; another attempt is
admitted after the worker returns and the previous result has been delivered.

Call `unlock()` after successful authentication. Active locks persist through
reload requests; shutdown or connection loss leaves the compositor locked.
The installed PAM service includes Arch's `system-auth`.

### Idle and displays

`hw.idle(timeout_ms, callback, seat_id?)` observes `ext-idle-notify-v1`.
Timeout is an integer in `[0, 4294967295]`; omission of the seat selects the first
available seat. The callback receives the handle. `idle:status()` returns
`available`, `idle` and numeric `seat`; seat/protocol removal reports unavailable.
`idle:close()` or Lua `<close>` releases the notification.
`surface:inhibit_idle(boolean)` controls a surface-scoped idle inhibitor.

`hw.displays()` returns the invocation's display controller.
`displays:snapshot()` contains `available`, decimal-string `revision` and `heads`.
Head records contain decimal-string `id`, `name`, `description`, `make`, `model`,
`serial_number`, `enabled`, optional physical dimensions in millimeters, and
`modes`. Enabled heads additionally contain `x`, `y`, `transform`, `scale` and an
optional `current_mode`. Each mode has decimal-string `id`, integer `width`,
`height`, optional `refresh_mhz` and boolean `preferred`.

`displays:on_change(callback)` receives the handle, initially and on committed
snapshots. `displays:test(revision, configuration)` and `apply` require an
array containing each head exactly once.

For an enabled head, supply either `mode` or
`custom_mode = {width, height, refresh_mhz?}` using named fields, plus `x`, `y`,
`transform` (0–7) and `scale` (1/256–256). A disabled head needs only `id` and
`enabled=false`. Head/mode identities are distinct from `hw.outputs()` IDs.
Use the current revision and a mode belonging to its head. Argument errors raise
Lua errors; operational failure returns `nil, error`.

The returned decimal-string action ID completes through
`displays:on_result(function(displays, result) ... end)`, using the standard
action-result shape. Test success does not apply a configuration. Apply
acknowledgment is not persistence; the next snapshot reports compositor state.
At most eight transactions/results are retained.
Completion, compositor cancellation and manager removal retire transactions.

`displays:set_power(output_id, boolean)` uses the numeric ID from `hw.outputs()`.
It returns admission, not completion. Observe the output's optional `powered`
field and `power_available`; unavailable state is distinct from power off.

### Removable storage

`hw.storage()` observes UDisks2 through an independent system-bus connection.
It provides `snapshot`, `status`, `on_change`, `on_status`, `on_result`, `refresh`,
`restart`, `cancel` and `close` with the same asynchronous conventions as logind.
The C++ API is [`storage.hpp`](include/hyprworks/storage.hpp).

Snapshots contain `revision`, `phase`, `owner`, `error`, `drives`, `blocks` and
`jobs`. IDs and byte sizes are decimal strings. Drives include model/vendor/serial,
connection bus and removable/media/eject/power-off capabilities. Blocks include
device path, label/UUID/type/usage, read-only and UDisks hint flags, optional
drive/crypto-backing/cleartext object paths and optional
`filesystem = {mount_points = {...}}`. Jobs include operation, object paths,
initiating UID, cancellation capability and optional progress.

| Method | Result value on success |
|---|---|
| `storage:mount(block_id, {filesystem?, options?, interactive?})` | Mount path |
| `storage:unmount(block_id, interactive?)` | None |
| `storage:set_label(block_id, label, interactive?)` | None |
| `storage:unlock(block_id, passphrase, interactive?)` | Cleartext block object path |
| `storage:lock(block_id, interactive?)` | None |
| `storage:eject(drive_id, interactive?)` | None |
| `storage:power_off(drive_id, interactive?)` | None |
| `storage:cancel_job(job_id, interactive?)` | None |

Actions return an ID or `nil, error`. The callback result adds optional `value`
to the standard action-result fields. Interactive authorization defaults to false.
Lua owns automount, safe-removal sequencing and whether to invoke Polkit.
Unlock messages use sd-bus sensitive storage; passphrases are never in snapshots.
Lua passphrase strings remain application-owned.

`cancel(action_id)` abandons local reply tracking; it does not send `Job.Cancel`
and the operation may have executed. `cancel_job` explicitly requests cancellation
of an advertised cancellable UDisks job. Owner replacement retires device/job
identities and outstanding actions; refresh observation before another action.
Snapshots admit up to 1024 objects and 1 MiB of parsed text/path data, and operations
plus undelivered results are bounded to 16.

### D-Bus services

`hw.dbus {bus = "session"}` (or `"system"`) returns an asynchronous connection
or `nil, error`. Each invocation has eight slots. `close()` releases the slot,
names and queued events. `on_status` receives the connection; read `status().phase`
for `connecting`, `ready`, `failed` or `closed`.
The C++ API is in [`include/hyprworks/dbus.hpp`](include/hyprworks/dbus.hpp).
Register `bus:on_event(function(bus, event) ... end)` before requesting a name.

- `bus:call {destination, path, interface, member, signature, arguments, interactive}`
  returns a decimal request ID or `nil, error`. Omit `signature` and `arguments`
  for an empty body. `interactive` defaults to false. A `reply` carries the same
  `id` and either `arguments` or `error_name` and `error`. `bus:cancel(id)` drops
  a pending or queued reply. The remote call may still execute.
- `bus:subscribe(match)` returns a decimal subscription ID or `nil, error`.
  Matching `signal` events carry that `id`, `sender`, `path`, `interface`,
  `member` and `arguments`. `bus:unsubscribe(id)` also drops queued signals
  for that subscription.
- `bus:request_name(name)` starts acquisition of an available name.
  `name_acquired`, `name_failed` and `name_lost` events identify the name
  in `event.member`; failures include `error_name` and `error`.
- `bus:owned_names()` returns ownership acknowledged through these name operations.
  `bus:release_name(name)` completes asynchronously
  with `name_lost`; an operation already pending on that name must complete first.
- `bus:export {path, interface, methods, signals, properties}` declares
  one interface and generates introspection. Supply at least one member:

  ```lua
  assert(bus:export {
      path = "/org/example/Service", interface = "org.example.Service",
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
- `retired` events include the request ID and reason for removal or
  caller disappearance. `peer_gone` identifies departed unique names for session
  cleanup.

Use Lua sequences for arguments, arrays and structs, tables keyed by dictionary
keys for dictionaries, and `{signature = ..., value = ...}` for variants.
`ay` uses a binary string. `t` accepts a nonnegative integer or decimal string;
values above `math.maxinteger` arrive as strings.

Signature `h` uses owned descriptor userdata. `hw.dbus_fd(integer_fd)` and received
FDs hold close-on-exec duplicates. `fd:fileno()` borrows the number;
`fd:close()`, garbage collection and Lua `<close>` release ownership. Messages and
properties retain their own duplicates. C++ `FileDescriptor` copies share ownership.

Connections bound requests, queues, retained properties and message sizes at
admission. Observe `on_status` for transport failure and release client state.
Outgoing calls wait for a reply, cancellation or destination-owner loss.
Incoming requests remain pending until reply, removal or caller disappearance.

### Desktop portals

`hw.portal(options)` starts the GUI invocation's native backend and returns a
direct Lua handle. It owns `org.freedesktop.impl.portal.desktop.hyprworks` and
authenticates standard backend calls against the current owner of
`org.freedesktop.portal.Desktop`. The frontend owns the application-facing portal
API and permission policy; the Lua application owns presentation and decisions.
No application-side D-Bus connection is needed to drive the handle.
Only one backend may be open per invocation.

`options` requires complete `appearance` and `lockdown` tables as described in
[Appearance and lockdown](#appearance-and-lockdown).
`max_fps` is optional, defaults to 30, and accepts integers from 1 to 60.
`screenshot_directory` optionally selects an absolute, private result directory;
its default is `$XDG_RUNTIME_DIR/hyprworks-screenshots`.

| Handle method | Contract |
|---|---|
| `portal:snapshot()` | Return the current snapshot without consuming results |
| `portal:on_change(callback)` | Replace the callback receiving this handle and schedule an initial delivery; `nil` removes it |
| `portal:choose(id, source_revision, source_ids, persist_mode?)` | Admit a screen-session selection; persistence defaults to 0 |
| `portal:respond(id, revision, code, results?)` | Admit a dialog, input-capture or remote-desktop decision |
| `portal:dismiss(id)` | Cancel a dialog, stop a session, release an inhibitor or dismiss a notification |
| `portal:appearance(values)` | Replace all four appearance values |
| `portal:lockdown(values)` | Publish all seven application-supplied lockdown booleans |
| `portal:notification_action(id, action_index, activation_token?)` | Submit an offered notification action and return its action ID |
| `portal:take_results()` | Return and consume completed notification-action results |
| `portal:close()` | Invalidate the handle and cancel its owned work |

Decision and appearance/lockdown methods return `true` on successful admission.
Portal argument and operation failures raise Lua errors. Submit decisions for a
pending request using its current revision. Asynchronous work completes later.
`respond` codes are 0 (accepted), 1 (cancelled/denied), and 2 (other failure).

#### Snapshots and typed options

A snapshot is a plain Lua table containing:

- `ready`: whether ownership of the backend bus name has been acknowledged,
  not whether a request or asynchronous operation has completed.
- `source_revision`: decimal-string revision of the offered source list.
- `sessions`: screen, shortcut, input-capture, remote-desktop and monitor sessions.
- `sources`: available capture sources with `id`, `title`, `app_id`, `type`
  (1 for output, 2 for window), `output`, `window`, `x`, `y`, `width` and `height`.
- `requests`: dialogs, inhibitors and notifications, distinguished by `kind`.
- `appearance` and `lockdown`: the currently published application inputs.
- `failures`: up to 32 recent session failures, each with decimal-string session
  `id` and `error`. Reading a snapshot does not consume these diagnostics.
- `results`: completed notification-action results with `id`, `outcome`,
  `may_have_executed` and optional `error`; the ID is the returned action ID,
  not the notification ID. Use `take_results()` to consume them.
- `pending_actions`: the number of application activation calls awaiting replies.

Session/request IDs and decision revisions are decimal strings. Source IDs are
opaque strings; booleans, dimensions, action indices and other small numbers are
ordinary Lua values. Records expose `session_path` or `request_path` where
applicable. `parent_window` can be passed directly to `hw.window`.

Only complex standard payloads retain typed D-Bus values: dialog `options` is an
`a{sv}` dictionary whose values are `{signature = ..., value = ...}` variants,
and a notification's optional `icon` retains its serialized variant. For example,
read a dialog's modal flag as `request.options.modal.value`; read its identity
directly as `request.id`.

`respond` accepts its results dictionary directly, not a D-Bus event or an
arguments array. Each result value is a typed variant. After the user chooses
an offered application:

```lua
portal:respond(request.id, request.revision, 0, {
    choice = {signature = "s", value = selected_application},
})
```

Arrays and structs use Lua arrays; dictionaries use tables; `ay` uses a byte
string; `h` uses an owned descriptor. Nested `a{sv}` values contain nested typed
variants. The signatures below describe these option/result values, not the
plain outer snapshot fields.

Extra options are ignored. Optional values with an unfamiliar type use their
default behavior.

Frontend replacement retires its requests, sessions, notifications, inhibitors
and prepared print tokens. Decisions cannot be replayed against a new owner.
Native request closure also retires identities. Up to 16 dialogs may be retained.

`close()` and Lua `<close>` retire callbacks and cancel outstanding work. Consume
needed action results before closing. A new backend can open once pending work
has drained.

#### Appearance and lockdown

The Settings backend provides `Read`, `ReadAll` and `SettingChanged` in
`org.freedesktop.appearance`:

| Lua appearance field | Standard key | Type | Values |
|---|---|---|---|
| `color_scheme` | `color-scheme` | `u` | 0: no preference, 1: dark, 2: light |
| `accent` | `accent-color` | `(ddd)` | Three finite sRGB channels in `[0,1]`, or `{-1,-1,-1}` for unset |
| `contrast` | `contrast` | `u` | 0: no preference, 1: higher contrast |
| `reduced_motion` | `reduced-motion` | `u` | 0: no preference, 1: reduced motion |

`portal:appearance(values)` requires the complete plain Lua table, just like
construction. Changed keys emit the standard settings signals. Values persist
for the handle's lifetime, including frontend reconnections. `ReadAll` accepts
exact namespaces or trailing `*`; an empty array or empty pattern matches all.
`Read` returns `org.freedesktop.portal.Error.NotFound` for unknown namespaces or keys.

`portal:lockdown(values)` requires seven booleans: `disable_printing`,
`disable_save_to_disk`, `disable_application_handlers`, `disable_location`,
`disable_camera`, `disable_microphone` and `disable_sound_output`. The standard
Lockdown properties use hyphens in place of underscores.
Changes emit `PropertiesChanged`.
If an update fails partway through, the snapshot reflects properties already
published; failure does not roll back earlier property updates.

#### ScreenCast

ScreenCast version 6 provides monitor and window capture, single or multiple
selection, and hidden or embedded cursors. Screen sessions in `snapshot.sessions`
have `kind = "screen"`, `id`, `revision`, `app_id`, `parent_window`, `session_path`,
`request_path`, `phase`, `types`, `capabilities` and `multiple`. Phases are
`created`, `selected`, `choosing`, `starting` and `streaming`.

Sources in `snapshot.sources` contain `id`, `title`, `app_id`, `type`, `output`,
`window`, `x`, `y`, `width` and `height`. Source types are 1 (monitor) and 2
(window). Each start requires explicit selection while the session is `choosing`:
`portal:choose(session.id, snapshot.source_revision, selected_source_ids)`.
The source revision and offered types are checked before starting capture.

The frontend returns a permission-scoped PipeWire remote. Target streams using
their `pipewire-serial` (`t`) property with `PW_KEY_TARGET_OBJECT`.
Streams deliver BGRA frames within 4096×4096 and renegotiate dimensions on
resize. After the initial frame, capture pauses while the stream has no
consumer. Each invocation supports up to eight portal sessions, with one
source per selection or up to four when `multiple` is enabled. Snapshots
publish up to 512 sources within a 2 MiB metadata budget.

Closing, caller departure, source loss and shutdown release sessions and streams.
The portal disconnects from PipeWire when its last stream closes.
If PipeWire disconnects, sessions using it close and appear in `failures`.
A new selection can reconnect after PipeWire returns.

Sessions expose requested `persist_mode` (0, 1 or 2) and optional validated
`restore_data`. `choose` may grant no greater persistence than requested.
Persistence requires monitor sources with available output names. Restore data
contains `app_id` and `outputs` (names from `hw.outputs()`); native code never
restores consent automatically. Lua resolves current outputs and decides whether
to reuse a selection or prompt. Window restoration is unavailable.

#### AppChooser and Access

AppChooser version 2 implements `ChooseApplication` and `UpdateChoices`; Access
implements `AccessDialog`. Their dialogs appear in `snapshot.requests`:

| Field | Lua representation | Meaning |
|---|---|---|
| `id`, `revision` | Decimal strings | Request identity and decision revision |
| `kind` | String | `application` or `access` |
| `app_id`, `parent_window`, `request_path` | Strings | Application, parent identifier and standard request path |
| `options` | Dictionary of typed variants | Recognized, validated options; `modal` always present |
| `applications` | Array of strings | AppChooser application IDs |
| `title`, `subtitle`, `body` | Strings | Access text |

AppChooser options are `last_choice`, `content_type`, `uri`, `filename`,
`activation_token` (strings) and `modal` (boolean). Resolve IDs against
`hw.desktop.entries()` entries, including entries with `visible = false`.
Portal IDs use the desktop filename stem. `UpdateChoices` replaces the offered
applications and advances the dialog revision.

Access options are `deny_label`, `grant_label`, `icon` (strings), `modal` (boolean)
and `choices` (`a(ssa(ss)s)`). Each choice contains an ID, label, option ID/label
pairs and initial option ID. An empty options array denotes a boolean choice
using `"true"`/`"false"`; an empty initial ID leaves the initial selection to the UI.

Accepted AppChooser results require `choice` (`s`) from the current application
list and may include `activation_token` (`s`). Access results supply `choices`
(`a(ss)`) with a valid ID/value pair for each offered choice:

```lua
portal:respond(request.id, request.revision, 0, {
    choices = {signature = "a(ss)", value = {{"remember", "true"}}},
})
```

Supply answers for the choices actually offered by that request. With no choices,
an empty results dictionary is sufficient. Completion projects recognized results
onto the offered choices; extra fields and selections are ignored.

A decision validates before replying once and retiring the request. Failed
validation leaves it pending. `Request.Close`, `portal:dismiss(id)`, frontend
departure retire it.

#### FileChooser

FileChooser version 4 implements `OpenFile`, `SaveFile` and `SaveFiles`.
Requests have `kind = "files"` and a title. Typed options contain `mode`
(`open`, `save`, `save_multiple`), `multiple`, `directory`, `accept_label`,
`current_name`, `current_folder`, `current_file`, `filters`, `current_filter`,
`files` and choices. Paths use `ay`, suggested file lists use `aay`, filters use
`a(sa(us))`, and a current filter uses `(sa(us))`. Filesystem byte strings retain
their terminating NUL.

Accepted results contain `uris` (`as`), choice answers and an optional offered
`current_filter` (`(sa(us))`); opening may also return `writable` (`b`). Native
admission normalizes local file URIs. SaveFile returns one URI;
SaveFiles returns one URI per suggested name, in the same order.

#### GlobalShortcuts and InputCapture

Sessions appear in `snapshot.sessions`. GlobalShortcuts version 1
binds up to 128 Hyprland shortcuts per session. The trigger description is
`app_id:shortcut_id`, usable in Hyprland `global` bindings. Registration completes
asynchronously; closing destroys the session's shortcut proxies.

InputCapture uses the version 2 `CreateSession2`/`Start` lifecycle and compositor
protocol version 2. Start requests appear as `kind = "input"`, `phase = "choosing"`
sessions. `portal:respond(session.id, session.revision, 0, {})`
grants the requested keyboard/pointer capabilities; other response codes close
the request. The backend owns zones, up to 64 validated pointer barriers, enable/
disable/release transitions and the EIS connection. `ConnectToEIS` transfers the
client endpoint once. Output changes invalidate barriers and advance `zone_set`.
Session closure destroys the compositor session and releases pending descriptors.

If `clipboard_requested` is true, accepting may include
`clipboard_enabled = {signature="b", value=true}`. Clipboard access exists only
while the compositor reports an active capture. Disable/release, output changes,
deactivation and session closure remove access.

#### RemoteDesktop and Clipboard

RemoteDesktop version 2 sessions have `kind="remote"`. `devices` is the requested
mask: 1 keyboard, 2 pointer. Decisions are made during
`choosing` through `respond`:

```lua
portal:respond(session.id, session.revision, 0, {
    devices = {signature="u", value=3},
    clipboard_enabled = {signature="b", value=false},
    sources = {signature="as", value=selected_monitor_ids},
    source_revision = {signature="t", value=snapshot.source_revision},
    persist_mode = {signature="u", value=0},
})
```

Grant a nonempty subset of requested devices. Sources are optional; a nonempty
selection requires the current source revision and previously requested monitor
capture. Remote sessions start through RemoteDesktop, including combined
ScreenCast sessions. Clients connect through `ConnectToEIS`; native code
translates EIS events to Wayland virtual keyboard/pointer requests for the first
seat. The EIS keyboard supplies its keymap.

Session closure releases held keys/buttons. Transport failure, seat/protocol removal, output-layout changes,
frontend replacement and observed session locking close remote sessions.
External lockers must report logind's locked hint for this observation.

Persistence uses the same monitor-name representation as ScreenCast, plus
`devices`. Lua explicitly grants persistence and re-evaluates restore data.
Clipboard consent is requested and granted separately on every session.

Clipboard version 1 serves approved RemoteDesktop sessions and active
InputCapture sessions through ext-data-control. Native code forwards owner-change
and transfer signals and passes owned pipe descriptors to the frontend. There
are at most 64 MIME types and 16 pending writes per session.
Transfer serials are single-use and retire on completion or session closure. Transferred descriptors belong
to their recipient.

#### Background, Wallpaper and USB

These requests use `respond` and share dialog cancellation and owner checks:

- `background`: `title` is the application's display name. Accepted results
  require `result` (`u`): 0 forbid, 1 allow, 2 allow this instance. Native
  `GetAppState` reports observed mapped windows and focus; window-catalog changes
   emit `RunningApplicationsChanged`.
- `wallpaper`: typed options contain local-file `uri` (`s`), `set-on` (`s`:
  `background`, `lockscreen`, `both`) and `show-preview` (`b`). Response code 0
  takes no result fields and does not change the wallpaper.
- `usb`: `options.devices` has signature `a(sa{sv}a{sv})`, carrying device ID,
  properties and requested access. Accepted `devices` uses `a(sa{sv})`, with IDs
   from the offered subset and `writable` (`b`) within the requested access.
   Up to 64 devices are offered. The frontend opens devices.

#### Inhibit and Notification

Inhibit reservations appear in `snapshot.requests` with `kind = "inhibitor"`,
`id`, `request_path`, `app_id`, `reason`, `flags` and `acquired`. Flags 1/2 reserve
logout/user switching; flags 4/8 also hold native logind sleep/idle
inhibitors. Request closure, frontend departure and service loss release leases.
Monitor sessions report the current locked hint and shutdown state.

Notification version 1 publishes `kind = "notification"`, native `id`,
`notification_id`, `app_id`, `title`, `body`, `priority`, optional serialized `icon`
and `actions` in `snapshot.requests`. Each action has a one-based numeric `id`,
`label` and `action` name. Replacement retires the previous native notification ID.
`portal:notification_action(notification.id, action.id, activation_token)` forwards
application actions or emits the standard portal action signal; the activation
token may be omitted. `portal:dismiss(notification.id)` dismisses the notification.

An application call's result acknowledges its reply, not an observed UI effect.
For other actions, acknowledgment means the portal action signal was submitted.
Failures may have executed remotely, as indicated by `may_have_executed`.
Pending calls and unconsumed results share a 16-entry limit; consume results with
`take_results()` before submitting more. The backend retains up to 32 notifications
with a default action and up to three buttons each.

#### Account, launchers, email, printing and screenshots

- Account dialogs (`account`) supply current user `id`, `name` and `image` defaults
  in typed options, distinct from the outer request ID. Accepted results return
  those three strings (`s`) after user review; a nonempty image is a local file URI.
  While the native account lookup is pending, options contain `loading=true`
  instead. Wait for its removal and use the new request revision before accepting.
- DynamicLauncher dialogs (`launcher`) expose name, icon, launcher type, target
  and name-editability. Accepted results supply the selected `name` (`s`) when
  editable. Native code retains the validated icon; installation is performed by
   the portal frontend.
- DynamicLauncher `RequestInstallToken` appears as `launcher_token`, carrying
  `app_id` and an empty request path. Respond with code 0 to authorize, or a
  nonzero code to reject; token creation belongs to the frontend.
- Email launches the registered mail application asynchronously with recipients,
   subject and body through a `mailto:` URI.
- Print dialogs (`print`) expose `settings`, `page-setup`, `printers`, `prepare`
  and `phase` (`loading`, `choosing`, `printing`) in typed options. Accepted results
  provide `settings` and `page-setup`, each a variant with signature `a{sv}` and
  a dictionary of typed values. Submit only during `choosing`, using the current
   request revision. Documents can be up to 256 MiB. Print-to-file publishes a new file
   atomically. PreparePrint tokens retain the selected native operation, are
   application-bound and single-use, and expire after five minutes.
   CUPS discovery and submission run in the private `hyprworks-print` helper.
   Cancellation terminates the helper; a job already submitted to the printer
   may have executed.
- Screenshot dialogs (`screenshot`) expose interactive/target hints. Accepted
  decisions provide `image` (`h`), a sealed PNG descriptor from `source:encode`.
  The backend retains the descriptor, copies it asynchronously and returns the
  published file `uri` to the frontend. During copying, `options.saving` is
   `{signature = "b", value = true}`, and the request revision advances. The UI
   can close its descriptor after submitting the decision.
   Published files remain available for five minutes.
- Color dialogs (`color`) accept `color` (`(ddd)`) with three finite RGB channels
  in `[0,1]`.

### Interactive children

`hw.process.start(argv, options)` starts a child with nonblocking parent-side pipes.
It returns a handle or `nil, error`. Each invocation has 64 process slots.
`timeout` (0–24 h in milliseconds; zero disables expiry) and
`output_limit` (0–16 MiB **per captured stream**) are
required. Exceeding the output limit retains a bounded tail and marks the result
truncated while continuing to drain the child.
`argv` takes 1–256 strings starting with a nonempty executable. Each argument
can be up to 64 KiB, with a 1 MiB total including terminators.
`directory` selects the working directory; `env = {KEY = "value"}` overrides
the child's inherited environment, including `PATH`. Names must be nonempty
and cannot contain `=`. Arguments, paths and environment entries cannot
contain NUL. Invalid arguments raise Lua errors; a failed spawn returns
`nil, error`.

```lua
local p = assert(hw.process.start({"cat"}, {timeout = 5000, output_limit = 65536}))
p:on_output(function(_, stream, bytes) print(stream, #bytes) end)
assert(p:write("one\0two") == 7)
assert(p:close_input())
```

- `write(bytes)` returns the number **queued**, possibly zero. Retry the
  unaccepted suffix in `on_drain(function(p, discarded) ... end)`. `input_limit`
  defaults to 64 KiB and can be set to 1 byte–1 MiB. `discarded` is zero on a
  successful drain, or the unsent byte count if the child closed its input.
  `close_input()` sends pipe EOF after queued bytes drain. Refilling the
  queue in `on_drain` lets the runtime reuse its storage. If the queue
  stays empty until the next wait, it releases buffers larger than 64 KiB.
- `p:on_output(callback)` delivers `(p, "stdout"|"stderr", bytes)` in binary
  chunks up to 64 KiB per stream per turn, even with `output_limit = 0`.
  Register before returning to the event loop to receive the entire stream.
  Late subscribers can recover only undelivered bytes still in the retained
  tail. `read_output(stream, offset, limit)` returns a slice of the
  retained tail (zero-based offset within that tail, up to 64 KiB).
- `stdin_file` redirects input from a path; `stdout_file` and `stderr_file`
  send output directly to **new**, mode-0600 files. Paths are relative to the
  child's working directory. The capture limit applies to pipe and PTY output.
  A spawn failure can leave a created output file.
- Set `pty = {rows = 24, columns = 80, raw = false, echo = true}` to start a
  new session with a controlling terminal for all three streams. Output arrives
  on `stdout`; file redirections apply in pipe mode.
  `pty = {}` uses those defaults; raw mode defaults to echo off. `resize(rows,
   columns)` updates the terminal; `signal(number)` targets the child's
   process group through its pidfd. For canonical terminal EOF,
  send the configured EOF character (normally `"\4"`). `hangup()` closes the
  master immediately and continues watching the child until exit or timeout.
- `p:running()` is true while the runtime tracks the child, including
  while it drains pending output before publishing the result.
- `p:on_exit(callback)` delivers `(p, result)` after pending output. `result`
  includes `outcome`, `exit_code`, `signal`, `stdout`, `stderr`, `truncated`,
  `stdin_discarded` and an optional `error`. `p:result()` returns the same
  fields after completion. Each call returns a fresh table. Large `stdout`
  and `stderr` strings can be shared between results for the same child
  until Lua collects the cache entry. `p:start(argv, options)` returns `true` for a new
  child or `nil, error`. Success resets the stream offsets and result.
  A cancelled child must finish draining before restart.
- `close()` requests cancellation without waiting, suppresses callbacks and
  returns signal success or an error. After cancellation or timeout the
  runtime closes any remaining output pipes once the child exits, even if
  descendants still hold the write ends.

`hw.process.scope(name, argv, directory?)` detaches `systemd-run --user --scope`
for `app-hyprworks-NAME.scope`. Names accept ASCII letters, digits, `_` and `-`
up to 128 bytes. Success confirms execution of `systemd-run`; check `scopes()`
for resulting units. The invocation does not reap the application.

Native callers can pass a `std::array<std::string, 2>` by pointer as the
second argument to `host::Process::dispatch`. Each call replaces its contents
with that turn's stdout and stderr, in that order. `output_counts()` returns
the total bytes received on each stream in the same order, including bytes
discarded by the retention limit. A successful start resets both counts.
Leave managed children waitable. If another reaper collects the status or
the host ignores `SIGCHLD`, the process reports `failed` with a reaping error.

### Timers and clock changes

`hw.ready()` announces systemd readiness. `hw.monotonic()` returns monotonic
seconds for elapsed-time measurements. `hw.on_clock_change(callback)` schedules
an initial call and observes wall-clock adjustments and `/etc/localtime`
changes. The callback takes no arguments. Pass `nil` to unsubscribe.

`hw.timer(ms, callback [, repeating])` returns a timer or `nil, error`.
The delay is a nonnegative integer, positive for repeating timers. The
callback receives `(timer, ticks)` with elapsed ticks coalesced.
`timer:start(ms [, repeating])` returns `true` or `nil, error`.
`stop()` disarms the timer and `on_tick(callback)` replaces its callback.
Stopped and expired timers keep one of the invocation's 128 slots until
`close()` releases the slot and clears the callback.

### Clipboard and files

`hyprworks-clipboard [--primary] copy|paste|persist|clear|types [MIME]` uses
ext-data-control on the first seat. `copy` reads stdin; `paste` writes stdout.
`persist` reads an existing representation and takes ownership of just that
format. `copy` and `persist` stay in the foreground serving up to 16 MiB until
replaced. Default MIME is `text/plain;charset=utf-8`; reads also accept plain
`text/plain`. Use `types` to list offered formats. Omit MIME for `types` and `clear`.

Use `event.seat` from an input callback or a seat ID from `hw.clipboard.snapshot()`.
Foreground writes require an input serial; background writes use clipboard control.

```lua
assert(capture_event.source:encode(function(operation, result)
    assert(result.success, result.error)
    assert(hw.clipboard.write(seat, {{mime = "image/png", fd = result.fd}}))
    operation:close()
end))
local types = assert(hw.clipboard.types(seat))
assert(hw.clipboard.read(seat, types[1], {file = destination, limit = 32 * 1024 * 1024},
    function(count, err) assert(count, err) end))
```

Each representation needs a unique `mime` and exactly one of `fd` (a readable
sealed descriptor), `file` (a path) or `data` (bytes).

One write publishes up to 16 MIME representations. Encode captured frames
asynchronously before publishing. Inline data is binary (16 MiB total). Descriptor
offers duplicate ownership; closing the submitted descriptor is safe.
File offers pin an open regular
file up to 256 MiB: unlinking or renaming it is safe; leave its contents
unchanged. The seat serves the selection and in-flight transfers after the
preview closes, for the lifetime of the Wayland invocation.
Omit `file` on a read to receive a byte string (up to 16 MiB); file reads
stream to a new destination (up to 256 MiB), published only at complete EOF.
Errors are delivered as `callback(nil, reason)`.

#### Background clipboard and primary selection

`hw.clipboard.on_change(callback)` attaches background devices and delivers selection
snapshots across the desktop. It reports an error when background clipboard
control is unavailable. Passing `nil` removes the callback.

`hw.clipboard.snapshot()` returns `seats`. Seats contain `id`,
`background`, `primary_available`, and `clipboard`/`primary` records with a
generation `revision`, offered `types` and `sensitive`. Password-manager MIME
hints mark a selection sensitive; applications must not collect it into history.

- `hw.clipboard.types(seat, true)` queries primary selection.
- `hw.clipboard.read(seat, mime, {primary = true, limit = ...}, callback)` reads it.
- `hw.clipboard.write(seat, formats, true)` publishes it.

There is no automatic reading, history or ownership reclamation. Applications
choose which non-sensitive offers to read, retain and explicitly republish.
Before republishing asynchronously collected data, compare the selection revision
with a fresh snapshot so a newer selection is not overwritten.
Each invocation can receive 16 transfers and send 16 transfers concurrently.
Clipboard and drag-and-drop share these limits.

#### Drag-and-drop

Surface `on_input` receives `drag_enter`, `drag_motion`, `drag_leave` and `drop`.
Use the latest enter or motion coordinates for the drop location. During enter/motion,
`hw.clipboard.drag_accept(seat, mime)` accepts copy delivery; pass `nil` to reject.
During drop, `hw.clipboard.drag_read(seat, mime, {limit = bytes}, callback)` receives up to
16 MiB and finishes the protocol transaction after successful EOF.
`hw.clipboard.drag_start(seat, formats)` starts a copy drag during a pointer/touch press
callback. Formats use the clipboard representation contract. In-flight sends
retain their payload after the drag source is retired.

`hw.fs.temp_file(parent)` and `hw.fs.temp_dir(parent)` securely create a private file
or directory and return its path; the caller removes it. `hw.fs.mkdir(path)`
creates one directory. `hw.fs.create(path, bytes)` requires a new destination.
`hw.fs.write(path, bytes)` atomically replaces it. `hw.fs.read(path, limit)`
returns the complete contents of a regular file or `nil, error` if the
read fails or the file exceeds `limit` (0–16 MiB).

`hw.fs.watch(path, callback [, directory])` returns a watch or `nil, error`.
It watches a file by name or, with `directory = true`, a directory's immediate
children. The callback receives `(watch, event)`. File watches in one
invocation share an inotify queue. If it overflows, all active watches
receive `event.overflow` and should reread their sources. If the watched
directory is lost or cannot be verified after overflow, `event.invalidated`
is also set. Restart an invalidated watch once its directory exists again.
`watch:start(path [, directory])` returns `true` or `nil, error`. Failure
preserves the current watch and pending changes. `watch:on_change(callback)`
replaces the callback; `watch:close()` clears it and releases one of 64 slots.

For existing preferences use `hw.fs.update(path, limit, edit)`. It takes
an exclusive, nonblocking lock on `path .. ".lock"` **before reading**, passes
the current bytes to `edit`, and keeps the lock through comparison and atomic
replacement. Return new bytes to commit, or `nil` to skip. The result is
`true` for a change, `false` for no change, or `nil, error` on operational
failure. An error raised by `edit` preserves the original file and releases the lock.
For a longer session, `local lock <close> = assert(hw.fs.lock(lock_path))`
holds the lock until scope exit or `lock:close()`. All participants must use
the same lock path; leave the lock file in place between acquisitions.

`hw.fs.read`, the input to `hw.fs.update`, sealed `fd:read` and in-memory
clipboard and drag reads can reuse large native buffers as Lua strings.
Lua releases these buffers with the strings. `collectgarbage("count")`
excludes their contents. After a pause in large external string allocations,
Hyprworks can mark whole pages in released buffers reclaimable with Linux
`MADV_FREE`. These pages can still count toward RSS. On Linux, `LazyFree`
in `/proc/self/smaps_rollup` reports them across the process.

At 48 MiB of external storage, Hyprworks can
request a full collection if the collector is running. Further reads use
ordinary Lua strings while the invocation remains at or above that threshold.
While the collector is running, `hw.fs.read` and `hw.fs.update` can reuse
an ordinary string after reading the file and matching every byte. A
collection can discard this cache. Under pressure, Hyprworks uses the Lua
heap size, external storage and size of any new buffer to decide when to
request another full collection. Full collections can delay callbacks.
Read limits stay the same.

### GnuPG pinentry

`hw.pinentry()` opens one invocation-owned pinentry connection
over stdin/stdout. It requires `--no-watch`. Prompts have no default expiry.
The client can request expiry with Assuan `SETTIMEOUT` (0–86400 seconds;
zero disables expiry). An open connection suppresses
reload, including SIGHUP.

- `pinentry:status()` returns `phase` (`ready`, `finished`, `failed` or `closed`)
  and an optional `error`.
- `pinentry:on_status(callback)` and `pinentry:on_change(callback)` schedule
  initial delivery and subsequent status/request changes. Callbacks receive
  the handle. Passing `nil` removes a callback.
- `pinentry:request()` returns `nil` or `{id, kind, fields, options}`.
  `id` is a decimal string; `kind` is `secret`, `confirm` or `message`.
- `pinentry:respond(id, decision[, secret[, repeated]])` accepts `accept`,
  `reject` or `cancel`. It returns `true` or `nil, error`. Rejected validation
  keeps the request active. Accepted secrets may be empty, contain at most
  4096 bytes and contain no NUL. A `repeat` field, including an empty label,
  requires an equal `repeated` value. `reject` produces “not confirmed”;
  `cancel` produces “cancelled”. Message dismissal acknowledges the message.
- `pinentry:close()` releases the connection and retires callbacks; it does not
  flush a queued response. After responding, wait for the client's next request
  or terminal status before quitting. Peer EOF retires an outstanding prompt.

`fields` contains the client-supplied `title`, `description`, `prompt`, `error`,
`ok`, `not_ok`, `cancel`, `repeat`, `repeat_error`, `repeat_ok`, `keyinfo`,
`quality`, `quality_tooltip` and optional confirmation `focus` (`ok` or `cancel`).
Unset fields are absent. Text setters are percent-decoded. `options` retains
recognized Assuan options, including default labels, locale, display, terminal,
owner and `pinentry-user-data` hints; these values are plain strings.
`RESET` clears fields while preserving options and timeout.

The native endpoint implements `GETPIN`, `CONFIRM`, `MESSAGE`, field setters,
`OPTION`, `SETTIMEOUT`, `RESET`, `NOP`, `BYE` and `GETINFO` for `pid`, `version`
and `flavor`. `GETPIN` and `MESSAGE` take no arguments. `CONFIRM` accepts only
an optional `--focus=ok` or `--focus=cancel`. Options use `OPTION name[=value]`.
Unknown commands/options and unsupported prompt arguments receive protocol errors.
Quality inquiries, generated passphrases and external caching are not implemented.
The cache-permission option is only a hint and never causes automatic storage.

Keep stdin/stdout exclusive to the protocol. Native framing buffers are wiped
after use; Lua strings and scene text retain their ordinary memory lifetimes.
Clear password controls when retiring a prompt and avoid retaining secret strings.
The C++ API in [`pinentry.hpp`](include/hyprworks/pinentry.hpp) accepts explicit
input/output descriptors, duplicates them with close-on-exec, temporarily enables
nonblocking I/O and restores their flags on closure. Callers keep those descriptor
streams exclusive until the connection closes.

### Polkit authentication

`hw.polkit {session = id, locale = locale}` registers the login session's
authentication agent asynchronously. Both options are optional. `hw.polkit()`
shares the agent. `on_status` receives `(agent)` initially and on changes;
`status()` reports `phase` (`connecting`, `ready`, `failed`, `closed`) and
optional `error`. `on_event` receives `(agent, event)`:

| `event.kind` | Fields and response |
|---|---|
| `request` | `id`, `action`, `message`, `icon`, `details`, `identities`. Call `agent:authenticate(id, uid)` or `agent:cancel(id)`. |
| `prompt` | `id`, `prompt`, `text`, `echo`. Call `agent:respond(id, prompt, response)`. |
| `info`, `error` | `id`, `text` |
| `completed` | `id`, `authorized`, `cancelled` |

Request and prompt IDs are decimal strings. Choose one of the offered
`{uid, name}` identities. Each response belongs to one prompt and accepts up
to 4095 bytes of single-line text (NUL, CR and LF are invalid). Mask input
when `echo` is false and clear the editor after submission or dismissal.
`completed` reports authentication; Polkit returns the authorization decision
to the requesting application.

Only one request can be active. Cancellation or authority loss retires the
prompt and queues a cancelled completion. When delivery resumes, queued `info`
and `error` messages arrive in order before `completed`, even after the request
ends. At 32 undelivered events, the agent rejects new requests until callbacks
free space. If a helper sends more messages than fit alongside the completion,
the agent enters `failed` and queues a cancelled completion.

`restart()` uses the original options and requires no active request or
undelivered events. Like `authenticate`, `respond` and `cancel`, it returns
`true` or `nil, error`. `close()` cancels active work and discards events and
callbacks.

### Workspace captures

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

Window, workspace, output, recording and portal captures share eight slots
and 128 MiB of buffers per invocation, with a 64 MiB per-buffer limit. Integer
`max_width` and `max_height` default to 4096 and accept 1–8192;
`max_fps` limits capture requests to 1–60 per second (default 30).
The compositor may wait for content to change before delivering another frame.
`once = true` releases the slot before calling back with the first frame.
`cursor = true` includes the pointer.
Frames preserve aspect ratio and are downscaled after capture: these dimensions
bound delivered images, while compositor buffers retain their native size.
Retained frame sources share the image subsystem's separate 128 MiB budget.
Release captures when their previews leave the viewport.

### Images

Image sources support PNG, JPEG, WebP and SVG. `hw.media.load_image(options, callback)`
returns a load handle or `nil, error`:

```lua
local operation = assert(hw.media.load_image({
    path = image_path, max_width = 512, max_height = 512,
}, function(_, result)
    if result.success then preview:set {source = result.source} end
end))
```

Options accept `path` or encoded `data`. `max_width` and `max_height` default to
8192 and preserve aspect ratio while reducing larger images. SVGs can supply
`pixels` for their rasterization width. Completion receives `(operation, result)`
with `success`, `error` and, on success, `source`, `width` and `height`.
The operation closes after delivery; `close()` cancels delivery and discards
unfinished work. Each load reads and decodes its input. When the Lua heap
is at least 4 MiB, results up to 8 MiB of decoded pixels can share storage
with a previous result after matching dimensions and every pixel byte.
Each source has an independent lifetime. The comparison holds no images
alive between loads.

An invocation admits 16 loads through the shared 32-entry decode queue.
Encoded input is bounded to 8 MiB; raster images to 8192 per axis and 16 million
pixels. Inputs, decoded pixels and resize buffers share the 128 MiB image budget.
If a decoder reservation would exceed that budget, the decoder waits for
the invocation thread to collect unreachable images and retries once. A full
collection can delay callbacks. A stopped Lua collector stays stopped.
JPEG and WebP decoding can reduce dimensions before allocating output pixels.

### Screenshots and recording

`hw.hyprland.capture_output({output = name, once = true}, callback)` captures
an output using the same options, handle and events as window/workspace capture.
Delivered sources are immutable and provide:

- `source:crop(x, y, width, height)` → cropped source in image pixel coordinates.
- `source:pixel(x, y)` → RGB numbers in `[0,1]`.
- `source:save(path, callback)` → asynchronous PNG operation.
- `source:encode(callback)` → asynchronous PNG operation returning an owned,
  sealed D-Bus descriptor in `result.fd`.

`hw.media.png_size(fd)` validates a sealed PNG descriptor and returns its byte count.
`hw.media.save_png(fd, path, callback)` retains the descriptor and asynchronously
publishes a new file. `hw.sealed_bytes(bytes)` creates an immutable descriptor;
`fd:read(limit)` reads a sealed payload of at most `limit` bytes (up to
8 MiB) into a Lua string. Repeated reads can reuse a large result until
collection. Descriptors created by sealing the same Lua string can share
that result. Each descriptor closes independently. Each read checks the
descriptor and the caller's limit. The string remains valid after `fd:close()`.
Large reads share the external string storage policy described for `hw.fs.read`.

`hw.media.compose_images{width = ..., height = ..., layers = {
{source = image, x = ..., y = ..., width = ..., height = ...}, ...}}`
composes 1–8 images over black, with scaling and clipping. Dimensions are at most
8192 per axis and 16 million pixels in total; all sources share the image budget.
Every layer is validated, including layers outside the canvas. If the last
layer intersecting the canvas is fully opaque, starts at `(0, 0)` and matches
the canvas without scaling, the result shares that layer's immutable pixels.
The two handles can be kept or released independently.

`hw.media.record({path = ..., output = name,
max_fps = 30, crop = {x = ..., y = ..., width = ..., height = ...}}, callback)`
records H.264 video in Matroska. Select an output with `output = name` or a window
with `window = catalog_id`. Frames retain their aspect ratio within 4096×4096.
Optional `crop` coordinates refer to pixels after rotation and scaling.

Set `microphone` and/or `monitor` to PulseAudio source names. A sink's
monitor source captures its playback. Two sources mix at equal gain into a
48 kHz stereo PCM track. Audio and video use the same monotonic clock, with
latency correction and silence for missing samples. Omit `output` and `window`
for audio-only Matroska. Recording currently requires a GUI invocation.

If the window, output, audio source or audio server disappears, the recorder
finalizes queued frames and buffered audio. A saved file has
`success = true` and `warning = "recording source disconnected"`. Check
`warning` to distinguish an early finish from `stop()`. Setup, encoding and
publication errors still report failure, as does losing video before the first frame.

For example, pass the destination and monitor source after `--`, optionally
followed by an output name and a microphone source:

```lua
local hw = require("hyprworks")
local sources = {path = arg[1], monitor = arg[2], output = arg[3], microphone = arg[4]}
local recording = assert(hw.media.record(sources, function(_, result)
    print(result.path, result.bytes, result.warning or result.error)
    hw.quit(result.success and 0 or 1)
end))
```

PNG and recording operations expose `status()`, `stop()` and `close()`.
`stop()` finalizes a recording; `close()` cancels and suppresses delivery.
Completion calls `callback(operation, result)` with `success`, `path`, `error`,
`bytes` and `frames`. Status also includes `phase` and `dropped` frames.
`bytes`, `frames` and `dropped` are decimal strings.
An invocation admits four media operations. Recording queues two frames, drops
excess frames, and fails at 8 GiB. Recording continues until stopped, cancelled
or its capture source is lost.
File operations atomically publish a new file; cancellation and failure remove
the temporary sibling. Encoded descriptors remain valid until their last owner
closes them.

Graceful invocation shutdown stops capture and finalizes admitted frames and
saves. Publication uses no-replace semantics; a post-publication directory-sync
failure reports that the file was published but durability is uncertain.

## Embedding

Use `find_package(hyprworks 2.0.1 EXACT CONFIG REQUIRED)` and link `hyprworks::hyprworks`.
For Lua execution, link `hyprworks::lua`.
Both targets support `add_subdirectory`.
The shared libraries use full-version SONAMEs. Rebuild native clients for each
release. `hyprworks::lua::check_entry(path)` returns `std::expected<void,
std::string>` and performs the same syntax check as `hyprworks --check`.

`desktop::DesktopEntries::launch(id, uris, action, activation_token, scope)`
requires only the desktop ID. The other arguments default to empty.

Native `host::ProcessOptions::stdin_fd` borrows an input descriptor through
`Process::start()`, which duplicates it into the child. It is mutually exclusive
with `stdin_file` and terminal mode.

`hyprworks::lua::Invocation` defaults to headless. Pass `hyprworks::lua::EventLoop::gui`
for Wayland. `load(path, arguments, watch)` executes the entry; `run()` drives the
event loop and closes the invocation. If `reload_requested()` is true, create
a fresh invocation. Otherwise read `exit_code()`. Keep the invocation alive
through cross-thread calls to `request_quit()` and `request_reload()`.

Native-only hosts drive each connection's `prepare_wait()` and `dispatch()`.
`refresh()` returns `std::expected<void, std::string>` for service observers
and `std::expected<void, hyprland::Error>` for `WorkspaceConnection`.
Success means that the connection accepted the request. Read the snapshot
after dispatch to observe changes.
If the host queues events, pass the undelivered count as `retained` to
`dispatch` for Polkit, shortcuts and menus, and to `prepare_wait`, `invoke`
and `close` for notifications. It defaults to zero.
