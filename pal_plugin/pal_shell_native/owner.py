"""Resident native shell session, pending output, and lifecycle owner."""
from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager, suppress
import sys

from pal_shell_contracts import RemoteFailure

from .adapter import ShellRejected, TERMINAL
from .output_contract import PendingOutput, output_result
from .recovery import LOGGER, exception_reason, retry_read

REMOTE_PENDING_BYTES = 64 * 1024 * 1024


def _remote_pending_bytes() -> int:
    runtime_module = sys.modules.get('pal_shell_native.runtime')
    if runtime_module is not None:
        return getattr(runtime_module, 'REMOTE_PENDING_BYTES', REMOTE_PENDING_BYTES)
    return REMOTE_PENDING_BYTES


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
                limit = _remote_pending_bytes()
                if self.observations.ledger is not None:
                    admitted = self.pending.reserve(tool_call.call_id, limit)
                else:
                    retained = sum(item.result.get("stdout_total", 0) + item.result.get("stderr_total", 0)
                                   for item in self.pending.values() if item.result.get("target") and item.raw is not None)
                    incoming = result.get("stdout_total", 0) + result.get("stderr_total", 0)
                    admitted = retained + incoming <= limit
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
