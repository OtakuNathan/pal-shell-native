from __future__ import annotations

import asyncio
import json
from pathlib import Path
import tempfile
import threading
import unittest
from unittest.mock import patch

from pal.core.runtime import PalCore
from pal.core.main_context import MainContext
from pal.core.turns import TurnContinuation, LLMPreflightEffect, LLMRequestEffect, MailboxReplyEffect, EffectResult
from pal.execution import register_with_core
from pal.execution.contracts import ToolCallBudget
from pal.execution.tool_facade import FailedResult, EffectOutcome, RetryDirective
from pal_shell_native.runtime import NativeExecutionRuntime
from pal_shell_native.events import attach_completion_source
from pal.foundation import EventEnvelope
from pal.llm import LLMPreflightAdvice, generation_result_from_values
from pal.llm.ir import LLMMessageIR, MessageRole
from pal.memory import MemoryService, register_with_core as register_memory
from pal.shared import ChannelEnvelope, TurnDeliveryBinding, EndpointConfig, ResponseHandle, RuntimeStatus
from pal.shared.tool_protocol import new_tool_call, ToolResultIR


class ProductionTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.runtime = NativeExecutionRuntime()
        self.core = PalCore(context=MainContext(execution_runtime=self.runtime))
        self.memory = MemoryService()
        register_with_core(self.core.context)
        register_memory(self.core.context, self.memory)
        self.core.publish_module_capabilities("execution")
        attach_completion_source(self.core, self.runtime)
        self.owner = self.runtime.shell_owner
        self.replies = []
        self.model_inputs = []
        self.model_turn_ids = []
        original = self.core._execute_turn_effect_async
        async def fake_model(continuation, effect):
            if isinstance(effect, LLMPreflightEffect):
                self.core.turn_executor._begin_l1_turn(continuation, effect.assembly_context)
                return EffectResult(status="ok", payload=LLMPreflightAdvice(status="ready"))
            if isinstance(effect, LLMRequestEffect):
                # Stub only the remote model, not the production prompt projection.
                self.runtime.prepare_prompt_context(self.memory, continuation,
                    context_view=self.memory.l1_context_view(continuation.turn_id))
                opening = effect.assembly_context.event.payload
                identity = getattr(opening, "metadata", {}).get("observation_id")
                if identity:
                    opening = self.memory.l1_store.turns.message(continuation.turn_id, identity)
                self.model_inputs.append(opening)
                self.model_turn_ids.append(continuation.turn_id)
                return EffectResult(status="ok", payload=generation_result_from_values(text="completion received"))
            if isinstance(effect, MailboxReplyEffect):
                self.replies.append((continuation.delivery_binding, effect.text))
                return EffectResult(status=RuntimeStatus.QUEUED, text=effect.text)
            return await original(continuation, effect)
        self.core._execute_turn_effect_async = fake_model
        self.core.main_loop.bind_async_loop()

    async def asyncTearDown(self):
        await self.runtime.shutdown_async()
        self.core.close()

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

    async def tool(self, name, args=None, *, budget=None, turn_id="origin"):
        return await self.runtime.execute_tool_async(new_tool_call(name=name, args=args or {}), budget=budget, turn_id=turn_id)

    async def session(self, sid, **args):
        action = args.pop("action", "read")
        return await self.tool("call_tool", {"name": f"{action}_shell_session", "args": {"session_id": sid, **args}})

    def origin(self, call):
        event = EventEnvelope(event_kind="user.message", source_kind="channel", payload={"text": "build"}, event_id="origin")
        binding = TurnDeliveryBinding(endpoint=EndpointConfig(endpoint_id="test", channel_kind="socket", binding_key="test"),
            response_handle=ResponseHandle(endpoint_id="test", reply_target={"connection_id": "original"}), control_scope_key="test:original")
        continuation = TurnContinuation(turn_id="origin", program=iter(()), correlation_id="origin", opening_event=event, delivery_binding=binding)
        self.core.state.active_turns["origin"] = continuation
        self.memory.begin_l1_turn("origin", user_text="build")
        self.memory.upsert_l1_assistant("origin", LLMMessageIR(role=MessageRole.ASSISTANT, parts=(call,)))
        return continuation

    async def commit_origin(self, continuation, call, result):
        await self.core.turn_executor._append_l1_tool_result_async(continuation, call, result)
        self.memory.settle_l1_turn("origin")
        self.core.state.active_turns.pop("origin", None)

    async def wait_completion(self):
        async def wait():
            while not self.owner.shell._completions:
                await asyncio.sleep(.01)
        await asyncio.wait_for(wait(), 5)

    async def pump(self):
        await asyncio.gather(*tuple(self.owner.observations.preparing.values()))
        self.core.main_loop.drain_ready_sources(self.core.context)
        while event := self.core.main_loop.pop():
            await self.core.main_loop.dispatcher.dispatch_async(event, self.core.context)
        await asyncio.gather(*list(self.owner.events.tasks))
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        await asyncio.sleep(0)

    async def test_unwatch_after_resident_claim_releases_it_for_a_new_watch(self):
        call = new_tool_call(name='run_shell', args={'cmd': 'sleep 60', 'wait_ms': 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id='origin')
        sid = result.structured['session_id']
        await self.commit_origin(origin, call, result)
        await self.session(sid, action='watch', wait_ms=10)
        await self.wait_completion()
        await asyncio.gather(*tuple(self.owner.observations.preparing.values()))
        event = self.owner.events.drain(self.core.context)[0]
        self.assertIn(sid, self.owner.observations.claims)
        await self.session(sid, action='unwatch')
        await self.owner.events.handle(event, self.core.context)
        self.assertNotIn(sid, self.owner.observations.claims)
        self.assertNotIn(sid, self.owner.events.in_flight)
        await self.session(sid, action='watch', wait_ms=10)
        await self.wait_completion()
        await self.pump()
        self.assertEqual(len(self.model_inputs), 1)

    async def test_resident_event_does_not_cover_a_newer_state_snapshot(self):
        from pal_shell_native.observation_owner import NAMESPACE
        call = new_tool_call(name='run_shell', args={'cmd': 'sleep 60', 'wait_ms': 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id='origin')
        sid = result.structured['session_id']
        await self.commit_origin(origin, call, result)
        await self.session(sid, action='watch', wait_ms=10)
        await self.wait_completion()
        event = self.owner.observations.pending[sid]
        await asyncio.gather(*tuple(self.owner.observations.preparing.values()))
        # A later host read knows more state than the captured event delivers.
        self.owner.observations.record({**event.result, 'has_deadline': True, 'remaining_ms': 1000, 'elapsed_ms': event.result.get('elapsed_ms', 0)})
        await self.pump()
        turn = next(t for t in self.memory.l1_store.turns.turns if t.turn_id == self.model_turn_ids[0])
        coverage = turn.metadata['observation_coverage'][NAMESPACE]
        # The common prompt projector can include newer state separately.
        # It must not attribute that state revision to the older event.
        state_proof, = coverage['states'].values()
        event_proof, = coverage['events'].values()
        self.assertNotEqual(state_proof['message_id'], event_proof['message_id'])
        self.assertIn('no new output', self.memory.l1_store.turns.message(
            turn.turn_id, state_proof['message_id']).text)
        self.assertEqual(turn.metadata['observation_coverage'][NAMESPACE]['outputs'][
            next(iter(turn.metadata['observation_coverage'][NAMESPACE]['outputs']))]['stdout'], event.result['stdout_total'])

    async def test_multiple_watch_events_and_unwatch_do_not_replay_or_release_output(self):
        call = new_tool_call(name="run_shell", args={"cmd": "printf initial; sleep 60", "wait_ms": 30})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        sid = result.structured["session_id"]
        await self.commit_origin(origin, call, result)
        async def ensure_initial_output_delivered():
            while True:
                read = await self.session(sid, action="read", wait_ms=0)
                if read.structured.get("stdout") == "initial":
                    return
                await asyncio.sleep(.01)
        await asyncio.wait_for(ensure_initial_output_delivered(), 5)
        for count in (1, 2):
            watched = await self.session(sid, action="watch", wait_ms=10)
            self.assertTrue(watched.ok, watched.text)
            await self.wait_completion()
            await self.pump()
            self.assertEqual(len(self.model_inputs), count)
            self.assertIn(sid, self.owner.sessions)
            self.assertNotIn('initial', self.model_inputs[-1].text)
        self.assertNotEqual(self.model_inputs[0].message_id, self.model_inputs[1].message_id)
        await self.session(sid, action="watch", wait_ms=10)
        await self.wait_completion()
        self.owner.events.prepare(self.core.context)
        await self.session(sid, action="unwatch")
        await self.pump()
        self.assertEqual(len(self.model_inputs), 2)
        self.assertFalse(self.owner.sessions[sid]["watching"])
        await self.session(sid, action="terminate")
        await self.wait_completion()
        await self.pump()
        self.assertEqual(len(self.model_inputs), 2)
        self.assertFalse(self.owner.has_work)

    async def _paused_wait_delivery(self, action):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep 60", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        sid = result.structured["session_id"]
        await self.commit_origin(origin, call, result)
        entered, resume = asyncio.Event(), asyncio.Event()
        materialize = self.owner.shell.materialize
        async def paused(event):
            if event.get("event_kind") == "wait_expired":
                entered.set()
                await resume.wait()
            return await materialize(event)
        self.owner.shell.materialize = paused
        await self.session(sid, action="watch", wait_ms=10)
        await self.wait_completion()
        pump = asyncio.create_task(self.pump())
        try:
            await asyncio.wait_for(entered.wait(), 5)
            controlled = await self.session(sid, action=action)
            self.assertTrue(controlled.ok, controlled.text)
            if action == "terminate":
                await self.wait_completion()
            resume.set()
            await asyncio.wait_for(pump, 5)
            # Preparation can make the newer terminal event ready during this
            # pump or the next one. Only stale wait delivery is forbidden.
            self.assertLessEqual(len(self.model_inputs), 1 if action == "terminate" else 0)
            self.assertFalse(self.core.state.active_turns)
            await self.pump()
            self.assertEqual(len(self.model_inputs), 1 if action == "terminate" else 0)
            if action == "terminate":
                self.assertIn('"status":"cancelled"', self.model_inputs[0].text)
        finally:
            resume.set()
            await asyncio.gather(pump, return_exceptions=True)
            self.owner.shell.materialize = materialize

    async def test_unwatch_cancels_an_event_being_materialized(self):
        await self._paused_wait_delivery("unwatch")

    async def test_terminal_supersedes_wait_event_before_delivery(self):
        await self._paused_wait_delivery("terminate")

    async def test_real_entry_registration_and_pty(self):
        generation = self.runtime.registry_generation
        self.assertIn("wait_ms", generation.record_for_alias("run_shell").input_schema["properties"])
        self.assertIsNone(generation.record_for_alias("manage_shell_session"))
        self.assertIn('`read_shell_session` (indirect)', generation.record_for_alias("run_shell").compiled_description)
        started = await self.tool("run_shell", {"cmd": "read -r line; printf '%s' \"$line\"", "tty": True, "wait_ms": 0})
        self.assertTrue(started.ok, started.text)
        sid = started.structured["session_id"]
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

    async def test_completion_runs_real_continuation_after_committed_result(self):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep .03; printf completion", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin", budget=ToolCallBudget(max_output_chars=1000, preview_chars=500))
        self.assertTrue(result.ok, result.text)
        sid = result.structured["session_id"]
        self.assertFalse(self.owner.sessions[sid]["committed"])
        await self.wait_completion()
        await self.pump()
        self.assertFalse(self.model_inputs)
        await self.commit_origin(origin, call, result)
        before = self.memory.l1_store.turns.get("origin").messages
        finishing = asyncio.create_task(asyncio.Event().wait())
        self.core.state.turn_tasks["post-commit"] = finishing
        await self.pump()
        self.assertFalse(self.model_inputs, "notification must wait for post-turn checkpoint work")
        finishing.cancel()
        await asyncio.gather(finishing, return_exceptions=True)
        self.core.state.turn_tasks.pop("post-commit")
        await self.pump()
        self.assertFalse(self.owner.events.failures)
        self.assertEqual(len(self.model_inputs), 1)
        message = self.model_inputs[0]
        self.assertEqual(message.semantic_kind, "runtime_context_artifact")
        self.assertIn("completion", message.text)
        self.assertEqual(self.replies[0][0], origin.delivery_binding)
        self.assertEqual(self.memory.l1_store.turns.get("origin").messages, before)
        self.assertFalse(any(isinstance(part, ToolResultIR) for part in message.parts))
        self.assertFalse(self.owner.sessions)
        self.assertFalse(self.core.state.active_turns)

    async def test_resident_output_failure_delivers_bound_recovery(self):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep .05; printf retained", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        sid = result.structured["session_id"]
        await self.commit_origin(origin, call, result)
        await self.wait_completion()
        await asyncio.gather(*tuple(self.owner.observations.preparing.values()))
        event = self.owner.observations.pending[sid]
        identity = self.owner.observations.identity(event)
        self.owner.observations.prepared[identity] = OSError("output unavailable")
        await self.pump()
        self.assertEqual(len(self.model_inputs), 1)
        text = self.model_inputs[0].text
        self.assertIn('"name":"read_shell_session"', text)
        self.assertIn(f'"args":{{"session_id":{sid}}}', text)
        self.assertNotIn('manage_shell_session supports:', text)
        recovered = await self.session(sid, action="read")
        self.assertTrue(recovered.ok, recovered.text)
        self.assertIn("retained", recovered.text)
        self.assertFalse(recovered.invocation_result.affordances)

    async def test_background_nonzero_exit_delivers_recovery_to_model(self):
        call = new_tool_call(name='run_shell', args={'cmd': 'sleep .03; printf background-cause >&2; exit 7', 'wait_ms': 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id='origin')
        await self.commit_origin(origin, call, result)
        await self.wait_completion()
        await self.pump()
        text = self.model_inputs[0].text
        self.assertIn('"returncode":7', text)
        self.assertIn('background-cause', text)
        self.assertIn('rg/grep exit 1 means no matches', text)
        self.assertFalse(self.owner.pending)

    async def test_completion_normalization_failure_retains_specific_cause(self):
        call = new_tool_call(name='run_shell', args={'cmd': 'sleep .03; printf retained', 'wait_ms': 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id='origin')
        await self.commit_origin(origin, call, result)
        await self.wait_completion()
        failure = FailedResult(error_code='output_validation_failed', error='specific nested validation failure',
            llm_text='specific nested validation failure', effect=EffectOutcome.APPLIED,
            retry=RetryDirective.RECONCILE_FIRST)
        with patch.object(self.runtime, 'deliver_invocation_result', return_value=failure):
            await self.pump()
        self.assertIn('specific nested validation failure', self.model_inputs[0].text)
        self.assertTrue(self.owner.observations.failures)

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
        self.assertEqual(metadata['recovery'], invalid.invocation_result.recovery_hint)
        self.assertIn('invalid_session', invalid.llm_text)

    async def test_interrupt_before_l1_delivery_reaps_session(self):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep 60", "wait_ms": 0})
        self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        sid = result.structured["session_id"]
        path = Path(self.owner.pending[call.call_id].result["stdout_path"])
        await self.runtime.interrupt_turn("origin")
        self.assertFalse(path.exists())
        self.assertNotIn(sid, self.owner.sessions)
        stale = await self.session(sid)
        self.assertFalse(stale.ok)

    async def test_failed_completion_ack_retry_does_not_repeat_model_turn(self):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep .03; printf done", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        sid = result.structured["session_id"]
        await self.commit_origin(origin, call, result)
        await self.wait_completion()
        acknowledge = self.owner.shell.acknowledge_completion
        async def lose_reply(event):
            await acknowledge(event)
            raise OSError("lost acknowledgement reply")
        self.owner.shell.acknowledge_completion = lose_reply
        await self.pump()
        self.assertEqual(len(self.model_inputs), 1)
        self.assertFalse(self.owner.events.failures)
        self.assertFalse(self.owner.observations.acking)
        self.assertFalse(self.owner.has_work)
        self.owner.shell.acknowledge_completion = acknowledge
        self.owner.observations.retry_acknowledgements()
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        await self.pump()
        self.assertFalse(self.owner.events.failures)
        self.assertEqual(len(self.model_inputs), 1)
        self.assertFalse(self.core.state.active_turns)

    async def test_interrupt_after_l1_delivery_preserves_background(self):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep 60", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        await self.commit_origin(origin, call, result)
        await self.runtime.interrupt_turn("origin")
        live = await self.session(result.structured["session_id"])
        self.assertTrue(live.ok, live.text)
        self.assertEqual(live.structured["status"], "running")

    async def test_next_model_request_starts_while_release_is_blocked(self):
        from pal.shared import PromptAssemblyContext
        call = new_tool_call(name="run_shell", args={"cmd": "printf ready"})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        entered, resume = asyncio.Event(), asyncio.Event()
        original = self.owner.shell.release_output
        async def release(raw):
            entered.set()
            await resume.wait()
            await original(raw)
        self.owner.shell.release_output = release
        try:
            await asyncio.wait_for(self.commit_origin(origin, call, result), 2)
            await entered.wait()
            await self.core._execute_turn_effect_async(origin, LLMRequestEffect(
                assembly_context=PromptAssemblyContext(event=origin.opening_event)))
            self.assertEqual(len(self.model_inputs), 1)
            self.assertTrue(self.owner.observations.acking)
            self.assertFalse(self.owner.completion_blocked)
            self.assertTrue(self.memory.l1_store.turns.get('origin').messages)
        finally:
            resume.set()
            await asyncio.gather(*tuple(self.owner.observations.acking.values()))

    async def test_oneshot_files_wait_for_actual_l1_commit(self):
        call = new_tool_call(name="run_shell", args={"cmd": "printf preserved"})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        path = Path(self.owner.pending[call.call_id].result["stdout_path"])
        self.assertTrue(path.exists())
        await self.commit_origin(origin, call, result)
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        self.assertFalse(path.exists())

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

    async def test_native_local_release_waits_for_actual_pal_export_consumer(self):
        self.owner.defer_delivery = True
        loop = asyncio.get_running_loop()
        entered, gate = asyncio.Event(), threading.Event()
        capture = self.runtime.result_snapshots.capture_chunks
        def paused(chunks, **kwargs):
            loop.call_soon_threadsafe(entered.set)
            if not gate.wait(5):
                raise TimeoutError('test export gate')
            return capture(chunks, **kwargs)
        self.runtime.result_snapshots.capture_chunks = paused
        call = new_tool_call(name='run_shell', args={'cmd': 'printf retained; head -c 8000 /dev/zero'})
        task = asyncio.create_task(self.runtime.execute_tool_async(call, turn_id='origin',
            budget=ToolCallBudget(max_output_chars=100, preview_chars=30)))
        release = None
        try:
            await asyncio.wait_for(entered.wait(), 3)
            raw = self.owner.pending[call.call_id].result
            path = Path(raw['stdout_path'])
            release = asyncio.create_task(self.owner.shell.release_output(raw))
            await asyncio.sleep(.01)
            self.assertFalse(release.done())
            self.assertTrue(path.exists())
            self.assertGreater(self.owner.shell.output_cache.native.io_pending(), 0)
        finally:
            gate.set()
            result = await task
            if release is not None:
                await release
        self.assertTrue(result.ok, result.text)
        self.assertTrue(result.snapshot_refs)
        self.assertIn(b'retained', Path(result.snapshot_refs[0].path).read_bytes())
        self.assertFalse(path.exists())

    async def test_repeated_cancel_waits_for_export_thread_and_returns_its_reference(self):
        self.owner.defer_delivery = True
        loop = asyncio.get_running_loop()
        entered, gate = asyncio.Event(), threading.Event()
        capture = self.runtime.result_snapshots.capture_chunks
        finished = self.runtime.result_snapshots.finish_references
        created, retired = [], []
        def paused(chunks, **kwargs):
            loop.call_soon_threadsafe(entered.set)
            if not gate.wait(5):
                raise TimeoutError('test export gate')
            ref = capture(chunks, **kwargs)
            created.append(ref)
            return ref
        def retire(refs):
            retired.extend(refs)
            return finished(refs)
        self.runtime.result_snapshots.capture_chunks = paused
        self.runtime.result_snapshots.finish_references = retire
        call = new_tool_call(name='run_shell', args={'cmd': 'head -c 8000 /dev/zero'})
        task = asyncio.create_task(self.runtime.execute_tool_async(call, turn_id='origin',
            budget=ToolCallBudget(max_output_chars=100, preview_chars=30)))
        release = None
        try:
            await asyncio.wait_for(entered.wait(), 3)
            raw = self.owner.pending[call.call_id].result
            path = Path(raw['stdout_path'])
            task.cancel()
            await asyncio.sleep(.01)
            task.cancel()
            release = asyncio.create_task(self.owner.shell.release_output(raw))
            await asyncio.sleep(.01)
            self.assertFalse(task.done())
            self.assertFalse(release.done())
            self.assertTrue(path.exists())
            self.assertGreater(self.owner.shell.output_cache.native.io_pending(), 0)
        finally:
            gate.set()
            with self.assertRaises(asyncio.CancelledError):
                await task
            if release is not None:
                await release
        self.assertEqual(len(created), 1)
        self.assertEqual(retired.count(created[0]), 1)
        self.assertFalse(path.exists())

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

    async def test_recovery_can_use_materialized_output_after_lost_release_reply(self):
        call = new_tool_call(name="run_shell", args={"cmd": "printf preserved"})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin", budget=ToolCallBudget(max_output_chars=1, preview_chars=1))
        self.assertNotIn("stdout_bytes", self.owner.pending[call.call_id].result)
        release = self.owner.shell.release_output
        async def lose_reply(output):
            await release(output)
            raise OSError("release reply lost")
        self.owner.shell.release_output = lose_reply
        await self.commit_origin(origin, call, result)
        self.assertTrue(self.owner.pending[call.call_id].delivered)
        self.assertFalse(self.owner.completion_blocked)
        self.owner.shell.release_output = release
        self.core.state.active_turns.pop("origin", None)
        # The validated snapshot remains in the pager; cleanup never redelivers it.
        self.owner.observations.retry_acknowledgements()
        await asyncio.gather(*tuple(self.owner.observations.acking.values()))
        self.assertFalse(self.owner.pending)
        self.assertFalse(self.model_inputs)

    async def test_completion_resumes_user_message_queued_during_model_response(self):
        call = new_tool_call(name="run_shell", args={"cmd": "sleep .03; printf done", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        await self.commit_origin(origin, call, result)
        await self.wait_completion()
        entered, resume = asyncio.Event(), asyncio.Event()
        delegate = self.core._execute_turn_effect_async
        async def pause(continuation, effect):
            if isinstance(effect, LLMRequestEffect) and continuation.opening_event.event_kind == "execution.shell.completed":
                entered.set()
                await resume.wait()
            return await delegate(continuation, effect)
        self.core._execute_turn_effect_async = pause
        pump = asyncio.create_task(self.pump())
        try:
            await asyncio.wait_for(entered.wait(), 5)
            event = EventEnvelope(event_kind="user.message", source_kind="channel", payload={"text": "queued question"})
            envelope = ChannelEnvelope(event=event, endpoint=origin.delivery_binding.endpoint,
                                       response_handle=origin.delivery_binding.response_handle)
            await self.core.schedule_channel_turn_async(envelope)
            self.assertEqual(len(self.core.state.pending_channel_turns), 1)
            resume.set()
            await asyncio.wait_for(pump, 5)
            # The completion task releases its lease; the core pump admits queued work.
            await self.core.main_loop.run_once_async(self.core.context, self.core.state)
            # Drain a genuinely scheduled user turn, not another notification pump.
            await asyncio.gather(*list(self.core.state.turn_tasks.values()))
            self.assertFalse(self.core.state.pending_channel_turns)
            self.assertEqual(len(self.model_inputs), 2)
            self.assertIn("queued question", self.model_inputs[-1].text)
        finally:
            resume.set()
            await asyncio.gather(pump, return_exceptions=True)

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

    async def test_reset_reopens_observation_delivery_on_the_registered_source(self):
        source = self.owner.events
        old_ledger = self.owner.observations.ledger
        port = self.core.context.module_registry.require("execution").runtime_state_port
        for _ in range(2):
            await port.reset_state("soft_reset")
            self.assertIs(self.runtime.shell_owner, self.owner)
            self.assertIs(self.owner.events, source)
            self.assertIsNot(self.owner.observations.ledger, old_ledger)
            self.assertIs(source.pending, self.owner.observations.pending)
            self.assertIs(source.failures, self.owner.observations.failures)
            self.assertFalse(source.closed)
            old_ledger = self.owner.observations.ledger
        call = new_tool_call(name="run_shell", args={"cmd": "sleep .03; printf after-reset", "wait_ms": 0})
        origin = self.origin(call)
        result = await self.runtime.execute_tool_async(call, turn_id="origin")
        self.assertTrue(result.ok, result.text)
        await self.commit_origin(origin, call, result)
        await self.wait_completion()
        await self.pump()
        self.assertEqual(len(self.model_inputs), 1)
        self.assertIn("after-reset", self.model_inputs[0].text)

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

    async def test_disk_full_delivery_keeps_original_output_for_export_retry(self):
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as root:
            counter = Path(root) / 'counter'
            call = new_tool_call(name='run_shell', args={'cmd': f"printf once >> '{counter}'; head -c 8000 /dev/zero"})
            origin = self.origin(call)
            with patch.object(self.runtime.result_snapshots, 'capture_chunks', side_effect=OSError('disk full')), patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0)):
                result = await self.runtime.execute_tool_async(call, turn_id='origin', budget=ToolCallBudget(max_output_chars=1500, preview_chars=200))
                await self.commit_origin(origin, call, result)
                await asyncio.sleep(0)
            self.assertIn('disk full', '\n'.join(m.text for m in self.memory.l1_store.turns.get('origin').messages))
            self.assertFalse(self.owner.observations.acking)
            self.assertIn(call.call_id, self.owner.pending)
            sid = result.structured['session_id']
            hints = result.invocation_result.affordances
            self.assertEqual(len(hints), 1)
            self.assertEqual(hints[0].arguments['args'], {'session_id': sid} if sid else {'output_ref': call.call_id})
            recovered = await self.tool('call_tool', {'name': 'read_shell_session', 'args': {'session_id': sid} if sid else {'output_ref': call.call_id}},
                budget=ToolCallBudget(max_output_chars=1500, preview_chars=200))
            self.assertTrue(recovered.snapshot_refs)
            self.assertIn(b'\0' * 8000, Path(recovered.snapshot_refs[0].path).read_bytes())
            self.assertEqual(counter.read_text(), 'once')
            await asyncio.gather(*tuple(self.owner.observations.acking.values()))
            self.assertFalse(self.owner.pending)

    async def test_lost_output_ref_is_rediscovered_after_history_is_compacted(self):
        import shlex
        with tempfile.TemporaryDirectory() as root:
            counter = Path(root) / 'executions'
            call = new_tool_call(name='run_shell', args={
                'cmd': f'printf once >> {shlex.quote(str(counter))}; printf retained-evidence',
                'wait_ms': 5000,
            })
            origin = self.origin(call)
            with patch('pal_shell_native.snapshot_delivery.materialize_delivery', side_effect=OSError('disk unavailable')), patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0)):
                failed = await self.runtime.execute_tool_async(call, turn_id='origin')
                await self.commit_origin(origin, call, failed)
            self.assertEqual(failed.structured['session_id'], 0)
            self.assertFalse(self.owner.sessions)

            # Remove even the original error/handle: recovery must use live
            # inventory, without depending on a model-generated compact summary.
            self.memory.l1_store.turns.clear()
            self.memory.begin_l1_turn('after-compact', user_text='recover output')
            inventory = await self.tool('call_tool', {'name': 'inspect_shell_status', 'args': {}}, turn_id='after-compact')
            self.assertTrue(inventory.ok, inventory.llm_text)
            retained, = inventory.structured['retained_outputs']
            self.assertIn(retained['output_ref'], inventory.llm_text)
            recovered = await self.tool('call_tool', {'name': 'read_shell_session', 'args': {
                'output_ref': retained['output_ref'],
            }}, turn_id='after-compact')
            self.assertTrue(recovered.ok, recovered.llm_text)
            self.assertIn('retained-evidence', recovered.llm_text)
            self.assertEqual(counter.read_text(), 'once')
            await asyncio.gather(*tuple(self.owner.observations.acking.values()))
            inventory = await self.tool('call_tool', {'name': 'inspect_shell_status', 'args': {}}, turn_id='after-compact')
            self.assertEqual(inventory.structured['retained_outputs'], [])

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
