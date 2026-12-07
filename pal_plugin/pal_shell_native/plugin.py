"""The optional native plugin owns local execution, sessions and remote routing."""
from __future__ import annotations

from pathlib import Path

from pal.core.module_registry import ModuleHandle, MODULE_TIER_DETACHABLE
from .runtime import NativeExecutionRuntime
from .local_engine import LocalEngine, VERSION


class NativeExtension:
    def __init__(self, runtime_root, *, resident=True, lifecycle=None):
        self.runtime_root = runtime_root
        self.resident = resident
        self.remote = None
        from .lifecycle_owner import LifecycleOwner
        self.lifecycle = lifecycle or LifecycleOwner()

    def build_runtime(self, previous):
        return self.lifecycle.call(lambda: self._build_runtime(previous))

    def _build_runtime(self, previous):
        runtime = NativeExecutionRuntime(runtime_root=previous.runtime_root, resident=self.resident,
                                      sync_executor=previous.sync_executor,
                                      logical_state=previous.logical_state,
                                      execution_sessions=previous.execution_sessions, result_snapshots=previous.result_snapshots)
        previous_files = getattr(getattr(previous, 'shell_owner', None), 'files', None)
        if previous_files is not None:
            runtime.shell_owner.files.restore(previous_files.snapshot())
        runtime.shell_owner.local_engine = LocalEngine(
            package_root=Path(__file__).resolve().parent.parent,
            runtime_root=self.runtime_root, role=not self.resident,
        )
        if previous_files is not None:
            previous_files.handed_off = True
        return runtime

    def build_provider(self, runtime):
        return runtime.build_introspection_provider()

    def build_state_port(self, runtime):
        return runtime.build_runtime_state_port()

    def activate(self, context, handle, runtime):
        owner = runtime.shell_owner
        if self.resident:
            from pal_shell_remote.plugin import RemoteHubClient
            self.remote = RemoteHubClient(self.runtime_root, owner, dispatch=self.lifecycle.call)
            handle.ports['remote'] = self.remote.start()
        self.lifecycle.call(lambda: self._activate_owner(context, handle, runtime))

    def _activate_owner(self, context, handle, runtime):
        owner = runtime.shell_owner
        if self.resident:
            core = context.port_registry.get('core:core')
            if core is not None:
                from .events import ShellCompletionSource, EVENT, WAIT_EVENT
                owner.core = core
                owner.events = ShellCompletionSource(core, runtime, handle)
                handle.event_sources.append(owner.events)
                handle.event_handlers.update({EVENT: [owner.events], WAIT_EVENT: [owner.events]})
            from pal.core.control_action_registry import ControlActionSpec
            from pal.control.runtime_contracts import CORE_CONTROL
            controls = context.port_registry.observe(CORE_CONTROL)

            async def decide(action):
                result = owner.approvals.decide(action)
                await controls.current.reply(action, result['message'])

            handle.control_action_handlers['shell_privilege_decision'] = ControlActionSpec(decide)

    def check_detach(self, runtime):
        self.lifecycle.call(runtime.shell_owner.check_idle)

    def close(self, runtime):
        self.lifecycle.call(runtime.shell_owner.close_idle)
        if self.remote:
            self.remote.close()
            self.remote = None


class NativePlugin:
    plugin_id = 'remote'  # Retain the installed package identity across the 0.4 upgrade.
    version = VERSION

    def __init__(self, runtime_root):
        self.runtime_root = runtime_root

    def start(self, scope):
        from .capabilities import RemoteTargetProvider
        from .lifecycle_owner import LifecycleOwner
        core = scope.core_context.port_registry.get('core:core') if scope is not None else None
        if core is None and scope is not None:
            control = scope.core_context.port_registry.get('core:control')
            core = getattr(control, '_core', None) or getattr(control, 'core', None)
        slot = getattr(scope.core_context, 'execution_runtime', None) if scope is not None else None
        prior_loop = getattr(slot, '_pal_shell_callback_loop', None) if slot is not None else None
        lifecycle = LifecycleOwner(core, loop=prior_loop)
        if slot is not None and lifecycle.loop is not None:
            setattr(slot, '_pal_shell_callback_loop', lifecycle.loop)
        return ModuleHandle(module_id='remote', tier=MODULE_TIER_DETACHABLE, detachable=True,
                            introspection_provider=RemoteTargetProvider(),
                            execution_extension=NativeExtension(self.runtime_root, lifecycle=lifecycle))


def build_plugin(context):
    return NativePlugin(context.runtime_root)


def activate_role(context):
    handle = ModuleHandle(module_id='execution_extension', tier=MODULE_TIER_DETACHABLE,
                          execution_extension=NativeExtension(context.execution_runtime.runtime_root, resident=False))
    context.register_module(handle)
    context.execution_runtime.install(handle.execution_extension, context, handle)
    # The role's execution module owns shutdown, without resident-side remote access.
