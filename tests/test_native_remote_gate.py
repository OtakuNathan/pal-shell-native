"""Compare the production native owner against the former Python gate."""
from pathlib import Path
import random
import runpy
import unittest
from pal_shell_remote.execution_gate import ExecutionGate
from pal_shell_contracts.remote_lifecycle import operation_kind, operation_phase
from pal_shell_worker.protocol import RemoteError

Oracle = runpy.run_path(str(Path(__file__).parent / 'oracles/execution_gate.py'))['ExecutionGate']


def normalized(operations):
    return {oid: (operation_kind(r), operation_phase(r), r.get('epoch'),
                  r.get('session_id', 0), r.get('output_id', ''), bool(r.get('hold_output')), bool(r.get('control')))
            for oid, r in operations.items()}


class NativeRemoteGateTests(unittest.TestCase):
    def test_old_owner_trace_parity(self):
        rng = random.Random(61)
        gate, oracle = ExecutionGate(1), Oracle(1)
        for step in range(5000):
            if step and step % 500 == 0:
                gate, oracle = ExecutionGate(1), Oracle(1)
            oid, epoch = str(rng.randrange(100)), rng.choice((None, 'one', 'two'))
            sid, output = rng.randrange(8), str(rng.randrange(8))
            method = rng.choice(('claim', 'claim_control', 'connected', 'restore', 'bind', 'sign',
                                 'failed', 'cancel_prepared', 'query_failed', 'reconcile_prepared',
                                 'result', 'snapshot', 'release'))
            kind = rng.choice(('execution', 'control', 'privileged', 'shutdown'))
            status = rng.choice(('running', 'terminating', 'exited', 'failed', 'accepted', 'input_accepted'))
            snapshot = dict(status=status, session_id=sid, output_id=output,
                            execution_id=oid, runtime_epoch=epoch)
            if method == 'claim':
                args, kwargs = (oid, epoch, bool(rng.randrange(2))), {'kind': kind}
            elif method == 'claim_control': args, kwargs = (oid, epoch, sid), {}
            elif method == 'connected': args, kwargs = (epoch,), {}
            elif method == 'restore':
                record = dict(operation_id=oid, epoch=epoch, kind=kind, session_id=sid,
                              output_id=output, hold_output=bool(rng.randrange(2)),
                              state=rng.choice(('running', 'delivery', 'unknown', 'submitting')))
                if kind in ('privileged', 'shutdown'): record['unsigned'] = bool(rng.randrange(2))
                args, kwargs = ([record],), {}
            elif method == 'failed': args, kwargs = (oid, rng.choice(('unknown', 'not_started')), epoch), {}
            elif method == 'cancel_prepared': args, kwargs = (oid,), {}
            elif method == 'result':
                response = dict(state=rng.choice(('pending', 'complete', 'approval_required')),
                                result=rng.choice((None, snapshot)))
                if rng.randrange(3) == 0: response['error'] = {'effect': rng.choice(('unknown', 'not_started'))}
                args, kwargs = (oid, response, rng.choice((epoch, 'foreign'))), {}
            elif method == 'snapshot': args, kwargs = (snapshot, rng.choice((epoch, 'foreign')), rng.choice((oid, None))), {}
            elif method == 'release': args, kwargs = (output, epoch), {}
            else: args, kwargs = (oid, epoch), {}
            results = []
            for owner in (gate, oracle):
                try:
                    results.append(('ok', getattr(owner, method)(*args, **kwargs)))
                except RemoteError as error:
                    results.append(('error', error.code, error.effect))
            self.assertEqual(results[0], results[1], (step, method, args))
            self.assertEqual(normalized(gate.operations), normalized(oracle.operations), (step, method, args))
            self.assertEqual(gate.retired, oracle.retired)
            self.assertEqual(gate.current_epoch, oracle.current_epoch)
            self.assertEqual(gate.status(), oracle.status())
            expected_busy = any((r['state'] == 'unknown' or (r.get('control') and r['state'] in {'submitting', 'pending'}))
                                and r.get('epoch') == epoch and r.get('session_id') == sid
                                for r in oracle.operations.values())
            self.assertEqual(gate.busy(epoch, sid), expected_busy)

    def test_inspection_cannot_change_authority(self):
        gate = ExecutionGate(1)
        gate.claim('op', 'epoch')
        gate.operations['op']['state'] = 'retired'
        gate.retired['op'] = 'epoch'
        self.assertEqual(gate.operations['op']['state'], 'submitting')
        self.assertFalse(gate.retired)
        self.assertFalse(ExecutionGate(2).operations)


if __name__ == '__main__':
    unittest.main()
