from __future__ import annotations

from contextlib import suppress, asynccontextmanager
import asyncio
from dataclasses import replace

from pal.execution.contracts import CapabilityResult
from pal.execution.runtime import ExecutionRuntime
from pal.execution.output_rules import OutputRulesPort, PYTHON_OUTPUT_RULES
from pal.execution.tool_facade import (
    CompleteResult, EffectOutcome, EffectReceipt, ToolRejectedError,
    ToolAffordance, ToolExecutionError,
)

from .adapter import ShellRuntime, ShellRejected, TERMINAL, READ_EFFECTS
from .output_contract import (
    PendingOutput, SHELL_SNAPSHOT_COVERAGE, ShellCompleteResult, ShellOutput, output_result, with_target_label,
)
from .tools import session_affordances
from .capabilities import SESSION_CAPABILITIES
from pal_shell_contracts import RemoteFailure
from .recovery import retry_read, exception_reason, LOGGER


REMOTE_PENDING_BYTES = 64 * 1024 * 1024



def native_action(record):
    return record.binding.descriptor.metadata.get("native_shell_action", "")


class NativeShellOwner:
    """Session and delivery owner, shared by immutable registry projections."""

    def __init__(self, *, resident=True):
        from .lifecycle_owner import LifecycleOwner
        self.resident = bool(resident)
        self.lifecycle = LifecycleOwner()
        self._shell = None
        self.local_engine = None
        self.core = None
        self.events = None
        self.pending = {}
        self.sessions = {}
        self.input_leases = {}
        self.closed = False
        self.defer_delivery = False
        self.require_output_delivery = False
        self.on_ready = None
        self.active_calls = 0
        self.remote_port = None
        from .files import RemoteFiles
        self.files = RemoteFiles(self)
        self.retiring_transient_turns = set()
        self.transient_retirement_tasks = {}
        self._transient_retirement_again = set()
        from .approval import ShellApprovals
        self.approvals = ShellApprovals(self)
        self._create_observations(resident=resident)

    def _create_observations(self, *, resident):
        from .observation_owner import ObservationOwner
        self.observations = ObservationOwner(self, resident=resident)
        self.sessions = {}
        self.pending = {}
        if self.observations.ledger is not None:
            from .session_contexts import SessionContexts
            from .pending_outputs import PendingOutputs
            self.sessions = SessionContexts(self.observations.ledger)
            self.pending = PendingOutputs(self.observations.ledger)

    @property
    def completion_blocked(self):
        return self.completion_blocked_for(None)

    def completion_blocked_for(self, target):
        sessions_blocked = (self.observations.ledger.session_work(target) & 2 if self.observations.ledger is not None else
                    any(not s.get('terminal_delivered') and not s.get('output_failure_reported') and
                        s.get('watching', True)
                        for s in self.sessions.values() if target is None or s.get('target', 0) == target))
        pending_blocked = (self.pending.work(target) & 2 if self.observations.ledger is not None else
            any(not p.delivered for p in self.pending.values() if target is None or p.result.get('target', 0) == target))
        return bool(sessions_blocked or pending_blocked
                    or (target in (None, 0) and self._shell is not None and self._shell._foreground))

    @property
    def has_work(self):
        observed_work = (self.observations.ledger.session_work() & 1 if self.observations.ledger is not None else
            any(s.get("watching", True) or s.get("latest_status") not in TERMINAL for s in self.sessions.values()))
        workflow_work = self.observations.recovery is not None and self.observations.recovery.has_work
        return bool(observed_work or workflow_work or self.pending or self.files.has_work or (self._shell is not None
                    and (self._shell._foreground or self._shell.execution_work))
                    or (self.local_engine is not None and (self.local_engine.inflight or self.local_engine.awaiting_admission)))

    @asynccontextmanager
    async def tool_scope(self):
        """Track in-flight calls for detach without serializing execution."""
        self.active_calls += 1
        try:
            yield
        finally:
            self.active_calls -= 1

    @property
    def shell(self):
        if self.closed:
            raise ShellRejected("shell runtime is closed")
        if self._shell is None:
            from .router import ShellRouter
            self._shell = ShellRouter(owner=self, on_ready=self.notify, engine=self.local_engine)
        return self._shell

    def attach_remote(self, port):
        return self.lifecycle.call(lambda: self._attach_remote(port))

    def _attach_remote(self, port):
        if self.remote_port is not None:
            raise RuntimeError("Remote backend already attached")
        self.remote_port = port
        self.files.reconnect()
        self.observations.retry_acknowledgements()
        if self._shell is not None:
            self._shell.loop.call_soon_threadsafe(self._shell.resume)
            for turn_id in tuple(self.retiring_transient_turns):
                self._shell.loop.call_soon_threadsafe(self.queue_transient_retirement, turn_id)

    def queue_transient_retirement(self, turn_id):
        """Own late cleanup without retaining a side-question/model runtime."""
        if self.closed or turn_id not in self.retiring_transient_turns:
            return None
        previous = self.transient_retirement_tasks.get(turn_id)
        if previous is not None:
            self._transient_retirement_again.add(turn_id)
            return previous
        task = asyncio.create_task(self._retire_transient_work(turn_id))
        self.transient_retirement_tasks[turn_id] = task

        def finished(completed):
            self.transient_retirement_tasks.pop(turn_id, None)
            again = turn_id in self._transient_retirement_again
            self._transient_retirement_again.discard(turn_id)
            if completed.cancelled():
                return
            error = completed.exception()
            if error is None:
                self.retiring_transient_turns.discard(turn_id)
            elif not self.closed:
                LOGGER.warning('Temporary shell cleanup failed turn=%s error=%s', turn_id, error)
                if self.core is not None and self.core.active_turn_context(turn_id) is None:
                    self.core.control_runtime.record_diagnostic('execution.transient_cleanup_failed',
                        {'turn_id': turn_id, 'error': str(error)})
                if again:
                    self.queue_transient_retirement(turn_id)
            if not self.closed:
                self.notify()

        task.add_done_callback(finished)
        return task

    async def finish_transient_turn(self, turn_id):
        """Retire native work at the host's temporary-turn boundary."""
        if self.closed:
            return
        self.retiring_transient_turns.add(turn_id)
        task = self.queue_transient_retirement(turn_id)
        if task is not None:
            await asyncio.shield(task)

    def detach_remote(self, port):
        return self.lifecycle.call(lambda: self._detach_remote(port))

    def _detach_remote(self, port):
        if self.remote_port is port:
            self.remote_port = None
            if self._shell is not None:
                self._shell.resume()

    def notify(self):
        self.observations.collect()
        if self.on_ready is not None:
            self.on_ready()
        if self.core is not None:
            self.core.notify_ready()

    async def stage(self, call, result, *, recovery_of="", raw=None, borrowed=False):
        if not borrowed:
            self.observations.record(result)
        tool_call = call.meta["tool_call"]
        pending = PendingOutput(result, str(call.meta.get("turn_id") or ""), recovery_of=recovery_of,
                                borrowed=borrowed)
        self.pending[tool_call.call_id] = pending
        pending = self.pending[tool_call.call_id]
        result = pending.result
        try:
            if result.get("target") and raw is None:
                if self.observations.ledger is not None:
                    admitted = self.pending.reserve(tool_call.call_id, REMOTE_PENDING_BYTES)
                else:
                    retained = sum(item.result.get("stdout_total", 0) + item.result.get("stderr_total", 0)
                                   for item in self.pending.values() if item.result.get("target") and item.raw is not None)
                    incoming = result.get("stdout_total", 0) + result.get("stderr_total", 0)
                    admitted = retained + incoming <= REMOTE_PENDING_BYTES
                if not admitted:
                    raise RemoteFailure("output_capacity", "Local output retention capacity is exhausted", effect="applied")
            from .snapshot_delivery import materialize_delivery
            recover = self.observations.recovery.run if self.observations.recovery is not None else retry_read
            runtime = call.meta.get('execution_runtime', getattr(self, 'runtime', None))
            def discard(value):
                if runtime is not None and isinstance(value, dict):
                    runtime.result_snapshots.finish_references(value.get('_output_snapshots', ()))
            recovery_options = {'discard': discard} if self.observations.recovery is not None else {}
            pending.raw = raw if raw is not None else output_result(await recover(
                lambda: materialize_delivery(self, result, runtime=runtime,
                    turn_id=pending.turn_id, call_id=tool_call.call_id, budget=call.meta.get('budget')),
                stage="output", identity=tool_call.call_id, **recovery_options))
        except Exception as exc:
            pending.failure = ("Command output could not be saved: " + exception_reason(exc) +
                ". Original output is retained. After resolving storage availability, retry exporting this retained output; do not rerun the command.")
            pending.raw = output_result({**result, "output_error": pending.failure})
        return pending.raw

    async def commit(self, call_id):
        if self.observations.ledger is not None:
            self._commit_native(call_id)
            return
        pending = self.pending.get(call_id)
        if pending is None:
            return
        if pending.borrowed:
            if not pending.prepared and not pending.failure:
                return
            pending.delivered = True
            if not pending.failure:
                # Retire this reader's recovery chain, leaving the original
                # owner's delivery evidence and acknowledgement unchanged.
                turn_id = pending.turn_id
                while pending is not None and pending.borrowed and pending.turn_id == turn_id:
                    self.pending.pop(call_id, None)
                    call_id = pending.recovery_of
                    pending = self.pending.get(call_id)
            return
        sid = pending.result["session_id"]
        session = self.sessions.get(sid)
        if session is not None:
            session["committed"] = True
        if not pending.prepared and not pending.failure:
            self.notify()
            return
        pending.delivered = True
        if not pending.covers_output:
            self.observations.note_tool_state(call_id, pending.result, turn_id=pending.turn_id)
            self.pending.pop(call_id, None)
            return
        if pending.failure:
            if session is not None:
                session["output_failure_reported"] = True
                self.observations.failures[sid] = pending.failure
            self.observations.note_tool_state(call_id, pending.result, turn_id=pending.turn_id)
            for old_id, old in tuple(self.pending.items()):
                if old_id != call_id and old.delivered and old.failure and old.result.get("output_id") == pending.result.get("output_id"):
                    self.pending.pop(old_id, None)
            return
        if session is not None:
            session.pop("output_failure_reported", None)
            self.observations.failures.pop(sid, None)
            session["output_offsets"] = {stream: (pending.result.get(stream + "_total", 0) if self.observations.ledger is not None else
                max(session.get("output_offsets", {}).get(stream, 0), pending.result.get(stream + "_total", 0))) for stream in ("stdout", "stderr")}
            self.observations.note_tool_delivery(call_id, pending.result, turn_id=pending.turn_id)
        if pending.result["status"] in TERMINAL:
            from .adapter import Completion
            self.observations.acknowledge(Completion(sid, pending.turn_id, pending.result))
        else:
            # For a live partial snapshot, retire just its recovery ancestry.
            while (retired := self.pending.pop(call_id, None)) is not None:
                call_id = retired.recovery_of
        self.notify()

    def _commit_native(self, call_id):
        receipt = self.pending.commit(call_id)
        if receipt is None:
            return
        action, pending, session_stamp = receipt
        attached = bool(action & 64)
        action &= 63
        if action == 1:  # Borrowed readers never mutate their original owner.
            return
        if action == 0:
            self.notify()
            return
        sid = pending.result['session_id']
        if action in (2, 3):
            if action == 3 and attached:
                self.observations.failures[sid] = pending.failure
            if attached:
                self.observations.note_tool_state(call_id, pending.result, turn_id=pending.turn_id)
            return
        if attached:
            self.observations.failures.pop(sid, None)
            self.observations.note_tool_delivery(call_id, pending.result, turn_id=pending.turn_id)
        if action == 5:
            from .adapter import Completion
            self.observations.acknowledge(Completion(sid, pending.turn_id, pending.result), session_stamp=session_stamp)
        self.notify()

    async def interrupt(self, turn_id):
        if self._shell is None:
            return
        await self.shell.interrupt_turn(turn_id)
        # The adapter's return alone does not establish delivery to the model.
        for sid, session in list(self.sessions.items()):
            if sid >= 1 << 48:
                continue  # Independent remote tasks and their delivery tickets survive turn interruption.
            if session["origin_turn"] == turn_id and not session["committed"]:
                with suppress(ShellRejected):
                    await self.shell.terminate(sid)
                    await self.shell._discard_cancelled_session(sid)
                self.forget_session(sid)
        for call_id, pending in list(self.pending.items()):
            if pending.turn_id == turn_id and pending.borrowed:
                self.pending.pop(call_id, None)
                continue
            if pending.result.get("target") or pending.result.get('operation_id'):
                continue
            if pending.turn_id == turn_id and pending.result["session_id"] not in self.sessions:
                with suppress(ShellRejected):
                    await self.shell.release_output(pending.result)
                self.pending.pop(call_id, None)

    def release_input_lease(self, call_id):
        lease = self.input_leases.pop(call_id, None)
        if lease is not None:
            store, token = lease
            store.release(token)

    def release_session_inputs(self, session_id):
        session = self.sessions.get(session_id, {})
        self.release_input_lease(session.get("input_lease_id"))

    def forget_session(self, session_id):
        """Drop host references after native output was explicitly retired."""
        if not session_id:
            return  # Zero identifies many independent one-shot results.
        self.release_session_inputs(session_id)
        self.observations.forget(session_id)
        self.sessions.pop(session_id, None)
        for call_id, pending in list(self.pending.items()):
            if pending.result["session_id"] == session_id:
                self.pending.pop(call_id, None)

    def check_idle(self):
        if self.transient_retirement_tasks:
            raise ShellRejected("execution_busy: temporary shell cleanup is still active")
        workflow_work = self.observations.recovery.has_work if self.observations.recovery is not None else any(self.observations.acking.values()) or any(
            not task.done() for store in (self.observations.refreshing, self.observations.preparing)
            for task in store.values()
        )
        if workflow_work:
            raise ShellRejected("execution_busy: background observation or acknowledgement is still active")
        if self.has_work or self.active_calls:
            raise ShellRejected("execution_busy: finish or reconcile native work before detaching")
        if self.events and any(not task.done() for task in self.events.tasks):
            raise ShellRejected("execution_busy: observation delivery is still running")
        if self._shell and (self._shell.remote_foreground or self._shell._pending):
            raise ShellRejected("execution_busy: shell requests are still active")

    def close_idle(self):
        self.check_idle()
        self.files.detach_histories()
        self.files.close_idle()
        if not self.files.handed_off:
            self.files.retire_scope()
        if self._shell:
            self._shell.close_idle()
            self._shell = None
        elif self.local_engine is not None:
            self.local_engine.close()
        self.local_engine = None
        self.closed = True
        self.observations.close_idle()
        self.pending.clear()
        self.sessions.clear()
        for call_id in tuple(self.input_leases):
            self.release_input_lease(call_id)
        if self.events:
            self.events.pending.clear()
            self.events.failures.clear()
            self.events.in_flight.clear()

    async def close(self):
        await self.files.close()
        self.closed = True
        tasks = tuple(self.transient_retirement_tasks.values())
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        await self.observations.close()
        if self.events is not None:
            await self.events.close()
        if self._shell is not None:
            await self._shell.close()
        elif self.local_engine is not None:
            self.local_engine._disconnect()
            await asyncio.to_thread(self.local_engine.close)
        self.local_engine = None
        self._shell = None
        self.pending.clear()
        self.sessions.clear()
        for call_id in tuple(self.input_leases):
            self.release_input_lease(call_id)
        self.retiring_transient_turns.clear()
        self._transient_retirement_again.clear()

    async def _retire_transient_work(self, turn_id):
        if self.closed or self._shell is None:
            return
        from .adapter import Completion

        # A delivered terminal result already has an asynchronous output
        # acknowledgement. Drain only this turn's acknowledgements first.
        acknowledgements = set()
        for pending in tuple(self.pending.values()):
            if pending.turn_id == turn_id and not pending.borrowed:
                key = self.observations.ack_key(Completion(
                    pending.result['session_id'], turn_id, pending.result))
                task = self.observations.acking.get(key)
                if task is not None:
                    acknowledgements.add(task)
        await asyncio.gather(*acknowledgements, return_exceptions=True)

        errors = await self.shell.reconcile_transient(turn_id)
        async with self.tool_scope():
            for sid, session in tuple(self.sessions.items()):
                if session.get('origin_turn') != turn_id or not session.get('transient'):
                    continue
                if not sid:
                    self.sessions.pop(sid, None)
                    continue
                try:
                    result = await self.shell.session_snapshot(sid, action='terminate')
                    while result['status'] not in TERMINAL:
                        result = await self.shell.session_snapshot(sid, action='read', wait_ms=5000)
                    await retry_read(lambda: self.shell.release_output(result), stage='transient_release', identity=str(sid))
                except ShellRejected as exc:
                    if 'invalid_session' not in str(exc):
                        errors.append(exc)
                        continue
                except Exception as exc:
                    # Keep uncertain remote ownership for backend reconciliation;
                    # it never acquires resident completion-delivery authority.
                    errors.append(exc)
                    continue
                self.forget_session(sid)
            for call_id, pending in tuple(self.pending.items()):
                if pending.turn_id != turn_id:
                    continue
                if pending.borrowed:
                    self.pending.pop(call_id, None)
                    continue
                if pending.result['session_id'] in self.sessions:
                    continue
                try:
                    await retry_read(lambda: self.shell.release_output(pending.result), stage='transient_release', identity=call_id)
                except Exception as exc:
                    errors.append(exc)
                    continue
                self.pending.pop(call_id, None)
                self.release_input_lease(call_id)
        if errors:
            raise RuntimeError('Could not retire temporary shell work: ' + '; '.join(str(exc) for exc in errors))

    async def reset(self):
        if self._shell is not None and self._shell.remote_work:
            raise ShellRejected("remote_busy: reconcile and release remote operations before reset")
        resident = self.resident
        await self.close()
        self._create_observations(resident=resident)
        if self.events is not None:
            self.events.pending = self.observations.pending
            self.events.failures = self.observations.failures
            self.events.closed = False
        self.closed = False


class NativeExecutionRuntime(ExecutionRuntime):
    def __init__(self, *, owner=None, resident=True, **kwargs):
        super().__init__(**kwargs)
        self.shell_owner = owner or NativeShellOwner(resident=resident)
        if owner is None:
            self.shell_owner.runtime = self
        self._owns_shell = owner is None
        from uuid import uuid4
        self._file_namespace = uuid4().hex

    def fork_transient(self):
        child = super().fork_transient()
        from uuid import uuid4
        child._file_namespace = uuid4().hex
        return child

    def build_introspection_provider(self):
        from .capabilities import build_provider
        return build_provider(self)

    def build_runtime_state_port(self):
        from .state import NativeExecutionStatePort
        return NativeExecutionStatePort(self)

    def project_execution_view(self, view):
        return self.project_view(view, self.shell_owner)

    def role_capabilities(self, allowed):
        from pal.bunshin.scoped_execution import SHELL_EVIDENCE_CAPABILITIES
        if (SHELL_EVIDENCE_CAPABILITIES | {"op_exec_shell"}).intersection(allowed):
            return list(dict.fromkeys([*allowed, *sorted(SESSION_CAPABILITIES), "op_exec_status", "op_tool_call", "op_tool_read"]))
        return allowed

    def project_role_descriptor(self, descriptor):
        from dataclasses import replace
        from .guidance import SESSION_GUIDANCE
        canonical = descriptor.canonical_path
        metadata = dict(descriptor.metadata)
        guidance = descriptor.guidance
        if metadata.get('native_shell_action'):
            metadata['preserve_role_contract'] = True
        if canonical in SESSION_CAPABILITIES | {"op_exec_session", "op_exec_status"}:
            metadata['preserve_role_invocation_mode'] = True
        if canonical == "op_exec_shell":
            guidance = guidance.model_copy(update={
                "use_when": guidance.use_when + " wait_ms controls response waiting, not process lifetime; timeout_ms is an optional hard deadline."
                    " A nonzero session_id identifies retained execution. The next model request immediately reads prepared observations."
                    " A text-only response while work remains yields until an eligible event. Use tty=true for interactive input.",
                "failure_next_steps": guidance.failure_next_steps + " Do not replay a live session or poll repeatedly."
                    " Use write_shell_session for PTY input, terminate_shell_session to cancel, or read_shell_session for needed fresh output."
                    " Success requires status=exited and returncode=0. Complete required execution before submission.",
            })
        if canonical == "op_exec_session":
            guidance = SESSION_GUIDANCE
        if canonical == "op_exec_status":
            guidance = guidance.model_copy(update={"failure_next_steps": "Report unavailable role execution through the role result; do not inspect or repair the resident runtime."})
        return replace(descriptor, guidance=guidance, metadata=metadata)

    def create_role_session_driver(self):
        from .role_sessions import BunshinShellSessions
        return BunshinShellSessions(self)

    def prepare_model_context(self, memory, continuation, *, context_view=None):
        super().prepare_model_context(memory, continuation, context_view=context_view)
        self.shell_owner.files.project(self, continuation.turn_id)
        self.shell_owner.observations.project(self, memory, continuation, context_view=context_view)

    async def execute_remote_file_async(self, action, call):
        return await self.shell_owner.files.execute(self, action, call)

    def bind_result_history(self, memory_service):
        super().bind_result_history(memory_service)
        if memory_service is not None:
            self.shell_owner.files.bind_history(memory_service.history)

    def unbind_result_history(self, memory_service):
        if memory_service is not None:
            self.shell_owner.files.unbind_history(memory_service.history)
        super().unbind_result_history(memory_service)

    def commit_tool_delivery(self, *, turn_id, context_delivery, result_id=''):
        if context_delivery and context_delivery.get('remote'):
            self.shell_owner.files.commit(context_delivery, result_id)
            return self.logical_context_for_turn(turn_id)
        return super().commit_tool_delivery(turn_id=turn_id, context_delivery=context_delivery, result_id=result_id)

    def discard_uncommitted_tool_delivery(self, *, turn_id, result_ref):
        self.shell_owner.files.discard(result_ref)
        return super().discard_uncommitted_tool_delivery(turn_id=turn_id, result_ref=result_ref)

    def retire_tool_results(self, *, turn_id, result_ids, execution_lifetime_id=''):
        lifetime = execution_lifetime_id or self.logical_context_for_turn(turn_id).execution_lifetime_id
        remote_lifetime = (self.shell_owner.files.lifetime_for(self, turn_id) if turn_id else lifetime)
        self.shell_owner.files.retire(remote_lifetime, result_ids)
        return super().retire_tool_results(turn_id=turn_id, result_ids=result_ids, execution_lifetime_id=lifetime)

    def observe_tool_delivery(self, call, result):
        # Public results deliberately lack the host event identity. The pending
        # captured raw result is confirmed by acknowledge_tool_result_async.
        return None

    def model_response_received(self, continuation):
        self.shell_owner.observations.refresh()

    def stagnation_payload(self, call, result):
        invocation = result.invocation_result
        if (getattr(invocation, 'kind', None) == 'rejected'
            and invocation.error_code in {'shell_write_busy', 'shell_result_capacity', 'invalid_session',
                                          'stdin_closed', 'shell_rejected'}):
            return {'ok': False, 'error_code': invocation.error_code, 'error': invocation.error,
                    'effect': invocation.effect, 'details': invocation.details}
        args = dict(call.args)
        name = call.name
        if name == 'call_tool':
            name, args = args.get('name'), args.get('args', {})
        if name in {'manage_shell_session', 'op_exec_session', 'read_shell_session', 'op_exec_session_read', 'inspect_shell_status', 'op_exec_status'}:
            if args.get('action', 'read') == 'read' and not args.get('wait_ms'):
                payload = result.structured or {}
                pending = self.shell_owner.pending.get(call.call_id)
                if bool(getattr(invocation, "snapshot_refs", ())) and pending is not None:
                    # Use this call's captured result, never a newer live session.
                    payload = pending.result
                if payload.get('session_id'):
                    return {'ok': result.ok, **self.shell_owner.observations.semantic_state(payload),
                            'stdout': payload.get('stdout'), 'stderr': payload.get('stderr'),
                            'output_bytes': {stream: payload.get(stream + '_total') for stream in ('stdout', 'stderr')}}
                if name in {'inspect_shell_status', 'op_exec_status'}:
                    return {'ok': result.ok, 'structured': payload}
        return super().stagnation_payload(call, result)

    async def close_role_work(self):
        await self.shell_owner.close()

    async def complete_evidence(self, call, result, **kwargs):
        from pal.shared.tool_protocol import new_tool_call
        if call.name == "op_exec_shell":
            while result.ok and (result.structured or {}).get("status") in {"running", "terminating"}:
                result = await self.execute_tool_async(new_tool_call(name="call_tool", args={
                    "name": "read_shell_session", "args": {"session_id": result.structured["session_id"], "wait_ms": 300000},
                }, call_id=call.call_id), **kwargs)
        return result

    def execution_diagnostics(self):
        owner = self.shell_owner
        return {"backend": "pal-shell-native", "sessions": len(owner.sessions),
                "active_calls": owner.active_calls, "pending_outputs": len(owner.pending),
                "has_work": owner.has_work}

    @classmethod
    def project_view(cls, view, owner):
        runtime = cls(owner=owner, runtime_root=view.runtime_root, logical_state=view.logical_state,
                      execution_sessions=view.execution_sessions, result_snapshots=view.result_snapshots, sync_executor=view.sync_executor,
                      lifecycle_gate=view.lifecycle_gate)
        runtime._registry_generation = view.registry_generation
        return runtime

    async def _call_record_async(self, record, binding, call, validated, turn_id, budget, allow_tools):
        arguments = record, binding, call, validated, turn_id, budget, allow_tools
        from pal.execution.tool_facade import LifecycleAccess
        # Package handlers only queue/wait/read jobs. The package worker owns
        # activation; counting its waiter would make self-update reject itself.
        if record.execution.lifecycle_access is not LifecycleAccess.SHARED:
            return await super()._call_record_async(*arguments)
        try:
            async with self.shell_owner.tool_scope():
                return await super()._call_record_async(*arguments)
        except RemoteFailure as exc:
            recovery_error = ""
            # Reconcile only the original ticket. A lost reply never authorizes replay.
            if exc.operation_id and exc.effect != "not_started":
                try:
                    recovered = await retry_read(lambda: self.shell_owner.shell.reconcile(exc.operation_id),
                                                 stage="query", identity=exc.operation_id)
                    if "session_id" in recovered:
                        sid = recovered["session_id"]
                        if sid and sid not in self.shell_owner.sessions:
                            ticket = self.shell_owner.shell.tickets[sid]
                            self.shell_owner.sessions[sid] = dict(self.shell_owner.shell.operation_context[ticket.operation_id])
                        from types import SimpleNamespace
                        return await self.shell_owner.stage(SimpleNamespace(meta={"tool_call": call, "turn_id": turn_id,
                            "execution_runtime": self, "budget": budget}), recovered)
                    return output_result(recovered)
                except Exception as recovery_exc:
                    recovery_error = "\nOutcome reconciliation also failed:\n" + exception_reason(recovery_exc)
                    LOGGER.warning("shell operation unresolved identity=%s", exc.operation_id)
            reason = ("Copy the exact name or unquoted integer ID for the intended target."
                      if exc.code in {"invalid_target", "ambiguous_target"}
                      else "Check whether the execution target is available.")
            hints = []
            if "list_targets" in self.registry_generation.indirect_aliases:
                hints.append(ToolAffordance(tool="call_tool", arguments={"name": "list_targets", "args": {}}, reason=reason))
            receipt = EffectReceipt(outcome=EffectOutcome(exc.effect), receipt={"operation_id": exc.operation_id})
            message = exception_reason(exc) + recovery_error
            if exc.effect == "unknown":
                message += "\nThe requested shell operation may have taken effect; its outcome could not be confirmed. Do not repeat it automatically."
            raise ToolExecutionError(message, error_code=exc.code, effect_receipt=receipt,
                                     affordances=hints) from exc
        except ShellRejected as exc:
            prefix = str(exc).partition(":")[0]
            code = {"write_busy": "shell_write_busy", "invalid_session": "invalid_session",
                    "result_capacity": "shell_result_capacity", "stdin_closed": "stdin_closed"}.get(prefix, "shell_rejected")
            hints = []
            details = {}
            sid = call.args.get('session_id')
            if prefix == 'invalid_session':
                details['session_id'] = sid
                details['next_step'] = 'Consult the previously delivered result or output snapshot; do not replay the command.'
            elif prefix in {'write_busy', 'result_capacity'}:
                details['blocking_sessions'] = [
                    {'session_id': key, 'status': item.get('latest_status', 'running'),
                     'watching': item.get('watching', True)}
                    for key, item in self.shell_owner.sessions.items() if item.get('target', 0) == 0]
                if not hints:
                    hints.append(ToolAffordance(tool='call_tool', arguments={'name': 'inspect_shell_status', 'args': {}},
                        reason='Inspect tracked sessions and their last observed states; these are not confirmed causal blockers.'))
            elif sid:
                hints.append(ToolAffordance(tool='call_tool', arguments={'name': 'read_shell_session',
                    'args': {'session_id': sid, 'wait_ms': 0}},
                    reason='Read this session only if its current state is needed to resolve the precondition.'))
            raise ToolRejectedError(str(exc), error_code=code, affordances=hints, details=details,
                                    recovery_hint=details.get("next_step", "")) from exc

    def _call_record_sync(self, record, *args):
        if record.execution.effect_kind.value not in READ_EFFECTS:
            raise ToolRejectedError("Native shell mode requires asynchronous execution for writes/control.",
                                    error_code="native_async_required")
        return super()._call_record_sync(record, *args)

    def _normalize_invocation_result(self, record, call, raw, **kwargs):
        result = super()._normalize_invocation_result(record, call, raw, **kwargs)
        if not native_action(record):
            return result
        if isinstance(raw, ShellOutput) and isinstance(result, CompleteResult):
            facts = {key: value for key, value in raw.structured.items() if key not in {"stdout", "stderr"}}
            result = ShellCompleteResult(**{**vars(result), "llm_text": raw.stream_body}, shell_metadata=facts)
        pending = self.shell_owner.pending.get(call.call_id)
        if pending and isinstance(result, CompleteResult):
            pending.prepared = True
            payload = raw.structured if isinstance(raw, CapabilityResult) else getattr(raw, "output", None)
            if result.output_error:
                pending.failure = result.output_error
            if isinstance(payload, dict) and payload.get("output_error"):
                pending.failure = payload["output_error"]
        return result

    @staticmethod
    def _invocation_metadata_values(result, **kwargs):
        metadata = ExecutionRuntime._invocation_metadata_values(result, **kwargs)
        if isinstance(result, ShellCompleteResult):
            metadata["shell"] = result.shell_metadata
        return metadata

    @classmethod
    def _canonical_result_from_invocation(cls, alias, call_id, result, *, output_rules: OutputRulesPort = PYTHON_OUTPUT_RULES):
        canonical = super()._canonical_result_from_invocation(alias, call_id, result, output_rules=output_rules)
        if isinstance(result, ShellCompleteResult):
            return replace(canonical, text=with_target_label(canonical.llm_text, result.shell_metadata))
        return canonical

    def _budget_invocation_result(self, result, call, *, budget, turn_id, output_rules: OutputRulesPort | None = None):
        if isinstance(result, ShellCompleteResult):
            limit = self._resolve_char_limit(budget) if budget else None
            if limit is None or sum(len(result.output.get(s) or "") for s in ("stdout", "stderr")) <= limit:
                return result
        if (isinstance(result, CompleteResult) and len(result.snapshot_refs) == 1
                and result.snapshot_refs[0].coverage == SHELL_SNAPSHOT_COVERAGE
                and result.snapshot_refs[0].origin_call_id == call.call_id):
            # The owner already bounded the preview and saved the full receipt.
            # Even a tiny budget must retain the status and the one snapshot link.
            return result
        return super()._budget_invocation_result(result, call, budget=budget, turn_id=turn_id, output_rules=output_rules)

    def _finalize_invocation_result(self, generation, call, result, **kwargs):
        result = super()._finalize_invocation_result(generation, call, result, **kwargs)
        record = generation.record_for_alias(call.name)
        if record is None or not native_action(record) or not isinstance(result, CompleteResult):
            return result
        payload = dict(result.output) if isinstance(result.output, dict) else {}
        pending = self.shell_owner.pending.get(call.call_id)
        failure = result.output_error or payload.get("output_error") or (pending.failure if pending else "")
        if not failure and native_action(record) != "run":
            return result
        if pending and failure:
            pending.failure = failure
        hints = session_affordances(
            {**payload, "output_error": failure}, output_ref=call.call_id if pending else "",
            created=native_action(record) == "run",
        )
        # The shared finalizer may discover a save failure after normalization.
        # Actions are outside its body budget, but still require captured-view
        # validation and dedup. This also covers event/observation delivery.
        return self._resolve_result_guidance(generation, result.model_copy(update={
            "affordances": result.affordances + hints,
        }))

    async def _invoke_tool_record_async(self, generation, call, **kwargs):
        result = await super()._invoke_tool_record_async(generation, call, **kwargs)
        if call.call_id in self.shell_owner.files.calls and not kwargs.get('turn_id'):
            delivery = getattr(result, 'context_delivery', None)
            if delivery and delivery.get('remote'):
                self.shell_owner.files.commit(delivery, call.call_id)
            await self.shell_owner.files.acknowledge(call.call_id)
        record = generation.record_for_alias(call.name)
        if record is None or not native_action(record):
            return result  # call_tool's resolved inner invocation owns the handoff.
        pending = self.shell_owner.pending.get(call.call_id)
        if pending is None:
            return result
        if not isinstance(result, (CompleteResult,)):
            # Retry only normalization of retained output, never the tool handler.
            recovery_errors = []
            if pending.raw is not None:
                for _ in range(2):
                    try:
                        recovered = self._normalize_invocation_result(record, call, pending.raw, budget=kwargs.get("budget"), turn_id=kwargs.get("turn_id"))
                    except Exception as exc:
                        recovery_errors.append(exception_reason(exc))
                        continue
                    if isinstance(recovered, (CompleteResult,)):
                        # Retried normalization goes through the same shared
                        # finalizer so appends stay budgeted exactly once.
                        recovered = self._finalize_invocation_result(generation, call, recovered,
                            budget=kwargs.get("budget"), turn_id=kwargs.get("turn_id"))
                        result = recovered
                        break
            if not isinstance(result, (CompleteResult,)):
                pending.failure = "The command result could not be delivered. Do not rerun the command to retrieve output."
                from .tools import session_affordances
                payload = pending.raw.structured if isinstance(pending.raw, CapabilityResult) else getattr(pending.raw, "output", {})
                payload = dict(payload or {})
                hints = session_affordances({**payload, "output_error": pending.failure}, output_ref=call.call_id)
                body = result.llm_text + "\n" + pending.failure
                if recovery_errors:
                    body += "\nOutput recovery also failed:\n" + "\n".join(dict.fromkeys(recovery_errors))
                if payload.get("session_id"):
                    body += f"\nRetained session_id: {payload['session_id']}."
                else:
                    body += f"\nRetained output_ref: {call.call_id}."
                result = result.model_copy(update={"llm_text": body, "effect": EffectOutcome.APPLIED,
                                                   "affordances": [*result.affordances, *hints]})
                result = self._finalize_invocation_result(generation, call, result,
                    budget=kwargs.get("budget"), turn_id=kwargs.get("turn_id"))
        if isinstance(result, (CompleteResult,)) and result.output_error and not pending.failure:
            # The shared finalizer budgets after normalization, so a capture
            # failure surfaces on the finalized result; propagate it to the
            # retained output entry before delivery bookkeeping.
            pending.failure = result.output_error
        core = self.shell_owner.core
        if not self.shell_owner.defer_delivery and (core is None or core.active_turn_context(pending.turn_id) is None):
            # Embedded callers own delivery at the returned result boundary.
            await self.shell_owner.commit(call.call_id)
        return result

    async def acknowledge_tool_result_async(self, call_id, turn_id):
        await self.shell_owner.files.acknowledge(call_id)
        pending = self.shell_owner.pending.get(call_id)
        if pending is not None and pending.turn_id == turn_id:
            await self.shell_owner.commit(call_id)

    async def interrupt_turn(self, turn_id):
        await self.shell_owner.interrupt(turn_id)
        await super().interrupt_turn(turn_id)

    async def finish_transient_turn(self, turn_id):
        self._file_scope_closed = True
        self.shell_owner.files.retire_scope(self.shell_owner.files.lifetime_for(self, turn_id))
        owner = self.shell_owner
        if owner.closed:
            await super().finish_transient_turn(turn_id)
            return
        owner.retiring_transient_turns.add(turn_id)
        try:
            await super().finish_transient_turn(turn_id)
        finally:
            await owner.finish_transient_turn(turn_id)

    async def shutdown_async(self):
        if self._owns_shell:
            await self.shell_owner.close()
            super().shutdown()

    async def prepare_shutdown_async(self):
        # Native process handles cannot be checkpointed across a process exit.
        # Quiesce/reap them before the ordinary L1/execution snapshot is saved.
        await self.shell_owner.close()

    def shutdown(self):
        if self._owns_shell and self.shell_owner._shell is not None:
            raise RuntimeError("await shutdown_async() before closing a native execution runtime")
        if self._owns_shell:
            if self.shell_owner.local_engine is not None:
                self.shell_owner.close_idle()
            super().shutdown()
