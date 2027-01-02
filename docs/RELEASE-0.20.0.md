# Whitecube 0.20.0

Release date: 2027-01-02

## Summary

Whitecube 0.20.0 delivers a major overhaul of Whitecube Settings (`cube-settings` and `cube-settings-helper`) focused on
desktop UX, low-level system configuration, and reliable root administration.

## Settings UX (`cube-settings`)

- **Grouped navigation & global search**: reorganized the sidebar into three sections fitting all 17 pages cleanly at
  the default 1100×760 window size, with hover states, status pill badges, a pinned Root status pill in the sidebar
  footer, and keyword-indexed global search (`Ctrl+K` or `/`).
- **Editing & feedback**: added page-header `UNSAVED` indicators, Refresh (`F5` / `Ctrl+R`), a draggable content
  scrollbar, severity-coded click-to-dismiss toasts, and auto-focused modal dialogs with inline authentication error
  retry.
- **Rich text inputs**: expanded text fields to 1024 bytes with UTF-8 cursor editing, horizontal scrolling, and safe
  rendering of long values such as kernel command lines.

## Low-level system configuration

- **Kernel & Hardware (`--page kernel`)**: four sub-tabs covering `sysctl` presets, live tunables and custom entries in
  `/etc/sysctl.d/99-whitecube.conf`; CPU frequency governor, EPP, turbo boost, SMT and vulnerability inspection; kernel
  module load/unload, autoload and blacklisting; and swap/ZRAM status, kernel command line and validated
  `/etc/default/grub` editing with automatic `update-grub` rollback on failure.
- **Limits & Config (`--page lowlevel`)**: four sub-tabs for `systemd-logind` drop-ins, `systemd-journald` limits and
  vacuuming, PAM resource limits (`/etc/security/limits.d/99-whitecube.conf`), and `/etc/hosts` plus
  `/etc/whitecube/config` editing.
- **Expanded system pages**:
  - **Firewall**: interactive UFW rule builder, numbered rule deletion, and `whitecube-net-switch` IP lockdown controls.
  - **Services**: live unit filtering, Restart action, and an inline `journalctl` logs viewer.
  - **Session Bus**: live service status badge and dirty-state tracking.
  - **Advanced**: JSON preference profile export/import modals, value range metadata, and override indicators.
  - **Users & Access**: root-access diagnostics and confirmation prompts for `sudo` group changes.

## Root access & helper session (`cube-settings-helper`)

- **Startup diagnostics**: probes `sudo`, admin group membership, installed helper ownership/version (flagging stale
  helpers), and `/etc/sudoers.d/whitecube-settings` state without prompting for a password.
- **Persistent root session**: authenticates once via `sudo -k -S` into a persistent JSON-line RPC helper session, wipes
  the password buffer immediately with `explicit_bzero`, writes audit entries to syslog, auto-locks after 10 idle minutes,
  and exposes one-click Lock/Unlock controls in the sidebar footer.
- **Reliable fallback & hardened sudoers installer**: fixes `sudo -S` stdin leakage, automatically falls back to
  password unlock with inline `needs_root` banners when passwordless `CUBE_FREE` rules are not installed, and provides a
  `visudo -c`-validated atomic installer (`sudoers-install`) for the hardened `/etc/sudoers.d/whitecube-settings` policy.

## Packaging

- No new package dependencies.
- The Debian package continues to avoid installing `/etc/sudoers.d/*` automatically and keeps core desktop binaries
  free of X11/XCB linkage.

## Upgrading

Reopen `cube-settings`, or log out and back in to load updated desktop binaries. Existing
`/etc/sudoers.d/whitecube-settings` rules can be upgraded interactively from **Users & Access** or installed manually
from `/usr/share/doc/whitecube-desktop/whitecube-settings.hardened`.

## Verification

- Full Debian 13 build (`tools/build-debian.sh`) running C, Python, Node, bus, portal, `wc-suite`, and expanded
  `settings-test` / `test-settings-transactions.py` / `settings-integration-test.py` suites with zero warnings and
  X-free binary verification.
- Release archive verification (`tools/verify-release.py`) checking package integrity, strict headless session/settings
  contracts, install/upgrade/removal lifecycle from `0.19.1`, and installed Wayland runtime smoke tests.
