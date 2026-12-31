#!/bin/bash
# build-native-apps.sh OUTDIR : configure, compile and test the meson apps (cube-browser, cube-player).
#
# Each app builds in OUTDIR/<app> and is installed (meson install --destdir) into OUTDIR/native-apps-root
# with /usr/lib/whitecube as its runtime library path, ready for packaging/install-tree.sh:
#   /usr/libexec/whitecube/cube-browser/{cube-browser,cube-renderd,cube-netd}  (the browser starts its
#                                        workers from its own directory)
#   /usr/bin/cube-player                (libmpv comes from the libmpv2 package at run time)
# Private build inputs live in apps/<app>/.deps (not in git); recreate them with the app's bootstrap scripts.
# Tests that need a live Wayland session (meson suite "integration") are skipped; run them from the app.
# Every other meson test is fatal: a failing browser/player suite must fail the build.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=$(realpath -m -- "${1:?usage: build-native-apps.sh OUTDIR}")
dest=$out/native-apps-root
rm -rf -- "$dest"

build_app() {
  local app=$1 bindir=$2 src=$root/apps/$1 dir=$out/$1
  local hardening=(-Db_pie=true -Db_asneeded=true
    '-Dc_args=-fstack-protector-strong -D_FORTIFY_SOURCE=3 -Wformat -Werror=format-security'
    '-Dc_link_args=-Wl,-z,relro,-z,now')
  local env_stamp
  env_stamp="$(meson --version)|$("${CC:-cc}" --version | head -1)|${WHITECUBE_BUILDER_KEY:-host}"
  if [[ -d $dir && $(cat "$dir/.whitecube-env" 2>/dev/null || true) != "$env_stamp" ]]; then
    rm -rf -- "$dir"
  fi
  if [[ -f $dir/build.ninja ]]; then
    # Explicitly update cached compiler options: older Meson releases can
    # retain their previous c_args during setup --reconfigure.
    if ! { meson configure "$dir" -Dprefix=/usr "-Dbindir=$bindir" -Dprivate_libdir=/usr/lib/whitecube "${hardening[@]}" > "$dir.setup.log" 2>&1 \
           && meson setup --reconfigure "$dir" "$src" >> "$dir.setup.log" 2>&1; }; then
      rm -rf -- "$dir"
      meson setup "$dir" "$src" --prefix=/usr --bindir="$bindir" -Dprivate_libdir=/usr/lib/whitecube "${hardening[@]}" > "$dir.setup.log" 2>&1 || {
        cat "$dir.setup.log" >&2; return 1;
      }
    fi
  else
    meson setup "$dir" "$src" --prefix=/usr --bindir="$bindir" -Dprivate_libdir=/usr/lib/whitecube "${hardening[@]}" > "$dir.setup.log" 2>&1 || {
      cat "$dir.setup.log" >&2; return 1;
    }
  fi
  printf '%s\n' "$env_stamp" > "$dir/.whitecube-env"
  meson compile -C "$dir"
  meson test -C "$dir" --no-suite integration --print-errorlogs
  meson install -C "$dir" --destdir "$dest" --no-rebuild > /dev/null
}

browser=$root/apps/cube-browser
for f in .deps/prefix/lib/pkgconfig/cairo.pc .deps/prefix/lib/pkgconfig/sqlite3.pc .deps/prefix/lib/pkgconfig/libjpeg.pc .deps/prefix/lib/pkgconfig/libwebpdecoder.pc \
         .deps/lib/libquickjs-core.a .deps/lib/libmbedtls.a; do
  [[ -f $browser/$f ]] || { echo "build-native-apps.sh: apps/cube-browser/$f is missing; run its scripts/bootstrap-*.sh" >&2; exit 1; }
done
python3 -I "$browser/scripts/version.py" --check
PKG_CONFIG_PATH="$browser/.deps/prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
  build_app cube-browser libexec/whitecube/cube-browser

player_pkgconfig="$root/apps/cube-player/.deps/usr/lib/x86_64-linux-gnu/pkgconfig"
[[ -f $root/apps/cube-player/.deps/usr/include/mpv/client.h ]] || {
  echo 'build-native-apps.sh: apps/cube-player/.deps is missing; run apps/cube-player/scripts/bootstrap.sh' >&2; exit 1; }
PKG_CONFIG_PATH="$player_pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
  build_app cube-player bin

echo "native apps installed into $dest"
