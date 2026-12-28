# Whitecube 0.17.1

Release date: 2026-12-28

## Summary

Whitecube 0.17.1 is a targeted security, correctness, and polish maintenance release across the compositor, session bus,
desktop portal, settings stack, browser, AI tools, workspace health checks, and utility apps.

## Core Desktop, Bus & Portal

- **Compositor (`whitecube-compositor`)**:
  - Clear Wayland primary selection (`wlr_seat_set_primary_selection(NULL)`) alongside regular clipboard selection on
    screen lock and when `privacy_clipboard=false`, closing a middle-click clipboard leak across locks.
  - Release `saved->claimed` layout slots on window unmap/destroy (`wc_release_saved_slot`) and recycle unclaimed slots
    in `wc_save_layout()` so long sessions do not exhaust layout persistence after 64 windows.
- **Session bus (`whitecube-bus`)**:
  - Call `conn_shutdown()` if outbound queue allocation or `F_DUPFD_CLOEXEC` fails after a partial direct write,
    preventing D-Bus wire-stream framing corruption; avoid redundant `EAGAIN` `conn_flush()` retries.
  - Accept spec-valid unquoted match rule values in `match_parse()` and skip serial `0` on wraparound.
  - Open the `NOTIFY_SOCKET` fd before installing the seccomp filter so `SYS_socket` is removed from the seccomp
    allowlist.
- **Desktop portal (`whitecube-portal`)**:
  - Watch Whitecube config and accessibility directories via `inotify` for live `SettingChanged` signals, support
    `"high_contrast"` JSON and `/etc/whitecube/config` fallback, and support `""` / `*` / `prefix.*` globs + dedup in
    `Settings.ReadAll` plus `ReadOne` interface inference.
  - Honor `handle_token` in `OpenURI` (preventing GTK4/libportal hangs), detach `OpenURI` browser launches from
    `PR_SET_PDEATHSIG` so portal restarts do not kill open browsers, and disconnect cleanly on malformed bus frames.

## Settings & System Helper

- **`cube-settings` & `cube-settings-helper`**:
  - Fix Display `(x, y)` coordinate editing by comparing textfields against the current `(hd->x, hd->y)` values so
    `Apply` and `Revert` activate on edits.
  - Compute modal dialog height dynamically so `Add Wi-Fi` inputs no longer overlap `OK`/`Cancel`; align the `seccomp`
    default label (`kill`) and avoid a premature bus-save toast before password entry.
  - Rank `/sys/class/backlight/*` consistently (`raw > platform > firmware`, then `max_brightness`) across `power()`,
    `brightness()`, and `cube-settings` (`page_power` now uses the first ranked backlight), and detect USB-C PD chargers
    (`USB*`).
  - Drop privileges directly via `subprocess.run(..., user=..., group=...)` in `bus_set()` instead of invoking
    `sudo -u`, preserving `XDG_RUNTIME_DIR` and `DBUS_SESSION_BUS_ADDRESS` so `whitecube-bus.service` actually restarts.

## Native Browser, AI Suite & Utilities

- **`cube-browser`**:
  - Unpack `(idx << 16) | total` from `CB_FOUND` instead of displaying raw packed values (e.g., `65537 matches`).
  - Mark `position: fixed` hitboxes and track page scroll so fixed headers/links remain clickable after scrolling.
  - Copy the source URL before zeroing `out[0]` in `compute_referer()`, fixing lost `Referer` headers across redirects.
  - Call `ensure_visible()` during `about:config` draw after keyboard navigation (`Up`/`Down`/`PgUp`/`PgDn`/`Home`/`End`).
- **`cube-train`**:
  - Distinguish user-initiated `SIGTERM`/`SIGINT` grace (`stop_grace=55` s, matching `worker.py`) from thermal emergency
    grace (`grace=10` s) in `train_supervisor.py` so Stop no longer `SIGKILL`s training mid-validation or checkpoint save.
  - Keep the out-of-process CPU thermal watchdog active for `--device cpu` runs (`probe=None`).
- **`desktop-chat` & `bin/cube-chat`**:
  - Replace full-prefix `write_file` diffing with unified diff hunks (`±3` context lines) so edits deep in long files
    are shown in approval prompts; fix `cli.js` local runtime Python path (`rt.interpreter`) and `chat:send`
    `{ persisted, cancelled }` handling so cancelled/rejected turns do not leave ghost bubbles or false `.failed-send`
    states.
  - Move `cube-chat`'s `tg-serve.log` out of `/tmp` to `STATE_DIR` with `O_NOFOLLOW | 0o600`, bound file reads/snapshots
    to 16 MiB, switch `diff_lines()` to `difflib.unified_diff()`, and terminate timed-out command process groups with
    `os.killpg`.
- **`wc-suite`, `cube-apps`, `cube-lab` & Workspace Health**:
  - Fix `wc-logout` to target `whitecube(-compo)?` (packaged `whitecube-compositor`), fix `wc-display --settings` PATH
    lookup, delegate `wc-suspend` to `whitecube-suspend` when installed, and avoid blocking `wpctl` probes when no live
    `pipewire-0` socket exists.
  - Fix `cube_hash` per-entry manifest algorithm verification, `cube_rename` `ValueError` undo error formatting + O(N)
    rollback, `cube_theme.write_output` `renameat2(RENAME_NOREPLACE)` fallback for FAT32/exFAT filesystems, `Ctrl+O`
    picker hooks for `CubeLock`/`CubePdf`, and `cube_lock` Pango escaping & busy guards.
  - Remove the hardcoded developer `TARGET_MACHINE_HASH` check in `bin/cube-lab`, update `workspace/health.py` to check
    `whitecube-compositor`, fix `workspace/server.py` checkout helper fallbacks, pass `-DWHITECUBE_VERSION` in
    `BUILD.sh`'s sysroot branch, and sync CLI `--version` strings across first-party scripts to `0.17.1`.

## Verification

- Full isolated Debian 13 release build (`bash tools/build-debian.sh`), package verification (`packaging/verify-deb.py`),
  and C, Python, Node, bus, portal, and `cube-browser` test suites.
