"""Admission oracle and transitional Worker payload integration."""
import random
import json
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import _pal_shell_runtime as native
from pal_shell_worker.worker import Worker
from pal_shell_worker.protocol import RemoteError, digest


class OperationIndexTests(unittest.TestCase):
    def test_native_matches_former_admission_order(self):
        rng = random.Random(23)
        index = native.OperationIndex(7)
        expected = {}
        for _ in range(4000):
            operation = str(rng.randrange(12))
            fingerprint = digest(rng.randrange(4))
            if rng.randrange(5) == 0:
                self.assertEqual(index.forget_unsubmitted(operation, index.generation(operation)), operation in expected)
                expected.pop(operation, None)
            else:
                if operation in expected:
                    wanted = 1 if expected[operation] == fingerprint else 2
                else:
                    wanted = 3 if len(expected) == 7 else 0
                self.assertEqual(index.admit(operation, fingerprint), wanted)
                if wanted == 0:
                    expected[operation] = fingerprint
            self.assertEqual(index.count(), len(expected))
            for key, fingerprint in expected.items():
                self.assertEqual(index.fingerprint(key, index.generation(key)), fingerprint)

    def make_worker(self):
        worker = Worker.__new__(Worker)
        worker.config = SimpleNamespace(operation_limit=1)
        worker.operation_index = native.OperationIndex(1)
        worker.operations = {}
        return worker

    def test_worker_fingerprint_survives_input_redaction(self):
        worker = self.make_worker()
        args = {'cmd': 'cat', 'stdin': 'secret'}
        op, fresh = worker._record('op', 'submit', args)
        self.assertTrue(fresh)
        op.args.pop('stdin')
        self.assertNotIn('fingerprint', vars(op))
        self.assertEqual(op.fingerprint, digest(['submit', args]))
        replay, fresh = worker._record('op', 'submit', args)
        self.assertIs(replay, op)
        self.assertFalse(fresh)
        for identity, values, code in (
            ('op', {'cmd': 'cat', 'stdin': 'changed'}, 'operation_conflict'),
            ('next', args, 'operation_capacity'),
        ):
            with self.assertRaises(RemoteError) as caught:
                worker._record(identity, 'submit', values)
            self.assertEqual(caught.exception.code, code)
        self.assertEqual(worker.operation_index.count(), 1)
        worker._forget_unsubmitted('op')
        self.assertEqual(worker.operation_index.count(), 0)
        self.assertFalse(worker.operations)
        self.assertTrue(worker._record('op', 'submit', {'cmd': 'new'})[1])
        with self.assertRaises(RuntimeError):
            _ = op.fingerprint

    def test_payload_construction_failure_rolls_back_before_dispatch(self):
        worker = self.make_worker()
        with patch('pal_shell_worker.worker.Operation', side_effect=MemoryError):
            with self.assertRaises(MemoryError):
                worker._record('op', 'submit', {'cmd': 'true'})
        self.assertEqual(worker.operation_index.count(), 0)
        self.assertFalse(worker.operations)
        self.assertTrue(worker._record('op', 'submit', {'cmd': 'different'})[1])

    def test_native_owns_detached_state_and_payload(self):
        worker = self.make_worker()
        op, _ = worker._record('op', 'submit', {'cmd': 'true'})
        self.assertEqual(op.snapshot(), {'operation_id': 'op', 'state': 'pending', 'result': None, 'error': None})
        op.prepare()
        self.assertEqual(op.state, 'approval_required')
        with self.assertRaises(RuntimeError):
            op.prepare()
        op.commit()
        value = {'status': 'accepted', 'nested': {'value': '中文'}}
        op.settle(value, None)
        value['nested']['value'] = 'changed externally'
        snapshot = op.snapshot()
        self.assertEqual(snapshot['result']['nested']['value'], '中文')
        snapshot['result']['nested']['value'] = 'changed snapshot'
        self.assertEqual(op.result['nested']['value'], '中文')
        self.assertFalse({'state', 'result', 'error'} & vars(op).keys())
        op.result = {'retired': True}
        self.assertEqual(op.result, {'retired': True})
        op.settle(None, {'code': 'shutdown_failed', 'effect': 'applied'})
        self.assertEqual(op.state, 'failed')
        self.assertIsNone(op.result)
        self.assertEqual(op.error['effect'], 'applied')
        with self.assertRaises(RuntimeError):
            op.result = {'wrong': True}
        with self.assertRaises(TypeError):
            op.settle({'unsupported': object()}, None)
        self.assertEqual(op.state, 'failed')
        self.assertEqual(op.error['effect'], 'applied')

    def test_lifecycle_trace_matches_legacy_settlement(self):
        rng = random.Random(31)
        index = native.OperationIndex(1)
        self.assertEqual(index.admit('op', digest(1)), 0)
        generation = index.generation('op')
        state, result, error = 'pending', None, None
        for step in range(2000):
            current = rng.randrange(5) != 0
            supplied = generation if current else generation + 1
            action = rng.choice(('prepare', 'commit', 'success', 'failure', 'replace'))
            if action == 'prepare':
                allowed = current and state == 'pending'
                self.assertEqual(index.prepare('op', supplied), allowed)
                if allowed:
                    state = 'approval_required'
            elif action == 'commit':
                allowed = current and state == 'approval_required'
                self.assertEqual(index.commit('op', supplied), allowed)
                if allowed:
                    state = 'pending'
            elif action == 'replace':
                allowed = current and state == 'complete'
                self.assertEqual(index.replace_result('op', supplied, json.dumps({'receipt': step})), allowed)
                if allowed:
                    result = {'receipt': step}
            else:
                failed = action == 'failure'
                value = {'step': step}
                self.assertEqual(index.settle('op', supplied, json.dumps(None if failed else value),
                                              json.dumps(value if failed else None), failed), current)
                if current:
                    state = 'failed' if failed else 'complete'
                    result, error = (None, value) if failed else (value, None)
            self.assertEqual(index.state('op', generation), state)
            self.assertEqual(json.loads(index.payload('op', generation, False)), result)
            self.assertEqual(json.loads(index.payload('op', generation, True)), error)

    def test_live_limit_changes_retain_existing_records(self):
        worker = self.make_worker()
        first, _ = worker._record('one', 'submit', {'cmd': 'one'})
        worker.config.operation_limit = 2
        second, _ = worker._record('two', 'submit', {'cmd': 'two'})
        worker.config.operation_limit = 1
        self.assertIs(worker._record('one', 'submit', {'cmd': 'one'})[0], first)
        self.assertIs(worker._record('two', 'submit', {'cmd': 'two'})[0], second)
        with self.assertRaises(RemoteError) as caught:
            worker._record('three', 'submit', {'cmd': 'three'})
        self.assertEqual(caught.exception.code, 'operation_capacity')
        self.assertEqual(worker.operation_index.count(), 2)
        worker.config.operation_limit = 3
        self.assertTrue(worker._record('three', 'submit', {'cmd': 'three'})[1])
        self.assertFalse(worker.operation_index.set_limit(0))
        self.assertFalse(worker.operation_index.set_limit(100001))
        self.assertEqual(worker.operation_index.count(), 3)

    def test_invalid_native_identity_never_enters_index(self):
        index = native.OperationIndex(1)
        for operation, fingerprint in (('', digest(1)), ('x'*129, digest(1)),
                                       ('a\0b', digest(1)), ('op', 'short'), ('op', 'g'*64)):
            self.assertEqual(index.admit(operation, fingerprint), 4)
            self.assertEqual(index.count(), 0)


if __name__ == '__main__':
    unittest.main()
