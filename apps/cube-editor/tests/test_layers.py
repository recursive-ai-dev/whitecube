"""Layered Ubuntu images: choosing the booted layer and building the installed system."""
import contextlib
import gzip
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

import yaml

from test_cube_editor import ProjectFixture, run
import engine
from engine import CubeError, inspect_iso
import layers
from worker import Worker

ISO_TOOLS = all(shutil.which(tool) for tool in ('xorriso', 'mksquashfs', 'unsquashfs'))
# The layer names of ubuntu-26.04.1-desktop-amd64.iso, with one language of eight.
STANDARD = 'minimal.standard'
UBUNTU = [name + '.squashfs' for name in (
    'minimal', 'minimal.en', 'minimal.no-languages', 'minimal.enhanced-secureboot', 'minimal.enhanced-secureboot.en',
    'minimal.enhanced-secureboot.no-languages', STANDARD, STANDARD + '.en', STANDARD + '.no-languages', STANDARD + '.live',
    STANDARD + '.enhanced-secureboot', STANDARD + '.enhanced-secureboot.en', STANDARD + '.enhanced-secureboot.no-languages')]
LIVE = STANDARD + '.live.squashfs'
SOURCES = '''kernel:
  default: linux-generic
sources:
- default: true
  id: ubuntu-desktop-minimal
  locale_support: langpack
  name: {en: Ubuntu Desktop (minimized)}
  path: minimal.squashfs
  preinstalled_langs: [en, '']
  size: 100
  type: fsimage-layered
  variant: desktop
  variations:
    minimal: {path: minimal.squashfs, size: 100}
    minimal-enhanced-secureboot: {path: minimal.enhanced-secureboot.squashfs, size: 100, snapd_system_label: enhanced-secureboot-desktop}
- id: ubuntu-desktop
  locale_support: langpack
  name: {en: Ubuntu Desktop}
  path: minimal.standard.squashfs
  preinstalled_langs: [en, '']
  size: 200
  type: fsimage-layered
  variant: desktop
version: 2
'''


def cpio(files):
    data = b''
    for name, body in [*files.items(), ('TRAILER!!!', b'')]:
        fields = (0, 0o100644, 0, 0, 1, 0, len(body), 0, 0, 0, 0, len(name) + 1, 0)
        entry = b'070701' + b''.join(b'%08X' % value for value in fields) + name.encode() + b'\0'
        entry += b'\0' * (-len(entry) % 4) + body
        data += entry + b'\0' * (-len(entry) % 4)
    return data


def initramfs(layer):
    # Like Ubuntu's: plain early archives, padding, then a compressed one.
    settings = f'LAYERFS_PATH={layer}\n'.encode()
    return cpio({'kernel/x86/microcode.bin': b'TRAILER!!!' * 9}) + b'\0' * 512 + gzip.compress(cpio({'conf/conf.d/default-layer.conf': settings}))


def package(name, version='1', arch='amd64', status='install ok installed', **fields):
    lines = [f'Package: {name}', f'Status: {status}', f'Architecture: {arch}', f'Version: {version}']
    return '\n'.join(lines + [f'{key.replace("_", "-")}: {value}' for key, value in fields.items()])


def system(root, packages, files=(), accounts=('root:x:0:0::/root:/bin/bash',)):
    """Write a small dpkg-managed system. packages maps a stanza to its files."""
    for relative, contents in dict(files).items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)
    info = root / 'var/lib/dpkg/info'
    info.mkdir(parents=True, exist_ok=True)
    for stanza, owned in packages.items():
        name = layers.field(stanza, 'Package')
        parents = {str(parent) for path in owned for parent in Path(path).parents}
        (info / f'{name}.list').write_text('\n'.join(['/.', *sorted((parents | set(owned)) - {'/'})]) + '\n')
        for path in owned:
            (root / path.lstrip('/')).parent.mkdir(parents=True, exist_ok=True)
            (root / path.lstrip('/')).write_text(stanza)
    (root / 'var/lib/dpkg/status').write_text('\n\n'.join(packages) + '\n\n')
    (root / 'etc').mkdir(exist_ok=True)
    (root / 'etc/passwd').write_text('\n'.join(accounts) + '\n')


def contents(root):
    return {str(path.relative_to(root)): os.readlink(path) if path.is_symlink() else path.read_text() if path.is_file() else None
            for path in sorted(root.rglob('*'))}


def layer_between(source, live, layer):
    """Copy everything that differs, as a real live layer does (without whiteouts)."""
    before, after = contents(source), contents(live)
    layer.mkdir()
    for relative, value in after.items():
        if value is None:
            (layer / relative).mkdir(exist_ok=True)
        elif before.get(relative, 0) != value:
            shutil.copy2(live / relative, layer / relative, follow_symlinks=False)


class InstallRootTests(unittest.TestCase):
    """Follows Ubuntu 26.04, whose live layer replaces dracut with initramfs-tools."""
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='cube-editor-layers-')
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name)
        self.source, self.live, self.root, self.layer = (self.path / name for name in ('source', 'live', 'root', 'layer'))
        self.base = package('base')
        self.dracut = package('dracut', Provides='linux-initramfs-tool')
        self.casper = package('casper', Depends='initramfs-tools | dracut-live')
        self.initramfs = package('initramfs-tools', Provides='linux-initramfs-tool')
        self.gparted = package('gparted', Depends='libparted')
        self.libparted = package('libparted')
        system(self.source, {self.base: ['/usr/bin/base'], self.dracut: ['/usr/lib/dracut/modules.d/start']},
               {'etc/gdm3/custom.conf': 'login screen', 'usr/share/apps.cache': 'base', 'boot/initrd.img-7.0': 'dracut image',
                'var/lib/snapd/seed/seed.yaml': 'firefox'})
        accounts = ('root:x:0:0::/root:/bin/bash', 'casper:x:990:990::/:/bin/false')
        self.live_packages = {self.base: ['/usr/bin/base'], self.casper: ['/usr/share/casper/start'],
                              self.initramfs: ['/etc/initramfs-tools/hook', '/usr/sbin/update-initramfs'],
                              self.gparted: ['/usr/sbin/gparted'], self.libparted: ['/usr/lib/libparted.so']}
        system(self.live, self.live_packages,
               {'etc/gdm3/custom.conf': 'automatic login', 'usr/share/apps.cache': 'base+live', 'boot/initrd.img-7.0': 'casper image',
                'var/lib/snapd/seed/seed.yaml': 'firefox installer', 'etc/systemd/system/casper.service': 'unowned'}, accounts)
        layer_between(self.source, self.live, self.layer)
        shutil.copytree(self.live, self.root, symlinks=True)

    def separate(self, **options):
        return layers.separate_install_root(self.root, self.live, self.source, [self.layer], **options)

    def packages(self):
        return {name for name, _ in layers.stanzas((self.root / 'var/lib/dpkg/status').read_text())}

    def edit_status(self, packages):
        system(self.root, packages, accounts=(self.root / 'etc/passwd').read_text().splitlines())

    def test_unedited_live_system_becomes_exactly_the_original_install(self):
        report = self.separate()
        self.assertEqual(contents(self.root), contents(self.source))
        self.assertEqual(report['left_out'], ['casper', 'gparted', 'initramfs-tools', 'libparted'])
        self.assertEqual((report['kept'], report['changed']), ([], []))

    def test_user_changes_survive_without_the_live_session(self):
        mine = package('mine', Depends='base')
        self.edit_status({**self.live_packages, mine: ['/usr/bin/mine']})
        (self.root / 'etc/gdm3/custom.conf').write_text('my login')
        (self.root / 'etc/motd').write_text('hello')
        (self.root / 'usr/bin/base').unlink()
        with (self.root / 'etc/passwd').open('a') as stream:
            stream.write('me:x:1000:1000::/home/me:/bin/bash\n')
        report = self.separate()
        self.assertEqual(self.packages(), {'base', 'dracut', 'mine'})
        result = contents(self.root)
        self.assertEqual((result['etc/gdm3/custom.conf'], result['etc/motd'], result['usr/bin/mine']), ('my login', 'hello', mine))
        self.assertEqual(result['etc/passwd'], 'root:x:0:0::/root:/bin/bash\nme:x:1000:1000::/home/me:/bin/bash\n')
        self.assertNotIn('usr/bin/base', result)
        self.assertNotIn('usr/share/casper', result)
        self.assertIn('usr/lib/dracut/modules.d/start', result)
        self.assertEqual(report['changed'], ['etc/gdm3/custom.conf'])

    def test_live_packages_the_user_needs_or_asked_for_are_installed(self):
        mine = package('mine', Depends='libparted (>= 1), linux-initramfs-tool')
        self.edit_status({**self.live_packages, mine: ['/usr/bin/mine']})
        marks = {name: f'Package: {name}\nArchitecture: amd64\nAuto-Installed: 1\n\n' for name in ('dracut', 'libparted', 'initramfs-tools')}
        for tree, marked in ((self.source, ['dracut']), (self.live, ['libparted', 'initramfs-tools']), (self.root, ['libparted', 'initramfs-tools'])):
            (tree / 'var/lib/apt').mkdir()
            (tree / 'var/lib/apt/extended_states').write_text(''.join(marks[name] for name in marked))
        report = self.separate()
        self.assertEqual({name for name, _ in layers.stanzas((self.root / 'var/lib/apt/extended_states').read_text())}, {'dracut', 'libparted'})
        self.assertEqual(report['kept'], ['libparted'])
        self.assertEqual(self.packages(), {'base', 'dracut', 'mine', 'libparted'})
        self.assertTrue((self.root / 'usr/lib/libparted.so').is_file())
        self.assertTrue((self.root / 'var/lib/dpkg/info/libparted.list').is_file())
        self.assertFalse((self.root / 'usr/sbin/gparted').exists())

        shutil.rmtree(self.root)
        shutil.copytree(self.live, self.root, symlinks=True)
        self.assertEqual(self.separate(requested=['gparted'])['kept'], ['gparted', 'libparted'])
        self.assertTrue((self.root / 'usr/sbin/gparted').is_file())

    def test_upgrades_keep_new_packages_but_not_upgraded_live_ones(self):
        base, casper = package('base', '2'), package('casper', '2')
        packages = {key: value for key, value in self.live_packages.items() if key not in (self.base, self.casper)}
        self.edit_status({**packages, base: ['/usr/bin/base'], casper: ['/usr/share/casper/start']})
        (self.root / 'boot/initrd.img-7.0').write_text('casper image, rebuilt')
        self.separate()
        result = contents(self.root)
        self.assertEqual(result['usr/bin/base'], base)
        self.assertNotIn('usr/share/casper/start', result)
        self.assertEqual(self.packages(), {'base', 'dracut'})
        self.assertEqual(result['boot/initrd.img-7.0'], 'dracut image')

    def test_removed_original_package_stays_removed(self):
        packages = {key: value for key, value in self.live_packages.items() if key != self.base}
        shutil.rmtree(self.root / 'var/lib/dpkg')
        self.edit_status(packages)
        (self.root / 'usr/bin/base').unlink()
        self.separate()
        self.assertEqual(self.packages(), {'dracut'})
        self.assertFalse((self.root / 'usr/bin/base').exists())

    def test_guest_symlinks_never_lead_outside_the_image(self):
        outside = self.path / 'outside'
        outside.mkdir()
        # Identical to the live file, so only the symlink check protects it.
        shutil.copy2(self.live / 'etc/systemd/system/casper.service', outside / 'casper.service')
        shutil.rmtree(self.root / 'etc/systemd/system')
        (self.root / 'etc/systemd/system').symlink_to(outside)
        self.separate()
        self.assertTrue((outside / 'casper.service').is_file())

    def test_merged_usr_paths_in_package_lists_are_followed(self):
        for tree in (self.source, self.live, self.root):
            (tree / 'sbin').symlink_to('usr/sbin')
        listing = self.root / 'var/lib/dpkg/info/gparted.list'
        listing.write_text(listing.read_text().replace('/usr/sbin/gparted', '/sbin/gparted'))
        self.separate()
        self.assertFalse((self.root / 'usr/sbin/gparted').exists())
        self.assertTrue((self.root / 'sbin').is_symlink())


class InitramfsTests(unittest.TestCase):
    def test_reads_past_early_archives(self):
        self.assertIn(b'LAYERFS_PATH=a.live.squashfs', layers.initramfs_contents(initramfs('a.live.squashfs')))

    @unittest.skipUnless(shutil.which('zstd'), 'zstd unavailable')
    def test_reads_zstd(self):
        packed = subprocess.run(['zstd', '-qc'], input=cpio({'conf/layer': b'LAYERFS_PATH=x'}), stdout=subprocess.PIPE, check=True).stdout
        self.assertIn(b'LAYERFS_PATH=x', layers.initramfs_contents(cpio({'early': b''}) + packed))

    def test_damaged_archives_are_reported(self):
        with self.assertRaises(ValueError):
            layers.initramfs_contents(cpio({'early': b'x' * 50})[:100])


@unittest.skipUnless(ISO_TOOLS, 'ISO tools unavailable')
class UbuntuImageTests(ProjectFixture):
    def make_iso(self, boots=LIVE, names=UBUNTU, sources=SOURCES):
        tree = self.path / 'tree'
        (tree / 'casper').mkdir(parents=True)
        for name in names:
            guest = self.path / 'guests' / name
            (guest / 'etc').mkdir(parents=True)
            (guest / 'etc' / name).write_text(name)
            run(['mksquashfs', str(guest), str(tree / 'casper' / name), '-noappend', '-no-xattrs', '-processors', '1', '-quiet'])
        if boots:
            (tree / 'casper/initrd').write_bytes(initramfs(boots))
        if sources:
            (tree / 'casper/install-sources.yaml').write_text(sources)
        run(['xorriso', '-as', 'mkisofs', '-R', '-o', str(self.source), '-V', 'UBUNTU', str(tree)])
        return tree

    def prepare(self, selected=''):
        """Extract like the worker does, minus mounts and root ownership."""
        p = self.project
        info = inspect_iso(self.source, selected)
        stat = self.source.stat()
        p.save(inspection=info, squashfs_path=info['squashfs_path'], source_size=stat.st_size, source_mtime_ns=stat.st_mtime_ns,
               compression='gzip')
        shutil.copytree(self.path / 'tree', p.iso_tree)
        for index, name in enumerate(info['layer_chain']):
            layer = p.directory / 'layers' / str(index)
            shutil.copytree(self.path / 'guests' / Path(name).name, layer)
            shutil.copytree(layer, p.rootfs, dirs_exist_ok=True)
        (p.directory / '.extracted').touch()
        (p.directory / 'baseline-paths.json').write_text('[]')
        (p.rootfs / 'etc/edit').write_text('mine')

    def build(self):
        worker = Worker(self.project, os.getuid(), os.getgid(), 'build')
        self.log = []
        worker.emit = lambda kind, message, **_: self.log.append(message)
        worker.ensure_extracted = worker.check_storage = lambda *_: None

        def mount(command, target):
            # Stand in for OverlayFS, which needs root: later layers win.
            options = dict(item.split('=', 1) for item in command[command.index('-o') + 1].split(',') if '=' in item)
            for layer in reversed(options['lowerdir'].split(':')):
                shutil.copytree(layer, target, dirs_exist_ok=True, symlinks=True)
        worker.mount = mount
        run_tool = worker.run
        worker.run = lambda command, user=False, **options: run_tool(command, **options)
        with contextlib.redirect_stdout(None):
            worker.build()
        output = self.path / 'exported'
        shutil.rmtree(output, ignore_errors=True)
        run(['xorriso', '-osirrox', 'on', '-indev', str(self.project.output_path), '-extract', '/', str(output)])
        return output

    @staticmethod
    def files(squash):
        return {line.removeprefix('squashfs-root/etc/') for line in run(['unsquashfs', '-l', str(squash)]).splitlines() if '/etc/' in line}

    def test_selects_the_layer_the_iso_boots(self):
        self.make_iso()
        info = inspect_iso(self.source)
        self.assertEqual(info['squashfs_path'], '/casper/' + LIVE)
        self.assertEqual(info['boot_layer'], '/casper/' + LIVE)
        self.assertEqual([Path(path).name for path in info['layer_chain']], ['minimal.squashfs', 'minimal.standard.squashfs', LIVE])
        self.assertEqual(info['warnings'], [])
        other = inspect_iso(self.source, '/casper/minimal.standard.en.squashfs')
        self.assertIn('starts from ' + LIVE, other['warnings'][0])

    def test_boot_setting_outranks_names_and_missing_settings_fall_back(self):
        self.make_iso(boots='minimal.standard.en.squashfs')
        self.assertEqual(inspect_iso(self.source)['squashfs_path'], '/casper/minimal.standard.en.squashfs')
        paths = ['/casper/' + name for name in UBUNTU]
        with mock.patch('layers.initramfs_contents', side_effect=ValueError):
            self.assertEqual(layers.boot_layer(self.source, paths), '/casper/' + LIVE)
            self.assertEqual(layers.boot_layer(self.source, [path for path in paths if 'live' not in path]), '')

    def test_edits_reach_the_live_session_and_every_installer_choice(self):
        self.make_iso()
        self.prepare()
        output = self.build()
        self.assertIn('edit', self.files(output / 'casper' / LIVE))
        document = yaml.safe_load((output / 'casper/install-sources.yaml').read_text())
        self.assertEqual(document['kernel'], {'default': 'linux-generic'})
        self.assertEqual([entry['id'] for entry in document['sources']], ['ubuntu-desktop-minimal', 'ubuntu-desktop'])
        for entry in document['sources']:
            self.assertEqual(entry['type'], 'fsimage')
            self.assertFalse({'variations', 'preinstalled_langs'} & entry.keys())
            image = (output / 'casper' / entry['path']).resolve()
            self.assertEqual(image, (output / 'cube-editor/install.squashfs').resolve())
            self.assertEqual(self.files(image), {'edit', 'minimal.squashfs', 'minimal.standard.squashfs'})
        self.assertIn('./cube-editor/install.squashfs', (output / 'md5sum.txt').read_text())
        self.assertFalse((self.project.directory / 'install-root').exists())
        self.assertIn(LIVE, os.listdir(self.project.rootfs / 'etc'))

        # A second release starts again from the original installer settings.
        (self.project.rootfs / 'etc/second').touch()
        self.project.save(output_name='second.iso')
        self.assertIn('second', self.files(self.build() / 'cube-editor/install.squashfs'))

    def test_unknown_layered_installer_stops_unless_live_only(self):
        self.make_iso(sources='')
        self.prepare()
        with self.assertRaisesRegex(CubeError, 'does not recognize.*cube-editor --cli run .* --live-only'):
            self.build()
        self.assertFalse(self.project.output_path.exists())
        self.project.save(live_only=True)
        output = self.build()
        self.assertIn('edit', self.files(output / 'casper' / LIVE))
        self.assertFalse((output / 'cube-editor').exists())
        self.assertFalse(self.project.data['live_only'])

    def test_older_project_on_the_wrong_layer_stops(self):
        self.make_iso()
        self.prepare('/casper/minimal.standard.enhanced-secureboot.no-languages.squashfs')
        inspection = dict(self.project.data['inspection'])
        del inspection['boot_layer']
        self.project.save(inspection=inspection)
        with self.assertRaisesRegex(CubeError, 'Create a new project'):
            self.build()

    def test_single_filesystem_installed_as_is_needs_no_second_copy(self):
        source = 'sources:\n- {id: only, path: filesystem.squashfs, type: fsimage, size: 1, variant: desktop}\n'
        self.make_iso(boots='', names=['filesystem.squashfs'], sources=source)
        self.prepare()
        output = self.build()
        self.assertIn('edit', self.files(output / 'casper/filesystem.squashfs'))
        self.assertEqual((output / 'casper/install-sources.yaml').read_text(), source)
        self.assertFalse((output / 'cube-editor').exists())


class LiveOnlyCommandTests(ProjectFixture):
    def test_flag_applies_to_one_build(self):
        with mock.patch('engine.Engine.worker_command', return_value=['true']), \
             mock.patch('engine.Engine.run', return_value={'success': True}), contextlib.redirect_stdout(None):
            engine.main(['run', str(self.project.directory), 'build', '--live-only'])
            self.assertTrue(engine.Project.load(self.project.directory).data['live_only'])
            engine.main(['run', str(self.project.directory), 'build'])
            self.assertFalse(engine.Project.load(self.project.directory).data['live_only'])
            with contextlib.redirect_stderr(None):
                self.assertEqual(engine.main(['run', str(self.project.directory), 'extract', '--live-only']), 1)


if __name__ == '__main__':
    unittest.main()
