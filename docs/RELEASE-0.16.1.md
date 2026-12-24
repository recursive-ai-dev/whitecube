# Whitecube 0.16.1

Release date: 2026-12-24

## Summary

Whitecube 0.16.1 delivers a deep second optimization pass across the native Wayland desktop stack, system helper, audio
CLI, and workspace web frontend, verified under both release (`-O3` + LTO, X-free) and sanitizer (`ASan` + `UBSan`)
builds with zero regressions.

## Desktop Performance Optimizations

- **Living wallpaper & Cosmos (`cube-ca`, `cube-cosmos.h`)**:
  - Vectorized `blend_fade()`, `cosmos_layer_to_frame_span()`, and the `cos_gas_draw()` 12 px scanline upsampler with
    baseline amd64 SSE2 (`_mm_adds_epu8` + 4-pixel zero-skipping) while keeping portable scalar C fallbacks intact.
  - Added trig (`cos_sin_tab[4096]`) and radial glow (`cos_glow_lut[1025]`) lookup tables plus fast `asinf`/`atan2f`
    approximations, eliminating per-pixel `sqrtf()`/`sinf()`/`atan2f()`/`asinf()` in `cos_glow()`, `cos_land()`,
    `cos_planet_prepare()`, and `cos_galaxy()`.
  - Pre-quantized planet elevation/cloud maps (`hmap_u16`, `cmap_u8`) in `cos_build_maps()` so `cos_planet()` runs pure
    integer inner loops, and restricted planet layer clearing/compositing in `render_cosmos()` to its exact screen
    bounding box.
  - Precomputed `cos_gas_draw()` FBM X/Y lattice hashes per column/row instead of per grid cell, pre-baked
    `cos_galaxy()` colors and bulge basis (`1` `sincosf` per frame for all 1,300 bulge stars), removed per-cell divisions
    in `render_frame()`, hoisted row calculations in `make_stars()`, and lowered the paused idle timer from 2 fps to 1 fps.
- **Compositor (`whitecube-compositor`)**:
  - Added an O(1) fast path in `wc_focus()` when clicking inside an already-focused, activated, topmost window, skipping
    redundant `wc_retile()` and `wlr_seat_keyboard_notify_enter()` calls.
  - Debounced layout persistence (`layout_save_timer`, 300 ms, flushed synchronously on shutdown and `wc_reload_config()`)
    via `wc_schedule_save_layout()` instead of writing inside `wc_retile()`.
  - Fixed the `wc_more_label()` cache key (removing unused `title` invalidation on every title/focus change) and switched
    it to opaque `CAIRO_FORMAT_RGB24` / `DRM_FORMAT_XRGB8888`.
  - Made `wc_reload_config()` diff XKB, key-repeat, and pointer settings before recompiling keymaps (sharing one
    `xkb_keymap` across keyboards when changed) or re-applying libinput pointer settings.
- **Top bar, app menu & overlays (`cube-status`)**:
  - Implemented per-slot backdrop caching and partial Wayland buffer damage (`overlay_prepare()` + `draw_chat_btn()`) so
    hover, typing, and slider drags on full-screen overlay surfaces (`menu`, `qs`, `chat`, `pwr`) only repaint and damage
    the union of previous and current panel bounds (5×–36× fewer pixels touched and uploaded).
  - Added pre-scaled icon surface caching (`scaled_img`) on `struct app` for both PNG icons and rendered `cube_icon()`
    fallbacks.
  - Accelerated `load_apps()`, `load_entry()`, and `filter_apps()` with an open-addressed `seen_id()` hash table, cached
    split `PATH` in `in_path()`, and ASCII fast paths in `fold_into()`.
  - Throttled live `battery()` sysfs reads to at most once every 10 s.
- **Settings & system helper (`cube-settings`, `cube-settings-helper`)**:
  - Reused persistent `cairo_surface_t` per SHM buffer slot, cached `settings_palette()` keyed on `(bg, tabbar, acc.strong)`,
    added a 128-entry `text_w()` width cache, eliminated duplicate Pango layout passes in `stepper()`, and skipped
    Cairo/Pango drawing for off-screen fixed-height widgets (`list_row`, `button_ex`, `toggle`, `slider`, `stepper`).
  - Cached sorted GSettings schema metadata in `page_advanced()` and avoided unnecessary `g_settings_get_user_value()`
    calls when `modified_only` is off.
  - Skipped the redundant second `draw()` pass in `render_png()` when pass 1 spawns no jobs and sets no dirty flag, and
    added `SIGCHLD` to `signalfd` in `main()` to eliminate the 10 ms child-reap poll loop.
  - Batched `services()` in `cube-settings-helper` from up to 48 sequential `systemctl` invocations into 2 (`is-enabled`
    + `is-active`, with safe per-unit fallback), and replaced `ZONEINFO.rglob("*")` in `timezones()` with a pruned
    `os.scandir` walk skipping `posix/`, `right/`, `Etc/`, and `SystemV/`.
- **Session bus & portal (`whitecube-bus`, `whitecube-portal`)**:
  - `whitecube-bus`: added O(1) open-addressed backward-shift hash tables for unique connection IDs (`conn_ht[512]`) and
    well-known names (`name_ht[2048]`), direct header-only re-marshalling (`wire_rebuild_header()`), coalesced `sendto()`
    for small bodies (`<= 1024` B) with zero-copy 2-`iovec` `sendmsg()` for large payloads (`> 1024` B), scratch buffer
    reuse in `drv_reply()`/`drv_error()`/`drv_signal()`, pre-parsed `Match.type_code`, an 8-byte SWAR ASCII fast path in
    `wc_valid_utf8()`, a 256-byte lookup table for signature parsing, deduplicated path/signature validation in
    `wire_parse()`, and zero-idle-wakeup `epoll_pwait(..., -1, &empty)` with blocked `SIGTERM`/`SIGINT`/`SIGHUP`.
  - `whitecube-portal`: made `wc_bus_next()` zero-copy into `b->in`, removed the 16 KiB stack `recv()` bounce buffer in
    `wc_bus_recv()`, reused `b->hdr_w` + single-reservation `out_append2()` (preserving `run_loop()` reply batching), and
    eliminated duplicate `stat()` syscalls in `settings.c`.
- **Audio & workspace web frontend (`cube-audio`, `workspace/web/ca.js`, `workspace/web/wallpaper.js`)**:
  - `cube-audio`: reused the already-opened `struct mixer` from `default_target_open()` in `status`/`volume`/`mute`, wrote
    resampled audio directly into `out + filled * 2` in `cmd_play()`, and added a direct mono `S16_LE` same-rate path.
  - `workspace/web`: double-buffered `Automaton` grids with bitmask rules and modulo-free interior neighbor loops in
    `ca.js`; cached the radial background gradient, batched grid lines, removed per-cube temporary arrays, and replaced
    `points[]` allocation + sorting with exact zero-allocation painter's order in `wallpaper.js`.

## Benchmarks (Interleaved A/B vs. 0.16.0 Baseline, Debian 13 amd64)

Measured interleaved against unmodified 0.16.0 binaries on the same host (Intel Core i7-12650H, pinned `taskset -c 0`):

| Benchmark | Before (0.16.0) | After (0.16.1) | Speedup |
|---|---:|---:|---:|
| `cube-ca` Cosmos total (13 zooms `0.00–6.00`, 1440×900, 20-frame avg) | 101.9 ms | 39.1 ms | **2.61x** |
| `cube-ca` Cosmos zoom `1.50` / `3.50` / `5.50` (crossfade blends) | 17.2 / 11.7 / 25.4 ms/f | 3.9 / 3.2 / 5.8 ms/f | **4.41x / 3.66x / 4.38x** |
| `cube-ca --preview` (2D 1440×900) | 84.28 ms | 51.92 ms | **1.62x** |
| `cube-ca --preview-3d` (3D 1440×900) | 8.27 ms | 7.17 ms | **1.15x** |
| `cube-ca --self-test` | 66.30 ms | 56.78 ms | **1.17x** |
| `cube-settings --render` (`privacy` / `advanced` / `keyboard`, median) | 463.4 / 303.1 / 389.3 ms | 236.8 / 133.2 / 301.2 ms | **1.96x / 2.28x / 1.29x** |
| `cube-settings-helper services` (`systemctl` batch vs. per-unit) | 565.50 ms | 67.86 ms | **8.33x** |
| `cube-settings-helper timezones` (unpinned median / pinned min) | 217.72 / 122.52 ms | 115.16 / 101.90 ms | **1.89x / 1.20x** |
| `whitecube-bus` small unicast (10,000 msgs) | 59.07 ms (169k/s) | 33.80 ms (296k/s) | **1.75x** |
| `whitecube-bus` 64 KiB `ay` (400 msgs) | 78.43 ms (5,100/s) | 48.52 ms (8,245/s) | **1.62x** |
| `whitecube-bus` well-known name lookup (100 names, 5,000 msgs) | 27.19 ms (184k/s) | 20.34 ms (246k/s) | **1.34x** |
| `whitecube-bus` broadcast (2,000 sigs × 10/40 subs) | 71.93 ms (27.8k/s) | 63.03 ms (31.7k/s) | **1.14x** |
| `whitecube-portal` `Settings.ReadOne` (2,000 RPCs) | 58.27 ms (34.3k/s) | 51.05 ms (39.2k/s) | **1.14x** |
| `whitecube-portal` `Settings.ReadAll` (2,000 RPCs) | 67.47 ms (29.6k/s) | 59.78 ms (33.5k/s) | **1.13x** |
| `workspace/web/ca.js` 2D 60×36 (2,000 steps) / 3D 16×16×12 (1,000 steps) | 2,300 / 4,745 ms | 442 / 1,223 ms | **5.21x / 3.88x** |
