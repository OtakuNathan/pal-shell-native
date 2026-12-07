"""Native retained reply ownership, stale handshake cleanup and GC at the RPC ABI."""
import asyncio
import gc
from pathlib import Path
import runpy
import sys
import unittest
import weakref
import _pal_shell_rpc as wire
from pal_shell_worker.protocol import RemoteError, encode

Connection = runpy.run_path(str(Path(__file__).parent / 'oracles/client_requests.py'),
                           run_name='pal_shell_worker._client_requests_oracle')['Connection']
Oracle = runpy.run_path(str(Path(__file__).parent / 'oracles/client.py'),
                       run_name='pal_shell_worker._client_oracle')['Connection']


class ClientRequestTests(unittest.IsolatedAsyncioTestCase):
    def begin(self, owner, legacy=False):
        return owner.begin(asyncio.get_running_loop(), legacy)

    async def test_legacy_generation_and_detached_pending_view(self):
        owner = wire.ClientRequests()
        identifier, generation, reply = self.begin(owner, True)
        self.assertEqual((identifier, generation), (0, 1))
        with self.assertRaisesRegex(RuntimeError, 'legacy handshake'):
            self.begin(owner, True)
        self.assertTrue(owner.settle(identifier, 'first'))
        self.assertFalse(owner.settle(identifier, 'duplicate'))
        self.assertEqual(await reply, 'first')
        self.assertTrue(owner.finish(identifier, generation))
        second, replacement, reply = self.begin(owner, True)
        self.assertEqual((second, replacement), (0, 2))
        self.assertFalse(owner.finish(identifier, generation))
        self.assertTrue(reply.pending)
        view = owner.pending()
        self.assertIs(view.pop(0), reply)
        self.assertEqual(owner.count(), 1)
        self.assertTrue(owner.finish(second, replacement))
        self.assertEqual(reply.read()[0], 2)
        identifier, generation, reply = self.begin(owner)
        self.assertEqual(identifier, 3)
        owner.finish(identifier, generation)

    async def test_bound_counts_completed_until_scope_finishes(self):
        owner = wire.ClientRequests()
        requests = [self.begin(owner) for _ in range(32)]
        self.assertEqual(owner.count(), 32)
        owner.settle(requests[0][0], 'done')
        with self.assertRaisesRegex(RuntimeError, 'limit'):
            self.begin(owner)
        first = requests.pop(0)
        owner.finish(*first[:2])
        requests.append(self.begin(owner))
        self.assertEqual(requests[-1][0], 33)
        for identifier, generation, _ in requests:
            owner.finish(identifier, generation)
        self.assertEqual(owner.count(), 0)

    async def test_cancelled_and_unexpected_classification(self):
        owner = wire.ClientRequests()
        identifier, generation, reply = self.begin(owner)
        self.assertEqual(owner.classify(identifier), 0)
        reply.retire()
        self.assertEqual(owner.classify(identifier), 1)
        self.assertFalse(owner.settle(identifier, 'late'))
        self.assertTrue(owner.finish(identifier, generation))
        self.assertEqual(owner.classify(identifier), 2)
        self.assertEqual(owner.classify(identifier + 1), 3)

    async def test_disconnect_settles_once_and_never_overwrites_results(self):
        owner = wire.ClientRequests()
        requests = [self.begin(owner) for _ in range(4)]
        owner.settle(requests[0][0], 'confirmed')
        requests[1][2].retire()
        failure = RuntimeError('lost')
        owner.fail_all(failure)
        owner.fail_all(RuntimeError('duplicate close'))
        self.assertTrue(owner.closed)
        self.assertEqual(requests[0][2].read(), (1, 'confirmed'))
        self.assertEqual(requests[1][2].read()[0], 2)
        for identifier, generation, reply in requests[2:]:
            self.assertEqual(reply.read()[0], 3)
            self.assertIs(reply.read()[1], failure)
        with self.assertRaisesRegex(RuntimeError, 'closed'):
            self.begin(owner)
        for identifier, generation, _ in requests:
            owner.finish(identifier, generation)
        self.assertEqual(owner.count(), 0)

    async def test_reply_owner_cycle_is_visible_to_gc(self):
        owner = wire.ClientRequests()
        _, _, reply = self.begin(owner)
        owner.settle(1, owner)
        reference = weakref.ref(reply)
        del owner, reply
        gc.collect()
        self.assertIsNone(reference())

    async def test_heap_type_references_are_released(self):
        cls = wire.ClientRequests
        gc.collect()
        before = sys.getrefcount(cls)
        for _ in range(100):
            owner = cls()
            del owner
        gc.collect()
        self.assertEqual(sys.getrefcount(cls), before)

    async def test_cross_thread_cannot_settle_retire_or_remove_waiters(self):
        owner = wire.ClientRequests()
        identifier, generation, reply = self.begin(owner)
        for method, args in ((owner.retire, ()), (owner.settle, (identifier, 'foreign')),
                             (owner.finish, (identifier, generation)), (owner.fail_all, (RuntimeError('foreign'),))):
            with self.assertRaisesRegex(RuntimeError, 'owner thread'):
                await asyncio.to_thread(method, *args)
        self.assertFalse(owner.closed)
        self.assertTrue(reply.pending)
        self.assertEqual(owner.count(), 1)
        owner.finish(identifier, generation)

    async def test_rejected_identity_never_wraps_or_calls_loop(self):
        owner = wire.ClientRequests(initial_sequence=2**64 - 1)
        with self.assertRaisesRegex(RuntimeError, 'exhausted'):
            owner.begin(None)
        self.assertEqual(owner.sequence, 2**64 - 1)
        with self.assertRaisesRegex(ValueError, '32'):
            wire.ClientRequests(capacity=33)
        with self.assertRaisesRegex(RuntimeError, 'limit'):
            wire.ClientRequests(capacity=0).begin(None)


class ClientDeliveryTests(unittest.IsolatedAsyncioTestCase):
    def connection(self):
        return Connection('/unused', client_id='client', private_key=None, worker_id='worker', executor=object())

    def begin(self, client):
        return client._requests.begin(asyncio.get_running_loop())

    def reply(self, identifier, value):
        frame = wire.respond(wire.pack(b'request'), encode(value))
        return identifier.to_bytes(8, 'big') + frame

    async def test_unsolicited_id_fails_waiters_before_channel_close(self):
        client = self.connection()
        identifier, generation, reply = self.begin(client)
        client._frame(self.reply(identifier + 1, {'ok': True}))
        self.assertTrue(client.closed)
        self.assertEqual(reply.read()[1].code, 'invalid_response')
        self.assertIn('Unexpected', str(reply.read()[1]))
        client._requests.finish(identifier, generation)
        await client.close()

    async def test_duplicate_fails_other_waiters_without_overwriting_confirmation(self):
        client = self.connection()
        first = self.begin(client)
        second = self.begin(client)
        frame = self.reply(first[0], {'ok': True})
        client._frame(frame)
        client._frame(frame)
        self.assertEqual(first[2].read()[1], {'ok': True})
        self.assertEqual(second[2].read()[1].code, 'invalid_response')
        self.assertIn('Duplicate', str(second[2].read()[1]))
        for identifier, generation, _ in (first, second):
            client._requests.finish(identifier, generation)
        await client.close()

    async def test_expired_frame_and_repeated_native_callback_cannot_reassign_result(self):
        client = self.connection()
        first = self.begin(client)
        client._requests.finish(*first[:2])
        second = self.begin(client)
        client._frame(self.reply(first[0], {'old': True}))
        self.assertFalse(client.closed)
        self.assertTrue(second[2].pending)
        payload = wire.respond(wire.pack(b'request'), encode({'confirmed': True}))
        client._response(second[0], payload, '')
        client._response(second[0], b'invalid', 'late duplicate failure')
        self.assertEqual(second[2].read()[1], {'confirmed': True})
        client._requests.finish(*second[:2])
        await client.close()

    async def test_malformed_raw_frame_fails_all_with_original_error(self):
        client = self.connection()
        identifier, generation, reply = self.begin(client)
        client._frame(b'invalid')
        self.assertTrue(client.closed)
        self.assertIsInstance(reply.read()[1], RemoteError)
        self.assertEqual(reply.read()[1].code, 'invalid_frame')
        client._requests.finish(identifier, generation)
        await client.close()


class ClientOracleTests(unittest.IsolatedAsyncioTestCase):
    async def trace(self, cls, scenario):
        client = cls('/unused', client_id='client', private_key=None, worker_id='worker', executor=object())
        queue, sent, cancelled = asyncio.Queue(), [], []
        class Channel:
            closed = False
            def request(self, identifier, payload, timeout):
                sent.append(identifier)
            def cancel(self, identifier):
                cancelled.append(identifier)
            async def receive(self):
                frame = await queue.get()
                if frame is None:
                    raise RemoteError('transport_lost', 'disconnected', effect='unknown')
                return frame
            async def close(self):
                self.closed = True
                if cls is Oracle:
                    queue.put_nowait(None)
                else:
                    client._lost('disconnected')
        client.channel = Channel()
        if cls is Oracle:
            client.reader = asyncio.create_task(client._receive())
        tasks, snapshots = [], []
        async def tick():
            for _ in range(8):
                await asyncio.sleep(0)
            results = []
            for task in tasks:
                if not task.done():
                    results.append('pending')
                elif task.cancelled():
                    results.append('cancelled')
                elif error := task.exception():
                    results.append((error.code, str(error), error.effect))
                else:
                    results.append(task.result())
            snapshots.append((tuple(results), client.closed, client.sequence,
                              tuple(client.pending), tuple(sent), tuple(cancelled)))
        def response(identifier, *, raw=False):
            frame = wire.respond(wire.pack(b'request'), encode({'ok': True, 'result': {'id': identifier}}))
            if not raw:
                client._response(identifier, frame, '')
            elif cls is Oracle:
                queue.put_nowait((identifier, frame))
            else:
                client._frame(identifier.to_bytes(8, 'big') + frame)
        try:
            count = 33 if scenario == 'capacity' else 4
            tasks.extend(asyncio.create_task(client.request('test')) for _ in range(count))
            await tick()
            if scenario == 'cancel':
                tasks[1].cancel()
                await tick()
                response(2, raw=True)
            elif scenario == 'unexpected':
                response(100, raw=True)
            elif scenario == 'duplicate':
                response(1, raw=True)
                response(1, raw=True)
            elif scenario == 'timeout':
                client._response(2, b'', 'RPC request timed out')
            elif scenario == 'disconnect':
                await client.channel.close()
            await tick()
            for identifier in reversed(sent):
                response(identifier)
            await tick()
        finally:
            await client.close()
            await asyncio.gather(*tasks, return_exceptions=True)
        return snapshots

    async def test_previous_client_behavior_on_wire_results_and_cleanup(self):
        for scenario in ('normal', 'cancel', 'timeout', 'capacity', 'duplicate', 'unexpected', 'disconnect'):
            with self.subTest(scenario=scenario):
                self.assertEqual(await self.trace(Connection, scenario), await self.trace(Oracle, scenario))


if __name__ == '__main__':
    unittest.main()
