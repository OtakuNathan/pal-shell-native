"""Model-visible failure recovery and management outcomes."""
from __future__ import annotations

import errno
import asyncio
import json
from pathlib import Path
import shlex
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import AsyncMock, patch

from jsonschema import Draft202012Validator

from pal.execution import register_with_core
from shell_host import ShellHost
from pal.execution.contracts import ToolCallBudget
from pal.execution.tool_facade import EffectOutcome, FailedResult, RetryDirective
from pal.shared import IntrospectionCall
from pal.shared.tool_protocol import new_tool_call
from pal_shell_native.capabilities import NativeSessionInput, RemoteTargetProvider
from pal_shell_native.runtime import NativeExecutionRuntime, native_action
from pal_shell_native.output_contract import output_result
from pal_shell_native.remote_contract import RemoteFailure
from pal_shell_remote.slot import RemoteSlot
from pal_shell_contracts import Target
from pal_shell_worker.protocol import RemoteError


class ContractReviewTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.runtime = NativeExecutionRuntime()
        self.core = ShellHost(self.runtime)
        register_with_core(self.core.context)
        self.core.publish_module_capabilities('execution')

    async def asyncTearDown(self):
        await self.runtime.shutdown_async()
        self.core.close()

    async def tool(self, alias, args):
        return await self.runtime.execute_tool_async(new_tool_call(name=alias, args=args), turn_id='test')

    async def test_running_session_reports_concurrency_guidance_and_nonblocking_status(self):
        result = await self.tool('run_shell', {'cmd': 'sleep 60', 'wait_ms': 0})
        self.assertTrue(result.ok, result.llm_text)
        self.assertIn('still running in the background', result.llm_text)
        self.assertIn('Avoid changing its input files', result.llm_text)
        self.assertIn('verified again', result.llm_text)
        status = await self.tool('call_tool', {'name': 'inspect_shell_status', 'args': {}})
        self.assertTrue(status.ok, status.llm_text)
        self.assertFalse(status.structured['targets'][0]['execution']['blocked'])
        self.assertTrue(status.structured['targets'][0]['execution']['has_work'])
        unwatched = await self.tool('call_tool', {'name': 'unwatch_shell_session', 'args': {
            'session_id': result.structured['session_id']}})
        self.assertTrue(unwatched.ok, unwatched.llm_text)
        status = await self.tool('call_tool', {'name': 'inspect_shell_status', 'args': {}})
        self.assertFalse(status.structured['targets'][0]['execution']['blocked'])
        self.assertTrue(status.structured['targets'][0]['execution']['has_work'])
        await self.tool('call_tool', {'name': 'terminate_shell_session', 'args': {
            'session_id': result.structured['session_id']}})
        terminal = await self.tool('call_tool', {'name': 'read_shell_session', 'args': {
            'session_id': result.structured['session_id'], 'wait_ms': 5000}})
        self.assertTrue(terminal.ok, terminal.llm_text)
        self.assertEqual(terminal.structured['status'], 'cancelled')
        self.assertNotIn('still running in the background', terminal.llm_text)

    async def test_nonzero_exit_is_explained_only_in_model_result(self):
        description = await self.tool('man_tool', {'name': 'run_shell'})
        self.assertIn('Check exit status', description.llm_text)
        self.assertNotIn('rg/grep exit 1 means no matches', description.llm_text)
        result = await self.tool('run_shell', {'cmd': 'printf command-output; printf cause >&2; exit 7'})
        metadata = json.loads(result.llm_text.rsplit('Tool result metadata: ', 1)[1])
        self.assertEqual(result.structured['returncode'], 7)
        self.assertIn('cause', result.llm_text)
        self.assertEqual(metadata['effect'], 'applied')
        self.assertIn('rg/grep exit 1 means no matches', metadata['recovery'])
        self.assertIn('do not repeat them automatically', metadata['recovery'])

    async def test_shell_budget_counts_only_stream_characters(self):
        for count in (0, 680, 700, 701):
            with self.subTest(count=count):
                command = f"python3 -c 'import sys; sys.stderr.write(chr(30028) * {count})'; exit 7"
                result = await self.runtime.execute_tool_async(new_tool_call(name='run_shell', args={'cmd': command}),
                    turn_id='test', budget=ToolCallBudget(max_output_chars=700, preview_chars=100))
                body, suffix = result.llm_text.rsplit('Tool result metadata: ', 1)
                facts = json.loads(suffix)['shell']
                self.assertEqual((facts['status'], facts['returncode']), ('exited', 7))
                self.assertNotIn('stderr', facts)
                self.assertNotIn('returncode', body)
                self.assertEqual(len(result.snapshot_refs), int(count > 700))
                if count <= 700:
                    self.assertEqual(body.strip(), ('stderr:\n' + '界' * count) if count else '')
                else:
                    self.assertIn('界', body)
                    self.assertNotIn('�', body)
                    self.assertIn('[output omitted]', body)
                    self.assertIn('界' * count, Path(result.snapshot_refs[0].path).read_text())

    async def test_paged_nonzero_exit_keeps_recovery_and_full_output(self):
        for cap in (80, 800):
            with self.subTest(cap=cap):
                result = await self.runtime.execute_tool_async(new_tool_call(name='run_shell', args={
                    'cmd': "printf 'stdout-head\\n%06000d\\n' 1; printf 'stderr-head\\n%06000d\\nspecific-stderr-tail' 2 >&2; exit 7"}),
                    turn_id='test', budget=ToolCallBudget(max_output_chars=cap, preview_chars=100))
                self.assertEqual(len(result.snapshot_refs), 1)
                self.assertEqual(result.llm_text.count('"returncode":7'), 1)
                self.assertEqual(result.llm_text.count('"status":"exited"'), 1)
                self.assertEqual(result.llm_text.count('Output snapshot:'), 1)
                self.assertIn('rg/grep exit 1 means no matches', result.llm_text)
                if cap == 800:
                    self.assertIn('stdout-head', result.llm_text)
                    self.assertIn('specific-stderr-tail', result.llm_text)
                    self.assertIn('[output omitted]', result.llm_text)
                    self.assertLessEqual(len(result.invocation_result.llm_text), cap)
                snapshot = Path(result.snapshot_refs[0].path).read_text()
                facts, streams = snapshot.split('\n\n', 1)
                self.assertEqual(json.loads(facts.splitlines()[0]), result.structured)
                self.assertEqual(streams, f'stdout:\nstdout-head\n{1:06000d}\n\nstderr:\nstderr-head\n{2:06000d}\nspecific-stderr-tail\n')
                self.assertNotIn('Output snapshot:', snapshot)

    async def test_launch_failure_has_no_applied_effect_and_retains_cause(self):
        with tempfile.TemporaryDirectory() as root:
            result = await self.tool('run_shell', {'cmd': 'true', 'cwd': str(Path(root) / 'absent')})
        metadata = json.loads(result.llm_text.rsplit('Tool result metadata: ', 1)[1])
        self.assertEqual(result.structured['status'], 'failed')
        self.assertIn('shell spawn', result.llm_text)
        self.assertEqual(metadata['effect'], 'not_started')
        self.assertIn('command did not start', metadata['recovery'])

    async def test_terminal_failures_explain_status_without_erasing_effects(self):
        for args, status, hint in (
            ({'cmd': 'sleep 60', 'timeout_ms': 20, 'wait_ms': 5000}, 'timed_out', 'execution deadline'),
            ({'cmd': 'kill -TERM $$'}, 'exited', 'reported signal'),
        ):
            with self.subTest(status=status):
                result = await self.tool('run_shell', args)
                self.assertEqual(result.structured['status'], status)
                self.assertEqual(result.invocation_result.effect, EffectOutcome.APPLIED)
                self.assertIn(hint, result.llm_text)
                await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
        record = self.runtime.registry_generation.record_for_alias('run_shell')
        for status, hint in (('cancelled', 'does not undo'), ('failed', 'execution failed')):
            with self.subTest(status=status):
                result = self.runtime.deliver_invocation_result(record, new_tool_call(name='run_shell', args={}),
                    output_result({'status': status, 'returncode': -15, 'error': 'specific backend cause',
                                   'stdout': 'partial output'}), budget=None, turn_id='test')
                text = self.runtime._render_invocation_for_llm(result)
                self.assertEqual(result.effect, EffectOutcome.APPLIED)
                self.assertIn('specific backend cause', text)
                self.assertIn('partial output', text)
                self.assertIn(hint, text)

    async def test_output_save_failure_keeps_root_for_model_and_chain_in_logs(self):
        try:
            raise PermissionError('underlying output-store cause')
        except PermissionError as cause:
            error = ValueError('save failed ' + 'x' * 5000 + ' diagnostic-tail')
            error.__cause__ = cause
        with self.assertLogs('pal.failure.diagnostics', level='WARNING') as logs, patch(
                'pal_shell_native.snapshot_delivery.materialize_delivery', side_effect=error):
            result = await self.tool('run_shell', {'cmd': 'printf retained'})
        self.assertIn('underlying output-store cause', result.llm_text)
        self.assertNotIn('diagnostic-tail', result.llm_text)
        self.assertNotIn('Traceback', result.llm_text)
        self.assertIn('diagnostic-tail', '\n'.join(logs.output))
        action = result.invocation_result.affordances[0]
        recovered = await self.tool(action.tool, dict(action.arguments))
        self.assertIn('retained', recovered.llm_text)

    async def test_unconfirmed_execution_reports_reconciliation_failure_too(self):
        owner = self.runtime.shell_owner
        unknown = RemoteFailure('transport_lost', 'submission confirmation lost', effect='unknown', operation_id='op')
        with patch.object(owner.shell, 'run', side_effect=unknown), patch.object(
                owner.shell, 'reconcile', side_effect=ValueError('specific journal query failure')):
            result = await self.tool('run_shell', {'cmd': 'true'})
        self.assertFalse(result.ok)
        self.assertEqual(result.invocation_result.effect, EffectOutcome.UNKNOWN)
        self.assertIn('submission confirmation lost', result.llm_text)
        self.assertIn('specific journal query failure', result.llm_text)
        self.assertIn('Do not repeat it automatically', result.llm_text)

    async def test_running_sessions_remain_inspectable_after_other_execution(self):
        started = await self.tool('run_shell', {'cmd': 'sleep 60', 'wait_ms': 0})
        self.assertTrue(started.ok, started.llm_text)
        independent = await self.tool('run_shell', {'cmd': 'true'})
        self.assertTrue(independent.ok, independent.llm_text)
        inspected = await self.tool('call_tool', {'name': 'inspect_shell_status', 'args': {}})
        self.assertTrue(inspected.ok, inspected.llm_text)
        sessions = {item['session_id']: item for item in inspected.structured['sessions']}
        self.assertIn(started.structured['session_id'], sessions)
        self.assertEqual(sessions[started.structured['session_id']]['last_observed_status'], 'running')
        stopped = await self.tool('call_tool', {'name': 'terminate_shell_session', 'args': {'session_id': started.structured['session_id']}})
        self.assertTrue(stopped.ok, stopped.llm_text)

    async def test_failed_normalization_preserves_cause_and_reexports_without_reexecution(self):
        with tempfile.TemporaryDirectory() as root:
            marker = Path(root) / 'executions'
            inspect = {'name': 'inspect_shell_status', 'args': {}}
            empty = await self.tool('call_tool', inspect)
            self.assertFalse(empty.invocation_result.affordances)
            original = self.runtime._normalize_invocation_result
            def fail(record, call, raw, **kwargs):
                if native_action(record):
                    return FailedResult(error_code='output_validation_failed', error='number requires integer',
                        llm_text='Validation error: number requires integer', effect=EffectOutcome.APPLIED,
                        retry=RetryDirective.RECONCILE_FIRST)
                return original(record, call, raw, **kwargs)
            with patch.object(self.runtime, '_normalize_invocation_result', side_effect=fail):
                result = await self.tool('run_shell', {'cmd': f'printf once >> {shlex.quote(str(marker))}; printf retained-evidence'})
            self.assertFalse(result.ok)
            self.assertIn('number requires integer', result.llm_text)
            self.assertIn('Do not rerun', result.llm_text)
            self.assertIn('output_ref', result.llm_text)
            actions = result.invocation_result.affordances
            action = next(a for a in actions if a.arguments.get('name') == 'read_shell_session')
            status = await self.tool('call_tool', inspect)
            offered, = status.invocation_result.affordances
            self.assertEqual(offered.arguments, action.arguments)
            recovered = await self.tool(offered.tool, dict(offered.arguments))
            self.assertTrue(recovered.ok, recovered.llm_text)
            self.assertIn('retained-evidence', recovered.llm_text)
            await asyncio.gather(*tuple(self.runtime.shell_owner.observations.acking.values()))
            settled = await self.tool('call_tool', inspect)
            self.assertFalse(settled.invocation_result.affordances)
            self.assertEqual(marker.read_text(), 'once')

    async def test_start_and_shutdown_do_not_claim_completed_readiness(self):
        provider = RemoteTargetProvider()
        route = {'target': 1, 'target_name': 'remote', 'binding': 'configured-target'}
        port = SimpleNamespace(
            call=AsyncMock(return_value={'returncode': 7, 'status': 'start_action_completed', 'target': 1, 'readiness': 'unverified'}),
            resolve=AsyncMock(return_value=route))
        shell = SimpleNamespace(_port=lambda: port, privileged=AsyncMock(return_value={'status': 'unknown'}))
        execution = SimpleNamespace(shell_owner=SimpleNamespace(shell=shell))
        call = IntrospectionCall(name='op_exec_remote_start', args={'target': 1, 'action': 'wake'}, meta={'execution_runtime': execution})
        result = await provider.remote_start_async(call)
        self.assertNotEqual(result.status, 'ok')
        self.assertEqual(result.structured['readiness'], 'unverified')
        self.assertFalse(result.affordances)
        result = await provider.remote_power_async(call)
        self.assertNotEqual(result.status, 'ok')
        self.assertFalse(result.structured['shutdown_confirmed'])
        port.resolve.assert_awaited_once_with(1)
        shell.privileged.assert_awaited_once_with(1, 'shutdown', target_route=route, turn_id='')
        shell.privileged.return_value = {'status': 'accepted'}
        result = await provider.remote_power_async(call)
        self.assertEqual(result.status, 'ok')
        self.assertFalse(result.structured['shutdown_confirmed'])


class SessionContractReviewTests(unittest.TestCase):
    def test_action_matrix_and_output_reference_rules(self):
        accepted = [
            {'session_id': 1, 'action': 'read', 'wait_ms': 0},
            {'session_id': 1, 'action': 'write', 'text': ''},
            {'session_id': 1, 'action': 'resize', 'rows': 30, 'columns': 80},
            {'session_id': 1, 'action': 'watch', 'wait_ms': 1, 'extend_by_ms': 0},
            {'session_id': 1, 'action': 'extend', 'extend_by_ms': 1},
            {'output_ref': 'saved', 'action': 'read'}, {'output_ref': 'saved', 'action': 'release'},
        ]
        schema = NativeSessionInput.model_json_schema()
        for args in accepted:
            self.assertTrue(Draft202012Validator(schema).is_valid(args), args)
            self.assertIsNotNone(NativeSessionInput.model_validate(args))
        rejected = [
            {'session_id': 1, 'action': 'write', 'text': '', 'wait_ms': 0},
            {'session_id': 1, 'action': 'read', 'extend_by_ms': 1},
            {'session_id': 1, 'action': 'resize', 'rows': 30},
            {'session_id': 1, 'action': 'watch', 'wait_ms': 0},
            {'session_id': 1, 'action': 'extend', 'extend_by_ms': 0},
            {'session_id': 1, 'output_ref': 'saved'}, {'output_ref': 'saved', 'wait_ms': 0}, {},
        ]
        for args in rejected:
            self.assertFalse(Draft202012Validator(schema).is_valid(args), args)
            with self.subTest(args=args), self.assertRaises(ValueError):
                NativeSessionInput.model_validate(args)


class RemoteDiagnosticsTests(unittest.IsolatedAsyncioTestCase):
    def config(self, **kwargs):
        return Target(target=1, name='test', socket_path='/missing/socket', client_id='client', client_key='/missing/key', worker_id='worker', **kwargs)

    async def test_start_stderr_is_bounded_and_unknown_readiness_is_explicit(self):
        import sys
        slot = RemoteSlot(self.config(start_actions={'wake': [sys.executable, '-c', "import sys; sys.stderr.write('x'*20000+'specific-start-failure'); sys.exit(7)"]}))
        try:
            result = await slot.start('wake')
            self.assertEqual(result['returncode'], 7)
            self.assertEqual(result['readiness'], 'unverified')
            # The bounded preview may omit the tail; the retained file must not.
            stderr = Path(result['stderr_path']).read_text()
            self.assertEqual(stderr, 'x' * 20000 + 'specific-start-failure')
            self.assertEqual(result['stderr_bytes'], len(stderr.encode()))
            self.assertIn('Complete streams are retained', result['output_note'])
            self.assertLess(len(result['stderr']), 2100)
        finally:
            await slot.close()

    async def test_connection_setup_retains_os_failure_reason(self):
        slot = RemoteSlot(self.config())
        try:
            with patch.object(slot, '_connect', side_effect=PermissionError(errno.EACCES, 'socket permission denied')):
                with self.assertRaises(RemoteError) as caught:
                    await slot.request('metadata', {})
            self.assertIn('socket permission denied', str(caught.exception))
        finally:
            await slot.close()

    async def test_start_does_not_wait_for_daemon_inheriting_stderr(self):
        import asyncio
        import os
        import signal
        import sys
        with tempfile.TemporaryDirectory() as root:
            pid_file = Path(root) / 'child.pid'
            script = (
                "import os,sys,time; from pathlib import Path; child=os.fork(); "
                f"Path({str(pid_file)!r}).write_text(str(child)) if child else None; "
                "sys.stderr.write('wake completed\\n') if child else None; "
                "sys.exit(0) if child else time.sleep(60)"
            )
            slot = RemoteSlot(self.config(start_actions={'wake': [sys.executable, '-c', script]}))
            try:
                result = await asyncio.wait_for(slot.start('wake'), 2)
                self.assertEqual(result['returncode'], 0)
                self.assertIn('wake completed', result['stderr'])
                self.assertEqual(result['readiness'], 'unverified')
            finally:
                if pid_file.exists():
                    os.kill(int(pid_file.read_text()), signal.SIGKILL)
                await slot.close()

    async def test_ssh_failure_and_disconnect_do_not_wait_for_inherited_stderr(self):
        import asyncio
        import os
        import signal
        import sys
        original_spawn = asyncio.create_subprocess_exec
        with tempfile.TemporaryDirectory() as root:
            pid_file = Path(root) / 'ssh-child.pid'
            script = (
                "import os,sys,time; from pathlib import Path; child=os.fork(); "
                f"Path({str(pid_file)!r}).write_text(str(child)) if child else None; "
                "sys.stderr.write('specific SSH authentication failure\\n') if child else None; "
                "sys.exit(7) if child else time.sleep(60)"
            )
            async def fake_ssh(*args, **kwargs):
                return await original_spawn(sys.executable, '-c', script, **kwargs)
            slot = RemoteSlot(self.config(ssh_host='example.test', ssh_identity='/identity', known_hosts='/hosts'))
            try:
                with patch('asyncio.create_subprocess_exec', side_effect=fake_ssh):
                    with self.assertRaises(RemoteError) as caught:
                        await asyncio.wait_for(slot._connect(), 2)
                self.assertIn('specific SSH authentication failure', str(caught.exception))
                await asyncio.wait_for(slot.close(), 2)
                self.assertIsNone(slot.tunnel)
                self.assertIsNone(slot.tunnel_diagnostics)
            finally:
                if pid_file.exists():
                    os.kill(int(pid_file.read_text()), signal.SIGKILL)
                await slot.close()

    async def test_live_ssh_disconnect_reaps_parent_without_waiting_for_child_stderr(self):
        import asyncio
        import os
        import signal
        import sys
        with tempfile.TemporaryDirectory() as root:
            pid_file = Path(root) / 'ssh-child.pid'
            script = (
                "import os,time; from pathlib import Path; child=os.fork(); "
                f"Path({str(pid_file)!r}).write_text(str(child)) if child else None; "
                "time.sleep(60)"
            )
            slot = RemoteSlot(self.config())
            slot.tunnel, slot.tunnel_stderr_transport, slot.tunnel_diagnostics = await slot._spawn_with_stderr(
                [sys.executable, '-c', script], slot.tunnel_stderr)
            parent = slot.tunnel
            try:
                async with asyncio.timeout(2):
                    while not pid_file.exists():
                        await asyncio.sleep(.01)
                await asyncio.wait_for(slot.close(), 2)
                self.assertIsNotNone(parent.returncode)
                self.assertIsNone(slot.tunnel)
                self.assertIsNone(slot.tunnel_diagnostics)
            finally:
                if pid_file.exists():
                    os.kill(int(pid_file.read_text()), signal.SIGKILL)
                await slot.close()
