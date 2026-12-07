"""Matched plugin/kernel acceptance through the production native endpoints."""
import asyncio
from pathlib import Path
import tempfile
import unittest
from uuid import uuid4
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from pal_shell_worker.client import Connection
from pal_shell_worker.worker import Worker, WorkerConfig
from pal_shell_worker.protocol import RemoteError


class PortalServiceTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        self.key = Ed25519PrivateKey.generate()
        self.worker = Worker(WorkerConfig('native-worker', 'client', self.key.public_key().public_bytes_raw().hex(),
            self.root / 'worker.sock', output_limit=4096, retained_limit=8192))
        self.clients = []
        await self.worker.start()

    async def asyncTearDown(self):
        await asyncio.gather(*(client.close() for client in self.clients))
        await self.worker.close()
        self.directory.cleanup()

    async def connect(self):
        client = Connection(self.worker.config.socket_path, client_id='client', private_key=self.key, worker_id='native-worker')
        self.clients.append(client)
        return await client.connect()

    async def test_real_execution_uses_cpp_and_survives_connection_replacement(self):
        original = self.worker.handle
        async def cold_only(method, args):
            if method in {'submit', 'session', 'query', 'output', 'observe', 'events', 'release'}:
                raise AssertionError('ordinary execution entered the Python worker')
            return await original(method, args)
        self.worker.handle = cold_only
        first = await self.connect()
        self.assertEqual((await first.request('metadata'))['protocol_version'], 4)
        marker = self.root / 'once'
        args = {'operation_id': uuid4().hex, 'cmd': f"echo x >> '{marker}'; printf 'a\\000b\\377'; exit 7", 'wait_ms': 1000}
        receipt = await first.request('submit', args)
        self.assertEqual(receipt['result']['returncode'], 7)
        self.assertIsNone(self.worker._helper_runtime)
        self.assertNotIn(args['operation_id'], self.worker.operations)
        self.assertEqual(self.worker.operation_index.count(), 1)
        await first.close()
        replacement = await self.connect()
        self.assertEqual(await replacement.request('submit', args), receipt)
        self.assertEqual(await replacement.request('query', {'operation_id': args['operation_id']}), receipt)
        self.assertEqual(marker.read_text(), 'x\n')
        snapshot = receipt['result']
        output = await replacement.request('output', {'snapshot': snapshot['snapshot'], 'stream': 'stdout'})
        self.assertEqual(output['data'], b'a\0b\xff')
        await replacement.request('release', {'output_id': snapshot['output_id']})
        with self.assertRaises(RemoteError) as retired:
            await replacement.request('output', {'snapshot': snapshot['snapshot']})
        self.assertEqual(retired.exception.code, 'output_released')

    async def test_ordinary_and_cold_domains_share_identity_and_output_budget(self):
        client = await self.connect()
        first_id = uuid4().hex
        first = await client.request('submit', {'operation_id': first_id, 'cmd': 'printf retained', 'wait_ms': 1000})
        with self.assertRaises(RemoteError) as collision:
            self.worker._record(first_id, 'cold-test', {})
        self.assertEqual(collision.exception.code, 'operation_conflict')
        cold_id = uuid4().hex
        self.worker._record(cold_id, 'cold-test', {})
        self.worker.reservations.add(cold_id)
        self.assertEqual(self.worker.reserved_output_bytes, 8192)
        self.assertFalse(self.worker.reservations.available())
        with self.assertRaises(RemoteError) as reverse:
            await client.request('submit', {'operation_id': cold_id, 'cmd': 'false'})
        self.assertEqual(reverse.exception.code, 'operation_conflict')
        refused_id = uuid4().hex
        refused = await client.request('submit', {'operation_id': refused_id, 'cmd': 'printf forbidden'})
        self.assertEqual(refused['error']['code'], 'output_capacity')
        self.worker.reservations.discard(cold_id)
        self.assertEqual(await client.request('submit', {'operation_id': refused_id, 'cmd': 'printf forbidden'}), refused)
        self.assertEqual(self.worker.reserved_output_bytes, 4096)
        await client.request('release', {'output_id': first['result']['output_id']})
        self.assertEqual(self.worker.reserved_output_bytes, 0)

    async def test_cancelled_event_wait_preserves_native_session_and_close_joins(self):
        client = await self.connect()
        initial = await client.request('submit', {'operation_id': uuid4().hex, 'cmd': 'sleep 0.05; printf finished', 'wait_ms': 0})
        waiter = asyncio.create_task(client.request('events', {'after': 0, 'wait_ms': 30000}))
        await asyncio.sleep(0)
        waiter.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await waiter
        replacement = await self.connect()
        receipt = await replacement.request('session', {'operation_id': uuid4().hex, 'session_id': initial['result']['session_id'],
                                                       'action': 'read', 'wait_ms': 1000})
        self.assertEqual(receipt['result']['status'], 'exited')
        output = await replacement.request('output', {'snapshot': receipt['result']['snapshot']})
        self.assertEqual(output['data'], b'finished')

    async def test_complete_request_fingerprint_includes_timing_and_stdin_presence(self):
        client = await self.connect()
        request = {'operation_id': uuid4().hex, 'cmd': 'true', 'wait_ms': 1000}
        original = await client.request('submit', request)
        for changed in ({'wait_ms': 0}, {'timeout_ms': 1000}, {'stdin': ''}, {'tty': True}):
            with self.subTest(changed=changed), self.assertRaises(RemoteError) as conflict:
                await client.request('submit', {**request, **changed})
            self.assertEqual(conflict.exception.code, 'operation_conflict')
        self.assertEqual(await client.request('query', {'operation_id': request['operation_id']}), original)

    async def test_protected_grant_uses_portal_and_consumes_once_without_client_authentication(self):
        import time
        from pal_shell_worker.grant import consume_grant
        from pal_shell_worker.privilege import approval_payload
        from pal_shell_worker.protocol import canonical
        operation, _ = self.worker._record(uuid4().hex, 'privileged', {'action': 'sudo', 'target': 1, 'cmd': 'true'})
        operation.nonce, operation.expires_at = 'n' * 32, time.time() + 60
        operation.auth_available = True
        grant = approval_payload(self.worker, operation)
        signature = self.key.sign(canonical(grant)).hex()
        async def consume(signed):
            return await asyncio.to_thread(consume_grant, self.worker.config.socket_path, grant, signed, management=True)
        rejected = await consume('00' * 64)
        self.assertFalse(rejected['ok'])
        self.assertFalse(operation.auth_consumed)
        self.assertEqual(await consume(signature), {'ok': True, 'result': {'authorized': True}})
        self.assertTrue(operation.auth_consumed)
        replay = await consume(signature)
        self.assertFalse(replay['ok'])
        self.assertEqual(replay['error']['code'], 'approval_invalid')
        # This path never acquires ordinary execution authority.
        self.assertIsNone(self.worker._helper_runtime)
        self.assertEqual(self.worker.output_count, 0)
