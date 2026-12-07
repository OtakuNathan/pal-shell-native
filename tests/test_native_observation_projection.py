"""Passive metadata oracle: no worker, operations or network involved."""
import itertools
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from zipfile import ZipFile

import _pal_shell_observation as native

TERMINAL = frozenset({'exited', 'cancelled', 'timed_out', 'failed'})


def oracle(raw):
    keys = ('session_id', 'target', 'status', 'returncode', 'signal', 'error',
            'watching', 'has_deadline', 'has_wake', 'truncated', 'observation_error')
    result = {key: raw[key] for key in keys if key in raw}
    if raw.get('has_deadline') and raw.get('status') not in TERMINAL:
        if raw.get('remaining_ms', 0) > 0:
            result['deadline_elapsed_ms'] = raw.get('elapsed_ms', 0) + raw['remaining_ms']
        else:
            result['deadline_expired'] = True
    if raw.get('has_wake'):
        if raw.get('wake_remaining_ms', 0) > 0:
            result['wake_elapsed_ms'] = raw.get('elapsed_ms', 0) + raw['wake_remaining_ms']
        else:
            result['wake_due'] = True
    return result


class PassiveProjection(unittest.TestCase):
    def test_matrix(self):
        for status, deadline, wake, elapsed, remaining, wake_remaining in itertools.product(
                ('running', 'terminating', *TERMINAL), (False, True), (False, True),
                (0, 10), (0, 20), (0, 30)):
            with self.subTest(status=status, deadline=deadline, wake=wake):
                raw = dict(session_id=17, target='local', status=status, returncode=None,
                           signal=0, error='', watching=True, has_deadline=deadline, has_wake=wake,
                           elapsed_ms=elapsed, remaining_ms=remaining, wake_remaining_ms=wake_remaining,
                           truncated=False, observation_error=None, stdout_bytes=b'ignored')
                self.assertEqual(native.semantic_state(raw), oracle(raw))
                self.assertEqual(raw['stdout_bytes'], b'ignored')

    def test_sparse_and_hidden_fields(self):
        for raw in ({}, {'has_wake': True}, {'status': 'failed', 'has_deadline': True, 'remaining_ms': None},
                    {'has_deadline': False, 'elapsed_ms': None}, {'returncode': None}, {'returncode': 0}):
            self.assertEqual(native.semantic_state(raw), oracle(raw))
        self.assertNotEqual(native.semantic_state({}), native.semantic_state({'returncode': None}))

    def test_projection_does_not_retain_input_objects(self):
        marker = ''.join(('passive', '-metadata', '-fixture'))
        raw = {'error': marker, 'has_deadline': True, 'elapsed_ms': 1, 'remaining_ms': 9}
        before = sys.getrefcount(marker)
        for _ in range(10000):
            self.assertEqual(native.semantic_state(raw)['deadline_elapsed_ms'], 10)
        self.assertEqual(sys.getrefcount(marker), before)

    def test_invalid_clock_never_fabricates_a_due_time(self):
        for raw in ({'has_wake': True, 'elapsed_ms': 2**64 - 1, 'wake_remaining_ms': 1},
                    {'has_deadline': True, 'remaining_ms': -1}):
            with self.assertRaises(OverflowError):
                native.semantic_state(raw)
        with self.assertRaises(TypeError):
            native.semantic_state({'has_wake': True, 'wake_remaining_ms': None})
        with self.assertRaises(TypeError):
            native.semantic_state([])


class PassiveOrdering(unittest.TestCase):
    def test_stale_guard_matches_all_tlc_facts(self):
        root = Path(__file__).resolve().parents[1]
        expected = runpy.run_path(str(root / 'pal_plugin/pal_shell_contracts/_remote_transitions.py'))['STALE']
        for facts in itertools.product((False, True), repeat=4):
            older_watch, older_sequence, terminal_regression, lost_bytes = facts
            for stream in ('stdout_total', 'stderr_total'):
                before = dict(status='exited' if terminal_regression else 'running', watch_generation=5,
                              event_sequence=10, stdout_total=20, stderr_total=30)
                after = {**before, 'status': 'running', 'watch_generation': 4 if older_watch else 5,
                         'event_sequence': 9 if older_sequence else 10}
                if lost_bytes:
                    after[stream] -= 1
                self.assertEqual(native.snapshot_is_older(after, before), expected[facts], (facts, stream))

    def test_sparse_counters_and_malformed_evidence(self):
        before = {'status': 'running'}
        self.assertFalse(native.snapshot_is_older(dict(before), before))
        self.assertFalse(native.snapshot_is_older({**before, 'stdout_total': 7}, before))
        for updates, failure in (({'event_sequence': -1}, OverflowError), ({'stdout_total': None}, TypeError),
                                 ({'watch_generation': 2**64}, OverflowError), ({'status': None}, TypeError)):
            with self.assertRaises(failure):
                native.snapshot_is_older({**before, **updates}, before)
        with self.assertRaises(KeyError):
            native.snapshot_is_older({}, before)


class PassivePackaging(unittest.TestCase):
    def test_wheel_staging_requires_observation_artifact(self):
        stage = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'packaging/build_palpkg.py'))['stage_wheel']
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            wheel = root / 'pal_shell_native-0.9.2-cp313-cp313-linux_x86_64.whl'
            def write(include_observation, include_host=True):
                with ZipFile(wheel, 'w') as archive:
                    archive.writestr('_pal_shell_rpc.fixture.so', b'rpc-fixture')
                    archive.writestr('_pal_shell_service.fixture.so', b'service-fixture')
                    archive.writestr('_pal_shell_local.fixture.so', b'local-fixture')
                    archive.writestr('pal_shell_bridge/__init__.py', b'')
                    if include_host:
                        archive.writestr('_pal_shell_host.fixture.so', b'host-fixture')
                    archive.writestr('pal_shell_worker/__init__.py', b'')
                    archive.writestr('libexec/pal-shell-local-worker', b'worker-fixture')
                    if include_observation:
                        archive.writestr('_pal_shell_observation.fixture.so', b'observation-fixture')
            write(False)
            dest = root / 'missing'
            with self.assertRaisesRegex(ValueError, 'native host dependencies'):
                stage(wheel, dest, '0.9.2')
            write(True, False)
            with self.assertRaisesRegex(ValueError, 'native host dependencies'):
                stage(wheel, root / 'missing-host', '0.9.2')
            write(True)
            dest = root / 'present'
            self.assertEqual(stage(wheel, dest, '0.9.2'), ('linux-x86_64', 'cp313'))
            native_path = dest / 'backend/linux-x86_64/cpython-313/_pal_shell_observation.fixture.so'
            self.assertEqual(native_path.read_bytes(), b'observation-fixture')
            self.assertEqual((native_path.parent / '_pal_shell_host.fixture.so').read_bytes(), b'host-fixture')
            self.assertEqual((native_path.parent / '_pal_shell_service.fixture.so').read_bytes(), b'service-fixture')
            self.assertEqual((native_path.parent / '_pal_shell_local.fixture.so').read_bytes(), b'local-fixture')


if __name__ == '__main__':
    unittest.main()
