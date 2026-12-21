# Whitecube 0.16.0

Release date: 2026-12-21

## Summary

Whitecube 0.16.0 dramatically optimizes the core native Wayland desktop across rendering, IPC, input handling, event-loop
idle wakeups, and portable amd64 code generation, while also adding session-bus settings/hardening, compositor software
fallback, and compressed firmware inspection.

## Desktop Performance Optimizations

- **Living wallpaper & Cosmos (`cube-ca`)**:
  - Pre-baked 9-level isometric cube sprite cache with per-row span blitting, fixed-point scanline quad rasterizer,
    zero-modulo interior cellular-automaton loops, and zero-sort exact painter's order for 3D volumes.
  - Cosmos renderer: cached FBM height/cloud noise maps per seed, precomputed cosmic-web distances, 16-byte cached
    sphere lookup table for rotating planet rendering (zero per-frame trig during dwell), scanline-sequential 16.16
    fixed-point nebula/gas upsampling with a 256-entry LUT, branchless SWAR saturating RGB compositing, direct-to-frame
    additive phase rendering, cached sysfs sensor paths, and row-buffered PPM previews.
- **Compositor (`whitecube-compositor`, `native-preferences.h`)**:
  - O(1) interactive move/resize fast path (`wc_drag_apply`), deduplicated `whitecube-fullscreen` hint writes,
    eliminated double `wc_retile` passes, cached XCursor state, cached background grid scene nodes, cached
    `PangoFontDescription` and single-pass tab overflow panel rendering.
  - Event-driven `inotify` watching of config, dconf, and accessibility state directories with dynamic idle/lock timer
    scheduling, `stat()`-cached `dconf/user` change checks in `native-preferences.h`, and direct `SIGUSR1` delivery to
    `cube-status` for instant Super / Alt+Space app-menu toggling without spawning `pkill`.
  - Automatic Pixman software renderer fallback when hardware GPU rendering is unavailable.
- **Top bar & app menu (`cube-status`)**:
  - Persistent double-buffered reusable SHM buffer slots and cached Cairo surfaces per panel, `XRGB8888` opaque buffers
    with explicit Wayland opaque regions, and cached cursor surface commits.
  - Eliminated unconditional Quick Settings repaints on every event loop turn, cached desktop application catalog and
    decoded PNG icons across menu opens, pre-folded Unicode search index, `PangoFontDescription`/`PangoLayout` reuse,
    inline hex color parsing, and `stat()`-cached config, network status, and battery sysfs reads.
- **Settings (`cube-settings`)**:
  - Eliminated unconditional 2-second redraws when config and accessibility files are unchanged, reused a single
    `PangoLayout` per frame, skipped off-screen glyph/rect rasterization while preserving exact layout and hitboxes,
    sorted preference keys once, and switched to opaque `XRGB8888` buffers.
- **Session bus & portal (`whitecube-bus`, `whitecube-portal`)**:
  - `whitecube-bus`: zero-allocation direct `sendto`/`sendmsg` fast path when queues are empty, tracked `EPOLLOUT`
    arming to skip redundant `epoll_ctl` syscalls, reusable wire rebuild scratch buffers, O(1) fixed-size primitive
    array validation (`ay`, `au`, `ad`, etc.), monitor-count fast path, batched inbound compaction, fast `:1.<id>`
    numeric resolution, and a `buf_pad()` null-pointer UBSan fix.
  - `whitecube-portal`: O(1) fixed-size primitive array skipping and bitmask alignment in wire parsing, batched inbound
    compaction, and `stat()`-cached config and accessibility reads.
- **Audio & session startup (`cube-audio`, `whitecube-session`)**:
  - Stack-allocated ALSA control ioctl structs, single-open mixer reuse in `cube-audio status`, zero-conversion
    pass-through playback for native 16-bit stereo WAV, faster bus readiness polling, and non-blocking PipeWire startup
    so `whitecube-portal`, `cube-ca`, and `cube-status` launch immediately.
- **Portable compiler & linker optimization (`meson.build`, `BUILD.sh`)**:
  - Enabled portable amd64 `-O3`, `-fno-plt`, `-ffunction-sections`, `-fdata-sections`, `-Wl,--gc-sections`, and LTO on
    release builds while preserving full PIE, full RELRO (`-Wl,-z,relro,-z,now`), non-executable stack,
    `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=3`, and the X-free core binary policy.

## Benchmarks (Debian 13 amd64, 1440x900)

| Benchmark | Before (0.15.0) | After (0.16.0) | Speedup |
|---|---:|---:|---:|
| `cube-ca --self-test` | 1158.7 ms | 83.6 ms | **13.9x** |
| `cube-ca --preview` (2D 1440x900) | 282.6 ms | 82.1 ms | **3.4x** |
| `cube-ca --preview-3d` (3D 1440x900) | 1059.9 ms | 84.1 ms | **12.6x** |
| `cube-ca` Cosmos zoom 1.00 (geometry) | 21.8 ms/frame | 5.55 ms/frame | **3.9x** |
| `cube-ca` Cosmos zoom 3.00 (planet) | 79.2 ms/frame | 12.96 ms/frame | **6.1x** |
| `cube-ca` Cosmos zoom 4.00 (stars) | 147.2 ms/frame | 19.09 ms/frame | **7.7x** |
| `cube-ca` Cosmos zoom 5.00 (galaxy) | 27.1 ms/frame | 3.88 ms/frame | **7.0x** |
| `cube-ca` Cosmos zoom 6.00 (universe) | 149.8 ms/frame | 26.07 ms/frame | **5.7x** |
| `cube-ca` Cosmos zoom 3.50 (planet+stars crossfade) | 212.8 ms/frame | 34.33 ms/frame | **6.2x** |
| `whitecube-bus` small messages (5000 pipelined) | 188.7 ms (26,497 msg/s) | 52.2 ms (95,769 msg/s) | **3.6x** |
| `whitecube-bus` 64 KiB `ay` payload (200 msgs) | 720.5 ms (278 msg/s) | 36.3 ms (5,511 msg/s) | **19.8x** |
| `cube-status --render` (8 PNGs) | 3037.5 ms | 743.6 ms | **4.1x** |
| `cube-settings --render` (4 pages) | 1502.8 ms | 435.3 ms | **3.5x** |

## Additional Improvements

- **Session bus settings & hardening**: new Bus page in `cube-settings`, `/etc/whitecube/bus.conf` conffile and
  launcher, `BecomeMonitor` disabled unless `--allow-monitor` is explicitly passed, tightened seccomp syscall filter
  blocking executable `mmap`, stricter SASL/wire validation, and clean broker teardown.
- **Networking (`cube-net`)**: supports `.zst`-compressed wireless firmware files during firmware audits.
- **Build tooling**: added top-level `build-all.sh` helper and environment-stamp tracking for native app builds.
