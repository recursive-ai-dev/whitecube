# Cube Browser

Cube Browser **0.11.0** is a native Wayland interactive-web preview for Whitecube.
It has its own HTML/CSS engine, Pango/Cairo software rendering, mbedTLS and a
bounded QuickJS interpreter behind the replaceable `cube-js` interface. It uses
no Chromium, Firefox, WebKit, Electron, GTK, X11, XWayland or D-Bus.

This release builds on the [eight-phase sprint](SPRINT.md). It supports a documented
subset of the web; complex applications can still fail. The full design in
[spec.md](spec.md), including the complete M0 milestone, remains a longer-term target.
See [compatibility](COMPATIBILITY.md), [validation](VALIDATION.md) and
[release/rollback notes](RELEASE.md).

## Install a standalone Debian package

The built archive is `dist/cube-browser_0.11.0_amd64.deb`:

```sh
sudo apt install ./dist/cube-browser_0.11.0_amd64.deb
cube-browser --check
cube-browser
```

Launch **Cube Browser** from your desktop menu; its **New Private Window** action
starts an isolated window. Release binaries target Debian 13 amd64 and compatible newer systems. Its actual
shared-library version requirements are recorded in the package. A native Wayland
session and Linux Landlock ABI 3 or newer are required for windows; headless text
and PNG exports work without a compositor. The package includes its workers and
private X-free Cairo and does not need this checkout or Whitecube installed.
It registers HTTP/HTTPS/HTML handlers without changing your default browser.

Build and verify another package after bootstrapping the dependencies below:

```sh
python3 packaging/build-deb.py
python3 tests/test_package.py dist/cube-browser_0.11.0_amd64.deb
```

See [packaging details](packaging/README.md) for dependencies, repeatable builds,
installation paths and removal. Building and testing do not install system files.

## Build and run

```sh
# Verified private dependencies; no system package installation.
scripts/bootstrap-cairo.sh        # X-free Cairo and SQLite
scripts/bootstrap-mbedtls.sh      # mbedTLS 3.6.7 LTS
scripts/bootstrap-webp.sh         # pinned libwebp 1.6.0 static decoder
scripts/bootstrap-jpeg.sh         # pinned Debian x86-64 libjpeg-turbo package
scripts/bootstrap-quickjs.sh      # QuickJS 2026-06-04 core, without its OS library
./BUILD.sh                       # configure, compile and run the full test suite
./cube-browser.sh                # inside a native Wayland session
./cube-browser.sh https://example.com
./cube-browser.sh /absolute/path/to/page.html
./cube-browser.sh --private
```

Host tools: C11 compiler, make, Meson, Ninja, pkg-config, Python 3, curl, tar,
dpkg-deb, wayland-scanner, and development files for wayland-client/cursor,
wayland-protocols, xkbcommon, Pango, GLib, pixman, FreeType, Fontconfig, libpng,
Expat and zlib. Workers require Linux Landlock ABI 3 or later and seccomp filters;
they fail closed if restrictions cannot be installed. Native integration tests
use the adjacent Whitecube build described in `scripts/e2e.py`, or an extracted
Weston installation via `--weston-dir PATH`. Packaging also needs `dpkg-dev`
and `desktop-file-utils`.

Bootstraps write only to `.deps/`. Private Cairo is selected by the executables'
runtime search path. The build checks the complete dependency closure for missing
libraries and forbidden X/SDL dependencies. The JPEG bootstrap targets Debian
Linux x86-64; other architectures need matching local development files.

```sh
scripts/install-user.py           # installation plan
scripts/install-user.py --apply   # launcher, menu entry, Whitecube Alt+W
scripts/install-user.py --restore /absolute/path/to/manifest.json
scripts/install-user.py --restore /absolute/path/to/manifest.json --apply
```

Installation backs up replaced files under
`$XDG_STATE_HOME/cube-browser/install-backups/` (default `~/.local/state/`).
Rollback refuses files edited since installation. Neither command restarts the
desktop, changes MIME defaults, or replaces `whitecube-web`. Keep this project
in place: its launcher and private library paths point here. `meson install` is
also intended for this machine, rather than as a portable binary distribution.

## What works

- **In-window multi-tab browsing** (`Ctrl+T`/`Ctrl+W`/`Ctrl+Shift+T`/`Ctrl+Tab`/`Ctrl+1..9`),
  native Wayland windows, address/search bar with **live autocomplete** (bookmarks, history,
  built-in pages), optional **bookmarks bar** (`Ctrl+Shift+O`), **right-click context menu**,
  **pointer hover URL preview** with dynamic cursors, **View Page Source** (`Ctrl+U` / `view-source:`),
  **Reader Mode** (`Ctrl+Alt+R`), **Print to PDF** (`Ctrl+P` / `--pdf`), dark/light browser chrome,
  back/forward, reload/stop, keyboard navigation, scrolling, zoom, find next/previous with match counts,
  anchors, local history, and persistent bookmarks.
- **Full `about:config` preference editor** (also `cube:config` and CLI `--list-prefs` / `--get-pref` /
  `--set-pref` / `--reset-pref`): search, category filter, modified-only filter, inline typed editing,
  one-click reset, and **arbitrary custom user preferences** across 60+ live-wired `browser.*`,
  `network.*`, `javascript.*`, `content.*`, `layout.*`, `privacy.*`, `security.*`, and `devtools.*` keys.
- Bounded HTML recovery, selectors (`:nth-child(An+B)`, `:first-of-type`, `:last-of-type`, `:empty`),
  cascade, CSS variables, `hsl()`/`hsla()`, `calc()`/`min()`/`max()`/`clamp()`, `vw`/`vh`/`pt`/`ch`,
  `border-radius`, individual border sides, `opacity`, `visibility`, `z-index`, `position: fixed|sticky`,
  `text-transform`, `letter-spacing`, `<details>`/`<summary>`, `<ol>` numbering, responsive media
  (including `prefers-color-scheme: dark|light`), block/inline/flex (including reverse directions),
  mixed-track CSS Grid, tables, positioned blocks, and clipping.
- External CSS and **PNG, JPEG, GIF (static/first-frame), static WebP, and external/inline SVG** images
  loaded through isolated workers, plus `<img srcset>` fallback, direct image viewing, and bounded `data:` images.
- GET/POST forms, editable masked passwords, cookie sessions (with configurable third-party cookie policy),
  origin storage, conditional HTTP cache, private windows, and data clearing.
- Classic/deferred scripts, inline event handlers (`onclick`, etc.), DOM text/tree/attribute changes,
  events and cancelled defaults, bounded HTML fragment insertion, promises, timers, `fetch()` with
  `GET`/`POST`/`PUT`/`DELETE`/`PATCH`/`HEAD`, custom headers & bodies, `XMLHttpRequest`, `URL`,
  `URLSearchParams`, `Headers`, `FormData`, `TextEncoder`/`TextDecoder`, `atob`/`btoa`, `structuredClone`,
  `crypto.getRandomValues`/`randomUUID`, `MutationObserver`, `ResizeObserver`, `IntersectionObserver`,
  `DOMParser`, `document.cookie`, `history.pushState`/`replaceState`, and `localStorage`/`sessionStorage`.
- Categorized native settings (`Ctrl+,`), **interactive DevTools Console JS REPL & Network inspector** (`F12`),
  downloads with progress, history, optional auto-start, and cancellation (`Ctrl+S`/`Ctrl+J`).
- Whitecube scaling, strong contrast, and reduced-motion preferences; headless PNG, **PDF**, and text export
  using the same sandboxed browser workers.

HTTPS supports certificate-verified TLS 1.2/1.3 (configurable via `network.tls.min_version`); HTTP uses
HTTP/1.1 with **gzip/deflate decompression**, configurable redirects/timeouts, optional HTTP/HTTPS `CONNECT`
proxy (`network.proxy.http`), custom DNS server (`network.dns.nameserver`), DNS TCP retry, custom
`User-Agent`/`Accept-Language`/`Referer`/`DNT`/`Sec-GPC`. Credential-bearing URLs and HTTPS downgrades are
refused. The broker checks origins, cookie credentials, CORS, and CSP directives at each hop.

## Controls

| Keys | Action |
| --- | --- |
| Ctrl+L / Ctrl+K / F6 | Select address; enter a URL or search (with autocomplete) |
| Ctrl+T / Ctrl+W / Ctrl+Shift+T | New tab / close tab (or window) / reopen closed tab |
| Ctrl+Tab / Ctrl+Shift+Tab / Ctrl+1..9 | Switch between open tabs |
| Ctrl+N / Ctrl+Shift+P | New window / new private window |
| Alt+Left / Alt+Right / Alt+Home | Back / forward / home |
| Ctrl+R or F5 | Reload |
| Ctrl+H | Local history (private windows show only the private history notice) |
| Ctrl+D / Ctrl+Shift+B / Ctrl+Shift+O | Toggle bookmark / open bookmarks / toggle bookmarks bar |
| Ctrl+F / F3 / Shift+F3 | Find in page (next / previous with match count) |
| Ctrl+U / Ctrl+Alt+R / Ctrl+P | View page source / toggle Reader Mode / print to PDF |
| Ctrl+plus / Ctrl+minus / Ctrl+0 | Zoom in / out / reset |
| Ctrl+comma / `about:config` | Categorized settings / full `about:config` preference editor |
| F12 or Ctrl+Shift+J | DevTools JS Console REPL & Network inspector (`Tab` switches) |
| Ctrl+S / Ctrl+J | Download current HTTP(S) URL / show downloads & history |
| Tab / Shift+Tab | Next / previous link or control |
| Enter | Activate link/button or submit a text field |
| Ctrl+A / Ctrl+C / Ctrl+X / Ctrl+V | Select all / copy / cut / paste in a field |
| Up/Down, PageUp/PageDown, Space, Home/End | Scroll outside editable controls |
| Escape | Cancel active download, close panel or leave address/find mode |

Password fields refuse copy/cut and require POST submission. POST bodies never
appear in the address or history. Reload/back use GET without replaying a POST.
Fields survive relayout; ordinary navigation creates a fresh document.

Downloads save completed files with mode 0600 to the folder selected in settings,
an absolute `XDG_DOWNLOAD_DIR` environment setting, or `~/Downloads`. They never overwrite, execute or open a
file automatically. One transfer can run at a time, up to 64 MiB. Data clearing
retains downloaded files.

## Configuration and profiles

`$XDG_CONFIG_HOME/cube-browser/config` (default `~/.config/cube-browser/config`):

```ini
homepage=cube:home
search_engine=https://duckduckgo.com/html/?q=%s
zoom=1.0
javascript=true
images=true
cookies=true
site_storage=true
cache=true
save_history=true
clear_on_exit=false
https_only=false
download_directory=
```

Open `about:config` (or `cube:config`) in the address bar — or choose **Advanced preferences (about:config)**
in Settings > Advanced — to inspect, search, filter by category or modified state, toggle, edit, reset, or
create arbitrary custom preferences (`boolean`, `integer`, `float`, or `string`). All built-in preferences
take effect immediately and persist with owner-only `0600` permissions in `$XDG_CONFIG_HOME/cube-browser/config`
(preserving backward compatibility with legacy keys). You can also manage preferences from the CLI:

```sh
build/cube-browser --list-prefs
build/cube-browser --get-pref network.http.useragent
build/cube-browser --set-pref browser.ui.theme=dark
build/cube-browser --set-pref my.custom.key=value
build/cube-browser --reset-pref browser.ui.theme
```

Open Menu, press Ctrl+comma, enter `cube:settings`, or launch with `--settings`.
Left/Right selects General, Content, Privacy, Downloads or Advanced; Up/Down
selects a preference. Enter edits a text field or toggles a switch. Text fields
support Ctrl+A/C/X/V, cursor movement, Enter to validate/save and Escape to cancel.
Zoom accepts percentages from 50 to 300 in the panel and ratios from 0.5 to 3.0
in the config file. Invalid values leave the current settings in place.

`%s` in the search URL is replaced with percent-encoded input and is never
evaluated as a shell command. Home/search URLs refuse embedded credentials.
The download folder must be an absolute path; empty uses the default directory.
Advanced provides reload from disk and restore defaults. Settings and SQLite
files are owner-only. Missing keys retain their defaults, including existing
four-setting profiles.

Turning off images prevents external image requests and hides inline/direct
images. Cookies off blocks both sending and accepting cookies; third-party
cookies are always blocked. Site storage off hides saved origin data and refuses
new writes without deleting it. Cache off discards the in-memory HTTP cache and
bypasses future caching. History off stops new saved visits. Clear-on-exit clears
saved history, cookies, site storage and script choices when that normal window
closes; bookmarks and downloaded files remain. Clearing now returns home so the
current site cannot immediately recreate its data. HTTPS-only blocks HTTP pages,
resources, redirects, fetch and downloads, including an active HTTP download when
the mode is enabled. Per-site script choices override the default.

Private settings changes apply only to the current window and are never saved.
Clear-on-exit in a private window never clears the normal profile.

History has 90-day retention in `$XDG_DATA_HOME/cube-browser/history.sqlite3`.
Cookies, local storage and site script choices use `sites.sqlite3` in that folder.
Bookmarks use a separate `bookmarks.sqlite3`, with at most 1,000 saved URLs.
Ctrl+D or the address-bar star adds/removes a page; `cube:bookmarks` lists saved
pages. Private windows may read bookmarks and never change them. Clearing browsing
data preserves bookmarks.

Session cookies, sessionStorage and the HTTP cache belong to the current window.
Private windows use independent in-memory site state. They never read or write
saved history, and they never save settings. The private start page explains what remains
on disk. They do not provide network anonymity. Clear browsing data resets site
state, site choices and the window's back/forward trail; normal clearing also
clears persistent history.

Accessibility is reloaded from `$XDG_STATE_HOME/whitecube/accessibility.json`.
Interface scaling supports 0.5–3.0 subject to window width. Fractional Wayland
output-scale protocols and input-method composition remain unsupported.

## Exports and limits

```sh
build/cube-browser --check
build/cube-browser --render cube:home build/home.png 1120x800
build/cube-browser --render about:config build/config.png 1120x800
build/cube-browser --pdf https://example.com build/example.pdf
build/cube-browser --console --dump https://example.com
```

Relative HTML/image paths and `file:///` URLs are supported on the command line. `--`
ends option parsing for desktop URL handlers. `--help`, `--version` and `--check`
do not create profile files.

Exports use a private profile, wait for initial scripts/resources and allow up
to one second of async settling. `--console` prints bounded page output to stderr.
Failures return nonzero; a PNG may still contain an error page. Export dimensions
range from 640×400 through 4096×4096.

Documents and individual page resources are limited to 2 MiB. Pages have at most
32 resource URLs, three concurrent resource workers, a 20-second resource batch budget,
and 16 MiB of encoded resources. JS uses a 32 MiB heap, 100 ms turns, bounded jobs
and a two-second cumulative execution budget. Local files cannot fetch external
resources or use origin storage. Remote pages cannot navigate to local files or
browser pages. Symlink local documents are refused.

Full HTML/CSS/SVG conformance, modules, dynamic scripts, iframes, Shadow
DOM, file uploads, streaming fetch, service workers, IndexedDB, audio/video, WebGL,
extensions, HTTP/2/3 and IPv6 remain outside this release. HTML fragments support
`innerHTML`, `outerHTML` reads and `insertAdjacentHTML`; scripts, stylesheets and
resource URLs introduced by fragments stay inert until an explicit script image
source assignment. Detailed grammar, quotas and failure behavior are in [COMPATIBILITY.md](COMPATIBILITY.md).

## Process boundaries and verification

The UI owns Wayland, profiles, permissions and network authorization. A fresh
network worker handles each request; a renderer owns each document/runtime.
A short-lived raster child paints sealed frame buffers. Private SOCK_SEQPACKET
IPC carries bounded CBOR messages and sealed memory descriptors. The UI validates
frame metadata and requires pending user input for navigation, submission and
clipboard replies.

Workers drop capabilities, scrub inherited environment/descriptors, and apply
Landlock filesystem and seccomp syscall allowlists. Renderer reads are limited
to system fonts/configuration and library directories; network reads are limited
to hosts/resolvers and the compiled CA bundle. Workers cannot write ordinary files
or execute programs; renderers cannot open sockets or executable mappings.
The spec's namespaces/site-process reuse remain future work. This preview has
not undergone an independent security audit.

```sh
./BUILD.sh
scripts/check-sanitizers.sh
# If host policy prevents LeakSanitizer thread attachment:
# CUBE_SANITIZER_LEAKS=0 scripts/check-sanitizers.sh
python3 scripts/corpus.py --output build/release-0.10/corpus
python3 scripts/e2e.py --artifacts build/release-0.10/wayland
```

Tests use local deterministic servers, temporary HOME/XDG profiles and an isolated
headless compositor. They do not connect to or restart the live desktop. See
[VALIDATION.md](VALIDATION.md) for measured results and sanitizer coverage.
