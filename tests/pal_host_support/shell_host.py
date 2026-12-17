"""Minimal Pal host context for shell-plugin acceptance tests.

The installed resident owns the turn loop, prompt assembly and model calls.
Shell acceptance tests only need the module registry, execution runtime,
capability publication and the resident control contract the plugin talks to,
so this fixture composes exactly those pieces from the current Pal contracts.
"""
from __future__ import annotations

import asyncio
from dataclasses import dataclass
from types import SimpleNamespace

from pal.control.contracts import ControlAction
from pal.control.runtime_contracts import CORE_CONTROL, ControlRuntimePort
from pal.core.main_context import MainContext
from pal_shell_native.runtime import NativeExecutionRuntime


@dataclass
class OfferedObservation:
    """One background observation the plugin offered to the resident."""

    observation: object
    owner: object

    @property
    def opening(self):
        return self.observation.event

    @property
    def binding(self):
        return self.observation.delivery_binding

    @property
    def destination(self):
        return self.observation.correlation_id


class _ResidentControl:
    """Resident control contract as the shell plugin observes it.

    Only the operations this plugin uses are implemented. Every other
    contract member exists with the declared call shape but raises when a
    test path reaches it, so an unexercised dependency fails loudly.
    """

    def __init__(self, host: "ShellHost"):
        self._host = host

    # -- implemented resident operations --
    def notify_ready(self) -> None:
        self._host.ready_notified += 1

    def can_start_background_turn(self, *, kind=None) -> bool:
        return self._host.background_admitted

    def record_diagnostic(self, kind: str, payload: dict) -> None:
        self._host.diagnostics.append((kind, dict(payload)))

    async def deliver(self, delivery, *, require_provider: bool = False, wait: bool = False) -> bool:
        self._host.deliveries.append(delivery)
        handler = self._host.on_deliver
        if handler is None:
            return True
        return await handler(delivery)

    async def reply(self, action: ControlAction, text: str) -> None:
        self._host.replies.append((action, text))

    async def offer_background_observation(self, observation, *, owner=None):
        from pal.control.runtime_contracts import BackgroundObservationOutcome, BackgroundObservationRun

        offered = OfferedObservation(observation, owner)
        self._host.observations.append(offered)
        admitted = self._host.observation_admitted
        if callable(admitted):
            admitted = admitted(offered)
        if admitted is False:
            return None
        completion = asyncio.get_running_loop().create_future()
        if self._host.observation_outcome is not None:
            completion.set_result(BackgroundObservationOutcome(*self._host.observation_outcome))
        else:
            self._host.pending_observations.append(completion)
        return BackgroundObservationRun(completion, self._host.cancel_observation)

    # -- remaining contract surface --
    @property
    def requests(self):
        return self._host.requests

    def __getattr__(self, name: str):
        member = getattr(ControlRuntimePort, name, None)
        if not callable(member):
            raise AttributeError(name)
        if asyncio.iscoroutinefunction(member):
            async def unsupported(*args, **kwargs):
                raise NotImplementedError(f"resident control call not exercised by tests: {name}")
        else:
            def unsupported(*args, **kwargs):
                raise NotImplementedError(f"resident control call not exercised by tests: {name}")
        return unsupported


class ShellHost:
    """One isolated module context plus the resident control contract."""

    def __init__(self, runtime: NativeExecutionRuntime | None = None):
        self.context = MainContext(execution_runtime=runtime if runtime is not None else NativeExecutionRuntime())
        # Keep the installed execution slot so a plugin exchange of the
        # runtime implementation stays visible through this reference.
        self.runtime = self.context.execution_runtime
        self.control_runtime = _ResidentControl(self)
        self.state = SimpleNamespace(active_turns={}, diagnostics=[])
        self.requests = SimpleNamespace()
        self.deliveries: list = []
        self.replies: list = []
        self.diagnostics: list = []
        self.observations: list[OfferedObservation] = []
        self.pending_observations: list = []
        self.cancelled_observations = 0
        self.ready_notified = 0
        self.background_admitted = True
        self.observation_admitted = True
        self.observation_outcome = ("completed", None)
        self.on_deliver = None
        self.context.port_registry.register(CORE_CONTROL, self.control_runtime)
        self.context.port_registry["core:core"] = self

    # -- core host surface the plugin reads through the core:core port --
    def active_turn_context(self, turn_id: str | None):
        return self.state.active_turns.get(str(turn_id or ""))

    def active_main_turn_context(self):
        return None

    def notify_ready(self) -> None:
        self.ready_notified += 1

    def cancel_observation(self) -> None:
        self.cancelled_observations += 1

    # -- module registry helpers --
    def register_module(self, handle):
        self.context.register_module(handle)
        return handle

    def publish_module_capabilities(self, module_id: str):
        return self.context.publish_module_capabilities(self.context.module_registry.require(module_id))

    def withdraw_module_capabilities(self, module_id: str):
        return self.context.withdraw_module_capabilities(self.context.module_registry.require(module_id))

    def publish_module_control(self, module_id: str):
        self.context.publish_module_control(self.context.module_registry.require(module_id))

    def close(self) -> None:
        for module in tuple(self.context.module_registry.modules.values()):
            self.context.unregister_module(module)
