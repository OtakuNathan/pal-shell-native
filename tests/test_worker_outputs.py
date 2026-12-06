"""Retained metadata parity with the former three Python maps."""
import random
import unittest

import _pal_shell_runtime as native
from pal_shell_worker.worker import WorkerOutputs


class WorkerOutputsTests(unittest.TestCase):
    def test_legacy_trace_parity(self):
        rng = random.Random(91)
        outputs = WorkerOutputs()
        snapshots, tokens, owners = {}, {}, {}
        terminal = {'exited', 'cancelled', 'timed_out', 'failed'}
        for step in range(3000):
            output = rng.randrange(1, 25)
            action = rng.randrange(4)
            if action < 2:
                event = {'output_id': output, 'status': rng.choice(('running', 'terminating', 'input_accepted', 'acknowledged', *sorted(terminal))), 'step': step}
                token = outputs.observe(event)
                if output in tokens:
                    self.assertEqual(token, tokens[output])
                tokens.setdefault(output, token)
                old = snapshots.get(token)
                if old is None or old['status'] not in terminal or event['status'] in terminal:
                    snapshots[token] = event.copy()
                event['step'] = -1
            elif action == 2:
                owners[output] = str(step)
                outputs.associate(output, str(step))
            elif output in tokens:
                token = tokens.pop(output)
                self.assertEqual(outputs.retire(token), owners.pop(output, ''))
                del snapshots[token]
                self.assertIsNone(outputs.get(token))
            self.assertEqual(len(outputs), len(snapshots))
            self.assertEqual(outputs.active(), sum(e['status'] not in terminal for e in snapshots.values()))
            for output in range(1, 25):
                self.assertEqual(output in outputs, output in tokens)
                self.assertEqual(outputs.execution(output), owners.get(output, ''))
                if output in tokens:
                    self.assertEqual(outputs[tokens[output]], {'native_id': output, 'event': snapshots[tokens[output]]})

    def test_binary_paths_and_detached_views(self):
        outputs = WorkerOutputs()
        event = {'output_id': 1, 'status': 'exited', 'stdout_bytes': b'\x00\xff', 'stderr_bytes': b'', 'stdout_path': '/tmp/输出'}
        token = outputs.observe(event)
        self.assertEqual(outputs[token]['event'], event)
        outputs[token]['event']['stdout_path'] = 'changed'
        self.assertEqual(outputs[token]['event'], event)
        self.assertFalse(WorkerOutputs())

    def test_collision_does_not_publish_or_rebind(self):
        outputs = native.WorkerOutputs(True)
        outputs.associate(2, 'pending')
        self.assertEqual(outputs.observe(1, 'running', '{}', 'shared'), 'shared')
        with self.assertRaises(RuntimeError):
            outputs.observe(2, 'running', '{}', 'shared')
        self.assertEqual(outputs.count(), 1)
        self.assertFalse(outputs.known(2))
        self.assertEqual(outputs.execution(2), 'pending')
        self.assertEqual(outputs.get('shared')['native_id'], 1)


if __name__ == '__main__':
    unittest.main()
