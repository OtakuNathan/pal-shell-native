"""Exercise the real packaged shell extension in the current Native resident."""
from __future__ import annotations

import asyncio
import importlib.util
import os
import subprocess
import sys
from pathlib import Path

import pytest

from pal.bootstrap import compose_runtime
from pal.core.native_host import NativeCoreHost
from pal.packages.service import PackageService
from pal.runtime_app import PalRuntimeApp
from pal.shared.tool_protocol import new_tool_call
from pal.wizard import WizardService
from pal_shell_test_package import build_test_package


def test_native_resident_mounts_packaged_shell_and_executes_local_receipt(tmp_path):
    if importlib.util.find_spec('_pal_native_resident') is None:
        pytest.skip('Native resident extension not built')
    supplied = os.environ.get('PAL_SHELL_ACCEPTANCE_PACKAGE')
    artifact = Path(supplied) if supplied else build_test_package(
        Path(__file__).resolve().parents[2] / 'pal_plugin', tmp_path)

    result = subprocess.run([sys.executable, str(Path(__file__).resolve()), str(tmp_path), str(artifact)],
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr


def exercise(tmp_path, artifact):
    async def run():
        wizard = WizardService()
        root = tmp_path / 'runtime'
        provisioned = wizard.provision_stub_runtime(root)
        PackageService(root).install(artifact)
        handle = compose_runtime(wizard=wizard, registration=provisioned.registration,
                                 database=provisioned.database, native_core=True)
        try:
            assert isinstance(handle.core, NativeCoreHost)
            assert handle.native_profile.execution and handle.native_profile.model_required
            runtime = handle.core.context.execution_runtime
            if not hasattr(runtime, 'shell_owner'):
                diagnostic = handle.plugin_host.inspect_plugin('remote')
                raise AssertionError(f'Native shell plugin did not attach: {diagnostic}')
            assert runtime.shell_owner.local_engine.process.poll() is None
            assert runtime.shell_owner.core is handle.core
            assert not hasattr(handle.core, 'main_loop')
            app = PalRuntimeApp(handle)
            task = asyncio.create_task(app.run(), name='private.shell-native-host')
        except BaseException:
            await handle.stop_async()
            await handle.core.close_async()
            raise
        try:
            async with asyncio.timeout(20):
                while not handle.core.bridge.snapshot()['serving'] or not handle.core._started:
                    if task.done():
                        task.result()
                    await asyncio.sleep(0.01)
                result = await runtime.execute_tool_async(
                    new_tool_call(name='run_shell', args={'cmd': 'printf native-shell-host', 'wait_ms': 5000}),
                    turn_id='shell-native-smoke')
                assert result.ok, result.text
                assert 'native-shell-host' in result.text
                refused = await runtime.execute_tool_async(
                    new_tool_call(name='run_shell', args={'cmd': 'printf must-not-run', 'sudo': True}),
                    turn_id='shell-native-smoke')
                assert not refused.ok
                assert 'privilege_unconfigured' in refused.llm_text
                assert 'not_started' in refused.llm_text

                started = await runtime.execute_tool_async(
                    new_tool_call(name='run_shell', args={'cmd': 'sleep .05; printf background-native', 'wait_ms': 0}),
                    turn_id='shell-native-smoke')
                assert started.ok, started.text
                sid = started.structured['session_id']
                assert sid > 0
                terminal = await runtime.execute_tool_async(
                    new_tool_call(name='call_tool', args={'name': 'read_shell_session',
                        'args': {'session_id': sid, 'wait_ms': 5000}}),
                    turn_id='shell-native-smoke')
                assert terminal.ok, terminal.text
                assert 'background-native' in terminal.text
        finally:
            if not task.done():
                task.cancel()
            try:
                await task
            except asyncio.CancelledError:
                pass
        assert handle.core._closed

    asyncio.run(run())


if __name__ == '__main__':
    exercise(Path(sys.argv[1]), Path(sys.argv[2]))
