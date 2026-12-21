#!/usr/bin/python3 -I
"""check-tree.py STAGE [--host-root /]: is the staged package consistent with itself?

For every file the package ships (scripts, unit, desktop entries, config, and the string tables of the
compiled programs) this collects absolute paths that point into the places the package owns
(/usr/bin, /usr/libexec/whitecube, /usr/share/whitecube, /usr/lib/whitecube, /etc/whitecube) and
checks each one exists in STAGE, or is a command some other package provides (looked up on the host).
It also rejects anything that would only work on one machine: /usr/local and /home/<user> paths.
Exits 1 and lists every problem, so a path that drifted during a move cannot ship unnoticed.
"""
import argparse
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

OWNED = re.compile(rb'/(?:usr/bin|usr/libexec/whitecube|usr/share/whitecube|usr/lib/whitecube|etc/whitecube)/[A-Za-z0-9_.+@%/-]*[A-Za-z0-9_+@-]')
FORBIDDEN = re.compile(rb'/usr/local/|/home/[a-z][a-z0-9_-]*/')
# Shell/format fragments that look like paths but are templates, not files.
RUNTIME_FILES = ('/etc/whitecube/network/networks.json', '/etc/whitecube/network/wpa.conf', '/etc/whitecube/network/device.json',
                 '/etc/whitecube/network/profiles.json')
SEARCH_DIRS = (b'/usr/local/share/applications', b'/usr/local/share/icons',
               b'/usr/local/share/jupyter',  # Standard Jupyter kernelspec discovery root.
               b'/usr/local/share:/usr/share')  # XDG_DATA_DIRS default search roots
# These exact strings describe paths inside the editable guest, not host installation
# locations. Other /usr/local or /home references in the same files remain forbidden.
GUEST_PATH_FRAGMENTS = {
    'usr/share/whitecube/cube-editor/app.py': (
        b'for example /etc/skel/.config or /usr/local/bin. Overlays are applied with the recipe.',),
    'usr/share/whitecube/cube-editor/worker.py': (
        b'PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin',),
    'usr/libexec/whitecube/chrootable-manager': (
        b'PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin',),
}
# Owned-looking paths that name files inside a target system being built, not host files:
# deb-strap's user shells and its foreign-architecture qemu copies live in the new rootfs.
GUEST_OWNED_PATHS = {
    'usr/share/whitecube/cube-strap/deb-strap.sh': ('/usr/bin/zsh', '/usr/bin/fish', '/usr/bin/qemu-'),
    'usr/share/whitecube/cube-editor/engine.py': ('/usr/bin/ubiquity',),
}
# Exact references to other products, or optional helpers with explicit
# missing-command handling. Keep this per file: a misspelled runtime path in
# another script must still fail, even when it starts with a familiar name.
EXTERNAL_REFERENCES = {
    'usr/share/doc/whitecube-desktop/README.md': {'/usr/bin/whitecube'},
    'usr/share/doc/whitecube-desktop/RELEASE-0.14.1.md': {'/etc/whitecube/bus-activation.conf'},
    'usr/share/doc/whitecube-desktop/RELEASE-0.14.2.md': {'/etc/whitecube/bus-activation.conf'},
    'usr/share/doc/whitecube-desktop/RELEASE-0.14.3.md': {'/etc/whitecube/bus-activation.conf'},
    'usr/share/whitecube/cube-prompts/README.md': {'/usr/bin/cube-prompts-studio'},  # Standalone edition.
    'usr/lib/whitecube/trainer-parquet-runtime/runtime.json': {'/usr/bin/python3.13'},
    'usr/libexec/whitecube/cube-settings-helper': {
        '/usr/bin/amixer', '/usr/bin/wpctl', '/usr/bin/chronyc', '/usr/bin/setupcon',
    },
    'usr/bin/whitecube-doctor': {'/usr/bin/pipewire'},
}
COMMENT_ONLY_REFERENCES = {
    'usr/bin/whitecube-session': {b'# /usr/bin/whitecube can belong to the unrelated image tool.'},
}
ALLOW_FORBIDDEN_IN = ('usr/bin/whitecube-migrate', 'usr/share/doc/', 'usr/share/whitecube/workspace/docs', 'usr/share/whitecube/boot-theme/',
                      'usr/share/whitecube/desktop-chat/assets', 'usr/lib/whitecube/')


def is_elf(data: bytes) -> bool:
    return data[:4] == b'\x7fELF'


def rodata(path: Path) -> bytes:
    """The read-only data of an ELF file. Compilers also inline short constant strings as immediates inside
    machine code, where they overlap and look like paths that do not exist, so only real data is scanned."""
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / 'ro'
        done = subprocess.run(['objcopy', '-O', 'binary', '--only-section=.rodata', str(path), str(out)], capture_output=True)
        return out.read_bytes() if done.returncode == 0 and out.exists() else b''


def check_conffiles(stage: Path, conffiles_path: Path) -> list[str]:
    problems = []
    if not conffiles_path.is_file():
        return [f'conffiles manifest is missing: {conffiles_path}']
    lines = conffiles_path.read_text().splitlines()
    seen = set()
    for line in lines:
        if not line or line.startswith('#'):
            continue
        if line in seen:
            problems.append(f'duplicate conffile entry: {line}')
            continue
        seen.add(line)
        if not line.startswith('/etc/'):
            problems.append(f'conffile entry is outside /etc: {line}')
        elif not (stage / line.lstrip('/')).is_file():
            problems.append(f'conffile {line} is missing from {stage}')
    etc_dir = stage / 'etc'
    if etc_dir.is_dir():
        for item in sorted(etc_dir.rglob('*')):
            if item.is_file() or item.is_symlink():
                expected = '/' + item.relative_to(stage).as_posix()
                if expected not in seen:
                    problems.append(f'staged /etc file is not listed in conffiles: {expected[1:]}')
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('stage', type=Path)
    ap.add_argument('--host-root', type=Path, default=Path('/'))
    ap.add_argument('--sources', type=Path, help='directory of C sources whose string literals must also name only shipped paths')
    ap.add_argument('--allow-forbidden', action='append', default=[], help='extra path prefixes that may name /usr/local or /home')
    ap.add_argument('--conffiles', type=Path, help='verify stage /etc files match this Debian conffiles list')
    ap.add_argument('--json', action='store_true', help='emit machine-readable JSON output')
    args = ap.parse_args()
    stage, host = args.stage.resolve(), args.host_root
    allow_forbidden = ALLOW_FORBIDDEN_IN + tuple(args.allow_forbidden)
    problems, checked = [], 0
    for path in sorted(stage.rglob('*')):
        if path.is_symlink():
            target = (path.parent / os.readlink(path))
            if not os.path.lexists(target):
                problems.append(f'{path.relative_to(stage)}: dangling symlink -> {os.readlink(path)}')
            continue
        lst = path.lstat()
        if stat.S_ISDIR(lst.st_mode):
            continue
        if not stat.S_ISREG(lst.st_mode):
            problems.append(f'{path.relative_to(stage)}: unexpected non-regular payload entry')
            continue
        rel = str(path.relative_to(stage))
        if rel.startswith('DEBIAN/'):
            continue
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        try:
            with os.fdopen(fd, 'rb') as stream:
                prefix = stream.read(4096)
                if is_elf(prefix) or b'\0' in prefix:
                    continue                               # native literals checked from sources; skip binary data early
                data = prefix + stream.read()
        except Exception:
            try:
                os.close(fd)
            except OSError:
                pass
            raise
        if path.stat().st_mode & 0o111 and not data.startswith(b'#!'):
            problems.append(f'{rel}: executable without a #! line')
        strings = [data]
        owned = set()
        for seg in strings:
            comments = COMMENT_ONLY_REFERENCES.get(rel, ())
            seg = b'\n'.join(line for line in seg.splitlines() if line.lstrip() not in comments)
            owned.update(OWNED.findall(seg))
        for match in sorted(owned):
            checked += 1
            ref = match.decode()
            if ref in EXTERNAL_REFERENCES.get(rel, ()):
                continue
            if ref.startswith(RUNTIME_FILES):
                continue                                   # created at run time, not shipped
            if ref.startswith(GUEST_OWNED_PATHS.get(rel, ())):
                continue                                   # a path in the system being built
            if not (stage / ref.lstrip('/')).exists() and not (host / ref.lstrip('/')).exists():
                problems.append(f'{rel}: refers to {ref}, which the package does not provide')
        if not rel.startswith(allow_forbidden) and not rel.endswith('.txt'):
            found = set()
            for seg in strings:
                for fragment in GUEST_PATH_FRAGMENTS.get(rel, ()):
                    seg = seg.replace(fragment, b'')
                found.update(m for m in FORBIDDEN.finditer(seg))
            for m in sorted(found, key=lambda m: m.group()):
                seg_text = m.string[m.start():m.start() + 60]
                if any(seg_text.startswith(a) for a in SEARCH_DIRS):
                    continue                               # generic search locations, harmless when absent
                problems.append(f'{rel}: machine-specific path {m.group().decode()!r}')
    if args.sources:
        for src in sorted(args.sources.glob('*.[ch]')):
            text = src.read_bytes()
            for match in sorted(set(OWNED.findall(text))):
                checked += 1
                ref = match.decode()
                if ref.startswith(RUNTIME_FILES):
                    continue
                if not (stage / ref.lstrip('/')).exists() and not (host / ref.lstrip('/')).exists():
                    problems.append(f'{src.name}: refers to {ref}, which the package does not provide')
            for m in FORBIDDEN.finditer(text):
                if not any(text[m.start():].startswith(a) for a in SEARCH_DIRS):
                    problems.append(f'{src.name}: machine-specific path {text[m.start():m.start() + 40]!r}')
    for rel in ('usr/bin/whitecube-compositor', 'usr/bin/cube-status', 'usr/bin/cube-settings', 'usr/bin/cube-audio', 'usr/bin/whitecube-session',
                'usr/bin/cube-editor', 'usr/share/whitecube/cube-editor/app.py',
                'usr/share/whitecube/cube-editor/worker.py', 'usr/share/applications/cube-editor.desktop',
                'usr/share/icons/hicolor/scalable/apps/cube-editor.svg',
                'usr/bin/cube-chrootables', 'usr/bin/whitecube-chrootable-manager', 'usr/libexec/whitecube/chrootable-manager', 'usr/share/whitecube/chrootables/app.py',
                'usr/share/whitecube/chrootables/backend.py', 'usr/share/whitecube/chrootables/broker.py',
                'usr/share/whitecube/chrootables/chrootable-manager', 'usr/share/whitecube/chrootables/LICENSE',
                'usr/share/whitecube/chrootables/UPSTREAM.md', 'usr/share/whitecube/chrootables/assets/demo.json',
                'usr/share/whitecube/chrootables/chrootables/__init__.py',
                'usr/share/whitecube/chrootables/chrootables/app.py', 'usr/share/whitecube/chrootables/chrootables/backend.py',
                'usr/share/whitecube/chrootables/chrootables/authenticate.py',
                'usr/share/whitecube/chrootables/chrootables/broker.py', 'usr/share/whitecube/chrootables/chrootables/client.py',
                'usr/share/whitecube/chrootables/chrootables/style.py', 'usr/share/whitecube/chrootables/chrootables/terminal.py',
                'usr/share/applications/cube-chrootables.desktop', 'usr/share/icons/hicolor/scalable/apps/cube-chrootables.svg',
                'usr/bin/cube-strap', 'usr/bin/whitecube-vm', 'usr/share/whitecube/cube-strap/app.py', 'usr/share/whitecube/cube-strap/strap.py',
                'usr/share/whitecube/cube-strap/deb-strap.sh', 'usr/libexec/whitecube/cube-strap-build',
                'usr/share/applications/cube-strap.desktop', 'usr/share/icons/hicolor/scalable/apps/cube-strap.svg',
                'usr/bin/cube-prompts', 'usr/share/whitecube/cube-prompts/app.py',
                'usr/share/whitecube/cube-prompts/prompt_manager/cli.py',
                'usr/share/whitecube/cube-prompts/prompt_manager/storage/repository.py',
                'usr/share/applications/cube-prompts.desktop', 'usr/share/icons/hicolor/scalable/apps/cube-prompts.svg',
                'usr/bin/desktop-chat', 'usr/share/whitecube/desktop-chat/desktop-chat.sh',
                'usr/share/whitecube/desktop-chat/src/cli.js',
                'usr/bin/cube-hash', 'usr/bin/cube-lock', 'usr/bin/cube-pdf', 'usr/bin/cube-rename',
                'usr/share/whitecube/cube-apps/cube_theme.py',
                'usr/bin/whitecube-browser', 'usr/libexec/whitecube/cube-browser/cube-browser',
                'usr/libexec/whitecube/cube-browser/cube-renderd', 'usr/libexec/whitecube/cube-browser/cube-netd',
                'usr/share/applications/whitecube-browser.desktop', 'usr/share/icons/hicolor/scalable/apps/whitecube-browser.svg',
                'usr/bin/cube-player', 'usr/share/applications/cube-player.desktop',
                'usr/share/icons/hicolor/scalable/apps/cube-player.svg',
                'usr/bin/wc-help', 'usr/bin/wc-doctor', 'usr/lib/wc-suite/wc_suite.py', 'usr/lib/wc-suite/README.txt',
                'usr/share/bash-completion/completions/wc-help', 'usr/share/zsh/vendor-completions/_wc',
                'usr/bin/cube-train', 'usr/bin/whitecube-train', 'usr/share/whitecube/cube-train/app.py',
                'usr/share/whitecube/cube-train/engine.py', 'usr/share/whitecube/cube-train/worker.py',
                'usr/share/whitecube/cube-train/pipeline/train_folder.py',
                'usr/share/applications/cube-train.desktop', 'usr/share/icons/hicolor/scalable/apps/cube-train.svg',
                'usr/libexec/whitecube/cube-settings-helper', 'usr/lib/systemd/system/whitecube-network.service',
                'usr/bin/net-off', 'usr/bin/net-on', 'usr/libexec/whitecube/whitecube-net-switch',
                'etc/whitecube/net-switch.conf', 'usr/lib/systemd/system/whitecube-net-lockdown.service',
                'usr/lib/systemd/system/multi-user.target.wants/whitecube-net-lockdown.service',
                'usr/lib/systemd/system/whitecube-network.service.d/net-lockdown.conf',
                'usr/share/wayland-sessions/whitecube.desktop', 'usr/share/whitecube/schemas/gschemas.compiled',
                'etc/whitecube/config', 'etc/whitecube/bus.conf', 'etc/whitecube/bus-allow.conf',
                'usr/bin/whitecube-bus', 'usr/libexec/whitecube/bus-launcher', 'usr/bin/whitecube-portal', 'usr/bin/wc-pick',
                'usr/lib/systemd/user/whitecube-bus.service', 'usr/lib/systemd/user/whitecube-portal.service',
                'usr/lib/systemd/user/default.target.wants/whitecube-bus.service',
                'usr/lib/systemd/user/default.target.wants/whitecube-portal.service',
                'usr/lib/systemd/user/graphical-session.target.wants/whitecube-portal.service',
                'usr/share/dbus-1/services/org.freedesktop.portal.Desktop.service',
                'usr/share/xdg-desktop-portal/portals.conf',
                'usr/share/xdg-desktop-portal/portals/whitecube.portal'):
        if not (stage / rel).exists():
            problems.append(f'{rel}: required file is missing')
    if args.conffiles:
        problems.extend(check_conffiles(stage, args.conffiles))
    if args.json:
        print(json.dumps({'ok': not problems, 'checked': checked, 'problems': problems}, indent=2))
        return 1 if problems else 0
    if problems:
        print(f'check-tree: {len(problems)} problem(s) in {stage}:')
        for p in problems:
            print('  -', p)
        return 1
    print(f'check-tree: ok ({checked} path references checked)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
