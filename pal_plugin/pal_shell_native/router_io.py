"""Output materialization/caching and remote event polling for ShellRouter."""
from __future__ import annotations

import json

from pal_shell_contracts import RemoteFailure

from .adapter import Completion, TERMINAL
from .recovery import LOGGER


class RouterIOMixin:
    """Cooperative mixin providing remote event polling and output I/O."""

    def resume(self):
        groups = (set(self.routes.native.poll_groups(list(self.owner.retiring_transient_turns)))
            if not self._closed and not self._poll_closing and self.owner.remote_port and self.remote_work else set())
        for key in set(self._poll_calls) - groups:
            self._poll_calls.pop(key)
            self.routes.native.poll_offline(*key)
            self._poller.cancel_scope(self._poll_key(key))
        for key in groups - self._poll_calls.keys():
            if self._poller is None:
                from .host_recovery import HostRecovery
                self._poller = HostRecovery()
            self.routes.native.poll_offline(*key)
            from .observation_ledger import NativeObservationError
            try:
                self._start_poll(key)
            except NativeObservationError as error:
                if error.code != 5:
                    raise
                LOGGER.warning('shell event poll admission full target=%s; original execution remains owned', key[0])

    @staticmethod
    def _poll_key(key):
        return json.dumps(key, ensure_ascii=False, separators=(',', ':'))

    def _start_poll(self, key):
        async def operation(ticket, attempt):
            await self._poll_once(*key, permit=(ticket, attempt))

        def finished(outcome, error, value):
            if self._poll_calls.get(key) is task:
                self._poll_calls.pop(key)
            if outcome not in (0, 3):
                LOGGER.warning('shell event poll stopped target=%s error=%s', key[0], type(error).__name__ if error else outcome)
            if outcome == 3 and not self._poll_closing:
                self.loop.call_soon(self.resume)

        task = self._poller.start_poll(self._poll_key(key), operation, finished)
        self._poll_calls[key] = task

    async def materialize(self, event, *, load_output=True):
        return await self._materialize_output(event, load_output=load_output)

    def _output_service(self):
        if self.output_cache is None:
            from .output_cache import OutputCache
            binding = None
            if not self.owner.resident:
                from .native_local import load_local
                binding = load_local()
            self.output_cache = OutputCache(self.cache.name, binding=binding)
        return self.output_cache

    async def consume_output(self, event, consumer, *, load_output=False):
        return await self._materialize_output(event, load_output=load_output, consumer=consumer)

    async def _materialize_output(self, event, *, load_output, consumer=None):
        worker = bool(event.get('operation_id'))
        if self.owner.observations.ledger is None and not worker:
            result = await super().materialize(event, load_output=load_output)
            return await consumer(result) if consumer is not None else result
        if not worker:
            captured = dict(event)
            captured.setdefault('runtime_epoch', self.epoch)
            return await self._output_service().materialize_local(captured, load_output=load_output, consumer=consumer)
        ticket = self.operations[event['operation_id']]
        async def rpc(params):
            return await self._rpc(ticket, 'output', params)
        return await self._output_service().materialize(ticket, event, rpc, load_output=load_output, consumer=consumer)

    async def read_output_range(self, path, offset, length):
        if self.owner.observations.ledger is None:
            return await super().read_output_range(path, offset, length)
        return await self._output_service().read_range(path, offset, length)

    async def release_output(self, result):
        if not result.get('operation_id'):
            if self.output_cache is None:
                return await super().release_output(result)
            captured = dict(result)
            captured.setdefault('runtime_epoch', self.epoch)
            async def release():
                return await super(RouterIOMixin, self).release_output(captured)
            return await self.output_cache.release_local(captured, release)
        ticket = self.operations.get(result['operation_id'])
        if ticket is None:
            return  # Already acknowledged locally; do not repeat the model delivery.
        output_id = ticket.output_id
        async def release():
            await self._rpc(ticket, 'release', {'output_id': output_id})
        if self.output_cache is not None:
            await self.output_cache.release(ticket, release)
        else:
            await release()
        self.forget_output(result, cache=False)

    def forget_output(self, result, *, cache=True):
        if not result.get('operation_id'):
            return super().forget_output(result)
        ticket = self.operations.get(result['operation_id'])
        if ticket is None:
            return
        cleanup = self.output_cache.forget(ticket) if cache and self.output_cache is not None else None
        self.routes.retire_output(ticket)
        if ticket.public_id:
            self._mark_consumed(ticket.public_id)
        self.remote_completions.pop(ticket.public_id, None)
        self.resume()
        return cleanup

    async def _poll_once(self, target, epoch, *, permit):
        if self._closed or self._poll_closing or self.owner.remote_port is None:
            self._poller.cancel_scope(self._poll_key((target, epoch)))
            return
        ticket = next((t for t in self.operations.values() if (t.target, t.epoch) == (target, epoch)), None)
        if ticket is None:
            return
        try:
            response = await self._rpc(ticket, 'events', {'after': self.cursors.get((target, epoch), 0), 'wait_ms': 0})
            if not self._poller.current(*permit):
                return
            for turn_id in self.routes.native.poll_connected(target, epoch):
                self.owner.queue_transient_retirement(turn_id)
            for event in response['events']:
                if not self._poller.current(*permit):
                    break
                result = event['result']
                decision, owner = self.routes.event_owner(target, epoch, result.get('execution_id') or '', result['session_id'])
                if decision == 2:
                    break  # Native ownership may still be getting assigned.
                if decision == 1:
                    # All Pal tickets exist before submission. An event for
                    # an unowned execution must not starve later owned ones.
                    self.cursors[(target, epoch)] = event['cursor']
                    continue
                adopted = self._adopt(owner, result, polling=True)
                if owner.origin_turn in self.owner.retiring_transient_turns:
                    if owner.public_id:
                        observed = self.owner.sessions.setdefault(owner.public_id,
                            dict(self.operation_context.get(owner.operation_id, {})))
                        observed['latest_status'] = adopted['status']
                    self.owner.queue_transient_retirement(owner.origin_turn)
                    self.cursors[(target, epoch)] = event['cursor']
                    continue
                observed = self.owner.sessions.setdefault(owner.public_id,
                    dict(self.operation_context.get(owner.operation_id, {})))
                observed['latest_status'] = adopted['status']
                if (not self.routes.native.consumed(owner.public_id)
                    and (adopted['status'] in TERMINAL or (adopted.get('watching', True)
                    and observed.get('watching', True)
                    and adopted.get('watch_generation', 0) >= observed.get('watch_generation', 0)))):
                    self.remote_completions[owner.public_id] = Completion(owner.public_id, owner.origin_turn, adopted)
                    self.owner.notify()
                self.cursors[(target, epoch)] = event['cursor']
        except RemoteFailure:
            self.routes.native.poll_offline(target, epoch)
        except Exception:
            self.routes.native.poll_offline(target, epoch)
            raise
        finally:
            self.resume()

    def drain_completions(self):
        result = super().drain_completions()
        result.extend(self.remote_completions.values())
        self.remote_completions.clear()
        return result

    def _mark_consumed(self, session_id):
        if session_id < 1 << 48:
            return super()._mark_consumed(session_id)
        self.routes.native.consume(session_id)
        self.remote_completions.pop(session_id, None)

    @staticmethod
    def _poll_cleanup_finished(task):
        if not task.cancelled() and task.exception() is not None:
            LOGGER.error('shell poll cleanup failed', exc_info=task.exception())
