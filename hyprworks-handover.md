# Hyprworks handover

Date: 2026-12-04

## Start here

The user asked to stop and hand over to another agent. Do not interpret the
earlier successful build as completion of the keyring work.

- Repository: `/home/aditya/Projects/moreyet/hyprworks`
- HEAD when inspected: `1df2f4e` — `remove redundant services, base for hyprworks 1.0`
- Current milestone changes are uncommitted and unstaged. `git diff --cached --stat`
  was empty. Preserve all existing changes and untracked source files.
- Immediate priority: review and finish the revised `src/native/keyring.cpp`,
  then rebuild and update its documentation.
- The latest native keyring revision is newer than the last parent-validated
  build/install. It is work in progress, not a validated fix.
- Nothing was installed into the system prefix. The installation is under
  `/tmp/opencode/hyprworks-completion-install`.
- No actual secrets were read or mutated. No network profiles, user services,
  PAM configuration, portal selection or session security settings were changed.

## User goal and decisions

Build Hyprworks into a fast, first-class desktop-building runtime for released
Hyprland on fully updated Arch Linux. Hyprworks, its declared dependencies and a
Lua application should supply the desktop mechanisms. Remove replaced,
unnecessary and legacy production paths rather than keeping compatibility aliases.

- Scope is this repository. Do not add references to any external desktop
  configuration repository.
- Retain the Lua-independent `hyprworks::hyprworks` native library,
  `hyprworks::lua`, and the `hyprworks` executable.
- Integrations and dependencies remain required in the build. Feature availability
  can depend on the running compositor/services.
- Follow upstream Linux/freedesktop/Wayland interfaces. Production-used staging
  or unstable Wayland protocols are acceptable when implemented by released
  Hyprland; this is not a request to target development releases.
- Native code owns protocols, validation, ownership, cancellation and execution.
  Applications own presentation, preferences, persistence policy, workflows,
  consent and service topology.
- Do not add a service supervisor, shell-command substitutes for native APIs,
  another keyring, custom cryptography, or automatic NetworkManager persistence.
- The user explicitly chose **oo7**, which is already installed.
- Use libsecret asynchronous APIs for Secret Service access.
- Use oo7's existing Secret portal, selected with
  `org.freedesktop.impl.portal.Secret=oo7-portal`, not a duplicate Hyprworks backend.
- Keep the Cairo/shared-memory renderer until measurements justify replacing it.
- Package management remains removed.

Read the current `/home/aditya/.config/opencode/AGENTS.md` before editing. It
changed during this session. The latest rules include no tests unless explicitly
asked, no new code comments/docstrings, and a preference for the simplest
correct implementation. An earlier blanket prohibition on removing existing
tests was removed. The user's earlier request to remove tests is still
outstanding; no tests were changed or removed in this milestone. Some retained
tests reference deliberately removed APIs.

## What was already present at HEAD

The earlier runtime boundary rewrite included GIO desktop discovery, typed
NetworkManager settings, independent logind/power-profile/brightness handles,
direct Lua-owned portal requests, explicit clipboard mechanisms and single-attempt
Polkit authentication. See `rewrite-plan.md` and `architecture.md`.

The latest milestone below extends that baseline; do not revert the rewrite.

## Changes implemented in this milestone

### Isolated desktop and portal email launching

Files:

- `include/hyprworks/desktop.hpp`
- `src/native/desktop.cpp`
- `src/native/host.cpp`
- `src/native/launch.hpp`, `launch.cpp`, `launch_helper.cpp`,
  `launch_protocol.hpp`, `reaper.hpp`
- `src/lua/desktop.cpp`
- `src/gui/portal.hpp`, `portal.cpp`, `gui.cpp`
- `src/runtime/invocation.cpp`
- `CMakeLists.txt`

The new private `hyprworks-launch` executable uses GIO for desktop-entry launches,
desktop actions and default URI handlers. The Lua signature is:

`entries:launch(id, uris?, action?, activation_token?)`

Important contracts:

- Dedicated private reply socket, marked close-on-exec before any application
  launch; application stdout or inherited pipe EOF is not the completion signal.
- Request uses a sealed memfd.
- Explicit helper-ready / parent-authorize handshake. `may_have_executed=false`
  is reliable before authorization; it remains conservatively true afterward.
- Only an explicit valid helper reply acknowledges submission processing.
  This is not application readiness or proof that a desktop action succeeded.
- Parent deadline is five seconds; helper self-expiry is ten seconds.
- Cancellation signals only the helper pidfd, with signal flags `0`.
  It must never use the host process-group cancellation flag.
- Shared existing bounded reaper, 256 child slots, does not retain invocation
  or Lua resources.
- Activation tokens use a GAppLaunchContext for spawned environments and a
  targeted GDBus platform-data filter for `org.freedesktop.Application`.
- Bounds: 256 URIs, 64 KiB/string, 1 MiB request, 4 KiB reply error.

Portal email now uses `hyprworks::native::LaunchJob`. The old GIO callbacks,
private launch main context, destructor drain and invocation draining logic
were removed. Four email jobs remain the limit. Attachments are still explicitly
unsupported because standard `mailto:` cannot represent them portably.

CMake builds the helper beside the build-tree native library and installs it in
`${CMAKE_INSTALL_LIBEXECDIR}`. The native library locates it relative to its own
loaded path, with a separate build-tree directory definition. It links
`${CMAKE_DL_LIBS}` for this lookup.

A separate read-only launch ownership review found no concrete defects.
Live launches, activation-token delivery, helper timeout races and relocated
helper lookup have NOT been exercised.

### NetworkManager credential requests

Files:

- `include/hyprworks/connectivity.hpp`
- `src/native/connectivity.cpp`
- `src/lua/connectivity.cpp`

Implemented:

- `secrets`, `save_secrets`, `delete_secrets` requests.
- Raw NetworkManager flags and `hints`; removed synthesized Wi-Fi-only `fields`.
- Noninteractive GetSecrets requests reach Lua for cache lookup.
- `request_settings(id)` exposes authenticated private typed `a{sa{sv}}` settings.
  These settings do not enter recurring snapshots.
- Typed `Answer.secrets` / Lua typed settings replies preserve VPN dictionaries
  and binary credentials; the old string-map secret API is removed.
- Save/delete finish only when the application explicitly responds.
- `CancelGetSecrets` affects only matching get requests; save/delete are independent.
- Eight pending requests, normally 120-second deadlines. Inputs are bounded.
- Request-owned settings strings are wiped on retirement; returned Lua strings
  and transport copies cannot be guaranteed erased.
- A final review found automatic cancellation previously used `UserCanceled`.
  Parent changed automatic retirement to `AgentCanceled`; explicit
  `respond(id, {accept=false})` still uses `UserCanceled`.

The final cancellation-error correction was rebuilt successfully. No live
NetworkManager or keyring operations were performed.

### Keyring public API and runtime integration

Files:

- `include/hyprworks/keyring.hpp`
- `src/native/keyring.cpp`
- `src/lua/keyring.cpp`
- `src/runtime/invocation.hpp`, `invocation.cpp`
- `CMakeLists.txt`

`hw.keyring()` is registered, polled, delivered and stopped by the invocation.
The binding struct resides in `invocation.hpp`; the initially proposed separate
`src/lua/keyring_binding.hpp` was deleted. Do not recreate it unnecessarily.
The required native dependency is `libsecret-1>=0.21.8`.

Current public methods:

- `lookup(attributes, {unlock=false, timeout_ms=30000})`
- `store(attributes, secret, label, {content_type="application/octet-stream",
  collection="default", timeout_ms=30000})`
- `remove(attributes, {timeout_ms=30000})`
- `status`, `on_status`, `on_result`, `cancel`, `close`, `restart`

Native `Secret` is move-only and owns a libsecret `SecretValue`.
Lookup distinguishes absent, locked and present-but-empty binary secrets.
Default lookup must not unlock or prompt. Store may prompt.
Close returns metadata only, not secret bytes.

One operation or undelivered result per binding; eight native GLib contexts
process-wide including draining contexts; 1 MiB secrets; 32 attributes /
16 KiB aggregate; operation deadlines 1–120000 ms. Native eventfd readiness
connects the worker to the invocation. No invocation shutdown join/drain was added.

**The implementation is not finished. See the critical section below.**

### Feature availability and baseline

- CMake now generates stable `tablet/tablet-v2.xml` instead of the old unstable
  tablet XML; cursor-shape still needs the protocol definitions.
- Removed the unused tablet-manager startup requirement.
- Capture, window observation, workspace capture, clipboard observation, focus
  grabs and global shortcuts no longer prevent unrelated GUI startup when their
  feature protocols are missing.
- Added explicit guards for focus grabbing and background clipboard subscription.
- InputCapture's advertised capabilities update when its manager appears or
  disappears.
- Separate read-only review found the late InputCapture advertisement issue,
  which the parent fixed. No live Wayland validation was performed.

## Critical: keyring review and unfinished replacement

### Five defects found in the initial implementation

Reviewed against libsecret **0.21.8.2** and GLib **2.90.2**, matching the installed
packages:

1. **Prompt dismissal is not reliably propagated by convenience APIs.**
   Store/delete may report success after dismissal. The default libsecret service
   prompt wrapper can also hang on null-without-error results by attempting
   `g_task_return_error(task, NULL)`.
2. **Cancellation on the invocation thread uses the wrong GLib context.**
   GCancellable handlers run synchronously. Libsecret's prompt cancellation
   starts async Dismiss work on the calling thread's default context, which the
   headless invocation does not pump.
3. **Owner-change notifications alone do not pin mutations.**
   Internal libsecret calls use the service proxy's name; a well-known name can
   resolve to a replacement daemon between suboperations.
4. **`secret_service_clear()` can complete before all deletions drain.**
   It fans deletions out and returns the aggregate task on the first error.
   Other deletions/prompts can remain active after the application retires its
   operation.
5. **Stopping context iteration immediately after proxy unref leaks deferred
   cleanup.** GDBus unsubscribe destroy notifications and retained tasks can
   need later context turns, escaping the advertised context accounting bound.

### Latest on-disk revision at handover

The implementation agent rewrote **only `src/native/keyring.cpp`** after the
first build/review. Parent inspected a 775-line revision while preparing this
handover. It now contains:

- `KeyringService`, a SecretService subclass with custom prompt virtual methods.
- `PromptCall`, combining an authenticated Completed signal subscription with
  `secret_prompt_perform()` completion; passes no expected type to libsecret
  and validates the expected type itself.
- A constructor override calling the GDBusProxy ancestor constructor.
- An independently owned D-Bus connection; separate well-known-name watch;
  unique-owner-bound proxy; explicit post-construction property validation
  before opening the libsecret session.
- Worker-context cancellation outside the state mutex; invocation methods
  publish cancellation intent.
- Serial search/delete/re-search instead of `secret_service_clear()`, with a
  newly introduced maximum of **32 removals**.
- `AsyncLifetime` tracking task/proxy/connection destruction through GObject
  qdata notifications and queued callbacks, private bus close, watch destruction
  and a low-priority idle cleanup barrier.

These are attempted fixes, not yet a parent-reviewed or parent-built completion.
Review complexity and actual lifetime guarantees before extending them. Public
headers/Lua integration remain unchanged. API documentation predates these
changes, especially the new removal bound and detailed removal semantics.

### Verified upstream gotchas for continuing

- `secret_service_open()` ignores its `service_bus_name` argument in this release.
- Plain `g_async_initable_new_async(SECRET_TYPE_SERVICE, ..., "g-name", unique)`
  does not fix that: SecretService's constructor overwrites the name, bus type,
  path, interface and proxy flags.
- Setting those construct-only properties after construction is invalid.
  Setting strings again inside a chained derived constructor can leak because
  GDBusProxy's construct-only string setters do not free the previous value.
- Bypassing SecretService's default-setting constructor and using the
  GDBusProxy/GObject ancestor constructor was source-verified as workable.
  Normal instance initialization and inherited async initialization still run.
  However, **this is an implementation-dependent workaround, not a documented
  libsecret factory guarantee**. Review whether it is acceptable under the
  supported-upstream/simple-code requirement; prefer a supported alternative
  if one is established. Runtime configuration validation must fail closed.
- Prompt virtual overrides are documented extension points. Do not call the
  buggy parent `prompt_async` wrapper.
- `secret_prompt_perform_finish()` ignores the `dismissed` bit. Null-result
  checks alone are insufficient: a dismissed prompt can carry a validly typed
  non-null payload. Observe the authenticated `Completed(bv)` signal and
  coordinate it with async completion without assuming callback order.
- Keep real errors, explicitly reject null-without-error, and validate result
  types in the custom wrapper.
- A unique-name proxy alone does not notice the well-known name moving while
  the old connection stays alive. Keep the separate well-known-name watch.
- Do not close a `g_bus_get()` shared connection. Teardown needs an owned
  connection if it closes the transport.
- Service finalization + connection close + `g_main_context_pending()==false`
  is not sufficient: prompt helpers can outlive the service, and name watches
  and asynchronous callbacks have separate ownership.
- Account for connection creation, initialization, operations and prompt helper
  tasks; consume late initialization results without starting more work.
- Cancel on the worker, close the private connection asynchronously, wait for
  all tracked owners and watch destruction, release proxies, then process a
  lower-priority idle barrier after unsubscription. Never release the eight-slot
  accounting reservation while cleanup is still outstanding.
- GLib offers no hard wall-clock guarantee. A stuck cleanup must retain its
  bounded native slot, not block the invocation or silently escape accounting.
- `secret-paths.h` is gated behind unstable-API macros. Prefer the ordinary
  SecretService/SecretItem async API instead of adding that dependency surface.

Useful upstream sources:

- https://github.com/GNOME/libsecret/blob/0.21.8.2/libsecret/secret-service.c
  — constructor near 537, default prompt wrapper near 319, async initialization
  near 737, public factory and virtual dispatch.
- https://github.com/GNOME/libsecret/blob/0.21.8.2/libsecret/secret-prompt.c
  — cancellation near 382, finish/dismissal behavior near 508.
- https://github.com/GNOME/libsecret/blob/0.21.8.2/libsecret/secret-paths.c
  — Delete destination near 1498, prompt completion near 1983.
- https://github.com/GNOME/libsecret/blob/0.21.8.2/libsecret/secret-methods.c
  — store completion near 1034, clear fan-out near 1586.
- https://github.com/GNOME/glib/blob/2.90.2/gio/gdbusconnection.c
  — close/cancellation near 2785, signal unsubscribe cleanup near 4148.
- https://github.com/GNOME/glib/blob/2.90.2/gio/gdbusnamewatching.c
  — unwatch lifetime near 873.
- https://github.com/GNOME/glib/blob/2.90.2/gio/gdbusproxy.c
  — construct-only property setters and finalization.

## User-supplied environment diagnostics

The user ran read-only diagnostics in their desktop session:

```text
oo7 0.7.3-2
libsecret 0.21.8.2-1
glib2 2.90.2-1
systemd 262.2-1
```

Both `oo7-daemon.service` and `oo7-portal.service` showed loaded / active / running,
`Result=success`, `ExecMainStatus=0`. `org.freedesktop.secrets` was owned by
`/usr/lib/oo7-daemon`. The journal showed successful service startups and no errors.

The service setup looks healthy. There is no evidence requiring service restarts,
keyring resets, unlock attempts, PAM edits or configuration changes. This confirms
service availability only, not credential operations or prompt correctness.
Do not ask the user to paste secret lookup/search output.

Earlier platform inspection found Hyprland 0.57.2, Wayland 1.26.0,
wayland-protocols 1.50, CMake 4.5.1 and Lua 5.5.1.

## Validation actually performed

The following passed **before the latest keyring rewrite**:

- Full warning-enabled Debug build in `build/completion`.
- Relink with `-Wl,--no-undefined` for shared libraries and executables.
- Rebuild after the NetworkManager AgentCanceled correction.
- Installation into `/tmp/opencode/hyprworks-completion-install`.
- Installed CLI `--help` and `--version` (`hyprworks 0.5.0`).
- Existing headless `tests/host.lua`.
- Existing isolated-D-Bus `tests/dbus_service.lua`.
- `git diff --check`.
- Native library dependency inspection: libsecret linked, no Lua dependency.
- Executable permission/presence of installed `libexec/hyprworks-launch`.

Commands for resuming validation, from the repository:

```sh
cmake -S . -B build/completion -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DHYPRWORKS_BUILD_TESTS=OFF \
  -DCMAKE_INSTALL_PREFIX=/tmp/opencode/hyprworks-completion-install \
  -DCMAKE_SHARED_LINKER_FLAGS=-Wl,--no-undefined \
  -DCMAKE_EXE_LINKER_FLAGS=-Wl,--no-undefined
cmake --build build/completion -j 2
cmake --install build/completion
git diff --check
```

The existing headless checks previously run were:

```sh
env HYPRWORKS_CONFIG_DIR=/home/aditya/Projects/moreyet/hyprworks/tests \
  /tmp/opencode/hyprworks-completion-install/bin/hyprworks \
  --headless --no-watch --entry host.lua
env HYPRWORKS_CONFIG_DIR=/home/aditya/Projects/moreyet/hyprworks/tests \
  dbus-run-session -- /tmp/opencode/hyprworks-completion-install/bin/hyprworks \
  --headless --no-watch --entry dbus_service.lua
```

These do not exercise the new keyring API. No live credential, prompt, network,
launch-token, Wayland, capture or performance validation has been done.
Do not represent a compile/link pass as validation of those behaviors.

## Documentation and remaining milestones

Current docs:

- `API.md`: new launch, keyring and typed credential contracts.
- `README.md`: libsecret/oo7 requirements, helper installation, support link.
- `architecture.md`: ownership, worker, helper and shutdown boundaries.
- `support.md`: supported stack, providers, deployment and known missing features;
  installed by CMake.
- `completion-plan.md`: milestones, validation and explicit keyring review blocker.
- `rewrite-plan.md`: earlier rewrite and reference to subsequent completion work.

Update these after deciding/finalizing the keyring fix. In particular, distinguish
tested behavior from intended contracts and document serial removal bounds.

After completing this milestone, the agreed order is:

1. Secure ext-session-lock surfaces, PAM authentication, logind locked-state
   reporting, fail-secure persistent locker lifetimes and output hotplug.
2. Idle notification/inhibition, display power and output configuration;
   applications own automatic locking, suspend and persistence.
3. UDisks2 device/volume discovery and explicit mount/unmount/eject/unlock/lock.
4. Remaining portals: Background, Wallpaper, RemoteDesktop, Clipboard, USB,
   DynamicLauncher token decisions and ScreenCast restoration. Secret stays oo7.
5. Complete deployment/service/IME/portal routing documentation and validation.
6. Measure wakeups, latency, memory, rendering, capture and reload/shutdown costs
   before choosing optimizations.

Email attachment support still needs a documented compatible mailer integration,
not invented mailto parameters. None of these later milestones has been implemented
in this work session.

## Agent/work ownership at handover

The only implementation still active when the stop request arrived was the native
keyring correction agent. It was explicitly told to stop, finish only an
already-in-flight atomic write, make no further edits/builds and report its state.

- Keyring implementation session: `ses_dc077bcdeffefaoU1jc4ZfnvJ2`
- Read-only keyring review session: `ses_dc0692f23ffeCbWUlntTgIONel` (completed)
- Launch implementation session: `ses_dc0785dacffetKICb6M3K996aq` (completed)
- Connectivity implementation session: `ses_dc07701ecffe094KaHVqp2P0yH` (completed)

The implementation agent has now **confirmed it stopped**. No edits, builds or
background work remain in flight. Inspect the current keyring file and git status
before continuing. Session identifiers are historical coordination aids, not a
requirement to reuse these agents.

### Final implementation-agent report

- Only `src/native/keyring.cpp` changed during the correction round.
- Native warning-enabled syntax and standalone shared-library link checks passed
  before the last small edits. Those final edits simplified repeated cancellation,
  cleared completed-operation deadlines and ignored duplicate prompt signals.
  **The final file has not been recompiled.**
- No full build, runtime validation, tests or credential access occurred during
  that correction round.
- The ancestor-constructor bypass needs an explicit acceptance decision or a
  supported replacement/upstream fix. No documented per-instance alternative was
  found in this libsecret version.
- The bypass omits the parent constructor's generated interface-info assignment;
  review the validation/compatibility consequence.
- Private bus setup currently requires `DBUS_SESSION_BUS_ADDRESS`. There is no
  synchronous address-discovery fallback.
- Serial deletion can fail after deleting 32 items if more unlocked matches
  remain. Partial mutation is possible and needs to be documented.
- Final lifecycle behavior still needs independent ownership review and isolated
  runtime validation. Do not treat task qdata accounting as proven merely because
  it compiles.

Downloaded upstream sources are available in `/tmp/opencode/keyring-upstream/`:

- libsecret: `secret-service.c`, `secret-prompt.c`, `secret-paths.c`,
  `secret-methods.c`, `secret-session.c`
- GLib: `gdbusconnection.c`, `gdbusproxy.c`, `gdbusnamewatching.c`, `gtask.c`,
  `gobject.c`

The last standalone artifact,
`/tmp/opencode/hyprworks-keyring-reviewed.so`, predates the final small edits.
The build-tree and temporary installed libraries also predate this native rewrite.
