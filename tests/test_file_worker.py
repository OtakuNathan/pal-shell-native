"""Standalone worker file behavior; no Pal installation is required."""
import asyncio
import base64
import hashlib
import json
import os
from pathlib import Path
import tempfile
import threading
import unittest
from uuid import uuid4

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from pal_shell_worker.worker import Worker, WorkerConfig
from pal_shell_worker.protocol import RemoteError
from pal_shell_worker.files import CHUNK


class FileWorkerTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        key = Ed25519PrivateKey.generate()
        shell = str(Path(os.environ['SystemRoot']) / 'System32/WindowsPowerShell/v1.0/powershell.exe') if os.name == 'nt' else '/bin/bash'
        self.worker = Worker(WorkerConfig('worker', 'client', key.public_key().public_bytes_raw().hex(),
            self.root / 'worker.sock', shell=shell))
        self.revision = 0
        self.live = {}

    async def asyncTearDown(self):
        await self.worker.close()
        self.directory.cleanup()

    async def upload(self, value):
        data = json.dumps(value, ensure_ascii=False).encode()
        ref = {'blob': uuid4().hex, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
        await self.worker.handle('file_upload_begin', ref)
        for offset in range(0, len(data), CHUNK):
            args = {'blob': ref['blob'], 'offset': offset,
                    'data': base64.b64encode(data[offset:offset + CHUNK]).decode()}
            await self.worker.handle('file_upload_chunk', args)
            if offset == 0 and len(data) > CHUNK:
                await self.worker.handle('file_upload_chunk', args)  # duplicate chunk
        return ref

    async def sync(self, pending=(), closed=False):
        ref = await self.upload({'scope': 'test', 'revision': self.revision,
            'live': self.live, 'pending': list(pending), 'closed': closed})
        try:
            return await self.worker.handle('file_sync', {'payload': ref})
        finally:
            await self.worker.handle('file_blob_release', {'blob': ref['blob']})

    async def query(self, oid):
        response = await self.worker.handle('query', {'operation_id': oid, 'wait_ms': 5000})
        self.assertEqual(response['state'], 'complete', response)
        ref = response['result']
        data = bytearray()
        while len(data) < ref['size']:
            chunk = await self.worker.handle('file_blob_read', {'blob': ref['blob'], 'offset': len(data)})
            data.extend(base64.b64decode(chunk['data']))
        self.assertEqual(hashlib.sha256(data).hexdigest(), ref['sha256'])
        return json.loads(data)

    async def execute(self, action, args, oid=None):
        oid = oid or uuid4().hex
        ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': action, 'args': args})
        request = {'operation_id': oid, 'payload': ref}
        await self.worker.handle('file_execute', request)
        result = await self.query(oid)
        # A duplicate transport request returns the existing operation.
        await self.worker.handle('file_execute', request)
        self.assertEqual(await self.query(oid), result)
        await self.worker.handle('file_blob_release', {'blob': ref['blob']})
        return oid, result

    async def test_file_cancel_targets_original_scope_and_retains_completed_receipt(self):
        path = self.root / 'source'
        path.write_text('content')
        await self.sync(['read'])
        oid, original = await self.execute('read', {'file_path': str(path)}, 'read')
        reply = await self.worker.handle('file_cancel', {'operation_id': oid, 'scope': 'test'})
        self.assertEqual(reply, {'requested': False})
        self.assertEqual(await self.query(oid), original)
        with self.assertRaises(RemoteError) as caught:
            await self.worker.handle('file_cancel', {'operation_id': oid, 'scope': 'wrong'})
        self.assertEqual(caught.exception.code, 'file_authority')
        with self.assertRaises(RemoteError):
            await self.worker.handle('file_cancel', {'operation_id': 'unknown', 'scope': 'test'})

    async def test_ack_visibility_revocation_and_exact_newlines(self):
        path = self.root / 'source.txt'
        path.write_bytes(b'\xef\xbb\xbfhello\r\nworld\r\n')
        await self.sync(['read'])
        if self.worker.runtime.owner_version() == 1:
            from pal_shell_worker._file_core.native_file_registry import NativeFileRegistry
            self.assertIsInstance(self.worker.files.registry._native_registry, NativeFileRegistry)
            self.assertIsNone(self.worker.files.registry.lock)
            self.assertFalse(self.worker.files.registry.scopes)
        oid, result = await self.execute('read', {'file_path': str(path), 'limit': 1}, 'read')
        args = {'file_path': str(path), 'edits': [{'old_string': 'hello', 'new_string': 'greetings'}]}
        _, denied = await self.execute('edit', args)
        self.assertNotEqual(denied['status'], 'ok')
        self.live['r'] = {'operation_id': oid, 'manifest': result['context_delivery']}
        self.revision += 1
        await self.sync()
        _, denied = await self.execute('edit', {'file_path': str(path),
            'edits': [{'old_string': 'world', 'new_string': 'hidden'}]})
        self.assertNotEqual(denied['status'], 'ok')
        _, edited = await self.execute('edit', args)
        self.assertEqual(edited['status'], 'ok', edited)
        self.assertEqual(path.read_bytes(), b'\xef\xbb\xbfgreetings\r\nworld\r\n')
        self.live.clear()
        self.revision += 1
        await self.sync(closed=True)
        with self.assertRaises(RemoteError):
            self.revision -= 1
            await self.sync()

    async def test_large_transfer_journal_fingerprint_and_lost_reply(self):
        await self.sync()
        path = self.root / 'large.txt'
        content = '字' * 300000
        oid, written = await self.execute('write', {'file_path': str(path), 'content': content})
        self.assertEqual(written['status'], 'ok', written)
        self.assertEqual(path.read_bytes(), content.encode('utf-8'))
        self.assertEqual(await self.query(oid), written)
        ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': 'write',
            'args': {'file_path': str(path), 'content': 'different'}})
        with self.assertRaises(RemoteError) as error:
            await self.worker.handle('file_execute', {'operation_id': oid, 'payload': ref})
        self.assertEqual(error.exception.code, 'operation_conflict')
        self.assertEqual(path.read_bytes(), content.encode('utf-8'))

    async def test_result_retirement_capacity_failure_keeps_original_receipt(self):
        await self.sync()
        path = self.root / 'retained.txt'
        path.write_text('original text')
        oid, result = await self.execute('read', {'file_path': str(path)})
        original_ref = self.worker.operations[oid].result
        reserved = self.worker.files.reserved
        # Fault injection: config is immutable during normal operation.
        object.__setattr__(self.worker.config, 'retained_limit', 0)
        with self.assertRaises(RemoteError) as error:
            await self.worker.handle('file_result_release', {'operation_id': oid})
        self.assertEqual(error.exception.code, 'file_capacity')
        self.assertEqual(self.worker.operations[oid].result, original_ref)
        self.assertEqual(await self.query(oid), result)
        self.assertEqual(self.worker.files.reserved, reserved)
        object.__setattr__(self.worker.config, 'retained_limit', 64 * 1024 * 1024)
        await self.worker.handle('file_result_release', {'operation_id': oid})
        retired = await self.query(oid)
        self.assertTrue(retired['result_retired'])
        self.assertEqual(retired['effect_receipt'], result['effect_receipt'])
        await self.worker.handle('file_result_release', {'operation_id': oid})
        self.assertEqual(await self.query(oid), retired)

    async def test_corrupted_upload_has_no_file_effect(self):
        ref = {'blob': 'bad', 'size': 3, 'sha256': '0' * 64}
        await self.worker.handle('file_upload_begin', ref)
        with self.assertRaises(RemoteError):
            await self.worker.handle('file_upload_chunk', {'blob': 'bad', 'offset': 0, 'data': 'YWJj'})
        with self.assertRaises(RemoteError):
            await self.worker.handle('file_execute', {'operation_id': 'bad', 'payload': ref})
        self.assertNotIn('bad', self.worker.operations)

    async def test_cancelled_file_close_joins_handler_before_retiring_owner(self):
        if self.worker.files.native_async:
            await self._native_cancelled_close_drains_original_scope()
            return
        from unittest.mock import patch
        from pal_shell_worker._file_core.file_read import FileReadTool

        registry = self.worker.files.registry
        registry.sync('closing', 0, {})
        path = self.root / 'closing.txt'
        path.write_text('physical handler\n')
        entered, release, waiting, fallback = (threading.Event() for _ in range(4))
        failures = []
        loop_thread = threading.get_ident()
        invoke, close = FileReadTool.invoke, registry.close

        def held(tool, args):
            entered.set()
            if not release.wait(5):
                raise AssertionError('file handler release timed out')
            return invoke(tool, args)

        def closing():
            (fallback if threading.get_ident() == loop_thread else waiting).set()
            return close()

        def resume():
            try:
                if not fallback.wait(5):
                    raise AssertionError('cancelled close did not physically join')
                owner = self.worker.files.logical_owner
                if owner is not None:
                    self.assertEqual(owner.status(), 0)
            except BaseException as exc:
                failures.append(exc)
            finally:
                release.set()

        with patch.object(FileReadTool, 'invoke', held), patch.object(registry, 'close', closing):
            operation = asyncio.create_task(asyncio.to_thread(registry.execute, 'closing', 0, 'read', 'read', {'file_path': str(path)}))
            self.assertTrue(await asyncio.to_thread(entered.wait, 5))
            closing_task = asyncio.create_task(self.worker.files.close())
            self.assertTrue(await asyncio.to_thread(waiting.wait, 5))
            observer = threading.Thread(target=resume)
            observer.start()
            closing_task.cancel()
            try:
                with self.assertRaises(asyncio.CancelledError):
                    await closing_task
                self.assertEqual((await operation)['status'], 'ok')
            finally:
                release.set()
                observer.join(5)
            self.assertFalse(observer.is_alive())
            self.assertFalse(failures, failures)

    async def _native_cancelled_close_drains_original_scope(self):
        # A held, admitted compatibility frame must also block async drain.
        # The native lifecycle fixture separately holds physical file work.
        await self.sync()
        owner = self.worker.files.logical_owner
        admission = []
        code, accepted = owner.file_registry_scope(lambda: admission.append(
            owner.file_registry_begin(('test', self.revision, 'held', 'read', True))))
        self.assertEqual((code, accepted), (0, True))
        self.assertEqual(admission[0][0], 0)
        ticket = admission[0][1][1]
        closing = asyncio.create_task(self.worker.files.close())
        try:
            await asyncio.sleep(0)
            self.assertFalse(closing.done())
            closing.cancel()
            await asyncio.sleep(0)
            self.assertFalse(closing.done())
            self.assertEqual(owner.status(), 0)
        finally:
            receipts = []
            owner.file_registry_scope(lambda: receipts.append(owner.file_registry_finish(('test', ticket, None))))
            self.assertEqual(receipts, [(0, 0)])
        with self.assertRaises(asyncio.CancelledError):
            await closing
        self.assertNotEqual(owner.status(), 0)

    async def test_native_queued_cancel_is_visible_before_file_execute_ack(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        owner = self.worker.files.logical_owner
        admission = []
        owner.file_registry_scope(lambda: admission.append(
            owner.file_registry_begin(('test', self.revision, 'holding', 'read', True))))
        self.assertEqual(admission[0][0], 0)
        ticket = admission[0][1][1]
        path = self.root / 'queued-write.txt'
        oid = 'queued-file-operation'
        try:
            ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': 'write',
                'args': {'file_path': str(path), 'content': 'must not be written'}})
            await self.worker.handle('file_execute', {'operation_id': oid, 'payload': ref})
            independent = await self.upload({'scope': 'independent', 'revision': 0, 'live': {}, 'pending': []})
            await self.worker.handle('file_sync', {'payload': independent})
            other_path = self.root / 'independent.txt'
            independent = await self.upload({'scope': 'independent', 'revision': 0, 'action': 'write',
                'args': {'file_path': str(other_path), 'content': 'independent scope progressed'}})
            await self.worker.handle('file_execute', {'operation_id': 'independent-operation', 'payload': independent})
            other = await self.query('independent-operation')
            self.assertEqual(other['status'], 'ok', other)
            self.assertEqual(other_path.read_text(), 'independent scope progressed')
            reply = await self.worker.handle('file_cancel', {'operation_id': oid, 'scope': 'test'})
            self.assertEqual(reply, {'requested': True})
            result = await self.query(oid)
            self.assertEqual(result['structured']['error_code'], 'FILE_CANCELLED', result)
            self.assertEqual(result['effect_receipt']['outcome'], 'not_started', result)
            self.assertFalse(path.exists())
        finally:
            owner.file_registry_scope(lambda: owner.file_registry_finish(('test', ticket, None)))

    async def test_cancelled_native_waiter_retains_original_operation_receipt(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        owner = self.worker.files.logical_owner
        admission = []
        owner.file_registry_scope(lambda: admission.append(
            owner.file_registry_begin(('test', self.revision, 'holding', 'read', True))))
        ticket = admission[0][1][1]
        path = self.root / 'cancelled-waiter.txt'
        oid = 'cancelled-native-waiter'
        try:
            tasks_before = set(self.worker.tasks)
            ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': 'write',
                'args': {'file_path': str(path), 'content': 'not applied'}})
            await self.worker.handle('file_execute', {'operation_id': oid, 'payload': ref})
            task, = self.worker.tasks - tasks_before
            await asyncio.sleep(0)  # The accepted waiter reaches sock_recv.
            task.cancel()
            result = await self.query(oid)
            self.assertEqual(result['structured']['error_code'], 'FILE_CANCELLED', result)
            self.assertEqual(result['effect_receipt']['outcome'], 'not_started', result)
            self.assertFalse(path.exists())
            with self.assertRaises(asyncio.CancelledError):
                await task
        finally:
            owner.file_registry_scope(lambda: owner.file_registry_finish(('test', ticket, None)))

    async def test_native_async_presentation_failure_keeps_applied_receipt(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        owner = self.worker.files.logical_owner
        class BrokenPresentation:
            raised = False
            def __getattr__(self, name):
                return getattr(owner, name)
            def file_registry_take(self, ticket):
                code, value = owner.file_registry_take(ticket)
                if code == 0 and value[2] == 2 and not self.raised:
                    self.raised = True
                    raise RuntimeError('injected mutation presentation failure')
                return code, value
        self.worker.files.registry._native_registry._binding = BrokenPresentation()
        path = self.root / 'retained-applied.txt'
        oid, result = await self.execute('write', {'file_path': str(path), 'content': 'applied exactly once'})
        self.assertEqual(path.read_text(), 'applied exactly once')
        self.assertEqual(result['structured']['error_code'], 'FILE_PRESENTATION_FAILED', result)
        self.assertEqual(result['effect_receipt']['outcome'], 'applied', result)
        self.assertEqual(await self.query(oid), result)

    async def test_native_capacity_refusal_is_not_started_and_drain_keeps_a_credit(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        held = [self.worker.files.registry.submit('test', self.revision, f'credit-{i}', 'write', {}) for i in range(32)]
        closing = None
        try:
            path = self.root / 'capacity-refused.txt'
            _, result = await self.execute('write', {'file_path': str(path), 'content': 'not admitted'})
            self.assertEqual(result['structured']['error_code'], 'FILE_ADMISSION_FAILED', result)
            self.assertEqual(result['effect_receipt']['outcome'], 'not_started', result)
            self.assertFalse(path.exists())
            # Draining must remain admissible with all 32 work credits held.
            closing = asyncio.create_task(self.worker.files.close())
            await asyncio.sleep(0)
            self.assertFalse(closing.done())
        finally:
            for pending in held:
                pending._socket.close()
            if closing is not None:
                await closing

    async def test_native_helper_metadata_refusal_keeps_confirmed_applied(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        from pal_shell_worker._file_core import file_state
        await self.sync()
        owner = self.worker.files.logical_owner
        class RefusedMetadata:
            def __getattr__(self, name):
                return getattr(owner, name)
            def file_registry_feedback(self, request):
                return (8, None) if request[1] == 2 else owner.file_registry_feedback(request)
        self.worker.files.registry._native_registry._binding = RefusedMetadata()
        path = self.root / 'helper-metadata.txt'
        token = file_state.file_commit_port.set(lambda target, **fields:
            file_state._atomic_compare_and_swap_locked(target, **fields))
        try:
            _, result = await self.execute('write', {'file_path': str(path), 'content': 'confirmed by helper'})
        finally:
            file_state.file_commit_port.reset(token)
        self.assertEqual(path.read_text(), 'confirmed by helper')
        self.assertEqual(result['structured']['error_code'], 'FILE_PUBLICATION_FAILED', result)
        self.assertEqual(result['effect_receipt']['outcome'], 'applied', result)
        self.assertIsNone(result.get('context_delivery'))

    async def test_native_cancellation_after_consumed_wake_keeps_applied_receipt(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        from unittest.mock import patch
        await self.sync()
        path = self.root / 'consumed-wake.txt'
        loop = asyncio.get_running_loop()
        receive = loop.sock_recv
        injected = False
        async def lose_one_wake(channel, count):
            nonlocal injected
            hint = await receive(channel, count)
            if hint == b'\x01' and not injected:
                injected = True
                raise asyncio.CancelledError('wake consumed before waiter resumed')
            return hint
        with patch.object(loop, 'sock_recv', lose_one_wake):
            _, result = await self.execute('write', {'file_path': str(path), 'content': 'confirmed native write'})
        self.assertTrue(injected)
        self.assertEqual(result['status'], 'ok', result)
        self.assertEqual(path.read_text(), 'confirmed native write')

    async def test_native_queued_cancel_precedes_deferred_input_diagnostics(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        owner = self.worker.files.logical_owner
        admission = []
        owner.file_registry_scope(lambda: admission.append(
            owner.file_registry_begin(('test', self.revision, 'holding', 'read', True))))
        ticket = admission[0][1][1]
        try:
            for action in ('read', 'write'):
                with self.subTest(action=action):
                    oid = f'cancel-invalid-{action}'
                    ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': action, 'args': {}})
                    await self.worker.handle('file_execute', {'operation_id': oid, 'payload': ref})
                    self.assertEqual(await self.worker.handle('file_cancel', {'operation_id': oid, 'scope': 'test'}), {'requested': True})
                    result = await self.query(oid)
                    self.assertEqual(result['structured']['error_code'], 'FILE_CANCELLED', result)
                    if action == 'write':
                        self.assertEqual(result['effect_receipt']['outcome'], 'not_started', result)
        finally:
            owner.file_registry_scope(lambda: owner.file_registry_finish(('test', ticket, None)))

    async def test_native_metadata_ack_failure_keeps_applied_partial_edit(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        path = self.root / 'metadata-ack.txt'
        path.write_text('first\nsecond\n')
        await self.sync()
        oid, read = await self.execute('read', {'file_path': str(path)})
        self.live['read-result'] = {'operation_id': oid, 'manifest': read['context_delivery']}
        self.revision += 1
        await self.sync()
        owner = self.worker.files.logical_owner
        class FailedAck:
            physical = False
            injected = False
            def __getattr__(self, name):
                return getattr(owner, name)
            def file_registry_take(self, ticket):
                code, value = owner.file_registry_take(ticket)
                if code == 0:
                    self.physical |= value[2] == 2
                    if value[2] == 0 and self.physical and not self.injected:
                        self.injected = True
                        return 0, (8, 0, 0, None)
                return code, value
        self.worker.files.registry._native_registry._binding = FailedAck()
        _, result = await self.execute('edit', {'file_path': str(path), 'edits': [
            {'old_string': 'first', 'new_string': 'changed'}, {'old_string': 'absent', 'new_string': 'unused'}]})
        self.assertEqual(path.read_text(), 'changed\nsecond\n')
        self.assertEqual(result['effect_receipt']['outcome'], 'applied', result)
        self.assertEqual(result['structured']['error_code'], 'FILE_PRESENTATION_FAILED', result)
        self.assertEqual(result['structured']['applied_edit_indices'], [0])
        self.assertEqual(result['structured']['failed_edits'][0]['edit_index'], 1)
        self.assertIn('"applied_edit_indices": [0]', result['llm_text'])
        self.assertIsNone(result.get('context_delivery'))

    async def test_native_closed_registry_refuses_late_work_as_not_started(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        await self.worker.files.registry.aclose()
        path = self.root / 'closed-registry.txt'
        _, result = await self.execute('write', {'file_path': str(path), 'content': 'not admitted'})
        self.assertEqual(result['structured']['error_code'], 'FILE_ADMISSION_FAILED', result)
        self.assertEqual(result['effect_receipt']['outcome'], 'not_started', result)
        self.assertFalse(path.exists())

    async def test_native_result_blob_capacity_preserves_applied_in_original_journal(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        path = self.root / 'no-result-capacity.txt'
        ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': 'write',
            'args': {'file_path': str(path), 'content': 'applied without a blob'}})
        limit = self.worker.config.retained_limit
        object.__setattr__(self.worker.config, 'retained_limit', 1)
        oid = 'applied-result-capacity'
        try:
            request = {'operation_id': oid, 'payload': ref}
            await self.worker.handle('file_execute', request)
            response = await self.worker.handle('query', {'operation_id': oid, 'wait_ms': 5000})
            self.assertEqual(response['state'], 'failed', response)
            self.assertEqual(response['error']['code'], 'file_result_unavailable')
            self.assertEqual(response['error']['effect'], 'applied')
            self.assertEqual(response['error']['operation_id'], oid)
            self.assertEqual(path.read_text(), 'applied without a blob')
            await self.worker.handle('file_execute', request)
            self.assertEqual(await self.worker.handle('query', {'operation_id': oid}), response)
        finally:
            object.__setattr__(self.worker.config, 'retained_limit', limit)

    async def test_native_admission_without_blob_capacity_still_settles_not_started(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        await self.sync()
        held = [self.worker.files.registry.submit('test', self.revision, f'credit-{i}', 'write', {}) for i in range(32)]
        limit = self.worker.config.retained_limit
        try:
            path = self.root / 'no-admission-capacity.txt'
            ref = await self.upload({'scope': 'test', 'revision': self.revision, 'action': 'write',
                'args': {'file_path': str(path), 'content': 'not admitted'}})
            object.__setattr__(self.worker.config, 'retained_limit', 1)
            oid = 'not-started-no-blob'
            await self.worker.handle('file_execute', {'operation_id': oid, 'payload': ref})
            response = await self.worker.handle('query', {'operation_id': oid, 'wait_ms': 5000})
            self.assertEqual(response['state'], 'failed', response)
            self.assertEqual(response['error']['effect'], 'not_started', response)
            self.assertFalse(path.exists())
        finally:
            object.__setattr__(self.worker.config, 'retained_limit', limit)
            for pending in held:
                pending._socket.close()

    async def test_native_file_chain_uses_no_python_thread_offload(self):
        if not self.worker.files.native_async:
            self.skipTest('Native asynchronous file ingress required')
        from unittest.mock import patch
        path = self.root / 'native-async.txt'
        with patch('pal_shell_worker.files.asyncio.to_thread', side_effect=AssertionError('file thread offload')):
            await self.sync()
            _, written = await self.execute('write', {'file_path': str(path), 'content': 'owning bytes\n'})
            self.assertEqual(written['status'], 'ok', written)
            _, read = await self.execute('read', {'file_path': str(path)})
            self.assertEqual(read['status'], 'ok', read)
            self.assertIn('owning bytes', read['llm_text'])
            await self.worker.files.close()

    @unittest.skipIf(os.name == 'nt', 'Directory fsync is not available on Windows')
    async def test_applied_edit_failure_receipts_survive_worker_transport(self):
        import stat
        from unittest.mock import patch

        path = self.root / 'source.txt'
        path.write_text('first\nsecond\n')
        await self.sync()
        oid, read = await self.execute('read', {'file_path': str(path)})
        self.live['read-result'] = {'operation_id': oid, 'manifest': read['context_delivery']}
        self.revision += 1
        await self.sync()
        fsync = os.fsync
        def fail_directory_sync(fd):
            if stat.S_ISDIR(os.fstat(fd).st_mode):
                raise OSError('directory durability failed')
            return fsync(fd)
        from pal_shell_worker._file_core import file_state
        token = file_state.file_commit_port.set(lambda target, **values:
            file_state._atomic_compare_and_swap_locked(target, **values, create_parents=False))
        try:
            with patch('pal_shell_worker._file_core.file_state.os.fsync', side_effect=fail_directory_sync):
                _, result = await self.execute('edit', {'file_path': str(path), 'edits': [
                    {'old_string': 'first', 'new_string': 'changed'},
                    {'old_string': 'missing', 'new_string': 'unused'},
                ]})
        finally:
            file_state.file_commit_port.reset(token)
        self.assertEqual(path.read_text(), 'changed\nsecond\n')
        self.assertEqual(result['effect_receipt']['outcome'], 'applied')
        self.assertIn('directory durability failed', result['llm_text'])
        self.assertIn('"applied_edit_indices":[0]', result['llm_text'])
        self.assertIn('"edit_index":1', result['llm_text'])
        self.assertNotIn('Traceback', result['llm_text'])
        self.assertIn('Do not repeat', result['recovery_hint'])


if __name__ == '__main__':
    unittest.main()
