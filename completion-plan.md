# Desktop runtime completion

## Contract

Target released Hyprland and fully updated Arch Linux. Hyprworks and its declared
dependencies provide native mechanisms; Lua applications own presentation,
preferences, consent and session deployment. Do not duplicate existing system
services, add compatibility aliases or substitute shell commands for native APIs.

Production-used staging protocols are supported where released Hyprland implements
them. Protocol names ending in `v1` do not imply a stable designation. Implemented
interface versions, rather than the newest XML version alone, determine bindings.

## First implementation milestone

- Isolate desktop-entry and portal email launches in a private GIO helper.
- Propagate activation tokens for both process and D-Bus application activation.
- Cancel only the helper and reap without retaining an invocation.
- Add asynchronous Secret Service access through libsecret, with oo7 as the
  required provider and explicit control over interactive unlocking.
- Expose NetworkManager get/save/delete requests and their typed payloads without
  copying credentials into recurring snapshots or choosing persistence policy.
- Use oo7's existing Secret portal instead of implementing another one.
- Use the stable tablet protocol definition required by cursor-shape and remove
  the unused tablet-manager startup requirement.
- Move capture, background clipboard, focus-grab and shortcut availability checks
  to their feature boundaries instead of rejecting unrelated GUI startup.

## Remaining milestones

1. Secure session-lock surfaces, PAM authentication, locked-state reporting and
   safe persistent locker lifetimes, including output hotplug.
2. Idle notification/inhibition, display power and output configuration. Keep
   automatic locking, suspension and configuration persistence in the application.
3. UDisks2 device/volume discovery and explicit mount, unmount, eject, unlock and
   lock operations with authorization and cancellation.
4. Background, Wallpaper, RemoteDesktop, Clipboard and USB portal mechanisms;
   DynamicLauncher decisions and ScreenCast restoration. Secret belongs to oo7.
5. Document and validate the complete dependency/session contract, including IME
   providers, D-Bus activation, portal selection and systemd user-service lifetimes.
6. Review other blocking operations and resource bounds. Measure rendering,
   capture, idle wakeups and reload/shutdown before selecting optimizations.

Email attachments require a documented compatible mailer integration. They must
not be encoded through invented `mailto:` parameters or reported as supported
without an implementation.

## Validation

Build with project warnings enabled, verify installation and inspect public API
contracts after each milestone. Exercise live desktop behavior only in an
appropriate session without modifying existing credentials, network profiles or
session security settings. No new or modified test sources or infrastructure.

Record actual checks and remaining limitations; a successful build does not
establish protocol correctness, desktop completeness or measured performance.

The first milestone was built with warnings and undefined-symbol link checks in
`build/completion` and installed into a temporary prefix. Installed CLI help/version and the existing
headless host and isolated D-Bus checks passed. Dependency inspection confirmed
that the native library links libsecret without Lua, and the private launch
helper is installed as an executable. Whitespace checks passed.

No credentials were read or mutated and no service, PAM or session configuration
was changed. Live oo7 operations, locked-item prompts, desktop activation-token
delivery and helper timeout races remain unvalidated. Existing checks were not
rewritten or removed; some still reference the earlier API.

Keyring review identified prompt-dismissal, cancellation-context, owner-change,
delete-draining and deferred-cleanup defects in the initial implementation.
Those fixes must pass another ownership review before this milestone is complete.
