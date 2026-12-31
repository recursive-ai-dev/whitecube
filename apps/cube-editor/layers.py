"""Layered live images: find the layer an ISO boots, and what it should install.

Ubuntu stacks its filesystems. The live session starts from the top layer, but
the installer copies lower ones that do not contain the live session's own
packages. An edited live system is therefore not what should be installed: the
right result is the original installable layers plus only the user's changes.
"""
import filecmp
import gzip
import io
import lzma
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import tempfile

from kernel import guest_path

INITRAMFS_LIMIT = 1024 ** 3
INFO = 'var/lib/dpkg/info'
STATUS = 'var/lib/dpkg/status'
AUTOMATIC = 'var/lib/apt/extended_states'
ACCOUNTS = ('etc/passwd', 'etc/shadow', 'etc/group', 'etc/gshadow')


def initramfs_contents(data):
    """Return an initramfs with its compressed archive, if any, unpacked."""
    offset = 0
    while True:
        while data[offset:offset + 1] == b'\0':
            offset += 1
        if data[offset:offset + 6] not in (b'070701', b'070702'):
            break
        name = b''
        while name != b'TRAILER!!!':
            header = data[offset:offset + 110]
            if len(header) < 110 or header[:6] not in (b'070701', b'070702'):
                raise ValueError('damaged initramfs archive')
            size, name_size = int(header[54:62], 16), int(header[94:102], 16)
            name = data[offset + 110:offset + 110 + name_size - 1]
            body = (offset + 110 + name_size + 3) & ~3
            offset = (body + size + 3) & ~3
    plain, packed = data[:offset], data[offset:]
    if packed.startswith(b'\x1f\x8b'):
        with gzip.open(io.BytesIO(packed)) as stream:
            return plain + stream.read(INITRAMFS_LIMIT)
    if packed.startswith((b'\xfd7zXZ', b'\x5d\0\0')):
        return plain + lzma.LZMADecompressor().decompress(packed, INITRAMFS_LIMIT)
    tool = {b'\x28\xb5\x2f\xfd': 'zstd', b'\x02\x21\x4c\x18': 'lz4', b'\x04\x22\x4d\x18': 'lz4'}.get(packed[:4])
    if not tool:
        return plain
    with tempfile.TemporaryFile() as stream:
        stream.write(packed)
        stream.seek(0)
        process = subprocess.Popen([tool, '-dc'], stdin=stream, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        try:
            return plain + process.stdout.read(INITRAMFS_LIMIT)
        finally:
            process.stdout.close()
            process.kill()
            process.wait()


def boot_layer(source, paths):
    """Name the squashfs the ISO's live session starts from, or '' if unknown."""
    folder = PurePosixPath(paths[-1]).parent
    with tempfile.TemporaryDirectory(prefix='cube-editor-') as temporary:
        target = Path(temporary) / 'initrd'
        for name in ('initrd', 'initrd.img', 'initrd.lz', 'initrd.gz', 'initrd.xz'):
            subprocess.run(['xorriso', '-osirrox', 'on', '-indev', str(source), '-extract', str(folder / name), str(target)],
                           capture_output=True, timeout=120)
            if target.is_file():
                break
        try:
            contents = initramfs_contents(target.read_bytes())
        except (OSError, ValueError, EOFError, lzma.LZMAError):
            contents = b''
    match = re.search(rb'(?:^|[\n\0])LAYERFS_PATH="?([\w.+-]+\.squashfs)', contents)
    if match and str(folder / match.group(1).decode()) in paths:
        return str(folder / match.group(1).decode())
    named = [path for path in paths if path.endswith('.live.squashfs')]
    return named[0] if len(named) == 1 else ''


def field(stanza, name):
    match = re.search(rf'^{name}:[ \t]*(.*)$', stanza or '', re.MULTILINE)
    return match.group(1).strip() if match else ''


def installed(stanza):
    return field(stanza, 'Status').endswith(' installed')


def stanzas(text):
    blocks = [block.strip('\n') for block in re.split(r'\n\s*\n', text)]
    return {(field(block, 'Package'), field(block, 'Architecture')): block for block in blocks if field(block, 'Package')}


def package_names(value):
    """Yield the alternatives in each group of a dependency-style field."""
    for group in filter(None, (part.strip() for part in value.split(','))):
        yield {re.split(r'[\s(:\[]', option.strip(), maxsplit=1)[0] for option in group.split('|')}


def names(key, stanza):
    return {key[0]}.union(*package_names(field(stanza, 'Provides')))


def merge(edited, live, source, dropped=(), kept=()):
    """Apply the user's changes to the live entries onto the source entries."""
    result = {}
    for key in [*edited, *(key for key in source if key not in edited)]:
        if key in kept:
            value = edited.get(key)
        elif key in dropped or edited.get(key) == live.get(key):
            value = source.get(key)
        else:
            value = edited.get(key)
        if value is not None:
            result[key] = value
    return result


class Tree:
    """Look up paths in an image without ever following a guest symlink."""
    def __init__(self, root):
        self.root = Path(root).resolve()
        self.directories = {'': True}
        self.canonical = {}

    def holds(self, directory):
        """Whether directory is a real one, with no symlink on the way to it."""
        if directory not in self.directories:
            parent = str(PurePosixPath(directory).parent)
            path = self.root / directory
            self.directories[directory] = (self.holds('' if parent == '.' else parent)
                                           and path.is_dir() and not path.is_symlink())
        return self.directories[directory]

    def place(self, relative):
        parent = str(PurePosixPath(relative).parent)
        return self.root / relative if self.holds('' if parent == '.' else parent) else None

    def find(self, relative):
        path = self.place(relative)
        return path if path is not None and os.path.lexists(path) else None

    def relative(self, listed):
        """Turn a path from a package's file list into one with real parents."""
        listed = PurePosixPath(listed)
        parent = str(listed.parent)
        if parent not in self.canonical:
            self.canonical[parent] = guest_path(self.root, parent).relative_to(self.root)
        return str(self.canonical[parent] / listed.name)

    def text(self, relative):
        path = self.find(relative)
        if path is None or path.is_symlink() or not path.is_file():
            return ''
        return path.read_text(encoding='utf-8', errors='surrogateescape')

    def package_files(self, key):
        """Return a package's listed paths and its own dpkg records."""
        for prefix in (f'{key[0]}:{key[1]}', key[0]):
            listing = self.text(f'{INFO}/{prefix}.list')
            if listing:
                paths = {self.relative(line) for line in listing.splitlines() if line.startswith('/') and line != '/.'}
                records = {f'{INFO}/{path.name}' for path in (self.root / INFO).glob(prefix.replace('[', '[[]') + '.*')}
                return paths, records
        return set(), set()


def is_directory(path):
    return path is not None and path.is_dir() and not path.is_symlink()


def metadata(path):
    info = path.lstat()
    return info.st_mode, info.st_uid, info.st_gid


def same(first, second):
    if first is None or second is None:
        return first is second
    if metadata(first) != metadata(second):
        return False
    mode = first.lstat().st_mode
    if stat.S_ISLNK(mode):
        return os.readlink(first) == os.readlink(second)
    if stat.S_ISREG(mode):
        return filecmp.cmp(first, second, shallow=False)
    return stat.S_ISDIR(mode) or first.lstat().st_rdev == second.lstat().st_rdev


def copy_metadata(source, destination):
    info = source.lstat()
    # Changing the owner clears setuid bits and capabilities, so do it first.
    os.chown(destination, info.st_uid, info.st_gid, follow_symlinks=False)
    shutil.copystat(source, destination, follow_symlinks=False)


def copy_entry(source, destination):
    info = source.lstat()
    if stat.S_ISDIR(info.st_mode):
        destination.mkdir()
        for child in source.iterdir():
            copy_entry(child, destination / child.name)
    elif stat.S_ISLNK(info.st_mode):
        destination.symlink_to(os.readlink(source))
    elif stat.S_ISREG(info.st_mode):
        shutil.copyfile(source, destination)
    else:
        os.mknod(destination, info.st_mode, info.st_rdev)
    copy_metadata(source, destination)


def choose_packages(edited, live, source, requested):
    """Decide which live-session packages stay out of the installed system."""
    extra = {key for key, stanza in live.items() if installed(stanza) and not installed(source.get(key))}
    kept = {key for key in extra if key[0] in requested and installed(edited.get(key))}
    while True:
        final = merge(edited, live, source, extra - kept, kept)
        available = set().union(*(names(key, stanza) for key, stanza in final.items() if installed(stanza)))
        missing = set()
        for key, stanza in final.items():
            if installed(stanza) and stanza != source.get(key):
                for name in ('Pre-Depends', 'Depends'):
                    for options in package_names(field(stanza, name)):
                        if not options & available:
                            missing |= options
        needed = {key for key in extra - kept if installed(edited.get(key)) and names(key, edited[key]) & missing}
        if not needed:
            return final, extra - kept, kept
        kept |= needed


def separate_install_root(root, live, source, live_layers, requested=(), check_cancel=lambda: None):
    """Turn a copy of the edited live system into the system to install.

    root is changed in place. live and source are the original, complete live
    and installable systems; live_layers are the extracted layers between them.
    Whatever the live session added or altered goes back to its source version,
    unless the user changed it too.
    """
    root, live, source = Tree(root), Tree(live), Tree(source)
    edited_packages, live_packages, source_packages = (stanzas(tree.text(STATUS)) for tree in (root, live, source))
    final, dropped, kept = choose_packages(edited_packages, live_packages, source_packages, set(requested))

    # Files of packages the user added, upgraded or needs are theirs. Settings
    # under /etc can still be the live session's own variant, so compare those.
    protected, removed = set(), set()
    for key, stanza in final.items():
        if installed(stanza) and stanza != source_packages.get(key):
            files, records = root.package_files(key)
            shared = key in source_packages
            protected |= records | {path for path in files if not (shared and path.startswith('etc/'))}
    for key in dropped & edited_packages.keys():
        files, records = root.package_files(key)
        removed |= files | records
    removed -= protected

    candidates, directories = set(removed), set()
    for layer in map(Path, live_layers):
        for parent, folders, files in os.walk(layer, followlinks=False):
            check_cancel()
            base = Path(parent).relative_to(layer)
            candidates.update(str(base / name) for name in folders + files)
            # A directory can hide its original contents without listing them.
            original, current = source.root / base, live.root / base
            if source.holds('' if str(base) == '.' else str(base)):
                present = set(os.listdir(current)) if live.holds('' if str(base) == '.' else str(base)) else set()
                candidates.update(str(base / name) for name in set(os.listdir(original)) - present)

    # The live session's tools rebuild these for booting from the ISO.
    candidates.update('boot/' + path.name for path in (source.root / 'boot').glob('initrd.img-*'))
    changed = []
    merged = {STATUS, AUTOMATIC, *ACCOUNTS}
    for relative in sorted(candidates - protected - merged):
        check_cancel()
        current, before, original = root.find(relative), live.find(relative), source.find(relative)
        if is_directory(current):
            directories.add(relative)
            if is_directory(original) and same(current, before) and not same(current, original):
                copy_metadata(original, current)
            continue
        regenerated = relative.startswith('boot/initrd.img-') and current is not None and original is not None
        if relative not in removed and not regenerated and not same(current, before):
            changed.append(relative)
            continue
        destination = root.place(relative)
        if destination is None or same(current, original) and not is_directory(original):
            continue
        if current is not None:
            current.unlink()
        if original is not None:
            copy_entry(original, destination)
    for relative in sorted(directories, key=lambda path: path.count('/'), reverse=True):
        current, original = root.root / relative, source.find(relative)
        if not is_directory(original) and is_directory(current) and not any(current.iterdir()):
            current.rmdir()
            if original is not None:
                copy_entry(original, current)

    def rewrite(relative, parse, separator, **choices):
        if live.text(relative) == source.text(relative):
            return
        entries = merge(*(parse(tree.text(relative)) for tree in (root, live, source)), **choices)
        path = root.find(relative)
        if path is not None and path.is_file() and not path.is_symlink():
            with path.open('w', encoding='utf-8', errors='surrogateescape') as stream:
                stream.write(''.join(entry + separator for entry in entries.values()))

    rewrite(STATUS, stanzas, '\n\n', dropped=dropped, kept=kept)
    # apt files these marks under other architectures than dpkg; match by name.
    present, needed = {key[0] for key in final}, {key[0] for key in kept}
    rewrite(AUTOMATIC, lambda text: {key: block for key, block in stanzas(text).items() if key[0] in present}, '\n\n',
            kept={key for key in stanzas(root.text(AUTOMATIC)) if key[0] in needed})
    for relative in ACCOUNTS:
        rewrite(relative, lambda text: {line.split(':', 1)[0]: line for line in text.splitlines() if line}, '\n')
    return {'left_out': sorted({key[0] for key in dropped}), 'kept': sorted({key[0] for key in kept}), 'changed': changed}
