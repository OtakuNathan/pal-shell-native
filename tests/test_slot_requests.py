"""Native Slot admission compared with the previous asyncio queue owner."""
import asyncio
from pathlib import Path
import random
import runpy
import unittest
from pal_shell_remote.admission import RequestAdmission
from pal_shell_worker.protocol import RemoteError

Oracle = runpy.run_path(str(Path(__file__).parent / 'oracles/admission.py'))['RequestAdmission']


class SlotRequestTests(unittest.IsolatedAsyncioTestCase):
    async def trace(self, cls, actions):
        owner = cls(capacity=2, queue_limit=5, timeout=60)
        tasks, events, log, snapshots = {}, {}, [], []
        async def request(name):
            try:
                async with owner.permit():
                    log.append(('start', name))
                    await events[name].wait()
                    log.append(('end', name))
            except RemoteError as error:
                log.append(('error', name, error.code, error.effect))
            except asyncio.CancelledError:
                log.append(('cancel', name))
                raise
        for action, value in actions:
            if action == 'spawn':
                events[value] = asyncio.Event()
                tasks[value] = asyncio.create_task(request(value))
            elif action == 'release' and value in events:
                events[value].set()
            elif action == 'cancel' and value in tasks:
                tasks[value].cancel()
            elif action == 'resize':
                owner.capacity = value
            elif action == 'queue':
                owner.queue_limit = value
            elif action == 'timeout':
                owner.timeout = value
            elif action == 'close':
                owner.close()
            # Settle OS descriptor wakeups as well as direct oracle callbacks.
            for _ in range(8):
                await asyncio.sleep(0)
            snapshots.append((owner.active, len(owner.waiters), owner.closed, tuple(log)))
        owner.close()
        for event in events.values():
            event.set()
        await asyncio.gather(*tasks.values(), return_exceptions=True)
        self.assertEqual(owner.active, 0)
        if isinstance(owner, RequestAdmission):
            self.assertEqual(owner.native.count(), 0)
        return snapshots, log

    async def test_old_queue_trace_parity(self):
        rng = random.Random(82)
        for cycle in range(8):
            actions = []
            spawned = 0
            for step in range(150):
                action = rng.randrange(10)
                if action < 4:
                    actions.append(('spawn', spawned)); spawned += 1
                elif action < 6:
                    actions.append(('cancel', rng.randrange(max(1, spawned))))
                elif action < 8:
                    actions.append(('release', rng.randrange(max(1, spawned))))
                elif action == 8:
                    actions.append(('resize', rng.randrange(4)))
                else:
                    actions.append(('queue', rng.randrange(6)))
                if step == 120:
                    actions.append(('close', None))
                if cycle % 2 and step == 60:
                    actions.append(('timeout', 0))
            self.assertEqual(await self.trace(RequestAdmission, actions), await self.trace(Oracle, actions), cycle)

    async def test_stale_release_cannot_remove_new_operation_or_session(self):
        owner = RequestAdmission(1)
        first = owner.begin('operation', guarded=True)
        self.assertTrue(owner.claim_session(first, 'epoch', 1))
        owner.release(first)
        second = owner.begin('operation', guarded=True)
        self.assertTrue(owner.claim_session(second, 'epoch', 1))
        owner.release(first)
        with self.assertRaises(RemoteError) as error:
            owner.begin('operation', guarded=True)
        self.assertEqual(error.exception.code, 'target_busy')
        self.assertEqual(error.exception.effect, 'unknown')
        other = owner.begin('different', guarded=True)
        self.assertFalse(owner.claim_session(other, 'epoch', 1))
        self.assertTrue(owner.claim_session(other, 'other-epoch', 1))
        owner.release(other); owner.release(second)
        self.assertEqual(owner.native.count(), 0)

    async def test_invalid_reacquire_does_not_cancel_existing_grant(self):
        owner = RequestAdmission(1)
        scope = await owner.acquire()
        with self.assertRaises(RuntimeError):
            await owner.acquire(scope)
        self.assertEqual(owner.active, 1)
        owner.release(scope)
        self.assertEqual(owner.active, 0)
        with self.assertRaises(ValueError):
            RequestAdmission().release(scope)

    async def test_closed_notifications_can_be_repeated_without_duplicate_settlement(self):
        owner = RequestAdmission(1)
        active = await owner.acquire()
        pending = asyncio.create_task(owner.acquire())
        await asyncio.sleep(0)
        owner.close(); owner.close()
        with self.assertRaises(RemoteError) as error:
            await pending
        self.assertEqual(error.exception.effect, 'not_started')
        owner.release(active)
        self.assertEqual(owner.native.count(), 0)


if __name__ == '__main__':
    unittest.main()
