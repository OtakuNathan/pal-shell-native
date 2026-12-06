"""Native output admission and delivery own decisions across asynchronous boundaries."""
import asyncio
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from pal.core.runtime import PalCore  # Initialize host before the execution extension.
from pal_shell_native.runtime import NativeShellOwner, PendingOutput
from pal_shell_native.observation_ledger import NativeObservationError


class PendingTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.owner = NativeShellOwner()
        self.raw = dict(session_id=0, target=1, runtime_epoch='epoch', output_id='same',
            status='exited', returncode=0, stdout_total=5, stderr_total=0)

    async def asyncTearDown(self):
        await self.owner.close()

    async def test_failure_pruning_and_ack_retirement_match_target_epoch_and_output(self):
        for call, metadata in [('old', {}), ('target', {'target': 2}), ('epoch', {'runtime_epoch': 'new'})]:
            self.owner.pending[call] = PendingOutput({**self.raw, **metadata}, 'turn', delivered=True, failure='save failed')
        self.owner.pending['new'] = PendingOutput(self.raw, 'turn', prepared=True, failure='save failed')
        await self.owner.commit('new')
        self.assertEqual(set(self.owner.pending), {'target', 'epoch', 'new'})
        self.assertEqual(self.owner.pending.matching(self.raw, retire=True), 1)
        self.assertEqual(set(self.owner.pending), {'target', 'epoch'})

    async def test_capacity_is_reserved_before_suspended_materialization(self):
        entered, gate = asyncio.Event(), asyncio.Event()
        loads = []
        async def materialize(owner, raw, **kwargs):
            loads.append(raw['output_id'])
            entered.set()
            await gate.wait()
            return {**raw, 'stdout': 'saved'}
        def call(identity):
            return SimpleNamespace(meta={'tool_call': SimpleNamespace(call_id=identity), 'turn_id': 'turn'})
        with patch('pal_shell_native.runtime.REMOTE_PENDING_BYTES', 5), patch(
            'pal_shell_native.snapshot_delivery.materialize_delivery', materialize):
            first = asyncio.create_task(self.owner.stage(call('first'), self.raw))
            try:
                await asyncio.wait_for(entered.wait(), 2)
                second = await self.owner.stage(call('second'), {**self.raw, 'output_id': 'second', 'stdout_total': 1})
                self.assertIn('output_error', second.structured)
                self.assertEqual(loads, ['same'])
                self.assertFalse(self.owner.pending['first'].delivered)
                self.assertTrue(self.owner.completion_blocked)
            finally:
                gate.set()
                await first

    async def test_stale_handles_and_external_metadata_cannot_retarget_delivery(self):
        dto = PendingOutput(dict(self.raw), 'turn')
        self.owner.pending['call'] = dto
        old = self.owner.pending['call']
        dto.result['target'] = 99
        exposed = old.result
        exposed['output_id'] = 'different'
        self.assertEqual(old.result, self.raw)
        self.owner.pending['call'] = PendingOutput({**self.raw, 'target': 2}, 'turn')
        with self.assertRaises(NativeObservationError):
            old.prepared = True
        self.assertFalse(self.owner.pending['call'].prepared)
        self.assertFalse(self.owner.completion_blocked_for(1))
        self.assertTrue(self.owner.completion_blocked_for(2))

    async def test_host_payload_map_cannot_make_native_work_idle(self):
        self.owner.pending['call'] = PendingOutput(self.raw, 'turn')
        self.owner.pending.payloads.clear()
        self.assertTrue(self.owner.has_work)
        self.assertTrue(self.owner.completion_blocked)
        with self.assertRaisesRegex(RuntimeError, 'execution_busy'):
            self.owner.check_idle()
        self.owner.pending.clear()
        self.assertFalse(self.owner.has_work)

    async def test_failed_host_publication_preserves_previous_native_record(self):
        self.owner.pending['call'] = PendingOutput(self.raw, 'turn')
        original = self.owner.pending['call']
        class FailOnce(dict):
            def __setitem__(self, key, value):
                if value is not original:
                    raise MemoryError('host publication failed')
                return super().__setitem__(key, value)
        self.owner.pending.payloads = FailOnce(self.owner.pending.payloads)
        with self.assertRaisesRegex(MemoryError, 'host publication'):
            self.owner.pending['call'] = PendingOutput(self.raw, 'turn', prepared=True)
        self.assertIs(self.owner.pending['call'], original)
        self.assertFalse(original.prepared)
        self.assertTrue(self.owner.pending.reserve('call', 5))

    async def test_borrowed_recovery_retires_only_its_own_turn(self):
        self.owner.pending['original'] = PendingOutput(self.raw, 'main', delivered=True, failure='save failed')
        original = self.owner.pending['original']
        self.owner.pending['reader'] = PendingOutput(self.raw, 'side', prepared=True, recovery_of='original', borrowed=True)
        await self.owner.commit('reader')
        self.assertEqual(set(self.owner.pending), {'original'})
        self.assertIs(self.owner.pending['original'], original)
        self.assertTrue(original.failure)

    async def test_failure_projection_setdefault_returns_the_native_view(self):
        pending = self.owner.pending.setdefault('call', PendingOutput(self.raw, 'turn'))
        self.assertIs(pending, self.owner.pending['call'])
        pending.delivered = True
        pending.failure = 'Output unavailable'
        self.assertFalse(self.owner.completion_blocked)
        self.assertTrue(self.owner.pending['call'].failure)
        self.assertIs(self.owner.pending.setdefault('call', PendingOutput({}, 'other')), pending)

    async def test_late_terminal_delivery_does_not_change_or_retire_replacement_session(self):
        started, gate = asyncio.Event(), asyncio.Event()
        released = []
        class Shell:
            _foreground = {}
            _completions = {}
            execution_work = False
            async def acknowledge_completion(self, event):
                released.append(event.result['output_id'])
                started.set()
                await gate.wait()
            def forget_output(self, result):
                pass
            async def close(self):
                pass
        self.owner._shell = Shell()
        self.owner.sessions[7] = {'target': 1}
        raw = {**self.raw, 'session_id': 7}
        self.owner.pending['call'] = PendingOutput(raw, 'old', prepared=True)
        self.owner.sessions[7] = {'target': 2, 'watching': False}
        replacement = self.owner.sessions[7]
        await self.owner.commit('call')
        await asyncio.wait_for(started.wait(), 2)
        self.assertNotIn('committed', replacement)
        gate.set()
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        self.assertIs(self.owner.sessions[7], replacement)
        self.assertEqual(released, ['same'])
        self.assertNotIn('terminal_delivered', replacement)
