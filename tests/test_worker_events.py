"""Native mailbox versus the former Worker dict/cursor implementation."""
import random
import unittest

import _pal_shell_runtime as native
from pal_shell_worker.worker import WorkerEvents


class WorkerEventsTests(unittest.TestCase):
    def test_legacy_event_trace_parity(self):
        rng = random.Random(43)
        mailbox = WorkerEvents()
        expected, cursor = {}, 0
        terminal = {'exited', 'cancelled', 'timed_out', 'failed'}
        for step in range(4000):
            output = rng.randrange(1, 50)
            action = rng.randrange(5)
            if action < 3:
                status = rng.choice(('running', 'terminating', 'exited', 'cancelled', 'timed_out', 'failed'))
                watching = bool(rng.randrange(2))
                result = {'status': status, 'execution_id': str(step), 'nested': {'output': output}}
                mailbox.publish(output, result, watching)
                cursor += 1
                if watching or status in terminal:
                    expected[output] = {'cursor': cursor, 'result': result}
                else:
                    expected.pop(output, None)
            elif action == 3:
                mailbox.discard(output)
                expected.pop(output, None)
            else:
                mailbox.associate(output, 'late')
                if output in expected:
                    expected[output]['result']['execution_id'] = 'late'
            after = rng.randrange(cursor + 1)
            wanted = sorted((e for e in expected.values() if e['cursor'] > after), key=lambda e: e['cursor'])[:32]
            self.assertEqual(mailbox.page(after), wanted)
            self.assertEqual(mailbox.after(after), bool(wanted))
            self.assertEqual(len(mailbox), len(expected))
            self.assertEqual(mailbox._native.cursor(), cursor)

    def test_detached_snapshots_and_no_resurrection(self):
        mailbox = WorkerEvents()
        original = {'status': 'exited', 'execution_id': '', 'nested': {'value': 1}}
        mailbox.publish(4, original, False)
        original['nested']['value'] = 9
        mailbox.associate(4, 'operation')
        result = mailbox.page(0)
        self.assertEqual(result[0]['result']['nested']['value'], 1)
        self.assertEqual(result[0]['result']['execution_id'], 'operation')
        self.assertEqual(result[0]['cursor'], 1)
        result[0]['result']['nested']['value'] = 7
        self.assertEqual(mailbox.page(0)[0]['result']['nested']['value'], 1)
        mailbox.discard(4)
        mailbox.associate(4, 'stale')
        self.assertFalse(mailbox)
        self.assertFalse(mailbox.after(0))
        self.assertEqual(mailbox._native.cursor(), 1)

    def test_exhaustion_never_wraps_or_replaces_retained_result(self):
        owner = native.WorkerEvents(2**63-2)
        owner.publish(1, 'exited', False, '{}', 'last')
        for output, watched in ((1, False), (2, True)):
            with self.assertRaises(RuntimeError):
                owner.publish(output, 'running', watched, '{}', 'overflow')
        self.assertEqual(owner.cursor(), 2**63-1)
        self.assertEqual(owner.count(), 1)
        self.assertEqual(owner.page(0, 32)[0]['execution_id'], 'last')


if __name__ == '__main__':
    unittest.main()
