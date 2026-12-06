"""The standalone Worker uses Pal's shared native logical/file authority."""
from pathlib import Path
import random
import os
import tempfile
import threading
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import _pal_shell_runtime as native
from pal_shell_worker._file_core.file_registry import FileRegistry, FileRegistryError
from pal_shell_worker._file_core.native_logical_state import NativeLogicalState, NativeLogicalError, LogicalCode
from pal_shell_worker._file_core.native_file_registry import NativeFileRegistry
from pal_shell_worker._file_core.session_state import FileDeliveryManifest, FileDeliverySpan, InMemoryLogicalExecutionState
from pal_shell_worker.files import WorkerFiles
from pal_shell_worker.protocol import RemoteError


@unittest.skipUnless(getattr(native, 'FILE_LOGICAL_VERSION', 0) == 1, 'explicit legacy oracle')
class NativeFileAuthorityTests(unittest.TestCase):
    def setUp(self):
        self.owner = native.FileAuthority(32)
        self.assertEqual(self.owner.status(), 0)
        self.addCleanup(self.owner.close)

    def state(self):
        backend = NativeLogicalState(self.owner)
        self.addCleanup(backend.close)
        return backend

    def test_isolated_stores_one_use_restore_and_close(self):
        one, two = self.state(), self.state()
        one.begin_input(execution_lifetime_id='scope', input_id='input')
        self.assertEqual(two.snapshot_state(), {'sessions': {}})
        candidate = one.prepare_replacement(one.snapshot_state())
        one.begin_input(execution_lifetime_id='scope', input_id='next')
        with self.assertRaises(NativeLogicalError) as stale:
            candidate.install()
        self.assertEqual(stale.exception.code, LogicalCode.STALE)
        candidate.discard()
        copied = one.snapshot_state()
        copied['sessions'].clear()
        self.assertTrue(one.snapshot_state()['sessions'])
        one.close()
        with self.assertRaises(NativeLogicalError):
            one.context('scope')
        self.assertEqual(two.begin_input(execution_lifetime_id='scope', input_id='own').current_user_turn, 1)

    def test_reference_trace(self):
        # Same seed/operation family as the resident's native logical parity
        # suite, executed here without importing or installing Pal.
        reference, backend = InMemoryLogicalExecutionState(), self.state()
        rng = random.Random(20261201)
        ids, files = ('session-a', 'session-b'), ('/repo/a', '/repo/b')
        results, digests = tuple(f'result-{i}' for i in range(8)), ('a', 'b', 'c')
        for index in range(450):
            session, file, digest, result = rng.choice(ids), rng.choice(files), rng.choice(digests), rng.choice(results)
            action = rng.randrange(8)
            if action == 0:
                args = dict(execution_lifetime_id=session, input_id=f'input-{rng.randrange(15)}', retention_user_turns=rng.randint(1, 5))
                self.assertEqual(reference.begin_input(**args), backend.begin_input(**args))
            elif action in (1, 2, 3):
                line, start = rng.randint(1, 3), rng.randrange(5)
                end = rng.randint(start + 1, 8)
                manifest = FileDeliveryManifest(file_key=file, digest=digest, total_lines=3,
                    spans=(FileDeliverySpan(0, end-start, line, line, start, end, 8),),
                    operation=rng.choice(('read', 'edit', 'write')), before_digest=rng.choice(digests),
                    inherited_ranges=((1, 2),) if rng.randrange(4) == 0 else (),
                    parent_result_ids=(rng.choice(results),) if rng.randrange(3) == 0 else (), complete_file=rng.randrange(8) == 0)
                data = {**manifest.to_dict(), 'result_id': result}
                self.assertEqual(reference.record_delivery(execution_lifetime_id=session, delivery=data),
                                 backend.record_delivery(execution_lifetime_id=session, delivery=data))
            elif action == 4:
                args = dict(execution_lifetime_id=session, file_key=file, digest=digest, total_lines=3,
                            complete=bool(rng.randrange(2)), source=rng.choice(('delivery', 'mutation')))
                reference.set_file_snapshot(**args); backend.set_file_snapshot(**args)
            elif action == 5:
                reference.invalidate_file(execution_lifetime_id=session, file_key=file)
                backend.invalidate_file(execution_lifetime_id=session, file_key=file)
            elif action == 6:
                args = dict(execution_lifetime_id=session, result_ids=(result, result, rng.choice(results)))
                self.assertEqual(reference.retire_results(**args), backend.retire_results(**args))
            else:
                self.assertEqual(reference.context(session), backend.context(session))
            self.assertEqual(reference.snapshot_state(), backend.snapshot_state(), index)
            visible = None if rng.randrange(2) else frozenset(rng.sample(results, rng.randrange(9)))
            for selected in (digest, ''):
                args = dict(execution_lifetime_id=session, file_key=file, digest=selected)
                self.assertEqual(reference.file_snapshot(**args), backend.file_snapshot(**args), index)
                self.assertEqual(reference.file_grant(**args, visible_result_ids=visible), backend.file_grant(**args, visible_result_ids=visible), index)

    def test_registry_replacement_failure_retires_candidate_and_previous_store(self):
        created = []
        def factory():
            value = NativeLogicalState(self.owner)
            created.append(value)
            return value
        registry = FileRegistry(backend_factory=factory)
        self.addCleanup(registry.close)
        registry.sync('scope', 0, {})
        self.assertEqual(self.owner.logical_context(created[0]._store, 'scope')[0], LogicalCode.MISSING)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'source.txt'
            path.write_text('visible\nsecond\n')
            read = registry.execute('scope', 0, 'read', 'read', {'file_path': str(path)})
            live = {'result': {'operation_id': 'read', 'manifest': read['context_delivery']}}
            with self.assertRaises(FileRegistryError):
                registry.sync('scope', 1, {'forged': {'operation_id': 'missing', 'manifest': read['context_delivery']}})
            self.assertEqual(self.owner.logical_context(created[-1]._store, 'scope')[0], LogicalCode.MISSING)
            self.assertEqual(registry.scopes['scope'].revision, 0)
            registry.sync('scope', 1, live)
            self.assertIsInstance(registry.scopes['scope'].backend, NativeLogicalState)
            edit = registry.execute('scope', 1, 'edit', 'edit', {'file_path': str(path), 'edits': [{'old_string': 'visible', 'new_string': 'updated'}]})
            self.assertEqual(edit['status'], 'ok', edit)
            self.assertEqual(path.read_text(), 'updated\nsecond\n')
        registry.close()
        self.assertFalse(registry.scopes)
        with self.assertRaises(FileRegistryError):
            registry.sync('scope', 2, {})
        for value in created:
            self.assertEqual(self.owner.logical_context(value._store, 'scope')[0], LogicalCode.MISSING)

    def test_parallel_owning_receipts_and_strict_portal_input(self):
        failures = []
        def run(index):
            try:
                backend = NativeLogicalState(self.owner)
                try:
                    for turn in range(25):
                        self.assertEqual(backend.begin_input(execution_lifetime_id=str(index), input_id=str(turn)).current_user_turn, turn + 1)
                        self.assertEqual(backend.context(str(index)).current_user_turn, turn + 1)
                finally:
                    backend.close()
            except BaseException as exc:
                failures.append(exc)
        threads = [threading.Thread(target=run, args=(i,)) for i in range(8)]
        for thread in threads: thread.start()
        for thread in threads: thread.join()
        self.assertFalse(failures, failures)
        for invalid in (True, -1, '1', 1.5):
            with self.assertRaises((TypeError, RuntimeError, ValueError)):
                self.owner.logical_context(invalid, 'scope')

    def test_modern_worker_refuses_missing_shared_authority(self):
        worker = SimpleNamespace(config=SimpleNamespace(retained_limit=1024),
                                 runtime=SimpleNamespace(owner_version=lambda: 1))
        with patch.object(native, 'FILE_LOGICAL_VERSION', 0):
            with self.assertRaises(RemoteError) as refused:
                WorkerFiles(worker)
        self.assertEqual(refused.exception.code, 'native_incompatible')

    @unittest.skipIf(os.name == 'nt', 'Explicit Windows compatibility profile')
    def test_modern_worker_refuses_missing_async_ingress(self):
        worker = SimpleNamespace(config=SimpleNamespace(retained_limit=1024),
                                 runtime=SimpleNamespace(owner_version=lambda: 1))
        with patch.object(native, 'FILE_ASYNC_VERSION', 0):
            with self.assertRaises(RemoteError) as refused:
                WorkerFiles(worker)
        self.assertEqual(refused.exception.code, 'native_incompatible')

    def test_scope_callback_stays_on_caller_thread_and_preserves_exception(self):
        identity = threading.get_ident()
        def body():
            self.assertEqual(threading.get_ident(), identity)
            self.assertEqual(self.owner.file_registry_scope(lambda: self.fail('recursive body')), (1, None))
            self.assertEqual(self.owner.close(), 1)
        self.assertEqual(self.owner.file_registry_scope(body), (0, True))
        def raising():
            raise ValueError('original scoped callback error')
        with self.assertRaisesRegex(ValueError, 'original scoped callback error'):
            self.owner.file_registry_scope(raising)
        self.assertEqual(self.owner.file_registry_scope(lambda: None), (0, True))

    def test_registry_close_joins_real_file_handler_before_retiring_authority(self):
        registry = FileRegistry(native_registry=NativeFileRegistry(self.owner, capacity=32))
        self.addCleanup(registry.close)
        registry.sync('scope', 0, {})
        entered, release, closing, finished = (threading.Event() for _ in range(4))
        failures, receipts = [], []
        from pal_shell_worker._file_core.file_read import FileReadTool
        invoke = FileReadTool.invoke

        def held(tool, args):
            entered.set()
            if not release.wait(5):
                raise AssertionError('file handler release timed out')
            return invoke(tool, args)

        def run(args):
            try:
                receipts.append(registry.execute('scope', 0, 'read', 'read', args))
            except BaseException as exc:
                failures.append(exc)

        def close():
            closing.set()
            try:
                registry.close()
            except BaseException as exc:
                failures.append(exc)
            finally:
                finished.set()

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'source.txt'
            path.write_text('held file handler\n')
            with patch.object(FileReadTool, 'invoke', held):
                reader = threading.Thread(target=run, args=({'file_path': str(path)},))
                closer = threading.Thread(target=close)
                reader.start()
                try:
                    self.assertTrue(entered.wait(5))
                    closer.start()
                    self.assertTrue(closing.wait(5))
                    self.assertFalse(finished.wait(.05))
                    self.assertEqual(self.owner.status(), 0)
                    self.assertEqual(self.owner.file_registry_close(), (0, 20))
                    self.assertEqual(self.owner.file_registry_sync(('scope', 1, 'blocked', (), (), False, None)), (0, 20))
                finally:
                    release.set()
                    reader.join(5)
                    if closer.ident is not None:
                        closer.join(5)
                self.assertFalse(reader.is_alive() or closer.is_alive())
            self.assertFalse(failures, failures)
            self.assertEqual(receipts[0]['status'], 'ok', receipts)
            self.assertFalse(registry.scopes)
            with patch.object(FileReadTool, 'invoke', side_effect=AssertionError('late I/O')):
                with self.assertRaises(FileRegistryError):
                    registry.execute('scope', 0, 'late', 'read', {'file_path': str(path)})

    def test_native_registry_unicode_limits_and_one_use_tickets(self):
        self.assertEqual(self.owner.file_registry_configure((2,)), (0, 0))
        scope = '界' * 512
        self.assertEqual(self.owner.file_registry_sync((scope, 0, 'initial', (), (), False, None)), (0, 0))
        for invalid in ('x' * 513, '界' * 513):
            self.assertEqual(self.owner.file_registry_sync((invalid, 0, 'invalid', (), (), False, None)), (0, 2))
        code, (error, ticket, store, visible) = self.owner.file_registry_begin((scope, 0, 'read', 'read', True))
        self.assertEqual((code, error, visible), (0, 0, None))
        self.assertGreater(store, 0)
        self.assertEqual(self.owner.file_registry_finish((scope, ticket + 1, None)), (0, 21))
        self.assertEqual(self.owner.file_registry_finish((scope, ticket, None)), (0, 0))
        self.assertEqual(self.owner.file_registry_finish((scope, ticket, None)), (0, 21))
        for invalid in (True, -1, '0', 1.5):
            with self.assertRaises((TypeError, RuntimeError, ValueError)):
                self.owner.file_registry_sync((scope, invalid, 'invalid', (), (), False, None))
        self.assertEqual(self.owner.file_registry_close(), (0, 0))


if __name__ == '__main__':
    unittest.main()
