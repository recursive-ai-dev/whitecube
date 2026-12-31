# Whitecube 0.19.0

Release date: 2026-12-31

## Summary

Whitecube 0.19.0 adds Alt+keypad character codes, fixes bus settings being discarded when the bus fails to restart, and
makes every native program report the version it was built from.

## Compositor (`whitecube-compositor`)

- **Alt codes (new)**: hold Alt, type a character's decimal Unicode number on the keypad and release Alt, as on the Linux
  console. Alt+64 types `@` and Alt+233 types `é`, with Num Lock on or off and whatever the keyboard layout. Any other key
  abandons the code. Control characters are not typed, and codes do not work on the lock screen.
- Alt+keypad digits therefore no longer reach applications. Ctrl+Alt+keypad and Alt+Shift+keypad still do.
- Numbers are Unicode, as on the console, not the Windows code pages: they agree from 32 to 126, and from 160 to 255
  with the Windows codes that start with a zero.
- Chromium and Electron applications ignore characters above 65535, such as most emoji.

## Settings (`cube-settings-helper`)

- **Saved bus settings were lost**: when `whitecube-bus` failed to restart, the helper called a logging function that did
  not exist. The error rolled back the settings just saved. The failure is now recorded in the journal and the settings
  are kept.

## Desktop

- The bar shows day and month names in the user's language (`LC_TIME`).
- `whitecube-bus`, `whitecube-portal` and the settings reports show the package version instead of fixed old numbers.
- `wc-lab` explains that Command Center is a separate optional package when it is not installed.

## Build

- A failing `cube-browser` or `cube-player` test now fails the build. It was previously ignored.
- `packaging/verify-deb.py` explains when `fakeroot` is installed but cannot run, for example without SysV IPC, and the
  package tests that need it are skipped with that reason.

## Upgrading

Log out and back in to load the new compositor.

## Verification

- C, Python, Node, bus, portal and `wc-suite` test suites.
- New headless test: `alt-codes` types through the compositor's own key handlers into a real Wayland client. It covers
  overlapping digits, Num Lock, abandoned and invalid codes, the lock screen, and the layout being restored afterwards.
- Alt codes were also typed into `foot` and an Electron text field on a headless compositor, not yet with a physical
  keyboard.
