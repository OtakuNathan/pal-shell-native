"""Real native/RPC service acceptance without Pal, SSH, or privileged actions."""
import asyncio
import os
import sys
from pathlib import Path
import tempfile
import unittest
from uuid import uuid4
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from pal_shell_worker.client import Connection
from pal_shell_worker.worker import Worker, WorkerConfig
from pal_shell_worker.protocol import RemoteError


class RemoteTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)
        self.key = Ed25519PrivateKey.generate()
        shell = '/bin/bash'
        if sys.platform == 'darwin' and os.getenv('PAL_TEST_FORK') == '1':
            shell = os.environ['PAL_SHELL_BASH_ROOT'] + '/bash'
        self.worker = Worker(WorkerConfig('test-worker', 'test-client', self.key.public_key().public_bytes_raw().hex(), self.path/'worker.sock', shell=shell, output_limit=4096, retained_limit=8192))
        await self.worker.start()
        from unittest.mock import AsyncMock, patch
        self.management_probe = patch('pal_shell_worker.privilege.management_status', new=AsyncMock(return_value={'ok':True,'allowed_actions':['shutdown'], 'shutdown_schedule_version': 1}))
        self.management_probe.start()
        self.addCleanup(self.management_probe.stop)
        # /usr/bin/true stands in for the signed helper in these protocol tests.
        # Hosted runners can make system paths group-writable; their permissions
        # are not the management policy under test.
        from pal_shell_worker.privilege import trusted_executable
        self.trusted_helper = patch('pal_shell_worker.privilege.trusted_executable',
            side_effect=lambda path: path == '/usr/bin/true' or trusted_executable(path))
        self.trusted_helper.start()
        self.addCleanup(self.trusted_helper.stop)
        self.clients = []
        self.client = await self.connect()

    async def connect(self, **overrides):
        args = dict(client_id='test-client', private_key=self.key, worker_id='test-worker')
        args.update(overrides)
        c = Connection(self.path/'worker.sock', **args)
        self.clients.append(c)
        return await c.connect()

    async def asyncTearDown(self):
        for c in self.clients:
            await c.close()
        await self.worker.close()
        self.directory.cleanup()

    async def submit(self, cmd, wait=0, tty=False):
        oid = uuid4().hex
        await self.client.request('submit', {'operation_id': oid, 'cmd': cmd, 'wait_ms': wait, 'tty': tty})
        return oid

    async def query(self, oid, client=None):
        return await (client or self.client).request('query', {'operation_id': oid, 'wait_ms': 5000}, timeout_ms=6000)

    @unittest.skipUnless(os.name == 'posix', 'POSIX account home')
    async def test_worker_cwd_uses_account_home_despite_private_home(self):
        import pwd
        from unittest.mock import patch

        home = Path(pwd.getpwuid(os.getuid()).pw_dir).resolve()
        with patch.dict(os.environ, HOME=str(self.path)):
            for cwd, expected in ((None, home), ('', home), ('~', home), ('~/.', home),
                                  (str(self.path), self.path.resolve()), ('.', Path.cwd())):
                with self.subTest(cwd=cwd):
                    oid = uuid4().hex
                    args = {'operation_id': oid, 'cmd': 'pwd -P', 'wait_ms': 5000}
                    if cwd is not None:
                        args['cwd'] = cwd
                    await self.client.request('submit', args)
                    result = (await self.query(oid))['result']
                    self.assertEqual(result['returncode'], 0, result)
                    chunk = await self.client.request('output', {
                        'snapshot': result['snapshot'], 'stream': 'stdout'})
                    await self.client.request('release', {'output_id': result['output_id']})
                    self.assertEqual(chunk['data'], os.fsencode(expected) + b'\n')

    @unittest.skipUnless(sys.platform.startswith('linux'), 'Linux management')
    async def test_approval_binds_explicit_tilde_to_worker_account(self):
        import pwd
        from dataclasses import replace
        from unittest.mock import AsyncMock, patch

        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true',
                                     management_actions=('shell_command',))
        status = AsyncMock(return_value={'ok': True, 'allowed_actions': ['shell_command']})
        with patch.dict(os.environ, HOME=str(self.path)), \
                patch('pal_shell_worker.privilege.management_status', status):
            prepared = await self.client.request('prepare_privileged', {
                'operation_id': uuid4().hex, 'action': 'sudo', 'target': 1,
                'cmd': 'pwd', 'cwd': '~/work', 'wait_ms': 0})
        self.assertEqual(prepared['state'], 'approval_required')
        expected = os.path.join(pwd.getpwuid(os.getuid()).pw_dir, 'work')
        normalized = prepared['normalized_args']
        self.assertEqual(normalized['cwd'], expected)
        self.assertEqual(normalized['management']['cwd'], expected)

    async def test_literal_stdin_roundtrip_replay_and_conflict(self):
        info = await self.client.request('metadata', {})
        self.assertEqual(info['stdin_version'], 1)
        for text in ('', '  中文\x00\n\r\n\"\' $HOME $(false) EOF  '):
            args = {'operation_id': uuid4().hex, 'cmd': 'cat', 'stdin': text, 'wait_ms': 5000}
            await self.client.request('submit', args)
            first = await self.query(args['operation_id'])
            self.assertEqual(first['result']['returncode'], 0, first)
            self.assertNotIn('stdin', self.worker.operations[args['operation_id']].args)
            other = await self.connect()
            await other.request('submit', args)
            self.assertEqual(await self.query(args['operation_id'], other), first)
            chunk = await other.request('output', {'snapshot': first['result']['snapshot'], 'stream': 'stdout'})
            self.assertEqual(chunk['data'], text.encode())
            with self.assertRaises(RemoteError) as conflict:
                await other.request('submit', {**args, 'stdin': text + 'changed'})
            self.assertEqual(conflict.exception.code, 'operation_conflict')
            await self.client.request('release', {'output_id': first['result']['output_id']})
            await other.request('submit', args)
            self.assertEqual(await self.query(args['operation_id'], other), first)
            self.assertFalse(self.worker.outputs)

    async def test_stdin_is_released_while_child_keeps_its_input(self):
        import shlex
        gate = self.path / 'read-input'
        args = {'operation_id': uuid4().hex,
                'cmd': f'while [ ! -f {shlex.quote(str(gate))} ]; do sleep .01; done; wc -c',
                'stdin': 'x' * 900000, 'wait_ms': 0}
        await self.client.request('submit', args)
        initial = await self.query(args['operation_id'])
        self.assertEqual(initial['result']['status'], 'running')
        self.assertNotIn('stdin', self.worker.operations[args['operation_id']].args)
        await self.client.request('submit', args)
        self.assertEqual(await self.query(args['operation_id']), initial)
        with self.assertRaises(RemoteError) as changed:
            await self.client.request('submit', {**args, 'stdin': 'changed'})
        self.assertEqual(changed.exception.code, 'operation_conflict')
        gate.touch()
        read = uuid4().hex
        await self.client.request('session', {'operation_id': read, 'session_id': initial['result']['session_id'],
                                            'action': 'read', 'wait_ms': 5000})
        final = (await self.query(read))['result']
        self.assertEqual(final['returncode'], 0, final)
        chunk = await self.client.request('output', {'snapshot': final['snapshot'], 'stream': 'stdout'})
        self.assertEqual(int(chunk['data']), len(args['stdin']))
        await self.client.request('release', {'output_id': final['output_id']})

    async def test_stdin_does_not_accumulate_in_completed_journal_entries(self):
        for i in range(12):
            oid = uuid4().hex
            await self.client.request('submit', {'operation_id': oid, 'cmd': 'true',
                                                'stdin': str(i).ljust(900000, 'x'), 'wait_ms': 5000})
            result = (await self.query(oid))['result']
            self.assertEqual(result['returncode'], 0)
            await self.client.request('release', {'output_id': result['output_id']})
        self.assertFalse(self.worker.outputs)
        self.assertFalse(self.worker.reservations)
        self.assertEqual(len(self.worker.operations), 12)
        self.assertFalse(any('stdin' in op.args for op in self.worker.operations.values()))

    async def test_rejected_and_unknown_requests_release_stdin_without_allowing_replay(self):
        from unittest.mock import patch, AsyncMock
        for error in (RemoteError('test_rejection', 'Not started'), RuntimeError('unknown native outcome')):
            with self.subTest(error=type(error).__name__):
                args = {'operation_id': uuid4().hex, 'cmd': 'true', 'stdin': 'x' * 300000}
                with patch.object(self.worker, '_native', AsyncMock(side_effect=error)) as launch:
                    await self.client.request('submit', args)
                    first = await self.query(args['operation_id'])
                    self.assertEqual(first['state'], 'failed')
                    self.assertNotIn('stdin', self.worker.operations[args['operation_id']].args)
                    await self.client.request('submit', args)
                    self.assertEqual(await self.query(args['operation_id']), first)
                    self.assertEqual(launch.await_count, 1)

    async def test_admission_failure_releases_stdin_without_launching(self):
        from unittest.mock import patch, AsyncMock
        args = {'operation_id': uuid4().hex, 'cmd': 'true', 'stdin': 'x' * 300000}
        self.worker.draining = True
        with patch.object(self.worker, '_native', AsyncMock()) as launch:
            first = await self.client.request('submit', args)
            self.assertEqual(first['error']['code'], 'worker_draining')
            self.assertNotIn('stdin', self.worker.operations[args['operation_id']].args)
            self.worker.draining = False
            self.assertEqual(await self.client.request('submit', args), first)
            launch.assert_not_awaited()

    async def test_large_stdin_and_invalid_or_unsupported_input(self):
        from unittest.mock import patch
        import _pal_shell_runtime as native
        args = {'operation_id': uuid4().hex, 'cmd': 'wc -c', 'stdin': 'x' * 300000, 'wait_ms': 5000}
        await self.client.request('submit', args)
        result = (await self.query(args['operation_id']))['result']
        chunk = await self.client.request('output', {'snapshot': result['snapshot'], 'stream': 'stdout'})
        self.assertEqual(int(chunk['data']), 300000)
        await self.client.request('release', {'output_id': result['output_id']})
        for extra, code in [({'stdin': '', 'tty': True}, 'stdin_pty_conflict'), ({'stdin': 3}, 'invalid_stdin')]:
            oid = uuid4().hex
            with self.assertRaises(RemoteError) as rejected:
                await self.client.request('submit', {'operation_id': oid, 'cmd': 'true', **extra})
            self.assertEqual(rejected.exception.code, code)
            self.assertNotIn(oid, self.worker.operations)
        with patch.object(native, 'STDIN_VERSION', 0):
            with self.assertRaises(RemoteError) as rejected:
                await self.client.request('submit', {'operation_id': uuid4().hex, 'cmd': 'true', 'stdin': ''})
            self.assertEqual(rejected.exception.code, 'stdin_unsupported')
            oid = await self.submit('true', wait=5000)
            self.assertEqual((await self.query(oid))['result']['returncode'], 0)

    @unittest.skipUnless(__import__('sys').platform.startswith('linux'), 'Linux management')
    async def test_privileged_preparation_accepts_builtin_target_zero(self):
        from dataclasses import replace
        from unittest.mock import patch, AsyncMock
        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true',
                                     management_actions=('apt_update',))
        status = {'ok': True, 'allowed_actions': ['apt_update'], 'stdin_version': 1}
        args = {'operation_id': uuid4().hex, 'action': 'sudo', 'target': 0,
                'cmd': 'apt update', 'wait_ms': 0}
        with patch('pal_shell_worker.privilege.management_status', AsyncMock(return_value=status)):
            prepared = await self.client.request('prepare_privileged', args)
            # Preview is a read. Even after a long review, no nonce or
            # worker operation may exist before explicit preparation.
            import time
            preview_args = dict(args, operation_id=uuid4().hex)
            preview = await self.client.request('preview_privileged', preview_args)
            intent = preview['intent']
            self.assertNotIn('expires_at', intent)
            self.assertNotIn('nonce', intent)
            self.assertNotIn(preview_args['operation_id'], self.worker.operations)
            for key in ('worker_id', 'runtime_epoch', 'fingerprint', 'operation_id'):
                with self.assertRaises(RemoteError) as refused:
                    await self.client.request('prepare_privileged', dict(preview_args,
                        expected_intent=dict(intent, **{key: 'changed'})))
                self.assertEqual(refused.exception.code, 'approval_invalid')
            self.assertNotIn(preview_args['operation_id'], self.worker.operations)
            approved = dict(preview_args, expected_intent=intent)
            later = time.time() + 3600
            with patch('pal_shell_worker.privilege.time.time', return_value=later):
                response = await self.client.request('prepare_privileged', approved)
            self.assertEqual(response['approval']['expires_at'], later + 60)
            self.assertEqual(response['normalized_args'], preview['normalized_args'])
            with self.assertRaises(RemoteError):
                await self.client.request('prepare_privileged', approved)
            self.worker.operations.pop(preview_args['operation_id'])
        self.assertEqual(prepared['approval']['target'], 0)
        self.worker.operations.pop(args['operation_id'], None)

    @unittest.skipUnless(__import__('sys').platform.startswith('linux'), 'Linux management')
    async def test_privileged_stdin_capability_signature_and_launcher(self):
        import base64
        import json
        from dataclasses import replace
        from unittest.mock import patch, AsyncMock
        from pal_shell_worker.protocol import canonical
        from pal_shell_worker.management_helper import verify
        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true',
                                     management_actions=('shell_command',))
        args = {'operation_id': uuid4().hex, 'action': 'sudo', 'target': 1,
                'cmd': 'cat', 'stdin': '中文\x00\n$HOME EOF', 'wait_ms': 5000}
        status = {'ok': True, 'allowed_actions': ['shell_command']}
        with patch('pal_shell_worker.privilege.management_status', AsyncMock(return_value=status)):
            with self.assertRaises(RemoteError) as old:
                await self.client.request('prepare_privileged', args)
            self.assertEqual(old.exception.code, 'stdin_unsupported')
            self.assertNotIn(args['operation_id'], self.worker.operations)
        status['stdin_version'] = 1
        with patch('pal_shell_worker.privilege.management_status', AsyncMock(return_value=status)):
            prepared = await self.client.request('prepare_privileged', args)
            self.assertEqual(self.worker.operations[args['operation_id']].args['stdin'], args['stdin'])
            with self.assertRaises(RemoteError) as changed:
                await self.client.request('prepare_privileged', {**args, 'stdin': 'changed'})
            self.assertEqual(changed.exception.code, 'operation_conflict')
            with self.assertRaises(RemoteError) as large:
                await self.client.request('prepare_privileged', {**args, 'operation_id': uuid4().hex, 'stdin': 'x' * 65536})
            self.assertEqual(large.exception.code, 'privilege_command_unsupported')
            original = self.worker._native
            launches = []
            async def harmless(method, *launch):
                launches.append((method, launch))
                self.assertEqual(method, 'run_limited_authorized_with_stdin')
                self.assertNotIn('printf', launch[1])
                envelope = json.loads(base64.b64decode(launch[-1]))
                verify({'client_public_key': self.key.public_key().public_bytes_raw().hex(),
                        'client_id': 'test-client', 'worker_id': 'test-worker', 'target': 1,
                        'allowed_actions': ['shell_command']}, envelope)
                return await original('run_limited_with_stdin', '/bin/sh', 'cat', '', False,
                                      5000, 0, 0, 4096, envelope['args']['stdin'])
            with patch.object(self.worker, '_native', side_effect=harmless):
                signature = self.key.sign(canonical(prepared['approval'])).hex()
                await self.client.request('commit_privileged', {'operation_id': args['operation_id'], 'signature': signature})
                result = (await self.query(args['operation_id']))['result']
                self.assertNotIn('stdin', self.worker.operations[args['operation_id']].args)
                await self.client.request('commit_privileged', {'operation_id': args['operation_id'], 'signature': signature})
                replay = await self.client.request('prepare_privileged', args)
                self.assertEqual(replay['approval'], prepared['approval'])
                self.assertEqual(replay['normalized_args']['stdin'], args['stdin'])
                self.assertNotIn('stdin', self.worker.operations[args['operation_id']].args)
            self.assertEqual(len(launches), 1)
            chunk = await self.client.request('output', {'snapshot': result['snapshot'], 'stream': 'stdout'})
            self.assertEqual(chunk['data'], args['stdin'].encode())
            expired = {**args, 'operation_id': uuid4().hex}
            await self.client.request('prepare_privileged', expired)
            self.worker.operations[expired['operation_id']].expires_at = 0
            rejected = await self.client.request('commit_privileged', {'operation_id': expired['operation_id']})
            self.assertEqual(rejected['error']['code'], 'approval_expired')
            self.assertNotIn('stdin', self.worker.operations[expired['operation_id']].args)

    @unittest.skipUnless(__import__('sys').platform.startswith('linux'), 'Linux management')
    async def test_general_privilege_requires_worker_and_installed_policy(self):
        from dataclasses import replace
        from unittest.mock import patch, AsyncMock
        args = {'operation_id': uuid4().hex, 'action': 'sudo', 'target': 1,
                'cmd': 'pacman -S --noconfirm cmake', 'cwd': '/var/tmp', 'wait_ms': 0}
        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true',
                                     management_actions=('apt_update', 'apt_install'))
        with self.assertRaises(RemoteError) as denied:
            await self.client.request('prepare_privileged', args)
        self.assertEqual(denied.exception.code, 'management_unavailable')
        self.assertNotIn(args['operation_id'], self.worker.operations)
        self.worker.config = replace(self.worker.config, management_actions=('shell_command',))
        with self.assertRaises(RemoteError):
            await self.client.request('prepare_privileged', args)
        with patch('pal_shell_worker.privilege.management_status',
                   AsyncMock(return_value={'ok': True, 'allowed_actions': ['shell_command']})):
            prepared = await self.client.request('prepare_privileged', args)
            large = {**args, 'operation_id': uuid4().hex, 'cmd': '#' * 32768}
            with self.assertRaises(RemoteError) as oversized:
                await self.client.request('prepare_privileged', large)
            self.assertEqual(oversized.exception.code, 'privilege_command_unsupported')
            self.assertNotIn(large['operation_id'], self.worker.operations)
        self.assertEqual(prepared['state'], 'approval_required')
        self.assertEqual(prepared['normalized_args']['management'],
            {'action': 'shell_command', 'cmd': args['cmd'], 'cwd': '/var/tmp'})
        self.assertFalse(self.worker.reservations)
        with self.assertRaises(RemoteError) as invalid:
            await self.client.request('commit_privileged', {'operation_id': args['operation_id'],
                                                          'signature': '00'*64})
        self.assertEqual(invalid.exception.code, 'approval_invalid')
        self.assertEqual(self.worker.operations[args['operation_id']].state, 'approval_required')

    async def test_session_extension_receipt_is_idempotent_and_watch_is_one_shot(self):
        oid = uuid4().hex
        await self.client.request('submit', {'operation_id': oid, 'cmd': 'sleep 5', 'wait_ms': 0, 'timeout_ms': 2000})
        initial = (await self.query(oid))['result']
        sid = initial['session_id']
        request = {'operation_id': uuid4().hex, 'session_id': sid, 'action': 'watch',
                   'wait_ms': 20, 'extend_by_ms': 1000}
        await self.client.request('session', request)
        first = await self.query(request['operation_id'])
        await self.client.request('session', request)
        repeated = await self.query(request['operation_id'])
        self.assertEqual(first, repeated)
        self.assertEqual(first['result']['remaining_ms'] + first['result']['elapsed_ms'], 3000)
        events = await self.client.request('events', {'after': 0, 'wait_ms': 1000})
        self.assertEqual(len(events['events']), 1)
        self.assertEqual(events['events'][0]['result']['event_kind'], 'wait_expired')
        quiet = {'operation_id': uuid4().hex, 'session_id': sid, 'action': 'unwatch'}
        await self.client.request('session', quiet)
        result = (await self.query(quiet['operation_id']))['result']
        self.assertFalse(result['watching'])
        self.assertEqual(result['status'], 'running')
        self.assertFalse((await self.client.request('events', {'after': 0, 'wait_ms': 0}))['events'])

    async def test_observe_does_not_allocate_operations_or_change_attention(self):
        from dataclasses import replace
        self.worker.config = replace(self.worker.config, operation_limit=1)
        oid = await self.submit('sleep 30')
        initial = (await self.query(oid))['result']
        before = dict(self.worker.operations)
        metadata = await self.client.request('metadata', {})
        self.assertIn('observe', metadata['observation_methods'])
        for _ in range(50):
            snapshot = await self.client.request('observe', {'session_id': initial['session_id']})
            self.assertEqual(snapshot['status'], 'running')
            self.assertEqual(snapshot['watch_generation'], initial['watch_generation'])
            self.assertEqual(snapshot['watching'], initial['watching'])
        self.assertEqual(self.worker.operations, before)
        with self.assertRaises(RemoteError):
            await self.client.request('observe', {'session_id': initial['session_id'], 'wait_ms': 1000})
        self.assertEqual(self.worker.operations, before)

    async def test_disconnect_and_deduplicate(self):
        file = self.path/'count'
        gate = self.path/'finish'
        args = {'operation_id': uuid4().hex,
                'cmd': f'echo x >> {file}; while [ ! -f {gate} ]; do sleep .01; done; printf done',
                'wait_ms': 0}
        await self.client.request('submit', args)
        await self.client.close()
        other = await self.connect(epoch=self.worker.epoch)
        await other.request('submit', args)
        result = await self.query(args['operation_id'], other)
        # query recovers the original operation snapshot; it does not wait for
        # the process to exit. Keep the process alive until after reconnection.
        self.assertEqual(result['result']['status'], 'running')
        gate.touch()
        read = uuid4().hex
        await other.request('session', {'operation_id': read, 'session_id': result['result']['session_id'],
                                        'action': 'read', 'wait_ms': 5000})
        result = await self.query(read, other)
        self.assertEqual(result['result']['status'], 'exited')
        self.assertEqual(file.read_text(), 'x\n')
        chunk = await other.request('output', {'snapshot': result['result']['snapshot'], 'stream': 'stdout'})
        self.assertEqual(chunk['data'], b'done')
        with self.assertRaises(RemoteError) as error:
            await other.request('submit', {**args, 'cmd': 'false'})
        self.assertEqual(error.exception.code, 'operation_conflict')

    async def test_pty_and_completion(self):
        oid = await self.submit('read x; printf "got:%s" "$x"', tty=True)
        result = await self.query(oid)
        sid = result['result']['session_id']
        write = uuid4().hex
        await self.client.request('session', {'operation_id': write, 'session_id': sid, 'action': 'write', 'text': 'hello\n'})
        await self.query(write)
        control = uuid4().hex
        await self.client.request('session', {'operation_id': control, 'session_id': sid, 'action': 'read', 'wait_ms': 5000})
        terminal = (await self.query(control))['result']
        self.assertEqual(terminal['status'], 'exited')
        output = await self.client.request('output', {'snapshot': terminal['snapshot'], 'stream': 'stdout'})
        self.assertIn(b'got:hello', output['data'])

    @unittest.skipUnless(os.environ.get('PAL_TEST_FORK') == '1', 'embedded Bash only')
    async def test_capped_worker_reuses_template_and_isolates_jobs(self):
        parents, jobs = set(), set()
        if sys.platform == 'darwin':
            cmd = 'ps -p "$PPID" -o ppid=; echo "$$ ${LEAK-none}"; export LEAK=1'
        else:
            cmd = 'echo "$PPID $$ ${LEAK-none}"; export LEAK=1; grep NoNewPrivs /proc/$$/status'
        for tty in (False, True, False):
            oid = uuid4().hex
            await self.client.request('submit', {
                'operation_id': oid, 'tty': tty, 'wait_ms': 3000,
                'cmd': cmd
            })
            result = (await self.query(oid))['result']
            self.assertEqual(result['returncode'], 0, result)
            chunk = await self.client.request('output', {'snapshot': result['snapshot'], 'stream': 'stdout'})
            parent, job, value, *flags = chunk['data'].split()
            self.assertEqual(value, b'none')
            if sys.platform != 'darwin':
                self.assertEqual(flags, [b'NoNewPrivs:', b'1'])
            self.assertNotEqual(int(parent), os.getpid())
            parents.add(parent)
            jobs.add(job)
            await self.client.request('release', {'output_id': result['output_id']})
        self.assertEqual((len(parents), len(jobs)), (1, 3))

    async def test_output_quota_and_release_retry(self):
        oid = await self.submit('yes abcdef', 1000)
        result = (await self.query(oid))['result']
        self.assertEqual(result['status'], 'failed')
        self.assertTrue(result['truncated'])
        self.assertLessEqual(result['stdout_total'] + result['stderr_total'], 4096)
        self.assertEqual(Path(self.worker.outputs[result['output_id']]['event']['stdout_path']).stat().st_size, 4096)
        await self.client.request('release', {'output_id': result['output_id']})
        await self.client.request('release', {'output_id': result['output_id']})
        self.assertFalse(self.worker.reservations)

    async def test_wrong_identity_and_epoch(self):
        with self.assertRaises(RemoteError):
            await self.connect(private_key=Ed25519PrivateKey.generate())
        with self.assertRaises(RemoteError) as error:
            await self.connect(epoch='old')
        self.assertEqual(error.exception.code, 'runtime_changed')

    async def test_forged_snapshot(self):
        oid = await self.submit('printf ok', 1000)
        result = (await self.query(oid))['result']
        with self.assertRaises(RemoteError):
            await self.client.request('output', {'snapshot': result['snapshot'][:-2]+'xx', 'stream': 'stdout'})

    @unittest.skipUnless(__import__('sys').platform.startswith('linux'), 'Linux scheduled shutdown')
    async def test_shutdown_requires_upgraded_helper_before_approval(self):
        from dataclasses import replace
        from unittest.mock import AsyncMock, patch
        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true', management_actions=('shutdown',))
        args = {'operation_id': uuid4().hex, 'action': 'shutdown', 'target': 1,
                'protected_machine_id': 'different-client-machine'}
        with patch('pal_shell_worker.privilege.management_status', AsyncMock(return_value={
                'ok': True, 'allowed_actions': ['shutdown']})):
            with self.assertRaises(RemoteError) as rejected:
                await self.client.request('prepare_privileged', args)
        self.assertEqual(rejected.exception.code, 'management_upgrade_required')
        self.assertNotIn(args['operation_id'], self.worker.operations)
        self.assertFalse(self.worker.draining)

    @unittest.skipUnless(__import__('sys').platform.startswith('linux'), 'Linux scheduled shutdown')
    async def test_shutdown_acceptance_follows_helper_receipt_and_never_replays(self):
        from dataclasses import replace
        from types import SimpleNamespace
        from unittest.mock import AsyncMock, patch
        from pal_shell_worker.protocol import canonical
        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true', management_actions=('shutdown',))
        for code in (0, 1):
            self.worker.draining = False
            oid = uuid4().hex
            prepared = await self.client.request('prepare_privileged', {
                'operation_id': oid, 'action': 'shutdown', 'target': 1,
                'protected_machine_id': 'different-client-machine'})
            commit = {'operation_id': oid, 'signature': self.key.sign(canonical(prepared['approval'])).hex()}
            with patch('pal_shell_worker.privilege.asyncio.create_subprocess_exec',
                       AsyncMock(return_value=SimpleNamespace(wait=AsyncMock(return_value=code)))) as launch:
                await self.client.request('commit_privileged', commit)
                receipt = await self.query(oid)
                await self.client.request('commit_privileged', commit)
                launch.assert_awaited_once()
            self.assertTrue(self.worker.draining)
            if code == 0:
                self.assertEqual(receipt['result']['status'], 'accepted')
                self.assertTrue(receipt['result']['shutdown_initiated'])
                self.assertEqual(receipt['result']['power_state'], 'unconfirmed')
            else:
                self.assertEqual(receipt['error']['effect'], 'unknown')
                self.assertEqual(receipt['error']['code'], 'shutdown_unconfirmed')

    async def test_shutdown_requires_bound_grant_and_refuses_busy(self):
        from dataclasses import replace
        from pal_shell_worker.protocol import canonical
        self.worker.config = replace(self.worker.config, shutdown_argv=('/usr/bin/true',), management_helper='/usr/bin/true', management_actions=('shutdown',))
        args = {'operation_id': uuid4().hex, 'action': 'shutdown', 'target': 1, 'protected_machine_id': 'different-client-machine'}
        prepared = await self.client.request('prepare_privileged', args)
        waiting = await asyncio.wait_for(self.query(args['operation_id']), 1)
        self.assertEqual(waiting['state'], 'approval_required')
        with self.assertRaises(RemoteError):
            await self.client.request('commit_privileged', {'operation_id': args['operation_id'], 'signature': '00'*64})
        grant = prepared['approval']
        mutated = {**grant, 'target': 2}
        with self.assertRaises(RemoteError):
            await self.client.request('commit_privileged', {'operation_id': args['operation_id'], 'signature': self.key.sign(canonical(mutated)).hex()})
        running = await self.submit('sleep 10')
        await self.query(running)
        request = {'operation_id': args['operation_id'], 'signature': self.key.sign(canonical(grant)).hex()}
        await self.client.request('commit_privileged', request)
        outcome = await self.query(args['operation_id'])
        self.assertEqual(outcome['error']['code'], 'target_busy')
        self.assertFalse(self.worker.draining)
        self.assertEqual((await self.client.request('commit_privileged', request))['state'], 'failed')

    async def test_shutdown_cannot_alias_client_host(self):
        from dataclasses import replace
        self.worker.config = replace(self.worker.config, shutdown_argv=('/usr/bin/true',), management_helper='/usr/bin/true', management_actions=('shutdown',))
        with self.assertRaises(RemoteError) as error:
            await self.client.request('prepare_privileged', {'operation_id': uuid4().hex, 'action': 'shutdown',
                'target': 9, 'protected_machine_id': self.worker.info['machine_identity']})
        self.assertEqual(error.exception.code, 'protected_host')

    async def test_expired_approval_never_starts_shutdown(self):
        from dataclasses import replace
        from pal_shell_worker.protocol import canonical
        self.worker.config = replace(self.worker.config, shutdown_argv=('/usr/bin/true',), management_helper='/usr/bin/true', management_actions=('shutdown',))
        args = {'operation_id': uuid4().hex, 'action': 'shutdown', 'target': 1, 'protected_machine_id': 'other'}
        prepared = await self.client.request('prepare_privileged', args)
        self.worker.operations[args['operation_id']].expires_at = 0
        response = await self.client.request('commit_privileged', {'operation_id': args['operation_id'],
            'signature': self.key.sign(canonical(prepared['approval'])).hex()})
        self.assertEqual(response['error']['code'], 'approval_expired')
        self.assertFalse(self.worker.draining)

    async def test_release_running_output_is_rejected(self):
        op = await self.submit('sleep 10')
        result = (await self.query(op))['result']
        with self.assertRaises(RemoteError):
            await self.client.request('release', {'output_id': result['output_id']})
        self.assertTrue(self.worker.reservations)

    async def test_transport_cancellation_drains_without_killing_session(self):
        oid = await self.submit('sleep 0.2; printf still-here')
        initial = (await self.query(oid))['result']
        task = asyncio.create_task(self.client.request('events', {'after': 0, 'wait_ms': 30000}))
        await asyncio.sleep(.01)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        await self.client.close()
        self.client = await self.connect(epoch=self.worker.epoch)
        control = uuid4().hex
        await self.client.request('session', {'operation_id': control, 'session_id': initial['session_id'], 'wait_ms': 5000})
        result = (await self.query(control))['result']
        self.assertEqual(result['status'], 'exited')

    async def test_rpc_closed_fd_and_timeout_are_errors_not_process_crashes(self):
        import socket
        import _pal_shell_rpc as rpc
        first, second = socket.socketpair()
        try:
            with self.assertRaises(RuntimeError):
                await asyncio.to_thread(rpc.exchange, first.fileno(), rpc.pack(b'payload'), 10)
            second.close()
            with self.assertRaises(RuntimeError):
                await asyncio.to_thread(rpc.exchange, first.fileno(), rpc.pack(b'payload'), 100)
        finally:
            first.close()
            second.close()

    async def test_authentication_grant_is_single_use_and_never_a_password(self):
        from pal_shell_worker.privilege import approval_payload, consume_authentication
        from pal_shell_worker.protocol import canonical
        import time
        params = {'action': 'sudo', 'target': 1, 'cmd': 'printf approved', 'cwd': '', 'wait_ms': 0}
        op, _ = self.worker._record(uuid4().hex, 'privileged', params)
        op.nonce, op.expires_at = 'nonce', time.time()+60
        grant = approval_payload(self.worker, op)
        signed = {'approval': grant, 'signature': self.key.sign(canonical(grant)).hex()}
        with self.assertRaises(RemoteError):
            consume_authentication(self.worker, signed)
        op.auth_available = True  # Commit, not record creation, enables consumption.
        result = consume_authentication(self.worker, signed)
        self.assertEqual(result, {'authorized': True})
        with self.assertRaises(RemoteError):
            consume_authentication(self.worker, signed)
        op.auth_consumed = False
        op.auth_available = True
        self.worker._finish(op, {'status':'exited'})  # No spare grant survives process exit.
        with self.assertRaises(RemoteError):
            consume_authentication(self.worker, signed)

    @unittest.skipUnless(__import__('sys').platform.startswith('linux'), 'Linux management')
    async def test_async_privilege_grant_survives_snapshot_but_not_process_exit(self):
        from dataclasses import replace
        from unittest.mock import patch, AsyncMock
        from pal_shell_worker.privilege import consume_authentication
        from pal_shell_worker.protocol import canonical, TERMINAL
        import shlex
        self.worker.config = replace(self.worker.config, management_helper='/usr/bin/true',
                                     management_actions=('apt_update',))
        original = self.worker._native
        gate = self.worker.config.socket_path.parent/'finish-privileged-test'
        async def harmless(method, *args):
            if method in {'run_limited_authorized', 'run_limited_authorized_with_stdin'}:
                args = list(args)
                args[1] = 'while [ ! -f ' + shlex.quote(str(gate)) + ' ]; do sleep .01; done'
            return await original(method, *args)
        self.worker._native = harmless  # Exercise real Runtime/session; never invoke sudo.
        with patch('pal_shell_worker.privilege.management_status',
                   AsyncMock(return_value={'ok':True,'allowed_actions':['apt_update'], 'stdin_version':1})):
            for wait, consume, stdin in ((0, True, None), (1, True, None), (0, False, None),
                                         (0, True, ''), (1, True, 'approved input'), (0, False, 'approved input')):
                gate.unlink(missing_ok=True)
                oid = uuid4().hex
                prepared = await self.client.request('prepare_privileged', {'operation_id':oid,
                    'action':'sudo','target':1,'cmd':'apt update','wait_ms':wait, 'stdin':stdin})
                signed = {'approval':prepared['approval'],
                          'signature':self.key.sign(canonical(prepared['approval'])).hex()}
                await self.client.request('commit_privileged', {'operation_id':oid,'signature':signed['signature']})
                response = await self.query(oid)
                self.assertEqual(response['state'], 'complete')
                self.assertEqual(response['result']['status'], 'running')
                self.assertNotIn('stdin', self.worker.operations[oid].args)
                with self.assertRaises(RemoteError) as renewal:
                    await self.client.request('session', {'operation_id': uuid4().hex,
                        'session_id': response['result']['session_id'], 'action': 'extend', 'extend_by_ms': 1000})
                self.assertEqual(renewal.exception.code, 'deadline_not_extendable')
                if consume:
                    self.assertEqual(consume_authentication(self.worker, signed, management=True), {'authorized':True})
                    with self.assertRaises(RemoteError):
                        consume_authentication(self.worker, signed, management=True)
                gate.touch()
                async with asyncio.timeout(3):
                    while self.worker.outputs[response['result']['output_id']]['event']['status'] not in TERMINAL:
                        await asyncio.sleep(.01)
                self.assertFalse(self.worker.operations[oid].auth_available)
                with self.assertRaises(RemoteError):
                    consume_authentication(self.worker, signed, management=True)
                await self.client.request('release', {'output_id':response['result']['output_id']})
        self.worker._native = original

    async def test_askpass_refuses_ordinary_parent_before_contacting_store(self):
        import base64
        import os
        import time
        from unittest.mock import patch
        from pal_shell_worker.askpass import authorize
        from pal_shell_worker.privilege import approval_payload
        from pal_shell_worker.protocol import canonical
        params = {'action': 'sudo', 'target': 1, 'cmd': 'printf approved'}
        op, _ = self.worker._record(uuid4().hex, 'privileged', params)
        op.nonce, op.expires_at = 'nonce', time.time()+60
        grant = approval_payload(self.worker, op)
        envelope = {'args': params, 'approval': grant, 'signature': self.key.sign(canonical(grant)).hex()}
        config = {'client_public_key': self.worker.config.client_public_key, 'worker_id': 'test-worker',
                  'client_id': 'test-client', 'privilege_helper': '/protected/helper', 'shell': '/bin/bash'}
        with patch.dict(os.environ, {'PAL_SHELL_APPROVAL': base64.urlsafe_b64encode(canonical(envelope)).decode()}):
            self.assertFalse(authorize(config))  # Parent is this user's test runner, not privileged sudo.

    async def test_metadata_reports_actual_shell(self):
        data = await self.client.request('metadata')
        self.assertEqual(data['shell']['family'], 'bash')
        self.assertEqual(data['shell']['invocation'], ['-lc'])
        self.assertIn('worker_arch', data)
        self.assertIn('available_bytes', data['memory'])

    async def test_askpass_binds_stdin_digest_to_the_protected_helper_invocation(self):
        import base64
        import os
        import time
        from types import SimpleNamespace
        from unittest.mock import patch
        from pal_shell_worker.askpass import authorize
        from pal_shell_worker.privilege import approval_payload
        from pal_shell_worker.protocol import canonical, encode
        from pal_shell_worker.input import stdin_identity
        params = {'action': 'sudo', 'target': 1, 'cmd': 'cat', 'stdin': '中文\x00$HOME'}
        op, _ = self.worker._record(uuid4().hex, 'privileged', params)
        op.nonce, op.expires_at = 'nonce', time.time() + 60
        grant = approval_payload(self.worker, op)
        envelope = {'args': params, 'approval': grant, 'signature': self.key.sign(canonical(grant)).hex()}
        config = {'client_public_key': self.worker.config.client_public_key, 'worker_id': 'test-worker',
                  'client_id': 'test-client', 'privilege_helper': '/protected/helper',
                  'shell': '/bin/bash', 'worker_socket': '/unused/socket'}
        length, digest = stdin_identity(params['stdin'])
        for actual_digest, accepted in ((digest, True), ('0' * 64, False)):
            observed = f'0 /usr/bin/sudo -A -k -- /protected/helper /bin/bash cat {length} {actual_digest}'
            with patch.dict(os.environ, {'PAL_SHELL_APPROVAL': base64.urlsafe_b64encode(canonical(envelope)).decode()}), \
                 patch('pal_shell_worker.askpass.os.getppid', return_value=123), \
                 patch('pal_shell_worker.askpass.subprocess.run', return_value=SimpleNamespace(stdout=observed.encode())), \
                 patch('pal_shell_worker.askpass.socket.socket'), \
                 patch('_pal_shell_rpc.exchange', return_value=encode({'ok': True, 'result': {'authorized': True}})) as exchange:
                self.assertEqual(authorize(config), accepted)
                self.assertEqual(exchange.call_count, int(accepted))


if __name__ == '__main__':
    unittest.main()
