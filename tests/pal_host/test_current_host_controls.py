"""Exercise native's actual control contribution against the current dispatcher."""
import asyncio
from unittest.mock import AsyncMock, patch

from pal.control.contracts import ControlAction
from pal.core.module_registry import MODULE_TIER_DETACHABLE, ModuleHandle
from pal_shell_native.plugin import NativeExtension
from pal_shell_native.runtime import NativeExecutionRuntime
from shell_host import ShellHost


def test_native_approval_dispatch_delivers_reply_through_core(tmp_path):
    async def run():
        runtime = NativeExecutionRuntime(runtime_root=tmp_path)
        core = ShellHost(runtime)
        handle = ModuleHandle('remote', MODULE_TIER_DETACHABLE)
        extension = NativeExtension(tmp_path)
        reply = AsyncMock()
        try:
            with patch('pal_shell_remote.plugin.RemoteHubClient') as remote, patch.object(core.control_runtime, 'reply', reply):
                remote.return_value.start.return_value = object()
                extension.activate(core.context, handle, runtime)
                core.context.register_module(handle)
                core.publish_module_control('remote')
                action = ControlAction('shell_privilege_decision', 'remote', 'expired')
                assert await core.context.control_action_registry.handle(action)
                reply.assert_awaited_once_with(action, 'Approval is unavailable or this actor/route is not its owner.')
        finally:
            core.context.unregister_module(handle)
            await runtime.shutdown_async()
            core.close()
    asyncio.run(run())
