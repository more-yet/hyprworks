# Runtime boundary rewrite

## Goal

Hyprworks exposes native services, protocols and GUI mechanisms to Lua. Applications
choose presentation, preferences, workflows and process topology. Native code owns
validation, resource lifetimes, asynchronous execution and protocol safety.

The rewrite is confined to this repository. It does not introduce a replacement
package manager, a service registry, a plugin framework or compatibility aliases.

## Implementation sequence

All seven steps below are implemented without compatibility aliases.

1. Replace custom desktop-entry enumeration with GIO discovery and monitoring.
   Integrate application launch completion into polling instead of blocking the
   invocation in a private event loop.
2. Replace the lossy Wi-Fi form model with NetworkManager settings and explicit
   backend operations. Preserve backend data rather than rebuilding authentication
   settings from a subset of fields.
3. Separate logind, power-profile and brightness connections. Remove the combined
   session facade and desktop-specific session-switch workflow.
4. Replace the portal's private UI D-Bus protocol with a Lua handle exposing
   snapshots, decisions and change notifications. Keep the standard portal
   interfaces, caller authentication, request identities and resource ownership.
5. Remove native clipboard history and automatic persistence policy. Retain
   selection observation, transfers, owned payloads and explicit publication.
6. Make portal appearance and lockdown values explicit application inputs.
   Remove invented email-attachment support and native authentication retry UI.
7. Update the public API and architecture documentation. Remove replaced code and
   names instead of retaining migration paths.

## Invariants

- Backend acknowledgments remain distinct from observed state changes.
- Transport failure does not imply that a remote mutation was undone.
- Service replacement retires old identities; mutations are never replayed.
- Callbacks cannot outlive their invocation or deliver to replaced handles.
- Descriptors, buffers and asynchronous jobs retain their owners until completion.
- Consent, authentication, cancellation cleanup and resource bounds remain native.
- Required integrations remain built together.

## Validation

Build both libraries and the executable, inspect the complete rewrite diff, and
run compatible existing checks. Do not create, modify or remove test files.
Report existing checks that depend on removed APIs rather than adding aliases
or disguising incompatible checks as successful.

## Validation results

- Configured `build/rewrite` with `HYPRWORKS_BUILD_TESTS=OFF` and built both shared
  libraries and the executable with the project's compiler warnings enabled.
- Ran the existing headless host-I/O and isolated D-Bus service checks successfully.
- Checked the executable's help and version entry points.
- Installed into `/tmp/opencode/hyprworks-rewrite-install` and ran the installed
  executable's version entry point.
- Passed staged and unstaged whitespace/error checks.
- Reviewed protocol ownership, callback lifetime, cancellation and stale replies.

Existing test sources were left unchanged. The combined session checks, Wi-Fi
form checks, automatic Polkit-retry checks and private portal-UI fixtures retain
contracts deliberately removed by this rewrite. No compatibility code was added
to satisfy them. The full test suite and live desktop interactions were not run.

GIO desktop actions have no cancellable asynchronous action API. They run outside
the invocation thread, but an already-running action must return before final
resource release. Snapshot limits bound the projected desktop metadata, not GIO's
internal discovery allocations.
