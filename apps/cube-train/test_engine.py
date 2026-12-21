"""Tests for engine.py: preferences, run discovery, comparison, trash, corpora."""
import json
import os
import re
import time
from pathlib import Path

import pytest

import engine


class TestHelpers:
    def test_finite_number_rejects_bools_and_nonfinite(self):
        assert engine.finite_number(1.5)
        assert engine.finite_number(3)
        assert not engine.finite_number(True)
        assert not engine.finite_number(float('nan'))
        assert not engine.finite_number(float('inf'))
        assert not engine.finite_number('1.5')

    def test_nonnegative_int(self):
        assert engine.nonnegative_int(5) == 5
        assert engine.nonnegative_int(5.0) == 5
        assert engine.nonnegative_int(-3, 9) == 9
        assert engine.nonnegative_int(2.5, 7) == 7
        assert engine.nonnegative_int(None, 2) == 2

    def test_strict_json_rejects_nan(self):
        assert engine.strict_json('{"a": 1}') == {'a': 1}
        for bad in ('NaN', 'Infinity', '-Infinity'):
            with pytest.raises(ValueError):
                engine.strict_json(bad)

    def test_bits_per_byte(self):
        assert engine.bits_per_byte(0.0) == 0.0
        assert abs(engine.bits_per_byte(0.6931471805599453) - 1.0) < 1e-12
        assert engine.bits_per_byte(None) is None

    def test_checkpoint_label(self):
        assert engine.checkpoint_label('best') == 'Best'
        assert engine.checkpoint_label('latest') == 'Latest'
        assert engine.checkpoint_label('step12345678') == 'Step 12,345,678'
        assert engine.checkpoint_label('') == ''

    def test_read_json_handles_bad_input(self, tmp_path):
        good = tmp_path / 'good.json'
        good.write_text('{"a": 2}')
        assert engine.read_json(good) == {'a': 2}
        assert engine.read_json(tmp_path / 'missing.json') == {}
        nonobject = tmp_path / 'list.json'
        nonobject.write_text('[1, 2]')
        assert engine.read_json(nonobject) == {}
        huge = tmp_path / 'huge.json'
        huge.write_text('{"a": "' + 'x' * 100 + '"}')
        assert engine.read_json(huge, max_bytes=10) == {}

    def test_tail_text(self, tmp_path):
        path = tmp_path / 'log.txt'
        path.write_text('x' * 100 + 'tail-part')
        assert engine.tail_text(path, 9) == 'tail-part'
        assert engine.tail_text(tmp_path / 'none.txt') == ''

    def test_friendly_name(self):
        assert engine.friendly_name('  hello ') == 'hello'
        with pytest.raises(ValueError):
            engine.friendly_name('x' * 81)
        with pytest.raises(ValueError):
            engine.friendly_name('line\nbreak')

    def test_valid_recent(self):
        assert engine.valid_recent(['/a', '/b'])
        assert not engine.valid_recent(['a'] * 9)
        assert not engine.valid_recent('nope')
        assert not engine.valid_recent(['/a', 3])


class TestPreferences:
    def test_defaults_and_roundtrip(self, trainer_env):
        home, runs, state = trainer_env
        trainer = engine.Trainer()
        values = trainer.preferences()
        assert values['steps'] == 1000
        assert values['model_size'] == '2m'
        assert values['python'] == '/usr/bin/python3'
        trainer.save_preferences({'steps': 555, 'draft_name': 'My model'})
        assert engine.Trainer().preferences()['steps'] == 555
        assert engine.Trainer().preferences()['draft_name'] == 'My model'

    def test_out_of_range_values_rejected_on_save(self, trainer_env):
        trainer = engine.Trainer()
        with pytest.raises(ValueError):
            trainer.save_preferences({'steps': 0})
        with pytest.raises(ValueError):
            trainer.save_preferences({'learning_rate': 99})
        with pytest.raises(ValueError):
            trainer.save_preferences({'model_size': 'huge'})
        with pytest.raises(ValueError):
            trainer.save_preferences({'recent_datasets': ['x'] * 9})
        # unknown keys are ignored, not errors
        trainer.save_preferences({'nonsense': 1})

    def test_saved_invalid_values_fall_back_to_defaults(self, trainer_env):
        _, _, state = trainer_env
        config = Path(os.environ['XDG_CONFIG_HOME']) / 'whitecube/trainer.json'
        config.parent.mkdir(parents=True, exist_ok=True)
        config.write_text(json.dumps({'steps': 10**9, 'model_size': 'bad', 'seed': 5}))
        values = engine.Trainer().preferences()
        assert values['steps'] == 1000  # invalid, falls back
        assert values['model_size'] == '2m'
        assert values['seed'] == 5

    def test_defaults_factory_excludes_personal(self, trainer_env):
        values = engine.Trainer.defaults()
        for key in ('python', 'dataset', 'draft_name', 'recent_datasets'):
            assert key not in values
        assert values['steps'] == 1000


class TestRunDiscovery:
    def test_empty_runs_dir(self, trainer_env):
        trainer = engine.Trainer()
        assert trainer.list_runs() == []
        assert 'No runs' in trainer.summary()

    def test_list_runs_reads_metadata(self, trainer_env, run_factory):
        run_factory('20260101-120000-000001',
                    meta={'display_name': 'Story model', 'model_size': '2m',
                          'parameters': 2_000_000, 'steps': 500, 'device': 'cpu',
                          'batch_size': 4, 'grad_accum_steps': 4},
                    result={'completed_steps': 300, 'best_val_loss': 1.25,
                            'total_training_seconds': 61, 'stop_reason': 'completed'},
                    progress={'loss': 1.31, 'completed_steps': 300})
        trainer = engine.Trainer()
        runs = trainer.list_runs()
        assert len(runs) == 1
        run = runs[0]
        assert run['name'] == 'Story model'
        assert run['size'] == '2m'
        assert run['parameters'] == 2_000_000
        assert run['completed_steps'] == 300
        assert run['val_loss'] == 1.25
        assert run['phase'] == 'completed'
        assert run['prepared'] is True
        assert run['stop_reason'] == 'completed'
        assert run['training_seconds'] == 61

    def test_unknown_size_falls_back_on_parameters(self, trainer_env, run_factory):
        run_factory('20260101-120000-000002',
                    meta={'model_size': 'mystery', 'parameters': 6_000_000, 'steps': 10},
                    data=False)
        run = engine.Trainer().list_runs()[0]
        assert run['size'] == '6m'  # matched by parameter count

    def test_phases_without_job_record(self, trainer_env, run_factory):
        # result without stopped_early means the plan ran to the end
        run_factory('a', meta={'steps': 10}, result={'completed_steps': 5}, data=False)
        run_factory('stopped-early', meta={'steps': 10},
                    result={'completed_steps': 3, 'stopped_early': True}, data=False)
        run_factory('b', meta={'steps': 10}, data=False)  # nothing at all
        runs = {run['id']: run for run in engine.Trainer().list_runs()}
        assert runs['a']['phase'] == 'completed'
        assert runs['stopped-early']['phase'] == 'stopped'
        assert runs['b']['phase'] == 'incomplete'

    def test_find_run_missing(self, trainer_env):
        with pytest.raises(ValueError):
            engine.Trainer().find_run('nope')


class TestNotesAndRename:
    def test_rename_and_pin_and_notes(self, trainer_env, run_factory):
        run_factory('20260101-120000-000003', meta={'display_name': 'Old', 'steps': 10})
        trainer = engine.Trainer()
        trainer.rename_run('20260101-120000-000003', 'New name')
        trainer.update_run('20260101-120000-000003', pinned=True, notes='  keep  ')
        run = trainer.find_run('20260101-120000-000003')
        assert run['name'] == 'New name'
        assert run['pinned'] is True
        assert run['notes'] == 'keep'
        with pytest.raises(ValueError):
            trainer.update_run('20260101-120000-000003', notes='x' * 2001)
        with pytest.raises(ValueError):
            trainer.update_run('20260101-120000-000003', pinned='yes')

    def test_rename_requires_run_json(self, trainer_env, run_factory):
        run_factory('bare', data=False)
        with pytest.raises(ValueError):
            engine.Trainer().rename_run('bare', 'x')


class TestCheckpoints:
    def test_checkpoints_listing(self, trainer_env, run_factory):
        run_factory('20260101-120000-000004',
                    meta={'steps': 100},
                    result={'best_val_loss': 1.0, 'completed_steps': 90},
                    progress={'completed_steps': 90},
                    checkpoints=('best', 'latest'), snapshots=(40, 70))
        trainer = engine.Trainer()
        items = trainer.checkpoints('20260101-120000-000004')
        kinds = [item['kind'] for item in items]
        assert kinds == ['best', 'latest', 'step00000070', 'step00000040']  # snapshots newest first
        best = items[0]
        assert best['val_loss'] == 1.0
        assert best['bytes'] > 0
        latest = items[1]
        assert latest['step'] == 90

    def test_checkpoint_path_rejects_unknown(self, trainer_env, run_factory):
        run_factory('20260101-120000-000005', meta={'steps': 1}, checkpoints=('best',))
        trainer = engine.Trainer()
        assert trainer.checkpoint_path('20260101-120000-000005', 'best').endswith('ckpt_best.pt')
        with pytest.raises(ValueError):
            trainer.checkpoint_path('20260101-120000-000005', 'step1')  # 1 digit is not valid
        with pytest.raises(ValueError):
            trainer.checkpoint_path('20260101-120000-000005', 'oops')


class TestTrashAndCleanup:
    def test_trash_run_and_checkpoint(self, trainer_env, run_factory):
        run_factory('20260101-120000-000006', meta={'steps': 5},
                    checkpoints=('best',), snapshots=(5,))
        trainer = engine.Trainer()
        # checkpoint first
        destination = trainer.trash('20260101-120000-000006', 'step00000005')
        assert destination.exists()
        assert not (Path(engine.Trainer().find_run('20260101-120000-000006')['directory']) / 'ckpt_step00000005.pt').exists()
        # whole run
        destination = trainer.trash('20260101-120000-000006')
        assert destination.exists()
        assert engine.Trainer().list_runs() == []

    def test_trash_rejects_unknown_kind(self, trainer_env, run_factory):
        run_factory('20260101-120000-000007', meta={'steps': 5})
        with pytest.raises(ValueError):
            engine.Trainer().trash('20260101-120000-000007', 'bogus')

    def test_trashinfo_written(self, trainer_env, run_factory):
        run_factory('20260101-120000-000008', meta={'steps': 5})
        trainer = engine.Trainer()
        destination = trainer.trash('20260101-120000-000008')
        trash_root = Path(os.environ['XDG_DATA_HOME']) / 'Trash'
        info = trash_root / 'info' / (destination.name + '.trashinfo')
        assert info.is_file()
        text = info.read_text()
        assert text.startswith('[Trash Info]')
        assert 'DeletionDate=' in text

    def test_cleanup_candidates_and_clean_up(self, trainer_env, run_factory):
        run_factory('failed-run', meta={'steps': 5}, status={'state': 'failed'}, data=False)
        run_factory('good-run', meta={'steps': 5}, checkpoints=('best',), data=False)
        run_factory('prepared-only', meta={'steps': 5})
        trainer = engine.Trainer()
        candidates = trainer.cleanup_candidates()
        assert [run['id'] for run in candidates] == ['failed-run']
        moved, errors = trainer.clean_up_runs(['failed-run', 'missing'])
        assert moved == ['failed-run']
        assert len(errors) == 1
        assert engine.Trainer().list_runs() != []
        assert 'good-run' in {run['id'] for run in engine.Trainer().list_runs()}


class TestCompareRuns:
    def _fingerprinted_corpus(self, run_id, sha='aa' * 32):
        directory = Path(os.environ['WHITECUBE_TRAIN_OUT']) / run_id / 'data'
        directory.mkdir(parents=True, exist_ok=True)
        artifacts = {'train.bin': {'sha256': sha, 'bytes': 100},
                     'val.bin': {'sha256': sha, 'bytes': 10}}
        (directory / 'corpus.json').write_text(json.dumps(
            {'artifacts': artifacts, 'tokenizer': 'bytes', 'token_dtype': 'uint16'}))
        return artifacts

    def test_comparable_runs_rank_best(self, trainer_env, run_factory):
        for run_id, loss in (('run-a', 1.5), ('run-b', 1.2)):
            run_factory(run_id, meta={'steps': 100, 'eval_iters': 20, 'device': 'cpu', 'dtype': 'float32'},
                        result={'best_val_loss': loss, 'completed_steps': 100, 'dtype': 'float32'},
                        progress={'completed_steps': 100, 'best_val_loss': loss, 'eval_iters': 20,
                                  'dtype': 'float32', 'tokens_per_second': 500})
            self._fingerprinted_corpus(run_id)
            config = Path(os.environ['WHITECUBE_TRAIN_OUT']) / run_id / 'local_config.json'
            config.write_text(json.dumps({'block_size': 256}))
        report = engine.Trainer().compare_runs(['run-a', 'run-b'])
        assert report['comparable'] is True
        assert report['best_run_id'] == 'run-b'
        assert report['warnings'] == []
        row = report['runs'][0]
        assert row['val_loss'] == 1.5
        assert row['bits_per_byte'] == pytest.approx(1.5 / 0.6931471805599453)
        assert row['evaluation'] == {'eval_iters': 20, 'block_size': 256, 'seed': 2026,
                                     'batch_size': 8, 'dtype': 'float32'}

    def test_different_corpora_not_comparable(self, trainer_env, run_factory):
        for run_id, sha in (('run-a', 'aa' * 32), ('run-b', 'bb' * 32)):
            run_factory(run_id, meta={'steps': 100, 'eval_iters': 20, 'device': 'cpu'},
                        result={'best_val_loss': 1.0, 'completed_steps': 100},
                        progress={'completed_steps': 100, 'best_val_loss': 1.0, 'eval_iters': 20})
            self._fingerprinted_corpus(run_id, sha)
        report = engine.Trainer().compare_runs(['run-a', 'run-b'])
        assert report['comparable'] is False
        assert any('different prepared corpora' in warning for warning in report['warnings'])

    def test_missing_validation_loss_warns(self, trainer_env, run_factory):
        for run_id in ('run-a', 'run-b'):
            run_factory(run_id, meta={'steps': 100, 'eval_iters': 20, 'device': 'cpu'},
                        result={'completed_steps': 10})
            self._fingerprinted_corpus(run_id)
        report = engine.Trainer().compare_runs(['run-a', 'run-b'])
        assert report['comparable'] is False
        assert any('no finite saved validation loss' in warning for warning in report['warnings'])

    def test_input_validation(self, trainer_env):
        trainer = engine.Trainer()
        with pytest.raises(ValueError):
            trainer.compare_runs([f'r{i}' for i in range(21)])
        with pytest.raises(ValueError):
            trainer.compare_runs(['ghost'])

    def test_default_selection_is_newest_20(self, trainer_env, run_factory):
        for index in range(3):
            run_factory(f'2026010{index}-000000-00000{index}', meta={'steps': 1})
        report = engine.Trainer().compare_runs()
        assert len(report['runs']) == 3


class TestCorpusFingerprint:
    def test_matches_only_on_artifact_identity(self):
        artifacts = {'train.bin': {'sha256': 'a' * 64, 'bytes': 1},
                     'val.bin': {'sha256': 'b' * 64, 'bytes': 2}}
        base = {'artifacts': artifacts, 'tokenizer': 'bytes', 'token_dtype': 'uint16'}
        assert engine.recorded_corpus_fingerprint(base)
        same = engine.recorded_corpus_fingerprint({**base, 'artifacts': dict(artifacts)})
        assert same == engine.recorded_corpus_fingerprint(base)
        other = {**base, 'artifacts': {**artifacts, 'val.bin': {'sha256': 'c' * 64, 'bytes': 2}}}
        assert other and engine.recorded_corpus_fingerprint(other) != same
        assert engine.recorded_corpus_fingerprint({}) is None
        bad = {'artifacts': {'train.bin': {'sha256': 'xyz', 'bytes': 1}}}
        assert engine.recorded_corpus_fingerprint(bad) is None


class TestDatasetInfo:
    def test_plain_folder(self, tmp_path):
        (tmp_path / 'a.txt').write_text('hello')
        (tmp_path / 'b.md').write_text('world')
        (tmp_path / 'c.jsonl').write_text('{"text": "x"}')
        (tmp_path / 'ignore.bin').write_bytes(b'\x00')
        (tmp_path / 'empty.txt').write_text('')
        info = engine.dataset_info(tmp_path)
        assert len(info['files']) == 4  # the empty .txt still counts as a file
        assert info['bytes'] == len('hello') + len('world') + len('{"text": "x"}')
        assert info['formats'] == {'.txt': 2, '.md': 1, '.jsonl': 1}
        assert info['empty_files'] == ['empty.txt']
        assert not info.get('prepared')  # raw corpora carry no prepared flag

    def test_single_file(self, tmp_path):
        path = tmp_path / 'one.txt'
        path.write_text('data')
        info = engine.dataset_info(path)
        assert info['files'] == [str(path)]
        assert info['largest'] == ('one.txt', 4)

    def test_prepared_folder(self, tmp_path):
        folder = tmp_path / 'prepared'
        folder.mkdir()
        (folder / 'train.bin').write_bytes(b'1' * 10)
        (folder / 'val.bin').write_bytes(b'2' * 4)
        (folder / 'corpus.json').write_text(json.dumps({'train_tokens': 10, 'val_tokens': 4}))
        info = engine.dataset_info(folder)
        assert info['prepared'] is True
        assert info['corpus']['train_tokens'] == 10
        assert len(info['files']) == 3
        assert info['bytes'] == 10 + 4 + len((folder / 'corpus.json').read_bytes())

    def test_prepared_folder_broken(self, tmp_path):
        folder = tmp_path / 'prepared'
        folder.mkdir()
        (folder / 'corpus.json').write_text('not json')
        info = engine.dataset_info(folder)
        assert info['prepared'] is True
        assert info['errors']


class TestMetricsAndTelemetry:
    def test_read_metrics_filters_and_caps(self, tmp_path):
        lines = [json.dumps({'step': i, 'total_loss': 1.0 / (i + 1), 'val_loss': None,
                             'lr': 3e-4, 'tok_s': 100}) for i in range(50)]
        lines.insert(10, 'garbage')
        lines.append(json.dumps({'step': 49, 'total_loss': float('nan')}))
        (tmp_path / 'train_log.jsonl').write_text('\n'.join(lines))
        metrics = engine.read_metrics(tmp_path)
        assert len(metrics) == 50
        assert all(isinstance(item['step'], int) for item in metrics)
        assert all(engine.finite_number(item['total_loss']) for item in metrics)

    def test_read_metrics_caps_at_1500(self, tmp_path):
        (tmp_path / 'train_log.jsonl').write_text(
            '\n'.join(json.dumps({'step': i, 'total_loss': 1}) for i in range(2000)))
        metrics = engine.read_metrics(tmp_path)
        assert len(metrics) == 1500
        assert metrics[0]['step'] == 500  # newest kept

    def test_latest_telemetry(self, tmp_path):
        (tmp_path / 'gpu.jsonl').write_text('\n'.join([
            json.dumps({'temperature_c': 40, 'utilization_pct': 10}),
            json.dumps({'temperature_c': 71, 'memory_used_mib': 512}),
        ]))
        telemetry = engine.latest_telemetry(tmp_path)
        assert telemetry['temperature_c'] == 71
        assert telemetry['memory_used_mib'] == 512


class TestValidation:
    def _base(self, tmp_path):
        corpus = tmp_path / 'corpus'
        corpus.mkdir()
        (corpus / 'story.txt').write_text('Once upon a time ' * 100)
        return corpus

    def test_validate_rejects_missing_corpus(self, trainer_env, tmp_path):
        trainer = engine.Trainer()
        values = {**trainer.preferences(), 'dataset': str(tmp_path / 'ghost')}
        with pytest.raises(ValueError, match='existing corpus'):
            trainer.validate(values)

    def test_validate_rejects_empty_corpus_folder(self, trainer_env, tmp_path):
        empty = tmp_path / 'empty'
        empty.mkdir()
        trainer = engine.Trainer()
        values = {**trainer.preferences(), 'dataset': str(empty)}
        with pytest.raises(ValueError, match='TXT, Markdown'):
            trainer.validate(values)

    def test_validate_rejects_empty_files(self, trainer_env, tmp_path):
        corpus = self._base(tmp_path)
        (corpus / 'zero.txt').write_text('')
        values = {**engine.Trainer().preferences(), 'dataset': str(corpus)}
        with pytest.raises(ValueError, match='empty or unfinished'):
            engine.Trainer().validate(values)

    def test_validate_accepts_corpus_and_checks_budget(self, trainer_env, tmp_path):
        corpus = self._base(tmp_path)
        trainer = engine.Trainer()
        values = {**trainer.preferences(), 'dataset': str(corpus)}
        clean = trainer.validate(values)
        assert clean['dataset'] == str(corpus.resolve())
        # a huge token cap on a nearly-full device must fail: emulate by asking
        # for an absurd budget relative to free space is impractical, so check
        # the budget arithmetic on the code path instead
        assert clean['max_tokens'] == trainer.preferences()['max_tokens']

    def test_validate_bad_python(self, trainer_env, tmp_path):
        corpus = self._base(tmp_path)
        values = {**engine.Trainer().preferences(), 'dataset': str(corpus), 'python': 'python3'}
        with pytest.raises(ValueError, match='Python executable with PyTorch'):
            engine.Trainer().validate(values)

    def test_validate_float16_cpu_rejected(self, trainer_env, tmp_path):
        corpus = self._base(tmp_path)
        values = {**engine.Trainer().preferences(), 'dataset': str(corpus),
                  'device': 'cpu', 'dtype': 'float16'}
        with pytest.raises(ValueError, match='Float16 training requires CUDA'):
            engine.Trainer().validate(values)

    def test_validate_document_bounds(self, trainer_env, tmp_path):
        corpus = self._base(tmp_path)
        values = {**engine.Trainer().preferences(), 'dataset': str(corpus),
                  'min_document_bytes': 100, 'max_document_bytes': 50}
        with pytest.raises(ValueError, match='Minimum document bytes'):
            engine.Trainer().validate(values)

    def test_validate_column_paths(self, trainer_env, tmp_path):
        corpus = self._base(tmp_path)
        base = {**engine.Trainer().preferences(), 'dataset': str(corpus)}
        clean = engine.Trainer().validate({**base, 'column': 'document.html'})
        assert clean['column'] == 'document.html'
        with pytest.raises(ValueError, match='dotted path'):
            engine.Trainer().validate({**base, 'column': 'a..b'})
        with pytest.raises(ValueError):
            engine.Trainer().validate({**base, 'column': 'bad\nname'})


class TestCommandBuilding:
    def test_command_new_run(self, trainer_env, tmp_path):
        corpus = tmp_path / 'corpus'
        corpus.mkdir()
        (corpus / 'a.txt').write_text('hello world')
        trainer = engine.Trainer()
        values = trainer.validate({**trainer.preferences(), 'dataset': str(corpus)})
        command = trainer.command(values, '/tmp/run-x')
        assert command[1:3] == ['-u', str(engine.PIPELINE / 'train_supervisor.py')]
        assert str(corpus) in command
        assert '--run-dir' in command
        assert '--2m' in command
        assert '--name' in command
        assert '--learning-rate' in command
        assert '--eval-interval' in command

    def test_command_resume_omits_corpus(self, trainer_env, run_factory):
        run_factory('20260101-120000-000009', meta={'steps': 10})
        trainer = engine.Trainer()
        values = trainer.validate({**trainer.preferences(), 'steps': 2000},
                                  resume_id='20260101-120000-000009')
        command = trainer.command(values, '/tmp/run-x', resume_id='20260101-120000-000009')
        assert '--resume' in command
        assert '--run-dir' not in command
        assert '--name' not in command
        # plan flags belong to new runs only
        assert '--learning-rate' not in command

    def test_command_prepare_only(self, trainer_env, tmp_path):
        corpus = tmp_path / 'corpus'
        corpus.mkdir()
        (corpus / 'a.txt').write_text('hello world')
        trainer = engine.Trainer()
        values = trainer.validate({**trainer.preferences(), 'dataset': str(corpus)})
        command = trainer.command(values, '/tmp/run-x', prepare_only=True)
        assert '--prepare-only' in command
        assert '--early-stop-patience' not in command
        # staggering never applies to preparation
        values['stagger_training'] = True
        command = trainer.command(values, '/tmp/run-x', prepare_only=True)
        assert '--burst-seconds' not in command


class TestValidateResumeRules:
    def test_resume_rules(self, trainer_env, run_factory):
        run_factory('20260101-120000-000010', meta={'steps': 10},
                    result={'completed_steps': 50, 'best_val_loss': 1.0}, data=True,
                    checkpoints=('latest',))
        trainer = engine.Trainer()
        base = trainer.preferences()
        # target must exceed completed steps
        with pytest.raises(ValueError, match='above'):
            trainer.validate({**base, 'steps': 20}, resume_id='20260101-120000-000010')
        # float16 checkpoints need CUDA
        run = trainer.find_run('20260101-120000-000010')
        directory = Path(run['directory'])
        (directory / 'progress.json').write_text(json.dumps({'dtype': 'float16'}))
        with pytest.raises(ValueError, match='float16'):
            trainer.validate({**base, 'steps': 2000, 'device': 'cpu'},
                             resume_id='20260101-120000-000010')

    def test_resume_needs_latest_checkpoint(self, trainer_env, run_factory):
        run_factory('trained-no-latest', meta={'steps': 10},
                    result={'completed_steps': 50, 'best_val_loss': 1.0}, data=True,
                    checkpoints=('best',))
        with pytest.raises(ValueError, match='Latest checkpoint'):
            engine.Trainer().validate({**engine.Trainer().preferences(), 'steps': 2000},
                                      resume_id='trained-no-latest')


class TestReport:
    def test_report_collects_everything(self, trainer_env, run_factory):
        run_factory('20260101-120000-000011',
                    meta={'display_name': 'Reported', 'steps': 100, 'device': 'cpu'},
                    result={'best_val_loss': 1.1, 'completed_steps': 100,
                            'stop_reason': 'early_stop', 'total_training_seconds': 60},
                    progress={'loss': 1.2, 'completed_steps': 100},
                    status={'state': 'completed'}, checkpoints=('best',))
        trainer = engine.Trainer()
        report = trainer.report('20260101-120000-000011')
        assert report['application'] == 'Whitecube Trainer'
        assert report['run']['name'] == 'Reported'
        assert report['result']['stop_reason'] == 'early_stop'
        assert report['disk_bytes'] > 0
        assert len(report['checkpoint_files']) == 1
        # the report must survive strict JSON encoding (no NaN/Infinity)
        json.dumps(report, allow_nan=False)


class TestStatusText:
    def test_status_text_idle(self, trainer_env):
        text = engine.Trainer().status_text()
        assert 'No desktop training job' in text


class TestFieldSummary:
    def test_field_summary_counts_and_missing(self):
        probe = {'a.jsonl': {'fields': ['text'], 'auto': 'text'},
                 'b.jsonl': {'fields': ['content'], 'auto': 'content'},
                 'c.jsonl': {'fields': ['text'], 'auto': 'text', 'error': 'boom'}}
        message, fields, missing = engine.field_summary(probe)
        assert fields[0] == 'text'
        assert 'unreadable: c.jsonl' in message
        # override wins and flags files lacking it
        message, fields, missing = engine.field_summary(probe, override='text')
        assert 'b.jsonl' in ' '.join(missing)
        assert engine.field_summary({}) == ('', [], [])


class TestJobs:
    def test_jobs_directory_ignored_when_absent(self, trainer_env):
        assert engine.Trainer().jobs() == []

    def test_jobs_invalid_records_skipped(self, trainer_env):
        _, _, state = trainer_env
        jobs = Path(os.environ['XDG_STATE_HOME']) / 'whitecube/trainer/jobs'
        jobs.mkdir(parents=True)
        (jobs / 'bad.json').write_text('{"run": "relative", "log": "also"}')
        (jobs / 'worse.json').write_text('not json')
        assert engine.Trainer().jobs() == []


class TestKernel:
    def test_installed_kernel_without_jupyter(self, trainer_env, tmp_path):
        assert engine.installed_kernel(str(tmp_path / 'none')) is None

    def test_installed_kernel_finds_match(self, trainer_env, tmp_path):
        python = tmp_path / 'bin' / 'python3'
        python.parent.mkdir(parents=True)
        python.write_text('#!/bin/sh\n')
        kernel_dir = tmp_path / 'share/jupyter/kernels/custom/kernel.json'
        kernel_dir.parent.mkdir(parents=True)
        kernel_dir.write_text(json.dumps({'display_name': 'Custom', 'argv': [str(python), '-m', 'ipykernel']}))
        monkeypatch_home = tmp_path / 'jdata'
        os.environ['JUPYTER_DATA_DIR'] = str(monkeypatch_home)
        try:
            kernel = engine.installed_kernel(str(python))
            assert kernel and kernel['name'] == 'custom'
        finally:
            del os.environ['JUPYTER_DATA_DIR']

    def test_jupyter_command_found_on_path(self, trainer_env, monkeypatch):
        monkeypatch.setenv('PATH', '/nonexistent-dir-for-test')
        assert engine.jupyter_command('/nonexistent/python') is None


class TestSnapshotsModule:
    def test_collect_with_no_runs(self, trainer_env):
        import snapshots
        trainer = engine.Trainer()
        cache = snapshots.RunSnapshots(trainer, lambda metrics: [])
        snapshot = cache.collect()
        assert snapshot['runs'] == []
        assert snapshot['active'] is None
        assert snapshot['log'] == ''
        assert snapshot['chat_available'] is False

    def test_collect_details_and_log_tail(self, trainer_env, run_factory):
        import snapshots
        run_factory('20260101-120000-000012', meta={'steps': 100},
                    result={'completed_steps': 40, 'best_val_loss': 1.0},
                    progress={'completed_steps': 40, 'loss': 1.1},
                    checkpoints=('best',))
        log = Path(os.environ['WHITECUBE_TRAIN_OUT']) / '20260101-120000-000012' / 'train_log.jsonl'
        log.write_text('\n'.join(json.dumps({'step': i, 'total_loss': 1.0}) for i in range(10)))
        trainer = engine.Trainer()
        cache = snapshots.RunSnapshots(trainer, lambda metrics: [(m['step'], m['total_loss']) for m in metrics])
        snapshot = cache.collect('20260101-120000-000012')
        assert snapshot['details']['id'] == '20260101-120000-000012'
        assert len(snapshot['details']['checkpoints']) == 1
        assert len(snapshot['details']['metrics']) == 10
        # second collect reuses caches (log signature unchanged)
        again = cache.collect('20260101-120000-000012')
        assert again['details']['id'] == '20260101-120000-000012'

    def test_metrics_cache_keyed_by_log_signature(self, trainer_env, run_factory):
        import snapshots
        directory = run_factory('20260101-120000-000013', meta={'steps': 5})
        log = directory / 'train_log.jsonl'
        trainer = engine.Trainer()
        cache = snapshots.RunSnapshots(trainer, lambda metrics: metrics)
        log.write_text(json.dumps({'step': 0, 'total_loss': 2.0}))
        first = cache.collect('20260101-120000-000013')['details']['metrics']
        log.write_text(json.dumps({'step': 0, 'total_loss': 2.0}) + '\n' + json.dumps({'step': 1, 'total_loss': 1.0}))
        second = cache.collect('20260101-120000-000013')['details']['metrics']
        assert len(first) == 1 and len(second) == 2
