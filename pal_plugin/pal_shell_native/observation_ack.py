"""Asynchronous acknowledgement, failure reporting, and teardown for ObservationOwner."""
from __future__ import annotations

import asyncio
import json

from .adapter import Completion, TERMINAL
from .observation_projection import session_key
from .recovery import LOGGER, retry_read


class ObservationAckMixin:
    """Owns post-delivery acknowledgement, failure reporting, and teardown."""

    @staticmethod
    def ack_key(event):
        raw = event.result
        if raw['status'] in TERMINAL or not event.session_id:
            return ('output', raw.get('target', 0), raw.get('runtime_epoch'), raw.get('output_id'))
        return event.session_id

    def acknowledge(self, event, *, session_stamp=None):
        """Own cleanup after durable delivery, including explicitly abandoned output."""
        if self.closed or self.owner.closed:
            return None
        if self.recovery is not None:
            return self._native_acknowledge(event, session_stamp=session_stamp)
        key = self.ack_key(event)
        previous = self.acking.get(key)
        terminal = event.result['status'] in TERMINAL
        if previous is not None and (terminal or self.ack_events.get(key) == self.identity(event)):
            return previous
        # Once retired, stale delivery callbacks must not acquire another retry budget.
        if terminal and event.session_id not in self.owner.sessions and not any(
            self.ack_key(Completion(p.result['session_id'], p.turn_id, p.result)) == key
            for p in self.owner.pending.values()
        ):
            return None
        wakeup = asyncio.Event()
        async def ack():
            try:
                if previous is not None:
                    await previous
                await retry_read(lambda: self.owner.shell.acknowledge_completion(event),
                                 stage="ack", identity=self.identity(event), wakeup=wakeup)
                if self.ledger is not None and not self.closed:
                    self.ledger.acknowledge(event)
            except asyncio.CancelledError:
                raise
            except Exception:
                # retry_read logged exhaustion. This is not a failed model delivery.
                pass
            finally:
                if terminal and not self.closed:
                    discard = getattr(self.owner.shell, 'forget_output', None)
                    if discard is not None:
                        try:
                            discard(event.result)
                        except Exception:
                            LOGGER.exception('shell local cleanup failed identity=%s', self.identity(event))
                    self.owner.forget_session(event.session_id)
                    for call_id, pending in tuple(self.owner.pending.items()):
                        if self.ack_key(Completion(pending.result['session_id'], pending.turn_id, pending.result)) == key:
                            self.owner.pending.pop(call_id, None)
                if self.acking.get(key) is asyncio.current_task():
                    self.acking.pop(key, None)
                    self.ack_events.pop(key, None)
                    self.ack_wakeups.pop(key, None)
        self.acking[key] = asyncio.create_task(ack())
        self.ack_events[key] = self.identity(event)
        self.ack_wakeups[key] = wakeup
        return self.acking[key]

    def _native_acknowledge(self, event, *, session_stamp=None):
        key = self.ack_key(event)
        terminal = event.result['status'] in TERMINAL
        scope = lambda: self.ledger.session_scope(event.session_id)
        if session_stamp is None:
            session_stamp = scope()
        if terminal and key not in self.acking and not session_stamp and not self.owner.pending.matching(event.result):
            return None

        async def operation():
            await self.owner.shell.acknowledge_completion(event)

        def finished(outcome, error, value):
            try:
                if outcome == 0 and not self.closed:
                    self.ledger.acknowledge(event)
                elif outcome in (1, 2, 4):
                    LOGGER.warning('shell recovery exhausted stage=ack identity=%s error=%s', self.identity(event),
                        type(error).__name__ if error else 'NativeRecoveryUnavailable')
            finally:
                if terminal and not self.closed:
                    discard = getattr(self.owner.shell, 'forget_output', None)
                    if discard is not None:
                        try:
                            discard(event.result)
                        except Exception:
                            LOGGER.exception('shell local cleanup failed identity=%s', self.identity(event))
                    if session_stamp and scope() == session_stamp:
                        self.owner.forget_session(event.session_id)
                    self.owner.pending.matching(event.result, retire=True)
                if self.acking.get(key) is task:
                    self.acking.pop(key, None)

        task = self.recovery.start(json.dumps(key, separators=(',', ':')), self.identity(event), terminal, operation, finished)
        self.acking[key] = task
        return task

    def report_failure(self, event):
        """The error was delivered; output bytes and native ACK remain unconsumed."""
        sid = event.session_id
        if self.ledger is not None:
            self.ledger.finish(event, delivered=False)
        self.failures[sid] = 'Output unavailable'
        session = self.owner.sessions.get(sid)
        if session is not None:
            session['output_failure_reported'] = True
        from .output_contract import PendingOutput
        pending = self.owner.pending.setdefault(self.identity(event),
            PendingOutput(event.result, event.origin_turn))
        pending.delivered = True
        pending.failure = 'Output unavailable'
        self.release_claim(sid, event)
        if event.result['status'] in TERMINAL:
            self.retire(event)

    def retry_acknowledgements(self):
        # Reconnection only shortens an existing delay; it never creates new work.
        if self.recovery is not None:
            self.recovery.wake()
        for wakeup in self.ack_wakeups.values():
            wakeup.set()

    def forget(self, sid):
        old = self.latest.pop(sid, None)
        if self.ledger is not None:
            self.ledger.forget(sid)
        elif old:
            self.covered.pop(session_key(old.raw), None)
        event = self.pending.pop(sid, None)
        if event:
            self.prepared.pop(self.identity(event), None)
        self.claims.pop(sid, None)
        self.failures.pop(sid, None)
        if self.recovery is not None:
            self.recovery.cancel_scope(f'observation:{sid}')
            return
        for store in (self.refreshing, self.preparing):
            task = store.get(sid)
            if task is not None and task is not asyncio.current_task():
                task.cancel()

    def close_idle(self):
        self.closed = True
        if self.recovery is not None:
            self.recovery.close_idle()
        for waiter in tuple(self.waiters):
            waiter.cancel()
        self.waiters.clear()
        self._retire_state()

    async def close(self):
        self.closed = True
        stores = (self.refreshing, self.preparing, self.acking) if self.recovery is None else (self.refreshing, self.preparing)
        tasks = [task for store in stores for task in store.values()
                 if task is not asyncio.current_task()]
        for task in tasks:
            task.cancel()
        for waiter in tuple(self.waiters):
            waiter.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        if self.recovery is not None:
            await self.recovery.close()
        self.waiters.clear()
        self._retire_state()

    def _retire_state(self):
        self.pending.clear()
        if getattr(self.owner, 'runtime', None):
            for value in self.prepared.values():
                if isinstance(value, dict):
                    self.owner.runtime.result_snapshots.finish_references(value.get('_output_snapshots', ()))
        self.prepared.clear()
        self.latest.clear()
        self.claims.clear()
        if self.ledger is not None:
            self.ledger.close()
        else:
            self.covered.clear()
        self.failures.clear()
        self.ack_events.clear()
        self.ack_wakeups.clear()
        self.acking.clear()
        self.preparing.clear()
        self.refreshing.clear()
