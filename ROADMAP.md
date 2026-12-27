# Road to 1.0

The release target is a stable Lua and C++ runtime for Hyprland.
The criteria below apply to the installed package as well as the build
tree. Record the versions, observations and remaining failures for each candidate
before promoting it.

## 0.7.x — Runtime and packaging

- Build with the PacShelf flags. Check warnings, staged paths, helper discovery
  and library dependencies. Verify the signed package against the repository.
- Exercise edits, atomic saves, removed modules, reloads and shutdown while jobs
  are active. Check for lost callbacks, growing descriptor counts and orphaned
  helpers. Document which failures require a restart.
- Interrupt audio, Wayland, D-Bus and portal connections independently. Check
  recovery or a clear terminal error, including the fate of files in progress.

## 0.8.x — UI and developer experience

- Run the API examples in fresh invocations. Check diagnostics
  for bad entries, missing modules, invalid properties and retired handles.
- Exercise keyboard navigation, pointer and touch interaction, UTF-8 selection,
  IME composition, password privacy and AT-SPI actions in the same applications.
- Check scrolling, popups and focus preservation across tree replacements,
  fractional scaling and output changes.

## 0.9.0 — Performance and API review

- Compare an idle surface, a scrolling list and a recording session against the
  previous release on the same machine. Record CPU time, resident memory,
  frame timing, dropped frames and descriptor counts over repeated reloads.
- Reconcile public names, return values, errors, callback order, limits and
  cancellation behavior with [API.md](API.md). Publish migration notes for
  each incompatible change before freezing the Lua API.
- Build an external C++ consumer against the installed CMake targets. Keep
  full-version SONAMEs unless binary compatibility is explicitly established.

## 1.0.0 — Release candidate

- Verify runtime behavior on current Arch Linux and Hyprland across output
  hotplug, suspend/resume, lock recovery, authentication, clipboard transfers,
  portal requests, recording and shutdown. Isolate failure cases.
- Resolve outstanding crashes, data loss, privacy regressions and unbounded
  resource growth. Repeat affected scenarios on the packaged candidate.
- Publish the supported Lua and CLI contracts, upgrade instructions and known
  limitations. Preserve documented 1.x behavior across minor releases and
  reserve incompatible changes for the next major version.
