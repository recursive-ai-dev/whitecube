# Whitecube 0.18.0

Release date: 2026-12-29

## Summary

Whitecube 0.18.0 lets games and 3D applications capture the mouse, and fixes two defects in how the compositor shuts
down.

## Compositor (`whitecube-compositor`)

- **Pointer capture (new)**: implement `zwp_relative_pointer_manager_v1` and `zwp_pointer_constraints_v1`, so
  applications can lock or confine the pointer. Without them, mouse-look in a browser game stopped partway round.
  A lock or confinement applies only while its surface holds both pointer and keyboard focus. It is released for the
  tab panel, window drags, drag and drop and the screen lock.
- **Stop signals killed the compositor**: `SIGTERM` and `SIGHUP` could be delivered to a library thread (dconf, GLib
  or pango), ending the process with status 143 or 129. Cleanup was skipped and startup programs were left running.
  `SIGTERM`, `SIGINT` and `SIGHUP` are now blocked before any thread starts, so the event loop receives them.
- **Abort on the normal shutdown path**: the session-lock listener is now detached before the display is destroyed.
  wlroots 0.18 asserted on it and aborted the compositor.

## Upgrading

Log out and back in to load the new compositor. The first logout after installing still runs the previous one.

## Build

- Link `pixman-1` explicitly in `meson.build` and `BUILD.sh`.
- Add the generated pointer-constraints and relative-pointer protocol sources.

## Verification

- Full isolated Debian 13 release build (`bash tools/build-debian.sh`), package verification (`packaging/verify-deb.py`),
  and C, Python, Node, bus, portal, and `cube-browser` test suites.
- New headless tests: `pointer-capture` drives a real Wayland client through lock, release, resume and confinement;
  `compositor-shutdown` checks that `SIGTERM`, `SIGINT` and `SIGHUP` exit with status 0 and stop startup programs.
- Pointer capture has been tested headless only, not yet with physical input hardware.
