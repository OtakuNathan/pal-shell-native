"""Real FF/libuv output cache with owning RPC fixtures, no Python filesystem work."""
import asyncio
from pathlib import Path
from types import SimpleNamespace
import tempfile
import threading
import unittest
from unittest.mock import patch

from pal.core.runtime import PalCore
from pal_shell_native.output_cache import OutputCache
from pal_shell_contracts import RemoteFailure


class CacheTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.cache = OutputCache(self.directory.name)
        self.ticket = SimpleNamespace(target=1, epoch='epoch', output_id='output')

    async def asyncTearDown(self):
        await self.cache.close()
        self.directory.cleanup()

    @staticmethod
    def event(out, err=b''):
        return dict(snapshot='snapshot', stdout_total=len(out), stderr_total=len(err))

    @staticmethod
    def rpc(out, err=b''):
        async def read(params):
            data = (out, err)[params['stream'] == 'stderr']
            start = params['offset']
            return dict(data=data[start:start + params['length']], offset=start, total=len(data))
        return read

    async def test_actual_create_write_read_and_unlink_do_not_use_python_filesystem_or_lock(self):
        out, err = b'owned\x00\xff' * 70000, '中文'.encode()
        with patch('builtins.open', side_effect=AssertionError('Python output file I/O')), patch.object(
            Path, 'open', side_effect=AssertionError('Python output file I/O')), patch(
            'asyncio.to_thread', side_effect=AssertionError('Python thread')), patch(
            'asyncio.Lock', side_effect=AssertionError('application lock')):
            loaded = await asyncio.wait_for(self.cache.materialize(self.ticket, self.event(out, err),
                self.rpc(out, err), load_output=True), 3)
            self.assertEqual(loaded['stdout_bytes'], out)
            self.assertEqual(loaded['stderr_bytes'], err)
            await self.cache.forget(self.ticket)
            self.assertEqual(self.cache.retained, 0)
        self.assertFalse(tuple(Path(self.directory.name).iterdir()))

    async def test_same_output_serializes_and_other_outputs_continue_while_rpc_is_parked(self):
        entered, gate, second_entered = asyncio.Event(), asyncio.Event(), asyncio.Event()
        async def parked(params):
            entered.set()
            await gate.wait()
            return dict(data=b'first', total=5)
        async def second(params):
            second_entered.set()
            return dict(data=b'first', total=5)
        first = asyncio.create_task(self.cache.materialize(self.ticket, self.event(b'first'), parked, load_output=True))
        queued = None
        try:
            await asyncio.wait_for(entered.wait(), 2)
            queued = asyncio.create_task(self.cache.materialize(self.ticket, self.event(b'first'), second, load_output=True))
            other = SimpleNamespace(target=1, epoch='epoch', output_id='other')
            result = await asyncio.wait_for(self.cache.materialize(other, self.event(b'other'), self.rpc(b'other'), load_output=True), 2)
            self.assertEqual(result['stdout_bytes'], b'other')
            self.assertFalse(second_entered.is_set())
            self.assertFalse(first.done())
        finally:
            gate.set()
            await first
            if queued is not None:
                loaded = await queued
                self.assertEqual(loaded['stdout_bytes'], b'first')
                self.assertFalse(second_entered.is_set())  # Native saved-prefix cache avoids a second RPC.

    async def test_cancelling_rpc_joins_native_owner_and_reuses_validated_prefix(self):
        data = b'x' * 500000
        entered = asyncio.Event()
        offsets = []
        async def blocked(params):
            offsets.append(params['offset'])
            if params['offset']:
                entered.set()
                await asyncio.Event().wait()
            return await self.rpc(data)(params)
        task = asyncio.create_task(self.cache.materialize(self.ticket, self.event(data), blocked, load_output=True))
        await asyncio.wait_for(entered.wait(), 2)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        self.assertEqual(self.cache.native.io_pending(), 0)
        self.assertFalse(self.cache.io_events)
        async def resumed(params):
            offsets.append(params['offset'])
            return await self.rpc(data)(params)
        loaded = await asyncio.wait_for(self.cache.materialize(self.ticket, self.event(data), resumed, load_output=True), 2)
        self.assertEqual(loaded['stdout_bytes'], data)
        self.assertEqual(offsets, [0, 262144, 262144])

    async def test_full_identity_and_prefix_length_are_native_authority(self):
        tickets = [self.ticket, SimpleNamespace(target=2, epoch='epoch', output_id='output'),
            SimpleNamespace(target=1, epoch='new', output_id='output')]
        paths = []
        for ticket, body in zip(tickets, (b'first', b'next', b'last')):
            loaded = await self.cache.materialize(ticket, self.event(body), self.rpc(body), load_output=True)
            paths.append(loaded['stdout_path'])
        self.assertEqual(self.cache.retained, 3)
        await self.cache.forget(self.ticket)
        self.assertEqual(self.cache.retained, 2)
        self.assertFalse(Path(paths[0]).exists())
        self.assertEqual(Path(paths[1]).read_bytes(), b'next')
        self.assertEqual(Path(paths[2]).read_bytes(), b'last')
        smaller = await self.cache.materialize(tickets[1], self.event(b'n'), self.rpc(b'wrong'), load_output=True)
        self.assertEqual(smaller['stdout_bytes'], b'n')

    async def test_malformed_chunk_is_not_saved_and_capacity_refusal_does_not_fetch(self):
        async def invalid(params):
            return dict(data=b'oversized', offset=0, total=3)
        with self.assertRaises(RemoteFailure) as error:
            await self.cache.materialize(self.ticket, self.event(b'abc'), invalid, load_output=True)
        self.assertEqual(error.exception.code, 'invalid_output')
        loaded = await self.cache.materialize(self.ticket, self.event(b'abc'), self.rpc(b'abc'), load_output=True)
        self.assertEqual(loaded['stdout_bytes'], b'abc')
        fetched = False
        async def forbidden(params):
            nonlocal fetched
            fetched = True
            raise AssertionError('capacity refusal must precede RPC')
        with self.assertRaises(RemoteFailure) as error:
            await self.cache.materialize(self.ticket, {'snapshot':'s', 'stdout_total': 8*1024*1024+1}, forbidden, load_output=False)
        self.assertEqual(error.exception.code, 'output_capacity')
        self.assertFalse(fetched)

    async def test_cleanup_waits_for_accepted_reader_and_close_physically_retires_files(self):
        entered, gate, released = asyncio.Event(), asyncio.Event(), asyncio.Event()
        async def blocked(params):
            entered.set()
            await gate.wait()
            return dict(data=b'abc', total=3)
        read = asyncio.create_task(self.cache.materialize(self.ticket, self.event(b'abc'), blocked, load_output=False))
        await asyncio.wait_for(entered.wait(), 2)
        async def backend_release():
            released.set()
        cleanup = asyncio.create_task(self.cache.release(self.ticket, backend_release))
        duplicate = asyncio.create_task(self.cache.release(self.ticket, backend_release))
        await asyncio.sleep(0)
        self.assertFalse(cleanup.done())
        self.assertFalse(released.is_set())
        self.assertEqual(self.cache.retained, 1)
        gate.set()
        await asyncio.gather(read, cleanup, duplicate)
        self.assertTrue(released.is_set())
        self.assertEqual(self.cache.retained, 0)
        self.assertFalse(tuple(Path(self.directory.name).iterdir()))
        await self.cache.materialize(self.ticket, self.event(b'keep'), self.rpc(b'keep'), load_output=False)
        with self.assertRaises(RuntimeError):
            self.cache.close_idle()
        await self.cache.close()
        self.assertFalse(tuple(Path(self.directory.name).iterdir()))

    async def test_cancelled_close_still_joins_native_cleanup_before_returning(self):
        await self.cache.materialize(self.ticket, self.event(b'keep'), self.rpc(b'keep'), load_output=False)
        closer = asyncio.create_task(self.cache.close())
        await asyncio.sleep(0)
        closer.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await asyncio.wait_for(closer, 3)
        self.assertTrue(self.cache.closed)
        self.assertEqual(self.cache.native.io_pending(), 0)
        self.assertFalse(self.cache.io_events)
        self.assertFalse(tuple(Path(self.directory.name).iterdir()))

    async def test_only_closed_native_facade_may_be_released_by_another_thread(self):
        replies = []
        thread = threading.Thread(target=lambda: replies.extend((self.cache.native.cache_count(),
            self.cache.native.cache_begin(1, 'epoch', 'foreign', 0, 0, False)[0])))
        thread.start()
        thread.join(2)
        self.assertFalse(thread.is_alive())
        self.assertEqual(replies, [-10, 10])
        await self.cache.close()
        self.assertEqual(self.cache.native.cache_begin(1, 'epoch', 'late', 0, 0, False)[0], 9)
        self.assertEqual(self.cache.native.start('late', 'late', False, 1, 'cache-read')[0], 9)
        owned = [self.cache.native]
        del self.cache.native
        thread = threading.Thread(target=lambda: owned.clear())
        thread.start()
        thread.join(2)
        self.assertFalse(thread.is_alive())
        self.assertFalse(owned)

    async def test_native_close_stops_direct_resource_admission(self):
        from pal_shell_native.host_owners import load_host
        native = load_host().OutputCache(self.directory.name)
        self.assertEqual(native.close(), 0)
        self.assertEqual(native.cache_begin(1, 'epoch', 'closed', 0, 0, False)[0], 9)
        self.assertEqual(native.shutdown(), 0)

    async def test_native_use_receipt_holds_paths_until_consumer_returns(self):
        entered, gate, released = asyncio.Event(), asyncio.Event(), asyncio.Event()
        paths = []
        async def consume(value):
            paths.append(value['stdout_path'])
            entered.set()
            await gate.wait()
            self.assertEqual(Path(paths[0]).read_bytes(), b'scoped')
            return 'consumed'
        read = asyncio.create_task(self.cache.materialize(self.ticket, self.event(b'scoped'), self.rpc(b'scoped'),
            load_output=False, consumer=consume))
        await asyncio.wait_for(entered.wait(), 2)
        self.assertEqual(self.cache.native.io_pending(), 1)
        self.assertTrue(self.cache.has_work)
        self.assertEqual(self.cache.native.cache_forget(1, 'epoch', 'output', False)[0], 7)
        async def backend_release():
            released.set()
        cleanup = asyncio.create_task(self.cache.release(self.ticket, backend_release))
        await asyncio.sleep(0)
        self.assertFalse(released.is_set())
        self.assertTrue(Path(paths[0]).exists())
        gate.set()
        self.assertEqual(await read, 'consumed')
        await cleanup
        self.assertTrue(released.is_set())
        self.assertFalse(Path(paths[0]).exists())

    async def test_local_prefix_inline_and_range_reads_use_native_io_without_deleting_source(self):
        source = Path(self.directory.name) / 'engine.stdout'
        source.write_bytes(b'prefix-suffix')
        event = dict(runtime_epoch='local-epoch', output_id=3, stdout_path=str(source), stdout_total=6, stderr_total=0)
        with patch.object(Path, 'open', side_effect=AssertionError('Python file read')), patch(
                'asyncio.to_thread', side_effect=AssertionError('Python thread')):
            loaded = await self.cache.materialize_local(event, load_output=True)
            self.assertEqual(loaded['stdout_bytes'], b'prefix')
            self.assertEqual(await self.cache.read_range(str(source), 7, 6), b'suffix')
            inline = await self.cache.materialize_local({**event, 'stdout_bytes': b'owned-inline'}, load_output=True)
            self.assertEqual(inline['stdout_bytes'], b'owned-')
            self.assertEqual(inline['stdout_path'], '')
        self.assertEqual(self.cache.retained, 0)
        self.assertTrue(source.exists())
        await self.cache.close()
        self.assertEqual(source.read_bytes(), b'prefix-suffix')

    async def test_worker_zero_and_local_sources_do_not_share_a_resource_key(self):
        worker = SimpleNamespace(target=0, epoch='same', output_id='3')
        source = Path(self.directory.name) / 'local.stdout'
        source.write_bytes(b'local')
        entered, gate = asyncio.Event(), asyncio.Event()
        async def consume(value):
            entered.set()
            await gate.wait()
            return value['stdout_bytes']
        local = asyncio.create_task(self.cache.materialize_local(dict(runtime_epoch='same', output_id=3,
            stdout_path=str(source), stdout_total=5, stderr_total=0), load_output=True, consumer=consume))
        try:
            await asyncio.wait_for(entered.wait(), 2)
            loaded = await asyncio.wait_for(self.cache.materialize(worker, self.event(b'worker'), self.rpc(b'worker'), load_output=True), 2)
            self.assertEqual(loaded['stdout_bytes'], b'worker')
            await self.cache.forget(worker)
            self.assertTrue(source.exists())
            self.assertFalse(local.done())
        finally:
            gate.set()
            self.assertEqual(await local, b'local')

    async def test_router_uses_worker_zero_ticket_instead_of_host_paths(self):
        from pal_shell_native.runtime import NativeShellOwner
        owner = NativeShellOwner()
        try:
            shell = owner.shell
            ticket = shell.routes.ticket(0, 'worker-epoch', 'worker-op', 'turn', 0, 'out', 0)
            shell.operations['worker-op'] = ticket
            methods = []
            async def rpc(received, method, params):
                self.assertEqual(received.target, 0)
                methods.append(method)
                if method == 'output':
                    return {'data': b'worker' if params['stream'] == 'stdout' else b'', 'total': 6}
                return {'released': True}
            shell._rpc = rpc
            raw = dict(target=0, runtime_epoch='worker-epoch', operation_id='worker-op', output_id='0:worker-epoch:out',
                session_id=0, status='exited', snapshot='snapshot', stdout_path='/worker-only/unreadable', stdout_total=6, stderr_total=0)
            loaded = await shell.materialize(raw)
            self.assertEqual(loaded['stdout_bytes'], b'worker')
            await shell.release_output(raw)
            self.assertEqual(methods, ['output', 'release'])
            self.assertEqual(shell.output_cache.retained, 0)
            self.assertNotIn('worker-op', shell.operations)
        finally:
            await owner.close()
