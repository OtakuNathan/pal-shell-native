"""Exercise the real packaged shell provider in the resident tool facet."""
from __future__ import annotations

from concurrent.futures import Future
import importlib.util
import json
import sys
import tempfile
import unittest
from pathlib import Path

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from pal_shell_test_package import build_test_package

if importlib.util.find_spec("_pal_shell_runtime") is None:
    raise unittest.SkipTest("matching worker wheel not built")

try:
    from pal.execution.facet_logical import execution_image

    execution_image("logical")
except ImportError:
    raise unittest.SkipTest("Pal resident execution images not built")


class InstalledResidentPackageTests(unittest.IsolatedAsyncioTestCase):
    async def test_resident_tool_facet_runs_installed_package_local_receipt(self):
        from pal.execution import native_tool_facet as facet
        from pal.packages.service import PackageService
        from pal_shell_worker.worker import Worker, WorkerConfig

        with tempfile.TemporaryDirectory(dir="/tmp") as directory:
            tmp_path = Path(directory)
            source = Path(__file__).resolve().parents[2] / "pal_plugin"
            artifact = build_test_package(source, tmp_path)
            root = tmp_path / "runtime"
            root.mkdir(mode=0o700)
            (root / "config").mkdir()
            installed = root / "plugins" / "community" / "remote"
            key = Ed25519PrivateKey.generate()
            identity = tmp_path / "identity"
            identity.touch(mode=0o600)
            identity.write_text(key.private_bytes_raw().hex())
            sock = tmp_path / "test.sock"
            worker = await Worker(WorkerConfig("test-worker", "pal", key.public_key().public_bytes_raw().hex(),
                                               sock)).start()
            saved_modules = {name: module for name, module in sys.modules.items()
                             if name.startswith(("pal_shell_native", "pal_shell_remote", "pal_shell_contracts"))}
            try:
                assert PackageService(root).install(artifact)["status"] == "ready"
                assert (installed / "backend").is_dir()
                (root / "config" / "remote.toml").write_text(
                    "[[targets]]\ntarget = 1\nname = \"test\"\nworker_id = \"test-worker\"\n"
                    f"client_id = \"pal\"\nclient_key = \"{identity}\"\nsocket_path = \"{sock}\"\n")
                (root / "config" / "native_tool_providers.json").write_text(json.dumps({
                    "modules": ["pal_shell_native.native_tools"],
                }))
                sys.path.insert(0, str(installed))
                assert facet.open_tool_facet(str(root)) == 0
                try:
                    assert facet.lifecycle_tool_facet(str(root), 1, "turn") == 0
                    tools = {tool["alias"]: tool
                             for tool in json.loads(facet.describe_tool_facet(str(root)))["tools"]}
                    calls = iter(range(1, 100))

                    def call(alias, **args):
                        tool = tools[alias]
                        number = str(next(calls))
                        request = ("turn", number, alias, tool["canonical"], json.dumps(args), tool["mode"], 0, 0, 1)

                        def decide(required, mode, allowed):
                            if required != tool["requires_approval"] or mode != tool["consent"] or required and not allowed:
                                return None
                            return mode

                        receipt = Future()

                        def receive(value):
                            receipt.set_result(value)
                            return True

                        assert facet.start_tool_invocation_v2(str(root), 1, (request, decide), receive) == 0
                        result = receipt.result(timeout=15)
                        if result[11]:
                            for action in (1, 3):
                                delivery = Future()

                                def delivered(value):
                                    delivery.set_result(value)
                                    return True

                                assert facet.start_tool_delivery(str(root), result[11], action, delivered) == 0
                                assert delivery.result(timeout=15) == 0
                        return result

                    local = call("run_shell", cmd="printf native-shell-host", wait_ms=5000)
                    assert local[1], local
                    assert "native-shell-host" in local[3]
                    refused = call("run_shell", cmd="printf must-not-run", sudo=True)
                    assert not refused[1], refused
                    assert "not_started" in str(refused[13])
                    started = call("run_shell", cmd="sleep .05; printf background-native", wait_ms=0)
                    assert started[1], started
                    session_id = json.loads(started[4])["session_id"]
                    assert session_id > 0
                    terminal = call("read_shell_session", session_id=session_id, wait_ms=5000)
                    assert terminal[1], terminal
                    assert "background-native" in terminal[3]
                    assert facet.lifecycle_tool_facet(str(root), 3, "turn") == 0
                finally:
                    assert facet.close_tool_facet(str(root)) == 0
            finally:
                await worker.close()
                if str(installed) in sys.path:
                    sys.path.remove(str(installed))
                for name in list(sys.modules):
                    if name.startswith(("pal_shell_native", "pal_shell_remote", "pal_shell_contracts")):
                        sys.modules.pop(name)
                sys.modules.update(saved_modules)
