"""Tests for diagnostics.py: readiness checks against a sandboxed environment."""
import json
import subprocess
import sys
from pathlib import Path

import pytest

import diagnostics
import engine


class TestCollectDiagnostics:
    def test_checks_present_and_consistent(self, trainer_env, tmp_path):
        trainer = engine.Trainer()
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False)
        ids = [check['id'] for check in report['checks']]
        assert ids == ['desktop', 'python', 'runtime', 'output', 'state', 'config', 'corpus']
        assert report['ok'] == (not any(c['status'] == 'error' for c in report['checks']))
        assert report['runtime_checked'] is False
        # every check carries title/status/detail
        for check in report['checks']:
            assert check['title'] and check['status'] in ('ok', 'warning', 'error') and 'detail' in check

    def test_python_check_without_runtime(self, trainer_env, tmp_path):
        trainer = engine.Trainer()
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False)
        python = next(c for c in report['checks'] if c['id'] == 'python')
        # /usr/bin/python3 exists on this system, so the check should pass
        assert python['status'] == 'ok'

    def test_corpus_check_missing(self, trainer_env):
        trainer = engine.Trainer()
        values = {'dataset': str(Path('/nonexistent-corpus'))}
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False, values=values)
        corpus = next(c for c in report['checks'] if c['id'] == 'corpus')
        assert corpus['status'] == 'error'

    def test_corpus_check_file(self, trainer_env, tmp_path):
        corpus = tmp_path / 'story.txt'
        corpus.write_text('hello world')
        trainer = engine.Trainer()
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False,
                                                 values={'dataset': str(corpus)})
        check = next(c for c in report['checks'] if c['id'] == 'corpus')
        assert check['status'] == 'ok'
        assert '11 bytes' in check['detail']

    def test_corpus_check_empty_file(self, trainer_env, tmp_path):
        corpus = tmp_path / 'empty.txt'
        corpus.write_text('')
        trainer = engine.Trainer()
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False,
                                                 values={'dataset': str(corpus)})
        check = next(c for c in report['checks'] if c['id'] == 'corpus')
        assert check['status'] == 'error'
        assert 'empty' in check['detail']

    def test_storage_checks_use_draft_values(self, trainer_env):
        trainer = engine.Trainer()
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False,
                                                 values={'max_tokens': 6000})
        output = next(c for c in report['checks'] if c['id'] == 'output')
        assert output['status'] == 'ok'
        assert output['free_bytes'] >= 0


class TestFormatDiagnostics:
    def test_formatting(self, trainer_env):
        trainer = engine.Trainer()
        report = diagnostics.collect_diagnostics(trainer, check_runtime=False)
        text = diagnostics.format_diagnostics(report)
        assert 'Whitecube Trainer' in text
        assert '[OK]' in text or '[WARNING]' in text or '[ERROR]' in text
        assert 'not been verified' in text  # runtime not checked


class TestDoctorCommand:
    def test_plain_run_exits_zero_or_one(self, trainer_env, capsys):
        code = diagnostics.main([])
        assert code in (0, 1)
        assert 'readiness' in capsys.readouterr().out

    def test_json_run(self, trainer_env, capsys):
        assert diagnostics.main(['--json']) in (0, 1)
        report = json.loads(capsys.readouterr().out)
        assert report['schema_version'] == 1
        assert 'checks' in report

    def test_output_root_override(self, trainer_env, tmp_path, capsys):
        other = tmp_path / 'elsewhere'
        other.mkdir()
        assert diagnostics.main(['--output-root', str(other), '--json']) in (0, 1)
        report = json.loads(capsys.readouterr().out)
        output = next(c for c in report['checks'] if c['id'] == 'output')
        assert str(other) in output['detail']


class TestPathCheck:
    def test_missing_parent_reports_error(self, trainer_env):
        check = diagnostics._path_check('x', 'X', '/definitely/not/here/deeply/nested')
        assert check['status'] == 'error'
        assert check.get('remedy')

    def test_free_space_warning(self, trainer_env, monkeypatch):
        import shutil as shutil_module
        real = shutil_module.disk_usage

        def fake(path):
            usage = real(path)
            return usage._replace(free=100 * 1024**2)  # 100 MiB
        monkeypatch.setattr(diagnostics.shutil, 'disk_usage', fake)
        check = diagnostics._path_check('x', 'X', '/tmp', reserve=1024**3)
        assert check['status'] == 'warning'
        assert 'suggested free space' in check['detail']
