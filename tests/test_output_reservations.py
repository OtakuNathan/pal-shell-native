"""Native resource owner versus the former set/count budget oracle."""
import random
import unittest

import _pal_shell_runtime as native
from pal_shell_worker.worker import OutputReservations
from pal_shell_worker.protocol import RemoteError


class ReservationsTests(unittest.TestCase):
    def test_native_matches_set_budget_oracle(self):
        rng = random.Random(17)
        for output, retained in ((7, 20), (1, 1), (8, 128), (2**63, 2**64-1)):
            owner = native.OutputReservations(output, retained)
            expected = set()
            for _ in range(1000):
                operation = str(rng.randrange(20))
                if rng.randrange(3) == 0:
                    owner.discard(operation)
                    expected.discard(operation)
                else:
                    admitted = operation in expected or (len(expected)+1)*output <= retained
                    self.assertEqual(owner.add(operation), admitted)
                    if admitted:
                        expected.add(operation)
                self.assertEqual(owner.count(), len(expected))
                self.assertEqual(owner.reserved_bytes(), len(expected)*output)
                self.assertEqual(owner.available(), (len(expected)+1)*output <= retained)

    def test_worker_facade_keeps_capacity_and_duplicate_semantics(self):
        owner = OutputReservations(8, 8)
        self.assertFalse(owner)
        owner.add('operation')
        owner.add('operation')
        self.assertEqual(len(owner), 1)
        self.assertFalse(owner.available())
        with self.assertRaises(RemoteError) as caught:
            owner.add('other')
        self.assertEqual(caught.exception.code, 'output_capacity')
        self.assertEqual(owner.reserved_bytes(), 8)
        owner.discard('')
        owner.discard('unknown')
        self.assertTrue(owner)
        owner.discard('operation')
        owner.discard('operation')
        self.assertFalse(owner)
        owner.add('other')
        self.assertEqual(owner.reserved_bytes(), 8)

    def test_invalid_native_input_never_reserves(self):
        for output, retained in ((0, 0), (0, 8), (9, 8)):
            with self.assertRaises(RuntimeError):
                native.OutputReservations(output, retained)
        owner = native.OutputReservations(1, 8)
        for operation in ('', 'x'*129, 'a\0b'):
            with self.assertRaises(RuntimeError):
                owner.add(operation)
            self.assertEqual(owner.count(), 0)


if __name__ == '__main__':
    unittest.main()
