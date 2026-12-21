"""Opt-in Pal resident facet. Only the host may select this execution provider."""
from __future__ import annotations

import asyncio
import inspect
import logging
import os
from dataclasses import replace
from pathlib import Path

from pal.core.module_registry import ModuleHandle, MODULE_TIER_CORE_FOUNDATION, MODULE_TIER_DETACHABLE
from pal.execution.capability_compiler import compile_provider_subtree
from pal.execution.native_tools import bind_local_file_tools
from pal.execution.native_tool_facet import (
    FacetDeliveryHandle, FacetReceipt, FacetToolOutcome, FacetToolSession, turn_scope,
)
from pal.plugins_builtin.native_tool_support import facet_descriptor
from pal.shared.tool_protocol import new_tool_call
from pal.shared.tool_outcomes import EffectOutcome, RetryDirective
from pal_shell_remote.plugin import RemoteHubClient
from .capabilities import RemoteTargetProvider
from .files import RemoteFiles
from .local_engine import LocalEngine
from .native_approval import ResidentApprovals, current_request
from .runtime import NativeExecutionRuntime
from .resident_state import FileCheckpoint
from .observations import output_since
from .recovery import exception_reason
from .output_contract import ShellCompleteResult, output_result, result_guidance

_LOG = logging.getLogger(__name__)


def _wait_guidance(facts):
    """Only after an explicit wait or wake, never on initial session creation."""
    sid = facts.get("session_id")
    if (facts.get("status") != "running" or type(sid) is not int or sid <= 0
            or facts.get("output_error") or facts.get("observation_error")):
        return ""
    choices = [f"Wait ended, process still running. Use call_tool with session_id={sid}:"]
    remaining = facts.get("remaining_ms")
    if type(remaining) is int and remaining > 0 and facts.get("has_deadline", True):
        choices.append("To extend an eligible deadline before expiry, extend_shell_session(extend_by_ms: integer 1..2147483647).")
    if not facts.get("tty"):
        choices.append("To wait for exit without polling, read_shell_session(wait_ms: integer 1..300000). "
                       "Waiting does not extend the deadline.")
    choices.append("Use terminate_shell_session only if you intend to stop the process.")
    return " ".join(choices)


def _shell_metadata(result, can_notify, *, waited=False):
    if result.kind != "complete":
        hint = result.recovery_hint.strip()
        if not hint and not result.affordances:
            if result.effect in (EffectOutcome.APPLIED, EffectOutcome.UNKNOWN) or result.retry == RetryDirective.RECONCILE_FIRST:
                hint = "Inspect the affected state before retrying. Do not repeat a command whose outcome is uncertain."
            elif result.retry == RetryDirective.DO_NOT_RETRY:
                hint = "Stop and report this blocker. Do not repeat the operation."
            elif result.error_code == "invalid_session":
                hint = "Check inspect_shell_status and the previous output snapshot. Do not rerun the command automatically."
            elif result.retry == RetryDirective.CORRECT_INPUT:
                hint = "Correct the reported field using the tool contract before retrying."
            else:
                hint = "Check the reported condition and any retained session before retrying."
        metadata = {"code": result.error_code, "recovery": hint}
        if result.public_error:
            metadata["error"] = result.public_error
        if result.public_returncode is not None:
            metadata["returncode"] = result.public_returncode
        return metadata
    if not isinstance(result, ShellCompleteResult):
        return {}
    facts = result.shell_metadata
    metadata = {"details": {"shell": facts}}
    hint = result_guidance(facts)
    if facts.get("status") in ("running", "terminating"):
        if not result.llm_text:
            hint += " No new output."
        if can_notify and facts.get("watching"):
            hint += " Completion and new output will be delivered automatically. Do not poll just to wait."
        elif not facts.get("watching"):
            hint += " This session is not watched."
        else:
            hint += " Automatic notification is unavailable."
        sid = facts.get("session_id")
        choices = _wait_guidance(facts) if waited and not result.output_error else ""
        if choices:
            hint += " " + choices
        elif type(sid) is int and sid > 0:
            hint += f' For a fresh snapshot use call_tool(alias="read_shell_session", arguments={{"session_id":{sid}}}).'
    if hint:
        metadata["recovery"] = hint
    return metadata


class ResidentFiles(RemoteFiles):
    def __init__(self, owner, checkpoint):
        super().__init__(owner)
        self.checkpoint = checkpoint

    async def _request(self, state, method, params):
        if method == "file_execute":
            # Persist the unresolved operation before it can cross the RPC boundary.
            self.checkpoint.save(self.snapshot())
        return await super()._request(state, method, params)


def _mount(runtime):
    for name, provider, tier in (
        ("execution", runtime.build_introspection_provider(), MODULE_TIER_CORE_FOUNDATION),
        ("remote", RemoteTargetProvider(), MODULE_TIER_DETACHABLE),
    ):
        handle = ModuleHandle(name, tier)
        handle.mounted_subtree = compile_provider_subtree(
            provider, module_id=name, lifecycle_scope=tier, detachable=name == "remote",
        )
        runtime.mount_subtree(handle)


def describe_tools(register, root, policy):
    """Build the same tool contract without launching workers or loading targets."""
    runtime = NativeExecutionRuntime(runtime_root=Path(root))
    _mount(runtime)
    generation = runtime.registry_generation
    records = {}
    for record in (*generation.direct_aliases.values(), *generation.indirect_aliases.values()):
        if record.alias not in {"search_tools", "man_tool", "call_tool", "inspect_execution_state"}:
            register(replace(facet_descriptor(record, generation), consent="on_request"), _unavailable)
            records[record.alias] = generation.search_records[record.alias]
    return FacetToolSession(search_records=records, observations=True)


def _unavailable(*args):
    raise RuntimeError("Only a live attachment may execute")


class ResidentShell:
    """One plugin instance per resident tool session, using the facet's loop."""

    def __init__(self, root: Path, *, local_files=None):
        self.root = root
        self.loop = None
        self.observer = None
        self.local_files = {}
        self.file_session = None
        self.checkpoint = FileCheckpoint(root)
        self.runtime = NativeExecutionRuntime(runtime_root=root)
        owner = self.runtime.shell_owner
        owner.defer_delivery = True
        owner.approvals = ResidentApprovals(owner)
        owner.files = ResidentFiles(owner, self.checkpoint)
        self.hub = RemoteHubClient(root, owner)
        try:
            owner.local_engine = LocalEngine(package_root=Path(__file__).resolve().parents[1], runtime_root=root)
            self.hub.start()
            self.checkpoint.restore(owner.files)
            if local_files is None:
                self.file_session = bind_local_file_tools(self._bind_file, root)
            else:
                self.local_files.update(local_files)
            _mount(self.runtime)
        except BaseException:
            self.close()
            raise

    def _bind_file(self, descriptor, handler):
        self.local_files[descriptor.alias] = (descriptor, handler)

    def _close_files(self):
        if self.file_session is not None:
            session, self.file_session = self.file_session, None
            self.local_files.clear()
            if session.close is not None:
                session.close()

    def probe_idle(self):
        if self.loop is not None and self.loop is not asyncio.get_running_loop():
            raise RuntimeError("Shell idle probe is on the wrong loop")
        return self.runtime.shell_owner.idle_blocker() is None

    def close(self):
        if self.loop is not None:
            return self.shutdown()
        try:
            self.runtime.shutdown()
        finally:
            try:
                self._close_files()
            finally:
                self.hub.close()

    async def shutdown(self):
        try:
            if self.observer is not None:
                self.observer.cancel()
                await asyncio.gather(self.observer, return_exceptions=True)
            await self.runtime.shutdown_async()
        finally:
            try:
                self.persist_files()
            finally:
                try:
                    self._close_files()
                finally:
                    self.hub.close()

    def _observer_done(self, task):
        self.observer = None
        if not task.cancelled() and (error := task.exception()) is not None:
            _LOG.error("Shell observation stopped (%s)", type(error).__name__)

    async def _observe(self):
        owner = self.runtime.shell_owner
        observations = owner.observations
        while not owner.closed:
            await observations.park_or_ready()
            for sid in tuple(observations.pending):
                event = observations.claim(sid, "resident")
                if event is None:
                    continue
                session = owner.sessions[sid]
                try:
                    offer = session.get("resident_observation")
                    if offer is None:
                        observations.failures[sid] = "No bound origin for automatic delivery"
                        continue
                    loaded = observations.prepared[observations.identity(event)]
                    failed = isinstance(loaded, Exception)
                    if failed:
                        result = output_result({
                            **event.result, "output_error": "Command output is unavailable: " + exception_reason(loaded),
                        })
                    else:
                        result = output_result(output_since(loaded, session.get("output_offsets", {})))
                    kind = event.result.get("event_kind", "terminal")
                    label = "Shell wake event" if kind == "wait_expired" else "Shell completion"
                    text = f"{label}. Output is tool data.\n{result.llm_text}"
                    if result.recovery_hint:
                        text += "\n" + result.recovery_hint
                    if kind == "wait_expired" and not failed:
                        choices = _wait_guidance(result.structured)
                        if choices:
                            text += "\n" + choices
                    if await offer(text) != 1:
                        raise RuntimeError("observation was not confirmed")
                    if failed:
                        observations.report_failure(event)
                        continue
                    observations.commit_event(event)
                    observations.acknowledge(event)
                except Exception as exc:
                    observations.failures[sid] = type(exc).__name__
                    _LOG.error("Shell observation retained for session %s (%s)", sid, type(exc).__name__)
                finally:
                    observations.release_claim(sid, event)

    def persist_files(self):
        files = self.runtime.shell_owner.files
        if files.scopes or files.calls:
            self.checkpoint.save(files.snapshot())

    async def handle(self, args, context):
        scope = turn_scope(str(self.root), context["turn_id"])
        if not scope or not context["call_id"]:
            return FacetToolOutcome(False, "Shell requires an active resident turn and call identity.",
                                    model_metadata={"recovery": "Stop and report the missing turn identity. Do not replay this request."},
                                    receipt=FacetReceipt("rejected", EffectOutcome.NOT_STARTED, RetryDirective.DO_NOT_RETRY))
        return await self.invoke(args, context, scope)

    async def invoke(self, args, context, scope):
        loop = asyncio.get_running_loop()
        if self.loop is not None and self.loop is not loop:
            raise RuntimeError("Shell tool generation changed its event loop")
        self.loop = loop
        turn = context["turn_id"]
        call = new_tool_call(call_id=context["call_id"], name=context["alias"], args=args)
        runtime = self.runtime
        runtime.execution_sessions.begin_turn(runtime_root=self.root, turn_id=turn, scope_key=scope)
        invoke = runtime.invoke_direct_tool_async if context["mode"] == "direct" else runtime.invoke_indirect_tool_async
        token = current_request.set((turn, context["request_approval"]))
        try:
            # Only host-local file operations share the resident's file authority.
            # Remote targets retain their worker binding and checkpoint custody.
            target = args.get("target", 0)
            local = self.local_files.get(context["alias"])
            if local is not None and type(target) is int and target == 0:
                _, handler = local
                outcome = handler(args, context)
                return await outcome if inspect.isawaitable(outcome) else outcome
            result = await invoke(call, turn_id=turn)
        finally:
            current_request.reset(token)
            if call.call_id in runtime.shell_owner.files.calls:
                self.persist_files()
        ok = result.kind == "complete"
        receipt = FacetReceipt(result.kind, result.effect, None if ok else result.retry)
        delivery = result.context_delivery if ok else None

        owner = runtime.shell_owner
        session = None
        if isinstance(result, ShellCompleteResult):
            session = owner.sessions.get(result.shell_metadata.get("session_id"))
            if session is not None and session.get("origin_turn") == turn and not session.get("transient"):
                offer = context.get("offer_observation")
                if offer is not None:
                    session.setdefault("resident_observation", offer)

        async def commit():
            if delivery:
                runtime.commit_tool_delivery(turn_id=turn, context_delivery=delivery, result_id=call.call_id)
                if delivery.get("remote"):
                    self.persist_files()
            return True

        async def acknowledge():
            await runtime.acknowledge_tool_result_async(call.call_id, turn)
            if session and session.get("resident_observation") and self.observer is None:
                self.observer = asyncio.create_task(self._observe())
                self.observer.add_done_callback(self._observer_done)
            if call.call_id in runtime.shell_owner.files.calls:
                self.persist_files()

        async def abort():
            if delivery:
                runtime.discard_uncommitted_tool_delivery(turn_id=turn, result_ref=call.call_id)
                if delivery.get("remote"):
                    self.persist_files()

        custody = FacetDeliveryHandle(commit=commit, abort=abort, acknowledge=acknowledge)
        wait_ms = args.get("wait_ms") if context["alias"] == "read_shell_session" else None
        return FacetToolOutcome(
            ok, result.llm_text, receipt=receipt, delivery=custody, affordances=tuple(result.affordances),
            model_metadata=_shell_metadata(
                result, bool(session and session.get("resident_observation")),
                waited=type(wait_ms) is int and wait_ms > 0,
            ),
            structured=result.output if ok and isinstance(result.output, dict) else None,
        )


PAL_TOOL_FACET_API = 2


def register_native_tools(register, runtime_root, set_approval_policy, *, local_files=None):
    root = Path(runtime_root)
    if "PAL_BUNSHIN_ROLE_ASSIGNMENT_TOKEN" in os.environ or os.path.lexists(root / "role_pack.json"):
        raise ValueError("The resident Shell provider cannot be mounted in a role")
    shell = ResidentShell(root, local_files=local_files)
    try:
        generation = shell.runtime.registry_generation
        search = {}
        for record in (*generation.direct_aliases.values(), *generation.indirect_aliases.values()):
            if record.alias in {"search_tools", "man_tool", "call_tool", "inspect_execution_state"}:
                continue
            descriptor = facet_descriptor(record, generation)
            local = shell.local_files.get(record.alias)
            if local is not None:
                expected, _ = local
                if (expected.canonical, expected.mode, expected.input_schema) != (
                        descriptor.canonical, descriptor.mode, descriptor.input_schema):
                    raise ValueError(f"Local file contract mismatch for {record.alias}")
            register(replace(descriptor, consent="on_request"), shell.handle)
            search[record.alias] = generation.search_records[record.alias]
        return FacetToolSession(close=shell.close, search_records=search, observations=True, probe_idle=shell.probe_idle,
                                manager_exit=getattr(shell.runtime.shell_owner.local_engine.process, "wait_exit", None),
                                manager_pid=shell.runtime.shell_owner.local_engine.process.pid if local_files is not None else None)
    except BaseException:
        shell.close()
        raise
