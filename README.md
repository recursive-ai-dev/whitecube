![Whitecube desktop: the cellular automaton wallpaper](docs/images/whitecube-desktop.gif)

# Whitecube

A pure-Wayland floating stacking "cube" desktop: compositor, top bar, settings, living-cube wallpaper, a native Wi-Fi
controller, a workspace suite and a few small apps. No X server or D-Bus session required. Installed system-wide as a Debian package;
each account keeps only its own settings in `~/.config/whitecube` and the usual dotfiles.

## Origin

Whitecube came from a dream I had when I was younger about infinite white cubes floating in space.

The desktop background is a **cellular automaton** (`cube-ca`): white cubes evolve over a star field, and each
cube is a live cell in the running simulation.

## Privacy by design

Whitecube is for people with sensitive work. The design philosophy is that nothing outside the user can view
the screen, so `whitecube-bus` and `whitecube-portal` do not provide any way to do so.

- **Compositor:** it implements no screen-capture protocols (no screencopy, export-dmabuf or image-capture).
- **`whitecube-bus`:**
  - A name must be on an allowlist to be registered (`/etc/whitecube/bus-allow.conf` extends the built-in defaults).
  - Service activation is not performed (`StartServiceByName` returns `ServiceUnknown`).
- **`whitecube-portal`:** it implements only the Settings, FileChooser and OpenURI portals. ScreenCast,
  Screenshot, RemoteDesktop, InputCapture, Clipboard, Camera, Location and others answer `NotAllowed`.
- **Tests:** `src/bus/tests/verify.sh` and `src/portal/tests/run-tests.sh`.

Not covered: other processes running as the same user can still use Linux mechanisms such as `ptrace`.

## Included apps

Whitecube includes these apps:

- **Cube Browser:** web browser (`whitecube-browser`)
- **Cube Player:** native Wayland media player built on mpv
- **Cube Editor:** customizes Ubuntu and Debian live ISO images
- **Desktop Chat:** AI workspace for OpenAI-compatible APIs and local Whitecube training checkpoints
- **Cube Prompts:** GTK4 prompt library and model comparison workbench
- **Cube Train:** local small-language-model training pipeline
- **Cube Strap:** builds and boots Debian UEFI virtual machines (`whitecube-vm`)
- **Chrootables:** workspace desktop (`cube-chrootables`)
- **WC Suite:** the `wc-*` command suite (start with `wc-help`)
- **Cube Apps:** hash, lock, PDF, rename and theme utilities
- **Settings, top bar, terminal, Wi-Fi controller (`cube-net`) and `whitecube-doctor`**

See [Layout](#layout) for where each one lives.

## Layout

| Path | What |
|---|---|
| `src/` | C sources: compositor `whitecube.c`, bar `cube-status.c`, `cube-settings.c`, `cube-ca.c`, `tab-panel.h`; `src/protocols/`, `src/cube-audio/` |
| `bin/` | commands: session, terminal, web, doctor, scripts, lab, privacy, preferences ... |
| `libexec/` | root helper `cube-settings-helper` |
| `net/` | native Wi-Fi/DHCP controller `cube-net`, reversible `net-off`/`net-on`, units, tests |
| `data/` | config example, key list, schemas, wallpapers, `.desktop` entries, sudoers examples, skel dotfiles |
| `workspace/` | Python workspace suite (served by `whitecube-web`) |
| `apps/` | `desktop-chat`, `cube-apps`, `cube-editor`, `cube-train`, `chrootables`, `cube-prompts`, `cube-strap`, `wc-suite`, `cube-browser`, `cube-player` (packaged; the two meson apps build through `apps/build-native-apps.sh`); `command-center` (own product, not packaged) |
| `boot/` | GRUB / Plymouth / tty1 black cube theme |
| `packaging/` | `.deb` build: `install-tree.sh`, `build-deb.sh`, `check-tree.py`, `debian/` |
| `tools/` | `whitecube-migrate`, dev installers, hooks; `tools/os-build/` legacy ISO tooling (not packaged) |
| `tests/` | every C and Python test; `docs/` documentation |

## Build and test

For a complete Debian 13 build from another amd64 Linux host, run
`bash tools/build-debian.sh`. It prepares an isolated builder without installing
host packages; see [the Debian build guide](docs/BUILD-DEBIAN.md) for requirements,
caches and validation scope.

    ./BUILD.sh        # compiles everything and runs every test; must stay green

Optional pipeline checks use `TRAINING_PYTHON=/absolute/path/to/python ./BUILD.sh`.
`TRAINING_SMOKE=1` also runs the hardware training-worker smoke test; it requires a cool host.

`/tmp` may be mounted noexec: `export TMPDIR=$HOME/.cache/wc-tmp` first.

## Package

    bash packaging/build-deb.sh            # -> packaging/out/whitecube-desktop_<version>_amd64.deb
    sudo apt install ./packaging/out/whitecube-desktop_0.20.0_amd64.deb

Files land in `/usr/bin` (the compositor is `whitecube-compositor`, because the separate `whitecube` image
tool owns `/usr/bin/whitecube`), `/usr/libexec/whitecube`, `/usr/share/whitecube`, `/usr/lib/whitecube`
(bundled X-free wlroots, cairo and private display-info), `/etc/whitecube` (conffiles) and `/etc/skel`. The package starts no
service and edits no home directory. The sudoers rule is **not** installed; examples are in
`/usr/share/doc/whitecube-desktop/`.

The build verifies the final archive independently, checks every payload checksum,
tests a real `dpkg --unpack` in a disposable directory, and writes matching
`.deb.sha256` and `.deb.json` release files. The dependency list includes ABI
version requirements from the shipped binaries. The package targets amd64;
building in Debian 13 provides the supported release baseline.

Since version 0.8.1, Whitecube coexists with the standalone `chrootables` and `cube-browser`
packages. The bundled browser uses `whitecube-browser`; the bundled workspace
desktop is `cube-chrootables` and its CLI is `whitecube-chrootable-manager`. Their existing standalone commands and
launchers remain owned by their original packages. See [the packaging fix](docs/RELEASE-0.8.1.md).

## Improvements in 0.20.0

Whitecube Settings (`cube-settings` and `cube-settings-helper`) gets a major UX, low-level configuration, and root-access
upgrade: a grouped 3-section sidebar with keyword global search (`Ctrl+K` / `/`), a pinned Root unlock/lock session pill
backed by a persistent audited JSON-RPC root helper (`explicit_bzero` password wipe, 10-minute idle auto-lock, automatic
fallback when `sudoers` is absent, and a `visudo`-validated hardened `sudoers` installer), new **Kernel & Hardware**
(`sysctl`, CPU governor/EPP/turbo/SMT, kernel modules, swap/ZRAM, and validated GRUB editing with rollback) and **Limits &
Config** (`logind`, `journald`, PAM limits, `/etc/hosts`, and `/etc/whitecube/config`) pages, plus expanded Firewall,
Services (with `journalctl` logs), Session Bus, Advanced (JSON profile import/export), and Users & Access pages.
See [the release notes](docs/RELEASE-0.20.0.md).

## Improvements in 0.19.1

Cube Editor 0.7.1 puts customizations everywhere on layered Ubuntu ISOs. It now selects the layer the live session
really starts from, and Ubuntu's installer installs the original system plus your changes, whichever option is chosen.
See [the release notes](docs/RELEASE-0.19.1.md).

## Improvements in 0.19.0

Alt codes work in every window, as they do on the Linux console: hold Alt, type a character's decimal Unicode number on
the keypad and release Alt (Alt+64 types `@`, Alt+233 types `é`). A failed `whitecube-bus` restart no longer discards the
bus settings just saved, every native program reports the real package version, and the build now fails when a browser or
player test fails. See [the release notes](docs/RELEASE-0.19.0.md).

## Improvements in 0.18.0

Games and 3D applications can now capture the mouse: `whitecube-compositor` implements relative pointer motion and
pointer lock/confinement, released whenever the window loses focus. It also shuts down cleanly on `SIGTERM`, `SIGINT`
and `SIGHUP`, where it previously could be killed outright or abort during teardown, leaving startup programs running.
See [the release notes](docs/RELEASE-0.18.0.md).

## Improvements in 0.17.1

Targeted bug, security, and correctness sweep across the desktop stack and bundled apps: `whitecube-compositor` now
clears Wayland primary selection on screen lock and `privacy_clipboard=false` and frees layout persistence slots on
window unmap/destroy; `whitecube-bus` prevents partial-write framing corruption, accepts unquoted D-Bus match rules,
and drops `SYS_socket` from seccomp; `whitecube-portal` adds live `inotify` `SettingChanged` updates, `ReadAll` glob
matching, `OpenURI` `handle_token` support, and detached browser launches; `cube-settings` fixes display `(x, y)`
editing, modal sizing, and `bus-set` service restart without `sudo` stripping `XDG_RUNTIME_DIR` plus unified raw
backlight ranking and USB-C charger detection; `cube-browser` fixes Find-in-page match counting, scrolled
`position: fixed` hit-testing, redirect `Referer` aliasing, and `about:config` keyboard scrolling; `cube-train` fixes
the Stop `SIGKILL` grace race and enables out-of-process CPU thermal supervision; `desktop-chat` and `cube-chat`
upgrade `write_file` diffs to unified hunks, fix transcript recovery and `cli.js` runtime reporting, and harden
`tg-serve.log` and timed-out command cleanup; `wc-suite`, `cube-apps`, `cube-lab`, and `workspace/health.py` fix
`wc-logout`, `wc-suspend`, `wc-display --settings`, manifest verification, FAT32/exFAT output writes, single-machine
lab gating, and `whitecube-compositor` health detection. See [the release notes](docs/RELEASE-0.17.1.md).

## Improvements in 0.17.0

Long-session efficiency and settings polish follow-up: `cube-settings` now shows hover tooltips on buttons, toggles,
sliders and steppers, and its helper-job wakeups are event-driven instead of polled; failed helper loads are stamped so
a persistently failing helper is no longer re-forked every 2 s indefinitely, and a failed `signalfd` after blocking
termination signals is fatal at startup instead of leaving the process killable only via SIGKILL. The shared GSettings
preference drain in `native-preferences.h` is bounded so a self-rescheduling GLib source cannot stall the compositor,
bar or settings event loops, and `cube-audio` bounds its ESTRPIPE resume wait to ~2 s instead of spinning at 100
wakeups/s for an entire playback. See [the release notes](docs/RELEASE-0.17.0.md).

## Improvements in 0.16.1

Deep follow-up performance optimization pass across the native desktop stack and workspace web frontend: `cube-ca`
(baseline amd64 SSE2 compositing/gas upsampling, trig/glow LUTs, integer planet inner loops, bounding-box compositing —
2.61× faster across all 13 Cosmos zoom levels and up to 4.41× faster during crossfades), `whitecube-compositor`
(O(1) focused-window click fast path, debounced layout persistence, fixed tab-overflow label cache, diffed XKB/pointer
reloads), `cube-status` (per-slot overlay backdrop caching with partial Wayland damage, pre-scaled icon caches, hash-table
desktop catalog deduplication, throttled battery sysfs reads), `cube-settings` & `cube-settings-helper` (persistent SHM
Cairo surfaces, width/palette/GSettings caches, off-screen widget culling, event-driven `SIGCHLD` reaping, batched
`systemctl` service queries — 8.33× faster — and pruned `os.scandir` timezone walks), `whitecube-bus` & `whitecube-portal`
(O(1) connection/name hash tables, header-only re-marshalling with zero-copy `sendmsg` for large payloads, SWAR UTF-8
validation, zero-idle-wakeup `epoll_pwait`, zero-copy portal receive — 1.13×–1.75× higher throughput), `cube-audio`
(reused mixer handle and direct resampling), and `workspace/web/{ca,wallpaper}.js` (3.88×–5.21× faster cellular
automata and zero-allocation 3D painter's order). See [the release notes](docs/RELEASE-0.16.1.md).

## Improvements in 0.16.0

Dramatic core desktop optimization across the entire Wayland stack: `cube-ca` (sprite-cached cubes, zero-sort 3D
volumes, cached planet/noise/LUT Cosmos renderer — 3.4x–13.9x faster), `whitecube-compositor` (O(1) drag fast path,
event-driven `inotify` config/dconf reload, instant direct-signal app-menu toggle, and Pixman software fallback),
`cube-status` (persistent reusable opaque SHM buffers, cached app catalog/icons, pre-folded search — 4.1x faster
renders), `cube-settings` (zero idle redraws, layout reuse, opaque buffers, plus a new Session Bus configuration page),
`whitecube-bus` (zero-alloc direct send fast path, O(1) primitive array validation, tightened seccomp — 3.6x–19.8x
higher throughput), `whitecube-portal`, `cube-audio`, `whitecube-session`, and portable `-O3` + LTO + `-fno-plt` build
flags. See [the release notes](docs/RELEASE-0.16.0.md).

## Improvements in 0.15.0

Cube Browser gains preferences and a config UI, expanded engine/layout/JavaScript and web-API support, and a hardened
test suite; Cube Player now links against the full libmpv runtime dependency set (mujs, libsixel, libXpresent, Lua 5.2)
and uses `RPATH` so they resolve transitively; Cube Editor, Chrootables and Cube Train receive fixes. Browser memfd-seal
tests no longer break on kernels that add `F_SEAL_EXEC`. See [the release notes](docs/RELEASE-0.15.0.md).

## Improvements in 0.14.3

Reverted the `0.14.0`–`0.14.2` `whitecube-bus` and D-Bus/portal allowlist, `BecomeMonitor`, and service-activation
changes back to the `0.13.0` behavior, while keeping the `whitecube-session` stale bus socket recovery fix (so a
crashed bus socket does not leave clients with "connection refused") and the updated documentation. See
[the release notes](docs/RELEASE-0.14.3.md).

## Improvements in 0.14.0

`whitecube-session` now ignores a stale bus socket left by a crashed bus and starts a fresh one, instead of
leaving every client with "connection refused". The README gains the project's origin, the privacy design, the
app list and a demo GIF. (The `whitecube-bus` and portal allowlist changes from `0.14.0`–`0.14.2` were reverted
in `0.14.3`.) See [the release notes](docs/RELEASE-0.14.0.md).

## Improvements in 0.13.0

`cube-net` now supports automatic Wi-Fi hardware detection across general PCIe/USB/SDIO wireless adapters (with optional pinning by `interface`, `usb_id`, `mac`, `driver`, or `bus`) plus same-SSID roaming. The compositor, bar, audio daemon, workspace, apps, `whitecube-doctor`, and packaging/migration tooling add headless `--cli`/`--json`/`--version` support, non-blocking regular-file hardening, stage conffile verification, and ELF RPATH hygiene checks. See
[the release notes](docs/RELEASE-0.13.0.md).

## Improvements in 0.12.0

Cube Strap builds and boots Debian UEFI virtual machines natively using
`qemu-system-x86_64` and `ovmf` without requiring an external `whitecube` tool,
and ships `/usr/bin/whitecube-vm` for command-line VM management. Cube Editor
adds `0.6.0` workflow refinements, optional built-in GTK4/VTE authentication
terminal support, and unsaved-project review guards. See
[the release notes](docs/RELEASE-0.12.0.md).

## Improvements in 0.10.2

Files and other content can be dragged between windows, such as from PCManFM-Qt onto an
upload area in Firefox. Locking the screen cancels a drag in progress. See
[the release notes](docs/RELEASE-0.10.2.md).

## Improvements in 0.10.1

`sudo cube-net takeover` makes the native controller the only network stack: it imports
saved networks, masks NetworkManager, wpa_supplicant and systemd-resolved, links
`/etc/resolv.conf`, starts `whitecube-network.service`, and rolls back unless it gets
online. The dongle is now recognized while its MAC is randomized, and the service starts
without the optional `device.json`. See [the release notes](docs/RELEASE-0.10.1.md).

## Improvements in 0.10.0

Ordinary windows float and stack together. New windows cascade, click raises the
selected family, and client move/resize requests work with validated pointer
grabs. Alt+left-drag moves windows and Alt+right-drag resizes them. Fullscreen,
maximized restoration, workspaces and locking retain their existing controls.
See [floating-window controls](docs/FLOATING-WINDOWS.md).

The bundled Cube Browser 0.11.0 adds scroll-triggered lazy images, static WebP,
computed styles, abortable fetches, safer DOM operations and improved runtime
compatibility. See [the browser release notes](apps/cube-browser/RELEASE.md).

## Improvements in 0.9.6

Cube Browser now opens PNG, JPEG and static SVG image URLs and local image files,
and displays bounded inline data images. Its native settings have General,
Content, Privacy, Downloads and Advanced sections, including editable home/search
URLs, 50–300% zoom, image and script controls, cookies/storage/cache/history
preferences, custom download folders and HTTPS-only mode. Open Menu, press
Ctrl+comma, or enter `cube:settings`. See [the release notes](docs/RELEASE-0.9.6.md).

## Improvements in 0.9.5

Version 0.9.5 reduces heat from an idle desktop: an NVIDIA GPU with no display stays closed
so it can power down (`gpu_power_save=0` opens every GPU), the field slows in steps from 65 C,
and it freezes after 2 idle minutes. See [the release notes](docs/RELEASE-0.9.5.md).

## Improvements in 0.9.4

Version 0.9.4 hardens output hotplug safety, Wayland event-loop responsiveness,
audio validation, and configuration parsing across 12 reliability and safety
improvements:
- **Compositor output hotplug and scene-graph lifecycle (`whitecube-compositor`)**:
  `output_destroy` now cleans up `o->bg_tree` and `o->tab_tree` scene trees, drops
  and migrates toplevel tab scene nodes (`t->tab_border`, `t->tab_cube`, `t->tab_label`)
  when outputs disconnect or change, and resolves `layer_surface->output` safely
  in `layer_commit`.
- **Race-free Wayland supervisor loop and non-blocking helper reaping**:
  `cube-ca`'s multi-output supervisor now uses `wl_display_prepare_read` /
  `wl_display_read_events` / `wl_display_cancel_read` so queued Wayland events
  never stall behind timer wakeups, and `cube-settings` replaces the synchronous
  `usleep(200)` spin in `job_read` with a short event-loop poll timeout while
  EOF-drained jobs await `waitpid(WNOHANG)` reaping.
- **Allocation safety, ALSA TLV 64-bit bounds, and strict config validation**:
  `cube-settings` and `cube-status` guard against `strdup`/`realloc`/`calloc`
  and `wl_shm_pool_create_buffer` failures; `cube-audio` validates ALSA TLV dB
  ranges in 64-bit integer arithmetic (`db_scale_range`) and rejects duplicate
  `fmt ` or zero-frame WAV files; `cube-player` persists transport-bar speed
  changes and guards against empty-host stream URLs; and `whitecube-compositor`,
  `cube-status`, `cube-preferences`, and `whitecube-session` enforce consistent
  key/value trimming, overlong-line draining, `tab_h` clamping (`[20, 80]`), and
  strict 6-digit hex color parsing.
See [the release notes](docs/RELEASE-0.9.4.md).

## Improvements in 0.9.3

Version 0.9.3 hardens the native compositor, settings UI, status bar, wallpaper
supervisor, audio layer, and desktop utilities across 16 reliability and safety
improvements: non-blocking helper reaping and output bounds in `cube-settings`,
effective logical resolution on initial window commits for scaled/rotated HiDPI
outputs, bounded resampler frames and 64-bit WAV chunk validation in `cube-audio`,
wallpaper child cleanup on monitor unplug in `cube-ca`, strict token/line bounds
in `desktop-state.h`, and hardened Desktop Entry / CLI / sysfs parsing across
`cube-status`, `whitecube-doctor`, `whitecube-terminal`, and `cube-settings-helper`.
See [the release notes](docs/RELEASE-0.9.3.md).

## Improvements in 0.9.2

The compositor now retries failed display updates automatically. Previously,
a rejected page flip could leave Firefox or another app waiting for its next
frame until switching windows caused a redraw, making typing appear frozen.
Retries back off during repeated failures, stop after recovery, and are removed
when a monitor disconnects. Screen locking still waits for a successfully
presented lock frame. See [the release notes](docs/RELEASE-0.9.2.md).

## Improvements in 0.9.1

Suspend from Settings or the panel first waits for the screen locker to confirm
that the compositor has locked the session. Failed application launches and
quick-setting operations now report their errors on screen. Helper processes
have bounded lifetimes, and rapid volume/brightness changes keep the latest
requested value. Native Settings and launcher text fields support Compose and
dead keys; the launcher also supports held-key repeat.

System hostname, timezone and console-keyboard changes stage complete files,
preserve permissions, and roll back partial writes or failed apply commands.
These updates serialize Whitecube writers and retain unrelated concurrent edits.
Each file replacement is atomic; multiple files are not one filesystem transaction.

Chat searches conversation history in a worker, caches its index, debounces
typing and pages the sidebar. Trainer refreshes run/job metadata in the background
without overlapping scans. The packaged Trainer includes a private Parquet reader,
so dataset inspection and preparation also work when the selected training Python
does not have PyArrow. The Whitecube launcher shows one Trainer entry when both
the bundled and standalone packages are installed. Editor offers Save, Discard edits and Keep editing
when leaving a modified project, including invalid or unwritable drafts.

The native build definitions are shared through Meson, dependency caches follow
their recipes and lockfiles, and packages record source/build provenance.
The [release guide](docs/RELEASE-0.9.1.md) describes the changes and verification;
the [maintenance guide](docs/MAINTENANCE.md) documents the release checks.

Download the Debian amd64 binary package and its checksum from
[GitHub Releases](https://github.com/recursive-ai-dev/whitecube/releases).
Verify the downloaded artifact before installing:

```sh
sha256sum --check whitecube-desktop_0.20.0_amd64.deb.sha256
sudo apt install ./whitecube-desktop_0.20.0_amd64.deb
```

Log out and back in after upgrading to load the new native desktop programs.
Multiple-monitor window placement, panels and mixed-scale rendering remain a
separate follow-up; hardware suspend/resume still needs verification on the target machine.

## Desktop and package improvements in 0.8.0

The session launcher now checks runtime ownership and permissions, prevents
duplicate launches, forwards termination signals, and protects private session
logs. `whitecube-session --check` reports startup prerequisites;
`whitecube-session --safe-mode` starts only the compositor for recovery. See
[session recovery](docs/SESSION-RECOVERY.md).

`whitecube-doctor` now inspects installed package binaries and Chat's runtime,
detects missing libraries, and checks the active Wayland socket. Select individual
checks with `--check`; use `--strict` to make warnings fail scripted checks.
See [diagnostics](docs/DIAGNOSTICS.md).

Desktop settings can be exported, checked and imported as typed JSON profiles:

```sh
cube-preferences export ~/whitecube-settings.json
cube-preferences check ~/whitecube-settings.json
cube-preferences import ~/whitecube-settings.json
```

Imports validate all values before committing a single changeset and retain
settings absent from the profile. See [settings profiles](docs/SETTINGS-PROFILES.md).

Cube Player now expands PLS playlists in numeric track order, handles M3U files
with a UTF-8 BOM and relative paths, preserves HLS streaming manifests, and bounds
recursive playlist imports. VLC-style XSPF playlists support relative and alternative
media locations. Debian upgrades also preserve the shipped skeleton
configuration files as conffiles.

The eight native executables use PIE, stack protection, fortified functions and
full RELRO. Final archive verification checks their actual amd64 headers and
hardening. An [installed runtime smoke test](docs/INSTALLED-SMOKE.md) exercises
the package's desktop, settings, browser, player and Chat in a disposable root.

## Network switch

`sudo net-off` blocks IPv4/IPv6 on every interface while retaining localhost for local apps.
`sudo net-on` removes that block and clears its saved boot setting. Both commands preserve the existing
firewall, native Wi-Fi controller and credentials. Preview with `net-off --dry-run`; inspect actual
kernel state with `sudo net-off --status`. Use `sudo net-off --persist` to restore the block at boot,
or `--no-loopback` to also block localhost. Installation leaves the current connection running.
Defaults in `/etc/whitecube/net-switch.conf` describe this machine's `cube-net`/`wlan0` setup.
See [net/NET-SWITCH.txt](net/NET-SWITCH.txt) for recovery, scope and persistence details.

## Moving a machine from the old per-user install

    sudo whitecube-migrate                 # dry run: lists every step
    sudo whitecube-migrate --apply         # [--user NAME] [--restart-network]
    sudo whitecube-migrate --rollback /var/backups/whitecube-migrate/<stamp>

It backs up everything it moves, keeps unrelated files, and rollback restores the exact tree. Then log out and
back in. `whitecube-doctor` warns while older copies still shadow the package.

## Desktop and app improvements in 0.7.0

The [168-item change list](docs/IMPROVEMENTS-0.7.0.txt) covers the native launcher,
shared file-app accessibility, cancellable hashing and checksum export, safer rename
transactions and undo, PDF rotation and atomic output, Chat search and draft recovery,
workspace navigation, preference validation, and Debian packaging.

Cube file apps support Ctrl+O (open), Ctrl+Enter (run), Ctrl+W (close), and Ctrl+Q (quit).
Chat supports Ctrl+F (find), Ctrl+L (composer), Ctrl+Shift+C (copy conversation), and
Alt+Up (recall the last prompt into an empty draft). Its Find controls search the current
conversation. Saved checksum manifests use absolute paths and can be checked with
the corresponding checksum command, for example `sha256sum --check sha256sums.txt`.

The build retains earlier `.deb` files. Install the specific version printed by the
build command. Log out and back in to load the compositor and panel changes.

New session entry: choose **Whitecube** in a login manager, or `exec whitecube-session` from tty1.

`cube-editor` opens the native Linux ISO studio: persistent projects, layered live filesystem extraction,
package recipes, file overlays, Whitecube desktop injection, boot-preserving export, checksums and QEMU
testing. See [the editor guide](apps/cube-editor/README.md). The original extracted Cubic AppImage is
retained locally under `apps/cube-editor/upstream/` and excluded from the Debian package.

The panel groups floating windows under one **N windows** button (Alt+G opens its list), and **Chat** sits beside networking.
New windows open visibly on the active workspace, keeping their saved size and position.
Previously hidden windows and placements from other workspaces cannot hide a fresh launch.
Opening or selecting a window brings it and its dialogs to the front without changing window-list order.
Dialogs stay above fullscreen apps, and closing a window returns to the last-used app on the current workspace.
Desktop Chat includes a private Electron runtime, its sandbox helper and required library dependencies.
**Whitecube Trainer** (`cube-train`) is a native GTK4 app for local 1M, 2M, 5M and 10M models.
It selects datasets, saves named runs in `~/train-out`, monitors progress/loss/temperature,
supports Stop/Resume, previews checkpoints, and opens them directly in Chat.
Trainer 1.0 adds precision and validation controls, early stopping that remembers
patience on resume, reproducible checkpoint benchmarks with JSON/CSV reports,
and portable notebooks that select the configured training Python kernel.
Optional timed cooling breaks, lower training priority, and CPU/GPU temperature
limits help manage heat. Runs or individual checkpoints can be moved to Trash
after confirmation; restoring Latest restores the ability to resume.
The complete model pipeline lives in `apps/cube-train/pipeline` and ships with the deb.
`whitecube-train --5m` uses the same pipeline from the command line. Training uses the
configured PyTorch Python environment; system GTK remains independent of that environment.
See [the Trainer guide](apps/cube-train/README.md) for the workflow and CLI options.
The **Talk to** picker discovers `~/train-out/*/ckpt_*.pt`, including Best and Latest.
Choose a checkpoint to start a new chat; **Rename** saves its display name without changing training files.
Local inference starts automatically on CPU using Trainer's configured environment (or the
Python environment in `~/.local/bin/tg-serve`) and the bundled model pipeline.
Local checkpoints need no API key; API settings are preserved.
These byte models use a small context and continue prose. The picker shows the context size from training metadata.
**Refresh** finds new checkpoints. A checkpoint replaced by training is reloaded on the next message.
Advanced overrides: `WHITECUBE_TRAIN_OUT`, `WHITECUBE_TENSEGRITY_DIR`, and `WHITECUBE_MODEL_PYTHON`.
Local server diagnostics are in `~/.local/state/whitecube/local-model-server.log`.
For source builds, run `npm --prefix apps/desktop-chat ci` followed by
`node apps/desktop-chat/node_modules/electron/install.js` to download the pinned
runtime, then stage its `dist/` as `build/desktop-chat-runtime` or set `ELECTRON_DIST`;
set `NODE` to a Node executable when it is outside PATH. See `docs/PANEL-CHAT-IMPROVEMENTS.txt` for the
22 changes and validation. Log out and back in after installing to activate compositor changes.

`cube-chrootables` is the Qt workspace desktop, based on the standalone Chrootables app. It manages
Debian images with profiles, persistent or disposable sessions, snapshots, recovery points, clones,
exports and imports. The window runs as your normal user; unlocking opens a terminal for `sudo` to
start a separate administrator helper. Shells open in its embedded terminal or an external terminal. Use `cube-chrootables --demo`
for a read-only tour. The old GTK `chrootables` launcher is replaced by the namespaced command and menu entry.
The same engine is the `whitecube-chrootable-manager` command, with its own menu and JSON output. See
[the app notes](apps/chrootables/README.md).

`cube-prompts` is the prompt library: folders, tags, favorites and full-text search over a local SQLite
library, `{{variable}}` templates with a live filled-in preview, revisions, reusable templates, six export
formats, and a side-by-side run against up to three models (Pollinations free, Claude, OpenAI, Gemini,
OpenRouter, local Ollama). It is the GTK front end for the Prompt Manager Studio core. See
[the app notes](apps/cube-prompts/README.md).

The `wc-*` command suite (`apps/wc-suite`; start with `wc-help`) is installed as `wc-*` commands in `/usr/bin`,
with its module in `/usr/lib/wc-suite` and completions for bash, zsh and fish. `python3 apps/wc-suite/install.py`
still installs a per-user copy into `~/.local`, which takes precedence on PATH.

## License

Apache License 2.0; see [LICENSE](LICENSE). [NOTICE](NOTICE) lists the third-party files that keep their own
licenses (xterm.js, the photographic wallpapers) and the libraries the package bundles.
