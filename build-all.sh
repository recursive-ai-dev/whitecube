#!/usr/bin/env bash
# build-all.sh — one entry point that drives the existing build scripts in the right order.
#
#   ./build-all.sh                      auto: native on Debian 13, otherwise the pinned sandbox
#   ./build-all.sh --release            deps + Electron + core + tests + .deb + conflict check
#   ./build-all.sh --native -j 8        build on this host, no bubblewrap
#   ./build-all.sh --sysroot /mnt/nvme_root    live-USB cross build
#   ./build-all.sh --sanitize --xfree   ASan/UBSan into build-asan/, X11 linkage is fatal
#   ./build-all.sh --debian --shell     poke around inside the Debian 13 builder
#
# Installs nothing, needs no root, writes only inside the checkout (plus optional git hooks
# config). All real work stays in BUILD.sh, tools/prepare-native-deps.sh, tools/build-debian.sh,
# apps/build-native-apps.sh and packaging/build-deb.sh.
set -Eeuo pipefail
shopt -s inherit_errexit 2>/dev/null || true

self=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/$(basename -- "${BASH_SOURCE[0]}")
root=${self%/*}
[[ -f $root/BUILD.sh || ! -f $root/../BUILD.sh ]] || root=$(cd -- "$root/.." && pwd)
[[ -f $root/BUILD.sh ]] || { printf 'build-all.sh: no BUILD.sh next to %s\n' "$self" >&2; exit 1; }
cd "$root"
self_rel=${self#"$root"/}

# ---------------------------------------------------------------- options
mode=auto jobs=${JOBS:-} sysroot= training_python=${TRAINING_PYTHON:-}
sanitize=0 leaks=0 xfree=0 hooks=0 clean=0 refresh=0 quick=0 strict_apps=0 smoke=0
package=-1 deps=-1 electron=-1 quiet=0 dry=0 conflict_check=1 inside=0
cmd_args=()
[[ -z ${TRAINING_SMOKE:-} ]] || smoke=1

usage() { cat <<'HELP'
Usage: ./build-all.sh [options] [-- COMMAND...]

Environment selection
  (default)          native on Debian 13, else the bubblewrap Debian 13 builder
  --native           build on this host, never use bubblewrap
  --debian           force the pinned Debian 13 builder (tools/build-debian.sh)
  --sysroot DIR      cross-build against a target root, e.g. /mnt/nvme_root (live USB)
  --prepare-only     only prepare the builder rootfs, then stop
  --shell            interactive shell inside the builder
  --deps-only        only prepare build/native-deps, then stop
  -- COMMAND...      run COMMAND in the selected environment instead of the build stages

Stages
  --release          shorthand for --deps --electron --package --xfree
  --deps/--no-deps   (re)build private wlroots 0.18 + X-free Cairo + browser/player deps
  --electron/--no-electron
  --package/--no-package    run packaging/build-deb.sh + installed-conflicts check
  --quick            skip deps/Electron/package/training (BUILD.sh still runs its own tests)
  --strict-app-tests re-run cube-browser/cube-player meson suites and FAIL on errors
                     (the BUILD.sh run already fails on errors; this re-checks them)
  --hooks            enable tools/hooks via install-hooks.sh
  --clean            remove stale meson trees (build/native-core, build-asan, app builds)
  --refresh          rebuild the builder rootfs and refresh Electron

Knobs
  -j, --jobs N       parallelism (default: nproc)
  --sanitize         ASan+UBSan into build-asan/ (native apps are skipped by BUILD.sh)
  --leaks            imply --sanitize and set ASAN_OPTIONS=detect_leaks=1 (noisy)
  --xfree            REQUIRE_XFREE=1: libX11/libxcb in our binaries is fatal
  --training-python P, --smoke
  --no-conflict-check, -q/--quiet, -n/--dry-run, -h/--help

Honoured environment
  JOBS CC NODE ELECTRON_DIST WHITECUBE_BUILDER_DIR WLROOTS_SOURCE_DIR
  WLROOTS_SOURCE_VERSION TRAINING_PYTHON TRAINING_SMOKE
  Note: paths given via WLROOTS_SOURCE_DIR / TRAINING_PYTHON must live inside the
  checkout to be visible in the sandbox (only the checkout is bind-mounted).

Logs: build/logs/<timestamp>-<mode>.log, build/logs/latest.log
HELP
}

while (( $# )); do
  case $1 in
    --native) mode=native; shift ;;
    --debian|--sandbox) mode=sandbox; shift ;;
    --inside) inside=1; mode=native; shift ;;
    --sysroot) sysroot=${2:?--sysroot needs a directory}; mode=sysroot; shift 2 ;;
    --sysroot=*) sysroot=${1#*=}; mode=sysroot; shift ;;
    --prepare-only) mode=prepare; shift ;;
    --shell) mode=shell; shift ;;
    --deps-only) mode=deps-only; shift ;;
    --) shift; mode=command; cmd_args=("$@"); break ;;
    --release) package=1 electron=1 deps=1 xfree=1; shift ;;
    --package) package=1; shift ;;
    --no-package) package=0; shift ;;
    --deps) deps=1; shift ;;
    --no-deps) deps=0; shift ;;
    --electron) electron=1; shift ;;
    --no-electron) electron=0; shift ;;
    --quick) quick=1; shift ;;
    --strict-app-tests) strict_apps=1; shift ;;
    --hooks) hooks=1; shift ;;
    --clean) clean=1; shift ;;
    --refresh) refresh=1; shift ;;
    --sanitize) sanitize=1; shift ;;
    --leaks) sanitize=1 leaks=1; shift ;;
    --xfree) xfree=1; shift ;;
    -j|--jobs) jobs=${2:?--jobs needs a number}; shift 2 ;;
    --jobs=*) jobs=${1#*=}; shift ;;
    -j?*) jobs=${1#-j}; shift ;;
    --training-python) training_python=${2:?}; shift 2 ;;
    --training-python=*) training_python=${1#*=}; shift ;;
    --smoke) smoke=1; shift ;;
    --no-conflict-check) conflict_check=0; shift ;;
    -q|--quiet) quiet=1; shift ;;
    -n|--dry-run) dry=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'build-all.sh: unknown option: %s\n\n' "$1" >&2; usage >&2; exit 2 ;;
  esac
done

[[ -z $jobs || $jobs =~ ^[1-9][0-9]*$ ]] || { echo 'build-all.sh: --jobs must be a positive integer' >&2; exit 2; }
[[ -z $jobs ]] && jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
if (( quick )); then
  (( package  < 0 )) && package=0
  (( electron < 0 )) && electron=0
  (( deps     < 0 )) && deps=0
  smoke=0
fi
(( package  < 0 )) && package=0
(( electron < 0 )) && electron=$package
if [[ $mode == sysroot ]]; then
  [[ -n $sysroot && -d $sysroot ]] || { echo 'build-all.sh: --sysroot needs an existing directory' >&2; exit 2; }
  sysroot=$(realpath -- "$sysroot")
  package=0 electron=0 deps=0 strict_apps=0   # BUILD.sh's sysroot branch does not stage apps
fi
(( inside )) && [[ $mode == native ]] || { (( inside )) && { echo 'build-all.sh: --inside is internal' >&2; exit 2; }; }

# ---------------------------------------------------------------- logging / helpers
log_dir=$root/build/logs
mkdir -p "$log_dir"
log=$log_dir/$(date +%Y%m%d-%H%M%S)-$mode.log
: >"$log"
ln -sfn "${log##*/}" "$log_dir/latest.log"
out=build; (( sanitize )) && out=build-asan

note() { printf '%s\n' "$*"; printf '%s\n' "$*" >>"$log"; }
warn() { printf 'warning: %s\n' "$*" >&2; printf 'warning: %s\n' "$*" >>"$log"; }
die()  { printf 'build-all.sh: %s\n' "$*" >&2; printf 'error: %s\n' "$*" >>"$log"; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

names=() times=() states=()
record() { names+=("$1"); times+=("$2"); states+=("$3"); }
skip_stage() { record "$1" 0 skip; }

run_stage() {
  local name=$1; shift
  local start=$SECONDS rc=0
  note "==> $name"
  if (( dry )); then printf '    %s\n' "$*"; record "$name" 0 dry; return 0; fi
  if (( quiet )); then
    "$@" >>"$log" 2>&1 || rc=$?
  else
    "$@" 2>&1 | tee -a "$log" || rc=$?
  fi
  if (( rc )); then
    (( quiet )) && tail -n 60 "$log" >&2
    record "$name" "$((SECONDS-start))" fail
    exit "$rc"
  fi
  record "$name" "$((SECONDS-start))" ok
}

finish() {
  local rc=$? i
  trap - EXIT
  printf '\n---- summary (%ss, exit %s) ----\n' "$SECONDS" "$rc"
  for i in "${!names[@]}"; do
    printf '  %-5s %-46s %ss\n' "${states[$i]}" "${names[$i]}" "${times[$i]}"
  done
  printf 'log: %s\n' "${log#"$root"/}"
  if (( rc )); then
    printf 'builder logs, if used: build/debian-builder/{extract,configure}.log\n'
  else
    local deb
    deb=$(ls -1 packaging/out/whitecube-desktop_*_amd64.deb 2>/dev/null | tail -1 || true)
    printf 'binaries: %s/{whitecube,cube-ca,cube-settings,cube-status,...}\n' "$out"
    [[ -z $deb ]] || printf 'package: %s (%s)\n' "$deb" "$(du -h -- "$deb" | cut -f1)"
  fi
  exit "$rc"
}
trap finish EXIT
trap 'printf "build-all.sh: failed at line %s (exit %s)\n" "$LINENO" "$?" >&2' ERR

# ---------------------------------------------------------------- environment probes
load_deps_env() {
  local f=$root/build/native-deps/environment.sh
  [[ -f $f ]] || return 0
  # shellcheck disable=SC1090
  source "$f"     # exports PKG_CONFIG_PATH only; never LD_LIBRARY_PATH (BUILD.sh unsets it)
}
pkg_ok() {
  have pkg-config || return 1
  pkg-config --exists wlroots-0.18 wayland-server wayland-client wayland-cursor \
    xkbcommon pangocairo cairo gio-2.0 libinput 2>/dev/null
}
native_ready() {
  pkg_ok || return 1
  local t; for t in cc meson ninja glib-compile-schemas python3 "${NODE:-node}"; do have "$t" || return 1; done
}
is_debian13() {
  [[ -r /etc/os-release ]] || return 1
  local ID='' VERSION_ID=''
  # shellcheck disable=SC1091
  source /etc/os-release
  [[ $ID == debian && $VERSION_ID == 13 ]]
}
can_prepare_deps() {
  local t; for t in meson ninja cc pkg-config curl unzip make ar; do have "$t" || return 1; done
  [[ -n ${WLROOTS_SOURCE_DIR:-} ]] && return 0
  for t in apt-cache apt-get dpkg-source; do have "$t" || return 1; done
}
can_sandbox() {
  [[ $(uname -m) == x86_64 ]] || return 1
  local t
  for t in apt-get dpkg dpkg-deb bwrap perl python3 flock curl sha256sum tar; do have "$t" || return 1; done
  have dpkg && [[ $(dpkg --print-architecture 2>/dev/null) == amd64 ]]
}
need_deps() {
  if [[ $mode != sandbox ]]; then
    pkg_ok || return 0
  else
    [[ -f build/native-deps/environment.sh ]] || return 0
  fi
  [[ -f build/native-deps/prefix/lib/libwlroots-0.18.so ]] || return 0
  (( sanitize )) && return 1                       # BUILD.sh skips native apps under ASan
  [[ -f apps/cube-browser/.deps/prefix/lib/pkgconfig/cairo.pc ]] || return 0
  [[ -f apps/cube-player/.deps/usr/include/mpv/client.h ]] || return 0
  return 1
}

load_deps_env
if (( inside )) || [[ -n ${WHITECUBE_BUILDER_KEY:-} || -f /.whitecube-builder-ready ]]; then
  inside=1; mode=native                            # never nest bubblewrap
elif [[ $mode == auto ]]; then
  if is_debian13 && { native_ready || can_prepare_deps; }; then mode=native
  elif can_sandbox; then mode=sandbox
  elif native_ready; then mode=native; warn 'not Debian 13: artifacts will not match the trixie release target'
  else die "cannot build here. Install the dev packages (wlroots-0.18, wayland, xkbcommon, pango/cairo, glib, libinput, meson, ninja, node), or install apt/dpkg/bubblewrap so I can use tools/build-debian.sh, or pass --sysroot DIR."
  fi
fi
if (( deps < 0 )); then if need_deps; then deps=1; else deps=0; fi; fi
if [[ $mode == native ]] && (( deps )) && ! can_prepare_deps; then
  die "--deps needs meson/ninja/cc/pkg-config/curl/unzip/make/ar plus apt deb-src, or WLROOTS_SOURCE_DIR. Use --debian instead."
fi

export JOBS=$jobs
if (( sanitize )); then export SANITIZE=1; else unset SANITIZE; fi
if (( xfree )); then export REQUIRE_XFREE=1; else unset REQUIRE_XFREE; fi
(( leaks )) && export ASAN_OPTIONS=detect_leaks=1:abort_on_error=0
if [[ -n $training_python ]]; then
  export TRAINING_PYTHON=$training_python
  (( smoke )) && export TRAINING_SMOKE=1
  [[ $training_python == "$root"/* ]] || warn "TRAINING_PYTHON outside the checkout is not visible in the sandbox"
fi

note "mode=$mode jobs=$jobs out=$out sanitize=$sanitize xfree=$xfree deps=$deps electron=$electron package=$package"
note "log=${log#"$root"/}"

# ---------------------------------------------------------------- stage bodies
clean_trees() {
  local d
  for d in build/native-core build-asan/native-core build/cube-browser build/cube-player \
           build/native-apps-root build-asan/cube-browser build-asan/cube-player \
           build-asan/native-apps-root; do
    [[ -e $d ]] || continue
    note "  rm -rf $d"; rm -rf -- "$d"
  done
}
ensure_electron() {
  local dist=${ELECTRON_DIST:-$root/apps/desktop-chat/node_modules/electron/dist} args=()
  local is_external=0
  if [[ -n ${WHITECUBE_EXTERNAL_ELECTRON:-} ]]; then
    is_external=$WHITECUBE_EXTERNAL_ELECTRON
  elif [[ -n ${ELECTRON_DIST:-} ]]; then
    is_external=1
  fi
  if (( is_external )); then
    python3 -I tools/build-inputs.py check-electron "$dist" >/dev/null || return 1
    args+=(--external)
  fi
  if (( refresh )) || [[ ${WHITECUBE_REFRESH:-0} == 1 ]]; then args+=(--refresh); fi
  python3 -I tools/build-inputs.py ensure-electron "$dist" ${args[@]+"${args[@]}"}
}
strict_app_tests() {
  local d rc=0
  for d in "$out/cube-browser" "$out/cube-player"; do
    [[ -f $d/build.ninja ]] || continue
    meson test -C "$d" --no-suite integration --print-errorlogs || rc=1
  done
  return "$rc"
}
deb_path() {
  local v; v=$(tr -d '[:space:]' < packaging/VERSION)
  printf 'packaging/out/whitecube-desktop_%s_amd64.deb\n' "$v"
}
verify_artifacts() {
  local missing=() xlinked=() unresolved=() bin info
  local core=(whitecube cube-ca cube-settings cube-status cube-audio whitecube-bus whitecube-portal portal-probe)
  for bin in "${core[@]}"; do [[ -x $out/$bin ]] || missing+=("$out/$bin"); done
  [[ -x $out/wc-pick ]] || missing+=("$out/wc-pick")
  [[ -f $out/schemas/gschemas.compiled ]] || missing+=("$out/schemas/gschemas.compiled")
  if (( ! sanitize )) && [[ $mode != sysroot ]]; then
    [[ -e $out/native-apps-root/usr/libexec/whitecube/cube-browser/cube-browser ]] || missing+=('cube-browser')
    [[ -e $out/native-apps-root/usr/bin/cube-player ]] || missing+=('cube-player')
  fi
  local libpath=$root/build/native-deps/prefix/lib:$root/apps/cube-browser/.deps/prefix/lib:$root/$out/native-apps-root/usr/lib/whitecube
  for bin in "${core[@]}"; do
    [[ -x $out/$bin ]] || continue
    LC_ALL=C head -c 4 -- "$out/$bin" | grep -q ELF || continue
    info=$(LD_LIBRARY_PATH=$libpath ldd "$out/$bin" 2>/dev/null || true)
    printf '%s\n' "$info" | grep -q 'not found' && unresolved+=("$bin")
    printf '%s\n' "$info" | grep -qE 'libX11|libxcb' && xlinked+=("$bin")
  done
  (( ${#unresolved[@]} )) && warn "unresolved shared libraries in: ${unresolved[*]}"
  if (( ${#xlinked[@]} )); then
    if (( xfree )); then printf 'X11/XCB linked into: %s\n' "${xlinked[*]}" >&2; return 1; fi
    warn "X11/XCB linked into: ${xlinked[*]} (tools/build-xfree-cairo.sh or --deps)"
  else
    note 'X-free: no libX11/libxcb in the core binaries'
  fi
  # cube-player links distro libmpv2, which pulls X libs; never treated as a failure.
  if (( ${#missing[@]} )); then printf 'missing artifacts: %s\n' "${missing[*]}" >&2; return 1; fi
  note "artifacts present in $out/"
}

# ---------------------------------------------------------------- delegated modes
case $mode in
  prepare) run_stage 'prepare Debian 13 builder' tools/build-debian.sh ${refresh:+$([[ $refresh == 1 ]] && echo --refresh)} --prepare-only; exit 0 ;;
  shell)   exec tools/build-debian.sh --shell ;;
esac

if [[ $mode == sandbox ]]; then
  can_sandbox || die 'the sandbox needs an amd64 host with apt-get, dpkg, dpkg-deb, bwrap, perl, python3, flock, curl, sha256sum, tar'
  if [[ -r /proc/sys/user/max_user_namespaces ]] && (( $(cat /proc/sys/user/max_user_namespaces) == 0 )); then
    warn 'user namespaces appear disabled; bubblewrap will fail (kernel.unprivileged_userns_clone / user.max_user_namespaces)'
  fi
  inner=(bash "$self_rel" --inside --jobs "$jobs" --no-conflict-check)
  (( sanitize ))   && inner+=(--sanitize)
  (( leaks ))      && inner+=(--leaks)
  (( xfree ))      && inner+=(--xfree)
  (( strict_apps ))&& inner+=(--strict-app-tests)
  (( quiet ))      && inner+=(--quiet)
  (( dry ))        && inner+=(--dry-run)
  (( smoke ))      && inner+=(--smoke)
  (( package ))    && inner+=(--package) || inner+=(--no-package)
  (( electron ))   && inner+=(--electron) || inner+=(--no-electron)
  (( deps == 1 ))  && inner+=(--deps)
  (( deps == 0 ))  && inner+=(--no-deps)
  [[ -z $training_python ]] || inner+=(--training-python "$training_python")
  outer=(tools/build-debian.sh)
  (( refresh )) && outer+=(--refresh)
  if [[ $mode == sandbox && -n ${cmd_args[*]:-} ]]; then :; fi
  run_stage 'Debian 13 sandbox: deps + core + apps + tests' "${outer[@]}" -- "${inner[@]}"
  if (( package && conflict_check )) && (( ! dry )); then
    [[ -f $(deb_path) ]] || die "packaging produced no $(deb_path)"
    run_stage 'installed-file conflicts (host dpkg)' \
      python3 -I packaging/check-installed-conflicts.py --allow-replaced "$(deb_path)"
  fi
  exit 0
fi

# ---------------------------------------------------------------- host / in-sandbox build
[[ $mode != command ]] || { load_deps_env; exec "${cmd_args[@]}"; }

required=(python3 glib-compile-schemas)
[[ $mode == sysroot ]] || required+=(cc meson ninja pkg-config)
for t in "${required[@]}"; do have "$t" || die "missing host tool: $t"; done
have "${NODE:-node}" || die 'missing node (BUILD.sh runs apps/desktop-chat tests; the sandbox pins node 22.23.4)'
if [[ $mode == sysroot ]]; then
  [[ -x $sysroot/usr/bin/gcc ]] || die "no $sysroot/usr/bin/gcc"
  [[ -x $sysroot/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 ]] || die 'sysroot has no x86-64 dynamic loader'
else
  node_major=$("${NODE:-node}" -p 'process.versions.node.split(".")[0]' 2>/dev/null || echo 0)
  (( node_major >= 22 )) || warn "node $node_major < 22 (the release builder pins 22.23.4)"
  missing_mods=$(python3 -I - <<'PY'
import importlib.util
want = {'yaml':'python3-yaml','requests':'python3-requests','numpy':'python3-numpy',
        'PIL':'python3-pil','pikepdf':'python3-pikepdf','PySide6':'python3-pyside6.qtwidgets',
        'gi':'python3-gi','cairo':'python3-cairo'}
out=[]
for mod,pkg in want.items():
    try:
        if importlib.util.find_spec(mod) is None: out.append(pkg)
    except Exception: out.append(pkg)
print(' '.join(out))
PY
)
  [[ -z $missing_mods ]] || warn "python3 -I cannot import modules from: $missing_mods (BUILD.sh uses -I, so pip --user installs are invisible)"
fi

if (( hooks )); then
  hooks_script=''
  for c in install-hooks.sh tools/install-hooks.sh; do [[ -f $c ]] && hooks_script=$c; done
  if [[ -n $hooks_script ]] && git rev-parse --show-toplevel >/dev/null 2>&1; then
    run_stage 'git hooks' bash "$hooks_script"
  else
    warn 'install-hooks.sh or a git checkout not found; skipping hooks'; skip_stage 'git hooks'
  fi
fi
if (( clean )); then run_stage 'clean stale meson trees' clean_trees; else skip_stage 'clean'; fi

if (( deps )); then
  is_debian13 || [[ -n ${WLROOTS_SOURCE_DIR:-} ]] || \
    warn 'prepare-native-deps.sh targets Debian 13; other distros need WLROOTS_SOURCE_DIR and may produce ABI mismatches'
  run_stage 'private native deps (wlroots 0.18, X-free Cairo, browser/player)' bash tools/prepare-native-deps.sh
  load_deps_env
else
  skip_stage 'private native deps'
  need_deps && warn 'private deps are missing and --no-deps was given: BUILD.sh will probably fail'
fi
[[ $mode == deps-only ]] && { note "next: source build/native-deps/environment.sh && ./BUILD.sh"; exit 0; }

if (( electron )); then
  run_stage 'Electron runtime' ensure_electron
  export ELECTRON_DIST=${ELECTRON_DIST:-$root/apps/desktop-chat/node_modules/electron/dist}
else
  skip_stage 'Electron runtime'
fi

core_cmd=(bash BUILD.sh)
[[ -z $sysroot ]] || core_cmd+=("$sysroot")
run_stage "core + apps + test suites (BUILD.sh)" "${core_cmd[@]}"

if (( strict_apps )); then run_stage 'native app suites (strict)' strict_app_tests; fi

if (( package )); then
  [[ -f packaging/build-deb.sh ]] || die 'packaging/build-deb.sh not found'
  run_stage 'Debian package' bash packaging/build-deb.sh --no-build
  if (( conflict_check )); then
    [[ -f $(deb_path) ]] || die "packaging produced no $(deb_path)"
    run_stage 'installed-file conflicts' \
      python3 -I packaging/check-installed-conflicts.py --allow-replaced "$(deb_path)"
  fi
else
  skip_stage 'Debian package'
fi

run_stage 'verify artifacts' verify_artifacts