#!/usr/bin/python3 -I
"""Verify the built Debian archive independently of its build staging directory.

Checks root ownership, modes, paths, control metadata, configuration registration,
and every payload checksum without executing package scripts or installing it.
Optional JSON output records the release's architecture, dependencies and SHA256.
"""
import argparse
from contextlib import contextmanager
from email.parser import Parser
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile

PACKAGE = 'whitecube-desktop'
PROVENANCE = 'usr/share/doc/whitecube-desktop/build-provenance.json'
SANDBOX = 'usr/lib/whitecube/desktop-chat-runtime/chrome-sandbox'
HARDENED = {
    'usr/bin/' + name for name in
    ('whitecube-compositor', 'cube-status', 'cube-settings', 'cube-ca', 'cube-audio', 'cube-player', 'whitecube-bus', 'whitecube-portal')
} | {
    'usr/libexec/whitecube/cube-browser/' + name for name in
    ('cube-browser', 'cube-renderd', 'cube-netd')
}
STANDALONE_FILES = {
    'chrootables': {
        '/usr/bin/chrootable-manager': b'#!/bin/sh\nprintf "standalone chrootables fixture\\n"\n',
    },
    'cube-browser': {
        '/usr/bin/cube-browser': b'#!/bin/sh\nprintf "standalone browser fixture\\n"\n',
        '/usr/share/applications/cube-browser.desktop': b'[Desktop Entry]\nType=Application\nName=Standalone Browser Fixture\nExec=cube-browser\nIcon=cube-browser\n',
        '/usr/share/icons/hicolor/scalable/apps/cube-browser.svg': b'<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><path d="M0 0h16v16H0z"/></svg>\n',
    },
    'whitecube-trainer': {
        '/usr/bin/whitecube-trainer': b'#!/bin/sh\nprintf "standalone trainer fixture\\n"\n',
        '/usr/share/applications/whitecube-trainer.desktop': b'[Desktop Entry]\nType=Application\nName=Whitecube Trainer\nExec=whitecube-trainer\nTryExec=whitecube-trainer\nIcon=whitecube-trainer\nStartupWMClass=org.whitecube.Trainer\n',
        '/usr/share/icons/hicolor/scalable/apps/whitecube-trainer.svg': b'<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><path d="M0 0h16v16H0z"/></svg>\n',
    },
}


def check_hardening(data, name, problems):
    """Inspect ELF64 program/dynamic headers without executing the binary."""
    if int.from_bytes(data[16:18], 'little') != 3:  # ET_DYN (PIE)
        problems.append(f'native executable is not PIE: {name}')
    offset = int.from_bytes(data[32:40], 'little')
    size = int.from_bytes(data[54:56], 'little')
    count = int.from_bytes(data[56:58], 'little')
    if size < 56 or not count or offset + size * count > len(data):
        problems.append(f'invalid ELF program headers: {name}')
        return
    relro, bind_now, nonexec_stack = False, False, False
    loads, dynamic_tables = [], []
    strtab_vaddr, strsz = None, None
    rpath_offsets = []
    for index in range(count):
        kind, flags, start, vaddr, _, length, memsz, _ = struct.unpack_from('<IIQQQQQQ', data, offset + index * size)
        if kind == 1:  # PT_LOAD
            loads.append((vaddr, start, length))
        elif kind == 0x6474e552 and length:  # PT_GNU_RELRO
            relro = True
        elif kind == 0x6474e551:  # PT_GNU_STACK
            nonexec_stack = not flags & 1
        elif kind == 2:  # PT_DYNAMIC
            if start + length > len(data) or length % 16:
                problems.append(f'invalid ELF dynamic table: {name}')
                continue
            dynamic_tables.append((start, length))
            for position in range(start, start + length, 16):
                tag, value = struct.unpack_from('<QQ', data, position)
                if not tag:
                    break
                if tag == 5:  # DT_STRTAB
                    strtab_vaddr = value
                elif tag == 10:  # DT_STRSZ
                    strsz = value
                elif tag in (15, 29):  # DT_RPATH, DT_RUNPATH
                    rpath_offsets.append(value)
                elif tag == 24 or (tag == 30 and value & 8) or (tag == 0x6ffffffb and value & 1):
                    bind_now = True
    if rpath_offsets and strtab_vaddr is not None and strsz:
        strtab_off = None
        for vaddr, start, length in loads:
            if vaddr <= strtab_vaddr < vaddr + length:
                strtab_off = start + (strtab_vaddr - vaddr)
                break
        if strtab_off is not None and strtab_off + strsz <= len(data):
            dynstr = data[strtab_off:strtab_off + strsz]
            for off in rpath_offsets:
                if off < len(dynstr):
                    end = dynstr.find(b'\x00', off)
                    rpath = dynstr[off:(len(dynstr) if end == -1 else end)].decode(errors='replace')
                    for part in rpath.split(':'):
                        if part and part != '/usr/lib/whitecube' and not part.startswith('/usr/lib/whitecube/'):
                            problems.append(f'native executable has non-packaged RPATH/RUNPATH ({part}): {name}')
    if not relro or not bind_now:
        problems.append(f'native executable lacks full RELRO: {name}')
    if not nonexec_stack:
        problems.append(f'native executable lacks a non-executable stack: {name}')


def payload_digest(stream, name, problems):
    """Hash the file while validating any ELF header against our target ABI."""
    header = stream.read(64)
    if header.startswith(b'\x7fELF'):
        # ELFCLASS64, ELFDATA2LSB, EV_CURRENT and EM_X86_64. Architecture in
        # control alone cannot detect an accidentally bundled ARM runtime.
        if (len(header) < 64 or header[4:7] != b'\x02\x01\x01'
                or int.from_bytes(header[18:20], 'little') != 62):
            problems.append(f'ELF file is not amd64: {name}')
        elif name in HARDENED:
            data = header + stream.read()
            check_hardening(data, name, problems)
            return hashlib.md5(data).hexdigest()
    elif name in HARDENED:
        problems.append(f'native executable is not ELF: {name}')
    digest = hashlib.md5(header)
    return hashlib.file_digest(stream, lambda: digest).hexdigest()


@contextmanager
def archive_members(package, flag):
    with subprocess.Popen(['dpkg-deb', flag, str(package)], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as process:
        try:
            with tarfile.open(fileobj=process.stdout, mode='r|') as archive:
                yield archive
        finally:
            # Close early if validation raised, allowing dpkg-deb to receive SIGPIPE.
            process.stdout.close()
        error = process.stderr.read().decode(errors='replace').strip()
        if process.wait():
            raise RuntimeError(error or 'dpkg-deb could not read the archive')


def payload_path(name):
    if name in ('.', './'):
        return ''
    path = PurePosixPath(name)
    if path.is_absolute() or '..' in path.parts:
        raise RuntimeError(f'unsafe archive path: {name}')
    return str(path)


def resolved_payload_path(name, payload):
    """Follow links using archive entries, never files on the build machine."""
    pending, resolved, links = list(PurePosixPath(name).parts), [], 0
    while pending:
        component = pending.pop(0)
        if component in ('/', '.'):
            continue
        if component == '..':
            if not resolved:
                raise RuntimeError(f'symlink escapes installed root: {name}')
            resolved.pop()
            continue
        resolved.append(component)
        member = payload.get('/'.join(resolved))
        if member is not None and member.issym():
            links += 1
            if links > 40:
                raise RuntimeError(f'cyclic symlink: {name}')
            resolved.pop()
            target = PurePosixPath(member.linkname)
            if target.is_absolute():
                resolved = []
            pending = list(target.parts) + pending
    destination = '/'.join(resolved)
    if destination and destination not in payload:
        raise RuntimeError(f'dangling symlink: {name} -> {destination}')
    return destination


def check(package):
    problems = []
    with archive_members(package, '--ctrl-tarfile') as control_archive:
        control_files = {}
        seen_control = set()
        for member in control_archive:
            name = payload_path(member.name)
            if name in seen_control:
                problems.append(f'duplicate control path: {name}')
            seen_control.add(name)
            if member.uid != 0 or member.gid != 0:
                problems.append(f'control file is not root-owned: {name}')
            if name and (not member.isfile() or '/' in name):
                problems.append(f'unexpected control entry: {name}')
            if member.isfile():
                control_files[name] = control_archive.extractfile(member).read()
                expected_mode = 0o755 if name in ('postinst', 'postrm', 'preinst', 'prerm') else 0o644
                if member.mode != expected_mode:
                    problems.append(f'control file has incorrect mode: {name}')
    if not {'control', 'conffiles', 'md5sums', 'postinst', 'postrm'} <= control_files.keys():
        problems.append('required control metadata or maintainer scripts are missing')
    fields = Parser().parsestr(control_files.get('control', b'').decode())
    for field in set(fields.keys()):
        if len(fields.get_all(field)) != 1:
            problems.append(f'duplicate control field: {field}')
    for field in ('Package', 'Version', 'Architecture', 'Maintainer', 'Depends', 'Description', 'Installed-Size'):
        if not fields.get(field, '').strip():
            problems.append(f'control field is missing: {field}')
    if fields.get('Package') != PACKAGE:
        problems.append(f'incorrect package name: {fields.get("Package")}')
    if fields.get('Architecture') != 'amd64':
        problems.append(f'incorrect package architecture: {fields.get("Architecture")}')
    dependencies = fields.get('Depends', '')
    if re.search(r'(?:^|[,|])\s*whitecube-desktop(?:\s|$|[,|])', dependencies):
        problems.append('package depends on itself')
    if not re.search(r'(?:^|[,|])\s*libc6\s*\(>=\s*[^)]+\)', dependencies):
        problems.append('libc6 ABI minimum is missing from Depends')

    expected_hashes = {}
    for line in control_files.get('md5sums', b'').decode().splitlines():
        match = re.fullmatch(r'([a-f0-9]{32})  (.+)', line)
        if not match:
            problems.append(f'invalid md5sums entry: {line}')
            continue
        name = payload_path(match[2])
        if name in expected_hashes:
            problems.append(f'duplicate md5sums entry: {name}')
        expected_hashes[name] = match[1]
    payload, checksums = {}, {}
    provenance = None
    electron_version = None
    with archive_members(package, '--fsys-tarfile') as archive:
        for member in archive:
            name = payload_path(member.name)
            if not name:
                continue
            if name in payload:
                problems.append(f'duplicate payload path: {name}')
            payload[name] = member
            if not name.startswith(('usr/', 'etc/')) and name not in ('usr', 'etc'):
                problems.append(f'unexpected payload location: {name}')
            if member.uid != 0 or member.gid != 0:
                problems.append(f'payload is not root-owned: {name}')
            if not (member.isfile() or member.isdir() or member.issym()):
                problems.append(f'unexpected payload file type: {name}')
            if member.mode & 0o022 and not member.issym():
                problems.append(f'payload is writable by group or others: {name}')
            if member.mode & 0o6000 and name != SANDBOX:
                problems.append(f'unexpected setuid/setgid file: {name}')
            if member.isfile():
                stream = archive.extractfile(member)
                if name == PROVENANCE:
                    if member.size > 1024 * 1024:
                        problems.append('build provenance exceeds 1 MiB')
                    else:
                        data = stream.read()
                        try:
                            provenance = json.loads(data)
                            if (not isinstance(provenance, dict)
                                    or provenance.get('format') != 'org.whitecube.build-provenance'
                                    or provenance.get('version') != 1
                                    or not isinstance(provenance.get('source'), dict)
                                    or not isinstance(provenance.get('inputs_sha256'), dict)
                                    or not isinstance(provenance.get('runtime'), dict)):
                                problems.append('invalid build provenance format')
                        except (ValueError, UnicodeError):
                            problems.append('invalid build provenance JSON')
                        checksums[name] = hashlib.md5(data).hexdigest()
                        continue
                elif name == 'usr/lib/whitecube/desktop-chat-runtime/version' and member.size <= 1024:
                    data = stream.read()
                    electron_version = data.decode(errors='replace').strip().removeprefix('v')
                    checksums[name] = hashlib.md5(data).hexdigest()
                    continue
                checksums[name] = payload_digest(stream, name, problems)
    for name, member in payload.items():
        # A later entry must not overwrite a previously declared symlink's
        # target, or traverse a regular file as a directory when unpacked.
        for parent in PurePosixPath(name).parents:
            ancestor = payload.get(str(parent))
            if ancestor is not None and not ancestor.isdir():
                problems.append(f'payload parent is not a directory: {name} through {parent}')
                break
        if member.issym():
            try:
                resolved_payload_path(name, payload)
            except RuntimeError as error:
                problems.append(str(error))
    for name, checksum in checksums.items():
        if expected_hashes.get(name) != checksum:
            problems.append(f'missing or incorrect payload checksum: {name}')
    for name in expected_hashes.keys() - checksums.keys():
        problems.append(f'md5sums names an absent file: {name}')
    conffile_lines = control_files.get('conffiles', b'').decode().splitlines()
    conffiles = set(conffile_lines)
    if len(conffiles) != len(conffile_lines):
        problems.append('duplicate conffiles entry')
    for name in conffiles:
        if not name.startswith('/etc/') or name.lstrip('/') not in checksums:
            problems.append(f'conffile is absent or outside /etc: {name}')
    # Every shipped /etc file is user-editable and must survive package upgrades.
    for name in checksums:
        if name.startswith('etc/') and '/' + name not in conffiles:
            problems.append(f'configuration file is not registered as a conffile: {name}')
    sandbox = payload.get(SANDBOX)
    if sandbox is None or not sandbox.isfile() or sandbox.mode != 0o4755:
        problems.append('Chromium sandbox helper must be a root-owned 4755 regular file')
    if isinstance(provenance, dict) and not any('invalid build provenance' in item for item in problems):
        source, inputs, runtime = provenance['source'], provenance['inputs_sha256'], provenance['runtime']
        if (source.get('dirty') not in (True, False, None)
                or not inputs or not all(isinstance(value, str) and re.fullmatch(r'[0-9a-f]{64}', value) for value in inputs.values())
                or not runtime.get('electron') or runtime['electron'] != electron_version):
            problems.append('build provenance inputs or Electron runtime do not match the payload')
    release_version = re.match(r'^(\d+)\.(\d+)', fields.get('Version', ''))
    if release_version and tuple(map(int, release_version.groups())) >= (0, 9) and provenance is None:
        problems.append('build provenance is missing from release payload')
    with package.open('rb') as stream:
        sha256 = hashlib.file_digest(stream, 'sha256').hexdigest()
    summary = {
        'package': fields.get('Package'), 'version': fields.get('Version'),
        'architecture': fields.get('Architecture'),
        'filename': f'{fields.get("Package")}_{fields.get("Version")}_{fields.get("Architecture")}.deb',
        'size_bytes': package.stat().st_size,
        'sha256': sha256,
        'payload_files': len(checksums), 'dependencies': dependencies,
        'hardened_executables': sorted(HARDENED & checksums.keys()),
        'conffiles': sorted(conffiles), 'verification': 'passed' if not problems else 'failed',
        'build_provenance': provenance,
    }
    return problems, summary


def standalone_fixtures(directory):
    """Build valid tiny packages owning names used by independently shipped apps."""
    archives = []
    for name, files in STANDALONE_FILES.items():
        stage = directory / name
        metadata = stage / 'DEBIAN'
        metadata.mkdir(parents=True)
        (metadata / 'control').write_text(
            f'Package: {name}\nVersion: 1.0.0\nArchitecture: all\n'
            'Maintainer: Whitecube <whitecube@localhost>\n'
            'Description: standalone application coexistence test fixture\n')
        hashes = []
        for absolute, content in files.items():
            relative = absolute.lstrip('/')
            target = stage / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
            target.chmod(0o755 if absolute.startswith('/usr/bin/') else 0o644)
            hashes.append(hashlib.md5(content).hexdigest() + '  ' + relative)
        (metadata / 'md5sums').write_text('\n'.join(hashes) + '\n')
        for target in stage.rglob('*'):
            if target.is_dir():
                target.chmod(0o755)
        stage.chmod(0o755)
        for target in metadata.iterdir():
            target.chmod(0o644)
        archive = directory / (name + '_1.0.0_all.deb')
        result = subprocess.run(['dpkg-deb', '--root-owner-group', '-Znone', '--build',
                                 str(stage), str(archive)], text=True, capture_output=True)
        if result.returncode:
            raise RuntimeError('could not build standalone coexistence fixture: ' + result.stderr.strip())
        archives.append(archive)
    return archives


def package_status(path):
    """Read dpkg's paragraph-based database, rather than just its first record."""
    records = {}
    for paragraph in re.split(r'\n\s*\n', path.read_text().strip()):
        fields = Parser().parsestr(paragraph)
        name = fields.get('Package')
        if not name or name in records:
            raise RuntimeError('invalid or duplicate package record in disposable dpkg database')
        records[name] = fields
    return records


def verify_standalones(root):
    """Check both bytes and dpkg ownership, even if Replaces permitted a takeover."""
    records = package_status(root / 'var/lib/dpkg/status')
    for name, files in STANDALONE_FILES.items():
        if name not in records or records[name].get('Status') != 'install ok unpacked':
            raise RuntimeError(f'standalone fixture lost its package registration: {name}')
        for absolute, content in files.items():
            installed = root / absolute.lstrip('/')
            if not installed.is_file() or installed.is_symlink() or installed.read_bytes() != content:
                raise RuntimeError(f'dpkg unpack replaced standalone fixture content: {absolute}')
            query = subprocess.run(['dpkg-query', '--admindir=' + str(root / 'var/lib/dpkg'),
                                    '--search', absolute], text=True, capture_output=True)
            expected = f'{name}: {absolute}'
            if query.returncode or query.stdout.strip() != expected:
                raise RuntimeError(f'dpkg unpack changed standalone ownership of {absolute}: '
                                   + (query.stdout + query.stderr).strip())


_FAKEROOT_CHECKED = False
_FAKEROOT_PROBLEM = None


def fakeroot_problem():
    """None when the rootless unpack can proceed, else why fakeroot cannot be used.

    A fakeroot binary that exists but cannot function (e.g. SYSV IPC disabled
    in a container: "Function not implemented") must say so up front instead
    of surfacing as an opaque dpkg unpack failure."""
    global _FAKEROOT_CHECKED, _FAKEROOT_PROBLEM
    if os.geteuid() == 0 or os.environ.get('FAKEROOTKEY'):
        return None
    if not _FAKEROOT_CHECKED:
        _FAKEROOT_CHECKED = True
        fakeroot = shutil.which('fakeroot')
        if fakeroot is None:
            _FAKEROOT_PROBLEM = 'fakeroot is required for the rootless dpkg unpack smoke test'
        else:
            try:
                result = subprocess.run([fakeroot, '/bin/true'], text=True, capture_output=True,
                                         timeout=20, env=dict(os.environ, FAKEROOTDONTTRYCHOWN='1'))
                if result.returncode:
                    detail = (result.stderr.strip().splitlines() or [''])[0]
                    _FAKEROOT_PROBLEM = ('fakeroot is required for the rootless dpkg unpack smoke test but is not '
                                           f'functional here: {detail}')
            except (OSError, subprocess.TimeoutExpired) as error:
                _FAKEROOT_PROBLEM = (f'fakeroot is required for the rootless dpkg unpack smoke test '
                                       f'but could not be run: {error}')
    return _FAKEROOT_PROBLEM


def smoke_unpack(package):
    """Use dpkg's real unpack/database path in a disposable root, with no scripts.

    Seed independently installed Chrootables, Browser and Trainer packages before
    unpacking Whitecube, then check their contents and dpkg ownership survive.
    Configuring and launching the Wayland session still require an installed
    system. Refuse archives with a preinst, since dpkg would execute that script
    even for --unpack.
    """
    with archive_members(package, '--ctrl-tarfile') as archive:
        for member in archive:
            if payload_path(member.name) == 'preinst':
                raise RuntimeError('rootless unpack smoke test requires a package without preinst')
    with tempfile.TemporaryDirectory(prefix='whitecube-unpack-') as tmp:
        root = Path(tmp) / 'root'
        command = [
            'dpkg', '--root=' + str(root), '--log=' + str(Path(tmp) / 'dpkg.log'),
            '--force-not-root', '--no-triggers', '--unpack',
        ]
        # dpkg 1.22 still attempts chown(0) under --force-not-root. That uid is
        # deliberately unmapped in the builder's ordinary-user namespace.
        if os.geteuid() != 0 and not os.environ.get('FAKEROOTKEY'):
            problem = fakeroot_problem()
            if problem:
                raise RuntimeError(problem)
            command.insert(0, shutil.which('fakeroot'))
        def unpack(archives):
            result = subprocess.run([*command, *map(str, archives)], text=True, capture_output=True,
                                    env=dict(os.environ, FAKEROOTDONTTRYCHOWN='1'))
            if result.returncode:
                raise RuntimeError('dpkg unpack smoke test failed: ' + result.stderr.strip())

        unpack(standalone_fixtures(Path(tmp)))
        verify_standalones(root)
        unpack([package.resolve()])
        verify_standalones(root)
        info = root / 'var/lib/dpkg/info'
        records = package_status(root / 'var/lib/dpkg/status')
        if PACKAGE not in records or records[PACKAGE].get('Status') != 'install ok unpacked':
            raise RuntimeError('dpkg did not register the unpacked package')
        config = set((info / (PACKAGE + '.conffiles')).read_text().splitlines())
        for line in (info / (PACKAGE + '.md5sums')).read_text().splitlines():
            checksum, name = line.split('  ', 1)
            installed = root / name
            if '/' + name in config:
                installed = installed.with_name(installed.name + '.dpkg-new')
            if not installed.is_file():
                raise RuntimeError(f'dpkg did not unpack {name}')
            with installed.open('rb') as stream:
                if hashlib.file_digest(stream, 'md5').hexdigest() != checksum:
                    raise RuntimeError(f'dpkg unpacked inconsistent data for {name}')
    return {
        'unpack_smoke': 'passed',
        'coexistence_smoke': {
            'verification': 'passed', 'packages': sorted(STANDALONE_FILES),
            'preserved_paths': sorted(path for files in STANDALONE_FILES.values() for path in files),
        },
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    parser.add_argument('--json', type=Path, help='write a machine-readable release manifest')
    parser.add_argument('--unpack', action='store_true', help='also unpack with dpkg into a disposable package root')
    args = parser.parse_args()
    try:
        problems, summary = check(args.package)
    except (OSError, RuntimeError, tarfile.TarError, ValueError) as error:
        print(f'verify-deb: {error}', file=sys.stderr)
        return 1
    if problems:
        print('verify-deb: failed\n  - ' + '\n  - '.join(problems), file=sys.stderr)
        return 1
    if args.unpack:
        try:
            summary.update(smoke_unpack(args.package))
        except (OSError, RuntimeError, tarfile.TarError, ValueError) as error:
            print(f'verify-deb: {error}', file=sys.stderr)
            return 1
    if args.json:
        args.json.write_text(json.dumps(summary, indent=2) + '\n')
    print(f'verify-deb: passed ({summary["payload_files"]} payload files; ownership, modes, conffiles, amd64 ELF and checksums; '
          f'{len(summary["hardened_executables"])} native executables checked for PIE, full RELRO and non-executable stack)')
    if args.unpack:
        print('verify-deb: dpkg unpack, installed package database/checksums and standalone Chrootables/Browser/Trainer coexistence passed in a disposable root')
    return 0


if __name__ == '__main__':
    sys.exit(main())
