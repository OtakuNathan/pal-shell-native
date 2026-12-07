"""Multiplexing and lifecycle against real native libuv/FF transport."""
import asyncio
import socket
import tempfile
import unittest
from pathlib import Path
from uuid import uuid4
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from pal_shell_worker.worker import Worker, WorkerConfig
from pal_shell_worker.client import Connection
from pal_shell_worker.transport import Executor
from pal_shell_worker.protocol import RemoteError


class TransportTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)/'worker.sock'
        self.key = Ed25519PrivateKey.generate()
        self.worker = await Worker(WorkerConfig('worker','client',self.key.public_key().public_bytes_raw().hex(),self.path)).start()
        self.executor = Executor()
        self.client = await self.connect()

    async def connect(self):
        return await Connection(self.path,client_id='client',private_key=self.key,worker_id='worker',executor=self.executor).connect()

    async def asyncTearDown(self):
        await self.client.close()
        await self.worker.close()
        await self.executor.close()
        self.directory.cleanup()

    async def test_slow_request_does_not_block_fast_and_responses_match(self):
        original = self.worker.handle
        started, release = asyncio.Event(), asyncio.Event()
        async def handle(method,args):
            if method=='metadata' and args.get('label') == 'slow':
                started.set(); await release.wait(); return {**await original(method,args), 'label':'slow'}
            if method=='metadata' and args.get('label') == 'fast': return {**await original(method,args), 'label':'fast'}
            return await original(method,args)
        self.worker.handle=handle
        slow=asyncio.create_task(self.client.request('metadata', {'label': 'slow'}))
        await asyncio.wait_for(started.wait(), 2)
        fast=await asyncio.wait_for(self.client.request('metadata', {'label': 'fast'}),1)
        self.assertEqual(fast['label'],'fast'); self.assertFalse(slow.done())
        release.set(); self.assertEqual((await slow)['label'],'slow')

    async def test_cancel_only_one_request_and_drop_late_response(self):
        started, release=asyncio.Event(),asyncio.Event()
        original=self.worker.handle
        async def handle(method,args):
            if method=='metadata' and args.get('label') == 'slow': started.set(); await release.wait(); return {'old':True}
            return await original(method,args)
        self.worker.handle=handle
        slow=asyncio.create_task(self.client.request('metadata', {'label': 'slow'}))
        await asyncio.wait_for(started.wait(), 2); slow.cancel()
        with self.assertRaises(asyncio.CancelledError): await slow
        release.set()
        for _ in range(3):
            self.assertEqual((await self.client.request('metadata'))['worker_id'],'worker')
        self.assertFalse(self.client.closed)

    async def test_timeout_does_not_close_shared_channel(self):
        with self.assertRaises(RemoteError) as e:
            await self.client.request('events',{'after':0,'wait_ms':100},timeout_ms=10)
        self.assertEqual(e.exception.effect,'unknown')
        self.assertEqual((await self.client.request('metadata'))['worker_id'],'worker')
        await asyncio.sleep(.12)
        self.assertEqual((await self.client.request('metadata'))['worker_id'],'worker')

    async def test_capacity_rejects_before_effect(self):
        tasks=[asyncio.create_task(self.client.request('events',{'after':0,'wait_ms':1000})) for _ in range(32)]
        await asyncio.sleep(.05)
        try:
            with self.assertRaises(RemoteError) as error:
                await self.client.request('metadata')
            self.assertEqual(error.exception.effect,'not_started')
        finally:
            for t in tasks:t.cancel()
            await asyncio.gather(*tasks,return_exceptions=True)

    async def test_disconnect_fails_pending_and_worker_survives(self):
        pending=asyncio.create_task(self.client.request('events',{'after':0,'wait_ms':300000}))
        await asyncio.sleep(.02)
        epoch=self.worker.epoch
        await self.client.close()
        with self.assertRaises(RemoteError): await pending
        self.client=await self.connect()
        self.assertEqual((await self.client.request('metadata'))['runtime_epoch'],epoch)

    async def test_connection_close_survives_cancelled_caller_and_shared_drain(self):
        from unittest.mock import patch
        entered, release = asyncio.Event(), asyncio.Event()
        original = self.client._finish_close
        calls = []
        async def blocked():
            calls.append(True)
            entered.set()
            await release.wait()
            await original()
        pending = asyncio.create_task(self.client.request('events', {'after': 0, 'wait_ms': 300000}))
        await asyncio.sleep(.02)
        with patch.object(self.client, '_finish_close', blocked):
            first = asyncio.create_task(self.client.close())
            await entered.wait()
            first.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await first
            second = asyncio.create_task(self.client.close())
            try:
                await asyncio.sleep(0)
                self.assertFalse(second.done())
                self.assertTrue(self.client.closed)
            finally:
                release.set()
                await second
        self.assertEqual(len(calls), 1)
        with self.assertRaises(RemoteError):
            await pending
        self.assertEqual(self.client.pending, {})
        self.assertIsNone(self.client.driver)

    async def test_multiple_connections_share_executor(self):
        second=await self.connect()
        try:
            values=await asyncio.gather(*(c.request('metadata') for c in (self.client,second)*8))
            self.assertEqual({v['worker_id'] for v in values},{'worker'})
            await second.close()
            self.assertEqual((await self.client.request('metadata'))['worker_id'],'worker')
        finally: await second.close()

    async def test_old_protocol_rejected_before_submit(self):
        import _pal_shell_service as native
        from pal_shell_worker.portal_service import NativeLoop
        # A typed ordinary request before Hello cannot acquire authentication.
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.setblocking(False)
        peer, driver = None, None
        replies = asyncio.Queue()
        try:
            await asyncio.get_running_loop().sock_connect(sock, str(self.path))
            peer = native.PortalPeer(sock.fileno(), '')
            driver = NativeLoop(peer, replies.put_nowait)
            _, request = native.prepare('query', {'runtime_epoch': self.worker.epoch, 'operation_id': 'never'})
            peer.submit(request)
            driver.drive()
            receipt = await asyncio.wait_for(replies.get(), 2)
            self.assertEqual(receipt[2], 'transport_lost')
            self.assertFalse(peer.connected())
            self.assertEqual(self.worker.operation_index.count(), 0)
        finally:
            if driver is not None:
                driver.close()
            sock.close()

    async def test_malformed_peer_frame_during_handshake_fails_cleanly(self):
        from pal_shell_worker.transport import Channel
        left, right = socket.socketpair()
        left.setblocking(False); right.setblocking(False)
        channel = Channel(self.executor, left)
        results = asyncio.Queue()
        channel.on_response = lambda *result: results.put_nowait(result)
        try:
            import _pal_shell_rpc as wire
            channel.request(0, wire.pack(b'hello'), 1000)
            await asyncio.get_running_loop().sock_sendall(right, b'\x00\x00\x00\x01x')
            identifier, _, error = await asyncio.wait_for(results.get(), 2)
            self.assertEqual(identifier, 0)
            self.assertIn('invalid request envelope', error)
        finally:
            await channel.close()
            right.close()

    @unittest.skipUnless(__import__('os').environ.get('PAL_TEST_IDLE_RPC') == '1', '95-second idle acceptance is opt-in')
    async def test_authenticated_connection_survives_old_idle_deadline(self):
        epoch = self.client.epoch
        await asyncio.sleep(95)
        self.assertEqual((await self.client.request('metadata'))['runtime_epoch'], epoch)
        self.assertFalse(self.client.closed)




class ExecutorLifetimeTests(unittest.IsolatedAsyncioTestCase):
    async def test_concurrent_close_joins_same_native_drain_after_cancel(self):
        import threading
        from unittest.mock import patch
        import _pal_shell_rpc as wire
        executor = Executor()
        original = wire.loop_close
        entered, release = threading.Event(), threading.Event()
        calls = []
        def blocked(native):
            calls.append(native)
            entered.set()
            if not release.wait(5):
                raise RuntimeError('test release did not arrive')
            return original(native)
        first = second = None
        try:
            with patch.object(wire, 'loop_close', blocked):
                first = asyncio.create_task(executor.close())
                self.assertTrue(await asyncio.to_thread(entered.wait, 2))
                second = asyncio.create_task(executor.close())
                await asyncio.sleep(0)
                self.assertFalse(second.done())
                first.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await first
                self.assertFalse(second.done())
                release.set()
                await asyncio.wait_for(second, 2)
                self.assertEqual(len(calls), 1)
        finally:
            release.set()
            await executor.close()
            if second:
                await asyncio.gather(second, return_exceptions=True)

    async def test_cancelled_channel_close_keeps_fd_until_native_drain(self):
        import threading
        from pal_shell_worker.transport import Channel
        entered, release = threading.Event(), threading.Event()
        class BlockedChannel(Channel):
            def _event(self, kind, data, error):
                if kind == 'frame':
                    entered.set()
                    release.wait(5)
                super()._event(kind, data, error)
        executor = Executor()
        left, right = socket.socketpair()
        left.setblocking(False); right.setblocking(False)
        channel = BlockedChannel(executor, left)
        second = None
        try:
            frame = (1).to_bytes(8, 'big') + b'x'
            await asyncio.get_running_loop().sock_sendall(right, len(frame).to_bytes(4, 'big') + frame)
            self.assertTrue(await asyncio.to_thread(entered.wait, 2))
            first = asyncio.create_task(channel.close())
            await asyncio.sleep(0)
            first.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await first
            second = asyncio.create_task(channel.close())
            await asyncio.sleep(0)
            self.assertFalse(second.done())
            self.assertGreaterEqual(left.fileno(), 0)
            release.set()
            await asyncio.wait_for(second, 2)
            self.assertEqual(left.fileno(), -1)
            self.assertIsNone(channel.native)
        finally:
            release.set()
            await channel.close()
            await executor.close()
            right.close()
            if second:
                await asyncio.gather(second, return_exceptions=True)

    async def test_releasing_loop_capsule_drains_admitted_channel_open(self):
        import gc
        import _pal_shell_rpc as wire
        loop = asyncio.get_running_loop()
        native = wire.loop_new()
        left, right = socket.socketpair()
        left.setblocking(False); right.setblocking(False)
        closed = loop.create_future()
        def event(kind, data, error):
            if kind == 'closed':
                loop.call_soon_threadsafe(closed.set_result, None)
        handle = wire.channel_open(native, left.fileno(), event)
        try:
            del native
            gc.collect()
            await asyncio.wait_for(closed, 2)
        finally:
            handle = None
            left.close(); right.close()

    async def test_native_callback_cannot_join_its_own_executor(self):
        import _pal_shell_rpc as wire
        loop = asyncio.get_running_loop()
        executor = Executor()
        left, right = socket.socketpair()
        left.setblocking(False); right.setblocking(False)
        rejected, closed = loop.create_future(), loop.create_future()
        def event(kind, data, error):
            if kind == 'frame':
                try:
                    wire.loop_close(executor.native)
                except RuntimeError as exc:
                    loop.call_soon_threadsafe(rejected.set_result, str(exc))
            elif kind == 'closed':
                loop.call_soon_threadsafe(closed.set_result, None)
        handle = None
        try:
            handle = wire.channel_open(executor.native, left.fileno(), event)
            frame = (1).to_bytes(8, 'big') + b'x'
            await loop.sock_sendall(right, len(frame).to_bytes(4, 'big') + frame)
            message = await asyncio.wait_for(rejected, 2)
            self.assertIn('callback thread', message)
            wire.channel_close(handle)
            await asyncio.wait_for(closed, 2)
        finally:
            await executor.close()
            handle = None
            left.close(); right.close()


if __name__ == '__main__':
    unittest.main()
