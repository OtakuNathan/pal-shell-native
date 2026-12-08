"""Owner-serialized observation, claims and independently committed coverage.

Synchronous transitions never await I/O. All callbacks are delivered on the native
owner's asyncio loop. Prepared data is copied into L1 before native acknowledgement;
acknowledgement cannot retract delivery or consume a newer event.
"""
from __future__ import annotations

import asyncio
from copy import deepcopy
from datetime import datetime, timezone

from .adapter import TERMINAL
from .observation_ack import ObservationAckMixin
from .observation_metadata import select_metadata
from .observation_projection import NAMESPACE, Snapshot, project_observations, session_key
from .observations import event_metadata, observation_is_current
from .recovery import LOGGER, exception_reason, retry_read


class ObservationOwner(ObservationAckMixin):
    def __init__(self, owner, *, resident):
        self.owner = owner
        self.semantic_state, self.snapshot_is_older = select_metadata(resident=resident)
        from .observation_ledger import NativeObservationLedger
        binding = None
        if not resident:
            from .native_local import load_local
            binding = load_local()
        self.ledger = NativeObservationLedger(check_state=self.semantic_state, check_order=self.snapshot_is_older, binding=binding)
        self.latest = {}
        self.pending = {}
        self.claims = {}  # Host claimant / payload associations; native claim tokens own admission.
        self.prepared = {}
        self.preparing = {}
        self.refreshing = {}
        self.failures = {}
        self.acking = {}
        self.ack_events = {}
        self.ack_wakeups = {}
        from .host_recovery import HostRecovery
        self.recovery = HostRecovery(binding=binding)
        self.covered = self.ledger.covered if self.ledger is not None else {}
        self.waiters = set()
        self._role_waiters = {}
        self.closed = False

    def record(self, raw):
        sid = raw.get('session_id')
        if not sid or sid not in self.owner.sessions:
            return
        previous = self.latest.get(sid)
        if self.ledger is not None:
            candidate = self.ledger.capture(raw)
            if candidate is None:
                return
            _, stamp, revision = candidate
            published = False
            try:
                value = Snapshot(deepcopy(raw), revision, None, datetime.now(timezone.utc).isoformat(), self.semantic_state)
                self.latest[sid] = value
                self.ledger.publish_capture(stamp)
                published = True
            finally:
                if not published:
                    self.ledger.discard_capture(stamp)
                    if previous is None:
                        self.latest.pop(sid, None)
                    else:
                        self.latest[sid] = previous
        else:
            if previous and self.snapshot_is_older(raw, previous.raw):
                return
            state = self.semantic_state(raw)
            changed = previous is None or previous.state != state
            self.latest[sid] = Snapshot(deepcopy(raw), (previous.revision if previous else 0) + int(changed),
                                        state, datetime.now(timezone.utc).isoformat())
        self.owner.sessions[sid]['latest_status'] = raw['status']
        if raw.get('observation_error'):
            self.owner.sessions[sid]['observation_error'] = raw['observation_error']
        else:
            self.owner.sessions[sid].pop('observation_error', None)
        if raw['status'] in TERMINAL:
            self.owner.release_session_inputs(sid)
        # Intentionally no wakeup: observing a new revision isn't an event.

    def eligible(self, sid, *, ready=False, claimed=False):
        event = self.pending.get(sid)
        session = self.owner.sessions.get(sid)
        if event is None or session is None:
            return False
        if self.ledger is not None:
            return self.ledger.eligible(event, ready=ready, claimed=claimed)
        if session.get('transient') or not session.get('committed') or not observation_is_current(event.result, session) or sid in self.failures:
            return False
        if self.covered.get(session_key(event.result), -1) >= event.result.get('event_sequence', 0):
            return False
        if not claimed and sid in self.claims:
            return False
        return not ready or self.identity(event) in self.prepared

    @staticmethod
    def identity(event):
        return event_metadata(event)['event_id']

    def collect(self):
        shell = self.owner._shell
        if self.closed or shell is None:
            return
        events = [*shell._completions.values(), *getattr(shell, 'remote_completions', {}).values()]
        for event in events:
            sid = event.session_id
            if self.pending.get(sid) is not event:
                self.record(event.result)
            session = self.owner.sessions.get(sid)
            if not session or not observation_is_current(event.result, session):
                continue
            old = self.pending.get(sid)
            if old is None or event.result.get('event_sequence', 0) > old.result.get('event_sequence', 0):
                if self.ledger is not None and not self.ledger.offer(event, self.latest[sid].revision):
                    continue
                if (self.ledger is not None and old is not None
                        and self.claims.get(sid, (None, None))[1] is not old):
                    self.ledger.retire(self.identity(old))
                try:
                    self.pending[sid] = event
                except BaseException:
                    if self.ledger is not None:
                        self.ledger.retire(self.identity(event))
                    raise
                self.failures.pop(sid, None)
                session.pop('output_failure_reported', None)
            if self.eligible(sid, claimed=True):
                self._prepare(self.pending[sid])
        for sid in tuple(self.pending):
            if not self.eligible(sid, claimed=True) and sid not in self.failures:
                removed = self.pending.pop(sid, None)
                if self.ledger is not None and removed is not None:
                    self.ledger.retire(self.identity(removed))
        retained = {self.identity(e) for e in self.pending.values()}
        retained.update(self.identity(e) for _, e in self.claims.values())
        for identity in tuple(self.prepared):
            if identity not in retained:
                dropped = self.prepared.pop(identity, None)
                if self.ledger is not None:
                    self.ledger.retire(identity)
                if isinstance(dropped, dict) and getattr(self.owner, 'runtime', None):
                    self.owner.runtime.result_snapshots.finish_references(dropped.get('_output_snapshots', ()))
        self._signal()

    def _prepare(self, event):
        if self.ledger is not None:
            return self._native_prepare(event)
        identity = self.identity(event)
        if identity in self.prepared or event.session_id in self.preparing:
            return
        async def load():
            try:
                from .snapshot_delivery import materialize_delivery
                session = self.owner.sessions.get(event.session_id, {})
                runtime = getattr(self.owner, 'runtime', None)
                if runtime is None:
                    value = await retry_read(lambda: self.owner.shell.materialize(event.result), stage="event_output", identity=identity)
                else:
                    value = await retry_read(lambda: materialize_delivery(self.owner, event.result,
                        runtime=runtime, turn_id=session.get('origin_turn') or identity, call_id=identity,
                        budget=session.get('budget'), offsets=session.get('output_offsets', {})), stage="event_output", identity=identity)
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                value = exc
            finally:
                self.preparing.pop(event.session_id, None)
            accepted = False
            try:
                if not self.closed and self.pending.get(event.session_id) is event:
                    # Publish the owning DTO before the native no-allocation
                    # ready commit. No await or callback can split this turn.
                    self.prepared[identity] = value
                    accepted = self.ledger is None or self.ledger.prepared(event)
            finally:
                if not accepted:
                    self.prepared.pop(identity, None)
                    if self.ledger is not None and not self.closed:
                        self.ledger.retire(identity)
                    if isinstance(value, dict) and getattr(self.owner, 'runtime', None):
                        self.owner.runtime.result_snapshots.finish_references(value.get('_output_snapshots', ()))
            self.collect()  # A newer event may have superseded the in-flight load.
            if self.owner.core is not None:
                self.owner.core.notify_ready()
        self.preparing[event.session_id] = asyncio.create_task(load())

    def _native_prepare(self, event):
        identity, sid = self.identity(event), event.session_id
        ticket, task, node_id = None, None, None
        async def operation():
            if not self.ledger.work_start(ticket):
                raise ValueError('native observation preparation was withdrawn')
            from .snapshot_delivery import materialize_delivery
            session = self.owner.sessions.get(sid, {})
            runtime = getattr(self.owner, 'runtime', None)
            if runtime is None:
                return await self.owner.shell.materialize(event.result)
            return await materialize_delivery(self.owner, event.result, runtime=runtime,
                turn_id=session.get('origin_turn') or identity, call_id=identity,
                budget=session.get('budget'), offsets=session.get('output_offsets', {}))

        def finished(outcome, error, value):
            if self.preparing.get(sid) is task:
                self.preparing.pop(sid, None)
            admitted = self.ledger.work_finish(ticket)
            accepted, published = False, False
            payload = value if outcome == 0 else error or RuntimeError('Output preparation was unavailable; original output is retained.')
            try:
                if admitted and outcome != 3 and not self.closed:
                    self.prepared[identity] = payload
                    published = True
                    accepted = self.ledger.prepared(event, expected=node_id)
            finally:
                if not accepted:
                    if published:
                        self.prepared.pop(identity, None)
                    if admitted and outcome != 3 and not self.closed:
                        self.ledger.retire(identity, expected=node_id)
                    if isinstance(value, dict) and getattr(self.owner, 'runtime', None):
                        self.owner.runtime.result_snapshots.finish_references(value.get('_output_snapshots', ()))
            if not self.closed and outcome != 3:
                self.collect()
                if self.owner.core is not None:
                    self.owner.core.notify_ready()
        admission = self.ledger.work_begin(sid, event)
        if admission is None:
            return
        ticket = admission[1]
        node_id = admission[2]
        try:
            task = self.recovery.start('', identity, False, operation, finished, scope=f'observation:{sid}')
            self.preparing[sid] = task
        except BaseException:
            if task is not None:
                task.cancel()
            self.ledger.work_abort(ticket)
            raise

    def refresh(self):
        self.collect()
        if self.ledger is not None:
            if not self.closed:
                for sid in tuple(self.owner.sessions):
                    self._native_refresh(sid)
            return
        for sid, session in tuple(self.owner.sessions.items()):
            if (not session.get('committed') or not session.get('watching', True)
                or session.get('latest_status') in TERMINAL or sid in self.refreshing or self.closed):
                continue
            async def read(sid=sid):
                try:
                    raw = await self.owner.shell.observe(sid)
                    if raw is not None:
                        self.record(raw)
                except asyncio.CancelledError:
                    raise
                except Exception as exc:
                    session = self.owner.sessions.get(sid)
                    if session is not None:
                        session['observation_error'] = (
                            'Current execution state could not be refreshed; status is the last observation, '
                            'not confirmation that the command is still running or has finished. '
                            'Do not repeat the command to recover its state.\n' + exception_reason(exc))
                        old = self.latest.get(sid)
                        if old:
                            self.record({**old.raw, 'observation_error': session['observation_error']})
                            LOGGER.debug('shell observation unavailable session=%s error=%s', sid, type(exc).__name__)
                finally:
                    self.refreshing.pop(sid, None)
                self.collect()
            self.refreshing[sid] = asyncio.create_task(read())

    def _native_refresh(self, sid):
        ticket, task = None, None
        async def operation():
            if not self.ledger.work_start(ticket):
                raise ValueError('native observation refresh was withdrawn')
            return await self.owner.shell.observe(sid)

        def finished(outcome, error, raw):
            if self.refreshing.get(sid) is task:
                self.refreshing.pop(sid, None)
            admitted = self.ledger.work_finish(ticket)
            if not admitted or self.closed or outcome == 3:
                return
            if outcome == 0:
                if raw is not None:
                    self.record(raw)
            else:
                error = error or RuntimeError('The execution state could not be refreshed.')
                session = self.owner.sessions.get(sid)
                if session is not None:
                    session['observation_error'] = (
                        'Current execution state could not be refreshed; status is the last observation, '
                        'not confirmation that the command is still running or has finished. '
                        'Do not repeat the command to recover its state.\n' + exception_reason(error))
                    old = self.latest.get(sid)
                    if old:
                        self.record({**old.raw, 'observation_error': session['observation_error']})
                    LOGGER.debug('shell observation unavailable session=%s error=%s', sid, type(error).__name__)
            self.collect()
        identity = f'refresh:{sid}'
        admission = self.ledger.work_begin(sid)
        if admission is None:
            return
        ticket = admission[1]
        try:
            task = self.recovery.start('', identity, False, operation, finished, maximum=1, scope=f'observation:{sid}')
            self.refreshing[sid] = task
        except BaseException:
            if task is not None:
                task.cancel()
            self.ledger.work_abort(ticket)
            raise

    def claim(self, sid, claimant):
        # No await between eligibility, reservation and waiter registration.
        if not self.eligible(sid, ready=True):
            return None
        event = self.pending[sid]
        if self.ledger is not None and not self.ledger.claim(event):
            return None
        try:
            self.claims[sid] = (claimant, event)
        except BaseException:
            if self.ledger is not None:
                self.ledger.release(event)
            raise
        return event

    def release_claim(self, sid, event):
        if self.claims.get(sid, (None, None))[1] is event:
            if self.ledger is not None:
                self.ledger.release(event)
            self.claims.pop(sid, None)
        self._signal()

    def park_or_ready(self):
        self.collect()
        if self.ledger is not None:
            # Register first, then recheck. Even reentrant Python finalizers
            # between the Portal calls cannot strand an already-ready event.
            waiter = self.recovery.park(False)
            try:
                self.waiters.add(waiter)
                waiter.add_done_callback(self.waiters.discard)
                self.recovery.signal(self.ledger.ready())
            except BaseException:
                waiter.cancel()
                raise
            return waiter
        from pal_shell_native.async_reply import Reply
        reply = Reply()
        waiter = asyncio.create_task(reply.wait())
        if any(self.eligible(sid, ready=True) for sid in self.pending):
            reply.publish(None)
        else:
            self.waiters.add(waiter)
            self._role_waiters[waiter] = reply
            def finished(task):
                self.waiters.discard(task)
                self._role_waiters.pop(task, None)
                reply.retire()
            waiter.add_done_callback(finished)
        return waiter

    def _signal(self):
        if self.ledger is not None:
            self.recovery.signal(self.ledger.ready())
            return
        if any(self.eligible(sid, ready=True) for sid in self.pending):
            for waiter in tuple(self.waiters):
                reply = self._role_waiters.get(waiter)
                if reply is not None:
                    reply.publish(None)
            self.waiters.clear()

    def note_tool_delivery(self, call_id, raw, *, turn_id=""):
        self.note_tool_state(call_id, raw, turn_id=turn_id)
        sid = raw.get('session_id')
        session = self.owner.sessions.get(sid)
        if session is None:
            return
        key = session_key(raw)
        if self.ledger is not None:
            self.ledger.cover(raw)
        else:
            self.covered[key] = max(self.covered.get(key, -1), raw.get('event_sequence', 0))
        if raw['status'] in TERMINAL:
            session['terminal_delivered'] = True
        event = self.pending.get(sid)
        if event and event.result.get('event_sequence', 0) <= self.covered[key]:
            self.retire(event)

    def note_tool_state(self, call_id, raw, *, turn_id=""):
        self.record(raw)
        sid = raw.get('session_id')
        snapshot = self.latest.get(sid)
        session = self.owner.sessions.get(sid)
        if session is not None and snapshot and (self.ledger.matches_snapshot(raw) if self.ledger is not None
                else snapshot.state == self.semantic_state(raw)):
            session['last_observation_call'] = call_id
            session['last_observation_turn'] = turn_id
            session['last_observation_revision'] = snapshot.revision

    def retire(self, event):
        sid, identity = event.session_id, self.identity(event)
        if self.pending.get(sid) is event:
            self.pending.pop(sid, None)
        self.prepared.pop(identity, None)
        self.release_claim(sid, event)
        if self.ledger is not None:
            self.ledger.retire(identity)
        shell = self.owner._shell
        if shell is not None:
            for store in (shell._completions, getattr(shell, 'remote_completions', {})):
                current = store.get(sid)
                if current and self.identity(current) == identity:
                    store.pop(sid, None)

    def commit_event(self, event, *, output_delivered=True):
        key = session_key(event.result)
        if self.ledger is not None:
            self.ledger.finish(event, delivered=output_delivered, event_covered=True)
        else:
            self.covered[key] = max(self.covered.get(key, -1), event.result.get('event_sequence', 0))
        session = self.owner.sessions.get(event.session_id)
        if session and output_delivered:
            session['output_offsets'] = {stream: (event.result.get(stream + '_total', 0) if self.ledger is not None else
                max(session.get('output_offsets', {}).get(stream, 0), event.result.get(stream + '_total', 0))) for stream in ('stdout', 'stderr')}
            if event.result['status'] in TERMINAL:
                session['terminal_delivered'] = True
        self.retire(event)

    def project(self, runtime, memory, continuation, *, context_view=None):
        project_observations(self, runtime, memory, continuation, context_view=context_view)
