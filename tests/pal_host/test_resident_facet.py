"""Exercise the selected plugin and its packaged worker on a private Unix socket."""
import asyncio
from concurrent.futures import Future
import json
import tempfile
import unittest
from pathlib import Path
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from importlib.util import find_spec

if find_spec("pal.execution.native_tool_facet") is None or find_spec("_pal_shell_runtime") is None:
    raise unittest.SkipTest("Requires the resident tool facet and matching worker wheel")

try:
    from pal.execution.facet_logical import execution_image

    execution_image("logical")
except ImportError:
    raise unittest.SkipTest("Pal resident execution images not built")

from pal.execution import native_tool_facet as facet
from pal_shell_native.resident_state import FileCheckpoint
from pal_shell_worker.worker import Worker, WorkerConfig


class ResidentFacetTests(unittest.IsolatedAsyncioTestCase):
    async def test_resident_delivery(self):
        with tempfile.TemporaryDirectory(dir="/tmp") as d:
            root = Path(d)
            (root / "config").mkdir()
            key = Ed25519PrivateKey.generate()
            identity = root / "identity"
            identity.touch(mode=0o600)
            identity.write_text(key.private_bytes_raw().hex())
            sock = root / "test.sock"
            worker = await Worker(WorkerConfig("test-worker", "pal", key.public_key().public_bytes_raw().hex(), sock)).start()
            try:
                (root / "config/remote.toml").write_text(f"""[[targets]]
target = 1
name = "test"
worker_id = "test-worker"
client_id = "pal"
client_key = "{identity}"
socket_path = "{sock}"
""")
                (root / "config/native_tool_providers.json").write_text(json.dumps({
                    "modules": ["pal_shell_native.native_tools"],
                }))
                await asyncio.to_thread(self.exercise, d)
            finally:
                await worker.close()

    def exercise(self, d):
        from pal.packages.service import PackageService
        from pal_shell_test_package import build_test_package, open_installed_shell

        import sys

        prefixes = ("pal_shell_native", "pal_shell_remote", "pal_shell_contracts")
        original = {key: mod for key, mod in sys.modules.items() if key.partition(".")[0] in prefixes}

        def restore_modules():
            for key in tuple(sys.modules):
                if key.partition(".")[0] in prefixes:
                    sys.modules.pop(key)
            sys.modules.update(original)

        self.addCleanup(restore_modules)
        artifact = build_test_package(Path(__file__).resolve().parents[2] / "pal_plugin", Path(d))
        self.assertEqual(PackageService(Path(d)).install(artifact)["status"], "ready")
        self.assertEqual(open_installed_shell(d), 0)
        try:
            tools = {t["alias"]: t for t in json.loads(facet.describe_tool_facet(d))["tools"]}
            surface = Path(__file__).resolve().parents[2] / "pal_plugin/pal_shell_native/native_direct.json"
            for row in json.loads(surface.read_text(encoding="utf-8")):
                bound = tools[row["alias"]]
                self.assertEqual(bound["mode"], "direct")
                self.assertEqual(bound["canonical"], row["canonical"])
                self.assertEqual(bound["description"], row["description"])
                self.assertEqual(bound["provider_schema"], row["input_schema"])

            def observe(submit, *args):
                receipt = Future()

                def receive(value):
                    receipt.set_result(value)
                    return True

                self.assertEqual(submit(*args, receive), 0)
                return receipt.result(timeout=15)

            def call(alias, number, **args):
                t = tools[alias]
                request = (
                    "turn", str(number), alias, t["canonical"], json.dumps(args), t["mode"], 0, 0, 1,
                )

                def decide(required, mode, allowed):
                    if required != t["requires_approval"] or mode != t["consent"] or required and not allowed:
                        return None
                    return mode

                result = observe(facet.start_tool_invocation_v2, d, 1, (request, decide))
                if result[11]:
                    for action in (1, 3):
                        self.assertEqual(observe(facet.start_tool_delivery, d, result[11], action), 0)
                return result

            def probe():
                return observe(facet.start_probe_tool_idle, d, 1, "pal.community.remote.native_tools")

            self.assertEqual(probe(), 0)
            self.assertEqual(facet.start_probe_tool_idle(d, 2, "pal.community.remote.native_tools", self.fail), 1)
            self.assertNotIn("next_tool_hints", tools["run_shell"])
            self.assertNotIn("next_tool_hints", tools["inspect_shell_status"])
            self.assertFalse(call("run_shell", 0, cmd="true")[1])
            self.assertEqual(facet.lifecycle_tool_facet(d, 1, "turn"), 0)
            for target in (0, 1):
                answer = call("run_shell", target + 1, cmd="printf hello", target=target)
                self.assertTrue(answer[1], answer)
                self.assertIn("hello", answer[3])
                self.assertFalse(answer[6])
            denied = call("run_shell", 3, cmd="true", target=1, sudo=True)
            self.assertFalse(denied[1])
            self.assertEqual(denied[13][1], "not_started")
            path = Path(d) / "sample"
            path.write_text("test content\n")
            # Both workers see the same test path. Their evidence must remain separate.
            self.assertTrue(call("read_file", 30, target=0, file_path=str(path))[1])
            self.assertFalse(call("write_file", 31, target=1, file_path=str(path),
                                  content="unauthorized")[1])
            self.assertEqual(path.read_text(), "test content\n")
            local = Path(d) / "local"
            local.write_text("original\n")
            self.assertTrue(call("read_file", 32, target=1, file_path=str(local))[1])
            self.assertFalse(call("write_file", 33, target=0, file_path=str(local),
                                  content="unauthorized")[1])
            self.assertEqual(local.read_text(), "original\n")
            edit_local = call("edit_file", 35, target=0, file_path=str(local),
                                 edits=[{"old_string": "original", "new_string": "updated", "line_hint": 5}])
            self.assertTrue(edit_local[1], edit_local)
            self.assertEqual(local.read_text(), "updated\n")
            read = call("read_file", 4, target=1, file_path=str(path))
            self.assertTrue(read[1], read)
            self.assertIn("test content", read[3])
            self.assertTrue(FileCheckpoint(Path(d)).load()["scopes"])
            edit = call("edit_file", 5, target=1, file_path=str(path), edits=[{"old_string": "test", "new_string": "changed"}])
            self.assertTrue(edit[1], edit)
            self.assertEqual(edit[3], "Done")
            self.assertEqual(path.read_text(), "changed content\n")
            new = Path(d) / "new"
            written = call("write_file", 6, target=1, file_path=str(new), content="delivered")
            self.assertTrue(written[1], written)
            self.assertEqual(written[3], "Done")
            self.assertEqual(new.read_text(), "delivered")
            partial = call("edit_file", 7, target=1, file_path=str(new), edits=[
                {"old_string": "delivered", "new_string": "applied"},
                {"old_string": "missing", "new_string": "unused"},
            ])
            self.assertTrue(partial[1], partial)
            self.assertIn('"edit_index":1', partial[3])
            self.assertIn("NOT_FOUND_MATCH", partial[3])
            self.assertNotIn("+applied", partial[3])
            self.assertIn("+applied", json.loads(partial[4])["patch"])
            self.assertEqual(new.read_text(), "applied")
            for target in (0, 1):
                started = call("run_shell", 10 + target, cmd="sleep 0.2; printf finished", target=target, wait_ms=1)
                self.assertTrue(started[1], started)
                session_id = json.loads(started[4])["session_id"]
                metadata = json.loads(started[6][0])
                action, = metadata["affordances"]
                self.assertEqual(action["arguments"]["name"], "read_shell_session")
                self.assertEqual(action["arguments"]["args"]["session_id"], session_id)
                self.assertNotIn("call_tool(", metadata["status_text"])
                self.assertIn(f"session_id={session_id}.", metadata["status_text"])
                self.assertNotIn("details", metadata)
                self.assertEqual(probe(), 1)
                result = call("read_shell_session", 20 + target, session_id=session_id, wait_ms=5000)
                self.assertTrue(result[1], result)
                self.assertIn("finished", result[3])
            self.assertEqual(facet.lifecycle_tool_facet(d, 3, "turn"), 0)
        finally:
            self.assertEqual(facet.close_tool_facet(d), 0)
        self.assertEqual(open_installed_shell(d), 0)
        self.assertEqual(facet.close_tool_facet(d), 0)

    def test_role_refused_before_construction(self):
        from pal_shell_native.native_tools import register_native_tools
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "role_pack.json").touch()
            with self.assertRaisesRegex(ValueError, "cannot be mounted"):
                register_native_tools(None, root, None)
            self.assertFalse((root / "data/local-shell").exists())

    def test_protected_state_refuses_tampering_and_pending_work(self):
        with tempfile.TemporaryDirectory() as d:
            store = FileCheckpoint(Path(d))
            data = {"scopes": {}, "calls": {}}
            store.save(data)
            self.assertEqual(store.load(), data)
            self.assertNotIn("scopes", store.path.read_text())
            store.path.write_text("corrupt")
            with self.assertRaises(ValueError):
                store.load()
            row = dict(target=1, revision=1, scope="a", epoch="e", binding="b", worker_id="w",
                       lifetime="l", live={}, pending=["o"], unresolved={}, closed=False)
            with self.assertRaisesRegex(ValueError, "Reconcile"):
                store.validate_transfer({"scopes": {"a": row}, "calls": {}})

    def test_offline_transfer_preserves_other_checkpoint_fields(self):
        from pal.memory.persistence.mapped_journal import MappedJournalStore
        from pal.packages.process import runtime_lease
        from pal.packages.process import PackageError
        from pal_shell_native.resident_state import transfer_offline_copy

        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            remote = {"scopes": {}, "calls": {}}
            state = {
                "schema_version": "1", "logical_coroutine_id": "pal:resident",
                "workflow_id": "test", "stage_key": "idle", "producer_fencing_token": 1,
                "runtime_spec_hash": "fixture", "sequence": 0,
                "modules": {"execution": {"schema_version": "2", "payload": {
                    "remote_files": remote, "logical_execution": {"sessions": {}},
                    "result_snapshots": {"refs": []}, "turn_contexts": {},
                }}},
            }
            journal = MappedJournalStore(root)
            self.assertTrue(journal.save(state))
            before = journal.read()
            with runtime_lease(root), self.assertRaises(PackageError):
                transfer_offline_copy(root)
            self.assertIsNone(FileCheckpoint(root).load())
            transfer_offline_copy(root)
            after = MappedJournalStore(root, read_only=True).read()
            self.assertEqual(after["sequence"], before["sequence"] + 1)
            after["sequence"] = before["sequence"]
            payload = after["modules"]["execution"]["payload"]
            self.assertNotIn("remote_files", payload)
            payload["remote_files"] = FileCheckpoint(root).load()
            self.assertEqual(before, after)


class ConsentTests(unittest.IsolatedAsyncioTestCase):
    async def test_worker_binding(self):
        import hashlib
        import time
        from types import SimpleNamespace
        from pal.execution.native_approval import Decision
        from pal_shell_contracts import RemoteFailure
        from pal_shell_native.native_approval import current_request, ResidentApprovals

        ticket = SimpleNamespace(origin_turn="turn", target=1, epoch="epoch")
        port = ResidentApprovals(SimpleNamespace(shell=SimpleNamespace(operations={"op": ticket})))
        args = {"action": "sudo", "target": 1, "cmd": "fixture"}
        digest = hashlib.sha256(json.dumps(["privileged", args], sort_keys=True, separators=(",", ":")).encode()).hexdigest()
        approval = dict(operation_id="op", target=1, worker_id="worker", runtime_epoch="epoch",
                        protocol="pal-shell-approval.v1", fingerprint=digest, expires_at=time.time()+60)
        prompts = []
        async def ask(prompt):
            prompts.append(prompt)
            if len(prompts) == 3:
                args["test"] = "changed"
            return Decision.DENIED if len(prompts) == 1 else Decision.APPROVED

        async def refused(code, payload):
            with self.assertRaises(RemoteFailure) as failure:
                await port.request("turn", 1, args, payload)
            self.assertEqual(failure.exception.code, code)
            self.assertEqual(failure.exception.effect, "not_started")

        await refused("approval_unavailable", approval)
        token = current_request.set(("turn", ask))
        try:
            await refused("approval_invalid", dict(approval, fingerprint="forged"))
            self.assertFalse(prompts)
            await refused("approval_rejected", approval)
            self.assertIn("fixture", prompts[0].text)
            self.assertIn("Command:", prompts[0].text)
            await port.request("turn", 1, args, approval)
            await refused("approval_invalid", approval)
        finally:
            current_request.reset(token)
