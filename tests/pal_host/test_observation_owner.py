from __future__ import annotations

import asyncio
from copy import deepcopy
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

from pal.execution import register_with_core
from shell_host import ShellHost
from pal.memory import MemoryService
from pal.llm.ir import LLMMessageIR, MessageRole
from pal.shared.tool_protocol import ToolResultIR, new_tool_call
from pal_shell_native.adapter import Completion
from pal_shell_native.observation_owner import NAMESPACE, session_key
from pal_shell_native.runtime import NativeExecutionRuntime


class Shell:
    def __init__(self):
        self._completions = {}
        self._consumed = set()
        self._foreground = {}
        self._pending = {}
        self.execution_work = False
        self.gate = asyncio.Event()
        self.gate.set()
        self.loads = 0
        self.acks = 0
        self.fail_ack = False

    async def materialize(self, raw):
        self.loads += 1
        await self.gate.wait()
        return {**deepcopy(raw), 'stdout_bytes': b'x' * raw['stdout_total'], 'stderr_bytes': b''}

    async def acknowledge_completion(self, event):
        self.acks += 1
        if self.fail_ack:
            raise OSError('ack transport unavailable')

    async def close(self):
        pass


class ObservationTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.runtime = NativeExecutionRuntime()
        self.core = ShellHost(self.runtime)
        register_with_core(self.core.context)
        self.core.publish_module_capabilities('execution')
        self.owner = self.runtime.shell_owner
        self.shell = Shell()
        self.owner._shell = self.shell
        self.obs = self.owner.observations
        self.owner.sessions[7] = dict(committed=True, watching=True, watch_generation=0,
            origin_turn='t', budget=None, cmd='test', latest_status='running', output_offsets={})
        self.memory = MemoryService()
        self.memory.begin_l1_turn('t', user_text='task')
        self.runtime.begin_tool_result_turn(turn_id='t', scope_key='test')
        self.continuation = SimpleNamespace(turn_id='t', delivery_binding=None)

    async def asyncTearDown(self):
        await self.runtime.shutdown_async()
        self.core.close()

    def raw(self, **changes):
        return dict(dict(session_id=7, output_id='out', runtime_epoch='epoch', event_sequence=0,
            watch_generation=0, watching=True, has_deadline=True, has_wake=False, elapsed_ms=10,
            remaining_ms=90, stdout_total=0, stderr_total=0, status='running', returncode=None), **changes)

    def project(self):
        self.obs.project(self.runtime, self.memory, self.continuation)

    def publish(self, **changes):
        event = Completion(7, 't', self.raw(**{'event_sequence': 1, 'event_kind': 'wait_expired', **changes}))
        self.shell._completions[7] = event
        self.obs.collect()
        return event

    async def prepared(self):
        await asyncio.gather(*tuple(self.obs.preparing.values()))

    def state(self):
        return self.memory.active_l1_turn('t').metadata['observation_coverage'][NAMESPACE]

    async def test_window_combines_ready_sessions_and_isolates_routes(self):
        from pal_shell_native.notification import observe
        packets = asyncio.Queue()
        for sid in range(7, 19):
            route = ("socket", "chat", "user", "a" if sid < 17 else "b")

            async def offer(text, route=route):
                packets.put_nowait((route[-1], text))
                return 1

            self.owner.sessions[sid] = dict(self.owner.sessions[7], resident_observation=offer,
                                            notification_route=route, origin_turn=str(sid), max_output_chars=1000 + sid)
            self.shell._completions[sid] = Completion(sid, str(sid), self.raw(
                session_id=sid, event_sequence=1, event_kind="wait_expired", has_deadline=False,
                remaining_ms=None, stdout_total=6000 if sid == 7 else 0))
        task = asyncio.create_task(observe(self.owner, .08))
        try:
            results = dict([await asyncio.wait_for(packets.get(), 2) for _ in range(2)])
            for key, expected in (('a', range(7, 17)), ('b', range(17, 19))):
                parts = results[key]
                self.assertIsInstance(parts, list)
                self.assertEqual(len(parts), len(expected))
                self.assertTrue(all(p.prefix.count("Shell wake event") == 1 for p in parts))
                for sid in expected:
                    part, = [p for p in parts if f'session_id={sid}.' in p.prefix]
                    self.assertEqual(part.max_output_chars, 1000 + sid)
            self.assertEqual("".join(p.prefix for p in results['b']).count("terminate_shell_session"), 1)
            await asyncio.gather(*tuple(self.obs.acking.values()))
            self.assertEqual(self.shell.acks, 12)
            self.assertFalse(self.obs.pending or self.obs.received or self.obs.claims)
            self.assertTrue(packets.empty())
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    async def test_terminal_only_projects_new_output_on_clean_exit(self):
        from pal_shell_native.notification import render
        self.owner.sessions[7]["output_offsets"] = {"stdout": 2}
        event = self.publish(status="exited", event_kind="terminal", returncode=0, stdout_total=6)
        await self.prepared()
        summary, body, failed, _ = render(self.obs, event, asyncio.get_running_loop().time())
        self.assertFalse(failed)
        self.assertEqual(summary, "Shell completion session_id=7.")
        self.assertEqual(body, "stdout:\nxxxx")

    async def test_large_diagnostic_does_not_displace_command_output(self):
        from pal_shell_native.notification import render
        event = self.publish(status="failed", event_kind="terminal", returncode=1,
                             error="故障" * 2000, stdout_total=6)
        await self.prepared()
        summary, body, _, _ = render(self.obs, event, asyncio.get_running_loop().time())
        self.assertEqual(body, "stdout:\nxxxxxx")
        self.assertIn("故障" * 2000, summary)
        self.assertIn("Error: 故障", summary)
        self.assertIn("Exit code: 1", summary)
        self.assertLess(len(summary.encode()), 16384)

    async def test_excessive_control_text_keeps_session_and_stdout(self):
        from pal_shell_native.notification import deliver
        packets = []
        async def offer(items):
            packets.extend(items)
            return 1
        self.owner.sessions[7]["resident_observation"] = offer
        self.publish(status="failed", event_kind="terminal", returncode=1,
                     error="大" * 5500, stdout_total=6)
        await self.prepared()
        await deliver(self.obs, [(0, 7)], asyncio.get_running_loop().time())
        item, = packets
        self.assertIn("session_id=7", item.prefix)
        self.assertIn("[tool_meta_limit]", item.prefix)
        self.assertEqual(item.text, "stdout:\nxxxxxx")
        await asyncio.gather(*self.obs.acking.values())
        self.assertEqual(self.shell.acks, 1)

    async def test_truncated_terminal_preserves_diagnostic_even_on_zero_exit(self):
        from pal_shell_native.notification import render
        event = self.publish(status="exited", event_kind="terminal", returncode=0, truncated=True)
        await self.prepared()
        summary, body, _, _ = render(self.obs, event, asyncio.get_running_loop().time())
        self.assertNotIn("Done", summary)
        self.assertIn("Output truncated by worker", summary)

    async def test_terminal_preempts_window_and_replaces_wait(self):
        from pal_shell_native.notification import observe
        delivered = asyncio.Queue()

        async def offer(text):
            delivered.put_nowait(text)
            return 1

        self.owner.sessions[7]['resident_observation'] = offer
        self.publish(has_deadline=False, remaining_ms=None)
        await self.prepared()
        task = asyncio.create_task(observe(self.owner, 1))
        try:
            await asyncio.sleep(.02)
            self.assertFalse(self.obs.claims)
            self.publish(event_sequence=2, status="exited", event_kind="terminal", returncode=0)
            item, = await asyncio.wait_for(delivered.get(), .5)
            text = item.prefix + item.text
            self.assertTrue(text.endswith("Shell completion session_id=7. Done"), text)
            self.assertNotIn("returncode", text)
            self.assertNotIn("wake event", text)
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    async def test_observation_refused_does_not_consume_newer_terminal(self):
        from pal_shell_native.notification import observe
        calls = []

        async def offer(text):
            calls.append(text)
            if len(calls) == 1:
                self.publish(event_sequence=2, status="failed", event_kind="terminal")
                return 3
            return 2

        self.owner.sessions[7]['resident_observation'] = offer
        self.publish(stdout_total=6)
        task = asyncio.create_task(observe(self.owner, 0))
        try:
            async with asyncio.timeout(2):
                while len(calls) < 2:
                    await asyncio.sleep(.01)
            self.assertIn("Shell completion", calls[1][0].prefix)
            self.assertFalse(self.obs.claims or self.obs.covered)
            self.assertEqual(self.shell.acks, 0)
            self.assertEqual(self.obs.pending[7].result["event_sequence"], 2)
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    async def test_partial_export_failure_and_ack_boundary(self):
        from pal_shell_native.notification import observe
        received = asyncio.Event()
        confirm = asyncio.Event()

        async def offer(text):
            self.assertEqual(len(text), 2)
            text = "".join(item.prefix + item.text for item in text)
            self.assertIn("Output unavailable", text)
            self.assertIn("session_id=8", text)
            received.set()
            await confirm.wait()
            return 1

        self.owner.sessions[7].update(resident_observation=offer, notification_route=("a", "b", "c", "d"))
        self.owner.sessions[8] = dict(self.owner.sessions[7])
        bad = self.publish(stdout_total=10)
        self.shell._completions[8] = Completion(8, "t", self.raw(
            session_id=8, event_sequence=1, event_kind="wait_expired", stdout_total=2))
        self.obs.collect()
        await self.prepared()
        self.obs.prepared[self.obs.identity(bad)] = OSError("storage failed")
        task = asyncio.create_task(observe(self.owner, 0))
        try:
            await asyncio.wait_for(received.wait(), 1)
            self.assertFalse(self.obs.covered or self.shell.acks)
            confirm.set()
            async with asyncio.timeout(1):
                while not self.shell.acks:
                    await asyncio.sleep(.01)
            self.assertEqual(self.shell.acks, 1)
            self.assertEqual(self.owner.sessions[8]["output_offsets"]["stdout"], 2)
            self.assertFalse(self.owner.sessions[7]["output_offsets"])
            self.assertIn(7, self.obs.failures)
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)
        self.assertFalse(self.obs.claims or self.obs.waiters)

    def test_window_config(self):
        from tempfile import TemporaryDirectory
        from pathlib import Path
        from pal_shell_native.notification import window_seconds
        with TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertEqual(window_seconds(root), 1)
            (root / "config").mkdir()
            cfg = root / "config/remote.toml"
            cfg.write_text("[observation]\nwindow_ms = 0")
            self.assertEqual(window_seconds(root), 0)
            cfg.write_text("[observation]\nwindow_ms = 1001")
            with self.assertRaises(ValueError):
                window_seconds(root)

    async def test_window_clock_and_advice(self):
        from pal_shell_native.notification import next_batch, guidance, Watch, progress
        s = self.owner.sessions[7]
        s['resident_observation'] = AsyncMock()
        event = self.publish(remaining_ms=5250)
        await self.prepared()
        start = self.obs.received[self.obs.identity(event)]
        windows = {}
        self.assertAlmostEqual(next_batch(self.obs, 1, windows)[0], start + .25)
        self.obs.received[self.obs.identity(event)] += .1
        self.assertAlmostEqual(next_batch(self.obs, 1, windows)[0], start + .25)
        for wait, suggested in [(5000,10000), (10000,20000), (20000,40000), (40000,60000)]:
            raw = self.raw(has_deadline=False, remaining_ms=None, elapsed_ms=wait)
            s["notification_watch"] = Watch(0, wait, progress(raw), 0)
            hint = guidance(raw, s, 0)
            self.assertIn(f"wait_ms={suggested}.", hint)
            self.assertIn("remaining: none", hint)
            self.assertNotIn("extend", hint)
        self.assertIn("wait_ms=5000.", guidance(dict(raw, stdout_total=1), s, 0))
        self.assertIn("wait_ms=5000.", guidance(dict(raw, watch_generation=1), s, 0))
        timed = dict(raw, has_deadline=True, remaining_ms=7000)
        self.assertIn("wait_ms=1200.", guidance(timed, s, 800))
        self.assertNotIn("wait_ms=", guidance(timed, s, 2000))

    async def test_stop_hint_only_consumed_after_accepted_delivery(self):
        from pal_shell_native.notification import deliver
        packets = []

        async def offer(text):
            packets.append(text[0].prefix)
            return 3 if len(packets) == 1 else 1

        session = self.owner.sessions[7]
        session["resident_observation"] = offer
        for sequence in (1, 2, 3):
            self.publish(event_sequence=sequence)
            await self.prepared()
            await deliver(self.obs, [(0, 7)], asyncio.get_running_loop().time())
            await asyncio.gather(*tuple(self.obs.acking.values()))
        self.assertEqual(["terminate_shell_session" in p for p in packets], [True, True, False])
        self.assertTrue(all("Still waiting" in p and "Done" not in p for p in packets))

    async def test_resident_wait_expired_offers_session_controls(self):
        from pal_shell_native.native_tools import ResidentShell
        delivered = asyncio.get_running_loop().create_future()

        async def offer(text):
            delivered.set_result(text)
            return 1

        self.owner.sessions[7]['resident_observation'] = offer
        self.publish()
        await self.prepared()
        observer = asyncio.create_task(ResidentShell._observe(SimpleNamespace(runtime=self.runtime, notification_window=1.0)))
        try:
            item, = await asyncio.wait_for(delivered, 2)
            text = item.prefix + item.text
            self.assertIn('Shell wake event', text)
            self.assertIn('extend_shell_session', text)
            self.assertIn('terminate_shell_session', text)
            self.assertIn('session_id=7', text)
        finally:
            observer.cancel()
            await asyncio.gather(observer, return_exceptions=True)

    async def test_fifty_clock_only_refreshes_are_silent_and_do_not_wake(self):
        self.obs.record(self.raw())
        self.project()
        before = self.memory.active_l1_turn('t')
        waiter = self.obs.park_or_ready()
        for count in range(50):
            self.obs.record(self.raw(elapsed_ms=10 + count, remaining_ms=90 - count))
            self.project()
        self.assertIs(self.memory.active_l1_turn('t'), before)
        self.assertEqual(self.obs.latest[7].revision, 1)
        self.assertFalse(waiter.done())
        waiter.cancel()

    async def test_refresh_failure_reaches_model_and_status_then_clears_on_fresh_evidence(self):
        self.obs.record(self.raw())
        self.project()
        try:
            raise ConnectionError('underlying state transport failure')
        except ConnectionError as cause:
            error = RuntimeError('cannot refresh state')
            error.__cause__ = cause
        self.shell.observe = AsyncMock(side_effect=error)
        self.obs.refresh()
        await asyncio.gather(*tuple(self.obs.refreshing.values()))
        self.project()
        text = self.memory.active_l1_turn('t').messages[-1].text
        self.assertIn('underlying state transport failure', text)
        self.assertIn('last observation', text)
        result = await self.runtime.execute_tool_async(new_tool_call(name='call_tool', args={
            'name': 'inspect_shell_status', 'args': {}}), turn_id='t')
        self.assertIn('underlying state transport failure', result.llm_text)
        before = self.memory.active_l1_turn('t')
        self.project()
        self.assertIs(self.memory.active_l1_turn('t'), before)
        self.shell.observe = AsyncMock(return_value=self.raw())
        self.obs.refresh()
        await asyncio.gather(*tuple(self.obs.refreshing.values()))
        self.project()
        self.assertNotIn('observation_error', self.obs.latest[7].raw)
        self.assertNotIn('observation_error', self.owner.sessions[7])
        self.assertNotIn('observation_error', self.memory.active_l1_turn('t').messages[-1].text)

    async def test_new_turn_reuses_visible_state_without_a_new_message(self):
        self.obs.record(self.raw())
        self.project()
        self.memory.settle_l1_turn('t')
        self.memory.begin_l1_turn('next', user_text='continue')
        self.continuation.turn_id = 'next'
        before = self.memory.active_l1_turn('next')
        self.project()
        self.assertEqual(self.memory.active_l1_turn('next').messages, before.messages)
        self.assertEqual(self.obs.latest[7].revision, 1)

    async def test_unwatched_live_resource_does_not_block_completion(self):
        from pal_shell_native.role_sessions import BunshinShellSessions
        driver = BunshinShellSessions(self.runtime)
        self.owner.sessions[7]['watching'] = False
        self.assertTrue(driver.resources_live)
        self.assertFalse(driver.has_work)
        async def check():
            pass
        self.assertEqual(await asyncio.wait_for(driver.wait_after_response(check), .5), '')

    async def test_newer_ack_is_not_swallowed_by_inflight_older_ack(self):
        gate = asyncio.Event()
        calls = []
        async def ack(event):
            calls.append(event.result['event_sequence'])
            if len(calls) == 1:
                await gate.wait()
        self.shell.acknowledge_completion = ack
        first = Completion(7, 't', self.raw(event_sequence=1))
        second = Completion(7, 't', self.raw(event_sequence=2, status='exited'))
        first_task = self.obs.acknowledge(first)
        await asyncio.sleep(0)
        self.assertIs(self.obs.acknowledge(first), first_task)
        second_task = self.obs.acknowledge(second)
        self.assertIsNot(first_task, second_task)
        gate.set()
        await second_task
        self.assertEqual(calls, [1, 2])
        self.assertFalse(self.obs.acking)
        self.assertNotIn(7, self.owner.sessions)

    async def test_instant_read_stagnation_ignores_clock_but_preserves_new_output(self):
        from pal.shared.tool_protocol import new_tool_call, ToolExecutionResult
        call = new_tool_call(name='read_shell_session', args={'session_id': 7, 'wait_ms': 0})
        def result(raw):
            return ToolExecutionResult(name='read_shell_session', ok=True, llm_text=str(raw), structured=raw)
        first = self.runtime.stagnation_payload(call, result(self.raw()))
        later = self.runtime.stagnation_payload(call, result(self.raw(elapsed_ms=20, remaining_ms=80)))
        self.assertEqual(first, later)
        changed = self.runtime.stagnation_payload(call, result(self.raw(stdout_total=1, stdout='x')))
        self.assertNotEqual(first, changed)
        waited = new_tool_call(name='read_shell_session', args={'session_id': 7, 'wait_ms': 1000})
        self.assertNotEqual(self.runtime.stagnation_payload(waited, result(self.raw())),
                            self.runtime.stagnation_payload(waited, result(self.raw(elapsed_ms=20, remaining_ms=80))))

    async def test_capture_never_waits_for_unprepared_output(self):
        self.shell.gate.clear()
        event = self.publish(stdout_total=4)
        waiter = self.obs.park_or_ready()
        self.project()
        frozen = self.memory.active_l1_turn('t')
        self.assertFalse(self.state()['events'])
        self.assertFalse(self.state()['outputs'])
        self.assertFalse(waiter.done())
        self.shell.gate.set()
        await self.prepared()
        await asyncio.wait_for(waiter, 1)
        self.project()
        self.assertEqual(self.state()['outputs'][session_key(event.result)]['stdout'], 4)
        self.assertEqual(len(frozen.messages), 2)
        self.assertNotEqual(frozen, self.memory.active_l1_turn('t'))
        await asyncio.gather(*tuple(self.obs.acking.values()))

    async def test_owner_claim_excludes_resident_and_active_request_competition(self):
        self.publish(stdout_total=4)
        await self.prepared()
        event = self.obs.claim(7, 'resident')
        self.assertIsNotNone(event)
        self.assertIsNone(self.obs.claim(7, 'request'))
        self.project()
        self.assertFalse(self.state()['events'])
        self.obs.release_claim(7, event)
        self.project()
        self.assertEqual(len(self.state()['events']), 1)

    async def test_failed_l1_commit_does_not_advance_any_coverage(self):
        event = self.publish(stdout_total=4)
        await self.prepared()
        before = self.memory.active_l1_turn('t')
        with patch.object(self.memory, 'append_l1_user_contexts', side_effect=OSError('disk full')):
            with self.assertRaises(OSError):
                self.project()
        self.assertIs(self.memory.active_l1_turn('t'), before)
        self.assertEqual(self.owner.sessions[7]['output_offsets'], {})
        self.assertFalse(self.obs.covered)
        self.assertIs(self.obs.pending[7], event)
        self.assertFalse(self.obs.claims)
        self.project()
        self.assertEqual(self.shell.loads, 1)
        self.assertEqual(self.state()['outputs'][session_key(event.result)]['stdout'], 4)

    async def test_old_event_does_not_replace_newer_observation_or_consume_new_event(self):
        old = self.publish(stdout_total=4)
        await self.prepared()
        self.obs.record(self.raw(event_sequence=1, stdout_total=8))
        revision = self.obs.latest[7].revision
        self.obs.collect()
        self.assertEqual(self.obs.latest[7].raw['stdout_total'], 8)
        self.assertEqual(self.obs.latest[7].revision, revision)
        self.project()
        self.assertEqual(self.state()['outputs'][session_key(old.result)]['stdout'], 4)
        newer = Completion(7, 't', self.raw(event_sequence=2, stdout_total=8, event_kind='wait_expired'))
        self.shell._completions[7] = newer
        self.obs.collect()
        await self.prepared()
        self.obs.commit_event(old)
        self.assertIs(self.obs.pending[7], newer)
        self.project()
        self.assertEqual(self.state()['outputs'][session_key(old.result)]['stdout'], 8)

    async def test_ack_failure_does_not_repeat_projection_or_block_completion(self):
        event = self.publish(status='exited', returncode=0, stdout_total=4)
        self.shell.fail_ack = True
        await self.prepared()
        self.project()
        await asyncio.gather(*tuple(self.obs.acking.values()))
        before = self.memory.active_l1_turn('t')
        self.project()
        self.assertIs(self.memory.active_l1_turn('t'), before)
        self.assertFalse(self.owner.completion_blocked)
        self.assertFalse(self.owner.has_work)
        self.shell.fail_ack = False
        self.assertIsNone(self.obs.acknowledge(event))
        self.obs.retry_acknowledgements()
        self.assertEqual(self.shell.acks, 5)

    async def test_unwatch_invalidates_a_preparing_event_without_a_wake(self):
        self.shell.gate.clear()
        self.publish(stdout_total=4)
        waiter = self.obs.park_or_ready()
        self.owner.sessions[7].update(watching=False, watch_generation=1)
        self.obs.collect()
        self.shell.gate.set()
        await self.prepared()
        self.assertFalse(waiter.done())
        self.assertFalse(self.obs.pending)
        self.assertFalse(self.obs.prepared)
        waiter.cancel()

    async def test_tool_receipt_covers_state_but_not_undelivered_bytes(self):
        raw = self.raw(stdout_total=4, watch_generation=1)
        self.obs.record(raw)
        call_id = 'watch-receipt'
        from pal.shared.tool_protocol import new_tool_call
        call = new_tool_call(name='read_shell_session', args={'session_id': 7}, call_id=call_id)
        self.memory.upsert_l1_assistant('t', LLMMessageIR(role=MessageRole.ASSISTANT, parts=(call,)))
        self.memory.append_l1_tool_result('t', ToolResultIR(call_id=call_id, name='read_shell_session',
            content='control receipt', structured=raw, ok=True))
        self.obs.note_tool_state(call_id, raw)
        before = len(self.memory.active_l1_turn('t').messages)
        self.project()
        self.assertEqual(len(self.memory.active_l1_turn('t').messages), before)
        self.assertFalse(self.state()['outputs'])
        self.assertFalse(self.obs.covered)

    async def test_byte_only_changes_do_not_grow_context_or_revision(self):
        self.obs.record(self.raw())
        self.project()
        before = self.memory.active_l1_turn('t')
        waiter = self.obs.park_or_ready()
        for count in range(1, 51):
            self.obs.record(self.raw(stdout_total=count))
            self.project()
        self.assertIs(self.memory.active_l1_turn('t'), before)
        self.assertEqual(self.obs.latest[7].revision, 1)
        self.assertFalse(waiter.done())
        waiter.cancel()

    async def test_one_ready_event_is_one_bundle_without_control_fields(self):
        self.publish(stdout_total=4)
        await self.prepared()
        before = len(self.memory.active_l1_turn('t').messages)
        self.project()
        messages = self.memory.active_l1_turn('t').messages[before:]
        self.assertEqual(len(messages), 1)
        self.assertIn('xxxx', messages[0].text)
        for private in ('event_sequence', 'runtime_epoch', 'watch_generation', 'stdout_total', 'output_id', 'acknowledgement'):
            self.assertNotIn(private, messages[0].text)
        self.assertEqual(len(self.state()['events']), 1)

    async def test_output_failure_reports_once_without_covering_bytes_or_ack(self):
        async def unavailable(raw):
            raise OSError('output file unavailable')
        self.shell.materialize = unavailable
        event = self.publish(status='exited', returncode=0, stdout_total=4)
        with patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0)):
            await self.prepared()
        self.project()
        before = self.memory.active_l1_turn('t')
        self.assertIn('Output error:', before.messages[-1].text)
        self.assertIn('exited', before.messages[-1].text)
        self.assertIn('name="read_shell_session"', before.messages[-1].text)
        self.assertIn('args={"session_id":7}', before.messages[-1].text)
        self.assertFalse(self.state()['outputs'])
        await asyncio.sleep(0)
        self.assertEqual(self.shell.acks, 0)
        self.assertIn(7, self.owner.sessions)
        self.assertFalse(self.owner.completion_blocked)
        self.project()
        self.assertIs(self.memory.active_l1_turn('t'), before)
        self.assertFalse(self.obs.eligible(7))
        self.assertEqual(self.owner.sessions[7]['output_offsets'], {})

    async def test_hidden_state_proof_is_reprojected_without_source_revision_change(self):
        self.obs.record(self.raw())
        self.project()
        old = self.memory.active_l1_turn('t')
        proof = self.state()['states'][session_key(self.raw())]['message_id']
        from dataclasses import replace
        hidden = replace(old, revision=old.revision + 1, metadata={**dict(old.metadata),
            'prompt_context_state': {'excluded': [proof]}})
        self.memory.l1_store.replace(hidden)
        self.project()
        self.assertEqual(self.obs.latest[7].revision, 1)
        self.assertNotEqual(self.state()['states'][session_key(self.raw())]['message_id'], proof)

    async def test_new_execution_event_restores_pending_work_after_reported_output_failure(self):
        original = self.shell.materialize
        async def unavailable(raw):
            raise OSError('output unavailable')
        self.shell.materialize = unavailable
        self.publish(stdout_total=4)
        with patch('pal_shell_native.recovery.RETRY_DELAYS', (0, 0)):
            await self.prepared()
        self.project()
        self.assertFalse(self.owner.completion_blocked)
        self.shell.materialize = original
        self.publish(stdout_total=8, event_sequence=2)
        self.assertTrue(self.owner.completion_blocked)
        await self.prepared()
        self.project()
        self.assertFalse(self.obs.failures)
        self.assertEqual(self.owner.sessions[7]['output_offsets']['stdout'], 8)

    async def test_paged_output_growth_is_internal_progress_without_new_context(self):
        from pal.execution.tool_facade import CompleteResult, EffectOutcome
        from pal.shared.tool_protocol import new_tool_call
        from pal_shell_native.runtime import PendingOutput
        call = new_tool_call(name='read_shell_session', args={'session_id': 7})
        ref = self.runtime.result_snapshots.capture('full output', call_id=call.call_id, lifetime='t')
        invocation = CompleteResult(output={}, snapshot_refs=(ref,),
                                 llm_text='same preview', effect=EffectOutcome.NONE, affordances=[])
        result = SimpleNamespace(invocation_result=invocation, structured={}, ok=True)
        self.owner.pending[call.call_id] = PendingOutput(self.raw(stdout_total=4), 't')
        first = self.runtime.stagnation_payload(call, result)
        self.owner.pending[call.call_id] = PendingOutput(self.raw(stdout_total=8), 't')
        second = self.runtime.stagnation_payload(call, result)
        self.assertNotEqual(first, second)
