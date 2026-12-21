# Whitecube 0.15.0

Release date: 2026-12-21

## Summary

- **Cube Browser**: new preferences store and config UI (`prefs.c`, `config-ui.c`), broker/DOM/engine/flex/layout and
  JavaScript web-API improvements, new `browser-features` and prefs tests. Memfd seal assertions in the test suite now
  check for the required seals instead of exact equality, fixing failures on kernels with `vm.memfd_noexec` (which add
  `F_SEAL_EXEC`).
- **Cube Player**: fixed link/run failures from the bundled `libmpv` by providing its dependencies (`libmujs3`,
  `libsixel1`, `libxpresent1`, `liblua5.2-0`) and linking with `--disable-new-dtags` so the `.deps` directory is
  searched transitively.
- **Cube Editor, Chrootables, Cube Train**: assorted fixes and expanded tests.
