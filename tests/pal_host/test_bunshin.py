from __future__ import annotations
import asyncio
import os
import shutil
import subprocess
import sys
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from pal.bunshin.scoped_execution import BunshinScopedExecutionRuntime
from pal_shell_native.role_sessions import BunshinShellSessions
from pal.execution import register_with_core
from pal.execution.contracts import ToolCallBudget
from pal_shell_native.runtime import NativeExecutionRuntime
from shell_host import ShellHost
from pal.memory import MemoryService
from pal.shared import BunshinInvocationPack
from pal.shared.tool_protocol import ToolResultIR, new_tool_call


async def noop(*args, **kwargs):
    pass


class BunshinNativeTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.runtime = NativeExecutionRuntime(runtime_root=self.root)
        self.core = ShellHost(self.runtime)
        register_with_core(self.core.context)
        self.core.publish_module_capabilities("execution")
        self.host = BunshinShellSessions(self.runtime)
        self.memory = MemoryService()
        self.memory.begin_l1_turn("role", user_text="test")
        self.scoped = BunshinScopedExecutionRuntime(self.runtime, ["op_exec_shell", "op_file_write"],
            {"invocation_id": "role", "repo_path": str(self.root)})
        self.scoped.begin_tool_result_turn(turn_id="role", scope_key="role")

    def install_worker(self, root, *, plugin_root=None):
        import sqlite3
        root.mkdir(parents=True, exist_ok=True)
        if plugin_root is None:
            plugin_root = Path(__file__).resolve().parents[2] / 'pal_plugin'
        with sqlite3.connect(root / 'pal.sqlite3') as db:
            db.execute('CREATE TABLE IF NOT EXISTS plugin_bundles (filesystem_path TEXT, enabled INTEGER, attached INTEGER)')
            db.execute('INSERT INTO plugin_bundles VALUES (?, 1, 1)', (str(plugin_root),))

    async def asyncTearDown(self):
        await self.runtime.shutdown_async()
        self.core.close()
        self.tmp.cleanup()

    async def tool(self, name, args, *, commit=True, budget=None):
        call = new_tool_call(name=name, args=args)
        result = await self.scoped.execute_tool_async(call, turn_id="role", budget=budget)
        if commit:
            await self.scoped.acknowledge_tool_result_async(call.call_id, "role")
        return call, result

    def messages(self):
        return self.memory.active_l1_turn("role").messages

    async def observation_ready(self):
        await asyncio.wait_for(self.host.wait_after_response(noop), 5)

    async def ack_ready(self):
        await asyncio.gather(*tuple(self.host.owner.observations.acking.values()))

    async def test_role_background_nonzero_exit_reaches_model_with_recovery(self):
        await self.tool('run_shell', {'cmd': 'sleep .03; printf role-cause >&2; exit 7', 'wait_ms': 0})
        await self.observation_ready()
        await self.host.before_model(self.memory, 'role', noop)
        await self.ack_ready()
        text = '\n'.join(message.text for message in self.messages())
        self.assertIn('"returncode":7', text)
        self.assertIn('role-cause', text)
        self.assertIn('rg/grep exit 1 means no matches', text)
        self.assertFalse(self.host.has_work)

    async def test_role_schema_indirect_controls_and_delivery_ack(self):
        generation = self.scoped.registry_generation
        self.assertIn("wait_ms", generation.record_for_alias("run_shell").input_schema["properties"])
        self.assertIn("tty", generation.record_for_alias("run_shell").input_schema["properties"])
        self.assertIn("wait_ms controls response waiting", generation.record_for_alias("run_shell").binding.descriptor.guidance.use_when)
        self.assertNotIn("manage_shell_session", generation.direct_aliases)
        call, result = await self.tool("run_shell", {"cmd": "sleep .02; printf role-done", "wait_ms": 0}, commit=False)
        self.assertTrue(result.ok, result.text)
        sid = result.structured["session_id"]
        self.assertFalse(self.host.owner.sessions[sid]["committed"])
        await self.host.before_model(self.memory, "role", noop, wait_seconds=0)
        self.assertFalse(any("role-done" in m.text for m in self.messages()))
        await self.scoped.acknowledge_tool_result_async(call.call_id, "role")
        await self.observation_ready()
        await self.host.before_model(self.memory, "role", noop)
        await self.ack_ready()
        self.assertFalse(self.host.has_work)
        self.assertTrue(any("role-done" in m.text and m.semantic_kind == "runtime_context_artifact" for m in self.messages()))
        self.assertFalse(any(isinstance(p, ToolResultIR) for m in self.messages() for p in m.parts))

    async def test_background_output_remains_deliverable_during_other_writes(self):
        _, result = await self.tool("run_shell", {"cmd": "sleep .02; printf '%02000d' 1", "wait_ms": 0},
            budget=ToolCallBudget(max_output_chars=400, preview_chars=200))
        self.assertTrue(result.ok, result.text)
        await asyncio.sleep(.05)
        _, written = await self.tool("write_file", {"file_path": str(self.root / "independent.txt"), "content": "independent"})
        self.assertTrue(written.ok, written.text)
        self.assertEqual((self.root / "independent.txt").read_text(), "independent")
        await self.observation_ready()
        await self.host.before_model(self.memory, "role", noop)
        await self.ack_ready()
        self.assertFalse(self.host.has_work)
        from pal.shared.result_snapshot import message_snapshot_refs
        refs = [ref for message in self.messages() for ref in message_snapshot_refs(message)]
        self.assertTrue(refs)
        self.assertIn("0" * 1999 + "1", Path(refs[0].path).read_text())

    async def test_pty_control_is_available_without_waiting_for_input(self):
        _, result = await self.tool("run_shell", {"cmd": "read -r line; printf '%s' \"$line\"", "tty": True, "wait_ms": 0})
        self.assertTrue(result.ok, result.text)
        await asyncio.wait_for(self.host.before_model(self.memory, "role", noop), .5)
        _, written = await self.tool("call_tool", {'name': 'write_shell_session', 'args': {'session_id': result.structured['session_id'], 'text': 'hello-role\n'}})
        self.assertTrue(written.ok, written.text)
        async def completion_ready():
            while not self.host.owner.shell._completions:
                self.host.ready.clear()
                await self.host.ready.wait()
        await asyncio.wait_for(completion_ready(), 5)
        await self.observation_ready()
        await self.host.before_model(self.memory, "role", noop, wait_seconds=0)
        self.assertFalse(self.host.has_work)

    async def test_rearmed_watch_discards_old_event_and_delivers_wait_metadata(self):
        _, result = await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
        sid = result.structured["session_id"]
        async def watch(wait_ms):
            _, response = await self.tool("call_tool", {'name': 'watch_shell_session', 'args': {'session_id': sid, 'wait_ms': wait_ms}})
            self.assertTrue(response.ok, response.text)
        async def ready():
            async with asyncio.timeout(5):
                while not self.host.owner.shell._completions:
                    await asyncio.sleep(.01)
        await watch(1)
        await ready()
        self.host._collect()
        self.assertIn(sid, self.host.completions)
        await watch(300000)
        before = len(self.messages())
        await self.host.before_model(self.memory, "role", noop, wait_seconds=0)
        self.assertNotIn(sid, self.host.completions)
        self.assertFalse(any(m.metadata.get("event_kind") == "wait_expired" for m in self.messages()[before:]))
        await watch(1)
        await ready()
        await self.observation_ready()
        await self.host.before_model(self.memory, "role", noop, wait_seconds=0)
        # A newer state snapshot may legitimately follow the captured wait event.
        events = [m for m in self.messages()[before:] if m.metadata.get("event_kind") == "wait_expired"]
        self.assertEqual(len(events), 1)
        message = events[0]
        self.assertEqual(message.metadata["source"], "execution.shell.wait_expired")
        self.assertEqual(message.metadata["event_kind"], "wait_expired")
        self.assertEqual(message.metadata["origin_turn"], "role")
        self.assertTrue(message.metadata["event_id"].startswith("shell:"))

    async def test_no_shell_permission_does_not_grant_session_controls(self):
        scope = BunshinScopedExecutionRuntime(self.runtime, ["op_file_write"], {"invocation_id": "other"})
        self.assertIsNone(scope.registry_generation.record_for_alias("read_shell_session"))

    async def test_failed_terminal_delivery_keeps_output_for_read_retry(self):
        _, result = await self.tool("run_shell", {"cmd": "sleep .02; printf recovery", "wait_ms": 0})
        await self.observation_ready()
        with patch.object(self.runtime, "_normalize_invocation_result", side_effect=OSError("pager unavailable")):
            await self.host.before_model(self.memory, "role", noop)
        self.assertTrue(self.host.failures)
        self.assertFalse(self.host.has_work)
        self.assertIn('output_error', self.messages()[-1].text)
        sid = result.structured['session_id']
        await asyncio.gather(*tuple(self.host.owner.observations.acking.values()))
        self.assertIn(sid, self.host.owner.sessions)
        self.assertTrue(self.host.owner.pending)
        self.assertFalse(self.host.has_work)
        _, recovered = await self.tool("call_tool", {'name': 'read_shell_session', 'args': {'session_id': sid}})
        self.assertIn("recovery", recovered.text)
        await asyncio.gather(*tuple(self.host.owner.observations.acking.values()))
        self.assertNotIn(sid, self.host.owner.sessions)

    async def test_cancel_while_waiting_reaps_before_role_terminal(self):
        _, result = await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
        sid = result.structured["session_id"]
        snapshot = await self.host.owner.shell.session_snapshot(sid)
        path = Path(snapshot["stdout_path"])
        async def cancel():
            raise asyncio.CancelledError()
        with self.assertRaises(asyncio.CancelledError):
            await self.host.before_model(self.memory, "role", cancel)
        await self.runtime.close_role_work()
        self.assertFalse(path.exists())
        self.assertFalse(self.host.has_work)

    async def test_pending_work_defers_restart_and_final_reply(self):
        await self.tool("run_shell", {"cmd": "sleep .02; printf done", "wait_ms": 0})
        self.assertTrue(self.host.has_work)
        self.assertIn("cannot finish yet", self.host.retry_note())
        await self.observation_ready()
        await self.host.before_model(self.memory, "role", noop)
        await self.ack_ready()
        self.assertFalse(self.host.has_work)
        self.assertEqual(self.host.retry_note(), "")

    async def test_role_activation_installs_the_native_runtime(self):
        from pal.core.main_context import MainContext
        from pal.execution import register_with_core
        from pal.execution.backend import build_execution_runtime
        from pal_shell_native.plugin import activate_role
        context = MainContext(execution_runtime=build_execution_runtime(runtime_root=self.root / "role"))
        register_with_core(context)
        activate_role(context)
        runtime = context.execution_runtime
        self.assertIsInstance(runtime.implementation, NativeExecutionRuntime)
        try:
            result = await runtime.execute_tool_async(
                new_tool_call(name="run_shell", args={"cmd": "printf slim"}), turn_id="slim")
            self.assertTrue(result.ok, result.text)
            self.assertEqual(result.structured["stdout"], "slim")
        finally:
            await runtime.shutdown_async()
        self.assertTrue(runtime.shell_owner.closed)

    async def test_role_session_waits_for_ready_observation_without_rerunning(self):
        """The role adapter wakes on the owner's readiness signal and projects once."""
        _, result = await self.tool("run_shell", {"cmd": "sleep .02; printf ROLE_COMPLETION", "wait_ms": 0})
        sid = result.structured["session_id"]
        self.assertTrue(self.host.has_work)
        self.assertEqual(await asyncio.wait_for(self.host.wait_after_response(noop), 5), "")
        self.assertEqual(self.runtime.shell_owner.shell._consumed, set())
        await self.host.before_model(self.memory, "role", noop)
        messages = self.messages()
        self.assertTrue(any("ROLE_COMPLETION" in message.text for message in messages), messages)
        await asyncio.gather(*tuple(self.host.owner.observations.acking.values()))
        self.assertNotIn(sid, self.host.owner.sessions)
        self.assertFalse(self.host.owner.completion_blocked)

    async def test_role_cancel_interrupts_foreground_shell(self):
        entered = asyncio.Event()

        async def check_cancel():
            if entered.is_set():
                raise asyncio.CancelledError()

        call = new_tool_call(name="run_shell", args={"cmd": "sleep 60"})
        task = asyncio.create_task(self.host.run_tool(
            self.runtime.execute_tool_async(call, turn_id="role"), check_cancel))

        async def foreground():
            while not self.host.owner._shell or not self.host.owner._shell._foreground:
                await asyncio.sleep(.01)

        await asyncio.wait_for(foreground(), 5)
        entered.set()
        with self.assertRaises(asyncio.CancelledError):
            await asyncio.wait_for(task, 5)
        self.assertFalse(self.host.owner._shell._foreground)
        self.assertFalse(self.host.owner.has_work)

    async def test_one_role_cannot_control_another_roles_session(self):
        other = NativeExecutionRuntime()
        core = ShellHost(other)
        register_with_core(core.context)
        core.publish_module_capabilities("execution")
        try:
            _, result = await self.tool("run_shell", {"cmd": "sleep 60", "wait_ms": 0})
            read = await other.execute_tool_async(new_tool_call(name="call_tool", args={'name': 'read_shell_session', 'args': {'session_id': result.structured['session_id']}}), turn_id="other")
            self.assertFalse(read.ok)
            self.assertIn("invalid_session", read.llm_text)
        finally:
            await other.shutdown_async()
            core.close()

    async def test_role_scope_keeps_output_until_outer_acknowledgement(self):
        scope = BunshinScopedExecutionRuntime(
            self.runtime, ["op_exec_shell"], {"invocation_id": "role", "repo_path": str(self.root)},
            role_execution_sessions=self.host, check_cancel=noop)
        call = new_tool_call(name="run_shell", args={"cmd": "printf retained-evidence"})
        result = await scope.execute_tool_async(call, turn_id="role")
        self.assertTrue(result.ok, result.text)
        self.assertIn("retained-evidence", result.llm_text)
        self.assertTrue(self.host.has_work, "keep output until the outer evidence result is committed")
        with self.assertRaisesRegex(RuntimeError, "execution_busy"):
            self.host.owner.check_idle()
        await scope.acknowledge_tool_result_async(call.call_id, "role")
        self.assertFalse(self.host.has_work)

    async def test_linux_sandbox_runs_the_bundled_engine_without_native_imports(self):
        if sys.platform != "linux" or not shutil.which("bwrap"):
            self.skipTest("Linux bubblewrap integration")
        from pal.bunshin.sandbox import build_sandboxed_runner_invocation
        from pal_shell_contracts.package_layout import packaged_engine
        from pal_shell_native.local_engine import _engine_source

        plugin_root = self.root / "plugins/community/remote"
        shutil.copytree(Path(__file__).resolve().parents[2] / "pal_plugin", plugin_root)
        engine = packaged_engine(plugin_root)
        engine.parent.mkdir(parents=True)
        shutil.copyfile(_engine_source(None), engine)
        endpoint = self.root / "data/bunshin-role/role.sock"
        endpoint.parent.mkdir(parents=True)
        endpoint.write_text("test endpoint")
        repo = self.root / "repo"
        repo.mkdir()
        hidden = self.root / "resident-private.txt"
        hidden.write_text("must stay hidden")
        pack = BunshinInvocationPack(invocation_id="sandbox", workspace={"repo_path": str(repo)}, metadata={
            "sandbox": {"enabled": True, "backend": "bwrap", "run_id": "sandbox", "scratch_dir": str(self.root / "scratch")}})
        script = """import asyncio, os, sys
from importlib.abc import MetaPathFinder
class NoRPC(MetaPathFinder):
    def find_spec(self, fullname, path=None, target=None):
        if fullname.split('.')[0] in {'pal_shell_worker', '_pal_shell_rpc', '_pal_shell_runtime'}:
            raise AssertionError('Local role imported remote dependency: ' + fullname)
sys.meta_path.insert(0, NoRPC())
from pal.core.main_context import MainContext
from pal.execution.backend import build_execution_runtime
from pal.execution import register_with_core
from pal_shell_native.plugin import activate_role
async def main():
    context = MainContext(execution_runtime=build_execution_runtime(runtime_root=os.environ['PAL_TEST_RUNTIME']))
    register_with_core(context)
    activate_role(context)
    runtime = context.execution_runtime
    try:
        runtime.build_introspection_provider()
        result = await runtime.shell_owner.shell.run('cat', stdin='SANDBOX_NATIVE_OK')
        print(result['stdout'])
        assert not os.path.exists(os.environ['PAL_TEST_HIDDEN'])
    finally:
        await runtime.shutdown_async()
asyncio.run(main())
"""
        self.install_worker(self.root, plugin_root=plugin_root)
        argv, env = build_sandboxed_runner_invocation(runtime_root=self.root, pack=pack,
            argv=[str(Path(sys.executable).resolve()), "-c", script], env={"PATH": os.environ["PATH"], "PYTHONPATH": str(plugin_root), "PAL_TEST_HIDDEN": str(hidden),
                 "PAL_TEST_RUNTIME": str(self.root)})
        result = await asyncio.to_thread(subprocess.run, argv, env=env, cwd=repo, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("SANDBOX_NATIVE_OK", result.stdout)
