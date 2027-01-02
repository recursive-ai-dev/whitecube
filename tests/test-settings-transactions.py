#!/usr/bin/python3 -I
"""Exercise system setting write failures using real disposable files only."""
import contextlib
import importlib.machinery
import importlib.util
import io
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
loader = importlib.machinery.SourceFileLoader('settings_transactions', str(ROOT / 'libexec/cube-settings-helper'))
spec = importlib.util.spec_from_loader(loader.name, loader)
helper = importlib.util.module_from_spec(spec)
loader.exec_module(helper)


class Transactions(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        for name, filename in [('HOSTNAME', 'hostname'), ('HOSTS', 'hosts'),
                               ('LOCALTIME', 'localtime'), ('TIMEZONE', 'timezone'),
                               ('KEYBOARD', 'keyboard'), ('SYSTEM_LOCK', 'lock'), ('ZONEINFO', 'zoneinfo')]:
            patcher = mock.patch.object(helper, name, self.root / filename)
            patcher.start()
            self.addCleanup(patcher.stop)
        patcher = mock.patch.object(helper, 'require_root')
        patcher.start()
        self.addCleanup(patcher.stop)
        helper.HOSTNAME.write_text('old-name\n')
        helper.HOSTNAME.chmod(0o640)
        helper.HOSTS.write_text('127.0.0.1 localhost\n127.0.1.1 old-name\n127.0.1.10 unrelated\n')
        helper.ZONEINFO.mkdir()
        (helper.ZONEINFO / 'UTC').write_bytes(b'UTC zone fixture')
        (helper.ZONEINFO / 'Old').write_bytes(b'old zone fixture')

    def leftovers(self):
        return list(self.root.glob('.*.whitecube-*'))

    def test_hostname_is_complete_before_kernel_change_and_preserves_mode(self):
        def applied(*argv, **kwargs):
            self.assertEqual(argv, ('/usr/bin/hostname', 'new-name'))
            self.assertEqual(helper.HOSTNAME.read_text(), 'new-name\n')
            hosts = helper.HOSTS.read_text()
            self.assertIn('127.0.1.1\tnew-name\n', hosts)
            self.assertIn('127.0.1.10 unrelated\n', hosts)
            self.assertNotIn('old-name', hosts)
        with mock.patch.object(helper, 'run', side_effect=applied), mock.patch.object(helper, 'emit'):
            helper.set_hostname('new-name')
        self.assertEqual(helper.HOSTNAME.stat().st_mode & 0o777, 0o640)
        self.assertFalse(self.leftovers())

    def test_second_rename_failure_restores_first_file_and_never_applies(self):
        before = {path: path.read_bytes() for path in (helper.HOSTNAME, helper.HOSTS)}
        replace = os.replace
        failed = False
        def interrupted(source, target):
            nonlocal failed
            if target == helper.HOSTS and not failed:
                failed = True
                raise OSError('injected disk failure')
            return replace(source, target)
        with mock.patch.object(helper.os, 'replace', side_effect=interrupted), mock.patch.object(helper, 'run') as run:
            with self.assertRaisesRegex(OSError, 'injected disk failure'):
                helper.set_hostname('new-name')
        run.assert_not_called()
        for path, data in before.items():
            self.assertEqual(path.read_bytes(), data)
        self.assertFalse(self.leftovers())

    def test_failed_runtime_apply_restores_files(self):
        before = helper.HOSTNAME.read_bytes(), helper.HOSTS.read_bytes()
        with mock.patch.object(helper, 'run', side_effect=SystemExit(1)):
            with self.assertRaises(SystemExit):
                helper.set_hostname('new-name')
        self.assertEqual((helper.HOSTNAME.read_bytes(), helper.HOSTS.read_bytes()), before)
        self.assertFalse(self.leftovers())

    def test_prepare_failure_does_not_change_any_destination(self):
        before = helper.HOSTNAME.read_bytes()
        stage = helper.stage_system_file
        def fail_second(path, state):
            if path == helper.HOSTS:
                raise OSError('cannot stage hosts')
            return stage(path, state)
        with mock.patch.object(helper, 'stage_system_file', side_effect=fail_second):
            with self.assertRaisesRegex(OSError, 'cannot stage hosts'):
                helper.set_hostname('new-name')
        self.assertEqual(helper.HOSTNAME.read_bytes(), before)
        self.assertFalse(self.leftovers())

    def test_rollback_does_not_overwrite_an_unrelated_concurrent_edit(self):
        def fail_after_external_edit():
            helper.HOSTS.write_text('external editor retained\n')
            raise RuntimeError('apply failed')
        with self.assertRaisesRegex(RuntimeError, 'changed by another process'):
            helper.replace_system_files({helper.HOSTNAME: 'new\n', helper.HOSTS: 'new hosts\n'}, fail_after_external_edit)
        self.assertEqual(helper.HOSTNAME.read_text(), 'old-name\n')
        self.assertEqual(helper.HOSTS.read_text(), 'external editor retained\n')
        self.assertFalse(self.leftovers())

    def test_timezone_replaces_regular_localtime_and_restores_on_failure(self):
        helper.LOCALTIME.write_bytes(b'old binary timezone')
        helper.TIMEZONE.write_text('Old\n')
        replace = os.replace
        def fail_timezone(source, target):
            if target == helper.TIMEZONE:
                raise OSError('timezone cannot be written')
            return replace(source, target)
        with mock.patch.object(helper.os, 'replace', side_effect=fail_timezone):
            with self.assertRaises(OSError):
                helper.set_timezone('UTC')
        self.assertFalse(helper.LOCALTIME.is_symlink())
        self.assertEqual(helper.LOCALTIME.read_bytes(), b'old binary timezone')
        self.assertEqual(helper.TIMEZONE.read_text(), 'Old\n')
        with mock.patch.object(helper, 'emit'):
            helper.set_timezone('UTC')
        self.assertEqual(os.readlink(helper.LOCALTIME), str(helper.ZONEINFO / 'UTC'))
        self.assertEqual(helper.TIMEZONE.read_text(), 'UTC\n')

    def test_timezone_rollback_preserves_previous_symlink(self):
        helper.LOCALTIME.symlink_to(helper.ZONEINFO / 'Old')
        replace = os.replace
        def fail_timezone(source, target):
            if target == helper.TIMEZONE:
                raise OSError('cannot create timezone')
            return replace(source, target)
        with mock.patch.object(helper.os, 'replace', side_effect=fail_timezone):
            with self.assertRaises(OSError):
                helper.set_timezone('UTC')
        self.assertEqual(os.readlink(helper.LOCALTIME), str(helper.ZONEINFO / 'Old'))
        self.assertFalse(helper.TIMEZONE.exists())

    def test_keyboard_failure_restores_config_and_preserves_unrelated_lines(self):
        original = '# local settings\nXKBMODEL="pc105"\nXKBLAYOUT="us"\nXKBLAYOUT="de"\n'
        helper.KEYBOARD.write_text(original)
        with mock.patch.object(helper.os, 'access', return_value=True), mock.patch.object(helper, 'run', side_effect=RuntimeError('setupcon failed')):
            with self.assertRaisesRegex(RuntimeError, 'setupcon failed'):
                helper.console_keyboard('ca', '')
        self.assertEqual(helper.KEYBOARD.read_text(), original)
        with mock.patch.object(helper.os, 'access', return_value=True), mock.patch.object(helper, 'run'), mock.patch.object(helper, 'emit'):
            helper.console_keyboard('ca', '')
        self.assertIn('XKBMODEL="pc105"', helper.KEYBOARD.read_text())
        self.assertEqual(helper.KEYBOARD.read_text().count('XKBLAYOUT="ca"'), 2)

    def test_lock_symlink_is_refused_without_touching_target(self):
        sentinel = self.root / 'sentinel'
        sentinel.write_text('unchanged')
        helper.SYSTEM_LOCK.symlink_to(sentinel)
        with self.assertRaises(OSError):
            with helper.system_config_lock():
                self.fail('unsafe lock accepted')
        self.assertEqual(sentinel.read_text(), 'unchanged')

    def test_validation_and_missing_setupcon_do_not_open_transaction(self):
        with mock.patch.object(helper, 'system_config_lock') as lock, contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                helper.set_hostname('../bad')
            with mock.patch.object(helper.os, 'access', return_value=False):
                with self.assertRaises(SystemExit):
                    helper.console_keyboard('us', '')
        lock.assert_not_called()


class HelperPowerAndSystem(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        for name, sub in [('POWER', 'power_supply'), ('BACKLIGHT', 'backlight'),
                          ('HOSTNAME', 'hostname'), ('LOCALTIME', 'localtime'), ('TIMEZONE', 'timezone')]:
            path = self.root / sub
            if name in ('POWER', 'BACKLIGHT'):
                path.mkdir()
            patcher = mock.patch.object(helper, name, path)
            patcher.start()
            self.addCleanup(patcher.stop)

    def test_power_skips_device_batteries_and_clamps_backlight(self):
        bat = helper.POWER / 'BAT0'
        bat.mkdir()
        (bat / 'type').write_text('Battery\n')
        (bat / 'scope').write_text('System\n')
        (bat / 'capacity').write_text('80\n')
        (bat / 'status').write_text('Discharging\n')
        hid = helper.POWER / 'hid-mouse'
        hid.mkdir()
        (hid / 'type').write_text('Battery\n')
        (hid / 'scope').write_text('Device\n')
        (hid / 'capacity').write_text('45\n')
        ac = helper.POWER / 'AC'
        ac.mkdir()
        (ac / 'type').write_text('Mains\n')
        (ac / 'online').write_text('1\n')
        broken = helper.BACKLIGHT / '00_broken'
        broken.mkdir()
        (broken / 'max_brightness').write_text('0\n')
        (broken / 'brightness').write_text('5\n')
        bl = helper.BACKLIGHT / 'intel_backlight'
        bl.mkdir()
        (bl / 'max_brightness').write_text('200\n')
        (bl / 'brightness').write_text('250\n')
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            helper.power()
        lines = buf.getvalue().splitlines()
        self.assertIn('battery\tBAT0\t80\tDischarging\t\t', lines)
        self.assertIn('ac\tAC\tonline', lines)
        self.assertIn('backlight\tintel_backlight\t100', lines)
        self.assertFalse(any('hid-mouse' in l for l in lines))
        self.assertFalse(any('00_broken' in l for l in lines))

    def test_brightness_picks_usable_backlight_and_rejects_all_zero(self):
        broken = helper.BACKLIGHT / 'acpi_video0'
        broken.mkdir()
        (broken / 'max_brightness').write_text('0\n')
        (broken / 'brightness').write_text('0\n')
        bl = helper.BACKLIGHT / 'intel_backlight'
        bl.mkdir()
        (bl / 'max_brightness').write_text('400\n')
        (bl / 'brightness').write_text('10\n')
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'emit') as emit:
            helper.brightness('50')
        self.assertEqual((bl / 'brightness').read_text(), '200')
        self.assertEqual((broken / 'brightness').read_text(), '0\n')
        emit.assert_called_once_with('ok', 'brightness', '50')
        (bl / 'max_brightness').write_text('0\n')
        with mock.patch.object(helper, 'require_root'), contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                helper.brightness('50')

    def test_backlight_prefers_raw_over_firmware_and_detects_usbc_charger(self):
        fw = helper.BACKLIGHT / 'acpi_video0'
        fw.mkdir()
        (fw / 'type').write_text('firmware\n')
        (fw / 'max_brightness').write_text('100\n')
        (fw / 'brightness').write_text('10\n')
        raw = helper.BACKLIGHT / 'intel_backlight'
        raw.mkdir()
        (raw / 'type').write_text('raw\n')
        (raw / 'max_brightness').write_text('1000\n')
        (raw / 'brightness').write_text('500\n')
        usbc = helper.POWER / 'ucsi-source-psy-USBC000:001'
        usbc.mkdir()
        (usbc / 'type').write_text('USB_PD\n')
        (usbc / 'online').write_text('1\n')
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            helper.power()
        lines = buf.getvalue().splitlines()
        self.assertIn('ac\tucsi-source-psy-USBC000:001\tonline', lines)
        bl_lines = [l for l in lines if l.startswith('backlight\t')]
        self.assertEqual(bl_lines[0], 'backlight\tintel_backlight\t50')
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'emit'):
            helper.brightness('75')
        self.assertEqual((raw / 'brightness').read_text(), '750')
        self.assertEqual((fw / 'brightness').read_text(), '10\n')

    def test_system_reads_configured_paths_and_cli_flags(self):
        helper.HOSTNAME.write_text('cube-box\n')
        helper.TIMEZONE.write_text('America/Toronto\n')
        buf = io.StringIO()
        with mock.patch.object(helper, 'run', return_value=mock.Mock(stdout='')), contextlib.redirect_stdout(buf):
            helper.system()
        lines = buf.getvalue().splitlines()
        self.assertIn('sys\thostname\tcube-box', lines)
        self.assertIn('sys\ttimezone\tAmerica/Toronto', lines)
        for flag, expected in (('--help', 'usage:'), ('--version', 'cube-settings-helper')):
            out = io.StringIO()
            with mock.patch.object(helper.sys, 'argv', ['cube-settings-helper', flag]), contextlib.redirect_stdout(out):
                helper.main()
            self.assertIn(expected, out.getvalue())
        with mock.patch.object(helper.sys, 'argv', ['cube-settings-helper', 'no-such-cmd']), contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as ctx:
                helper.main()
            self.assertEqual(ctx.exception.code, 1)

    def test_audit_log_records_and_never_raises(self):
        with mock.patch.object(helper.syslog, 'syslog') as record:
            helper.audit_log('bus-set-restart-failed', '3')
        record.assert_called_once_with(helper.syslog.LOG_WARNING, "%s %s", 'bus-set-restart-failed', '3')
        with mock.patch.object(helper.syslog, 'openlog', side_effect=OSError('no journal')):
            helper.audit_log('bus-set-restart-failed', '3')  # logging must not raise

    def test_failed_bus_restart_keeps_saved_settings(self):
        # Regression: audit_log was called but never defined, so a failed
        # systemctl restart raised NameError, which rolled back the saved
        # bus.conf in replace_system_files and escaped as a traceback.
        saved = {}
        def apply_changes(changes, apply=None):
            saved.update(changes)
            if apply:
                apply()
        user = mock.Mock(pw_name='cube-user', pw_dir='/home/cube-user', pw_uid=1000)
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper, 'caller', return_value=user), \
             mock.patch.object(helper, 'replace_system_files', side_effect=apply_changes), \
             mock.patch.object(helper, 'system_config_lock', return_value=contextlib.nullcontext()), \
             mock.patch.object(helper.subprocess, 'run', return_value=mock.Mock(returncode=3)) as run, \
             mock.patch.object(helper.syslog, 'syslog') as record, \
             mock.patch.object(helper, 'emit') as emit:
            helper.bus_set('', '1', 'kill', '0', '/etc/whitecube/bus-extra.conf', 'org.example.*', '')
        run.assert_called_once()
        self.assertEqual(run.call_args.args[0],
                         ['/usr/bin/systemctl', '--user', 'restart', 'whitecube-bus.service'])
        record.assert_called_once()
        self.assertIn('bus-set-restart-failed', record.call_args.args)
        self.assertEqual(record.call_args.args[-1], '3')
        self.assertTrue(any('socket=' in text for text in saved.values()))
        emit.assert_called_once_with('ok', 'bus', '', '1', 'kill', '0', '/etc/whitecube/bus-extra.conf')


class HelperRootAndSession(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        for name, sub in [('SUDOERS_FILE', 'sudoers.d/whitecube-settings'),
                          ('BACKUP_ROOT', 'backups'),
                          ('SYSTEM_LOCK', 'lock'),
                          ('HOSTNAME', 'hostname'),
                          ('HOSTS', 'hosts')]:
            path = self.root / sub
            path.parent.mkdir(parents=True, exist_ok=True)
            patcher = mock.patch.object(helper, name, path)
            patcher.start()
            self.addCleanup(patcher.stop)

    def test_sudoers_classification(self):
        self.assertEqual(helper.sudoers_classify(helper.HARDENED_SUDOERS), 'hardened')
        legacy = (ROOT / 'data/sudoers/whitecube-settings').read_text()
        self.assertEqual(helper.sudoers_classify(legacy), 'legacy')
        self.assertEqual(helper.sudoers_classify(''), 'empty')
        self.assertEqual(helper.sudoers_classify('%wheel ALL=(root) ALL\n'), 'custom')

    def test_hardened_sudoers_matches_real_visudo(self):
        import shutil, subprocess
        if not shutil.which('visudo'):
            self.skipTest('visudo not installed')
        tmp = self.root / 'check-sudoers'
        tmp.write_text(helper.HARDENED_SUDOERS)
        done = subprocess.run(['visudo', '-c', '-f', str(tmp)], capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_sudoers_install_validates_backs_up_and_installs_0440(self):
        helper.SUDOERS_FILE.write_text('# old rule\n')
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run', return_value=mock.Mock(returncode=0, stdout='', stderr='')) as run_mock, \
             mock.patch.object(helper, 'audit_log') as audit, \
             mock.patch.object(helper, 'emit') as emit:
            helper.sudoers_install()
        self.assertEqual(helper.SUDOERS_FILE.stat().st_mode & 0o777, 0o440)
        self.assertEqual(helper.sudoers_classify(helper.SUDOERS_FILE.read_text()), 'hardened')
        backups = list(helper.BACKUP_ROOT.glob('sudoers-*/whitecube-settings'))
        self.assertEqual(len(backups), 1)
        self.assertEqual(backups[0].read_text(), '# old rule\n')
        self.assertEqual(run_mock.call_args.args[:3], ('/usr/sbin/visudo', '-c', '-f'))
        audit.assert_called_once_with('sudoers-install', 'hardened')
        emit.assert_called_once_with('ok', 'sudoers-install', 'hardened')

    def test_sudoers_install_rejects_bad_visudo_without_replacing(self):
        helper.SUDOERS_FILE.write_text('# keep me\n')
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run', return_value=mock.Mock(returncode=1, stdout='', stderr='parse error')), \
             contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                helper.sudoers_install()
        self.assertEqual(helper.SUDOERS_FILE.read_text(), '# keep me\n')

    def test_session_rpc_handles_commands_errors_and_quit(self):
        import json
        r_fd, w_fd = os.pipe()
        requests = [
            json.dumps({'id': 1, 'cmd': 'check-root', 'args': []}),
            json.dumps({'id': 2, 'cmd': 'sysctl-set', 'args': ['bad.key', '1']}),
            json.dumps({'id': 3, 'cmd': 'session', 'args': []}),
            json.dumps({'id': 4, 'cmd': 'quit', 'args': []}),
        ]
        os.write(w_fd, ('\n'.join(requests) + '\n').encode('utf-8'))
        os.close(w_fd)
        user = mock.Mock(pw_uid=1000, pw_name='cube-user', pw_dir='/home/cube-user')
        out = io.StringIO()
        try:
            with os.fdopen(r_fd, 'r', encoding='utf-8') as fake_in, \
                 mock.patch.object(helper, 'require_root'), \
                 mock.patch.object(helper, 'caller', return_value=user), \
                 mock.patch.object(helper, 'audit_log'), \
                 mock.patch.object(helper.sys, 'stdin', fake_in), \
                 mock.patch.object(helper.sys, 'stdout', out):
                helper.session()
        except Exception:
            raise
        lines = [json.loads(l) for l in out.getvalue().splitlines() if l.strip()]
        self.assertTrue(lines[0]['ready'])
        self.assertEqual(lines[1]['id'], 1)
        self.assertTrue(lines[1]['ok'])
        self.assertIn('ok\troot\t1000', lines[1]['stdout'])
        self.assertEqual(lines[2]['id'], 2)
        self.assertFalse(lines[2]['ok'])
        self.assertIn('vm., net., kernel., or fs.', lines[2]['stderr'])
        self.assertEqual(lines[3]['id'], 3)
        self.assertFalse(lines[3]['ok'])
        self.assertEqual(lines[4]['id'], 4)
        self.assertTrue(lines[4]['ok'])


class HelperLowLevelConfig(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        patches = [
            ('SYSTEM_LOCK', 'lock'),
            ('SYSCTL_FILE', 'sysctl.d/99-whitecube.conf'),
            ('PROC_SYS', 'proc_sys'),
            ('PROC_MODULES', 'proc_modules'),
            ('PROC_SWAPS', 'proc_swaps'),
            ('PROC_CMDLINE', 'proc_cmdline'),
            ('MODULES_LOAD_FILE', 'modules-load.d/whitecube.conf'),
            ('MODPROBE_BLACKLIST_FILE', 'modprobe.d/whitecube-blacklist.conf'),
            ('CPUFREQ_ROOT', 'sys_cpu'),
            ('GRUB_DEFAULT', 'default/grub'),
            ('LOGIND_DROPIN', 'systemd/logind.conf.d/99-whitecube.conf'),
            ('LOGIND_BASE', 'systemd/logind.conf'),
            ('JOURNALD_DROPIN', 'systemd/journald.conf.d/99-whitecube.conf'),
            ('JOURNALD_BASE', 'systemd/journald.conf'),
            ('LIMITS_FILE', 'security/limits.d/99-whitecube.conf'),
            ('HOSTS', 'hosts'),
            ('SYS_WHITECUBE_CONF', 'whitecube/config'),
        ]
        for name, sub in patches:
            path = self.root / sub
            path.parent.mkdir(parents=True, exist_ok=True)
            patcher = mock.patch.object(helper, name, path)
            patcher.start()
            self.addCleanup(patcher.stop)
        (helper.PROC_SYS / 'vm').mkdir(parents=True)
        (helper.PROC_SYS / 'vm/swappiness').write_text('60\n')
        (helper.PROC_SYS / 'kernel').mkdir(parents=True)
        (helper.PROC_SYS / 'kernel/kptr_restrict').write_text('1\n')
        (helper.PROC_SYS / 'net/ipv4').mkdir(parents=True)
        (helper.PROC_SYS / 'net/ipv4/tcp_syncookies').write_text('1\n')
        (helper.PROC_SYS / 'net/ipv4/tcp_congestion_control').write_text('cubic\n')
        (helper.PROC_SYS / 'net/ipv4/tcp_available_congestion_control').write_text('cubic bbr\n')
        helper.HOSTS.write_text('127.0.0.1\tlocalhost\n127.0.1.1\tcube\n')
        helper.SYS_WHITECUBE_CONF.write_text('# defaults\ntab_w=160\nbg=06080d\n')
        helper.GRUB_DEFAULT.write_text('# grub\nGRUB_TIMEOUT=5\nGRUB_CMDLINE_LINUX_DEFAULT="quiet"\n')

    def test_sysctl_set_persists_applies_and_rolls_back_on_kernel_reject(self):
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run') as run_mock, \
             mock.patch.object(helper, 'audit_log'), \
             mock.patch.object(helper, 'emit'):
            helper.sysctl_set('vm.swappiness', '15')
        self.assertIn('vm.swappiness = 15', helper.SYSCTL_FILE.read_text())
        run_mock.assert_called_once_with('/usr/sbin/sysctl', '-w', 'vm.swappiness=15', timeout=10, check=True)
        # Failure on sysctl -w rolls back the file
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run', side_effect=SystemExit(1)), \
             mock.patch.object(helper, 'audit_log'):
            with self.assertRaises(SystemExit):
                helper.sysctl_set('vm.swappiness', '99')
        self.assertIn('vm.swappiness = 15', helper.SYSCTL_FILE.read_text())
        # Reset removes the override
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'audit_log'), mock.patch.object(helper, 'emit'):
            helper.sysctl_reset('vm.swappiness')
        self.assertFalse(helper.SYSCTL_FILE.exists())

    def test_sysctl_validation_rejects_bad_keys_and_out_of_range(self):
        with mock.patch.object(helper, 'require_root'), contextlib.redirect_stderr(io.StringIO()):
            for k, v in (('etc.passwd', '1'), ('vm.swappiness', '999'), ('vm.swappiness', 'abc'),
                         ('kernel.kptr_restrict', '9'), ('net.ipv4.tcp_congestion_control', 'invalid_cc')):
                with self.assertRaises(SystemExit):
                    helper.sysctl_set(k, v)

    def test_cpu_set_governor_turbo_and_smt(self):
        cpu0 = helper.CPUFREQ_ROOT / 'cpu0/cpufreq'
        cpu0.mkdir(parents=True)
        (cpu0 / 'scaling_available_governors').write_text('performance powersave\n')
        (cpu0 / 'scaling_governor').write_text('powersave\n')
        pstate = helper.CPUFREQ_ROOT / 'intel_pstate'
        pstate.mkdir(parents=True)
        (pstate / 'no_turbo').write_text('0\n')
        smt = helper.CPUFREQ_ROOT / 'smt'
        smt.mkdir(parents=True)
        (smt / 'control').write_text('on\n')
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'audit_log'), mock.patch.object(helper, 'emit'):
            helper.cpu_set('governor', 'performance')
            helper.cpu_set('turbo', 'off')
            helper.cpu_set('smt', 'off')
        self.assertEqual((cpu0 / 'scaling_governor').read_text().strip(), 'performance')
        self.assertEqual((pstate / 'no_turbo').read_text().strip(), '1')
        self.assertEqual((smt / 'control').read_text().strip(), 'off')

    def test_modules_autoload_and_blacklist_transactions(self):
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'audit_log'), mock.patch.object(helper, 'emit'):
            helper.module_action('autoload-add', 'wireguard')
            helper.module_action('blacklist-add', 'uvcvideo')
        self.assertIn('wireguard', helper.MODULES_LOAD_FILE.read_text())
        bl = helper.MODPROBE_BLACKLIST_FILE.read_text()
        self.assertIn('blacklist uvcvideo', bl)
        self.assertIn('install uvcvideo /bin/true', bl)
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'audit_log'), mock.patch.object(helper, 'emit'):
            helper.module_action('blacklist-remove', 'uvcvideo')
            helper.module_action('autoload-remove', 'wireguard')
        self.assertNotIn('uvcvideo', helper.MODPROBE_BLACKLIST_FILE.read_text())
        self.assertNotIn('wireguard', helper.MODULES_LOAD_FILE.read_text())

    def test_grub_set_rejects_shell_injection_and_rolls_back_on_failure(self):
        with mock.patch.object(helper, 'require_root'), contextlib.redirect_stderr(io.StringIO()):
            for bad_t, bad_cmd in (('99', 'quiet'), ('5', 'quiet $(id)'), ('5', 'quiet;rm -rf /'), ('5', 'quiet "bad"')):
                with self.assertRaises(SystemExit):
                    helper.grub_set(bad_t, bad_cmd)
        before = helper.GRUB_DEFAULT.read_text()
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run', side_effect=SystemExit(1)):
            with self.assertRaises(SystemExit):
                helper.grub_set('3', 'quiet splash')
        self.assertEqual(helper.GRUB_DEFAULT.read_text(), before)
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run') as run_mock, \
             mock.patch.object(helper, 'audit_log'), \
             mock.patch.object(helper, 'emit'):
            helper.grub_set('3', 'quiet splash i915.modeset=1')
        self.assertIn('GRUB_TIMEOUT=3', helper.GRUB_DEFAULT.read_text())
        self.assertIn('GRUB_CMDLINE_LINUX_DEFAULT="quiet splash i915.modeset=1"', helper.GRUB_DEFAULT.read_text())
        run_mock.assert_called_once_with('/usr/sbin/update-grub', timeout=60, check=True)

    def test_logind_journald_limits_hosts_and_sysconf(self):
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper, 'run') as run_mock, \
             mock.patch.object(helper, 'audit_log'), \
             mock.patch.object(helper, 'emit'):
            helper.logind_set('lock', 'ignore', 'suspend', 'default', 'lock', '15min')
            helper.journald_set('persistent', '250M', '64M', '14day', 'yes')
            helper.limits_set('65536', '32768', 'unlimited', '0')
            helper.hosts_add('10.0.0.5', 'devbox dev.local')
            helper.sysconf_set('tab_w', '200')
        self.assertIn('HandleLidSwitch=lock', helper.LOGIND_DROPIN.read_text())
        self.assertIn('SystemMaxUse=250M', helper.JOURNALD_DROPIN.read_text())
        self.assertIn('* hard nofile 65536', helper.LIMITS_FILE.read_text())
        self.assertIn('10.0.0.5\tdevbox dev.local', helper.HOSTS.read_text())
        self.assertIn('tab_w=200', helper.SYS_WHITECUBE_CONF.read_text())
        self.assertIn('# defaults', helper.SYS_WHITECUBE_CONF.read_text())
        self.assertTrue(run_mock.called)
        # Protected loopback host cannot be removed
        with mock.patch.object(helper, 'require_root'), contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                helper.hosts_remove('127.0.0.1', 'localhost')
        with mock.patch.object(helper, 'require_root'), mock.patch.object(helper, 'audit_log'), mock.patch.object(helper, 'emit'):
            helper.hosts_remove('10.0.0.5', 'devbox')
            helper.sysconf_reset('tab_w')
        self.assertNotIn('10.0.0.5', helper.HOSTS.read_text())
        self.assertNotIn('tab_w=', helper.SYS_WHITECUBE_CONF.read_text())

    def test_firewall_rule_and_net_lockdown_validation(self):
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper, 'run') as run_mock, \
             mock.patch.object(helper, 'audit_log'), \
             mock.patch.object(helper, 'emit'):
            helper.firewall_rule('allow', '22', 'tcp', '192.168.1.0/24')
            helper.firewall_rule('delete', '2', 'any', '')
        self.assertEqual(run_mock.call_args_list[0].args,
                         ('/usr/sbin/ufw', 'allow', 'from', '192.168.1.0/24', 'to', 'any', 'port', '22', 'proto', 'tcp'))
        self.assertEqual(run_mock.call_args_list[1].args, ('/usr/sbin/ufw', '--force', 'delete', '2'))
        with mock.patch.object(helper, 'require_root'), contextlib.redirect_stderr(io.StringIO()):
            for args in (('allow', '99999', 'tcp', ''), ('allow', '80:80', 'tcp', ''),
                         ('allow', '80:90', 'any', ''), ('allow', '22', 'tcp', 'not-an-ip'),
                         ('delete', '0', 'any', '')):
                with self.assertRaises(SystemExit):
                    helper.firewall_rule(*args)
        with mock.patch.object(helper, 'require_root'), \
             mock.patch.object(helper.os, 'access', return_value=True), \
             mock.patch.object(helper, 'run') as sw_run, \
             mock.patch.object(helper, 'audit_log'), \
             mock.patch.object(helper, 'emit'):
            helper.net_lockdown('off', '1', '0')
            helper.net_lockdown('on', '0', '1')
        self.assertEqual(sw_run.call_args_list[0].args, (helper.NET_SWITCH, 'off', '--persist', '--no-loopback'))
        self.assertEqual(sw_run.call_args_list[1].args, (helper.NET_SWITCH, 'on'))


if __name__ == '__main__':
    unittest.main(verbosity=2)
