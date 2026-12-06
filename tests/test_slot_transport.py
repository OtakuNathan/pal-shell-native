"""Native transport generation pins, once-only close and async Slot teardown."""
import asyncio
import gc
import os
import subprocess
import sys
import unittest
import weakref
import _pal_shell_host as native
from pal_shell_remote.transport_owner import TransportOwner
from pal_shell_worker.protocol import RemoteError


class Connection:
    def __init__(self):
        self.closed = False
        self.calls = 0
    async def close(self):
        self.calls += 1
        self.closed = True


class NativeTransportTests(unittest.IsolatedAsyncioTestCase):
    async def test_physical_close_requires_quiescence_and_exact_generation(self):
        owner, first = native.SlotTransport(), Connection()
        owner.publish(first)
        identity = owner.acquire(asyncio.current_task())
        self.assertIs(owner.begin(*identity), first)
        self.assertTrue(owner.force(1))
        with self.assertRaisesRegex(RuntimeError, 'calls remain'):
            owner.start_close(1)
        self.assertFalse(owner.settle(1, True))
        self.assertTrue(owner.end(*identity))
        closer = owner.start_close(1)
        with self.assertRaisesRegex(RuntimeError, 'authority'):
            owner.start_close(1)
        await closer.close()
        self.assertTrue(owner.settle(1, True))
        self.assertNotIn(owner, native._slot_transports)
        second = Connection()
        owner.publish(second)
        self.assertEqual(owner.generation, 2)
        self.assertEqual(owner.release(*identity, False), 1)
        self.assertEqual(owner.release(*identity, False), 0)
        self.assertFalse(owner.force(1))
        self.assertFalse(owner.settle(1, True))
        self.assertIs(owner.connection, second)
        self.assertEqual(owner.state, 'Open')
        self.assertTrue(owner.force(2))
        await owner.start_close(2).close()
        self.assertTrue(owner.settle(2, True))
        self.assertEqual((first.calls, second.calls, owner.count), (1, 1, 0))

    async def test_native_pin_and_actor_gc_cycle_are_released_after_join(self):
        owner, connection = native.SlotTransport(), Connection()
        resource = weakref.ref(connection)
        owner.publish(connection)
        actor = asyncio.get_running_loop().create_future()
        actor.add_done_callback(lambda _, owner=owner: None)
        reference = weakref.ref(actor)
        owner.acquire(actor)
        del connection, actor
        gc.collect()
        self.assertIsNotNone(resource())
        self.assertIsNotNone(reference())
        self.assertTrue(owner.force(1))
        await owner.start_close(1).close()
        self.assertTrue(owner.settle(1, True))
        del owner
        gc.collect()
        self.assertIsNone(reference())
        self.assertIsNone(resource())

    async def test_foreign_thread_cannot_mutate_generation(self):
        owner, connection = native.SlotTransport(), Connection()
        owner.publish(connection)
        with self.assertRaisesRegex(RuntimeError, 'owner thread'):
            await asyncio.to_thread(owner.force, 1)
        self.assertEqual(owner.state, 'Open')
        owner.force(1)
        await owner.start_close(1).close()
        owner.settle(1, True)

    async def test_quarantine_remains_pinned_without_retry_or_replacement(self):
        script = '''
import _pal_shell_host as native
import gc, weakref
class Resource: pass
owner, resource = native.SlotTransport(), Resource()
reference = weakref.ref(resource)
owner.publish(resource)
identity = owner.acquire(object())
owner.begin(*identity)
assert owner.force(1)
assert owner.settle(1, False)
assert owner.end(*identity)
assert owner.release(*identity, True) == 1
assert not owner.force(1)
try: owner.publish(Resource())
except RuntimeError: pass
else: raise AssertionError('quarantine was replaced')
del owner, resource
import sys
sys.modules.pop('_pal_shell_host', None)
del native
gc.collect()
assert reference() is not None
'''
        result = await asyncio.to_thread(subprocess.run, [sys.executable, '-c', script],
                                         env=os.environ.copy(), capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    async def test_adapter_drain_timeout_and_close_failure_never_retry_physical_close(self):
        script = '''
import asyncio, gc, weakref
from pal_shell_remote.transport_owner import TransportOwner
class Connection:
    closed = False
    calls = 0
    def __init__(self, fail=False):
        self.fail = fail
        self.entered, self.release = asyncio.Event(), asyncio.Event()
    async def request(self, *args, **kwargs):
        self.entered.set()
        try: await asyncio.Future()
        except asyncio.CancelledError: await self.release.wait()
        return {'done': True}
    async def close(self):
        self.calls += 1
        if self.fail: raise OSError('close receipt uncertain')
        self.closed = True
async def main():
    owner, connection = TransportOwner(drain_timeout=.01), Connection()
    owner.publish(connection)
    async def call():
        capability = owner.acquire()
        try: return await owner.call(capability, 'hold', {})
        finally: await owner.release(capability, reuse=not connection.closed)
    pending = asyncio.create_task(call())
    await connection.entered.wait()
    assert not await owner.revoke()
    assert owner.native.state == 'Quarantined' and connection.calls == 0
    connection.release.set()
    assert await pending == {'done': True}
    assert owner.native.count == 0
    assert not await owner.revoke() and connection.calls == 0
    reference = weakref.ref(connection)
    del pending, connection, owner
    gc.collect()
    assert reference() is not None
    owner, connection = TransportOwner(), Connection(fail=True)
    owner.publish(connection)
    assert not await owner.revoke()
    assert owner.native.state == 'Quarantined' and connection.calls == 1
    assert not await owner.revoke() and connection.calls == 1
asyncio.run(main())
'''
        result = await asyncio.to_thread(subprocess.run, [sys.executable, '-c', script],
                                         env=os.environ.copy(), capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class TransportAdapterTests(unittest.IsolatedAsyncioTestCase):
    async def test_ready_confirmation_completes_before_scheduled_revoke_interrupt(self):
        response = asyncio.get_running_loop().create_future()
        entered = asyncio.Event()
        class Ready(Connection):
            async def request(self, *args, **kwargs):
                entered.set()
                return await response
        owner, connection = TransportOwner(), Ready()
        owner.publish(connection)
        async def call():
            capability = owner.acquire()
            try:
                return await owner.call(capability, 'test', {})
            finally:
                await owner.release(capability, reuse=not connection.closed)
        pending = asyncio.create_task(call())
        await entered.wait()
        response.set_result({'confirmed': True})
        self.assertTrue(await owner.revoke())
        self.assertEqual(await pending, {'confirmed': True})
        self.assertEqual(connection.calls, 1)

    async def test_cancelled_revoke_caller_does_not_cancel_shared_drain(self):
        entered, cancelled, release = asyncio.Event(), asyncio.Event(), asyncio.Event()
        class Blocking(Connection):
            async def request(self, *args, **kwargs):
                entered.set()
                try:
                    await asyncio.Future()
                except asyncio.CancelledError:
                    cancelled.set()
                    await release.wait()
                    raise
        owner, connection = TransportOwner(), Blocking()
        owner.publish(connection)
        async def call():
            capability = owner.acquire()
            try:
                await owner.call(capability, 'hold', {})
            finally:
                await owner.release(capability, reuse=not connection.closed)
        pending = asyncio.create_task(call())
        await entered.wait()
        first = asyncio.create_task(owner.revoke())
        await cancelled.wait()
        self.assertEqual(connection.calls, 0)
        first.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await first
        second = asyncio.create_task(owner.revoke())
        await asyncio.sleep(0)
        self.assertFalse(second.done())
        self.assertEqual(owner.native.inflight(1), 1)
        release.set()
        with self.assertRaises(asyncio.CancelledError):
            await pending
        self.assertTrue(await asyncio.wait_for(second, 1))
        self.assertEqual((connection.calls, owner.native.count, owner.native.state), (1, 0, 'Closed'))

    async def test_foreign_capability_and_stale_cleanup_cannot_retire_replacement(self):
        owner, other = TransportOwner(), TransportOwner()
        connection = Connection()
        owner.publish(connection)
        async def acquire():
            return owner.acquire()
        capability = await asyncio.create_task(acquire())
        with self.assertRaises(ValueError):
            await other.release(capability, reuse=False)
        self.assertTrue(await owner.revoke())
        replacement = Connection()
        owner.publish(replacement)
        await owner.release(capability, reuse=False)
        self.assertIs(owner.connection, replacement)
        self.assertEqual(owner.native.state, 'Open')
        owner.detach()
        self.assertTrue(await owner.revoke())
        with self.assertRaises(RemoteError) as error:
            owner.publish(Connection())
        self.assertEqual(error.exception.code, 'backend_unavailable')

    async def test_native_serial_scope_matches_fifo_and_cancelled_grant(self):
        owner, order = TransportOwner(), []
        held = await owner._serial.acquire()
        async def next_call(number):
            async with owner.guard():
                order.append(number)
        tasks = [asyncio.create_task(next_call(number)) for number in range(3)]
        await asyncio.sleep(0)
        owner._serial.release(held)
        tasks[0].cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        self.assertEqual(order, [1, 2])
        self.assertEqual(owner._serial.native.count(), 0)


if __name__ == '__main__':
    unittest.main()
