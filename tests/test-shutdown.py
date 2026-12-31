#!/usr/bin/env python3
"""Shutdown signals must take the compositor's own clean path: exit status 0 and
startup programs stopped. Isolated headless runs; never touches the active desktop."""
import argparse
import os
import select
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--compositor', type=Path, default=Path(__file__).resolve().parent.parent / 'build' / 'whitecube')
parser.add_argument('--require-headless', action='store_true', help='fail instead of skipping if the sandbox denies a private socket')
options = parser.parse_args()


# The compositor syncs its layout file before it runs the startup command. On a
# busy disk that can outlast the limits below, so keep the files in memory.
memory = '/dev/shm' if os.access('/dev/shm', os.W_OK | os.X_OK) else None


def wait_for(condition, what):
    deadline = time.monotonic() + 5
    while not condition():
        assert time.monotonic() < deadline, what
        time.sleep(.02)


def running(pid):
    try:
        return Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[0] != 'Z'
    except FileNotFoundError:
        return False


def check(number, lock_screen=False):
    name = signal.Signals(number).name + (' with the screen locked' if lock_screen else '')
    with tempfile.TemporaryDirectory(prefix='whitecube-shutdown-', dir=memory) as temp:
        root = Path(temp)
        runtime, home, started = root / 'runtime', root / 'home', root / 'startup.pid'
        runtime.mkdir(mode=0o700)
        home.mkdir(mode=0o700)
        probe = socket.socket(socket.AF_UNIX)
        try:
            probe.bind(str(runtime / 'probe'))
        except PermissionError:
            if options.require_headless:
                raise
            print('SKIP: sandbox denies the private headless Wayland socket (rerun on the host)')
            raise SystemExit(77)
        finally:
            probe.close()
        (runtime / 'probe').unlink()
        env = dict(os.environ, HOME=str(home), XDG_STATE_HOME=str(root / 'state'), XDG_RUNTIME_DIR=str(runtime),
                   WLR_BACKENDS='headless', WLR_RENDERER='pixman', WLR_HEADLESS_OUTPUTS='1',
                   WAYLAND_DISPLAY='', STARTED=str(started))
        for variable in ('DISPLAY', 'DBUS_SESSION_BUS_ADDRESS', 'XDG_CONFIG_HOME'):
            env.pop(variable, None)
        # Stands in for the wallpaper, bar and audio programs the session starts.
        startup = 'sleep 60 & echo $! > "$STARTED.tmp"; mv "$STARTED.tmp" "$STARTED"; wait'
        child = locker = None
        with (root / 'compositor.log').open('w+') as log:
            process = subprocess.Popen([str(options.compositor.resolve()), '-s', startup], env=env, stdout=log, stderr=log)
            try:
                wait_for(started.exists, 'startup command did not run')
                child = int(started.read_text())
                if lock_screen:
                    ready_read, ready_write = os.pipe()
                    locker = subprocess.Popen(['swaylock', '-c', '111827', '--ready-fd', str(ready_write)],
                                              env=dict(env, WAYLAND_DISPLAY='wayland-0'), stdout=log, stderr=log,
                                              pass_fds=(ready_write,))
                    os.close(ready_write)
                    try:
                        assert select.select([ready_read], [], [], 5)[0] and os.read(ready_read, 1), 'swaylock did not lock'
                    finally:
                        os.close(ready_read)
                process.send_signal(number)
                status = process.wait(timeout=10)
                assert status == 0, f'{name}: compositor exited with status {status}'
                wait_for(lambda: not running(child), f'{name}: a startup program outlived the compositor')
                assert (runtime / 'whitecube-idle').read_text() == '0', f'{name}: cleanup did not run'
            except BaseException:
                log.flush()
                print((root / 'compositor.log').read_text()[-4000:])
                raise
            finally:
                for proc in (process, locker):
                    if proc is not None:
                        if proc.poll() is None:
                            proc.kill()
                        proc.wait()
                if child is not None and running(child):
                    os.kill(child, signal.SIGKILL)


for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    check(number)
locked = shutil.which('swaylock') is not None
if locked:
    check(signal.SIGTERM, lock_screen=True)
print('shutdown: TERM, INT and HUP exit cleanly and stop startup programs' +
      ('; so does TERM while locked' if locked else '; swaylock unavailable'))
