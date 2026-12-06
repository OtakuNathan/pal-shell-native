"""Admission oracle and transitional Worker payload integration."""
import random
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

    def test_invalid_native_identity_never_enters_index(self):
        index = native.OperationIndex(1)
        for operation, fingerprint in (('', digest(1)), ('x'*129, digest(1)),
                                       ('a\0b', digest(1)), ('op', 'short'), ('op', 'g'*64)):
            self.assertEqual(index.admit(operation, fingerprint), 4)
            self.assertEqual(index.count(), 0)
