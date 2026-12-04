from __future__ import annotations

import asyncio
from pal.control.runtime_contracts import BackgroundObservation
from pal.core.scheduling import ResidentTurnKind
from pal.foundation import EventEnvelope
from pal.llm.ir import LLMMessageIR, MessageRole, TextPartIR
from pal.execution.tool_facade import ToolRejectedError

from .adapter import TERMINAL
from .recovery import exception_reason
from .observations import EVENT, WAIT_EVENT, event_metadata, observation_is_current


class ShellCompletionSource:
    source_id = "execution.shell.events"
    may_emit_user_input = False

    def __init__(self, core, runtime, module_owner):
        self.core = core
        self.module_owner = module_owner
        self.runtime = runtime
        self.owner = runtime.shell_owner
        self.pending = self.owner.observations.pending
        self.failures = self.owner.observations.failures
        self.in_flight = set()
        self.tasks = set()
        self._cancel_requests = {}
        self.closed = False

    def invalidate(self, sid, result):
        pending = self.pending.get(sid)
        if pending and (not result.get("watching", True) or
                        (pending.result.get("watch_generation", 0) < result.get("watch_generation", 0)) or
                        (result.get("status") in TERMINAL | {"terminating"} and pending.result["status"] not in TERMINAL)):
            self.pending.pop(sid, None)
            self.failures.pop(sid, None)

    def _identity(self, completion):
        return event_metadata(completion)["event_id"]

    def _idle(self):
        return self.core.control_runtime.can_start_background_turn(kind=ResidentTurnKind.BACKGROUND)

    def prepare(self, context):
        shell = self.owner._shell
        if shell is None or self.owner.closed or self.closed:
            return False
        self.owner.observations.collect()
        return self._idle() and any(self._eligible(sid) for sid in self.pending)

    def _eligible(self, sid):
        session = self.owner.sessions.get(sid, {})
        # Embedded/tool-only callers have no captured delivery authority. Their
        # results stay available to read; they cannot trigger an unsolicited model turn.
        return (self.owner.observations.eligible(sid, ready=True)
                and sid not in self.in_flight and sid not in self.failures
                and session.get("committed") and session.get("watching", True) and session.get("binding") is not None)

    def drain(self, context):
        if not self.prepare(context):
            return []
        sid = next(sid for sid in self.pending if self._eligible(sid))
        if self.owner.observations.claim(sid, "resident") is None:
            return []
        self.in_flight.add(sid)
        kind = event_metadata(self.pending[sid])["source"]
        return [EventEnvelope(event_kind=kind, source_kind="execution", payload=sid)]

    def can_handle(self, event_kind):
        return event_kind in {EVENT, WAIT_EVENT}

    async def handle(self, event, context):
        sid = event.payload
        claim = self.owner.observations.claims.get(sid)
        if sid not in self.in_flight:
            return []
        session = self.owner.sessions.get(sid)
        if (self.closed or not self._idle() or not claim or not session
                or claim[1] is not self.pending.get(sid)
                or not observation_is_current(claim[1].result, session)):
            if claim:
                self.owner.observations.release_claim(sid, claim[1])
            self.in_flight.discard(sid)
            return []

        completion = claim[1]
        identity = self._identity(completion)
        # The opening is a notification, not a second copy of shell output.
        # The ordinary execution prompt projection owns the ready observation,
        # output snapshot, coverage transaction and acknowledgement. Release
        # the source claim before transfer so the admitted turn can acquire it;
        # in_flight still prevents a second background offer.
        opening_id = identity + ":dispatch"
        opening_message = LLMMessageIR(role=MessageRole.USER,
            semantic_kind="runtime_context_artifact", message_id=opening_id,
            parts=(TextPartIR(
                f"Shell session {sid} has a ready {'completion' if completion.result['status'] in TERMINAL else 'wait expiry'} observation. "
                "This is a runtime update, not a new request. "
                "Read the execution observations attached to this turn; do not repeat the command."),),
            metadata={**event_metadata(completion), "observation_id": identity})
        opening = EventEnvelope(event_kind=event.event_kind, source_kind="execution",
            payload=opening_message, event_id=opening_id)
        self.owner.observations.release_claim(sid, completion)
        try:
            run = await self.core.control_runtime.offer_background_observation(
                BackgroundObservation(opening, session["binding"], f"shell:{sid}"),
                owner=self.module_owner)
        except BaseException:
            self.in_flight.discard(sid)
            self.owner.notify()
            raise
        if run is None:
            self.in_flight.discard(sid)
            self.owner.notify()
            return []
        self.tasks.add(run.completion)
        self._cancel_requests[run.completion] = run.request_cancel
        run.completion.add_done_callback(
            lambda finished: self._joined(sid, completion, finished))
        if self.closed:
            run.request_cancel()
        return []

    def _joined(self, sid, completion, finished):
        self.tasks.discard(finished)
        self._cancel_requests.pop(finished, None)
        self.in_flight.discard(sid)
        try:
            if finished.cancelled():
                raise RuntimeError("Resident cancelled a joined-completion receipt instead of reporting interruption")
            outcome = finished.result()
            if self.pending.get(sid) is completion and outcome.status != "completed":
                self.failures[sid] = outcome.diagnostic or f"Observation turn {outcome.status}; output remains available."
                self.core.control_runtime.record_diagnostic(EVENT + ".failed",
                    {"session_id": sid, "error": self.failures[sid]})
            elif self.pending.get(sid) is completion and sid not in self.failures:
                # A receipt does not prove the projection was committed. Do
                # not acknowledge missing output or replay an already admitted
                # model turn. Keep the result available for explicit reading.
                self.failures[sid] = "Observation turn completed without committed shell output."
                self.core.control_runtime.record_diagnostic(EVENT + ".failed",
                    {"session_id": sid, "error": self.failures[sid]})
        except Exception as exc:
            self.failures[sid] = exception_reason(exc)
            self.core.control_runtime.record_diagnostic(EVENT + ".failed",
                {"session_id": sid, "error": self.failures[sid]})
        self.owner.notify()

    def retry(self, sid):
        raise ToolRejectedError("A failed model turn cannot be replayed as shell recovery.")

    async def close(self):
        self.closed = True
        receipts = tuple(self.tasks)
        for receipt in receipts:
            cancel = self._cancel_requests.get(receipt)
            if cancel is not None:
                cancel()
        # Cancellation requests and joined receipts are separate. Never cancel
        # an admitted resident's completion future from the plugin.
        await asyncio.gather(*(asyncio.shield(receipt) for receipt in receipts), return_exceptions=True)
        self.pending.clear()
        self.failures.clear()
        self.in_flight.clear()


def attach_completion_source(core, runtime):
    owner = runtime.shell_owner
    owner.core = core
    owner.events = ShellCompletionSource(core, runtime, core.context.module_registry.get("execution"))
    core.context.event_source_registry.attach("execution", owner.events)
    core.context.event_handler_registry.register(EVENT, owner.events, module_id="execution", owner=core.context.module_registry.get("execution"))
    core.context.event_handler_registry.register(WAIT_EVENT, owner.events, module_id="execution", owner=core.context.module_registry.get("execution"))
