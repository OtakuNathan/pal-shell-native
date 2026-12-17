from __future__ import annotations

from typing import Literal
from dataclasses import replace
import asyncio
from pydantic import ConfigDict, Field, model_validator

from pal.execution.capabilities import ExecutionIntrospectionProvider
from pal.execution.contracts import CapabilityResult
from pal.execution.targets import ExecutionTarget, TARGET_DESCRIPTION
from pal.execution.tool_facade import EmptyToolInput, StrictToolModel, StructuredToolOutput, ToolGuidance, NextToolHint, ToolRejectedError
from pal.execution.tool_semantics import DIRECT_CONTROL, INDIRECT_CONTROL, INDIRECT_LOCAL_READ
from pal.shared.result_rendering import render_structured_for_llm
from pal.shared import RuntimeStatus, capability_action, capability_node

from .output_contract import PendingOutput, output_result
from .skills import NativePluginProvider
from .tools import RunInput, SessionInput, session_argument_schema
from .guidance import PRIVILEGED_COMMAND_DESCRIPTION, REMOTE_RUN_GUIDANCE, RESIDENT_SESSION_GUIDANCE


class NativeRunInput(RunInput):
    target: ExecutionTarget = Field(default=0, description=TARGET_DESCRIPTION)
    sudo: bool = Field(default=False, description=PRIVILEGED_COMMAND_DESCRIPTION)


class RemoteStartInput(StrictToolModel):
    target: ExecutionTarget
    action: str = Field(min_length=1, description="Exact start action advertised for this target by list_targets.")
    wait_ready_ms: int = Field(default=0, ge=0, le=300000, description="After a successful startup action, wait up to this long for the authenticated worker and shell to become ready. Probes retry; the startup action does not.")


class RemotePowerInput(StrictToolModel):
    target: ExecutionTarget
    action: Literal["shutdown"] = "shutdown"


class TargetRunInput(RunInput):
    sudo: bool = Field(default=False, description=PRIVILEGED_COMMAND_DESCRIPTION)


class ListRemoteInput(StrictToolModel):
    model_config = ConfigDict(strict=True, extra="forbid", json_schema_extra={
        "if": {"required": ["wait_ready_ms"], "properties": {"wait_ready_ms": {"minimum": 1}}},
        "then": {"required": ["refresh"], "properties": {"refresh": {"const": True}}},
    })
    refresh: bool = Field(default=False, description="Refresh selected targets without waking them.")
    target: ExecutionTarget | None = Field(default=None, description="Exact target ID, name or shortcut; omit to list all. 0 is local.")
    view: Literal["summary", "detail"] = Field(default="summary", description="Summary for target selection and readiness; detail for resources, limits and protocol diagnostics.")
    wait_ready_ms: int = Field(default=0, ge=0, le=300000, description="Requires refresh=true. Retry transient readiness probes up to this deadline without starting the target.")

    @model_validator(mode="after")
    def validate_wait(self):
        if self.wait_ready_ms and not self.refresh:
            raise ValueError("wait_ready_ms requires refresh=true")
        return self


def _target_summary(item):
    """Project decision-relevant facts; unknown observations stay unknown."""
    summary = {key: item[key] for key in (
        "target", "name", "shortcut", "reachable", "probe_error", "needs_start",
        "requires_start", "registered", "execution", "start_actions", "expected_offline",
        "os", "arch", "shell", "probed_at", "management", "readiness",
        "wait_timed_out", "probe_attempts", "waited_ms", "probe_details",
    ) if key in item}
    if "static" in item:
        summary["usage"] = item["static"].get("usage", "")
    if "dynamic" in item:
        dynamic = item["dynamic"]
        summary["dynamic"] = None if dynamic is None else {
            key: dynamic.get(key) for key in (
                "os", "worker_arch", "shell_ready", "active_tasks", "observed_at", "required_user_action",
            )
        }
    return summary


class NativeSessionInput(SessionInput):
    model_config = ConfigDict(strict=True, extra="forbid", json_schema_extra={
        **session_argument_schema(),
        "oneOf": [
            {"required": ["session_id"], "properties": {"session_id": {"type": "integer"}, "output_ref": {"type": "null"}}},
            {"required": ["output_ref"], "properties": {"output_ref": {"type": "string"}, "session_id": {"type": "null"},
                "action": {"enum": ["read", "release"]}, "wait_ms": {"type": "null"}}},
        ],
    })
    session_id: int | None = Field(default=None, gt=0, le=9223372036854775807)
    output_ref: str | None = Field(default=None, min_length=1, description="Supply exactly one of session_id or output_ref. With output_ref, omit all controls including wait_ms; only read/release are allowed. Retained output reference returned after an export failure; read retries export without running the command, release explicitly discards it.")

    @model_validator(mode="after")
    def validate_output_reference(self):
        if (self.session_id is None) == (self.output_ref is None):
            raise ValueError("Provide exactly one of session_id or output_ref")
        if self.output_ref is not None and (self.action not in {"read", "release"} or self.wait_ms is not None):
            raise ValueError("output_ref supports only read or release, without waiting")
        return self


SESSION_ACTIONS = ("read", "write", "resize", "terminate", "release", "watch", "extend", "unwatch")
SESSION_CAPABILITIES = frozenset(f"op_exec_session_{action}" for action in SESSION_ACTIONS)


class SessionIdentifierInput(StrictToolModel):
    session_id: int = Field(gt=0, le=9223372036854775807)


class RetainedOutputInput(StrictToolModel):
    model_config = ConfigDict(strict=True, extra="forbid", json_schema_extra={"oneOf": [
        {"required": ["session_id"], "properties": {"session_id": {"type": "integer"}, "output_ref": {"type": "null"}}},
        {"required": ["output_ref"], "properties": {"output_ref": {"type": "string"}, "session_id": {"type": "null"}, "wait_ms": {"type": "null"}}},
    ]})
    session_id: int | None = Field(default=None, gt=0, le=9223372036854775807)
    output_ref: str | None = Field(default=None, min_length=1, description="Exactly one of session_id or output_ref. A retained output reference permits no waiting and never reruns its producer.")

    @model_validator(mode="after")
    def validate_identifier(self):
        if (self.session_id is None) == (self.output_ref is None):
            raise ValueError("Provide exactly one of session_id or output_ref")
        if self.output_ref is not None and getattr(self, "wait_ms", None) is not None:
            raise ValueError("output_ref does not accept wait_ms")
        return self


class ReadSessionInput(RetainedOutputInput):
    wait_ms: int | None = Field(default=None, ge=0, le=300000, description="Wait for exit, default zero. Only with session_id; does not extend deadlines or rearm notifications.")


class WriteSessionInput(SessionIdentifierInput):
    text: str = Field(description="Exact PTY input; include newline to submit. At most 65536 UTF-8 bytes. Acceptance does not prove processing; inspect output before resending uncertain input.")

    @model_validator(mode="after")
    def validate_input_bytes(self):
        if len(self.text.encode("utf-8")) > 65536:
            raise ValueError("PTY input must fit the 64 KiB input queue")
        return self


class ResizeSessionInput(SessionIdentifierInput):
    rows: int = Field(ge=1, le=65535)
    columns: int = Field(ge=1, le=65535)


class WatchSessionInput(SessionIdentifierInput):
    wait_ms: int = Field(gt=0, le=300000, description="Arm one background decision event; returns immediately.")
    extend_by_ms: int | None = Field(default=None, ge=0, le=2147483647, description="Optional atomic addition to an unexpired extendable finite deadline; does not create a deadline.")


class ExtendSessionInput(SessionIdentifierInput):
    extend_by_ms: int = Field(gt=0, le=2147483647, description="Add to an existing unexpired extendable finite deadline; no deadline cannot be extended.")


STATUS_GUIDANCE = ToolGuidance(
    search_domain="shell", search_domain_aliases=("terminal",),
    search_domain_description="Shell command execution and retained session output.",
    search_terms=("status", "health", "inventory", "sessions", "running", "background", "retained", "recovery"),
    search_objects=("session", "sessions", "output", "outputs"),
    purpose="Show current shell sessions, last observed execution states, and retained output references awaiting export recovery.",
    use_when="A session ID, execution state or lost output_ref is needed, including after context compaction. retained_outputs lists delivered export failures only; read_shell_session with its output_ref retries exporting retained output without rerunning the command.",
    do_not_use_when="The returned result already contains the session and next operation you need.",
    failure_next_steps="Use inspect_execution_state and observe_core if the execution backend itself is unavailable.",
    next_tool_hints=(
        NextToolHint(name="read_shell_session", use_when="Retry export with a listed retained output_ref after resolving output storage availability."),
    ),
)


class NativeExecutionProvider(ExecutionIntrospectionProvider):
    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="shell", aliases=("run_shell",),
        InputModel=NativeRunInput, OutputModel=StructuredToolOutput, execution=DIRECT_CONTROL,
        async_handler_name="shell_async", metadata={"background_execution": True, "preserve_role_contract": True, "native_shell_action": "run"}, guidance=REMOTE_RUN_GUIDANCE,
    )
    def shell(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def shell_async(self, call):
        execution = call.meta["execution_runtime"]
        owner = execution.shell_owner
        budget = call.meta.get("budget")
        turn_id = str(call.meta.get("turn_id") or "")
        continuation = owner.core.active_turn_context(turn_id) if owner.core is not None else None
        lease_id = call.meta["tool_call"].call_id
        owner.input_leases[lease_id] = (execution.result_snapshots, execution.result_snapshots.lease_request(turn_id))
        delivery_context = {"input_lease_id": lease_id, "origin_turn": turn_id, "budget": budget, "binding": getattr(continuation, "delivery_binding", None),
                            "committed": False, "cmd": call.args["cmd"], "tty": bool(call.args.get("tty")),
                            "transient": bool(call.meta.get("transient_execution"))}
        try:
            result = await owner.shell.run(**dict(call.args), turn_id=turn_id, delivery_context=delivery_context, retain_output=True, load_output=False)
        except BaseException as exc:
            from .adapter import ShellRejected
            if (isinstance(exc, ShellRejected) or getattr(exc, "effect", "") == "not_started"
                or isinstance(exc, asyncio.CancelledError) and not call.args.get("target", 0)
                   and not call.args.get("sudo", False)):
                # Only the direct local adapter reaps a cancelled submission before raising.
                # Target 0 privilege uses a worker ticket and may already have committed.
                owner.release_input_lease(lease_id)
            # Unknown remote outcomes retain their input lease until reconciliation
            # or owner shutdown; a transport failure does not prove execution ended.
            raise
        sid = result["session_id"]
        if sid:
            owner.sessions[sid] = {**delivery_context, "target": result.get("target", 0)}
        from .adapter import TERMINAL
        if not sid or result["status"] in TERMINAL:
            owner.release_input_lease(lease_id)
        return await owner.stage(call, result)

    def session(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_async(self, call):
        owner = call.meta["execution_runtime"].shell_owner
        args = dict(call.args)
        transient = bool(call.meta.get("transient_execution"))
        turn_id = str(call.meta.get("turn_id") or "")
        output_ref = args.pop("output_ref", None)
        if output_ref is not None:
            pending = owner.pending.get(output_ref)
            if pending is None or not pending.delivered or not pending.failure:
                raise ToolRejectedError("Retained output reference is unavailable", error_code="invalid_output_ref")
            if args.get("action", "read") == "release":
                await owner.shell.release_output(pending.result)
                owner.pending.pop(output_ref, None)
                owner.forget_session(pending.result.get("session_id", 0))
                return output_result({"status": "released"})
            borrowed = transient and (pending.borrowed or pending.turn_id != turn_id)
            return await owner.stage(call, pending.result, recovery_of=output_ref, borrowed=borrowed)
        if args.get("action", "read") == "read":
            for old_id, pending in tuple(owner.pending.items()):
                if pending.delivered and pending.failure and pending.result.get("session_id") == args["session_id"]:
                    borrowed = transient and (pending.borrowed or pending.turn_id != turn_id)
                    return await owner.stage(call, pending.result, recovery_of=old_id, borrowed=borrowed)
        borrowed = transient and owner.sessions.get(args["session_id"], {}).get("origin_turn") != turn_id
        if args.get("action") == "release" and args["session_id"] >= 1 << 48:
            from .recovery import retry_read
            result = await retry_read(lambda: owner.shell.session_snapshot(**args),
                                      stage="release", identity=args["session_id"])
        else:
            result = await owner.shell.session_snapshot(**args)
        if not borrowed:
            owner.observations.record(result)
        tracked = owner.sessions.get(args["session_id"])
        if tracked is not None and not borrowed:
            tracked["latest_status"] = result["status"]
        if result["status"] == "terminating" and owner.events is not None:
            owner.events.invalidate(args["session_id"], result)
        if args.get("action") in {"watch", "extend", "unwatch"}:
            sid = args["session_id"]
            session = owner.sessions.get(sid)
            if session is not None:
                session.update(watching=result.get("watching", True), latest_status=result["status"],
                               watch_generation=result.get("watch_generation", 0))
                if args.get("action") == "watch":
                    session.pop("output_failure_reported", None)
            if owner.events is not None:
                owner.events.invalidate(sid, result)
            raw = output_result(result)
            owner.pending[call.meta["tool_call"].call_id] = PendingOutput(
                result, str(call.meta.get("turn_id") or ""), raw=raw, covers_output=False)
            return raw
        if result["status"] == "released":
            owner.forget_session(result["session_id"])
            return output_result({"session_id": result["session_id"], "status": "released"})
        return await owner.stage(call, result, borrowed=borrowed)


    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_read",
        aliases=("read_shell_session",), InputModel=ReadSessionInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_read_async",
        examples=({'session_id': 1},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "read"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('read', 'inspect', 'retrieve', 'output', 'stdout', 'stderr', 'progress', 'export'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Read an existing shell session or retry export of retained output.', use_when='Use a returned identifier for a needed fresh snapshot or retained-output recovery. Delivery in the owning conversation updates output acknowledgement; do not poll repeatedly or rerun the command.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_read(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_read_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "read"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_write",
        aliases=("write_shell_session",), InputModel=WriteSessionInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_write_async",
        examples=({'session_id': 1, 'text': '\n'},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "write"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('send', 'type', 'stdin', 'input', 'pty', 'terminal'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Send exact input to a live PTY shell session.', use_when='Requires a live PTY with open stdin. Acceptance only confirms queued input; inspect output before repeating uncertain input.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_write(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_write_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "write"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_resize",
        aliases=("resize_shell_session",), InputModel=ResizeSessionInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_resize_async",
        examples=({'session_id': 1, 'rows': 24, 'columns': 80},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "resize"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('resize', 'terminal', 'pty', 'size', 'dimensions'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Resize a live PTY shell session.', use_when='Requires a live PTY; rows and columns are terminal dimensions.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_resize(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_resize_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "resize"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_terminate",
        aliases=("terminate_shell_session",), InputModel=SessionIdentifierInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_terminate_async",
        examples=({'session_id': 1},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "terminate"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('cancel', 'stop', 'kill', 'terminate', 'process'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Request cancellation of an existing shell session.', use_when='Cancellation acceptance does not establish exit; read terminal status to confirm.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_terminate(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_terminate_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "terminate"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_release",
        aliases=("release_shell_session",), InputModel=RetainedOutputInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_release_async",
        examples=({'session_id': 1},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "release"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('discard', 'forget', 'cleanup', 'release', 'retained'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Discard completed shell session output or retained failed export.', use_when='Release only when output is no longer needed. A running session cannot be released.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_release(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_release_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "release"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_watch",
        aliases=("watch_shell_session",), InputModel=WatchSessionInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_watch_async",
        examples=({'session_id': 1, 'wait_ms': 1000},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "watch"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('watch', 'notify', 'notification', 'completion', 'background'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Arm one background shell session decision event.', use_when='Returns immediately without stopping execution; optional extension applies only to an unexpired extendable finite deadline.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_watch(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_watch_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "watch"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_extend",
        aliases=("extend_shell_session",), InputModel=ExtendSessionInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_extend_async",
        examples=({'session_id': 1, 'extend_by_ms': 1000},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "extend"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('extend', 'timeout', 'deadline', 'duration'),
            search_objects=('session', 'sessions', 'output', 'deadline', 'deadlines'),
            purpose='Extend an existing finite shell session deadline.', use_when='Requires an unexpired extendable finite deadline. No deadline needs no extension.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_extend(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_extend_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "extend"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="session_unwatch",
        aliases=("unwatch_shell_session",), InputModel=SessionIdentifierInput, OutputModel=StructuredToolOutput,
        execution=INDIRECT_CONTROL, async_handler_name="session_unwatch_async",
        examples=({'session_id': 1},),
        metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "session", "native_shell_session_action": "unwatch"},
        guidance=ToolGuidance(
            search_domain="shell",
            search_domain_description="Shell command execution and retained session output.",
            search_terms=('silence', 'mute', 'stop', 'notifications', 'unwatch'),
            search_objects=('session', 'sessions', 'output'),
            purpose='Disable unsolicited notifications from a shell session.', use_when='Does not stop the process or discard output; watch_shell_session restores attention.',
            do_not_use_when="Do not invent identifiers or replay the original command to retrieve output.",
            failure_next_steps="Inspect previously delivered output or inspect_shell_status. A missing session does not prove the command never ran; reconcile uncertain controls before repeating them.",
        ),
    )
    def session_unwatch(self, call):
        raise RuntimeError("native shell requires asynchronous execution")

    async def session_unwatch_async(self, call):
        return await self.session_async(replace(call, args={**call.args, "action": "unwatch"}))

    @capability_action(
        namespace="operation", scope="module", family="exec", action_name="status", aliases=("inspect_shell_status",),
        InputModel=EmptyToolInput, OutputModel=StructuredToolOutput, execution=INDIRECT_LOCAL_READ,
        guidance=STATUS_GUIDANCE, async_handler_name="shell_status_async", metadata={"background_execution": True, "preserve_role_invocation_mode": True, "native_shell_action": "status"},
    )
    def shell_status(self, call):
        owner = call.meta["execution_runtime"].shell_owner
        return _result({"sessions": [
            {"session_id": sid, "cmd": item["cmd"], "watching": item.get("watching", True),
             "last_observed_status": item.get("latest_status", "running"), "target": item.get("target", 0),
             **({"observation_error": item["observation_error"]} if item.get("observation_error") else {})}
            for sid, item in owner.sessions.items()],
            "retained_outputs": [
                {"output_ref": call_id, "target": pending.result.get("target", 0),
                 "status": pending.result["status"],
                 **({"session_id": pending.result["session_id"]} if pending.result.get("session_id") else {})}
                for call_id, pending in owner.pending.items() if pending.delivered and pending.failure
            ]})

    async def shell_status_async(self, call):
        from .adapter import TERMINAL
        owner = call.meta['execution_runtime'].shell_owner
        payload = self.shell_status(call).structured
        local_work = owner.completion_blocked_for(0) or any(
            item.get('target', 0) == 0 and item.get('latest_status') not in TERMINAL
            for item in owner.sessions.values())
        targets = [{'target': 0, 'execution': {'blocked': False, 'has_work': bool(local_work)}}]
        if owner.remote_port:
            if owner._shell:
                for target in {t.target for t in owner.shell.operations.values()}:
                    await owner.shell.sync_target(target)
            targets.extend({'target': item['target'], 'execution': item.get('execution', {})}
                           for item in await owner.remote_port.list(False) if item['target'] != 0)
        return _result({**payload, 'targets': targets})


@capability_node(namespace="operation", scope="module", kind="module", source="plugin:remote", target_kind="module")
class RemoteTargetProvider(NativePluginProvider):
    """Publish target management only from the resident remote plugin handle."""

    @capability_action(
        namespace="operation", scope="module", family="remote", action_name="remote_list", aliases=("list_targets",),
        InputModel=ListRemoteInput, OutputModel=StructuredToolOutput, execution=INDIRECT_LOCAL_READ,
        async_handler_name="list_targets_async", metadata={"background_execution": True, "native_shell_action": "list_targets"}, guidance=ToolGuidance(
            search_domain="remote",
            search_domain_aliases=("remote host",),
            search_domain_description="Discover targets and manage startup/shutdown; execute commands and manage sessions in shell.",
            search_terms=('host', 'hosts', 'worker', 'workers', 'machine', 'machines', 'connection', 'connectivity', 'readiness', 'available', 'configured'),
            search_objects=('target', 'targets'),
            purpose="List the local host (target 0) and configured remote execution targets, with their readiness.",
            use_when="Find a target or inspect readiness. Summary includes configured/last-known privilege and management facts with source/time; these do not establish current availability. Use refresh=true to verify, optionally with wait_ready_ms for a booting target. Limit refresh to a known target. Choose view=detail for resources/protocol diagnostics. Inspect probe_error; failure alone does not establish a need to wake the machine.",
            do_not_use_when="A returned session already fixes its target.",
            failure_next_steps="Unreachable entries remain valid targets. Inspect probe_error; connection or authentication failure does not prove a startup action is needed. For deeper diagnosis, repeat with the target ID and view=detail.",
        ),
    )
    def list_targets(self, call):
        raise RuntimeError("Use asynchronous target discovery")

    async def list_targets_async(self, call):
        owner = call.meta["execution_runtime"].shell_owner
        import os
        import platform
        from pal_shell_contracts import RemoteFailure
        local = {"target": 0, "name": "local", "requires_start": False, "registered": True,
                 "os": platform.system(), "arch": platform.machine(), "logical_cpus": os.cpu_count(),
                 "shell": {"executable": "/bin/bash", "invocation": ["-lc"]}}
        target = call.args.get("target")
        refresh = call.args.get("refresh", False)
        wait_ready_ms = call.args.get("wait_ready_ms", 0)
        items = [local] if target in (None, 0) else []

        async def listed_for(selected):
            if owner.remote_port is None:
                return []
            if owner._shell is not None:
                return await owner.shell.list_targets(refresh, target=selected, wait_ready_ms=wait_ready_ms)
            return await owner.remote_port.list(refresh, target=selected, wait_ready_ms=wait_ready_ms)

        def merge_local(rows):
            slot = next((row for row in rows if row.get('target') == 0), None)
            if slot is not None:
                local.update({key: value for key, value in slot.items()
                              if key not in {'target', 'name', 'requires_start', 'registered'}})

        if target is None:
            listed = await listed_for(None)
            merge_local(listed)
            items.extend(row for row in listed if row.get('target') != 0)
        elif target == 0:
            try:
                listed = await listed_for(0)
            except RemoteFailure as exc:
                if exc.code != 'invalid_target':
                    raise
                listed = []
            merge_local(listed)
        else:
            items.extend(await listed_for(target))
        if target is not None and not items:
            raise ToolRejectedError("Target is not configured", error_code="invalid_target")
        view = call.args.get("view", "summary")
        if view == "summary":
            items = [_target_summary(item) for item in items]
        result = _result({"targets": items, "remote_attached": owner.remote_port is not None, "view": view})
        startable = [(item["target"], item.get("name"), item.get("start_actions"))
                     for item in items if item.get("target") and item.get("needs_start") and item.get("start_actions")]
        if startable:
            from pal.execution.tool_facade import ToolAffordance
            from dataclasses import replace
            result = replace(result, affordances=[
                ToolAffordance(tool="call_tool", arguments={"name": "start_remote_target", "args": {
                    "target": target_id, "action": actions[0]}},
                    reason=f"Target {name} reports needs_start; configured start action '{actions[0]}' is available.")
                for target_id, name, actions in startable])
        return result

    @capability_action(
        namespace="operation", scope="module", family="remote", action_name="remote_start", aliases=("start_remote_target",),
        InputModel=RemoteStartInput, OutputModel=StructuredToolOutput, execution=INDIRECT_CONTROL,
        async_handler_name="remote_start_async", metadata={"background_execution": True, "native_shell_action": "remote_start"}, guidance=ToolGuidance(
            search_domain="remote",
            search_domain_aliases=("remote host",),
            search_domain_description="Discover targets and manage startup/shutdown; execute commands and manage sessions in shell.",
            search_objects=("target", "targets"),
            search_terms=("wake", "waking", "boot", "startup"),
            purpose="Invoke one preconfigured target startup action (wake or service start). Optionally wait_ready_ms for the authenticated worker and shell; action completion alone does not prove readiness.",
            use_when="list_targets reports a configured wake or user-service start action that is needed.",
            do_not_use_when="A target is already available; this is not command replay or worker restart.",
            failure_next_steps="Inspect the startup action's returncode separately from readiness. If not ready, use list_targets(refresh=true, wait_ready_ms=...) on this target; do not repeat the startup action just to probe.",
        ),
    )
    def remote_start(self, call):
        raise RuntimeError("Use asynchronous remote management")

    async def remote_start_async(self, call):
        owner = call.meta["execution_runtime"].shell_owner
        payload = dict(await owner.shell._port().call('start', dict(call.args)))
        result = _result(payload, status=RuntimeStatus.ERROR if payload.get("returncode", 0) != 0 else RuntimeStatus.OK)
        from pal.execution.tool_facade import ToolAffordance
        from dataclasses import replace
        if payload.get("readiness") == "ready" or payload.get("returncode", 0) != 0:
            return result
        return replace(result, affordances=[ToolAffordance(tool="call_tool", arguments={"name": "list_targets", "args": {
            "target": call.args["target"], "refresh": True, "wait_ready_ms": 30000}},
            reason="Wait for worker/shell readiness without repeating the startup action.")])

    @capability_action(
        namespace="operation", scope="module", family="remote", action_name="remote_power", aliases=("shutdown_remote_target",),
        InputModel=RemotePowerInput, OutputModel=StructuredToolOutput, execution=INDIRECT_CONTROL,
        async_handler_name="remote_power_async", metadata={"background_execution": True, "native_shell_action": "remote_power"}, guidance=ToolGuidance(
            search_domain="remote",
            search_domain_aliases=("remote host",),
            search_domain_description="Discover targets and manage startup/shutdown; execute commands and manage sessions in shell.",
            search_terms=('power', 'off', 'shutdown', 'stop', 'machine', 'host', 'worker'),
            search_objects=('target', 'targets'),
            purpose="Request target shutdown after a single human approval and atomic worker busy check. Accepted does not prove power-off; unknown is an unconfirmed outcome, not success.",
            use_when="list_targets reports management.shutdown.supported=true and the target owner authorizes shutdown.",
            do_not_use_when="Only disconnecting the plugin or stopping one command is intended; never shut down this Pal host.",
            failure_next_steps="Accepted does not prove power-off. An unknown outcome must not be treated as success; busy rejects without scheduling later shutdown.",
        ),
    )
    def remote_power(self, call):
        raise RuntimeError("Use asynchronous remote management")

    async def remote_power_async(self, call):
        owner = call.meta["execution_runtime"].shell_owner
        resolved = await owner.shell._port().resolve(call.args['target'])
        payload = dict(await owner.shell.privileged(resolved['target'], 'shutdown', target_route=resolved, turn_id=str(call.meta.get('turn_id') or '')))
        payload['target_name'] = resolved['target_name']
        payload["shutdown_confirmed"] = False
        payload["outcome_note"] = "Accepted does not prove power-off; an unknown outcome must not be repeated automatically."
        return _result(payload, status=RuntimeStatus.ERROR if payload.get("status") == "unknown" else RuntimeStatus.OK)


def _result(payload, *, status=RuntimeStatus.OK):
    text = render_structured_for_llm(payload)
    return CapabilityResult(status=status, structured=payload, text=text, llm_text=text)


def build_provider(runtime):
    """Compile configured projections without extending Pal's alias semantics."""
    import tomllib
    from pathlib import Path
    from dataclasses import replace
    from pal_shell_contracts import Target, parse_remote_targets
    if runtime.runtime_root is None:
        return NativeExecutionProvider(runtime=runtime)
    path = Path(runtime.runtime_root) / 'config' / 'remote.toml'
    targets = parse_remote_targets(tomllib.loads(path.read_text()).get('targets', [])) if path.exists() else []
    aliases = set()
    ids = set()
    methods = {}
    for target in targets:
        if target.target in ids:
            raise ValueError('Duplicate remote target')
        ids.add(target.target)
        if not target.shortcut:
            continue
        alias = 'run_shell_' + target.shortcut
        if alias in aliases:
            raise ValueError('Target shortcuts must be unique')
        aliases.add(alias)
        name = 'shortcut_' + target.shortcut
        async_name = name + '_async'
        def sync(self, call):
            raise RuntimeError('Use asynchronous native shell')
        async def run(self, call, target_id=target.target):
            return await self.shell_async(replace(call, args={**call.args, 'target': target_id}))
        sync.__name__ = name
        methods[name] = capability_action(namespace='operation', scope='module', family='exec',
            action_name=name, aliases=(alias,), InputModel=TargetRunInput,
            OutputModel=StructuredToolOutput, execution=DIRECT_CONTROL,
            async_handler_name=async_name,
            metadata={'background_execution': True, 'preserve_role_contract': True,
                      'native_shell_action': 'run', 'native_shell_target': target.target},
            guidance=REMOTE_RUN_GUIDANCE.model_copy(update={
                'purpose': f'Run a shell command on configured target {target.target} ({target.name}). The target is fixed.',
            }))(sync)
        methods[async_name] = run
    provider_type = type('ConfiguredNativeExecutionProvider', (NativeExecutionProvider,), methods)
    return provider_type(runtime=runtime)
