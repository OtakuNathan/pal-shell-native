"""Compare native Slot borrowing/close with the previous Pal FdLease adapter."""
import asyncio
import unittest
from pal.foundation.fd_lease import FdLease, FdCloseOutcome, FdLeaseInvariantError
from pal_shell_remote.transport_owner import TransportOwner
from pal_shell_worker.protocol import RemoteError


class PreviousTransport:
    def publish(self, connection):
        async def close(resource):
            await resource.close()
            return FdCloseOutcome.detached()
        self.lease = FdLease('slot_oracle', connection, capacity=32, closer_async=close,
                             hard_closer_async=close, close_drain_timeout=5)

    def acquire(self):
        task, loop = asyncio.current_task(), asyncio.get_running_loop()
        try:
            return self.lease.acquire(operation_id='test',
                interrupt=lambda connection, reason: loop.call_soon_threadsafe(task.cancel))
        except FdLeaseInvariantError as error:
            raise RemoteError('transport_unavailable',
                              'Transport admission changed before sending the request') from error

    async def call(self, capability, method, params):
        return await capability.call_async(lambda connection: connection.request(method, params))

    async def release(self, capability, *, reuse):
        await capability.release_async(reuse=reuse)

    async def revoke(self):
        await self.lease.force_revoke_async('transport retired')
        return self.lease.closed


class TransportOracleTests(unittest.IsolatedAsyncioTestCase):
    async def trace(self, factory, scenario):
        loop = asyncio.get_running_loop()
        count = 33 if scenario == 'capacity' else 2
        responses = [loop.create_future() for _ in range(count)]
        cancelled, release = asyncio.Event(), asyncio.Event()
        class Connection:
            closed = False
            closes = 0
            def __init__(self):
                self.active = set()
            async def request(self, method, params, **kwargs):
                index = params['index']
                self.active.add(index)
                try:
                    return await responses[index]
                except asyncio.CancelledError:
                    if scenario == 'quiesce':
                        cancelled.set()
                        await release.wait()
                    raise
                finally:
                    self.active.remove(index)
            async def close(self):
                if self.active:
                    raise AssertionError('physical close preceded active call cleanup')
                self.closes += 1
                self.closed = True
        owner, connection = factory(), Connection()
        owner.publish(connection)
        async def call(index):
            try:
                capability = owner.acquire()
                try:
                    return await owner.call(capability, 'test', {'index': index})
                finally:
                    await owner.release(capability, reuse=not connection.closed)
            except RemoteError as error:
                return ('error', error.code, error.effect, str(error))
            except asyncio.CancelledError:
                return 'cancelled'
        tasks = [asyncio.create_task(call(index)) for index in range(count)]
        await asyncio.sleep(0)
        barriers = []
        try:
            if scenario == 'ready':
                for index, response in enumerate(responses):
                    response.set_result({'index': index})
                self.assertTrue(await owner.revoke())
            elif scenario == 'cancel_one':
                tasks[0].cancel()
                await tasks[0]
                responses[1].set_result({'index': 1})
            elif scenario == 'retire':
                connection.closed = True
                responses[0].set_result({'index': 0})
            elif scenario == 'quiesce':
                closing = asyncio.create_task(owner.revoke())
                await cancelled.wait()
                barriers.append(connection.closes)
                release.set()
                self.assertTrue(await closing)
            elif scenario in {'force', 'capacity'}:
                self.assertTrue(await owner.revoke())
            else:
                for index, response in reversed(list(enumerate(responses))):
                    response.set_result({'index': index})
            results = await asyncio.gather(*tasks)
        finally:
            release.set()
            await owner.revoke()
            await asyncio.gather(*tasks, return_exceptions=True)
        self.assertFalse(connection.active)
        return results, connection.closes, connection.closed, barriers

    async def test_existing_lease_call_results_and_close_contract(self):
        for scenario in ('normal', 'ready', 'cancel_one', 'retire', 'quiesce', 'force', 'capacity'):
            with self.subTest(scenario=scenario):
                self.assertEqual(await self.trace(TransportOwner, scenario),
                                 await self.trace(PreviousTransport, scenario))
