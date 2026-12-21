"""Tests for cli.py: formatters, status reports and argument plumbing.

The command dispatcher execs real training scripts, so tests stop at the
pure formatting helpers and the status/inspect reports.
"""
import json
from pathlib import Path

import pytest

import cli
import engine


class TestComparisonCsv:
    def test_rows_and_formula_neutralization(self):
        report = {'runs': [{'id': '20260101-000000-1', 'name': '=SUM(A1)', 'model_size': '2m',
                            'device': 'cpu', 'status': 'completed', 'step': 10, 'parameters': 2000000,
                            'val_loss': 1.25, 'bits_per_byte': 1.8, 'tokens_per_second': 500,
                            'training_seconds': 60, 'corpus_fingerprint': 'ff' * 32}],
                  'comparable': False, 'warnings': ['different corpora']}
        text = cli.comparison_csv(report)
        lines = text.strip().splitlines()
        assert lines[0].startswith('id,name,model_size')
        assert "'=SUM(A1)" in text  # formula prefix neutralized
        assert 'False' in text and 'different corpora' in text

    def test_empty_report(self):
        report = {'runs': [], 'comparable': False, 'warnings': []}
        text = cli.comparison_csv(report)
        assert text.count('\n') == 1  # header only


class TestComparisonText:
    def test_table_and_best(self):
        report = {'runs': [{'id': 'a', 'model_size': '2m', 'step': 100, 'val_loss': 1.5,
                            'bits_per_byte': 2.16, 'tokens_per_second': None, 'name': 'A'},
                           {'id': 'b', 'model_size': '1m', 'step': 50, 'val_loss': 1.2,
                            'bits_per_byte': 1.73, 'tokens_per_second': 300, 'name': 'B'}],
                  'best_run_id': 'b', 'comparable': True, 'warnings': [], 'notes': []}
        text = cli.comparison_text(report)
        assert 'RUN ' in text
        assert 'Lowest comparable validation loss: b' in text
        assert '—' in text  # missing tokens/s rendered as dash

    def test_no_runs(self):
        assert cli.comparison_text({'runs': [], 'best_run_id': None,
                                    'comparable': False, 'warnings': [], 'notes': []}) == 'No runs to compare.'


class TestInspectText:
    def test_full_report(self):
        report = {'run': {'name': 'Stories', 'id': '20260101', 'phase': 'completed',
                          'completed_steps': 90, 'steps': 100, 'size': '2m',
                          'parameters': 2_000_000, 'best': True, 'latest': True,
                          'snapshots': 2, 'val_loss': 1.05},
                  'configuration': {'device': 'cpu'},
                  'result': {'stop_reason': 'completed'},
                  'benchmarks': [{}], 'previews': [{}, {}], 'report_warnings': []}
        text = cli.inspect_text(report)
        assert 'Stories' in text and 'completed' in text
        assert 'Best validation loss: 1.0500' in text
        assert 'best latest' in text
        assert '2 snapshots, 1 benchmarks, 2 previews' in text

    def test_minimal_report(self):
        text = cli.inspect_text({})
        assert 'Status: unknown' in text


class TestStatusReport:
    def test_idle(self, trainer_env):
        trainer = engine.Trainer()
        report = cli.status_report(trainer)
        assert report['kind'] == 'whitecube_trainer_status'
        assert report['running'] is False
        assert report['job'] is None
        assert report['run'] is None
        assert 'No desktop training job' in report['summary']

    def test_clean_run_record(self):
        run = {'id': 'x', 'phase': 'completed', '_progress': {'loss': 1}, 'meta': {'a': 1}}
        assert cli._clean_run_record(run) == {'id': 'x', 'phase': 'completed'}


class TestVersion:
    def test_version_flag(self, capsys):
        assert cli.main(['--version']) == 0
        assert 'Whitecube Trainer' in capsys.readouterr().out


class TestListRuns:
    def test_list_runs_text_and_json(self, trainer_env, run_factory, capsys):
        run_factory('20260101-120000-000001',
                    meta={'display_name': 'Alpha', 'model_size': '2m', 'steps': 100},
                    result={'completed_steps': 60, 'best_val_loss': 1.4})
        assert cli.main(['--list-runs']) == 0
        out = capsys.readouterr().out
        assert 'Alpha' in out and 'completed' in out
        assert cli.main(['--list-runs', '--json']) == 0
        payload = json.loads(capsys.readouterr().out)
        assert payload['kind'] == 'whitecube_run_list'
        assert payload['runs'][0]['name'] == 'Alpha'
        assert '_progress' not in payload['runs'][0] and 'meta' not in payload['runs'][0]


class TestCompareRunsCommand:
    def test_compare_runs(self, trainer_env, run_factory, capsys):
        run_factory('run-a', meta={'steps': 10}, result={'best_val_loss': 1.0, 'completed_steps': 5})
        run_factory('run-b', meta={'steps': 10}, result={'best_val_loss': 1.1, 'completed_steps': 5})
        assert cli.main(['--compare-runs']) == 0
        assert 'RUN ' in capsys.readouterr().out
        assert cli.main(['--compare-runs', '--csv']) == 0
        assert 'val_loss' in capsys.readouterr().out
        assert cli.main(['--compare-runs', '--json']) == 0
        json.loads(capsys.readouterr().out)

    def test_compare_runs_bad_id_exits_with_error(self, trainer_env, capsys):
        with pytest.raises(SystemExit):
            cli.main(['--compare-runs', 'ghost-run'])


class TestInspectRunCommand:
    def test_inspect_run(self, trainer_env, run_factory, capsys):
        run_factory('20260101-120000-000002',
                    meta={'display_name': 'Beta', 'steps': 10, 'model_size': '2m',
                          'parameters': 2_000_000},
                    result={'completed_steps': 5, 'stop_reason': 'completed'})
        assert cli.main(['--inspect-run', '20260101-120000-000002']) == 0
        assert 'Beta' in capsys.readouterr().out
        assert cli.main(['--inspect-run', '20260101-120000-000002', '--json']) == 0
        report = json.loads(capsys.readouterr().out)
        assert report['application'] == 'Whitecube Trainer'

    def test_inspect_missing_run(self, trainer_env):
        with pytest.raises(SystemExit):
            cli.main(['--inspect-run', 'ghost'])


class TestStatusCommand:
    def test_status(self, trainer_env, capsys):
        assert cli.main(['--status']) == 0
        assert 'No desktop training job' in capsys.readouterr().out
        assert cli.main(['--status', '--json']) == 0
        payload = json.loads(capsys.readouterr().out)
        assert payload['running'] is False
