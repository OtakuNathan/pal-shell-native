"""Local privilege reuses the existing authenticated worker, without invoking sudo."""
import asyncio
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

from pal_shell_native.adapter import ShellRuntime, ShellRejected
from pal_shell_native.router import ShellRouter
from pal_shell_contracts import RemoteFailure, Target
from pal_shell_remote.hub import RemoteHub


class LocalApprovalTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.route = {'target': 7, 'target_name': 'same-machine-worker',
                      'binding': 'exact-config', 'worker_id': 'worker'}
        self.metadata = {'runtime_epoch': 'epoch', 'worker_id': 'worker',
                         'machine_identity': 'machine', 'privilege_gate_version': 1,
                         'platform': 'Linux', 'stdin_version': 1,
                         'privilege': {'stdin_version': 1}}
        self.grant = {'operation_id': 'operation', 'worker_id': 'worker',
                      'runtime_epoch': 'epoch', 'expires_at': 1000}
        self.methods = []
        self.result = {'target': 7, 'session_id': 0, 'output_id': 'output',
                       'status': 'exited', 'returncode': 0}

        async def call(method, params):
            self.methods.append((method, params))
            if method == 'resolve_local_privilege':
                return dict(self.route)
            if method == 'identity':
                return {'machine_identity': 'machine'}
            if method == 'approve':
                return {'state': 'complete', 'result': self.result}
            if method in {'restore_execution', 'cancel_prepared'}:
                return {}
            self.fail(f'unexpected method {method}')

        async def request(target, method, params, epoch, *, binding=''):
            self.assertEqual(target, 7)
            self.assertEqual(binding, 'exact-config')
            self.methods.append((method, params))
            if method == 'metadata':
                return dict(self.metadata)
            if method == 'prepare_privileged':
                return {'approval': {**self.grant, 'operation_id': params['operation_id']},
                        'normalized_args': {k: v for k, v in params.items()
                                            if k not in {'operation_id', '_hold_output'}}}
            self.fail(f'unexpected request {method}')

        self.port = SimpleNamespace(call=AsyncMock(side_effect=call),
                                    request=AsyncMock(side_effect=request))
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
                self.assertEqual((turn, target), ('turn', 7))
                self.assertEqual(args['cmd'], command)
                self.assertEqual(args['cwd'], str(Path.home()))
                self.assertEqual(args['stdin'], data)
                self.assertNotIn('approve', [method for method, _ in self.methods])
            self.owner.approvals.request.side_effect = approve
            result = await self.router.run(command, sudo=True, cwd='~', stdin=data, turn_id='turn')
            self.assertEqual(result['target'], 7)
            self.assertEqual(result['target_name'], 'same-machine-worker')
            self.assertEqual([method for method, _ in self.methods],
                             ['resolve_local_privilege', 'restore_execution', 'metadata',
                              'identity', 'prepare_privileged', 'approve'])
            direct.assert_not_called()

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
        self.port.call.side_effect = RemoteFailure('privilege_unconfigured', 'not installed')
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


class LocalPrivilegeConfigTests(unittest.IsolatedAsyncioTestCase):
    async def test_requires_explicit_direct_socket_target(self):
        target = Target(7, 'local', 'worker', 'pal', '/private/key', '/private/worker.sock')
        for selection in (False, 0, 8, '7'):
            with self.subTest(selection=selection), self.assertRaises(ValueError):
                RemoteHub([target], local_privilege_target=selection)
        ssh = Target(7, 'remote', 'worker', 'pal', '/private/key', '/private/worker.sock',
                     ssh_host='remote', ssh_identity='/private/id', known_hosts='/private/hosts')
        with self.assertRaisesRegex(ValueError, 'direct local Unix'):
            RemoteHub([ssh], local_privilege_target=7)
        hub = RemoteHub([target], local_privilege_target=7)
        try:
            reply = await hub.call('resolve_local_privilege', {})
            self.assertEqual(reply['result']['target'], 7)
            self.assertEqual(reply['result']['worker_id'], 'worker')
        finally:
            await hub.close()
        hub = RemoteHub([])
        try:
            self.assertEqual((await hub.call('resolve_local_privilege', {}))['error']['code'],
                             'privilege_unconfigured')
        finally:
            await hub.close()
