"""Shared test fixtures: stubs for the modules not shipped in this upload.

app.py / engine.py expect a sibling ``pipeline`` package (files, model_presets,
corpus_artifacts, export_notebook, parquet_io, preview, benchmark,
export_model, train_supervisor) and a ``cube_theme`` GTK layer. The production
environment provides them; here they are replaced with faithful minimal stubs
so the five application modules can be imported and their logic tested.
"""
import json
import os
import sys
import tempfile
import types
from pathlib import Path

import pytest

APP_DIR = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(APP_DIR))


def _write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')


def install_stubs(tmp_path):
    """Create pipeline/cube_theme/export_notebook stubs inside tmp_path."""
    pipeline = tmp_path / 'pipeline'
    _write(pipeline / 'files.py', '''\
import json, os, tempfile
from pathlib import Path

def atomic_json(path, payload):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, staging = tempfile.mkstemp(prefix=f'.{path.name}-', dir=path.parent)
    with os.fdopen(descriptor, 'w', encoding='utf-8') as handle:
        json.dump(payload, handle, ensure_ascii=False)
    os.replace(staging, path)
''')
    _write(pipeline / 'model_presets.py', '''\
MODEL_PRESETS = {
    '1m': {'parameters': 1_000_000, 'width': 64},
    '2m': {'parameters': 2_000_000, 'width': 96},
    '6m': {'parameters': 6_000_000, 'width': 128},
}
DESKTOP_SIZES = ('1m', '2m', '6m')
''')
    _write(pipeline / 'corpus_artifacts.py', '''\
import json
from pathlib import Path

def corpus_metadata(folder):
    path = Path(folder) / 'corpus.json'
    if not path.is_file():
        raise ValueError('not a prepared corpus')
    return json.loads(path.read_text(encoding='utf-8'))
''')
    _write(pipeline / 'parquet_io.py', '''\
def support():
    return {'available': False, 'provider': None, 'error': 'stubbed'}
''')
    _write(pipeline / 'export_notebook.py', '''\
import re
from pathlib import Path

CHECKPOINT_KIND = re.compile(r'^(best|latest|step\\d{8,})$')
KERNEL_NAME = 'whitecube-trainer'

def checkpoint_file(directory, kind):
    if not CHECKPOINT_KIND.match(kind or ''):
        raise ValueError('unknown checkpoint kind: ' + str(kind))
    return str(Path(directory) / f'ckpt_{kind}.pt')

def slug(name):
    return re.sub(r'[^A-Za-z0-9._-]+', '-', name).strip('-') or 'run'

def bundle_size(directory, kind, bundle=True, corpus=False):
    return 1024

def export(*args, **kwargs):
    raise NotImplementedError('stub')
''')
    # train scripts are exec'd by the engine, never imported here
    for name in ('preview.py', 'benchmark.py', 'export_model.py', 'train_supervisor.py', 'worker.py'):
        _write(pipeline / name, 'print("stub")\n')


# The real pipeline package and cube_theme layer are not part of this upload.
# Install faithful stubs once, before any test module imports engine/app/cli.
# engine.py resolves PIPELINE as <app dir>/pipeline and puts it on sys.path
# itself; mirroring that layout in a temp root keeps the deliverable clean.
_STUB_ROOT = Path(tempfile.mkdtemp(prefix='whitecube-stubs-'))
install_stubs(_STUB_ROOT)
sys.path.insert(0, str(_STUB_ROOT / 'pipeline'))


def install_gtk_stubs(monkeypatch):
    """Register fake gi/GTK modules so app.py imports without PyGObject.

    Only module-level imports are exercised here (constants, class references);
    window construction is out of scope for the sandbox, so each attribute
    resolves to a permissive dummy object.
    """
    classes = {}

    def symbol(name):
        return classes.setdefault(name, type(name, (), {'__getattr__': lambda self, item: _dummy}))

    def _dummy(*args, **kwargs):
        return _Dummy()

    class _Dummy:
        def __getattr__(self, item):
            return _dummy

    gi = types.ModuleType('gi')
    repository = types.ModuleType('gi.repository')
    gi.repository = repository
    for module_name in ('Adw', 'Gtk', 'Gdk', 'Gio', 'GLib', 'Pango'):
        module = types.ModuleType(f'gi.repository.{module_name}')
        module.__getattr__ = symbol
        setattr(repository, module_name, module)
        monkeypatch.setitem(sys.modules, f'gi.repository.{module_name}', module)
    gi.require_version = lambda *a, **k: None
    monkeypatch.setitem(sys.modules, 'gi', gi)
    monkeypatch.setitem(sys.modules, 'gi.repository', repository)
    # cube_theme must exist as an importable module: point it at the fakes
    theme = types.ModuleType('cube_theme')
    for name in ('Adw', 'Gdk', 'Gio', 'GLib', 'Gtk'):
        setattr(theme, name, getattr(repository, name))
    theme.apply_theme = lambda: None
    theme.screenshot = lambda *a, **k: None
    monkeypatch.setitem(sys.modules, 'cube_theme', theme)


@pytest.fixture
def gtk_stubs(monkeypatch):
    install_gtk_stubs(monkeypatch)
    return sys.modules['cube_theme']



def make_trainer_env(tmp_path, monkeypatch):
    """Isolated HOME, state, config and runs_dir for engine tests."""
    home = tmp_path / 'home'
    (home / 'train-in').mkdir(parents=True)
    runs = tmp_path / 'train-out'
    runs.mkdir()
    state = tmp_path / 'state'
    monkeypatch.setenv('HOME', str(home))
    monkeypatch.setenv('XDG_STATE_HOME', str(state))
    monkeypatch.setenv('XDG_CONFIG_HOME', str(tmp_path / 'config'))
    monkeypatch.setenv('XDG_DATA_HOME', str(tmp_path / 'data'))
    monkeypatch.setenv('WHITECUBE_TRAIN_OUT', str(runs))
    monkeypatch.delenv('WHITECUBE_MODEL_PYTHON', raising=False)
    monkeypatch.delenv('WHITECUBE_TRAIN_COMMAND', raising=False)
    return home, runs, state


@pytest.fixture
def trainer_env(tmp_path, monkeypatch):
    return make_trainer_env(tmp_path, monkeypatch)


def write_run(runs_dir, run_id, *, meta=None, result=None, progress=None,
              status=None, data=True, checkpoints=(), snapshots=()):
    """Lay out a run folder the way train_supervisor writes one."""
    directory = Path(runs_dir) / run_id
    (directory / 'data').mkdir(parents=True, exist_ok=True)
    if data:
        for split in ('train', 'val'):
            (directory / 'data' / f'{split}.bin').write_bytes(b'0' * 16)
    for kind in checkpoints:
        (directory / f'ckpt_{kind}.pt').write_bytes(b'weights')
    for step in snapshots:
        (directory / f'ckpt_step{step:08d}.pt').write_bytes(b'weights')
    if meta is not None:
        (directory / 'run.json').write_text(json.dumps(meta), encoding='utf-8')
    if result is not None:
        (directory / 'result.json').write_text(json.dumps(result), encoding='utf-8')
    if progress is not None:
        (directory / 'progress.json').write_text(json.dumps(progress), encoding='utf-8')
    if status is not None:
        (directory / 'status.json').write_text(json.dumps(status), encoding='utf-8')
    return directory


@pytest.fixture
def run_factory(tmp_path):
    def factory(*args, **kwargs):
        runs = Path(os.environ['WHITECUBE_TRAIN_OUT'])
        return write_run(runs, *args, **kwargs)
    return factory
