"""Native target routing against real independent Runtime/RPC endpoints."""
import asyncio
from pathlib import Path
import shlex
import tempfile
import unittest
from uuid import uuid4

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
try:
    from pal_shell_worker.worker import Worker, WorkerConfig
    from pal_shell_remote.hub import RemoteHub
    from pal_shell_remote.slot import Target
except ModuleNotFoundError as exc:
    if exc.name not in {"pal_shell_worker", "_pal_shell_rpc", "pal_shell_remote"}:
        raise
    raise unittest.SkipTest("Remote integration requires the matching pal-shell-native worker build") from exc
from pal_shell_worker.protocol import RemoteError
from pal_shell_native.remote_contract import RemoteFailure
from pal_shell_native.runtime import NativeExecutionRuntime
from pal.execution import register_with_core
from shell_host import ShellHost
from pal.shared.tool_protocol import new_tool_call


class DirectPort:
    closed = False
    def __init__(self, hub):
        self.hub = hub
        self.drop_submit = False
        self.drop_release = False

    async def resolve(self, target):
        return await self.call('resolve', {'target': target})

    async def request(self, target, method, params, epoch=None, *, binding=''):
        result = await self.call('request', {'target': target, 'method': method, 'params': params, 'runtime_epoch': epoch, 'binding': binding})
        if method == 'submit' and self.drop_submit:
            self.drop_submit = False
            raise RemoteFailure('transport_lost', 'Injected lost confirmation', effect='unknown')
        if method == 'release' and self.drop_release:
            self.drop_release = False
            raise RemoteFailure('transport_lost', 'Injected lost release confirmation', effect='unknown')
        return result

    async def call(self, method, params):
        reply = await self.hub.call(method, params)
        if 'error' in reply:
            error = reply['error']
            raise RemoteFailure(error['code'], error['message'], effect=error['effect'])
        return reply['result']

    async def list(self, refresh=False, *, target=None, wait_ready_ms=0):
        return (await self.call('list', {'refresh': refresh, 'target': target, 'wait_ready_ms': wait_ready_ms}))['targets']


class RemoteRoutingTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)
        key = Ed25519PrivateKey.generate()
        keypath = self.path/'identity'
        keypath.write_text(key.private_bytes_raw().hex())
        keypath.chmod(0o600)
        self.worker = await Worker(WorkerConfig('worker', 'pal', key.public_key().public_bytes_raw().hex(), self.path/'worker.sock')).start()
        self.target = Target(1, 'test', 'worker', 'pal', str(keypath), str(self.path/'worker.sock'))
        self.hub = RemoteHub([self.target])
        self.port = DirectPort(self.hub)
        self.runtime = NativeExecutionRuntime()
        self.core = ShellHost(self.runtime)
        register_with_core(self.core.context)
        self.core.publish_module_capabilities('execution')
        from pal_shell_native.plugin import NativePlugin
        self.core.context.register_module(NativePlugin(self.path).start(None))
        self.core.publish_module_capabilities('remote')
        self.owner = self.runtime.shell_owner
        self.owner.attach_remote(self.port)

    async def asyncTearDown(self):
        await self.runtime.shutdown_async()
        self.core.close()
        await self.hub.close()
        await self.worker.close()
        self.directory.cleanup()

    async def tool(self, tool_name, **args):
        return await self.runtime.execute_tool_async(new_tool_call(name=tool_name, args=args), turn_id='origin')

    async def test_local_and_loopback_remote_share_one_watch_packet(self):
        from pal_shell_native.notification import observe
        packets = asyncio.Queue()

        async def offer(text):
            packets.put_nowait(text)
            return 1

        ids = []
        for target in (0, 1):
            run = await self.tool("run_shell", target=target, cmd="sleep 6", wait_ms=5)
            self.assertTrue(run.ok, run.llm_text)
            sid = run.structured["session_id"]
            ids.append(sid)
            self.owner.sessions[sid].update(resident_observation=offer,
                                            notification_route=("tg", "chan", "chat", "thread"))
            watch = await self.tool("call_tool", name="watch_shell_session", args={"session_id": sid, "wait_ms": 100})
            self.assertTrue(watch.ok, watch.llm_text)
        task = asyncio.create_task(observe(self.owner, 1))
        try:
            parts = await asyncio.wait_for(packets.get(), 4)
            self.assertEqual(len(parts), 2)
            packet = "".join(item.prefix + item.text for item in parts)
            for sid in ids:
                self.assertIn(f"session_id={sid}.", packet)
            self.assertEqual(packet.count("Suggested wait_ms=200."), 2, packet)
            self.assertTrue(packets.empty())
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    async def test_stdin_through_published_local_and_remote_tools(self):
        text = '中文\n\x00$HOME $(false) EOF'
        for target in (0, 1):
            result = await self.tool('run_shell', target=target, cmd='cat', stdin=text)
            self.assertTrue(result.ok, result.text)
            self.assertEqual(result.structured['stdout'], text)

    async def test_quoted_numeric_target_rejects_before_submission_and_explains_selectors(self):
        result = await self.tool('run_shell', target='1', cmd='printf wrong-target')
        self.assertFalse(result.ok)
        self.assertIn('JSON integer 1', result.text)
        self.assertIn('exact name "test"', result.text)
        self.assertFalse(self.owner.shell.operations)

        result = await self.tool('run_shell', target=1, cmd='printf right-target')
        self.assertTrue(result.ok, result.text)
        self.assertEqual(result.structured['stdout'], 'right-target')

    async def test_published_file_tools_share_shell_target_resolution_and_delivery(self):
        path = self.path / 'file.txt'
        path.write_text('first\nsecond\n')
        read_call = new_tool_call(name='read_file', args={'target': 'test', 'file_path': str(path), 'limit': 1})
        read = await self.runtime.execute_tool_async(read_call, turn_id='origin')
        self.assertTrue(read.ok, read.text)
        self.assertEqual(read.structured['target'], 1)
        self.runtime.commit_tool_delivery(turn_id='origin', context_delivery=read.context_delivery, result_id=read_call.call_id)
        await self.runtime.acknowledge_tool_result_async(read_call.call_id, 'origin')
        edited = await self.tool('edit_file', target='test', file_path=str(path),
            edits=[{'old_string': 'first', 'new_string': 'changed'}])
        self.assertTrue(edited.ok, edited.text)
        self.assertEqual(path.read_text(), 'changed\nsecond\n')
        hidden = await self.tool('edit_file', target=1, file_path=str(path),
            edits=[{'old_string': 'second', 'new_string': 'hidden'}])
        # Exact evidence can come from another tool. A read window is no longer a write grant.
        self.assertTrue(hidden.ok, hidden.llm_text)
        self.assertEqual(path.read_text(), 'changed\nhidden\n')
        stale = await self.tool('edit_file', target=1, file_path=str(path),
            edits=[{'old_string': 'second', 'new_string': 'outdated'}])
        self.assertFalse(stale.ok)
        self.assertEqual(path.read_text(), 'changed\nhidden\n')
        shell = await self.tool('run_shell', target='test', cmd='true')
        self.assertTrue(shell.ok, shell.text)
        self.assertIn('test (1)', shell.text)

    async def test_old_worker_rejects_stdin_before_submission_but_keeps_legacy_calls(self):
        from unittest.mock import patch
        original = self.worker.handle
        async def old_worker(method, args):
            result = await original(method, args)
            if method == 'metadata':
                result.pop('stdin_version', None)
            return result
        with patch.object(self.worker, 'handle', side_effect=old_worker):
            result = await self.tool('run_shell', target=1, cmd='true', stdin='')
            self.assertFalse(result.ok)
            self.assertIn('stdin', result.text)
            self.assertFalse(self.worker.operations)
            result = await self.tool('run_shell', target=1, cmd='printf legacy')
            self.assertTrue(result.ok, result.text)
            self.assertEqual(result.structured['stdout'], 'legacy')

    async def transient_tool(self, call, *, turn_id):
        # The plugin consumes this invocation metadata contract. Core's fork
        # and /btw lifecycle are tested by Pal, so these backend tests also run
        # against the released Core version pinned by the integration workflow.
        from unittest.mock import patch
        original_meta = self.runtime._invocation_meta

        def transient_meta(*args, **kwargs):
            return {**original_meta(*args, **kwargs), 'transient_execution': True}

        with patch.object(self.runtime, '_invocation_meta', transient_meta):
            return await self.runtime.execute_tool_async(call, turn_id=turn_id)

    async def test_transient_remote_work_is_retired_without_stopping_main_work(self):
        main = await self.tool('run_shell', target=1, cmd='sleep 30', wait_ms=1)
        self.assertTrue(main.ok, main.llm_text)
        main_sid = main.structured['session_id']
        call = new_tool_call(name='run_shell', args={'target': 1, 'cmd': 'sleep 30', 'wait_ms': 1})
        result = await self.transient_tool(call, turn_id='temporary-side')
        self.assertTrue(result.ok, result.llm_text)
        side_sid = result.structured['session_id']
        self.assertTrue(self.owner.sessions[side_sid]['transient'])
        self.assertFalse(self.owner.sessions[main_sid]['transient'])
        await asyncio.wait_for(self.owner.finish_transient_turn('temporary-side'), timeout=5)
        self.assertNotIn(side_sid, self.owner.sessions)
        self.assertNotIn(side_sid, self.owner.shell.tickets)
        self.assertIn(main_sid, self.owner.sessions)
        self.assertIn(main_sid, self.owner.shell.tickets)
        self.assertFalse(any(context.get('origin_turn') == 'temporary-side'
                             for context in self.owner.shell.operation_context.values()))

    async def test_transient_reads_preserve_main_delivery(self):
        from copy import deepcopy
        for target in (0, 1):
            for terminal in (False, True):
                with self.subTest(target=target, terminal=terminal):
                    marker = 'main-owned-output'
                    gate = self.path / f'output-ready-{target}-{terminal}'
                    # Emit only after the initial tool delivery, so that it
                    # cannot consume the output this test intends to borrow.
                    command = (f'while [ ! -f {shlex.quote(str(gate))} ]; do sleep .01; done; '
                               f'printf {marker}' + ('' if terminal else '; sleep 30'))
                    result = await self.tool('run_shell', target=target, cmd=command, wait_ms=1)
                    self.assertTrue(result.ok, result.text)
                    self.assertEqual(result.structured['status'], 'running')
                    sid = result.structured['session_id']
                    gate.touch()
                    async with asyncio.timeout(5):
                        while True:
                            snapshot = await self.owner.shell.session_snapshot(sid, wait_ms=100)
                            if (snapshot['stdout_total'] == len(marker)
                                    and snapshot['status'] == ('exited' if terminal else 'running')):
                                break
                            await asyncio.sleep(.01)
                    before = deepcopy(self.owner.sessions[sid])
                    turn_id = f'temporary-reader-{target}-{terminal}'
                    read = await self.transient_tool(new_tool_call(name='call_tool', args={
                        'name': 'read_shell_session', 'args': {'session_id': sid}}), turn_id=turn_id)
                    self.assertTrue(read.ok, read.text)
                    self.assertIn(marker, read.text)
                    await self.owner.finish_transient_turn(turn_id)
                    self.assertIn(sid, self.owner.sessions)
                    for field in ('output_offsets', 'last_observation_call', 'last_observation_turn',
                                  'terminal_delivered', 'output_failure_reported'):
                        self.assertEqual(self.owner.sessions[sid].get(field), before.get(field), field)
                    self.assertFalse(any(p.turn_id == turn_id for p in self.owner.pending.values()))
                    main = await self.tool('call_tool', name='read_shell_session', args={'session_id': sid})
                    self.assertTrue(main.ok, main.text)
                    self.assertIn(marker, main.text)
                    await asyncio.gather(*tuple(self.owner.observations.acking.values()))
                    if terminal:
                        self.assertNotIn(sid, self.owner.sessions)

    async def test_transient_output_recovery_preserves_main_reference(self):
        from unittest.mock import patch
        for target in (0, 1):
            for read_failure in (False, True):
                with self.subTest(target=target, read_failure=read_failure):
                    call = new_tool_call(name='run_shell', args={'target': target, 'cmd': 'printf retained-main-output'})
                    with patch.object(self.owner.shell, 'materialize', side_effect=OSError('injected export failure')), \
                            patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0, 0, 0)):
                        await self.runtime.execute_tool_async(call, turn_id='origin')
                    original = self.owner.pending[call.call_id]
                    self.assertEqual(original.result['session_id'], 0)
                    self.assertTrue(original.delivered and original.failure)
                    turn_id = f'temporary-recovery-{target}-{read_failure}'
                    read_call = new_tool_call(name='call_tool', args={
                        'name': 'read_shell_session', 'args': {'output_ref': call.call_id}})
                    if read_failure:
                        with patch.object(self.owner.shell, 'materialize', side_effect=OSError('injected reader failure')), \
                                patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0, 0, 0)):
                            await self.transient_tool(read_call, turn_id=turn_id)
                        self.assertTrue(any(p.borrowed and p.turn_id == turn_id for p in self.owner.pending.values()))
                        await self.owner.interrupt(turn_id)
                    else:
                        read = await self.transient_tool(read_call, turn_id=turn_id)
                        self.assertIn('retained-main-output', read.text)
                    await self.owner.finish_transient_turn(turn_id)
                    self.assertIs(self.owner.pending[call.call_id], original)
                    self.assertFalse(any(p.turn_id == turn_id for p in self.owner.pending.values()))
                    main = await self.tool('call_tool', name='read_shell_session', args={'output_ref': call.call_id})
                    self.assertTrue(main.ok, main.text)
                    self.assertIn('retained-main-output', main.text)
                    await asyncio.gather(*tuple(self.owner.observations.acking.values()))
                    self.assertNotIn(call.call_id, self.owner.pending)

    async def test_late_transient_results_are_retired_without_resubmitting_commands(self):
        from unittest.mock import patch
        main = await self.tool('run_shell', target=1, cmd='sleep 30', wait_ms=1)
        main_sid = main.structured['session_id']
        for label, command, wait_ms in (
            ('live', 'sleep 30', 1),
            ('terminal', 'sleep .05; printf private', 1),
            ('oneshot', 'printf private', 300000),
        ):
            with self.subTest(case=label):
                original = self.port.request
                offline = False
                submissions = []

                async def lose(target, method, params, epoch=None, *, binding=''):
                    nonlocal offline
                    if offline and method in {'query', 'events'}:
                        raise RemoteFailure('transport_lost', 'Offline during recovery', effect='unknown')
                    result = await original(target, method, params, epoch, binding=binding)
                    if method == 'submit':
                        submissions.append(params['operation_id'])
                        offline = True
                        raise RemoteFailure('transport_lost', 'Lost submit confirmation', effect='unknown')
                    return result

                self.port.request = lose
                turn_id = 'temporary-' + label
                try:
                    with patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0, 0, 0)):
                        result = await self.transient_tool(new_tool_call(name='run_shell', args={
                            'target': 1, 'cmd': command, 'wait_ms': wait_ms}), turn_id=turn_id)
                        self.assertFalse(result.ok)
                        self.assertFalse(any(s.get('origin_turn') == turn_id for s in self.owner.sessions.values()))
                        with self.assertRaisesRegex(RuntimeError, 'Could not retire temporary shell work'):
                            await self.owner.finish_transient_turn(turn_id)
                        self.assertIn(turn_id, self.owner.retiring_transient_turns)
                        # Reconnection supplies new evidence to the backend owner,
                        # even though the side question has already ended.
                        if label == 'oneshot':
                            self.owner.detach_remote(self.port)
                            offline = False
                            # Plugin attachment is synchronous and may run on
                            # a lifecycle thread outside the shell's event loop.
                            await asyncio.to_thread(self.owner.attach_remote, self.port)
                        else:
                            offline = False
                        async with asyncio.timeout(5):
                            while turn_id in self.owner.retiring_transient_turns:
                                await asyncio.sleep(.01)
                    self.assertEqual(len(submissions), 1)
                    self.assertNotIn(submissions[0], self.owner.shell.operations)
                    self.assertFalse(any(s.get('origin_turn') == turn_id for s in self.owner.sessions.values()))
                    self.assertFalse(any(p.turn_id == turn_id for p in self.owner.pending.values()))
                    self.assertFalse(any(c.get('origin_turn') == turn_id for c in self.owner.shell.operation_context.values()))
                    self.assertIn(main_sid, self.owner.sessions)
                    self.assertEqual((await self.owner.shell.observe(main_sid))['status'], 'running')
                    self.assertEqual(len(self.worker.outputs), 1)  # Only main-owned output remains.
                finally:
                    offline = False
                    self.port.request = original

    async def test_transient_release_confirmation_loss_does_not_leave_owned_work(self):
        result = await self.transient_tool(new_tool_call(name='run_shell', args={
            'target': 1, 'cmd': 'sleep 30', 'wait_ms': 1}), turn_id='temporary-release')
        sid = result.structured['session_id']
        self.port.drop_release = True
        await asyncio.wait_for(self.owner.finish_transient_turn('temporary-release'), timeout=5)
        self.assertFalse(self.port.drop_release)
        self.assertNotIn(sid, self.owner.sessions)
        self.assertNotIn(sid, self.owner.shell.tickets)
        self.assertNotIn('temporary-release', self.owner.retiring_transient_turns)
        self.assertFalse(self.owner.transient_retirement_tasks)
        self.assertFalse(self.worker.outputs)

    async def test_transient_termination_confirmation_loss_is_reconciled_after_reconnect(self):
        from unittest.mock import patch
        turn_id = 'temporary-control'
        result = await self.transient_tool(new_tool_call(name='run_shell', args={
            'target': 1, 'cmd': 'sleep 30', 'wait_ms': 1}), turn_id=turn_id)
        sid = result.structured['session_id']
        original = self.port.request
        offline = False
        controls = []

        async def lose(target, method, params, epoch=None, *, binding=''):
            nonlocal offline
            if offline:
                raise RemoteFailure('transport_lost', 'Offline after termination', effect='unknown')
            response = await original(target, method, params, epoch, binding=binding)
            if method == 'session' and params['action'] == 'terminate' and not controls:
                controls.append(params['operation_id'])
                offline = True
                raise RemoteFailure('transport_lost', 'Lost termination confirmation', effect='unknown')
            return response

        self.port.request = lose
        try:
            with patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0, 0, 0)):
                with self.assertRaisesRegex(RuntimeError, 'Could not retire temporary shell work'):
                    await self.owner.finish_transient_turn(turn_id)
                self.assertIn(turn_id, self.owner.retiring_transient_turns)
                offline = False
                async with asyncio.timeout(5):
                    while turn_id in self.owner.retiring_transient_turns:
                        await asyncio.sleep(.01)
            self.assertNotIn(sid, self.owner.sessions)
            self.assertNotIn(sid, self.owner.shell.tickets)
            self.assertNotIn(controls[0], self.owner.shell.operations)
            self.assertFalse(self.owner.shell.operation_context)
            self.assertFalse(self.owner.has_work)
            self.assertFalse(self.worker.outputs)
        finally:
            offline = False
            self.port.request = original

    async def test_old_linux_worker_cannot_receive_new_shell_submissions(self):
        from unittest.mock import patch
        original = self.worker.handle
        requests = []
        async def old_worker(method, args):
            requests.append(method)
            result = await original(method, args)
            if method == 'metadata':
                result['os'] = {**result['os'], 'family': 'linux'}
                result.pop('privilege_gate_version', None)
            return result
        with patch.object(self.worker, 'handle', old_worker):
            for sudo in (False, True):
                with self.subTest(sudo=sudo), self.assertRaises(RemoteFailure) as caught:
                    await self.owner.shell.run('id', target=1, sudo=sudo, turn_id='origin')
                self.assertEqual(caught.exception.code, 'native_incompatible')
                self.assertEqual(caught.exception.effect, 'not_started')
        self.assertNotIn('submit', requests)
        self.assertNotIn('prepare_privileged', requests)
        self.assertFalse(self.owner.shell.operations)

    async def test_remote_command_failures_retain_cause_effect_and_model_recovery(self):
        result = await self.tool('run_shell', target=1, cmd='printf remote-cause >&2; exit 7')
        self.assertEqual(result.structured['returncode'], 7)
        self.assertIn('remote-cause', result.llm_text)
        self.assertIn('rg/grep exit 1 means no matches', result.llm_text)
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        result = await self.tool('run_shell', target=1, cmd='true', cwd=str(self.path/'absent'))
        self.assertEqual(result.structured['status'], 'failed')
        self.assertIn('shell spawn', result.llm_text)
        self.assertEqual(result.invocation_result.effect.value, 'not_started')
        self.assertIn('command did not start', result.llm_text)




    async def test_malformed_metadata_never_creates_unknown_execution(self):
        original = self.port.request
        async def malformed(target, method, params, epoch=None, *, binding=''):
            if method == 'metadata':
                return {}
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = malformed
        result = await self.tool('run_shell', target=1, cmd='printf must-not-run')
        self.assertFalse(result.ok)
        self.assertIn('did not start', result.llm_text)
        self.assertFalse(self.owner.shell.operations)
        self.assertFalse(self.worker.operations)
        self.assertFalse(self.hub.slots[1].execution.status()['blocked'])

    async def test_unknown_claim_survives_replacement_without_blocking_new_execution(self):
        slot = self.hub.slots[1]
        original = slot._request
        async def lose(method, params, epoch=None):
            if method == 'submit':
                raise RemoteError('transport_lost', 'unconfirmed submission', effect='unknown')
            return await original(method, params, epoch)
        slot._request = lose
        with self.assertRaises(RemoteFailure):
            await self.owner.shell.run('printf uncertain', target=1, turn_id='origin')
        self.assertEqual(slot.execution.status()['reasons'], ['unknown'])
        unknown_id = next(iter(slot.execution.operations))
        config = self.worker.config
        await self.worker.close()
        self.worker = await Worker(config).start()
        self.owner.detach_remote(self.port)
        await self.hub.close()
        self.hub = RemoteHub([self.target])
        self.port = DirectPort(self.hub)
        self.owner.attach_remote(self.port)
        # Restore the original outcome without excluding an independent command.
        result = await self.tool('run_shell', target=1, cmd='printf independent-remote')
        self.assertTrue(result.ok, result.llm_text)
        self.assertEqual(result.structured['stdout'], 'independent-remote')
        self.assertNotIn(unknown_id, self.worker.operations)
        self.assertEqual(self.hub.slots[1].execution.operations[unknown_id]['state'], 'unknown')
        local = await self.tool('run_shell', cmd='printf independent')
        self.assertTrue(local.ok, local.llm_text)

    async def test_slow_output_from_one_target_does_not_block_other_target(self):
        from dataclasses import replace
        from pal_shell_remote.slot import RemoteSlot
        second = await Worker(WorkerConfig('worker2', 'pal', self.worker.config.client_public_key,
                                           self.path/'worker2.sock')).start()
        pending = None
        release = asyncio.Event()
        try:
            self.hub.slots[2] = RemoteSlot(replace(self.target, target=2, worker_id='worker2',
                socket_path=str(self.path/'worker2.sock'), shortcut=''), self.hub.executor)
            shell = self.owner.shell
            raw1 = await shell.run('printf first', target=1, load_output=False)
            raw2 = await shell.run('printf second', target=2, load_output=False)
            entered = asyncio.Event()
            original = self.port.request
            async def slow(target, method, params, epoch=None, *, binding=''):
                if target == 1 and method == 'output':
                    entered.set()
                    await release.wait()
                return await original(target, method, params, epoch, binding=binding)
            self.port.request = slow
            pending = asyncio.create_task(shell.materialize(raw1))
            await asyncio.wait_for(entered.wait(), 3)
            loaded = await asyncio.wait_for(shell.materialize(raw2), 3)
            self.assertEqual(loaded['stdout'], 'second')
            release.set()
            await pending
            await shell.release_output(raw1)
            await shell.release_output(raw2)
        finally:
            release.set()
            if pending:
                await asyncio.gather(pending, return_exceptions=True)
            await second.close()

    async def test_crash_recovery_retires_settled_reads_without_replaying_them(self):
        from pal_shell_native.resident_state import FileCheckpoint

        path = self.path / 'proof'
        path.write_text('before\n')
        async def read_and_commit():
            call = new_tool_call(name='read_file', args={'target': 1, 'file_path': str(path)})
            read = await self.runtime.execute_tool_async(call, turn_id='origin')
            self.assertTrue(read.ok, read.llm_text)
            self.runtime.commit_tool_delivery(turn_id='origin', context_delivery=read.context_delivery,
                                              result_id=call.call_id)
            await self.runtime.acknowledge_tool_result_async(call.call_id, 'origin')

        await read_and_commit()
        store = FileCheckpoint(self.path)
        files = self.owner.files
        original = files.snapshot()
        store.save(original)
        key, old = next(iter(original['scopes'].items()))
        self.assertTrue(old['live'])
        with self.assertRaisesRegex(ValueError, "Reconcile"):
            store.validate_transfer(original)
        # Like the sidecar constructor, restore before entering the RPC loop.
        await asyncio.to_thread(store.restore, files)
        retired = files.scopes[key]
        self.assertTrue(retired['closed'])
        self.assertFalse(retired['live'])
        self.assertEqual(retired['revision'], old['revision'] + 1)
        self.assertIn(old['scope'], files.deferred_closures)
        self.assertEqual(files.calls, original['calls'])
        self.assertEqual(store.load(), original)
        store.save(files.snapshot())
        await asyncio.to_thread(store.restore, files)
        retired = files.scopes[key]
        self.assertEqual(retired['revision'], old['revision'] + 1)
        self.assertIn(old['scope'], files.deferred_closures)
        # An external change invalidates old evidence even after a restart.
        path.write_text('external\n')
        edit = await self.tool('edit_file', target=1, file_path=str(path),
                               edits=[{'old_string': 'before', 'new_string': 'after'}])
        self.assertFalse(edit.ok)
        self.assertEqual(path.read_text(), 'external\n')
        await asyncio.gather(*tuple(files.tasks))
        self.assertFalse(files.deferred_closures)
        self.assertEqual(retired['acked'], retired['revision'])
        self.assertNotEqual(files.scopes[key]['scope'], old['scope'])
        edit = await self.tool('edit_file', target=1, file_path=str(path),
                               edits=[{'old_string': 'external', 'new_string': 'after'}])
        self.assertTrue(edit.ok, edit.llm_text)
        self.assertEqual(path.read_text(), 'after\n')

    async def test_crash_recovery_refuses_unsettled_file_work(self):
        from pal_shell_native.resident_state import FileCheckpoint

        store = FileCheckpoint(self.path)
        for pending, unresolved in ((['op'], {}), ([], {'op': {'action': 'edit'}})):
            row = dict(target=1, revision=1, scope='old', epoch='e', binding='b', worker_id='w',
                       lifetime='l', live={}, pending=pending, unresolved=unresolved, closed=False)
            original = {'scopes': {'a': row}, 'calls': {}}
            store.save(original)
            with self.assertRaisesRegex(ValueError, 'Reconcile'):
                store.restore(self.owner.files)
            self.assertEqual(store.load(), original)
            self.assertFalse(self.owner.files.scopes)

    async def test_cwd_home_expands_at_execution_endpoint(self):
        import os
        import pwd
        from types import SimpleNamespace
        from unittest.mock import patch

        # The plugin and loopback worker share a process but represent distinct accounts.
        local = self.path / 'local'
        remote = self.path / 'remote'
        for home in (local, remote):
            (home / 'workspace').mkdir(parents=True)
        with patch.dict(os.environ, HOME=str(self.path)), \
                patch('pal_shell_contracts.account_home', return_value=str(local)), \
                patch.object(pwd, "getpwuid", return_value=SimpleNamespace(pw_dir=str(remote))):
            for target, home in enumerate((local, remote)):
                with self.subTest(target=target):
                    result = await self.tool('run_shell', target=target, cwd='~/workspace', cmd='pwd -P')
                    self.assertTrue(result.ok, result.llm_text)
                    self.assertIn(str((home / 'workspace').resolve()), result.llm_text)

    async def test_remote_running_sessions_allow_same_target_local_and_other_slot(self):
        from dataclasses import replace
        from pal_shell_remote.slot import RemoteSlot
        second = await Worker(WorkerConfig('worker2', 'pal', self.worker.config.client_public_key,
                                           self.path/'worker2.sock')).start()
        try:
            self.hub.slots[2] = RemoteSlot(replace(self.target, target=2, worker_id='worker2',
                socket_path=str(self.path/'worker2.sock'), shortcut=''), self.hub.executor)
            started = await self.tool('run_shell', target=1, cmd='sleep 30', wait_ms=0)
            self.assertTrue(started.ok, started.llm_text)
            other = await self.tool('run_shell', target=1, cmd='sleep 30', wait_ms=0)
            self.assertTrue(other.ok, other.llm_text)
            self.assertNotEqual(started.structured['session_id'], other.structured['session_id'])
            for target in (0, 1, 2):
                result = await self.tool('run_shell', target=target, cmd='printf independent')
                self.assertTrue(result.ok, result.llm_text)
            stopped = await self.tool('call_tool', name='terminate_shell_session', args={'session_id': started.structured['session_id']})
            self.assertTrue(stopped.ok, stopped.llm_text)
            live = await self.tool('call_tool', name='read_shell_session', args={'session_id': other.structured['session_id']})
            self.assertTrue(live.ok, live.llm_text)
            self.assertEqual(live.structured['status'], 'running')
            stopped = await self.tool('call_tool', name='terminate_shell_session', args={'session_id': other.structured['session_id']})
            self.assertTrue(stopped.ok, stopped.llm_text)
        finally:
            await second.close()

    async def test_idle_worker_restart_reconnects_without_replacing_hub(self):
        first = await self.tool('run_shell', target=1, cmd='printf before')
        self.assertTrue(first.ok, first.llm_text)
        old_epoch = self.worker.epoch
        config = self.worker.config
        await self.worker.close()
        self.worker = await Worker(config).start()
        result = await self.tool('run_shell', target=1, cmd='printf after')
        self.assertTrue(result.ok, result.llm_text)
        self.assertNotEqual(old_epoch, self.hub.slots[1].epoch)
        self.assertIs(self.owner.remote_port, self.port)

    async def test_concurrent_remote_results_and_output_release_are_independent(self):
        shell = self.owner.shell
        gates = [self.path / 'finish-first', self.path / 'finish-second']
        async def run(label, gate):
            command = (f'while [ ! -f {shlex.quote(str(gate))} ]; do sleep .01; done; '
                f'printf {label}; printf {label}-error >&2')
            return await shell.run(command, target=1, wait_ms=0, turn_id=label)
        first, second = await asyncio.gather(run('first', gates[0]), run('second', gates[1]))
        self.assertEqual(first['status'], 'running')
        self.assertEqual(second['status'], 'running')
        self.assertNotEqual(first['session_id'], second['session_id'])
        self.assertNotEqual(first['output_id'], second['output_id'])
        for index, (initial, label) in enumerate(((first, 'first'), (second, 'second'))):
            gates[index].touch()
            terminal = await shell.session_snapshot(initial['session_id'], wait_ms=5000)
            self.assertEqual(terminal['status'], 'exited', terminal)
            loaded = await shell.materialize(terminal)
            self.assertEqual((loaded['stdout'], loaded['stderr']), (label, label + '-error'))
            self.assertEqual(terminal['output_id'], initial['output_id'])
            await shell.release_output(terminal)
            if index == 0:
                live = await shell.session_snapshot(second['session_id'])
                self.assertEqual(live['status'], 'running')
                self.assertEqual(live['output_id'], second['output_id'])

    async def test_output_download_resumes_validated_prefix_after_failure(self):
        shell = self.owner.shell
        raw = await shell.run('head -c 700000 /dev/zero', target=1,
                              wait_ms=1000, load_output=False, turn_id='origin')
        original = self.port.request
        offsets = []
        fail = True
        async def interrupted(target, method, params, epoch=None, *, binding=''):
            nonlocal fail
            if method == 'output' and params['stream'] == 'stdout':
                offsets.append(params['offset'])
                if params['offset'] > 0 and fail:
                    fail = False
                    raise RemoteFailure('transport_lost', 'injected download interruption')
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = interrupted
        with self.assertRaises(RemoteFailure):
            await shell.materialize(raw)
        loaded = await shell.materialize(raw)
        self.assertEqual(loaded['stdout_bytes'], bytes(700000))
        self.assertEqual(offsets.count(0), 1)
        self.assertEqual(offsets[:3], [0, 262144, 262144])
        previous = list(offsets)
        self.assertEqual((await shell.materialize(raw))['stdout_bytes'], bytes(700000))
        self.assertEqual(offsets, previous)
        await shell.release_output(raw)
        self.assertFalse(shell.cache_files)
        self.assertFalse(shell.cache_sizes)

    async def test_old_worker_observation_never_falls_back_to_journalled_read(self):
        response = await self.tool('run_shell', target=1, cmd='sleep 30', wait_ms=0)
        self.assertTrue(response.ok, response.llm_text)
        sid = response.structured['session_id']
        original = self.port.request
        methods = []
        async def old_metadata(target, method, params, epoch=None, *, binding=''):
            methods.append(method)
            result = await original(target, method, params, epoch, binding=binding)
            if method == 'metadata':
                result.pop('observation_methods', None)
            return result
        self.port.request = old_metadata
        operations = dict(self.worker.operations)
        for _ in range(20):
            self.assertIsNone(await self.owner.shell.observe(sid))
        self.assertEqual(methods.count('metadata'), 1)
        # The independent event poller may run while observe awaits metadata.
        self.assertLessEqual(set(methods), {'metadata', 'events'})
        self.assertEqual(self.worker.operations, operations)

    async def test_privileged_precommit_failure_does_not_leave_write_busy(self):
        original = self.port.request
        for stage in ('metadata', 'prepare_privileged', 'malformed_metadata'):
            async def fail(target, method, params, epoch=None, *, binding=''):
                if stage == 'malformed_metadata' and method == 'metadata':
                    return {}
                if method == stage:
                    raise RemoteFailure('transport_lost', 'lost before commit', effect='unknown')
                return await original(target, method, params, epoch, binding=binding)
            self.port.request = fail
            response = await self.tool('run_shell', target=1, sudo=True, cmd='apt update')
            self.assertFalse(response.ok)
            self.assertFalse(self.owner.shell.operations)
            self.assertFalse(self.owner.shell.operation_context)
            self.assertTrue((await self.tool('run_shell', cmd='printf local')).ok)
        self.port.request = original

    async def test_privileged_commit_loss_is_retained(self):
        from unittest.mock import AsyncMock
        original = self.port.request
        async def prepared(target, method, params, epoch=None, *, binding=''):
            if method == 'prepare_privileged':
                return {'approval': {'operation_id': params['operation_id']}}
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = prepared
        self.owner.approvals.request = AsyncMock()
        original_call = self.port.call
        async def lose(method, params):
            if method == 'approve':
                raise RemoteFailure('transport_lost', 'lost commit', effect='unknown')
            return await original_call(method, params)
        self.port.call = lose
        response = await self.tool('run_shell', target=1, sudo=True, cmd='apt update')
        self.assertFalse(response.ok)
        self.assertEqual(len(self.owner.shell.operations), 1)
        self.assertTrue(next(iter(self.owner.shell.operations.values())).epoch)

    async def test_approval_failure_returns_to_model_without_commit_or_write_busy(self):
        from unittest.mock import AsyncMock
        original = self.port.request
        async def prepared(target, method, params, epoch=None, *, binding=''):
            if method == 'prepare_privileged':
                return {'approval': {'operation_id': params['operation_id']}}
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = prepared
        self.port.call = AsyncMock(wraps=self.port.call)
        for code, message in [('approval_rejected', 'Approval rejected by user'),
                              ('approval_unavailable', 'Approval could not be completed')]:
            with self.subTest(code=code):
                self.owner.approvals.request = AsyncMock(side_effect=RemoteFailure(code, message))
                response = await self.tool('run_shell', target=1, sudo=True, cmd='apt update')
                self.assertFalse(response.ok)
                self.assertIn(message, response.text)
                self.assertFalse(self.owner.shell.operations)
                self.assertFalse(self.owner.shell.operation_context)
                self.assertFalse(any(call.args[0] == 'approve' for call in self.port.call.call_args_list))
                self.assertTrue((await self.tool('run_shell', cmd='printf local')).ok)

    async def test_target_output_and_local_default(self):
        result = await self.tool('run_shell', cmd='printf remote', target=1)
        self.assertTrue(result.ok, result.text)
        self.assertEqual(result.structured['target'], 1)
        self.assertIn('remote', result.text)
        await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
        self.assertFalse(self.worker.outputs)
        self.assertFalse(self.owner.shell.remote_work)
        self.owner.detach_remote(self.port)
        local = await self.tool('run_shell', cmd='printf local')
        self.assertTrue(local.ok, local.text)
        self.assertEqual(local.structured['target'], 0)
        remote = await self.tool('run_shell', cmd='false', target=1)
        self.assertFalse(remote.ok)

    async def test_palpkg_install_discover_reload_and_execute(self):
        import json
        import sys
        from pal_shell_test_package import build_test_package
        from pal.packages.service import PackageService
        from pal.plugins.host import PluginHost
        from pal.plugins.models import PluginBundleModel
        from pal.foundation.persistence import PalV2Database
        from pal.shared import RuntimeStatus
        import pal_shell_remote
        saved_modules = {name: module for name, module in sys.modules.items() if name.startswith(('pal_shell_native', 'pal_shell_remote', 'pal_shell_contracts'))}
        source = Path(__file__).resolve().parents[2] / "pal_plugin"
        artifact = build_test_package(source, self.path)
        result = PackageService(self.path).install(artifact)
        self.assertEqual(result['status'], 'ready')
        self.owner.detach_remote(self.port)
        await self.runtime.shutdown_async()
        self.core.close()
        from pal.execution.runtime import ExecutionRuntime
        self.core = ShellHost(ExecutionRuntime(runtime_root=self.path))
        register_with_core(self.core.context)
        self.core.publish_module_capabilities('execution')
        self.runtime = self.core.context.execution_runtime
        builtin_schema = self.runtime.registry_generation.record_for_alias('run_shell').input_schema
        (self.path/'config').mkdir()
        c = self.target
        (self.path/'config/remote.toml').write_text('[[targets]]\n' + '\n'.join(
            f'{key} = {json.dumps(value)}' for key, value in {
                'target': c.target, 'name': c.name, 'worker_id': c.worker_id,
                'client_id': c.client_id, 'client_key': c.client_key,
                'socket_path': c.socket_path}.items()))
        database = PalV2Database(self.path/'plugins.sqlite3')
        database.initialize([PluginBundleModel])
        host = PluginHost(self.core.context, self.path)
        installed = self.path/'plugins/community/remote'
        try:
            host.bootstrap()
            host.publish_management_capabilities()
            self.assertIn('remote', host.generations)
            plugin = host.generations['remote'].instance
            module = sys.modules[type(plugin).__module__]
            self.assertTrue(Path(module.__file__).is_relative_to(installed))
            contracts = sys.modules['pal_shell_contracts']
            self.assertTrue(Path(contracts.__file__).is_relative_to(installed))
            self.runtime = self.core.context.execution_runtime
            for action in ('read', 'write', 'resize', 'terminate', 'release', 'watch', 'extend', 'unwatch'):
                record = self.runtime.registry_generation.record_for_alias(f'{action}_shell_session')
                self.assertIsNotNone(record)
                self.assertEqual(record.canonical_path, f'op_exec_session_{action}')
            installed_contract = await self.tool('man_tool', name='read_shell_session')
            self.assertTrue(installed_contract.ok, installed_contract.text)
            self.assertIn('output_ref', installed_contract.text)
            reply = await self.tool('run_shell', cmd='printf installed-palpkg', target=1)
            self.assertTrue(reply.ok, reply.text)
            self.assertIn('installed-palpkg', reply.text)
            await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
            reloaded = await self.tool('call_tool', name='manage_plugin', args={'name': 'remote', 'operation': 'reload'})
            self.assertTrue(reloaded.ok, reloaded.text)
            self.assertIsNot(host.generations['remote'].instance, plugin)
            self.assertIsNot(sys.modules['pal_shell_contracts'], contracts)
            self.assertTrue(Path(sys.modules['pal_shell_contracts'].__file__).is_relative_to(installed))
            self.assertIsNotNone(self.worker.server)
            background = await self.tool('run_shell', cmd='sleep .05; printf idle', wait_ms=0)
            self.assertTrue(background.ok, background.text)
            self.assertEqual(host.detach('remote')['status'], RuntimeStatus.ERROR)
            self.assertIn('wait_ms', self.runtime.registry_generation.record_for_alias('run_shell').input_schema['properties'])
            completed = await self.tool('call_tool', name='read_shell_session', args={'session_id': background.structured['session_id'], 'wait_ms': 5000})
            self.assertTrue(completed.ok, completed.text)
            await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
            disabled = await self.tool('call_tool', name='manage_plugin', args={'name': 'remote', 'operation': 'disable'})
            self.assertTrue(disabled.ok, disabled.text)
            # Built-in and remote shells share wait_ms. Verify the original
            # contract and actual withdrawal of the plugin's session routes.
            self.assertEqual(self.runtime.registry_generation.record_for_alias('run_shell').input_schema, builtin_schema)
            self.assertNotIn('remote', host.generations)
            for action in ('read', 'write', 'resize', 'terminate', 'release', 'watch', 'extend', 'unwatch'):
                self.assertIsNone(self.runtime.registry_generation.record_for_alias(f'{action}_shell_session'))
            host.rescan()
            self.assertFalse(host.third_party_repository.get('remote').enabled)
            local = await self.tool('run_shell', cmd='printf local')
            self.assertTrue(local.ok, local.text)
        finally:
            host.shutdown()
            database.close()
            if str(installed) in sys.path:
                sys.path.remove(str(installed))
            for name in list(sys.modules):
                if name.startswith(('pal_shell_native', 'pal_shell_remote', 'pal_shell_contracts')):
                    sys.modules.pop(name)
            sys.modules.update(saved_modules)

    async def test_shutdown_approval_preserves_pending_and_failed_outcomes(self):
        from unittest.mock import AsyncMock, patch
        slot = self.hub.slots[1]
        slot.epoch = self.worker.epoch
        grant = {'client_id': self.target.client_id, 'worker_id': self.target.worker_id,
                 'target': 1, 'runtime_epoch': slot.epoch, 'operation_id': uuid4().hex}
        pending = {'state': 'pending', 'result': None}
        failed = {'state': 'complete', 'result': None, 'error': {'code': 'target_busy'}}
        for outcome in (pending, failed):
            with patch.object(slot, 'request', AsyncMock(side_effect=[pending, outcome])):
                reply = await self.hub.call('approve', {'target': 1, 'action': 'shutdown', 'approval': grant})
            self.assertEqual(reply, {'result': outcome})
            self.assertFalse(slot.expected_offline)

    async def test_lost_submission_is_reconciled_internally_without_replay(self):
        count = self.path/'count'
        self.port.drop_submit = True
        result = await self.tool('run_shell', cmd=f'echo one >> {count}; printf recovered', target=1)
        self.assertTrue(result.ok, result.text)
        self.assertIn('recovered', result.text)
        self.assertNotIn('operation_id', result.text)
        self.assertNotIn('shell_reconcile', result.text)
        self.assertEqual(count.read_text(), 'one\n')

    async def test_unowned_completion_does_not_starve_owned_session_events(self):
        await self.worker.handle('submit', {'operation_id': 'outside-pal',
            'cmd': 'printf unrelated', 'wait_ms': 0})
        async with asyncio.timeout(3):
            while not self.worker.events:
                await asyncio.sleep(.001)
        started = await self.tool('run_shell', target=1, cmd='sleep .1; printf owned', wait_ms=0)
        self.assertTrue(started.ok, started.text)
        sid = started.structured['session_id']
        async with asyncio.timeout(3):
            while sid not in self.owner.shell.remote_completions:
                await asyncio.sleep(.01)
        self.assertEqual(self.owner.shell.remote_completions[sid].result['status'], 'exited')
        self.assertIn('outside-pal', self.worker.operations)

    async def test_event_recovers_unadopted_execution_without_confirming_unknown_control(self):
        shell = self.owner.shell
        original = self.port.request
        async def lose(target, method, params, epoch=None, *, binding=''):
            result = await original(target, method, params, epoch, binding=binding)
            if method == 'submit':
                raise RemoteFailure('transport_lost', 'Lost submit response', effect='unknown')
            return result
        self.port.request = lose
        count = self.path / 'event-recovery-count'
        with self.assertRaises(RemoteFailure) as caught:
            await shell.run(f'echo once >> {count}; sleep .1; printf recovered', target=1, wait_ms=0)
        oid = caught.exception.operation_id
        ticket = shell.operations[oid]
        self.assertFalse(ticket.native_id)
        async with asyncio.timeout(3):
            while not ticket.native_id:
                await asyncio.sleep(.01)
        self.assertEqual(count.read_text(), 'once\n')
        self.assertEqual(self.owner.sessions[ticket.public_id]['latest_status'], 'exited')
        self.assertEqual(shell.remote_completions[ticket.public_id].result['status'], 'exited')
        self.assertFalse(self.owner.sessions[ticket.public_id]['committed'])
        # The event confirms only its execution, never an uncertain write on
        # that same session, even if a control ticket is the latest alias.
        from pal_shell_native.router import Ticket
        control = Ticket(ticket.target, ticket.epoch, 'unknown-control', ticket.origin_turn,
                         ticket.native_id, ticket.output_id, ticket.public_id)
        shell.operations[control.operation_id] = control
        shell.operation_context[control.operation_id] = {'control': True, 'submitted': True, 'resolved': False}
        shell.tickets[ticket.public_id] = control
        shell.cursors.clear()
        async with asyncio.timeout(3):
            while not shell.cursors:
                await asyncio.sleep(.01)
        self.assertFalse(shell.operation_context[control.operation_id]['resolved'])
        self.assertTrue(next(r for r in shell.execution_records(1)
                             if r['operation_id'] == control.operation_id)['control'])
        await shell.release_output(shell.remote_completions[ticket.public_id].result)
        self.assertIn(control.operation_id, shell.operations)

    async def test_late_running_receipt_cannot_replace_latest_terminal_snapshot(self):
        shell = self.owner.shell
        raw = await shell.run('sleep .05; printf final', target=1, wait_ms=0, load_output=False)
        ticket = shell.tickets[raw['session_id']]
        old = self.worker.operations[ticket.operation_id].result
        async with asyncio.timeout(3):
            while not self.worker.events:
                await asyncio.sleep(.001)
        terminal = next(e['result'] for e in self.worker.events.values()
                        if e['result']['execution_id'] == ticket.operation_id)
        shell._adopt(ticket, terminal)
        result = shell._adopt(ticket, old)
        self.assertEqual(result['status'], 'exited')
        loaded = await shell.materialize(result)
        self.assertEqual(loaded['stdout'], 'final')
        await shell.release_output(result)

    async def test_late_read_receipt_after_release_cannot_resurrect_session(self):
        shell = self.owner.shell
        raw = await shell.run('sleep .05; printf final', target=1, wait_ms=0, load_output=False)
        sid = raw['session_id']
        async with asyncio.timeout(3):
            while not self.worker.events:
                await asyncio.sleep(.001)
        original = self.port.request
        entered, proceed = asyncio.Event(), asyncio.Event()
        async def hold_query(target, method, params, epoch=None, *, binding=''):
            result = await original(target, method, params, epoch, binding=binding)
            if method == 'query':
                entered.set()
                await proceed.wait()
            return result
        self.port.request = hold_query
        read = asyncio.create_task(shell.session_snapshot(sid))
        try:
            await asyncio.wait_for(entered.wait(), 3)
            await shell.release_output(raw)
            proceed.set()
            with self.assertRaises(RemoteFailure) as caught:
                await read
            self.assertEqual(caught.exception.code, 'output_released')
            self.assertNotIn(sid, shell.tickets)
            self.assertFalse(shell.operations)
        finally:
            proceed.set()
            await asyncio.gather(read, return_exceptions=True)

    async def test_old_read_receipt_cannot_override_an_observed_worker_restart(self):
        await self._check_old_read_after_restart(inspect_only=False)

    async def test_fresh_target_inspection_also_fences_old_read_receipts(self):
        await self._check_old_read_after_restart(inspect_only=True)

    async def _check_old_read_after_restart(self, *, inspect_only):
        shell = self.owner.shell
        raw = await shell.run('sleep 30', target=1, wait_ms=0, load_output=False)
        sid = raw['session_id']
        original = self.port.request
        entered, proceed = asyncio.Event(), asyncio.Event()
        async def hold_query(target, method, params, epoch=None, *, binding=''):
            result = await original(target, method, params, epoch, binding=binding)
            if method == 'query' and epoch == raw['runtime_epoch']:
                entered.set()
                await proceed.wait()
            return result
        self.port.request = hold_query
        read = asyncio.create_task(shell.session_snapshot(sid))
        try:
            await asyncio.wait_for(entered.wait(), 3)
            config = self.worker.config
            await self.worker.close()
            self.worker = await Worker(config).start()
            fresh = None
            if inspect_only:
                listed = await self.tool('call_tool', name='list_targets', args={'target': 1, 'refresh': True})
                self.assertTrue(listed.ok, listed.text)
            else:
                fresh = await shell.run('printf new-epoch', target=1, load_output=False)
            self.assertNotEqual(self.worker.epoch, raw['runtime_epoch'])
            proceed.set()
            with self.assertRaises(RemoteFailure) as caught:
                await read
            self.assertEqual(caught.exception.code, 'runtime_changed')
            self.assertEqual(shell.worker_epochs[1][1], self.worker.epoch)
            if fresh:
                await shell.release_output(fresh)
        finally:
            proceed.set()
            await asyncio.gather(read, return_exceptions=True)

    async def test_failed_query_keeps_original_submission_for_reconciliation(self):
        original = self.port.request
        failed = False
        async def fail_query(target, method, params, epoch=None, *, binding=''):
            nonlocal failed
            if method == 'query' and not failed:
                failed = True
                raise RemoteFailure('connection_unavailable', 'Read was not sent', effect='not_started')
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = fail_query
        count = self.path / 'query-count'
        with self.assertRaises(RemoteFailure) as caught:
            await self.owner.shell.run(f'echo once >> {count}; printf retained', target=1)
        self.assertEqual(caught.exception.effect, 'unknown')
        oid = caught.exception.operation_id
        self.assertIn(oid, self.owner.shell.operations)
        await asyncio.wait_for(self.worker.operations[oid].done.wait(), 3)
        recovered = await self.owner.shell.reconcile(oid)
        loaded = await self.owner.shell.materialize(recovered)
        self.assertEqual(loaded['stdout'], 'retained')
        self.assertEqual(count.read_text(), 'once\n')
        await self.owner.shell.release_output(recovered)

    async def test_output_read_failure_keeps_confirmed_execution_and_retained_output(self):
        original = self.port.request
        async def fail_output(target, method, params, epoch=None, *, binding=''):
            if method == 'output':
                raise RemoteFailure('connection_unavailable', 'Read was not sent', effect='not_started')
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = fail_output
        count = self.path / 'output-count'
        with self.assertRaises(RemoteFailure) as caught:
            await self.owner.shell.run(f'echo once >> {count}; printf retained', target=1)
        self.assertEqual(caught.exception.effect, 'applied')
        oid = caught.exception.operation_id
        self.assertIn(oid, self.owner.shell.operations)
        self.port.request = original
        recovered = await self.owner.shell.reconcile(oid)
        loaded = await self.owner.shell.materialize(recovered)
        self.assertEqual(loaded['stdout'], 'retained')
        self.assertEqual(count.read_text(), 'once\n')
        await self.owner.shell.release_output(recovered)

    async def test_tool_recovers_failed_query_without_replaying_command(self):
        original = self.port.request
        failed = False
        async def fail_query(target, method, params, epoch=None, *, binding=''):
            nonlocal failed
            if method == 'query' and not failed:
                failed = True
                raise RemoteFailure('connection_unavailable', 'Read was not sent', effect='not_started')
            return await original(target, method, params, epoch, binding=binding)
        self.port.request = fail_query
        count = self.path / 'tool-query-count'
        result = await self.tool('run_shell', target=1, cmd=f'echo once >> {count}; printf recovered')
        self.assertTrue(result.ok, result.text)
        self.assertIn('recovered', result.text)
        self.assertEqual(count.read_text(), 'once\n')
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        self.assertFalse(self.worker.outputs)
        self.assertFalse(self.hub.slots[1].execution.operations)

    async def test_local_output_capacity_failure_is_honest_and_never_reexecutes(self):
        from unittest.mock import patch
        count = self.path / 'capacity-count'
        call = new_tool_call(name='run_shell', args={'cmd': f'echo one >> {count}; printf retained', 'target': 1})
        with patch('pal_shell_native.runtime.REMOTE_PENDING_BYTES', 1):
            result = await self.runtime.execute_tool_async(call, turn_id='origin')
        self.assertTrue(result.ok)
        self.assertEqual(result.structured['status'], 'exited')
        self.assertEqual(result.structured['returncode'], 0)
        self.assertIn('output_error', result.structured)
        self.assertIn(call.call_id, self.owner.pending)
        self.assertEqual(count.read_text(), 'one\n')
        self.assertNotIn('shell_recover_output', result.text)
        await asyncio.sleep(0)
        self.assertTrue(self.owner.pending)
        self.assertTrue(self.worker.outputs)
        recovered = await self.runtime.execute_tool_async(new_tool_call(name='call_tool', args={'name': 'read_shell_session', 'args': {'output_ref': call.call_id}}), turn_id='origin')
        self.assertIn('retained', recovered.text)
        self.assertEqual(count.read_text(), 'one\n')
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        self.assertFalse(self.owner.pending)
        self.assertFalse(self.worker.outputs)

    async def test_detach_preserves_pty_and_reconnect(self):
        result = await self.tool('run_shell', cmd='read -r x; printf "got:%s" "$x"', target=1, tty=True, wait_ms=0)
        self.assertTrue(result.ok, result.text)
        sid = result.structured['session_id']
        self.assertGreaterEqual(sid, 1 << 48)
        self.owner.detach_remote(self.port)
        await self.hub.close()
        unavailable = await self.tool('call_tool', name='read_shell_session', args={'session_id': sid})
        self.assertFalse(unavailable.ok)
        self.hub = RemoteHub([self.target])
        self.port = DirectPort(self.hub)
        self.owner.attach_remote(self.port)
        write = await self.tool('call_tool', name='write_shell_session', args={'session_id': sid, 'text': 'hello\n'})
        self.assertTrue(write.ok, write.text)
        read = await self.tool('call_tool', name='read_shell_session', args={'session_id': sid, 'wait_ms': 5000})
        self.assertTrue(read.ok, read.text)
        self.assertIn('got:hello', read.text)
        await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
        self.assertFalse(self.worker.outputs)

    async def test_targeted_list_refreshes_only_selected_target_and_summary_is_compact(self):
        from types import SimpleNamespace
        from unittest.mock import AsyncMock
        self.hub.slots[2] = SimpleNamespace(config=__import__("dataclasses").replace(self.target, target=2), describe=AsyncMock(side_effect=AssertionError("unselected target probed")))
        try:
            summary = await self.tool('call_tool', name='list_targets', args={'target': 1, 'refresh': True})
            self.assertTrue(summary.ok, summary.text)
            self.assertEqual(summary.structured['view'], 'summary')
            self.assertEqual(len(summary.structured['targets']), 1)
            row = summary.structured['targets'][0]
            self.assertEqual(row['target'], 1)
            self.assertTrue(row['reachable'])
            self.assertNotIn('limits', row['dynamic'])
            self.assertNotIn('memory', row['dynamic'])
            self.assertIn('observed_at', row['dynamic'])
            detail = await self.tool('call_tool', name='list_targets', args={'target': 1, 'view': 'detail'})
            self.assertIn('limits', detail.structured['targets'][0]['dynamic'])
            self.assertLess(len(summary.text), len(detail.text))
            local = await self.tool('call_tool', name='list_targets', args={'target': 0, 'refresh': True})
            self.assertEqual([item['target'] for item in local.structured['targets']], [0])
            unknown = await self.tool('call_tool', name='list_targets', args={'target': 999, 'refresh': True})
            self.assertFalse(unknown.ok)
            self.assertIn('invalid_target', str(unknown))
            self.hub.slots[2].describe.assert_not_awaited()
        finally:
            del self.hub.slots[2]

    async def test_summary_preserves_unknown_offline_observations(self):
        from pal_shell_native.capabilities import _target_summary
        row = _target_summary({'target': 1, 'name': 'offline', 'reachable': False,
                               'probe_error': 'ssh_unavailable', 'dynamic': None,
                               'start_actions': ['wake'], 'execution': {'blocked': False}})
        self.assertIsNone(row['dynamic'])
        self.assertFalse(row['reachable'])
        self.assertEqual(row['probe_error'], 'ssh_unavailable')
        self.assertEqual(row['start_actions'], ['wake'])

    async def test_metadata_and_runtime_restart_fence(self):
        data = await self.tool('call_tool', name='list_targets', args={'refresh': True, 'view': 'detail'})
        self.assertTrue(data.ok, data.text)
        self.assertEqual(data.structured['targets'][1]['dynamic']['shell']['family'], 'bash')
        result = await self.tool('run_shell', cmd='sleep 30', target=1, wait_ms=0)
        sid = result.structured['session_id']
        old_config = self.worker.config
        await self.worker.close()
        self.worker = await Worker(old_config).start()
        await self.hub.slots[1]._disconnect()
        result = await self.tool('call_tool', name='read_shell_session', args={'session_id': sid})
        self.assertFalse(result.ok)
        self.assertIn(sid, self.owner.shell.tickets)

    async def test_unsupported_management_has_no_execution_effect(self):
        data = await self.tool('call_tool', name='list_targets', args={'refresh': True, 'view': 'detail'})
        management = data.structured['targets'][1]['management']
        self.assertFalse(management['start']['supported'])
        self.assertFalse(management['shutdown']['supported'])
        for name, action in [('start_remote_target', 'wake'), ('shutdown_remote_target', 'shutdown')]:
            result = await self.tool('call_tool', name=name, args={'target': 1, 'action': action})
            self.assertFalse(result.ok, result.text)
        self.assertFalse(self.worker.operations)
        self.assertFalse(self.worker.draining)
        self.assertFalse(self.owner.shell.remote_work)

    async def test_plugin_owns_one_real_sidecar_and_detaches_without_killing_worker(self):
        import json
        from types import SimpleNamespace
        from pal_shell_remote.plugin import RemoteHubClient
        self.owner.detach_remote(self.port)
        (self.path/'config').mkdir()
        config = self.path/'config'/'remote.toml'
        c = self.target
        config.write_text('[[targets]]\n' + '\n'.join(f'{key} = {json.dumps(value)}' for key, value in {
            'target': c.target, 'name': c.name, 'worker_id': c.worker_id, 'client_id': c.client_id,
            'client_key': c.client_key, 'socket_path': c.socket_path}.items()))
        plugin = RemoteHubClient(self.path, self.owner)
        try:
            plugin.start()
            result = await self.tool('run_shell', cmd='read x; printf "done:%s" "$x"', target=1, tty=True, wait_ms=0)
            self.assertTrue(result.ok, result.text)
            sid = result.structured['session_id']
            process = plugin.process
            plugin.close()

            self.assertEqual(process.returncode, 0)
            self.assertTrue(self.worker.outputs)
            self.assertIn(sid, self.owner.shell.tickets)
            plugin.start()
            result = await self.tool('call_tool', name='write_shell_session', args={'session_id': sid, 'text': 'yes\n'})
            self.assertTrue(result.ok, result.text)
            result = await self.tool('call_tool', name='read_shell_session', args={'session_id': sid, 'wait_ms': 5000})
            self.assertTrue(result.ok, result.text)
            self.assertIn('done:yes', result.text)
        finally:
            plugin.close()

    async def test_builtin_local_worker_is_provisioned_spawned_and_reloaded(self):
        import tomllib
        from pal_shell_remote.plugin import RemoteHubClient
        from pal_shell_contracts import local_worker_config_path
        self.owner.detach_remote(self.port)
        (self.path/'remote').mkdir()
        key = Ed25519PrivateKey.generate()
        key_path = self.path/'remote'/'pal-main-remote.key'
        key_path.write_text(key.private_bytes_raw().hex())
        key_path.chmod(0o600)
        plugin = RemoteHubClient(self.path, self.owner)
        try:
            plugin.start()
            config = local_worker_config_path(self.path)
            self.assertTrue(config.is_file())
            self.assertEqual(config.stat().st_mode & 0o777, 0o600)
            socket_path = tomllib.loads(config.read_text())['socket_path']
            self.assertIsNotNone(plugin.worker_process)
            self.assertIsNone(plugin.worker_process.poll())
            route = await plugin.port.resolve(0)
            self.assertEqual((route['target'], route['target_name']), (0, 'local'))
            listed = await plugin.port.list(True, target=0)
            self.assertEqual(len(listed), 1)
            self.assertEqual(listed[0]['target'], 0)
            self.assertTrue(listed[0]['reachable'])
            self.assertEqual(listed[0]['dynamic']['worker_id'], 'local-worker')
            worker = plugin.worker_process
            plugin.close()
            self.assertIsNotNone(worker.poll())
            self.assertFalse(Path(socket_path).exists())
            plugin.start()
            self.assertIsNotNone(plugin.worker_process)
            self.assertIsNone(plugin.worker_process.poll())
        finally:
            plugin.close()

    async def test_default_plugin_without_targets_keeps_local_available(self):
        from types import SimpleNamespace
        from unittest.mock import patch
        from pal_shell_remote.plugin import RemoteHubClient
        self.owner.detach_remote(self.port)
        plugin = RemoteHubClient(self.path, self.owner)
        try:
            with patch('pal_shell_remote.plugin.subprocess.Popen', side_effect=AssertionError('Empty hub must not spawn')):
                plugin.start()
            self.assertIsNone(plugin.process)
            listed = await self.tool('call_tool', name='list_targets', args={'refresh': True})
            self.assertTrue(listed.ok, listed.text)
            self.assertEqual([item['target'] for item in listed.structured['targets']], [0])
            local = await self.tool('run_shell', cmd='printf local-ready')
            self.assertTrue(local.ok, local.text)
            remote = await self.tool('run_shell', cmd='exit 1', target=1)
            self.assertFalse(remote.ok)
            self.assertFalse(self.owner.shell.remote_work)
        finally:
            plugin.close()

    async def test_real_ssh_forwarding_disconnect_and_host_authentication(self):
        import getpass
        import shutil
        import socket
        from dataclasses import replace
        from pal_shell_remote.slot import RemoteSlot
        sshd = shutil.which('sshd')
        if not sshd or not shutil.which('ssh-keygen'):
            self.skipTest('Isolated SSH E2E requires sshd and ssh-keygen')
        for name in ('host', 'ssh-identity'):
            process = await asyncio.create_subprocess_exec('ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', str(self.path/name))
            self.assertEqual(await process.wait(), 0)
        host_key = (self.path/'host.pub').read_text().split()
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            port = probe.getsockname()[1]
        known_hosts = self.path/'known_hosts'
        known_hosts.write_text(f'[127.0.0.1]:{port} {host_key[0]} {host_key[1]}\n')
        authdir = tempfile.TemporaryDirectory(prefix='.pal-ssh-test-', dir=Path.home())
        self.addCleanup(authdir.cleanup)
        authorized = Path(authdir.name)/'authorized_keys'
        authorized.write_text((self.path/'ssh-identity.pub').read_text())
        authorized.chmod(0o600)
        config = self.path/'sshd.conf'
        config.write_text(f"Port {port}\nListenAddress 127.0.0.1\nHostKey {self.path/'host'}\n"
            f"PidFile {self.path/'sshd.pid'}\nAuthorizedKeysFile {authorized}\n"
            "UsePAM no\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n"
            "StrictModes yes\nAllowStreamLocalForwarding yes\n")
        with (self.path/'sshd.log').open('wb') as log:
            daemon = await asyncio.create_subprocess_exec(sshd, '-D', '-e', '-f', str(config), stdout=log, stderr=log)
        slot = RemoteSlot(replace(self.target, ssh_host=getpass.getuser()+'@127.0.0.1', ssh_port=port,
            ssh_identity=str(self.path/'ssh-identity'), known_hosts=str(known_hosts)))
        try:
            async def wait_for_listener():
                while True:
                    if daemon.returncode is not None:
                        self.skipTest('Isolated sshd unavailable: '+(self.path/'sshd.log').read_text()[:300])
                    try:
                        reader, writer = await asyncio.open_connection('127.0.0.1', port)
                    except OSError:
                        await asyncio.sleep(.02)
                        continue
                    writer.close()
                    await writer.wait_closed()
                    return
            try:
                await asyncio.wait_for(wait_for_listener(), timeout=5)
            except TimeoutError:
                self.fail('Isolated sshd did not start listening: '+(self.path/'sshd.log').read_text()[-1500:])
            try:
                metadata = await slot.request('metadata', {})
            except RemoteError as exc:
                self.fail(str(exc) + ': ' + (self.path/'sshd.log').read_text()[-1500:])
            self.assertEqual(metadata['runtime_epoch'], self.worker.epoch)
            oid = uuid4().hex
            await slot.request('submit', {'operation_id': oid, 'cmd': 'sleep .1; printf ssh-survived', 'wait_ms': 1000})
            await slot._disconnect()
            result = await slot.request('query', {'operation_id': oid, 'wait_ms': 5000}, self.worker.epoch)
            self.assertEqual(result['result']['status'], 'exited')
            await slot._disconnect()
            # Valid public key, wrong server identity: no permissive enrollment.
            other = (self.path/'ssh-identity.pub').read_text().split()
            known_hosts.write_text(f'[127.0.0.1]:{port} {other[0]} {other[1]}\n')
            with self.assertRaises(RemoteError):
                await slot.request('metadata', {})
        finally:
            await slot.close()
            if daemon.returncode is None:
                daemon.terminate()
                await daemon.wait()

    async def test_background_completion_is_offered_with_original_binding(self):
        """A ready completion reaches the resident with the originating channel binding."""
        from types import SimpleNamespace
        from pal.memory import MemoryService
        from pal.shared import EndpointConfig, ResponseHandle, TurnDeliveryBinding
        from pal_shell_native.events import EVENT, ShellCompletionSource
        memory = MemoryService()
        from pal.memory import register_with_core as register_memory
        register_memory(self.core.context, memory)
        binding = TurnDeliveryBinding(
            endpoint=EndpointConfig(endpoint_id='test', channel_kind='socket', binding_key='test'),
            response_handle=ResponseHandle(endpoint_id='test', reply_target={'connection_id': 'original'}),
            control_scope_key='test:original')
        self.core.state.active_turns['origin'] = SimpleNamespace(turn_id='origin', delivery_binding=binding)
        self.owner.core = self.core
        call = new_tool_call(name='run_shell', args={'cmd': 'sleep .1; printf from-remote', 'target': 1, 'wait_ms': 0})
        result = await self.runtime.execute_tool_async(call, turn_id='origin')
        self.assertTrue(result.ok, result.text)
        sid = result.structured['session_id']
        await self.runtime.acknowledge_tool_result_async(call.call_id, 'origin')
        self.assertTrue(self.owner.sessions[sid]['committed'])
        source = ShellCompletionSource(self.core, self.runtime, self.core.context.module_registry.get('execution'))
        self.owner.events = source
        async with asyncio.timeout(10):
            while not self.owner.shell.remote_completions:
                await asyncio.sleep(.02)
            while not self.owner.observations.pending:
                self.owner.observations.collect()
                await asyncio.sleep(.02)
            await asyncio.gather(*tuple(self.owner.observations.preparing.values()))

        # A resident that refuses admission leaves the observation retryable
        # without recording a failed model turn or acknowledging the output.
        self.core.observation_admitted = lambda offered: False
        events = source.drain(None)
        self.assertEqual(len(events), 1)
        self.assertEqual(events[0].event_kind, EVENT)
        self.assertEqual(events[0].payload, sid)
        await source.handle(events[0], None)
        self.assertEqual(self.owner.observations.failures, {})
        self.assertEqual(self.owner.observations.claims, {})
        self.assertEqual(len(self.core.observations), 1)
        self.assertIn(sid, self.owner.observations.pending)
        self.assertEqual(self.owner.observations.acking, {})

        self.core.observation_admitted = True
        self.owner.observations.collect()
        events = source.drain(None)
        self.assertEqual([event.payload for event in events], [sid])
        await source.handle(events[0], None)
        await asyncio.sleep(.05)
        offered = self.core.observations[-1]
        self.assertEqual(offered.binding, binding)
        self.assertEqual(offered.opening.payload.semantic_kind, 'runtime_context_artifact')
        self.assertEqual(offered.opening.payload.metadata['observation_id'],
                         self.owner.observations.identity(self.owner.observations.pending[sid]))
        self.assertEqual(offered.destination, f'shell:{sid}')
        # A completion receipt without committed shell output is never an
        # acknowledgement: the output stays readable and the failure is explicit.
        self.assertIn('Observation turn completed without committed shell output.',
                      self.owner.observations.failures[sid])
        self.assertEqual(self.core.diagnostics[-1][0], EVENT + '.failed')
        self.assertEqual(self.owner.observations.acking, {})

    async def test_configured_projection_cannot_change_target(self):
        from dataclasses import replace
        import json
        from dataclasses import asdict
        (self.path/'config').mkdir()
        config = asdict(replace(self.target, shortcut='cloud'))
        config.pop('static')
        config.pop('start_actions')
        (self.path/'config/remote.toml').write_text('[[targets]]\n' + '\n'.join(
            f'{key} = {json.dumps(value)}' for key, value in config.items()))
        await self.runtime.shutdown_async()
        self.core.close()
        self.runtime = NativeExecutionRuntime(runtime_root=self.path)
        self.core = ShellHost(self.runtime)
        register_with_core(self.core.context)
        self.core.publish_module_capabilities('execution')
        self.owner = self.runtime.shell_owner
        self.owner.attach_remote(self.port)
        result = await self.tool('run_shell_cloud', cmd='printf desktop')
        self.assertTrue(result.ok, result.text)
        self.assertEqual(result.structured['target'], 1)
        invalid = await self.tool('run_shell_cloud', cmd='printf bypass', target=0)
        self.assertFalse(invalid.ok)

    async def test_reset_does_not_drop_remote_ticket(self):
        result = await self.tool('run_shell', cmd='sleep 30', target=1, wait_ms=0)
        self.assertTrue(result.ok)
        with self.assertRaises(Exception):
            await self.owner.reset()
        self.assertTrue(self.owner.shell.remote_work)

    async def test_explicit_remote_release_recovers_lost_reply_without_model_protocol(self):
        started = await self.tool('run_shell', target=1, cmd='sleep .05; printf retained', wait_ms=0)
        self.assertTrue(started.ok, started.text)
        sid = started.structured['session_id']
        async with asyncio.timeout(5):
            while not self.owner.shell.remote_completions:
                await asyncio.sleep(.02)
        self.port.drop_release = True
        released = await self.tool('call_tool', name='release_shell_session', args={'session_id': sid})
        self.assertTrue(released.ok, released.text)
        self.assertEqual(released.structured['status'], 'released')
        self.assertNotIn(sid, self.owner.sessions)
        await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
        self.assertFalse(self.worker.outputs)
