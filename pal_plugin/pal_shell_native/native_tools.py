"""Opt-in Pal resident facet. Only the host may select this execution provider."""
from __future__ import annotations

import asyncio
import inspect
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


class ResidentFiles(RemoteFiles):
    def __init__(self, owner, checkpoint):
        super().__init__(owner)
        self.checkpoint = checkpoint

    async def _request(self, state, method, params):
        if method == "file_execute":
            # Persist the unresolved operation before it can cross the RPC boundary.
            self.checkpoint.save(self.snapshot())
        return await super()._request(state, method, params)


class ResidentShell:
    """One plugin instance per resident tool session, using the facet's loop."""

    def __init__(self, root: Path):
        self.root = root
        self.loop = None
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
            self.file_session = bind_local_file_tools(self._bind_file, root)
            for name, provider, tier in (
                ("execution", self.runtime.build_introspection_provider(), MODULE_TIER_CORE_FOUNDATION),
                ("remote", RemoteTargetProvider(), MODULE_TIER_DETACHABLE),
            ):
                handle = ModuleHandle(name, tier)
                handle.mounted_subtree = compile_provider_subtree(
                    provider, module_id=name, lifecycle_scope=tier, detachable=name == "remote",
                )
                self.runtime.mount_subtree(handle)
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
            await self.runtime.shutdown_async()
        finally:
            try:
                self.persist_files()
            finally:
                try:
                    self._close_files()
                finally:
                    self.hub.close()

    def persist_files(self):
        files = self.runtime.shell_owner.files
        if files.scopes or files.calls:
            self.checkpoint.save(files.snapshot())

    async def handle(self, args, context):
        scope = turn_scope(str(self.root), context["turn_id"])
        if not scope or not context["call_id"]:
            return FacetToolOutcome(False, "Shell requires an active resident turn and call identity.",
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

        async def commit():
            if delivery:
                runtime.commit_tool_delivery(turn_id=turn, context_delivery=delivery, result_id=call.call_id)
                if delivery.get("remote"):
                    self.persist_files()
            return True

        async def acknowledge():
            await runtime.acknowledge_tool_result_async(call.call_id, turn)
            if call.call_id in runtime.shell_owner.files.calls:
                self.persist_files()

        async def abort():
            if delivery:
                runtime.discard_uncommitted_tool_delivery(turn_id=turn, result_ref=call.call_id)
                if delivery.get("remote"):
                    self.persist_files()

        custody = FacetDeliveryHandle(commit=commit, abort=abort, acknowledge=acknowledge)
        return FacetToolOutcome(
            ok, result.llm_text, receipt=receipt, delivery=custody,
            structured=result.output if ok and isinstance(result.output, dict) else None,
        )


PAL_TOOL_FACET_API = 2


def register_native_tools(register, runtime_root, set_approval_policy):
    root = Path(runtime_root)
    if "PAL_BUNSHIN_ROLE_ASSIGNMENT_TOKEN" in os.environ or os.path.lexists(root / "role_pack.json"):
        raise ValueError("The resident Shell provider cannot be mounted in a role")
    shell = ResidentShell(root)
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
        return FacetToolSession(close=shell.close, search_records=search)
    except BaseException:
        shell.close()
        raise
