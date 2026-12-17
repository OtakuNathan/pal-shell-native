"""Built-in target 0 privilege through real worker tickets, output and release."""
import asyncio
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from pal_shell_contracts import Target
from pal_shell_native.router import ShellRouter
from pal_shell_remote.hub import RemoteHub
from pal_shell_worker.protocol import RemoteError
from pal_shell_worker.worker import Worker, WorkerConfig

if not sys.platform.startswith("linux"):
    raise unittest.SkipTest("Built-in target 0 signed management is Linux-only")


class DirectPort:
    closed = False

    def __init__(self, hub):
        self.hub = hub

    async def call(self, method, params):
        reply = await self.hub.call(method, params)
        if 'error' in reply:
            error = reply['error']
            from pal_shell_contracts import RemoteFailure
            raise RemoteFailure(error['code'], error['message'], effect=error.get('effect', 'unknown'))
        return reply['result']

    async def resolve(self, target):
        return await self.call('resolve', {'target': target})

    async def request(self, target, method, params, epoch=None, *, binding=''):
        return await self.call('request', {'target': target, 'method': method, 'params': params,
                                          'runtime_epoch': epoch, 'binding': binding})

    async def list(self, refresh=False, *, target=None, wait_ready_ms=0):
        return (await self.call('list', {'refresh': refresh, 'target': target,
                                         'wait_ready_ms': wait_ready_ms}))['targets']


class BuiltinLocalPrivilegeTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory(dir='/tmp')
        self.path = Path(self.directory.name)
        key = Ed25519PrivateKey.generate()
        self.keypath = self.path / 'identity'
        self.keypath.write_text(key.private_bytes_raw().hex())
        self.keypath.chmod(0o600)
        self.socket = self.path / 'worker.sock'
        self.worker = await Worker(WorkerConfig(
            'worker', 'pal', key.public_key().public_bytes_raw().hex(), self.socket,
            management_helper='/usr/bin/true', management_actions=('shell_command',))).start()
        self.target = Target(0, 'local', 'worker', 'pal', str(self.keypath), str(self.socket))
        self.hub = RemoteHub([self.target])
        self.port = DirectPort(self.hub)
        self.owner = SimpleNamespace(closed=False, core=None, sessions={}, remote_port=self.port,
                                     require_output_delivery=False, retiring_transient_turns=set(),
                                     release_input_lease=unittest.mock.Mock(),
                                     approvals=SimpleNamespace(request=AsyncMock()))
        self.router = ShellRouter(owner=self.owner)
        self.resume = patch.object(self.router, 'resume')
        self.resume.start()

    async def asyncTearDown(self):
        await self.router.close()
        self.resume.stop()
        await self.hub.close()
        await self.worker.close()
        self.directory.cleanup()

    async def test_target_zero_privileged_result_materializes_and_releases(self):
        import pal_shell_worker.privilege as privilege
        original = self.worker._native

        async def fake_execute(worker, op):
            result = await original('run_limited', worker.config.shell, 'printf approved-root', '', False,
                                    5000, 0, 0, worker.config.output_limit)
            if result.get('output_id'):
                worker.native_owners[result['output_id']] = op.operation_id
            snapshot = worker._snapshot(result)
            if result['output_id'] in worker.events:
                worker.events[result['output_id']]['result']['execution_id'] = op.operation_id
            worker._finish(op, snapshot)

        status = {'ok': True, 'allowed_actions': ['shell_command'], 'stdin_version': 1}
        with patch.object(privilege, 'management_status', AsyncMock(return_value=status)), \
             patch.object(privilege, 'trusted_executable', side_effect=lambda path: path == '/usr/bin/true'), \
             patch.object(privilege, 'execute_management', side_effect=fake_execute):
            async def approve(turn, target, args, grant):
                self.assertEqual((turn, target), ('turn', 0))
                self.assertEqual(args['cmd'], 'id')
            self.owner.approvals.request.side_effect = approve
            result = await self.router.run('id', sudo=True, turn_id='turn')
        self.assertEqual(result['target'], 0)
        self.assertEqual(result['target_name'], 'local')
        self.assertEqual(result['status'], 'exited')
        self.assertIn('approved-root', result['stdout'])
        self.assertTrue(result.get('operation_id'))
        await self.router.release_output(result)
        self.assertFalse(self.router.operations)
        self.assertFalse(self.router.tickets)

    async def test_target_zero_without_worker_config_refuses(self):
        hub = RemoteHub([])
        port = DirectPort(hub)
        owner = SimpleNamespace(closed=False, core=None, sessions={}, remote_port=port,
                                require_output_delivery=False, retiring_transient_turns=set(),
                                release_input_lease=unittest.mock.Mock(),
                                approvals=SimpleNamespace(request=AsyncMock()))
        router = ShellRouter(owner=owner)
        router.resume = lambda: None
        try:
            with self.assertRaises(Exception) as caught:
                await router.run('id', sudo=True, turn_id='turn')
            self.assertEqual(getattr(caught.exception, 'code', ''), 'privilege_unconfigured')
        finally:
            await router.close()
            await hub.close()
