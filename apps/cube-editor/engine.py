#!/usr/bin/env python3
"""Cube Editor's project and process API. Apache-2.0.

ISO workflow informed by Cubic, Copyright 2015, 2020 PJ Singh.
The original sources and copyright notices are retained in upstream/.
This module never needs root; privileged filesystem work lives in worker.py.
"""
from __future__ import annotations

import argparse
from collections import deque
import contextlib
import copy
import datetime as dt
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
import uuid

# Standalone launchers use isolated Python; allow only sibling application modules.
sys.path.insert(0, str(Path(__file__).resolve().parent))
VERSION = '0.7.1'
DEFAULT_PROJECTS = Path.home() / "cubic/work"
DEFAULT_OUTPUT = Path.home() / "cubic/complete"
DEFAULT_SOURCE = Path.home() / "cubic/iso/lubuntu-26.04.1-desktop-amd64.iso"
WORKER = Path(__file__).resolve().with_name("worker.py")
REQUIRED = {"xorriso": "Read and replay ISO boot records", "unsquashfs": "Extract live filesystems",
            "mksquashfs": "Rebuild live filesystems", "sudo": "Authenticate filesystem operations",
            "unshare": "Keep mounts private",
            "chroot": "Run commands inside the image", "mount": "Private guest mounts"}
OPTIONAL = {"qemu-system-x86_64": "Boot-test the completed ISO", "qemu-img": "Create installer test disks", "dpkg-deb": "Inspect local .deb packages"}
TERMINALS = ('foot', 'qterminal', 'gnome-terminal', 'ptyxis', 'konsole', 'xfce4-terminal', 'alacritty', 'kitty', 'xterm')
MAX_JSON_BYTES = 1024 * 1024
RECIPES = (
    ('Developer kit', 'Git, build tools, Python and curl.', ['git', 'build-essential', 'python3', 'python3-venv', 'curl'], []),
    ('Media workstation', 'VLC, GIMP and a complete audio stack.', ['vlc', 'gimp', 'pipewire', 'wireplumber'], []),
    ('Recovery image', 'Disk rescue, partitioning and diagnostics.', ['gddrescue', 'testdisk', 'gparted', 'smartmontools'], []),
    ('Network toolbox', 'Inspect connections and solve network problems.', ['nmap', 'tcpdump', 'dnsutils', 'traceroute'], []),
    ('Small & clean', 'Clear downloaded packages before rebuilding.', [], ['apt-get clean']),
    ('Daily essentials', 'Editor, archive tools and a terminal multiplexer.', ['nano', 'unzip', 'zip', 'tmux'], []),
)


class CubeError(RuntimeError):
    pass


class Cancelled(CubeError):
    pass


def read_bounded_bytes(path, max_bytes=MAX_JSON_BYTES, label='file'):
    """Read a bounded regular file without blocking on FIFOs or special files."""
    target = Path(path).expanduser()
    flags = os.O_RDONLY | os.O_CLOEXEC | getattr(os, 'O_NONBLOCK', 0)
    try:
        fd = os.open(target, flags)
    except OSError as error:
        raise CubeError(f'Cannot read {label}: {error}') from error
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise CubeError(f'Cannot read {label}: not a regular file')
        if info.st_size > max_bytes:
            raise CubeError(f'Cannot read {label}: exceeds {max_bytes} byte limit')
        chunks = []
        remaining = max_bytes + 1
        while remaining > 0:
            chunk = os.read(fd, min(65536, remaining))
            if not chunk:
                break
            chunks.append(chunk)
            remaining -= len(chunk)
    finally:
        os.close(fd)
    payload = b''.join(chunks)
    if len(payload) > max_bytes:
        raise CubeError(f'Cannot read {label}: exceeds {max_bytes} byte limit')
    return payload


def read_bounded_json(path, max_bytes=MAX_JSON_BYTES, label='JSON file'):
    """Read a bounded regular UTF-8 JSON file without blocking on FIFOs or special files."""
    payload = read_bounded_bytes(path, max_bytes=max_bytes, label=label)
    try:
        return json.loads(payload.decode('utf-8'))
    except (UnicodeDecodeError, ValueError) as error:
        raise CubeError(f'Cannot read {label}: {error}') from error


def utcnow():
    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds")


def atomic_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix="." + path.name, dir=path.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            json.dump(value, stream, indent=2, ensure_ascii=False)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def atomic_text(path, contents):
    """Replace a metadata file without following an existing leaf symlink."""
    path = Path(path)
    fd, temporary = tempfile.mkstemp(prefix="." + path.name, dir=path.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            stream.write(contents)
            stream.flush()
            os.fsync(stream.fileno())
        os.chmod(temporary, 0o644)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def dependencies():
    result = [{"name": name, "purpose": purpose, "available": bool(shutil.which(name)), "required": required}
              for required, mapping in ((True, REQUIRED), (False, OPTIONAL)) for name, purpose in mapping.items()]
    try:
        terminal = terminal_command(['true'])[0]
        result.append({'name': Path(terminal).name, 'purpose': 'Interactive terminal and authentication',
                       'available': True, 'required': True})
    except CubeError as error:
        result.append({'name': 'terminal', 'purpose': str(error), 'available': False, 'required': True})
    return result


def terminal_command(command, title='Cube Editor'):
    """Select a terminal that stays attached to its child, preserving argv boundaries.

    Foot needs Wayland; LXQt, GNOME, KDE and Xfce terminals also support X11.
    Server-based terminals need explicit wait/separate flags for job monitoring.
    The override is one supported executable (or 'builtin' when Vte 3.91 is
    available), never a shell expression.
    """
    override = os.environ.get('CUBE_EDITOR_TERMINAL', '')
    if override == 'builtin':
        try:
            from cube_terminal import builtin_available
        except ImportError as exc:
            raise CubeError(f'CUBE_EDITOR_TERMINAL=builtin unavailable: {exc}') from exc
        if not builtin_available():
            raise CubeError('CUBE_EDITOR_TERMINAL=builtin requires python3-gi and gir1.2-vte-3.91')
        return ['__CUBE_TERMINAL__', title] + list(command)
    candidates = [override] if override else list(TERMINALS) + ['x-terminal-emulator']
    for candidate in candidates:
        executable = shutil.which(candidate)
        if not executable:
            continue
        name = Path(executable).name
        if name == 'x-terminal-emulator':
            name = Path(executable).resolve().name
        if name not in TERMINALS:
            continue
        if name == 'foot' and not os.environ.get('WAYLAND_DISPLAY'):
            continue
        prefixes = {
            'foot': [executable, '--title', title],
            'qterminal': [executable, '-e'],
            'gnome-terminal': [executable, '--wait', '--title', title, '--'],
            'ptyxis': [executable, '--standalone', '--title', title, '--'],
            'konsole': [executable, '--separate', '-p', 'tabtitle=' + title, '-e'],
            'xfce4-terminal': [executable, '--disable-server', '--title', title, '--execute'],
            'alacritty': [executable, '-T', title, '-e'],
            'kitty': [executable, '--title', title, '--'],
            'xterm': [executable, '-T', title, '-e'],
        }
        return prefixes[name] + list(command)
    if override:
        raise CubeError('CUBE_EDITOR_TERMINAL must name an installed supported terminal: ' + ', '.join(TERMINALS)
                        + '. Foot also requires a Wayland session.')
    raise CubeError('Install QTerminal, GNOME Terminal, Ptyxis, Konsole, Xfce Terminal, Alacritty, Kitty, xterm, '
                    'or Foot (Wayland) to authenticate image operations.')


def run_cube_terminal(command, title='Cube Editor'):
    """Run command in the built-in GTK4/VTE terminal. Blocks until exit."""
    try:
        from cube_terminal import run_in_terminal
    except ImportError as exc:
        raise CubeError(f'Built-in terminal unavailable: {exc}. Install python3-gi and gir1.2-vte-3.91') from exc
    return run_in_terminal(command, title)


def package_list(value):
    if value is not None and not isinstance(value, (str, list, tuple)):
        raise CubeError('Packages must be text or a list of package names')
    items = value.split() if isinstance(value, str) else list(value or [])
    for package in items:
        if not isinstance(package, str) or not re.fullmatch(r"[a-z0-9][a-z0-9+.-]*(?::[a-z0-9_-]+)?(?:=[A-Za-z0-9.+:~_-]+)?", package):
            raise CubeError(f"Invalid package name: {package!r}")
    return items


def sha256_file(path, callback=lambda done, total: None):
    digest = hashlib.sha256()
    before = Path(path).stat()
    size = before.st_size
    done = 0
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(4 * 1024 * 1024), b''):
            digest.update(block)
            done += len(block)
            callback(done, size)
    after = Path(path).stat()
    if (before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns, after.st_ctime_ns):
        raise CubeError('File changed while hashing; try again')
    return digest.hexdigest()


def recipe_scripts(recipe):
    """Keep legacy command arrays while supporting one complete Bash script."""
    commands = recipe.get('commands', [])
    if isinstance(commands, str):
        commands = [commands]
    if not isinstance(commands, list) or any(not isinstance(c, str) for c in commands):
        raise CubeError('Custom commands must be text')
    script = recipe.get('script', '')
    if not isinstance(script, str):
        raise CubeError('The script must be text')
    return [c for c in commands + [script] if c.strip()]


def package_base(name):
    """Strip version pin and architecture qualifier from a validated package spec."""
    return name.split('=')[0].split(':')[0]


def validate_recipe(recipe, root=None, check_files=False):
    if not isinstance(recipe, dict):
        raise CubeError('A recipe must be a JSON object')
    install = package_list(recipe.get('install_packages', []))
    remove = package_list(recipe.get('remove_packages', []))
    if {package_base(p) for p in install} & {package_base(p) for p in remove}:
        raise CubeError('A package cannot be installed and removed in the same recipe')
    recipe_scripts(recipe)
    payloads = recipe.get('payloads', [])
    if not isinstance(payloads, list):
        raise CubeError('Payloads must be a list')
    destinations = set()
    missing = []
    for item in payloads:
        if not isinstance(item, dict):
            raise CubeError('Each payload needs a source and destination')
        destination = item.get('destination', '')
        if not isinstance(destination, str):
            raise CubeError('Payload destination must be text')
        target = guest_destination(root or Path('/nonexistent-cube-root'), destination)
        normalized = str(target)
        if normalized in destinations:
            raise CubeError(f'Duplicate payload destination: {destination}')
        destinations.add(normalized)
        if item.get('overwrite', 'replace') not in ('replace', 'skip', 'error'):
            raise CubeError('Payload overwrite policy must be replace, skip or error')
        source = item.get('source', '')
        if not isinstance(source, str) or not source or not Path(source).expanduser().is_absolute():
            raise CubeError('Payload source must be an absolute local path')
        if not Path(source).expanduser().exists():
            missing.append(source)
    desktop = recipe.get('desktop_deb', '')
    if not isinstance(desktop, str):
        raise CubeError('Desktop package must be a local path')
    if desktop and (not Path(desktop).expanduser().is_absolute() or Path(desktop).suffix != '.deb'):
        raise CubeError('Desktop package must be an absolute .deb path')
    if desktop and not Path(desktop).expanduser().is_file():
        missing.append(desktop)
    if check_files and missing:
        raise CubeError('Missing local files: ' + ', '.join(missing))
    return missing


def build_resources(data):
    def integer(key, default, low, high):
        value = data.get(key, default)
        if isinstance(value, bool) or not isinstance(value, int) or not low <= value <= high:
            raise CubeError(f'{key} must be an integer between {low} and {high}')
        return value
    compression = data.get('compression', 'xz')
    if compression not in ('xz', 'zstd', 'gzip', 'lz4', 'lzo'):
        raise CubeError('Choose a supported squashfs compression')
    processors = integer('processors', 2, 1, 256)
    memory = integer('memory_mb', 1024, 128, 262144)
    level = integer('compression_level', 0, 0, 22)
    maxima = {'zstd': 22, 'gzip': 9}
    if level and (compression not in maxima or level > maxima[compression]):
        raise CubeError('Compression level is supported for gzip (1–9) and zstd (1–22); use 0 for other compressors')
    return ['-processors', str(processors), '-mem', str(memory) + 'M'] + (['-Xcompression-level', str(level)] if level else [])


def tree_size(path):
    """Count allocated bytes without following links or crossing mount points."""
    path = Path(path)
    if not path.exists():
        return 0
    device = path.stat().st_dev
    total = 0
    for parent, directories, files in os.walk(path, followlinks=False):
        directories[:] = [d for d in directories if (Path(parent) / d).lstat().st_dev == device]
        for name in directories + files:
            info = (Path(parent) / name).lstat()
            total += info.st_blocks * 512
    return total


def storage_preflight(project, action):
    """Conservative estimates, grouped by actual filesystem to avoid double counting free space."""
    source_size = project.data.get('source_size', 0)
    root_size = tree_size(project.rootfs)
    iso_size = tree_size(project.iso_tree)
    reserve = 512 * 1024 ** 2
    requests = []
    if action == 'extract':
        requests = [(project.directory, source_size * 10 + reserve, 'ISO tree, expanded layers and editable root')]
    elif action == 'build':
        requests = [(project.directory, root_size * 2 + reserve, 'Live and installer compression staging'),
                    (project.output_path.parent, source_size + iso_size + root_size * 2 + reserve, 'Verified source copy, ISO export and staging')]
    elif action in ('snapshot', 'customize', 'terminal', 'restore'):
        if action in ('snapshot', 'restore') or project.data.get('auto_snapshot', True):
            if action == 'restore':
                root_size = tree_size(project.directory / 'restore-point/rootfs')
                iso_size = tree_size(project.directory / 'restore-point/iso')
            requests = [(project.directory, root_size + iso_size + reserve, 'Restore point or restore staging')]
    grouped = {}
    for destination, needed, reason in requests:
        existing = destination
        while not existing.exists():
            existing = existing.parent
        info = existing.stat()
        group = grouped.setdefault(info.st_dev, {'path': str(existing), 'required_bytes': 0,
                                                 'free_bytes': shutil.disk_usage(existing).free, 'reasons': []})
        group['required_bytes'] += needed
        group['reasons'].append(reason)
    checks = list(grouped.values())
    for check in checks:
        check['sufficient'] = check['free_bytes'] >= check['required_bytes']
    return {'action': action, 'estimated': True, 'checks': checks, 'sufficient': all(c['sufficient'] for c in checks)}


def recovery_report(project):
    state = project.data.get('state', 'new')
    interrupted = state in ('extracting', 'customizing', 'terminal', 'building', 'snapshotting', 'restoring', 'error', 'cancelled')
    extracted = (project.directory / '.extracted').is_file() and project.rootfs.is_dir()
    staging = [str(p) for p in project.iso_tree.rglob('.*.building')] if project.iso_tree.is_dir() else []
    output = project.output_path
    if output.with_name('.' + output.name + '.building').exists():
        staging.append(str(output.with_name('.' + output.name + '.building')))
    # Shared output directories can contain another project's active export.
    # Report unique publication staging separately from recoverable project files.
    output_staging = [str(path) for path in output.parent.glob('.' + output.name + '.*.building')]
    backups = [str(project.directory / name) for name in ('.backup-etc-resolv.conf', '.backup-usr-sbin-policy-rc.d', '.guest-environment.json')
               if (project.directory / name).exists() or (project.directory / name).is_symlink()]
    try:
        project.check_available()
        active = False
    except CubeError:
        active = True
    return {'state': state, 'active_operation': active, 'interrupted': interrupted and not active, 'extracted': extracted, 'staging': staging,
            'output_staging': output_staging, 'output_staging_note': 'Shared publication staging requires review; it may belong to another active project.' if output_staging else '',
            'environment_backups': backups, 'pending_whiteouts': (project.directory / '.whiteouts.json').exists(),
            'restore_available': (project.directory / 'restore-point/manifest.json').is_file(),
            'recommendation': ('Restore the saved point or retry the failed operation after reviewing Activity.' if extracted else
                               'Quarantine partial extraction with Recover project, then extract again.'),
            'last_error': project.data.get('last_error', '')}


def export_recipe(project, path):
    recipe = project.data.get('recipe', {})
    validate_recipe(recipe)
    atomic_json(path, {'format': 'cube-editor-recipe', 'version': 1, 'recipe': recipe})


def import_recipe(path):
    value = read_bounded_json(path, label='recipe')
    if not isinstance(value, dict) or value.get('format') != 'cube-editor-recipe' or value.get('version') != 1:
        raise CubeError('Unsupported recipe format')
    recipe = value.get('recipe')
    missing = validate_recipe(recipe)
    return normalize_recipe(recipe), missing


def normalize_recipe(recipe):
    """Accept the portable text form, but keep package lists canonical in memory."""
    validate_recipe(recipe)
    result = copy.deepcopy(recipe)
    for key in ('install_packages', 'remove_packages'):
        if key in result:
            result[key] = package_list(result[key])
    return result


def normalize_project(data):
    """Validate persisted structure without requiring external inputs to exist."""
    if not isinstance(data, dict) or type(data.get('schema')) is not int or data['schema'] != 1:
        raise CubeError('This project uses an unsupported schema')
    result = copy.deepcopy(data)

    def text_field(value, key, required=False):
        if key not in value or not isinstance(value[key], str) or '\0' in value[key]:
            raise CubeError(f'Project field {key!r} must be text')
        if required and not value[key].strip():
            raise CubeError(f'Project field {key!r} cannot be empty')

    for key in ('id', 'name', 'source_iso', 'output_dir'):
        text_field(result, key, required=True)
    for key in ('source_iso', 'output_dir'):
        if not Path(result[key]).expanduser().is_absolute():
            raise CubeError(f'Project field {key!r} must be an absolute path')
    for key in ('source_size', 'source_mtime_ns'):
        if type(result.get(key)) is not int or (key == 'source_size' and result[key] < 0):
            raise CubeError(f'Project field {key!r} must be an integer' + (' at least zero' if key == 'source_size' else ''))
    defaults = {'created_at': '', 'updated_at': '', 'output_name': 'cube-editor.iso',
                'volume_id': 'CUBE_EDITOR', 'compression': 'xz', 'state': 'new',
                'squashfs_path': '', 'last_error': '', 'source_sha256': '',
                'source_expected_sha256': '', 'source_verified_at': '',
                'processors': 2, 'memory_mb': 1024, 'compression_level': 0,
                'auto_snapshot': True, 'inspection': {}, 'recipe': {},
                'last_build': {}, 'releases': [], 'release_checks': []}
    for key, default in defaults.items():
        result.setdefault(key, default)
        if isinstance(default, str):
            text_field(result, key)
    name = result['output_name']
    if Path(name).name != name or not name.lower().endswith('.iso'):
        raise CubeError('Output name must be an ISO filename without directory components')
    if type(result['auto_snapshot']) is not bool:
        raise CubeError('Project field auto_snapshot must be true or false')
    build_resources(result)
    result['recipe'] = normalize_recipe(result['recipe'])
    inspection = result['inspection']
    if not isinstance(inspection, dict):
        raise CubeError('Project inspection must be an object')
    for key in ('squashfs_paths', 'layer_chain', 'warnings', 'kernel_paths', 'boot_image_paths'):
        if key in inspection and (not isinstance(inspection[key], list) or any(not isinstance(item, str) for item in inspection[key])):
            raise CubeError(f'Project inspection {key!r} must be a list of text values')
    for key in ('volume_id', 'squashfs_path', 'boot_catalog'):
        if key in inspection:
            text_field(inspection, key)
    for key in ('layers', 'can_rebuild', 'bootable', 'bios', 'uefi', 'extracted'):
        if key in inspection and type(inspection[key]) is not bool:
            raise CubeError(f'Project inspection {key!r} must be true or false')
    if 'size_bytes' in inspection and (type(inspection['size_bytes']) is not int or inspection['size_bytes'] < 0):
        raise CubeError('Project inspection size_bytes must be a nonnegative integer')

    def release(value, label):
        if not isinstance(value, dict):
            raise CubeError(f'Project {label} must be an object')
        for key in ('path', 'sha256', 'completed_at', 'source_iso', 'source_sha256', 'volume_id', 'compression'):
            if key in value:
                text_field(value, key)
        if 'size_bytes' in value and (type(value['size_bytes']) is not int or value['size_bytes'] < 0):
            raise CubeError(f'Project {label} size_bytes must be a nonnegative integer')
        if 'recipe' in value:
            value['recipe'] = normalize_recipe(value['recipe'])
        build_resources(value)

    release(result['last_build'], 'last_build')
    if not isinstance(result['releases'], list):
        raise CubeError('Project releases must be a list')
    for item in result['releases']:
        release(item, 'release')
    if not isinstance(result['release_checks'], list):
        raise CubeError('Project release_checks must be a list')
    for check in result['release_checks']:
        if not isinstance(check, dict):
            raise CubeError('Each project release check must be an object')
        for key in ('kind', 'outcome', 'path', 'sha256', 'checked_at'):
            text_field(check, key, required=True)
        check.setdefault('note', '')
        text_field(check, 'note')
        if check['kind'] not in ('checksum', 'BIOS live', 'UEFI live', 'BIOS installer', 'UEFI installer'):
            raise CubeError('Unknown project release check kind')
        if check['outcome'] not in ('passed', 'failed', 'not tested'):
            raise CubeError('Unknown project release check outcome')
    return result


def guest_destination(root, destination):
    """Resolve a guest path without following a symlink outside the image."""
    root = Path(root).resolve()
    parts = Path(destination).parts
    if not destination.startswith("/") or ".." in parts or destination == "/":
        raise CubeError("Choose an absolute destination inside the image, such as /etc/example.conf")
    current = root
    for part in parts[1:]:
        current = current / part
        if current.is_symlink():
            raise CubeError(f"Payload destination crosses a symlink: {destination}")
    if not current.is_relative_to(root):
        raise CubeError("Payload destination escapes the image")
    return current


class Project:
    def __init__(self, directory, data):
        self.directory = Path(directory).expanduser().resolve()
        self.data = normalize_project(data)
        self._mutex = threading.RLock()
        self._lock_depth = 0

    @classmethod
    def create(cls, source_iso, name="My Cube", base_dir=DEFAULT_PROJECTS, output_dir=DEFAULT_OUTPUT):
        source = Path(source_iso).expanduser().resolve()
        if not source.is_file():
            raise CubeError(f"Source ISO does not exist: {source}")
        base = Path(base_dir).expanduser().resolve()
        base.mkdir(parents=True, exist_ok=True)
        slug = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")[:48] or "cube"
        directory = base / (slug + "-" + dt.datetime.now().strftime("%Y%m%d-%H%M%S") + "-" + uuid.uuid4().hex[:6])
        directory.mkdir(mode=0o700)
        data = {"schema": 1, "id": uuid.uuid4().hex, "name": name.strip() or "My Cube",
                "created_at": utcnow(), "updated_at": utcnow(), "source_iso": str(source),
                "source_size": source.stat().st_size, "source_mtime_ns": source.stat().st_mtime_ns,
                "output_dir": str(Path(output_dir).expanduser().resolve()), "output_name": slug + ".iso",
                "volume_id": "CUBE_EDITOR", "compression": "xz", "state": "new", "squashfs_path": "",
                "inspection": {}, "recipe": {"install_packages": [], "remove_packages": [],
                    "commands": [], "payloads": [], "desktop_deb": ""}, "last_error": "", "last_build": {}}
        project = cls(directory, data)
        project.save()
        project.remember()
        return project

    @classmethod
    def load(cls, path):
        directory = Path(path).expanduser()
        if directory.name == "cube-editor.json":
            directory = directory.parent
        return cls(directory, cls._read(directory / 'cube-editor.json'))

    @staticmethod
    def _read(path):
        return normalize_project(read_bounded_json(path, max_bytes=4 * MAX_JSON_BYTES, label=f'project {path}'))

    def save(self, **updates):
        with self.lock():
            current = normalize_project({**self.data, **updates, 'updated_at': utcnow()})
            atomic_json(self.directory / "cube-editor.json", current)
            self.data = current
        return self

    def remember(self):
        path = recent_path()
        recent = recent_projects(raw=True)
        recent = [str(self.directory)] + [p for p in recent if p != str(self.directory)]
        atomic_json(path, recent[:30])

    @property
    def rootfs(self):
        return self.directory / "rootfs"

    @property
    def iso_tree(self):
        return self.directory / "iso"

    @property
    def output_path(self):
        name = self.data.get("output_name", "cube-editor.iso")
        if Path(name).name != name or not name.lower().endswith(".iso"):
            raise CubeError("Output name must be an ISO filename without directory components")
        output = Path(self.data["output_dir"]).expanduser().resolve() / name
        if output == Path(self.data["source_iso"]).resolve():
            raise CubeError("The output cannot overwrite your source ISO")
        if any(output.is_relative_to(self.directory / part) for part in ('rootfs', 'iso', 'layers', 'restore-point')):
            raise CubeError('Place releases outside the editable image and restore point')
        return output

    @contextlib.contextmanager
    def lock(self):
        """Serialize threads and processes, refreshing data at transaction entry."""
        with self._mutex:
            if self._lock_depth:
                self._lock_depth += 1
                try:
                    yield
                finally:
                    self._lock_depth -= 1
                return
            with (self.directory / ".operation.lock").open("a+") as stream:
                try:
                    fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError as error:
                    raise CubeError("Another operation is already using this project") from error
                try:
                    path = self.directory / 'cube-editor.json'
                    if path.exists():
                        self.data = self._read(path)
                    self._lock_depth = 1
                    yield
                finally:
                    self._lock_depth = 0
                    fcntl.flock(stream, fcntl.LOCK_UN)

    def check_available(self):
        with self.lock():
            return True


def config_dir():
    """Return cube-editor's user config directory, honoring XDG_CONFIG_HOME."""
    xdg = os.environ.get('XDG_CONFIG_HOME', '').strip()
    if xdg:
        base = Path(xdg).expanduser()
        if base.is_absolute():
            return base / 'cube-editor'
    return Path.home() / '.config/cube-editor'


def recent_path():
    return config_dir() / 'recent.json'


def recent_projects(raw=False):
    try:
        entries = read_bounded_json(recent_path(), label='recent projects')
    except (OSError, ValueError, CubeError):
        entries = []
    if not isinstance(entries, list):
        entries = []
    paths = [p for p in entries if isinstance(p, str) and (Path(p) / "cube-editor.json").is_file()]
    if raw:
        return paths
    projects = []
    for path in paths:
        try:
            project = Project.load(path)
            projects.append({**project.data, "directory": str(project.directory)})
        except (OSError, ValueError, CubeError):
            continue
    return projects


def forget_recent(directory):
    """Remove a project directory from the recent-projects index without deleting files."""
    target = str(Path(directory).expanduser())
    try:
        resolved = str(Path(directory).expanduser().resolve())
    except OSError:
        resolved = target
    recent = [p for p in recent_projects(raw=True) if p not in (target, resolved)]
    atomic_json(recent_path(), recent[:30])


def discover_desktop_debs():
    """Find locally built whitecube-desktop .deb packages, newest first."""
    candidates = []
    home = Path.home()
    roots = [
        home / 'Projects/whitecube/packaging/out',
        home / 'whitecube/packaging/out',
        home / 'Downloads',
    ]
    seen = set()
    for folder in roots:
        if not folder.is_dir():
            continue
        try:
            for item in folder.glob('whitecube-desktop_*.deb'):
                if not item.is_file() or item.is_symlink():
                    continue
                resolved = str(item.resolve())
                if resolved in seen:
                    continue
                seen.add(resolved)
                try:
                    mtime = item.stat().st_mtime_ns
                except OSError:
                    mtime = 0
                candidates.append((mtime, item))
        except OSError:
            continue
    candidates.sort(key=lambda pair: (pair[0], str(pair[1])), reverse=True)
    return [pair[1] for pair in candidates]


def inspect_deb(path):
    """Read Debian package metadata without installing or executing scripts."""
    deb = Path(path).expanduser()
    if not deb.is_file() or deb.suffix != '.deb':
        return None
    info = {'path': str(deb), 'size_bytes': deb.stat().st_size}
    if not shutil.which('dpkg-deb'):
        return info
    try:
        result = subprocess.run(
            ['dpkg-deb', '-f', str(deb), 'Package', 'Version', 'Architecture', 'Installed-Size'],
            capture_output=True, text=True, timeout=10)
        if result.returncode != 0:
            return None
        for line in result.stdout.splitlines():
            if ': ' in line:
                key, value = line.split(': ', 1)
                info[key.lower().replace('-', '_')] = value.strip()
        return info if info.get('package') else None
    except (OSError, subprocess.SubprocessError):
        return None


def _guest_read_text(root, relative_path, max_bytes=65536):
    """Resolve symlinks inside root and read a bounded regular UTF-8 guest file."""
    from kernel import guest_path
    try:
        resolved = guest_path(root, relative_path)
        raw = read_bounded_bytes(resolved, max_bytes=max_bytes, label=relative_path)
    except (CubeError, OSError):
        return None
    return raw.decode('utf-8', errors='replace')


def installed_packages(project):
    """Parse installed packages from an extracted guest root without root privileges."""
    raw = _guest_read_text(project.rootfs, '/var/lib/dpkg/status', max_bytes=64 * MAX_JSON_BYTES)
    if not raw:
        return []
    packages = []
    for paragraph in raw.split('\n\n'):
        if not paragraph.strip():
            continue
        fields = {}
        current_key = None
        for line in paragraph.splitlines():
            if line.startswith(' ') and current_key:
                continue
            if ': ' in line:
                key, value = line.split(': ', 1)
                current_key = key
                fields[key] = value.strip()
        if fields.get('Status') == 'install ok installed' and fields.get('Package'):
            try:
                size_kb = int(fields.get('Installed-Size', '0'))
            except ValueError:
                size_kb = 0
            packages.append({
                'name': fields['Package'],
                'version': fields.get('Version', ''),
                'arch': fields.get('Architecture', ''),
                'size_kb': size_kb,
                'summary': fields.get('Description', '').splitlines()[0] if fields.get('Description') else '',
            })
    packages.sort(key=lambda item: item['name'])
    return packages


def guest_summary(project):
    """Collect fast, read-only metadata about an extracted guest filesystem."""
    from kernel import guest_path
    root = project.rootfs
    summary = {
        'extracted': (project.directory / '.extracted').is_file() and root.is_dir(),
        'os_name': '',
        'codename': '',
        'hostname': '',
        'package_count': 0,
        'kernels': [],
        'installer': 'Live only',
        'restore_available': (project.directory / 'restore-point/manifest.json').is_file(),
    }
    if not summary['extracted']:
        return summary
    for candidate in ('/etc/os-release', '/usr/lib/os-release'):
        content = _guest_read_text(root, candidate, max_bytes=65536)
        if content:
            os_fields = {}
            for line in content.splitlines():
                if '=' in line and not line.lstrip().startswith('#'):
                    key, value = line.split('=', 1)
                    os_fields[key.strip()] = value.strip().strip('"').strip("'")
            summary['os_name'] = os_fields.get('PRETTY_NAME') or os_fields.get('NAME', '')
            summary['codename'] = os_fields.get('VERSION_CODENAME', '')
            if summary['os_name']:
                break
    hostname = _guest_read_text(root, '/etc/hostname', max_bytes=4096)
    if hostname is not None:
        summary['hostname'] = hostname.strip()
    summary['package_count'] = len(installed_packages(project))
    try:
        boot = guest_path(root, '/boot')
        if boot.is_dir():
            kernels = []
            for p in boot.glob('vmlinuz-*'):
                try:
                    resolved = guest_path(root, '/' + str(p.relative_to(root.resolve())))
                    if resolved.is_file():
                        kernels.append(p.name.removeprefix('vmlinuz-'))
                except (CubeError, OSError, ValueError):
                    continue
            summary['kernels'] = sorted(kernels)
    except (CubeError, OSError):
        pass
    for installer_path, installer_name in (
        ('/etc/calamares/settings.conf', 'Calamares'),
        ('/usr/bin/ubiquity', 'Ubiquity'),
        ('/snap/ubuntu-desktop-bootstrap', 'Ubuntu Desktop Bootstrap'),
    ):
        try:
            target = guest_path(root, installer_path)
            if target.exists():
                summary['installer'] = installer_name
                break
        except (CubeError, OSError):
            continue
    return summary


def check_script_syntax(script):
    """Run bash -n on a custom script without executing it; returns error text or None."""
    if not script or not script.strip():
        return None
    if not shutil.which('bash'):
        return None
    try:
        result = subprocess.run(['bash', '-n', '-s'], input=script, capture_output=True, text=True, timeout=5)
        if result.returncode != 0:
            lines = [line.strip() for line in (result.stderr or '').splitlines() if line.strip()]
            return lines[0] if lines else 'Bash syntax error'
        return None
    except (OSError, subprocess.SubprocessError):
        return None


def list_test_disks(project):
    """List existing qcow2 installer test disks in the project, newest first."""
    folder = project.directory / 'vm-tests'
    if not folder.is_dir() or folder.is_symlink():
        return []
    disks = []
    try:
        for item in folder.glob('*.qcow2'):
            if item.is_file() and not item.is_symlink():
                try:
                    mtime = item.stat().st_mtime_ns
                except OSError:
                    mtime = 0
                disks.append((mtime, item))
    except OSError:
        return []
    disks.sort(key=lambda pair: (pair[0], str(pair[1])), reverse=True)
    return [pair[1] for pair in disks]


def inspect_iso(source_iso, selected=""):
    source = Path(source_iso).expanduser().resolve()
    if not source.is_file():
        raise CubeError(f"Source ISO does not exist: {source}")
    try:
        result = subprocess.run(["xorriso", "-indev", str(source), "-pvd_info", "-report_el_torito", "plain",
            "-find", "/", "-name", "*.squashfs", "-exec", "echo"], capture_output=True, text=True, timeout=120)
    except FileNotFoundError as error:
        raise CubeError("Install xorriso to inspect ISO images") from error
    if result.returncode:
        raise CubeError(result.stderr.strip() or "xorriso could not read the ISO")
    text = result.stdout + "\n" + result.stderr
    paths = []
    for line in result.stdout.splitlines():
        if line.startswith("'"):
            try:
                path = shlex.split(line)[0]
            except (ValueError, IndexError):
                continue
            if path.endswith(".squashfs") and path.startswith(("/casper/", "/live/")):
                paths.append(path)
    paths = sorted(set(paths), key=lambda p: (p.count("."), len(p), p))
    if selected and selected not in paths:
        raise CubeError("The selected squashfs is not present in this ISO")
    # Alternative layers are only worth telling apart when they do not all stack.
    boots = paths[-1] if paths else ""
    if any(not boots.startswith(p.removesuffix("squashfs")) for p in paths):
        from layers import boot_layer
        boots = boot_layer(source, paths)
    chosen = selected or boots or (paths[-1] if paths else "")
    stem = chosen.removesuffix(".squashfs")
    chain = [p for p in paths if p == chosen or stem.startswith(p.removesuffix(".squashfs") + ".")]
    warnings = []
    if not paths:
        warnings.append("No Debian/Ubuntu live squashfs was found under /casper or /live.")
    if boots and chosen != boots:
        warnings.append(f"This ISO’s live session starts from {Path(boots).name}, not {Path(chosen).name}. "
                        "Changes to the selected layer may not appear in it.")
    elif paths and not boots:
        warnings.append("This ISO contains alternative live roots. Select the intended squashfs before extraction.")
    volume = re.search(r"Volume Id\s*:\s*(.+)", text)
    boot_paths = re.findall(r"El Torito img path\s*:\s*\d+\s+(/[^\n]+)", text)
    catalog = re.search(r"El Torito cat path\s*:\s*(/[^\n]+)", text)
    return {"volume_id": volume.group(1).strip() if volume else source.stem[:32], "size_bytes": source.stat().st_size,
            "squashfs_paths": paths, "squashfs_path": chosen, "layer_chain": chain, "layers": len(chain) > 1,
            "boot_layer": boots,
            "can_rebuild": bool(paths), "bootable": "El Torito boot img" in text,
            "bios": bool(re.search(r"El Torito boot img.*BIOS", text)),
            "uefi": bool(re.search(r"El Torito boot img.*UEFI", text)), "warnings": warnings, "kernel_paths": [],
            "extracted": False, "boot_image_paths": boot_paths, "boot_catalog": catalog.group(1).strip() if catalog else ""}


def worker_event(line):
    """Ignore damaged event records before passing values to controller or UI."""
    try:
        event = json.loads(line)
    except (ValueError, RecursionError):
        return None
    if not isinstance(event, dict) or not isinstance(event.get('type'), str) or not event['type']:
        return None
    for key in ('message', 'time', 'action'):
        if key in event and not isinstance(event[key], str):
            return None
    if event.get('job') is not None and not isinstance(event['job'], str):
        return None
    for key in ('success', 'cancelled'):
        if key in event and type(event[key]) is not bool:
            return None
    if event['type'] == 'finished' and type(event.get('success')) is not bool:
        return None
    for key in ('progress', 'fraction', 'elapsed_seconds', 'eta_seconds'):
        if key in event and event[key] is not None:
            if type(event[key]) not in (int, float):
                return None
            try:
                if not math.isfinite(event[key]):
                    return None
            except OverflowError:
                return None
    if 'pid' in event and (type(event['pid']) is not int or event['pid'] <= 0):
        return None
    return event


class Engine:
    def __init__(self, project, on_event=None):
        self.project = project
        self.on_event = on_event or (lambda event: None)
        self.process = None
        self._cancelled = threading.Event()
        self.job_id = uuid.uuid4().hex
        self._worker_started = False
        self._cancel_time = None
        self._interactive_worker = False

    def emit(self, event):
        self.on_event(event)

    def inspect_source(self):
        # Hold the lock throughout so the selected root cannot change underneath the inspection.
        with self.project.lock():
            result = inspect_iso(self.project.data["source_iso"], self.project.data.get("squashfs_path", ""))
            result["extracted"] = (self.project.directory / ".extracted").exists()
            if result["extracted"]:
                result["kernel_paths"] = [str(p.relative_to(self.project.rootfs)) for p in (self.project.rootfs / "boot").glob("vmlinuz*")]
            self.project.save(inspection=result, squashfs_path=result["squashfs_path"])
        return result

    def worker_command(self, action):
        if action not in ("extract", "customize", "terminal", "build", "snapshot", "restore", "recover", "packages"):
            raise CubeError(f"Unknown worker action: {action}")
        return terminal_command(["sudo", "--", "/usr/bin/python3", str(WORKER),
                                 "--project", str(self.project.directory), "--action", action,
                                 "--job", self.job_id], f"Cube Editor · {action.title()}")

    def extract_command(self):
        return self.worker_command("extract")

    def customize_command(self):
        return self.worker_command("customize")

    def terminal_command(self):
        return self.worker_command("terminal")

    def build_command(self):
        return self.worker_command("build")

    def plan(self, action):
        """Human-reviewable argv arrays; generating a plan changes no image."""
        p = self.project
        selected = p.data.get("squashfs_path") or "/casper/filesystem.squashfs"
        if action == "extract":
            commands = [["xorriso", "-osirrox", "on", "-indev", p.data["source_iso"], "-extract", "/", str(p.iso_tree)]]
            chain = p.data.get("inspection", {}).get("layer_chain", [selected])
            targets = []
            for index, squash in enumerate(chain):
                target = p.directory / "layers" / str(index) if len(chain) > 1 else p.rootfs
                targets.append(target)
                commands.append(["unsquashfs", '-percentage', "-processors", str(p.data.get('processors', 2)), "-d", str(target), str(p.iso_tree / squash.lstrip("/"))])
            if len(chain) > 1:
                commands += [["mount", "-t", "overlay", "overlay", "-o", "ro,lowerdir=" + ":".join(map(str, reversed(targets))), str(p.directory / "overlay")],
                             ["cp", "-a", str(p.directory / "overlay") + "/.", str(p.rootfs)]]
            return commands
        if action == "customize":
            recipe = p.data.get("recipe", {})
            commands = [['payload-copy', payload['source'], payload['destination'], payload.get('overwrite', 'replace')]
                        for payload in recipe.get('payloads', [])]
            if recipe.get('desktop_deb'):
                commands.append(['cp', recipe['desktop_deb'], str(p.rootfs / 'tmp/cube-editor-desktop.deb')])
            install = package_list(recipe.get("install_packages", []))
            remove = package_list(recipe.get("remove_packages", []))
            if install or recipe.get("desktop_deb"):
                commands.append(["chroot", str(p.rootfs), "/usr/bin/apt-get", "update"])
            if install:
                commands.append(["chroot", str(p.rootfs), "/usr/bin/apt-get", "install", "-y", "--", *install])
            if remove:
                commands.append(["chroot", str(p.rootfs), "/usr/bin/apt-get", "purge", "-y", "--", *remove])
            if recipe.get("desktop_deb"):
                commands.append(["chroot", str(p.rootfs), "/usr/bin/apt-get", "install", "-y", "/tmp/cube-editor-desktop.deb"])
            for command in recipe_scripts(recipe):
                commands.append(["chroot", str(p.rootfs), "/bin/bash", "-euc", command])
            return commands
        if action == "terminal":
            return [["chroot", str(p.rootfs), "/usr/bin/env", "TERM=xterm-256color", "/bin/bash", "--login"]]
        if action == "build":
            squash = p.iso_tree / selected.lstrip('/')
            staged_squash = squash.with_name('.' + squash.name + '.building')
            staging = p.output_path.with_name('.' + p.output_path.name + '.<unique>.building')
            staged_iso = staging / 'export' / p.output_path.name
            return [["mksquashfs", str(p.rootfs), str(staged_squash), '-percentage', "-noappend", "-comp", p.data.get("compression", "xz"), *build_resources(p.data), '-wildcards', '-e', 'proc/*', 'sys/*', 'dev/*', 'run/*', 'tmp/*'],
                    ["xorriso", "-indev", str(staging / 'source.iso'), "-outdev", str(staged_iso), "-boot_image", "any", "replay",
                     "-update_r", str(p.iso_tree), "/", "-volid", p.data.get("volume_id", "CUBE_EDITOR"), "-commit", "-end"]]
        raise CubeError(f"Unknown action: {action}")

    def detailed_plan(self, action):
        p = self.project
        steps = []
        if action in ('customize', 'terminal') and p.data.get('auto_snapshot', True):
            steps.append('Save a restore point of rootfs, ISO tree and recipe before making changes.')
        if action == 'customize':
            steps += ['Validate all packages and local files before applying payloads.',
                      'Mount private guest /dev, /proc, /sys and /run; temporarily configure DNS.',
                      'Copy payloads using each mapping’s overwrite policy; stage the desktop package.',
                      'Run package operations and complete Bash scripts; clean apt cache.',
                      'Remove the staged desktop package and unmount guest filesystems.']
        elif action == 'build':
            steps += ['Validate compression resources and check project/output storage.',
                      'Adapt recognized installer mappings, backing up original configurations.',
                      'For Ubuntu’s installer, combine the original installable layers with only your changes.',
                      'Refresh package manifests and filesystem size metadata.',
                      'Compress a clean installer root when required.',
                      'Add temporary deletion markers for the boot layer, compress it, then remove the markers.',
                      'Recompute ISO integrity manifests, excluding boot records.',
                      'Reserve the destination and create unique staging (shown as <unique> in the commands).',
                      'Copy and verify the source digest; replay BIOS/UEFI boot records from that read-only copy.',
                      'Hash the staged ISO, publish checksum/release sidecars and ISO without replacing existing files, append release history.']
        elif action == 'extract':
            steps += ['Verify the recorded source hash when available.', 'Extract the ISO and selected squashfs layers.',
                      'Compose layered roots in a private OverlayFS mount, then copy the merged root.',
                      'Record baseline paths and completion marker; unmount temporary filesystems.']
        return {'action': action, 'steps': steps, 'commands': self.plan(action),
                'storage': storage_preflight(p, action), 'dry_run': True}

    def verify_source(self, expected=''):
        expected = expected.strip().split()[0] if expected.strip() else ''
        if expected and not re.fullmatch('[a-fA-F0-9]{64}', expected):
            raise CubeError('Enter a SHA256 digest or checksum-file line')
        actual = sha256_file(self.project.data['source_iso'], lambda done, total:
                             self.emit({'type': 'progress', 'message': 'Hashing source ISO', 'progress': done / max(1, total)}))
        if expected and actual != expected.lower():
            raise CubeError('Source checksum mismatch')
        self.project.save(source_sha256=actual, source_verified_at=utcnow(), source_expected_sha256=expected.lower())
        return {'sha256': actual, 'matched_supplied_checksum': bool(expected)}

    def releases(self):
        history = list(self.project.data.get('releases', []))
        last = self.project.data.get('last_build', {})
        if last and not any(r.get('sha256') == last.get('sha256') and r.get('path') == last.get('path') for r in history):
            history.append(last)
        return history

    def record_check(self, kind, outcome, note='', path=None, expected_hash=None):
        if kind not in ('checksum', 'BIOS live', 'UEFI live', 'BIOS installer', 'UEFI installer'):
            raise CubeError('Unknown release check')
        if outcome not in ('passed', 'failed', 'not tested'):
            raise CubeError('Unknown test outcome')
        iso = Path(path) if path else self.project.output_path
        actual = sha256_file(iso)
        if expected_hash and actual != expected_hash:
            raise CubeError('ISO changed while recording the check; verify it again')
        return self._save_check(kind, outcome, note, iso, actual)

    def _save_check(self, kind, outcome, note, iso, actual):
        with self.project.lock():
            checks = list(self.project.data.get('release_checks', []))
            checks.append({'kind': kind, 'outcome': outcome, 'note': note, 'path': str(iso),
                           'sha256': actual, 'checked_at': utcnow()})
            self.project.save(release_checks=checks)
        return checks[-1]

    def _make_event_tailer(self, events):
        """Create an incremental events.jsonl reader handling truncation and rotation."""
        info = events.stat() if events.exists() else None
        offset = info.st_size if info else 0
        event_identity = (info.st_dev, info.st_ino) if info else None
        partial = ''
        terminal = None

        def tail(final=False):
            nonlocal offset, partial, terminal, event_identity
            try:
                with events.open(errors='replace') as stream:
                    stat_info = os.fstat(stream.fileno())
                    identity = (stat_info.st_dev, stat_info.st_ino)
                    if identity != event_identity or stat_info.st_size < offset:
                        offset, partial = 0, ''
                    event_identity = identity
                    stream.seek(offset)
                    chunk = stream.read()
                    offset = stream.tell()
            except FileNotFoundError:
                return terminal
            partial += chunk
            lines = partial.split('\n')
            partial = '' if final else lines.pop()
            for line in lines:
                event = worker_event(line)
                if event is None or event.get('job') not in (None, self.job_id):
                    continue
                if event['type'] == 'started':
                    self._worker_started = True
                if event['type'] == 'finished':
                    terminal = event
                self.emit(event)
            return terminal

        return tail

    def run(self, command):
        """Launch an argv array, following authenticated worker events."""
        if not isinstance(command, (tuple, list)) or not command or any(not isinstance(arg, str) for arg in command):
            raise CubeError("Commands must be argument arrays")

        if command[0] == '__CUBE_TERMINAL__':
            return self._run_cube_terminal(command[1:])

        self._cancelled.clear()
        self._worker_started = False
        self._cancel_time = None
        self._interactive_worker = Path(command[0]).name in (*TERMINALS, 'x-terminal-emulator') or str(WORKER) in command
        cancel_file = self.project.directory / ".cancel"
        cancel_file.unlink(missing_ok=True)
        tail_events = self._make_event_tailer(self.project.directory / "events.jsonl")
        self.emit({"type": "state", "message": "Starting interactive worker"})
        try:
            self.process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", start_new_session=True)
        except FileNotFoundError as error:
            raise CubeError(f"Required command is missing: {command[0]}") from error
        process = self.process
        output_lines = deque(maxlen=128)
        reader_errors = []
        reader = None
        terminal = None

        def read_output():
            try:
                for line in process.stdout:
                    output_lines.append(line[-4000:])
                    self.emit({"type": "log", "message": line.rstrip()})
            except Exception as error:
                reader_errors.append(error)

        try:
            reader = threading.Thread(target=read_output, daemon=True)
            reader.start()
            while process.poll() is None:
                terminal = tail_events()
                if reader_errors:
                    raise reader_errors[0]
                if self._cancelled.is_set() and not self._worker_started and self._cancel_time and time.monotonic() - self._cancel_time > 1:
                    with contextlib.suppress(ProcessLookupError, PermissionError):
                        os.killpg(process.pid, signal.SIGTERM)
                time.sleep(0.1)
            # The final event can arrive between the last tail and terminal exit.
            terminal = tail_events(final=True)
            reader.join(timeout=2)
            if reader_errors:
                raise reader_errors[0]
            code = process.returncode
        finally:
            if process.poll() is None:
                # Give an authenticated worker a chance to unwind guest mounts.
                with contextlib.suppress(OSError):
                    cancel_file.touch()
                if self._worker_started and self._interactive_worker:
                    with contextlib.suppress(subprocess.TimeoutExpired):
                        process.wait(timeout=3)
                if process.poll() is None:
                    with contextlib.suppress(ProcessLookupError, PermissionError):
                        os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        with contextlib.suppress(ProcessLookupError, PermissionError):
                            os.killpg(process.pid, signal.SIGKILL)
                        process.wait()
            if reader is not None and reader.ident is not None:
                reader.join(timeout=2)
                if reader.is_alive():
                    # A descendant may have inherited stdout after its parent exited.
                    with contextlib.suppress(ProcessLookupError, PermissionError):
                        os.killpg(process.pid, signal.SIGKILL)
                    reader.join(timeout=2)
            if process.stdout and (reader is None or not reader.is_alive()):
                process.stdout.close()
            self.process = None
        if self._cancelled.is_set() or (terminal and terminal.get("cancelled")):
            raise Cancelled("Operation cancelled. The original ISO is unchanged.")
        if terminal:
            if not terminal.get("success"):
                raise CubeError(terminal.get("message", "Worker failed"))
            return terminal
        if self._interactive_worker:
            raise CubeError("Worker did not finish. Authentication may have been cancelled, or the terminal closed. " + "".join(output_lines)[-1000:])
        if code:
            raise CubeError(f"Command exited with status {code}")
        return {"success": True, "returncode": code}

    def _run_cube_terminal(self, args):
        """Run command via opt-in built-in GTK4/VTE terminal."""
        if not args:
            raise CubeError("Missing terminal title")
        title = args[0]
        worker_command = args[1:]

        self._cancelled.clear()
        self._worker_started = False
        self._cancel_time = None
        self._interactive_worker = True
        cancel_file = self.project.directory / ".cancel"
        cancel_file.unlink(missing_ok=True)
        tail_events = self._make_event_tailer(self.project.directory / "events.jsonl")
        self.emit({"type": "state", "message": "Starting interactive worker"})

        terminal_result = {"event": None, "error": None}
        monitoring = threading.Event()
        monitoring.set()

        def monitor_events():
            try:
                while monitoring.is_set():
                    event = tail_events()
                    if event is not None:
                        terminal_result["event"] = event
                        monitoring.clear()
                        break
                    time.sleep(0.05)
            except Exception as exc:
                terminal_result["error"] = exc

        monitor_thread = threading.Thread(target=monitor_events, daemon=True)
        monitor_thread.start()

        try:
            from cube_terminal import run_in_terminal
            run_in_terminal(
                worker_command,
                title,
                cancel_event=self._cancelled,
                worker_started_cb=lambda: self._worker_started,
            )
        except Exception as exc:
            terminal_result["error"] = exc
        finally:
            monitoring.clear()
            monitor_thread.join(timeout=2)
            final_event = tail_events(final=True)
            if final_event is not None:
                terminal_result["event"] = final_event

        if terminal_result["error"]:
            raise CubeError(f"Terminal error: {terminal_result['error']}")

        terminal = terminal_result["event"]
        if self._cancelled.is_set() or (terminal and terminal.get("cancelled")):
            raise Cancelled("Operation cancelled. The original ISO is unchanged.")
        if terminal:
            if not terminal.get("success"):
                raise CubeError(terminal.get("message", "Worker failed"))
            return terminal
        raise CubeError("Worker did not finish. Authentication may have been cancelled, or the terminal closed.")

    def cancel(self):
        self._cancelled.set()
        self._cancel_time = time.monotonic()
        (self.project.directory / ".cancel").touch()
        # The privileged worker observes the file, terminates its process group,
        # and unwinds guest mounts before the terminal exits. No sudo kill is necessary.
        process = self.process
        if process and not self._interactive_worker:
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.killpg(process.pid, signal.SIGTERM)

    def qemu_command(self, memory=4096, uefi=False, disk=None, installed=False, iso=None):
        if isinstance(memory, bool) or not isinstance(memory, int):
            raise CubeError("QEMU memory must be an integer MB value")
        iso = Path(iso) if iso else self.project.output_path
        if not iso.is_file():
            raise CubeError("Build an ISO before opening the virtual machine")
        if ',' in str(iso):
            raise CubeError('QEMU ISO paths cannot contain commas')
        if not shutil.which("qemu-system-x86_64"):
            raise CubeError("Install qemu-system-x86 to test your image")
        command = ["qemu-system-x86_64", "-m", str(max(512, min(memory, 65536))), "-smp", "2",
                   "-boot", "d", "-cdrom", str(iso), "-nic", "user,model=virtio-net-pci", "-display", "gtk", "-snapshot"]
        if os.access("/dev/kvm", os.R_OK | os.W_OK):
            command += ["-enable-kvm", "-cpu", "host"]
        if uefi:
            firmware = next((p for p in (Path("/usr/share/OVMF/OVMF_CODE_4M.fd"), Path("/usr/share/OVMF/OVMF_CODE.fd")) if p.is_file()), None)
            if firmware is None:
                raise CubeError("Install ovmf for a UEFI boot test")
            variables = firmware.with_name(firmware.name.replace('CODE', 'VARS'))
            if not variables.is_file():
                raise CubeError('Matching OVMF variables template is missing')
            directory = self.project.directory / 'vm-tests'
            directory.mkdir(mode=0o700, exist_ok=True)
            nvram = Path(str(disk) + '.vars.fd') if disk else directory / ('live-' + uuid.uuid4().hex + '.vars.fd')
            if not nvram.exists():
                shutil.copyfile(variables, nvram)
            if ',' in str(nvram) or ',' in str(firmware):
                raise CubeError('QEMU firmware paths cannot contain commas')
            command += ['-drive', f'if=pflash,format=raw,readonly=on,file={firmware}',
                        '-drive', f'if=pflash,format=raw,file={nvram}']
        if disk:
            disk = Path(disk).resolve()
            if not disk.is_file():
                raise CubeError('Create a disposable test disk first')
            if ',' in str(disk):
                raise CubeError('QEMU disk paths cannot contain commas')
            command += ['-drive', f'file={disk},format=qcow2,if=virtio']
            command.remove('-snapshot')
            command[command.index('-boot') + 1] = 'c' if installed else 'd'
        return command

    def create_test_disk(self, size_gb=32):
        if not isinstance(size_gb, int) or not 8 <= size_gb <= 256:
            raise CubeError('Test disk size must be between 8 and 256 GB')
        if not shutil.which('qemu-img'):
            raise CubeError('Install qemu-utils to create an installer test disk')
        directory = self.project.directory / 'vm-tests'
        if directory.is_symlink():
            raise CubeError('VM test directory cannot be a symlink')
        directory.mkdir(mode=0o700, exist_ok=True)
        path = directory / (uuid.uuid4().hex + '.qcow2')
        subprocess.run(['qemu-img', 'create', '-f', 'qcow2', str(path), f'{size_gb}G'], check=True, capture_output=True)
        return path

    def verify_release(self, path=None, record=False):
        iso = Path(path) if path else self.project.output_path
        sidecar = Path(str(iso) + ".sha256")
        if not iso.is_file() or not sidecar.is_file():
            raise CubeError("The ISO and its SHA256 sidecar must both exist")
        fields = sidecar.read_text().split()
        if not fields or not re.fullmatch(r"[a-fA-F0-9]{64}", fields[0]):
            raise CubeError("The SHA256 sidecar is empty or malformed")
        expected = fields[0].lower()
        actual = sha256_file(iso, lambda done, total:
                             self.emit({'type': 'progress', 'message': 'Verifying release', 'progress': done / max(1, total)}))
        if record:
            self._save_check('checksum', 'passed' if actual == expected else 'failed', '', iso, actual)
        return {"success": actual == expected, "expected": expected, "actual": actual, "path": str(iso)}


def main(argv=None):
    parser = argparse.ArgumentParser(description="Cube Editor ISO workflow")
    parser.add_argument('--version', action='version', version=f'cube-editor {VERSION}')
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("dependencies")
    sub.add_parser("presets", help="List built-in customization recipe presets")
    sub.add_parser("recent", help="List valid recent projects")
    doctor = sub.add_parser('doctor', help='Check this workstation and an optional project')
    doctor.add_argument('project', nargs='?')
    doctor.add_argument('--strict', action='store_true', help='Fail on warnings as well as failures')
    report = sub.add_parser('report', help='Export an independently verified HTML release report')
    report.add_argument('project')
    report.add_argument('file', help='New .html report path')
    report.add_argument('--release', help='Release ISO path (defaults to project output)')
    inspect = sub.add_parser("inspect")
    inspect.add_argument("iso")
    create = sub.add_parser("create")
    create.add_argument("iso")
    create.add_argument("--name", default="My Cube")
    create.add_argument("--base-dir", default=str(DEFAULT_PROJECTS))
    create.add_argument("--output-dir", default=str(DEFAULT_OUTPUT))
    qemu_cmd = sub.add_parser("qemu-command", help="Preview the QEMU test command without launching a VM")
    qemu_cmd.add_argument("project")
    qemu_cmd.add_argument("--memory", type=int, default=4096)
    qemu_cmd.add_argument("--uefi", action="store_true")
    qemu_cmd.add_argument("--disk")
    qemu_cmd.add_argument("--installed", action="store_true")
    qemu_cmd.add_argument("--iso")
    guest_cmd = sub.add_parser("guest-info", help="Inspect extracted guest OS, kernels, installer and optional package list")
    guest_cmd.add_argument("project")
    guest_cmd.add_argument("--packages", action="store_true", help="Include full installed guest package inventory")
    for operation in ("plan", "run", "verify", "preflight", "recovery", "releases", "verify-source", "export-recipe", "import-recipe"):
        p = sub.add_parser(operation)
        p.add_argument("project")
        if operation == 'run':
            p.add_argument('--live-only', action='store_true', help='Build without updating the ISO’s installer; installed systems will not have your changes')
        if operation in ('plan', 'run', 'preflight'):
            p.add_argument("action", choices=("extract", "customize", "terminal", "build", 'snapshot', 'restore', 'recover', 'packages') if operation != 'plan' else ('extract', 'customize', 'terminal', 'build'))
        if operation == 'verify-source':
            p.add_argument('--expected', default='')
        if operation in ('export-recipe', 'import-recipe'):
            p.add_argument('file')
    args = parser.parse_args(argv)
    try:
        if args.command == "dependencies":
            value = dependencies()
        elif args.command == "presets":
            value = [{"name": name, "description": desc, "install_packages": pkgs, "commands": cmds}
                     for name, desc, pkgs, cmds in RECIPES]
        elif args.command == "recent":
            value = recent_projects()
        elif args.command == 'doctor':
            from diagnostics import diagnose
            value = diagnose(Project.load(args.project) if args.project else None)
        elif args.command == 'report':
            from diagnostics import export_release_report
            value = export_release_report(Project.load(args.project), args.file, release=args.release)
        elif args.command == "inspect":
            value = inspect_iso(args.iso)
        elif args.command == "create":
            project = Project.create(args.iso, args.name, args.base_dir, args.output_dir)
            Engine(project).inspect_source()
            value = {"directory": str(project.directory), **project.data}
        else:
            engine = Engine(Project.load(args.project), lambda e: print(json.dumps(e), flush=True) if args.command == "run" else None)
            if args.command == "plan":
                value = engine.detailed_plan(args.action)
                # Planning is useful from SSH and headless build hosts too.
                # Report missing GUI authentication separately from the image plan.
                try:
                    value['launch'] = engine.worker_command(args.action)
                except CubeError as error:
                    value.update(launch=None, launch_error=str(error))
            elif args.command == "qemu-command":
                command = engine.qemu_command(memory=args.memory, uefi=args.uefi, disk=args.disk,
                                              installed=args.installed, iso=args.iso)
                iso_used = Path(args.iso) if args.iso else engine.project.output_path
                value = {"command": command, "shell": shlex.join(command), "uefi": bool(args.uefi),
                         "installed": bool(args.installed), "iso": str(iso_used)}
            elif args.command == "guest-info":
                value = guest_summary(engine.project)
                if args.packages:
                    value["packages"] = installed_packages(engine.project)
            elif args.command == "verify":
                value = engine.verify_release(record=True)
            elif args.command == 'verify-source':
                value = engine.verify_source(args.expected)
            elif args.command == 'preflight':
                value = storage_preflight(engine.project, args.action)
            elif args.command == 'recovery':
                value = recovery_report(engine.project)
            elif args.command == 'releases':
                value = engine.releases()
            elif args.command == 'export-recipe':
                export_recipe(engine.project, args.file)
                value = {'exported': args.file}
            elif args.command == 'import-recipe':
                recipe, missing = import_recipe(args.file)
                engine.project.save(recipe=recipe)
                value = {'imported': args.file, 'missing_files': missing}
            else:
                if args.live_only and args.action != 'build':
                    raise CubeError('--live-only applies to the build action')
                if args.action == 'build':
                    engine.project.save(live_only=args.live_only)
                value = engine.run(engine.worker_command(args.action))
        print(json.dumps(value, indent=2))
        failed = ((args.command == 'verify' and not value['success']) or
                  (args.command == 'preflight' and not value['sufficient']) or
                  (args.command == 'doctor' and (not value['ready'] or (args.strict and any(c['status'] == 'warning' for c in value['checks'])))) or
                  (args.command == 'report' and not value['verification']['success']))
        return 1 if failed else 0
    except (CubeError, OSError, ValueError) as error:
        print(f"cube-editor: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    # Lazy sibling imports must share CubeError and project types with the CLI.
    sys.modules['engine'] = sys.modules[__name__]
    raise SystemExit(main())
