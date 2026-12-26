# Whitecube 0.17.0

Release date: 2026-12-26

## Summary

Whitecube 0.17.0 is a long-session efficiency and settings polish follow-up to 0.16.1. It adds hover tooltips to the
settings window, makes helper-job wakeups event-driven, and closes several indefinite retry/polling paths in the
always-running daemons so that CPU usage and process churn stay bounded over long sessions. Verified with the full
Debian 13 isolated release build and test suite.

## Settings UX & job handling (`cube-settings`)

- **Hover tooltips**: buttons, toggles, sliders and steppers can carry tooltip text (`add_hit_tip()`, `button_ex_tip()`,
  `toggle_ex()`, `slider_ex()`, `stepper_ex()`), rendered on pointer hover via the new `hover_id`/`pointer_inside` UI
  state, with existing call sites unchanged through backward-compatible wrappers.
- **Event-driven job wakeups**: helper subprocess I/O and `SIGCHLD` now wake the main loop directly instead of relying
  on short poll timeouts, reducing idle wakeups while jobs run.
- **Bounded failure retry**: failed table loads now update the table `stamp`, so the 2 s maintenance tick no longer
  re-forks a persistently failing helper every 2 s indefinitely; the retry cadence matches successful loads.
- **Fatal `signalfd` failure**: when termination signals are blocked but `signalfd` creation fails, `cube-settings`
  now exits at startup instead of running with SIGTERM/SIGINT/SIGHUP blocked and no reader (previously killable only
  via SIGKILL), matching `cube-status` and the `cube-ca` supervisor. The job-reap poll fallback rises from 10 ms to
  100 ms in the remaining degraded path.

## Shared preferences drain (`native-preferences.h`)

- The unbounded `while (g_main_context_iteration(NULL, FALSE))` drains in `wc_prefs_visit()` and `wc_prefs_changed()`
  are replaced by `wc_prefs_drain()`, capped at 8 iterations. The host daemons run `poll()`-driven event loops rather
  than a GLib main loop, so a self-rescheduling GLib source can no longer stall the compositor, top bar or settings
  event loops. Changes still in flight are picked up by the next periodic `wc_prefs_changed()` call. The deliberate
  1 s re-read fallback on non-dconf GSettings backends (which send no change notifications) is unchanged.

## Audio recovery (`cube-audio`)

- The ESTRPIPE resume wait in `pcm_recover()` is bounded to ~2 s (200 × 10 ms) instead of looping until the device
  leaves `EAGAIN`; it then falls through to `SNDRV_PCM_IOCTL_PREPARE`, which reports the failure instead of spinning at
  100 wakeups/s for an entire playback, consistent with the existing 8-retry cap in `pcm_write()`.

## Verification

- Full isolated Debian 13 release build (`tools/build-debian.sh`) with the complete C, Python and Node test suites.
- Targeted compile checks and the `settings-test`, `status-theme-test`, `status-apps-test`, `status-jobs-test` and
  `cube-status --selftest` suites pass on the host toolchain.
