"""Resident-facing shell ownership: reports, recovery, handoff and reset."""
from __future__ import annotations

import asyncio
import json
from pathlib import Path
import shlex
import tempfile
import unittest
from unittest.mock import patch

from pal.execution import register_with_core
from pal.execution.contracts import ToolCallBudget
from pal.llm.ir import LLMMessageIR, MessageRole
from pal.memory import MemoryService, register_with_core as register_memory
from pal.shared.tool_protocol import new_tool_call
from pal_shell_native.runtime import NativeExecutionRuntime
from shell_host import ShellHost


class ProductionTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.runtime = NativeExecutionRuntime()
        self.core = ShellHost(self.runtime)
        self.memory = MemoryService()
        register_with_core(self.core.context)
        register_memory(self.core.context, self.memory)
        self.core.publish_module_capabilities("execution")
        self.owner = self.runtime.shell_owner

    async def asyncTearDown(self):
        await self.runtime.shutdown_async()
        self.core.close()

    async def tool(self, name, args=None, *, budget=None, turn_id="origin"):
        return await self.runtime.execute_tool_async(new_tool_call(name=name, args=args or {}), budget=budget, turn_id=turn_id)

    async def session(self, sid, **args):
        action = args.pop("action", "read")
        return await self.tool("call_tool", {"name": f"{action}_shell_session", "args": {"session_id": sid, **args}})

    async def wait_completion(self):
        async def wait():
            while not self.owner.shell._completions:
                await asyncio.sleep(.01)
        await asyncio.wait_for(wait(), 5)

    async def test_activity_reports_background_without_changing_shell_delivery(self):
        from pal.execution.activity import ExecutionActivityDecorator
        events = []
        self.runtime.activity_decorator = ExecutionActivityDecorator(lambda _: events.append)
        result = await self.tool("run_shell", {"cmd": "sleep .2; printf observed", "wait_ms": 0})
        self.assertTrue(result.ok)
        self.assertEqual(events[-1]["status"], "background")
        sid = events[-1]["session_id"]
        self.assertGreater(sid, 0)
        terminal = await self.session(sid, action="read", wait_ms=5000)
        self.assertTrue(terminal.ok, terminal.text)
        self.assertEqual(events[-1]["status"], "succeeded")
        self.assertIn("observed", terminal.text)
        self.assertEqual(len(events), 4)

    async def test_real_entry_registration_and_pty(self):
        generation = self.runtime.registry_generation
        self.assertIn("wait_ms", generation.record_for_alias("run_shell").input_schema["properties"])
        self.assertIsNone(generation.record_for_alias("manage_shell_session"))
        self.assertNotIn('`read_shell_session` (indirect)', generation.record_for_alias("run_shell").compiled_description)
        self.assertIsNotNone(generation.record_for_alias("read_shell_session"))
        started = await self.tool("run_shell", {"cmd": "read -r line; printf '%s' \"$line\"", "tty": True, "wait_ms": 0})
        self.assertTrue(started.ok, started.text)
        sid = started.structured["session_id"]
        hint, = started.invocation_result.affordances
        self.assertEqual(hint.tool, "call_tool")
        self.assertEqual(hint.arguments, {"name": "read_shell_session", "args": {"session_id": sid, "wait_ms": 1000}})
        write = await self.session(sid, action="write", text="hello\n")
        self.assertTrue(write.ok, write.text)
        final = await self.session(sid, wait_ms=5000)
        self.assertTrue(final.ok, final.text)
        self.assertIn("hello", final.structured["stdout"])
        # Tool delivery schedules ACK cleanup without blocking its result.
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        status = await self.tool("call_tool", {"name": "inspect_shell_status", "args": {}})
        self.assertIn("sessions", status.structured)
        self.assertFalse(status.structured["sessions"])

    async def test_live_reads_and_invalid_session_have_result_specific_guidance(self):
        started = await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
        sid = started.structured["session_id"]
        hint = started.invocation_result.affordances[0]
        self.assertEqual(hint.tool, 'call_tool')
        self.assertEqual(hint.arguments, {'name': 'read_shell_session', 'args': {'session_id': sid, 'wait_ms': 1000}})
        for _ in range(2):
            read = await self.session(sid, action="read")
            self.assertFalse(read.invocation_result.affordances)
        invalid = await self.session(9223372036854775806, action="read")
        self.assertFalse(invalid.ok)
        self.assertIn("do not replay the command", invalid.invocation_result.recovery_hint)
        metadata = json.loads(invalid.llm_text.rsplit('Tool result metadata: ', 1)[1])
        self.assertEqual(metadata['error_code'], 'invalid_session')
        self.assertEqual(invalid.llm_text.count(invalid.invocation_result.recovery_hint), 1)
        self.assertIn('invalid_session', invalid.llm_text)

    async def test_empty_live_result_keeps_status_without_spilling(self):
        result = await self.runtime.execute_tool_async(new_tool_call(name="run_shell", args={
            "cmd": "sleep 60", "wait_ms": 0}),
            budget=ToolCallBudget(max_output_chars=10, preview_chars=10))
        self.assertTrue(result.ok, result.text)
        self.assertFalse(result.snapshot_refs)
        self.assertEqual(result.invocation_result.llm_text, "")
        header = json.loads(result.llm_text.split("Tool result metadata: ", 1)[1])["shell"]
        self.assertEqual(header["status"], "running")
        self.assertNotIn("request_id", header)
        self.assertNotIn("runtime_epoch", header)
        hints = result.invocation_result.affordances
        self.assertEqual(len(hints), 1)
        self.assertEqual(hints[0].arguments, {'name': 'read_shell_session', 'args': {
            'session_id': result.structured['session_id'], 'wait_ms': 1000}})
        self.assertTrue((await self.session(header["session_id"], action="terminate")).ok)

    async def test_output_recovery_is_internal_and_never_reexecutes_command(self):
        store = self.runtime.result_snapshots.capture_chunks
        attempts = []
        def fail_once(*args, **kwargs):
            attempts.append(kwargs)
            if len(attempts) == 1:
                raise OSError("test pager failure")
            return store(*args, **kwargs)
        self.runtime.result_snapshots.capture_chunks = fail_once
        with tempfile.TemporaryDirectory() as root:
            counter = Path(root) / "counter"
            call = new_tool_call(name="run_shell", args={"cmd": f"printf once >> '{counter}'; head -c 8000 /dev/zero"})
            budget = ToolCallBudget(max_output_chars=1000, preview_chars=500)
            result = await self.runtime.execute_tool_async(call, budget=budget)
            self.assertTrue(result.ok, result.text)
            self.assertGreaterEqual(len(attempts), 2)
            self.assertTrue(result.snapshot_refs)
            self.assertEqual(counter.read_text(), "once")
            await asyncio.gather(*tuple(self.owner.observations.acking.values()))
            self.assertFalse(self.owner.pending)
        for alias in ("shell_recover_output", "shell_reconcile"):
            self.assertIsNone(self.runtime.registry_generation.record_for_alias(alias))
        schema = self.runtime.registry_generation.record_for_alias('read_shell_session').input_schema
        self.assertNotIn('retry_notification', str(schema))

    async def test_persistent_snapshot_failure_preserves_operation_and_output(self):
        attempts = []
        def fail(*args, **kwargs):
            attempts.append(kwargs)
            raise OSError("pager unavailable")
        self.runtime.result_snapshots.capture_chunks = fail
        budget = ToolCallBudget(max_output_chars=100, preview_chars=50)
        call = new_tool_call(name="run_shell", args={"cmd": "head -c 101 /dev/zero"})
        from pal_shell_native.recovery import MAX_ATTEMPTS
        with patch('pal_shell_native.recovery.RETRY_DELAYS', (0,)):
            result = await self.runtime.execute_tool_async(call, budget=budget)
        self.assertTrue(result.ok)
        self.assertIn("pager unavailable", result.structured["output_error"])
        hints = result.invocation_result.affordances
        self.assertEqual(len(hints), 1)
        self.assertEqual(hints[0].arguments, {'name': 'read_shell_session', 'args': {'output_ref': call.call_id}})
        self.assertEqual(len(attempts), MAX_ATTEMPTS)
        self.assertFalse(self.owner.completion_blocked)
        self.assertNotIn('shell_recover_output', result.text)
        self.assertNotIn('acknowledg', result.text)
        released = await self.tool('call_tool', {'name': 'release_shell_session', 'args': {
            'output_ref': call.call_id}})
        self.assertTrue(released.ok, released.text)
        self.assertFalse(self.owner.pending)

    async def test_terminal_output_failure_retains_output_until_successful_read(self):
        started = await self.tool("run_shell", {"cmd": "sleep .03; printf done", "wait_ms": 0})
        sid = started.structured["session_id"]
        await self.wait_completion()
        materialize = self.owner.shell.materialize
        async def fail(event):
            raise OSError("cannot read output")
        self.owner.shell.materialize = fail
        result = await self.session(sid)
        self.assertTrue(result.ok)
        self.assertEqual(result.structured['status'], 'exited')
        self.assertEqual(result.structured['returncode'], 0)
        self.assertIn('output_error', result.structured)
        self.assertTrue(self.owner.pending)
        self.owner.shell.materialize = materialize
        await asyncio.sleep(0)
        self.assertFalse(self.owner.observations.acking)
        self.assertIn(sid, self.owner.sessions)
        recovered = await self.session(sid)
        self.assertIn('done', recovered.text)
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        self.assertFalse(self.owner.pending)
        self.assertFalse(self.owner.sessions)

    async def test_reset_closes_sessions_and_accepts_new_commands(self):
        result = await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
        sid = result.structured["session_id"]
        port = self.core.context.module_registry.require("execution").runtime_state_port
        payload = port.snapshot_state()
        with self.assertRaisesRegex(RuntimeError, "Reset native shell sessions"):
            port.prepare_restore_state(payload)
        await port.reset_state("soft_reset")
        stale = await self.session(sid)
        self.assertFalse(stale.ok)
        new = await self.tool("run_shell", {"cmd": "printf reset"})
        self.assertTrue(new.ok, new.text)
        self.assertEqual(new.structured["stdout"], "reset")

    async def test_production_overlay_shares_sessions_and_allows_new_execution(self):
        from pal.bunshin.scoped_execution import _ExecutionOverlay
        record = self.runtime.registry_generation.record_for_alias("run_shell")
        overlay = _ExecutionOverlay(self.runtime, [record.canonical_path], guidance_overrides={})
        self.assertIs(overlay.runtime.shell_owner, self.owner)
        await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
        result = await overlay.runtime.execute_tool_async(new_tool_call(name="run_shell", args={"cmd": "true"}))
        self.assertTrue(result.ok, result.text)
        self.assertEqual(result.structured["returncode"], 0)

    async def test_shutdown_quiesces_native_before_execution_snapshot(self):
        await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
        await self.runtime.prepare_shutdown_async()
        port = self.core.context.module_registry.require("execution").runtime_state_port
        self.assertIn("logical_execution", port.snapshot_state())
        self.assertTrue(self.owner.closed)

    async def test_snapshot_allows_foreground_before_session_handoff(self):
        task = asyncio.create_task(self.tool("run_shell", {"cmd": "sleep 60"}))
        try:
            async def started():
                while self.owner._shell is None or not self.owner.shell._foreground:
                    await asyncio.sleep(.01)
            await asyncio.wait_for(started(), 5)
            port = self.core.context.module_registry.require("execution").runtime_state_port
            self.assertFalse(self.owner.sessions)
            self.assertIn("logical_execution", port.snapshot_state())
            self.assertTrue(self.owner.has_work)
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)
        self.assertFalse(self.owner.input_leases)

    async def test_running_shell_does_not_block_resident_history_saves(self):
        from pal.core.runtime_state import RuntimeSnapshotCoordinator, runtime_spec_hash
        from pal.llm.ir import TextPartIR
        from pal.memory.persistence.journal import ResidentJournalStore
        from pal.memory.persistence.owner import ResidentHistory
        from pal.memory.runtime_state import MemoryRuntimeStatePort

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.runtime.configure_runtime_root(root)
            self.memory.begin_l1_turn("origin", user_text="keep this conversation")
            result = await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
            self.assertTrue(result.ok, result.text)
            sid = result.structured["session_id"]
            registry = self.core.context.module_registry
            history = ResidentHistory(root, self.core.context, self.core.state.diagnostics,
                coordinator=RuntimeSnapshotCoordinator(registry),
                spec_hash=lambda: runtime_spec_hash(registry))
            self.assertTrue(await history.checkpoint_async("submission"), history.last_error)
            sequence = history.store.sequence
            self.memory.stream_l1_assistant("origin", LLMMessageIR(
                role=MessageRole.ASSISTANT, parts=(TextPartIR("new reply while shell runs"),)))
            self.assertTrue(await history.checkpoint_async("round"), history.last_error)
            self.assertGreater(history.store.sequence, sequence)

            saved = ResidentJournalStore(root).read()
            recovered = MemoryService()
            port = MemoryRuntimeStatePort(recovered)
            port.install_prepared_state(port.prepare_restore_state(saved["modules"]["memory"]["payload"]))
            self.assertEqual(recovered.history.turns[0].messages[-1].text, "new reply while shell runs")
            self.assertTrue(self.owner.has_work)
            self.assertIn(sid, self.owner.sessions)
            self.assertEqual(self.owner.sessions[sid]["latest_status"], "running")

    async def test_snapshot_allows_completed_shell_with_pending_output(self):
        result = await self.tool("run_shell", {"cmd": "printf retained", "wait_ms": 0})
        self.assertTrue(result.ok, result.text)
        await self.wait_completion()
        self.assertTrue(self.owner.has_work)
        port = self.core.context.module_registry.require("execution").runtime_state_port
        self.assertIn("logical_execution", port.snapshot_state())
        self.assertTrue(self.owner.has_work)
        self.assertTrue(self.owner.shell._completions)

    async def test_running_shell_keeps_request_snapshot_after_compact_and_new_request(self):
        import shlex
        from pal.memory.turn_ir import L1TurnIR, L1TurnState
        from pal.llm.ir import TextPartIR
        store = self.runtime.result_snapshots
        history = self.memory.l1_store.turns
        ref = store.capture('held input', call_id='source', lifetime='s')
        history.append(L1TurnIR(turn_id='source', state=L1TurnState.SETTLED, messages=(
            LLMMessageIR(role=MessageRole.USER, parts=(TextPartIR('source'),),
                metadata={'result_snapshots': [ref.to_dict()]}),)))
        store.pin_history_request(history, 'origin')
        store.finish_references((ref,))
        with tempfile.TemporaryDirectory() as root:
            gate = Path(root) / 'go'
            cmd = f"while [ ! -f {shlex.quote(str(gate))} ]; do sleep .02; done; cat {shlex.quote(ref.path)}"
            result = await self.tool('run_shell', {'cmd': cmd, 'wait_ms': 0})
            sid = result.structured['session_id']
            history.clear()
            store.pin_history_request(history, 'origin')
            store.finish_turn('origin')
            self.assertTrue(Path(ref.path).exists())
            gate.touch()
            terminal = await self.session(sid, wait_ms=5000)
            self.assertIn('held input', terminal.text)
            self.assertFalse(Path(ref.path).exists())
            self.assertFalse(self.owner.input_leases)

