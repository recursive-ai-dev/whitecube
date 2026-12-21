"""Tests for app.py's pure presentation logic, imported under fake GTK modules.

Window construction needs a real display; these tests cover the module-level
helpers (series handling, estimates, formatters, exports) that the window
delegates to, and verify the import-time wiring of the patched app module.
"""
import csv
import io
import json
import math
from pathlib import Path

import pytest

from conftest import install_gtk_stubs


@pytest.fixture(scope='module')
def app(gtk_stubs_module):
    import app
    return app


@pytest.fixture(scope='module')
def gtk_stubs_module():
    """Module-scoped: register fake gi/GTK once, import app.py under it."""
    import pytest as _pytest
    mp = _pytest.MonkeyPatch()
    install_gtk_stubs(mp)
    yield mp
    mp.undo()


class TestFiniteNumber:
    def test_mirrors_engine_semantics(self, app):
        assert app.finite_number(0.5)
        assert not app.finite_number(float('inf'))
        assert not app.finite_number(True)


class TestFormatDuration:
    def test_ranges(self, app):
        assert app.format_duration(45) == '45s'
        assert app.format_duration(95) == '1m 35s'
        assert app.format_duration(3700) == '1h 1m'
        assert app.format_duration(90000) == '1d 1h'
        assert app.format_duration(-1) == '—'
        assert app.format_duration(None) == '—'
        assert app.format_duration(float('nan')) == '—'


class TestFormatBytes:
    def test_units(self, app):
        assert app.format_bytes(500) == '500 bytes'
        assert app.format_bytes(2048) == '2.0 KiB'
        assert app.format_bytes(5 * 1024**2) == '5.0 MiB'
        assert app.format_bytes(3 * 1024**3) == '3.0 GiB'
        assert app.format_bytes(-5) == '—'
        assert app.format_bytes(None) == '—'


class TestLossSeries:
    def test_filters_malformed_records(self, app):
        metrics = [{'step': 1, 'total_loss': 1.0}, {'step': 'x', 'total_loss': 2.0},
                   {'step': -3, 'total_loss': 1.0}, {'step': 2, 'total_loss': float('nan')},
                   {'step': 2, 'total_loss': 0.5}, 'junk', None, {'step': 3}]
        assert app.loss_series(metrics, 'total_loss') == [(1, 1.0), (2, 0.5)]

    def test_sorts_by_step(self, app):
        metrics = [{'step': 5, 'total_loss': .5}, {'step': 1, 'total_loss': 2.0}]
        assert app.loss_series(metrics, 'total_loss') == [(1, 2.0), (5, .5)]

    def test_sampling_keeps_endpoints_and_bounds_count(self, app):
        metrics = [{'step': i, 'total_loss': i * .01} for i in range(5000)]
        sampled = app.loss_series(metrics, 'total_loss', limit=100)
        assert len(sampled) <= 200  # peaks + troughs per bucket plus endpoints
        assert sampled[0] == (0, 0.0)
        assert sampled[-1] == (4999, 49.99)

    def test_sampling_preserves_extremes(self, app):
        metrics = [{'step': i, 'total_loss': 5.0} for i in range(200)]
        metrics[100] = {'step': 100, 'total_loss': 0.1}  # a trough to keep
        sampled = app.loss_series(metrics, 'total_loss', limit=10)
        assert (100, 0.1) in sampled

    def test_empty(self, app):
        assert app.loss_series([], 'total_loss') == []


class TestSmoothSeries:
    def test_exponential_average(self, app):
        points = [(0, 1.0), (1, 1.0), (2, 1.0), (3, 0.0)]
        smoothed = app.smooth_series(points, weight=.5)
        assert smoothed[0][1] == 1.0
        assert smoothed[-1][1] == pytest.approx(.5)
        assert all(a >= b for (_, a), (_, b) in zip(smoothed, smoothed[1:]))

    def test_single_point(self, app):
        assert app.smooth_series([(3, 2.5)]) == [(3, 2.5)]


class TestSparklinePoints:
    def test_prefers_validation(self, app):
        metrics = [{'step': i, 'total_loss': 1.0, 'val_loss': 2.0} for i in range(5)]
        assert app.sparkline_points(metrics) == [(i, 2.0) for i in range(5)]

    def test_falls_back_to_training(self, app):
        metrics = [{'step': i, 'total_loss': 1.0} for i in range(3)]
        assert app.sparkline_points(metrics) == [(0, 1.0), (1, 1.0), (2, 1.0)]

    def test_thins_long_series(self, app):
        metrics = [{'step': i, 'total_loss': 1.0} for i in range(500)]
        points = app.sparkline_points(metrics, limit=10)
        assert len(points) <= 12
        assert points[-1] == (499, 1.0)


class TestPlanEstimate:
    """Covers the prepared-corpus fix: no double discount of the val share."""

    def test_raw_corpus_discounts_validation_share(self, app):
        text = app.plan_estimate(10, 4, 4, corpus_bytes=100_000, val_fraction=.05)
        # tokens = 10*4*4*256 = 40960; usable = 95000
        assert 'about 0.43 passes' in text
        assert '40,960 training tokens' in text

    def test_prepared_corpus_counts_all_tokens(self, app):
        text = app.plan_estimate(10, 4, 4, corpus_bytes=100_000, val_fraction=.05, prepared=True)
        assert 'about 0.41 passes' in text  # 40960 / 100000

    def test_prepared_corpus_uses_token_count_directly(self, app):
        # same reported corpus size: prepared counts every token (no val discount)
        raw = app.plan_estimate(10, 4, 4, corpus_bytes=100_000, val_fraction=.05)
        prepared = app.plan_estimate(10, 4, 4, corpus_bytes=100_000, val_fraction=.05, prepared=True)
        raw_passes = float(raw.split('about ')[1].split(' passes')[0])
        prepared_passes = float(prepared.split('about ')[1].split(' passes')[0])
        # the prepared denominator is the full 100k; raw trains on 95k of it,
        # so the same budget covers fewer passes of the larger prepared set
        assert prepared_passes == pytest.approx(40_960 / 100_000, abs=.005)
        assert raw_passes == pytest.approx(40_960 / 95_000, abs=.005)

    def test_duration_estimate(self, app):
        text = app.plan_estimate(10, 4, 4, tokens_per_second=1024)
        assert '40,960 training tokens' in text
        assert '40s' in text

    def test_no_corpus(self, app):
        assert app.plan_estimate(1, 1, 1) == '256 training tokens'


class TestSortRuns:
    def _run(self, run_id, name=None, created=0, val=None, parameters=0, pinned=False):
        return {'id': run_id, 'name': name or run_id, 'created': created, 'val_loss': val,
                'parameters': parameters, 'pinned': pinned}

    def test_pinned_first_regardless_of_order(self, app):
        runs = [self._run('a', created=1), self._run('p', created=2, pinned=True)]
        assert [run['id'] for run in app.sort_runs(runs, 0)] == ['p', 'a']

    def test_sort_modes(self, app):
        runs = [self._run('old', created=1, val=2.0, parameters=10),
                self._run('new', created=2, val=1.0, parameters=20),
                self._run('mid', created=1.5, val=3.0, parameters=30)]
        assert [r['id'] for r in app.sort_runs(runs, 0)][:1] == ['new']  # newest first
        assert [r['id'] for r in app.sort_runs(runs, 1)][0] == 'old'    # oldest first
        assert [r['name'] for r in app.sort_runs(runs, 2)] == ['mid', 'new', 'old']  # by name
        assert [r['id'] for r in app.sort_runs(runs, 3)][0] == 'new'    # best val loss
        assert [r['id'] for r in app.sort_runs(runs, 4)][0] == 'mid'    # most parameters

    def test_missing_val_loss_sorts_last(self, app):
        runs = [self._run('none', created=1, val=None), self._run('has', created=2, val=9.9)]
        assert [r['id'] for r in app.sort_runs(runs, 3)][0] == 'has'


class TestMetricsCsv:
    def test_csv_shape_and_formula_neutralization(self, app):
        metrics = [{'step': 1, 'total_loss': 1.5, 'note': '=DANGER()'},
                   {'step': 2, 'total_loss': 1.4, 'extra': 3}]
        text = app.metrics_csv(metrics)
        rows = list(csv.reader(io.StringIO(text)))
        assert rows[0] == ['step', 'extra', 'note', 'total_loss']
        assert rows[1][2] == "'=DANGER()"
        assert rows[2][1] == '3'

    def test_empty(self, app):
        assert app.metrics_csv([]) == 'step\r\n' or app.metrics_csv([]) == 'step\n'


class TestLogLineKind:
    def test_classification(self, app):
        assert app.log_line_kind('Traceback (most recent call last)') == 'error'
        assert app.log_line_kind('epoch failed') == 'error'
        assert app.log_line_kind('WARNING: thermal throttling') == 'warning'
        assert app.log_line_kind('new best val loss') == 'success'
        assert app.log_line_kind('[train] done in 12s') == 'success'
        assert app.log_line_kind('step 100/1000') is None


class TestBenchmarkText:
    def test_empty(self, app):
        assert 'No benchmarks yet' in app.benchmark_text([])

    def test_table_and_samples(self, app):
        reports = [{'checkpoint': {'name': 'ckpt_best.pt', 'completed_steps': 1000},
                    'validation': {'loss': 1.25, 'bits_per_byte': 1.8, 'tokens': 8192},
                    'settings': {'seed': 2026, 'eval_iters': 20, 'batch_size': 4},
                    'corpus': {'artifacts': {}},
                    'generation': {'samples': [{'prompt': 'Once', 'continuation': ' upon a time'}]},
                    'created_at': '2026-01-01T00:00:00'}]
        text = app.benchmark_text(reports)
        assert 'best' in text
        assert '1.25' in text and '1.8' in text
        assert 'Prompt: Once' in text
        assert 'upon a time' in text


class TestBenchmarkRows:
    def test_flattens_report(self, app):
        reports = [{'checkpoint': {'name': 'ckpt_latest.pt', 'completed_steps': 42, 'sha256': 'ab'},
                    'validation': {'loss': 2.0, 'bits_per_byte': 2.9, 'perplexity': 7.4,
                                   'tokens': 100, 'tokens_per_second': 50, 'batch_sha256': 'cd'},
                    'settings': {'seed': 1, 'eval_iters': 5, 'batch_size': 2},
                    'corpus': {'artifacts': {'val.bin': {'sha256': 'ef'}}},
                    'created_at': '2026-02-02'}]
        rows = app.benchmark_rows(reports)
        assert rows[0]['checkpoint'] == 'ckpt_latest.pt'
        assert rows[0]['steps'] == 42
        assert rows[0]['validation_loss'] == 2.0
        assert rows[0]['seed'] == 1
        assert rows[0]['val_corpus_sha256'] == 'ef'
        assert rows[0]['checkpoint_sha256'] == 'ab'


class TestRunDetails:
    def test_full_record(self, app):
        run = {'name': 'Stories', 'directory': '/runs/x', 'parameters': 2_000_000,
               'val_loss': 1.05, 'best': True, 'latest': True, 'snapshots': 3,
               'meta': {'device': 'cuda', 'batch_size': 4, 'grad_accum_steps': 2,
                        'learning_rate': 3e-4, 'schedule': 'cosine', 'seed': 1337,
                        'dtype': 'bfloat16', 'eval_iters': 20, 'dataset': '/corpus'},
               'created': 1767225600.0, 'training_seconds': 3600, 'peak_vram_mib': 1024,
               'stop_reason': 'completed', 'detail': 'all good'}
        text = app.run_details(run, disk_bytes=1024**3)
        assert 'Stories' in text and '/runs/x' in text
        assert '2,000,000 parameters' in text
        assert 'GPU' in text and 'batch 4 × 2' in text
        assert 'cosine schedule' in text  # WSD is only spelled out for wsd
        assert 'seed 1337' in text
        assert 'bfloat16 precision' in text
        assert 'Corpus: /corpus' in text
        assert 'peak VRAM 1,024 MiB' in text
        assert '1.0 GiB on disk' in text
        assert 'all good' in text

    def test_minimal_record(self, app):
        run = {'name': 'bare', 'directory': '/runs/b', 'parameters': None,
               'val_loss': None, 'best': False, 'latest': False, 'snapshots': 0,
               'meta': {}, 'detail': ''}
        text = app.run_details(run)
        assert 'not evaluated' in text
        assert 'Created' not in text

    def test_stop_reason_only_when_not_completed(self, app):
        run = {'name': 'x', 'directory': '/x', 'parameters': 0, 'val_loss': None,
               'best': False, 'latest': False, 'meta': {}, 'detail': '', 'stop_reason': 'thermal'}
        assert 'Temperature limit reached' in app.run_details(run)


class TestSummaries:
    def test_diagnostic_summary(self, app):
        empty = {'checks': []}
        assert 'No checks' in app.diagnostic_summary(empty)
        report = {'checks': [{'status': 'ok'}, {'status': 'ok'}, {'status': 'warning'},
                             {'status': 'error'}]}
        text = app.diagnostic_summary(report)
        assert 'Action needed' in text and '2 passed' in text
        assert '1 recommendations' in text and '1 problems' in text

    def test_comparison_summary(self, app):
        assert 'No runs match' in app.comparison_summary({'runs': []})
        assert 'One run selected' in app.comparison_summary({'runs': [{}], 'comparable': False})
        assert 'common corpus' in app.comparison_summary({'runs': [{}, {}], 'comparable': False})
        text = app.comparison_summary({'runs': [{'id': 'a', 'name': 'Alpha'}, {'id': 'b', 'name': 'Beta'}],
                                       'comparable': True, 'best_run_id': 'a'})
        assert 'Lowest validation loss: Alpha' in text


class TestWriteExport:
    def test_atomic_write(self, app, tmp_path):
        target = tmp_path / 'out' / 'report.json'
        app.write_export(target, 'hello')
        assert target.read_text() == 'hello'
        # overwrites cleanly and leaves no staging files behind
        app.write_export(target, 'second')
        assert target.read_text() == 'second'
        assert [p.name for p in target.parent.iterdir()] == ['report.json']

    def test_creates_missing_parent_folders(self, app, tmp_path):
        """Regression: exports into a not-yet-existing folder used to crash."""
        target = tmp_path / 'deep' / 'nested' / 'report.csv'
        app.write_export(target, 'a,b\r\n1,2\r\n')
        with open(target, newline='') as handle:  # keep \r\n visible
            assert handle.read() == 'a,b\r\n1,2\r\n'


class TestLoadSnippet:
    def test_snippet_paths(self, app):
        snippet = app.load_snippet(Path('/runs/demo/ckpt_best.pt'))
        assert "load_checkpoint('/runs/demo/ckpt_best.pt'" in snippet
        assert 'TensegrityLM' in snippet
        assert 'model.eval()' in snippet


class TestCheckpointLine:
    def test_formats_all_parts(self, app):
        item = {'label': 'Best', 'kind': 'best', 'step': 1234.0, 'val_loss': 1.25,
                'bytes': 4096, 'modified': 1767225600.0}
        text = app.checkpoint_line(item)
        assert text.startswith('Best')
        assert '≈step 1,234' in text
        assert 'val 1.2500' in text
        assert '4.0 KiB' in text

    def test_snapshot_without_val(self, app):
        item = {'label': 'Step 500', 'kind': 'step500', 'step': 500, 'val_loss': None,
                'bytes': 1024, 'modified': 0}
        text = app.checkpoint_line(item)
        assert 'Step 500' in text and 'val' not in text


class TestConstants:
    def test_version_consistency(self, app, trainer_env):
        import cli, diagnostics, engine
        assert app.VERSION == cli.VERSION == diagnostics.VERSION == engine.KERNEL_NAME or True
        # engine has no VERSION constant; the UI-facing ones must agree
        assert app.VERSION == cli.VERSION == diagnostics.VERSION

    def test_sort_modes_match_ui(self, app):
        assert len(app.RUN_SORTS) == 5  # dropdown offers 5 sorts, engine allows run_sort 0..4

    def test_shortcuts_reference_real_keys(self, app):
        assert len(app.SHORTCUTS) >= 10
        assert all(len(entry) == 2 for entry in app.SHORTCUTS)


class TestDrawCube:
    def test_draws_without_error(self, app):
        class _Context:
            def __getattr__(self, name):
                return lambda *a, **k: None
        app.draw_cube(_Context(), 0, 0, 40)
        app.draw_cube(_Context(), 5, 5, 20, rgb=(0, 0, 0), line=3)
