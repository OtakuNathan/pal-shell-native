"""Local privilege uses the built-in target 0 worker without invoking sudo."""
import asyncio
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

from pal_shell_native.adapter import ShellRuntime, ShellRejected
from pal_shell_native.router import ShellRouter
from pal_shell_contracts import RemoteFailure, Target, load_local_target
from pal_shell_remote.hub import RemoteHub


class LocalApprovalTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.route = {'target': 0, 'target_name': 'local',
                      'binding': 'exact-config', 'worker_id': 'worker'}
        self.metadata = {'runtime_epoch': 'epoch', 'worker_id': 'worker',
                         'machine_identity': 'machine', 'privilege_gate_version': 1,
                         'platform': 'Linux', 'stdin_version': 1,
                         'privilege': {'stdin_version': 1}}
        self.grant = {'operation_id': 'operation', 'worker_id': 'worker',
                      'runtime_epoch': 'epoch', 'expires_at': 1000}
        self.methods = []
        self.result = {'target': 0, 'session_id': 0, 'output_id': 'output',
                       'status': 'exited', 'returncode': 0}

        async def call(method, params):
            self.methods.append((method, params))
            if method == 'identity':
                return {'machine_identity': 'machine'}
            if method == 'approve':
                return {'state': 'complete', 'result': self.result}
            if method in {'restore_execution', 'cancel_prepared'}:
                return {}
            self.fail(f'unexpected method {method}')

        async def request(target, method, params, epoch, *, binding=''):
            self.assertEqual(target, 0)
            self.assertEqual(binding, 'exact-config')
            self.methods.append((method, params))
            if method == 'metadata':
                return dict(self.metadata)
            if method == 'prepare_privileged':
                self.assertEqual(params['target'], 0)
                return {'approval': {**self.grant, 'operation_id': params['operation_id']},
                        'normalized_args': {k: v for k, v in params.items()
                                            if k not in {'operation_id', '_hold_output'}}}
            self.fail(f'unexpected request {method}')

        self.port = SimpleNamespace(call=AsyncMock(side_effect=call),
                                    request=AsyncMock(side_effect=request),
                                    resolve=AsyncMock(side_effect=lambda target: dict(self.route)))
        self.owner = SimpleNamespace(closed=False, core=None, sessions={}, remote_port=self.port,
                                     require_output_delivery=False, retiring_transient_turns=set(),
                                     release_input_lease=unittest.mock.Mock(),
                                     approvals=SimpleNamespace(request=AsyncMock()))
        self.router = ShellRouter(owner=self.owner)
        self.outcome = patch.object(self.router, '_outcome', AsyncMock(return_value=self.result))
        self.materialize = patch.object(self.router, 'materialize', AsyncMock(return_value=self.result))
        self.resume = patch.object(self.router, 'resume')
        self.outcome.start()
        self.materialize.start()
        self.resume.start()

    async def asyncTearDown(self):
        await self.router.close()
        self.resume.stop()
        self.materialize.stop()
        self.outcome.stop()

    async def test_exact_command_cwd_stdin_share_worker_approval(self):
        command = 'printf "quoted ; text"'
        data = 'approved input\n'
        with patch.object(ShellRuntime, 'run', AsyncMock()) as direct:
            async def approve(turn, target, args, grant):
                direct.assert_not_called()
                self.assertEqual((turn, target), ('turn', 0))
                self.assertEqual(args['cmd'], command)
                self.assertEqual(args['cwd'], str(Path.home()))
                self.assertEqual(args['stdin'], data)
                self.assertNotIn('approve', [method for method, _ in self.methods])
            self.owner.approvals.request.side_effect = approve
            result = await self.router.run(command, sudo=True, cwd='~', stdin=data, turn_id='turn')
            self.assertEqual(result['target'], 0)
            self.assertEqual(result['target_name'], 'local')
            self.port.resolve.assert_awaited_once_with(0)
            self.assertEqual([method for method, _ in self.methods],
                             ['restore_execution', 'metadata', 'identity',
                              'prepare_privileged', 'approve'])
            direct.assert_not_called()

    async def test_preview_rechecks_operation_before_signing(self):
        from pal_shell_native.native_approval import ResidentApprovals, current_request
        from pal.execution.native_approval import Decision
        from pal_shell_worker.protocol import digest
        self.owner.shell = self.router
        self.owner.approvals = ResidentApprovals(self.owner)
        self.metadata['privilege_preview_version'] = 1
        original = self.port.request.side_effect
        changed = False
        events = []

        async def rpc(target, method, params, epoch, *, binding=''):
            if method not in ('preview_privileged', 'prepare_privileged'):
                return await original(target, method, params, epoch, binding=binding)
            events.append(method)
            args = {k: v for k, v in params.items() if k not in ('expected_intent', 'operation_id', '_hold_output')}
            intent = dict(protocol='pal-shell-intent.v1', operation_id=params['operation_id'], worker_id='worker',
                          runtime_epoch='epoch', target=0, client_id='client', fingerprint=digest(['privileged', args]))
            if method == 'preview_privileged':
                return dict(normalized_args=args, intent=intent)
            self.assertEqual(params['expected_intent'], intent)
            if changed:
                args['cmd'] = 'changed'
            return dict(normalized_args=args, approval=dict(intent, protocol='pal-shell-approval.v1',
                                                           nonce='once', expires_at=1234))

        async def review(prompt):
            self.assertIsNone(prompt.expires_at)
            self.assertIn('fixture', prompt.text)
            events.append('review')
            return Decision.APPROVED

        self.port.request.side_effect = rpc
        token = current_request.set(('turn', review))
        try:
            await self.router.run('fixture', sudo=True, turn_id='turn')
            self.assertEqual(events, ['preview_privileged', 'review', 'prepare_privileged'])
            changed = True
            with self.assertRaises(RemoteFailure) as refused:
                await self.router.run('fixture', sudo=True, turn_id='turn')
            self.assertEqual(refused.exception.code, 'approval_invalid')
            self.assertEqual(sum(method == 'approve' for method, _ in self.methods), 1)
        finally:
            current_request.reset(token)

    async def test_wrong_or_missing_machine_identity_never_prepares(self):
        for mismatch in ('other', None):
            self.methods.clear()
            self.metadata['machine_identity'] = mismatch
            with self.assertRaises(RemoteFailure) as caught:
                await self.router.run('id', sudo=True, turn_id='turn')
            self.assertEqual(caught.exception.code, 'privilege_target_mismatch')
            self.assertEqual(caught.exception.effect, 'not_started')
            self.assertNotIn('prepare_privileged', [method for method, _ in self.methods])
        self.owner.approvals.request.assert_not_called()
        self.assertFalse(self.router.operations)

    async def test_denied_approval_never_commits_or_direct_launches(self):
        with patch.object(ShellRuntime, 'run', AsyncMock()) as direct:
            for code in ('approval_rejected', 'approval_expired', 'approval_unavailable'):
                self.methods.clear()
                self.owner.approvals.request.side_effect = RemoteFailure(code, code)
                with self.assertRaises(RemoteFailure):
                    await self.router.run('id', sudo=True, turn_id='turn')
                self.assertNotIn('approve', [method for method, _ in self.methods])
                self.assertIn('cancel_prepared', [method for method, _ in self.methods])
                self.assertFalse(self.router.operations)
            direct.assert_not_called()

    async def test_unconfigured_worker_never_falls_back(self):
        self.port.resolve.side_effect = RemoteFailure('invalid_target', 'not configured')
        with patch.object(ShellRuntime, 'run', AsyncMock()) as direct:
            with self.assertRaises(RemoteFailure) as caught:
                await self.router.run('id', sudo=True, turn_id='turn')
            self.assertEqual(caught.exception.code, 'privilege_unconfigured')
            direct.assert_not_called()
            self.owner.approvals.request.assert_not_called()

    async def test_nonzero_resolution_never_runs_as_local_privilege(self):
        self.port.resolve.side_effect = None
        self.port.resolve.return_value = {**self.route, 'target': 7}
        with patch.object(ShellRuntime, 'run', AsyncMock()) as direct:
            with self.assertRaises(RemoteFailure) as caught:
                await self.router.run('id', sudo=True, turn_id='turn')
            self.assertEqual(caught.exception.code, 'privilege_unconfigured')
            direct.assert_not_called()
            self.owner.approvals.request.assert_not_called()

    async def test_privileged_pty_rejected_before_approval(self):
        with self.assertRaisesRegex(ShellRejected, 'privilege_pty_unsupported'):
            await self.router.run('id', sudo=True, tty=True)
        self.port.call.assert_not_called()
        self.owner.approvals.request.assert_not_called()

    async def test_cancellation_retires_unsigned_worker_operation(self):
        opened = asyncio.Event()
        async def await_approval(*args):
            opened.set()
            await asyncio.Event().wait()
        self.owner.approvals.request.side_effect = await_approval
        task = asyncio.create_task(self.router.run('id', sudo=True, turn_id='turn',
            delivery_context={'input_lease_id': 'lease'}))
        await asyncio.wait_for(opened.wait(), 1)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        self.assertIn('cancel_prepared', [method for method, _ in self.methods])
        self.assertNotIn('approve', [method for method, _ in self.methods])
        self.assertFalse(self.router.operations)
        self.owner.release_input_lease.assert_called_once_with('lease')

    async def test_cancellation_after_commit_starts_preserves_input_owner(self):
        entered = asyncio.Event()
        original = self.port.call.side_effect
        async def block_commit(method, params):
            if method == 'approve':
                entered.set()
                await asyncio.Event().wait()
            return await original(method, params)
        self.port.call.side_effect = block_commit
        task = asyncio.create_task(self.router.run('id', sudo=True, turn_id='turn',
            delivery_context={'input_lease_id': 'lease'}))
        await asyncio.wait_for(entered.wait(), 1)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        self.owner.release_input_lease.assert_not_called()
        self.assertTrue(self.router.operations)
        self.assertTrue(next(iter(self.router.operation_context.values()))['signed'])

    async def test_ordinary_command_keeps_normal_native_entry(self):
        with patch.object(ShellRuntime, 'run', AsyncMock(return_value={'status': 'exited'})) as direct:
            result = await self.router.run('echo ordinary', turn_id='turn')
            self.assertEqual(result['target'], 0)
            direct.assert_awaited_once()
            self.port.call.assert_not_called()
            self.owner.approvals.request.assert_not_called()

    async def test_private_direct_approval_is_refused(self):
        with self.assertRaisesRegex(ShellRejected, 'authenticated worker'):
            await ShellRuntime.run(self.router, 'id', _approval='not-a-worker-grant')

        with self.assertRaisesRegex(ShellRejected, 'authenticated worker'):
            await self.router._request('run', '/bin/sh', 'printf forbidden', '/', False,
                                       100, 0, None, approval='not-a-worker-grant')


class BuiltInLocalTargetTests(unittest.IsolatedAsyncioTestCase):
    async def test_built_in_target_zero_requires_direct_socket_and_resolves(self):
        local = Target(0, 'local', 'worker', 'pal', '/private/key', '/private/worker.sock')
        for invalid in (
            dict(target=0, name='remote', worker_id='worker', client_id='pal',
                 client_key='/private/key', socket_path='/private/worker.sock'),
            dict(target=0, name='local', worker_id='worker', client_id='pal',
                 client_key='/private/key', socket_path='/private/worker.sock', shortcut='x'),
            dict(target=0, name='local', worker_id='worker', client_id='pal',
                 client_key='/private/key', socket_path='/private/worker.sock',
                 ssh_host='remote', ssh_identity='/private/id', known_hosts='/private/hosts'),
        ):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, 'Built-in local target 0'):
                Target(**invalid)
        remote = Target(7, 'test', 'other-worker', 'pal', '/private/key', '/private/other.sock')
        hub = RemoteHub([local, remote])
        try:
            reply = await hub.call('resolve', {'target': 0})
            self.assertEqual(reply['result']['target'], 0)
            self.assertEqual(reply['result']['worker_id'], 'worker')
            by_name = await hub.call('resolve', {'target': 'local'})
            self.assertEqual(by_name['result']['target'], 0)
            quoted = await hub.call('resolve', {'target': '0'})
            self.assertEqual(quoted['error']['code'], 'invalid_target')
        finally:
            await hub.close()
        with self.assertRaisesRegex(ValueError, 'conflicts with the built-in local target'):
            RemoteHub([local, Target(7, 'local', 'other-worker', 'pal', '/key', '/other.sock')])
        hub = RemoteHub([])
        try:
            reply = await hub.call('resolve', {'target': 0})
            self.assertEqual(reply['error']['code'], 'invalid_target')
        finally:
            await hub.close()

    def test_local_worker_configuration_maps_to_built_in_target(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertIsNone(load_local_target(root))
            config = root / 'config' / 'local-worker.toml'
            config.parent.mkdir()
            config.write_text('worker_id = "local-worker"\nclient_id = "pal-main"\n'
                              'client_public_key = "' + 'a' * 64 + '"\n'
                              'socket_path = "/tmp/local-worker.sock"\n')
            target = load_local_target(root)
            self.assertEqual(target.target, 0)
            self.assertEqual(target.name, 'local')
            self.assertEqual(target.client_key, str(root / 'remote' / 'pal-main-remote.key'))
            config.write_text('worker_id = "local-worker"\n')
            with self.assertRaisesRegex(ValueError, 'requires worker_id'):
                load_local_target(root)
