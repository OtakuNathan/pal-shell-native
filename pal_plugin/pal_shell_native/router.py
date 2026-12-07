"""Resident target/session ownership; optional plugins supply only a backend port."""
from __future__ import annotations

from pal.shared.diagnostics import exception_diagnostic, diagnostic_text

import asyncio
import json
import os
import tempfile
from uuid import uuid4

from .adapter import ShellRuntime, ShellRejected, Completion, TERMINAL
from pal_shell_contracts import RemoteFailure
from .recovery import LOGGER, retry_read
from .host_owners import Routes


class ShellRouter(ShellRuntime):
    def __init__(self, *, owner, **kwargs):
        super().__init__(**kwargs)
        self.owner = owner
        self.routes = Routes(changed=lambda: self.resume())
        self.tickets = self.routes.tickets
        self.operations = self.routes.operations
        self.remote_completions = {}
        self.cursors = self.routes.cursors
        self._poller = None
        self._poll_closing = False
        self._poll_cleanup = None
        self.cache = tempfile.TemporaryDirectory(prefix='pal-shell-output-')
        self.output_cache = None
        self._poll_calls = {}  # Callback associations; native FF owns their scopes and waits.
        self.remote_foreground = set()
        self.operation_context = self.routes.contexts
        self.observation_support = {}

    async def observe(self, session_id):
        """Best-effort background read; never allocate a control operation."""
        if session_id < 1 << 48:
            return {**await super().session_snapshot(session_id, wait_ms=0), 'target': 0}
        ticket = self.tickets.get(session_id)
        if ticket is None:
            return None
        key = (ticket.target, ticket.epoch)
        if key not in self.observation_support:
            self.observation_support = {k: v for k, v in self.observation_support.items()
                                        if k[0] != ticket.target}
            metadata = await self._rpc(ticket, 'metadata', {})
            self.observation_support[key] = 'observe' in metadata.get('observation_methods', ())
        if not self.observation_support[key]:
            return None  # Old workers continue publishing normal events.
        try:
            result = await self._rpc(ticket, 'observe', {'session_id': ticket.native_id})
        except RemoteFailure as exc:
            if exc.code == 'unknown_method':
                self.observation_support[key] = False
                return None
            raise
        return self._adopt(ticket, result)

    @property
    def remote_work(self):
        return (self.output_cache is not None and self.output_cache.has_remote_work) or self.routes.native.work(list(self.owner.retiring_transient_turns))

    @property
    def execution_work(self):
        return (self.output_cache is not None and self.output_cache.has_work) or self.routes.native.work(list(self.owner.retiring_transient_turns))

    def _port(self):
        if self.owner.remote_port is None:
            raise RemoteFailure('backend_unavailable', 'Remote plugin unavailable; attach it to access retained tickets')
        return self.owner.remote_port

    @property
    def worker_epochs(self):
        return self.routes.worker_epochs

    @property
    def retired_worker_epochs(self):
        return self.routes.retired_worker_epochs

    def _observe_worker_epoch(self, target, epoch, sequence):
        self.routes.native.observe_epoch(target, epoch, sequence)

    async def list_targets(self, refresh=False, *, target=None, wait_ready_ms=0):
        port = self._port()
        sequence = self.routes.native.allocate(False)
        items = await port.list(refresh, target=target, wait_ready_ms=wait_ready_ms)
        if port is not self.owner.remote_port:
            raise RemoteFailure('backend_unavailable', 'Remote plugin changed during target inspection')
        for item in items:
            epoch = (item.get('dynamic') or {}).get('runtime_epoch')
            if item.get('reachable') is True and epoch:
                self._observe_worker_epoch(item['target'], epoch, sequence)
        return items

    async def _rpc(self, ticket, method, params):
        sequence = self.routes.native.allocate(False)
        try:
            port = self._port()
            result = await port.request(ticket.target, method, params, ticket.epoch or None,
                                        **({'binding': ticket.binding} if ticket.binding else {}))
        except RemoteFailure as exc:
            if (ticket.origin_turn in self.owner.retiring_transient_turns and exc.code in {
                'transport_lost', 'transport_timeout', 'transport_closed', 'transport_unavailable',
                'backend_unavailable', 'connection_unavailable',
            }):
                self.routes.native.poll_offline(ticket.target, ticket.epoch)
            if exc.code == 'runtime_changed':
                self.routes.native.reject_epoch(ticket.target, ticket.epoch, sequence)
            # A read's NOT_STARTED describes only that read, never the command
            # whose receipt/output we are fetching. Preserve its recovery ticket.
            if (method == 'query' and exc.effect == 'not_started') or method == 'output':
                raise RemoteFailure(exc.code, str(exc), operation_id=ticket.operation_id,
                                    effect='applied' if method == 'output' else 'unknown') from exc
            raise
        if self._closed or self.owner.closed or port is not self.owner.remote_port:
            raise RemoteFailure('backend_unavailable', 'Remote plugin changed while awaiting response', effect='unknown')
        if method == 'metadata' and result.get('runtime_epoch'):
            self._observe_worker_epoch(ticket.target, result['runtime_epoch'], sequence)
        return result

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

    def _adopt(self, ticket, result, *, polling=False):
        result = dict(result)
        if ticket.target_name:
            result['target_name'] = ticket.target_name
        result = self.routes.adopt(ticket, result)
        result.update(target=ticket.target, session_id=ticket.public_id,
                      operation_id=ticket.operation_id,
                      output_id=f'{ticket.target}:{ticket.epoch}:{ticket.output_id}')
        if not polling:
            self.resume()
        return result

    async def _outcome(self, ticket, response):
        if response['state'] == 'approval_required':
            self.operations.pop(ticket.operation_id, None)
            self.operation_context.pop(ticket.operation_id, None)
            raise RemoteFailure('authorization_required', 'Execution has not started; request a new command approval')
        if response['state'] == 'pending':
            response = await self._rpc(ticket, 'query', {'operation_id': ticket.operation_id, 'wait_ms': 300000})
        if response.get('error'):
            error = response['error']
            if error.get('effect', 'unknown') == 'not_started':
                self.operations.pop(ticket.operation_id, None)
            raise RemoteFailure(error['code'], error['message'], effect=error.get('effect', 'unknown'), operation_id=ticket.operation_id)
        if response['state'] != 'complete' or response.get('result') is None:
            raise RemoteFailure('execution_unknown', 'Execution remains unresolved; query this operation', effect='unknown', operation_id=ticket.operation_id)
        return self._adopt(ticket, response['result'])

    async def run(self, cmd, *, target=0, sudo=False, delivery_context=None, **kwargs):
        name = 'local'
        resolved = None
        if not (type(target) is int and target == 0):
            port = self._port()
            if hasattr(port, 'resolve'):
                resolved = await port.resolve(target)
                target, name = resolved['target'], resolved['target_name']
            elif type(target) is not int:
                raise RemoteFailure('invalid_target', 'Remote port does not support alias resolution')
        result = await self._run_resolved(cmd, target=target, sudo=sudo, delivery_context=delivery_context,
                                          target_route=resolved, **kwargs)
        return {**result, 'target_name': result.get('target_name', name if target == 0 or name != 'local' else str(target))}

    async def _run_resolved(self, cmd, *, target=0, sudo=False, delivery_context=None, target_route=None, **kwargs):
        if type(target) is not int or target < 0:
            raise ShellRejected('invalid_target: target must be a non-negative integer')
        from .inputs import validate_stdin
        try:
            validate_stdin(kwargs.get('stdin'))
        except ValueError as exc:
            raise ShellRejected(f'invalid_stdin: {exc}') from exc
        if kwargs.get('stdin') is not None and kwargs.get('tty'):
            raise ShellRejected('stdin_pty_conflict: stdin requires tty=false')
        if target == 0:
            if sudo:
                return await self.local_privileged(cmd, delivery_context=delivery_context, **kwargs)
            return {**await super().run(cmd, **kwargs), 'target': 0}
        if sudo:
            if kwargs.get('tty'):
                raise RemoteFailure('privilege_pty_unsupported', 'A single-command sudo grant cannot open a privileged PTY')
            return await self.privileged(target, 'sudo', cmd=cmd, delivery_context=delivery_context, target_route=target_route, **kwargs)
        self._port()  # Reject before allocating any request when the plugin is absent.
        await self.sync_target(target)
        ticket = self.routes.ticket(target, '', uuid4().hex, kwargs.get('turn_id', ''))
        if target_route:
            ticket.binding, ticket.target_name = target_route['binding'], target_route['target_name']
        self.operations[ticket.operation_id] = ticket
        self._capture_context(ticket, cmd, kwargs.get('tty', False), delivery_context)
        submitted = False
        task = asyncio.current_task()
        self.remote_foreground.add(task)
        try:
            metadata = await self._rpc(ticket, 'metadata', {})
            ticket.epoch = metadata['runtime_epoch']
            self._require_privilege_gate(metadata)
            self._require_stdin(metadata, kwargs.get('stdin'))
            args = {k: kwargs[k] for k in ('cwd', 'tty', 'timeout_ms') if kwargs.get(k) is not None}
            if kwargs.get('stdin') is not None:
                args['stdin'] = kwargs['stdin']
            args['wait_ms'] = kwargs.get('wait_ms')
            if args['wait_ms'] is None:
                args['wait_ms'] = 1000 if args.get('tty') else 300000
            submitted = True
            self.operation_context[ticket.operation_id]['submitted'] = True
            args['_hold_output'] = self.owner.require_output_delivery or bool((delivery_context or {}).get('transient'))
            response = await self._rpc(ticket, 'submit', {'operation_id': ticket.operation_id, 'cmd': cmd, **args})
            result = await self._outcome(ticket, response)
            return await self.materialize(result) if kwargs.get('load_output', True) else result
        except RemoteFailure as exc:
            exc.operation_id = ticket.operation_id
            if not submitted:
                exc.effect = 'not_started'
            if exc.effect == 'not_started':
                self.operations.pop(ticket.operation_id, None)
                self.operation_context.pop(ticket.operation_id, None)
                exc.operation_id = ''
            raise
        except asyncio.CancelledError:
            if not submitted:
                self.operations.pop(ticket.operation_id, None)
                self.operation_context.pop(ticket.operation_id, None)
            raise
        except Exception as exc:
            if not submitted:
                self.operations.pop(ticket.operation_id, None)
                self.operation_context.pop(ticket.operation_id, None)
                raise RemoteFailure('remote_prepare_failed',
                    'Target preparation failed before command submission; inspect worker compatibility; cause: ' + exception_diagnostic(exc)) from exc
            raise
        finally:
            self.remote_foreground.discard(task)
            self.resume()

    @staticmethod
    def _require_privilege_gate(metadata):
        if (metadata.get('os', {}).get('family') == 'linux'
                and metadata.get('privilege_gate_version') != 1):
            raise RemoteFailure('native_incompatible',
                'Update this Linux worker to the matching build with the privilege gate before submitting commands')

    @staticmethod
    def _require_stdin(metadata, stdin, *, privileged=False):
        if stdin is None:
            return
        supported = metadata.get('stdin_version') == 1
        if privileged:
            supported = supported and metadata.get('privilege', {}).get('stdin_version') == 1
        if not supported:
            raise RemoteFailure('stdin_unsupported',
                'Update this worker and, for sudo, its protected helper to support stdin')

    async def local_privileged(self, cmd, *, delivery_context=None, **kwargs):
        """Reuse the worker's existing privilege admission, never execute direct sudo."""
        if kwargs.get('tty'):
            raise ShellRejected('privilege_pty_unsupported: an approved command cannot open a privileged PTY')
        self._check_stdin(kwargs.get('stdin'))
        if self._closed or self._closing is not None or self.owner.closed:
            raise ShellRejected('shell runtime is closed')
        port = self._port()
        try:
            route = await port.call('resolve_local_privilege', {})
        except asyncio.CancelledError:
            self._release_unsubmitted_input(delivery_context)
            raise
        if port is not self.owner.remote_port:
            raise RemoteFailure('backend_unavailable', 'Local privilege worker generation changed')
        cwd = os.path.abspath(os.path.expanduser(kwargs.get('cwd') or os.getcwd()))
        result = await self.privileged(route['target'], 'sudo', cmd=cmd,
            delivery_context=delivery_context, target_route=route, local_privilege=True,
            **{**kwargs, 'cwd': cwd})
        # The actual worker target owns all session/output/recovery receipts.
        # Never relabel its remote ticket as a direct local engine session.
        return {**result, 'target_name': route['target_name']}

    def _release_unsubmitted_input(self, context):
        lease = (context or {}).get('input_lease_id')
        if lease:
            self.owner.release_input_lease(lease)

    def _capture_context(self, ticket, cmd, tty, context=None):
        core = self.owner.core
        continuation = core.active_turn_context(ticket.origin_turn) if core is not None else None
        self.operation_context[ticket.operation_id] = {
            'origin_turn': ticket.origin_turn, 'binding': getattr(continuation, 'delivery_binding', None),
            'budget': None, 'cmd': cmd, 'tty': tty, 'target': ticket.target, 'committed': False, **(context or {}),
        }

    async def privileged(self, target, action, *, cmd='', delivery_context=None, target_route=None, local_privilege=False, **kwargs):
        port = self._port()
        try:
            await self.sync_target(target)
        except asyncio.CancelledError:
            self._release_unsubmitted_input(delivery_context)
            raise
        ticket = self.routes.ticket(target, '', uuid4().hex, kwargs.get('turn_id', ''), kind=action if action == 'shutdown' else 'execution')
        if target_route:
            ticket.binding, ticket.target_name = target_route['binding'], target_route['target_name']
        self.operations[ticket.operation_id] = ticket
        self._capture_context(ticket, cmd, False, delivery_context)
        self.operation_context[ticket.operation_id].update(privileged=True, signed=False)
        task = asyncio.current_task()
        self.remote_foreground.add(task)
        submitted = False
        try:
            metadata = await self._rpc(ticket, 'metadata', {'refresh': True} if kwargs.get('stdin') is not None else {})
            ticket.epoch = metadata['runtime_epoch']
            if local_privilege:
                identity = await port.call('identity', {})
                if (not identity.get('machine_identity') or
                        metadata.get('machine_identity') != identity['machine_identity'] or
                        not target_route or metadata.get('worker_id') != target_route.get('worker_id') or
                        port is not self.owner.remote_port):
                    raise RemoteFailure('privilege_target_mismatch', 'Configured local privilege worker is not the authenticated same-machine target')
            self._require_privilege_gate(metadata)
            self._require_stdin(metadata, kwargs.get('stdin'), privileged=True)
            args = {'action': action, 'target': target}
            if action == 'sudo':
                args.update(cmd=cmd, cwd=kwargs.get('cwd', ''), wait_ms=kwargs.get('wait_ms') if kwargs.get('wait_ms') is not None else 300000,
                            timeout_ms=kwargs.get('timeout_ms'))
                if kwargs.get('stdin') is not None:
                    args['stdin'] = kwargs['stdin']
            else:
                identity = await port.call('identity', {})
                args['protected_machine_id'] = identity['machine_identity']
            self.operation_context[ticket.operation_id]['submitted'] = True
            prepared = await self._rpc(ticket, 'prepare_privileged', {'operation_id': ticket.operation_id,
                '_hold_output': self.owner.require_output_delivery or bool((delivery_context or {}).get('transient')), **args})
            args = prepared.get('normalized_args', args)
            await self.owner.approvals.request(ticket.origin_turn, target, args, prepared['approval'])
            if port is not self.owner.remote_port:
                raise RemoteFailure('backend_unavailable', 'Approval belongs to the detached plugin generation')
            submitted = True
            self.operation_context[ticket.operation_id]['signed'] = True
            response = await port.call('approve', {'target': target, 'action': action, 'approval': prepared['approval']})
            if action == 'shutdown':
                if response['state'] == 'pending':
                    response = await self._rpc(ticket, 'query', {'operation_id': ticket.operation_id, 'wait_ms': 1000})
                if response.get('error'):
                    error = response['error']
                    raise RemoteFailure(error['code'], error['message'], effect=error.get('effect', 'unknown'))
                if (response.get('result') or {}).get('status') == 'accepted':
                    self.operations.pop(ticket.operation_id, None)
                    self.operation_context.pop(ticket.operation_id, None)
                return {'target': target, 'operation_id': ticket.operation_id, **(response.get('result') or {'status': 'unknown'})}
            result = await self._outcome(ticket, response)
            return await self.materialize(result) if kwargs.get('load_output', True) else result
        except RemoteFailure as exc:
            exc.operation_id = ticket.operation_id
            if not submitted:
                await self.cancel_prepared(ticket)
                exc.effect = 'not_started'
            if exc.effect == 'not_started':
                self.operations.pop(ticket.operation_id, None)
                self.operation_context.pop(ticket.operation_id, None)
                exc.operation_id = ''
            raise
        except asyncio.CancelledError:
            if not submitted:
                await asyncio.shield(self.cancel_prepared(ticket))
                self.operations.pop(ticket.operation_id, None)
                self.operation_context.pop(ticket.operation_id, None)
                self._release_unsubmitted_input(delivery_context)
            raise
        except Exception as exc:
            if not submitted:
                await self.cancel_prepared(ticket)
                self.operations.pop(ticket.operation_id, None)
                self.operation_context.pop(ticket.operation_id, None)
                raise RemoteFailure('privilege_prepare_failed',
                    'Privilege preparation failed before execution; inspect target compatibility and approval setup') from exc
            raise
        finally:
            self.remote_foreground.discard(task)
            self.resume()

    def execution_records(self, target):
        return self.routes.native.execution_records(target, self.owner.require_output_delivery)

    async def sync_target(self, target):
        await self._port().call('restore_execution', {'target': target, 'records': self.execution_records(target)})

    async def cancel_prepared(self, ticket):
        try:
            await self._port().call('cancel_prepared', {'target': ticket.target, 'operation_id': ticket.operation_id})
        except Exception:
            LOGGER.warning('Could not retire unsigned approval target=%s', ticket.target)

    async def reconcile(self, operation_id):
        ticket = self.operations.get(operation_id)
        if ticket is None:
            raise RemoteFailure('invalid_operation', 'No operation owned by this shell scope')
        response = await self._rpc(ticket, 'query', {'operation_id': operation_id, 'wait_ms': 0})
        if response.get('state') == 'pending':
            raise RemoteFailure('execution_unknown', 'Original operation is still unresolved', effect='unknown', operation_id=operation_id)
        if response.get('result', {}) and 'session_id' not in response['result']:
            self.operations.pop(operation_id, None)
            self.operation_context.pop(operation_id, None)
            return {'target': ticket.target, 'operation_id': operation_id, **response['result']}
        return await self._outcome(ticket, response)

    async def reconcile_transient(self, turn_id):
        """Resolve original tickets before retiring output; never resubmit work."""
        errors = []
        for oid, ticket in tuple(self.operations.items()):
            context = dict(self.operation_context.get(oid, {}))
            if ticket.origin_turn != turn_id or not context.get('transient'):
                continue
            try:
                if not context.get('resolved'):
                    result = await retry_read(lambda: self.reconcile(oid), stage='transient_query', identity=oid)
                elif context.get('control'):
                    continue  # The original output release retires resolved controls.
                elif ticket.latest_result is not None:
                    result = self._adopt(ticket, ticket.latest_result)
                else:
                    raise RemoteFailure('execution_unknown', 'Temporary execution has no confirmed result',
                                        effect='unknown', operation_id=oid)
                if result.get('session_id'):
                    session = self.owner.sessions.setdefault(result['session_id'], dict(context))
                    session['latest_status'] = result['status']
                elif result.get('output_id'):
                    await retry_read(lambda: self.release_output(result), stage='transient_release', identity=oid)
                    self.owner.release_input_lease(context.get('input_lease_id'))
            except RemoteFailure as exc:
                if exc.code == 'output_released' and oid not in self.operations:
                    continue
                errors.append(exc)
            except Exception as exc:
                errors.append(exc)
        return errors

    async def session_snapshot(self, session_id, *, action='read', **kwargs):
        if session_id < 1 << 48:
            return {**await super().session_snapshot(session_id, action=action, **kwargs), 'target': 0}
        ticket = self.tickets.get(session_id)
        if ticket is None:
            raise ShellRejected('invalid_session: unknown remote session in this caller scope')
        if action == 'release':
            await self.release_output({'operation_id': ticket.operation_id, 'target': ticket.target, 'session_id': session_id})
            return {'session_id': session_id, 'target': ticket.target, 'status': 'released'}
        operation_id = uuid4().hex
        control = self.routes.ticket(ticket.target, ticket.epoch, operation_id, ticket.origin_turn,
                         ticket.native_id, ticket.output_id, ticket.public_id,
                         binding=ticket.binding, target_name=ticket.target_name)
        self.operations[operation_id] = control
        self.operation_context[operation_id] = {
            **self.operation_context.get(ticket.operation_id, self.owner.sessions.get(session_id, {})),
            'control': True, 'submitted': True, 'resolved': False, 'read_only': action == 'read',
        }
        try:
            response = await self._rpc(control, 'session', {'operation_id': operation_id, 'session_id': ticket.native_id,
                'action': action, **{k: v for k, v in kwargs.items() if v is not None}})
            result = await self._outcome(control, response)
            if action in {'watch', 'unwatch'}:
                previous = self.remote_completions.get(session_id)
                if previous and previous.result.get('watch_generation', 0) < result.get('watch_generation', 0):
                    self.remote_completions.pop(session_id, None)
            return result
        except RemoteFailure as exc:
            exc.operation_id = operation_id
            if exc.effect == 'not_started':
                self.operations.pop(operation_id, None)
                self.operation_context.pop(operation_id, None)
            raise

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
                return await super(ShellRouter, self).release_output(captured)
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

    async def terminate(self, session_id):
        if session_id < 1 << 48:
            return await super().terminate(session_id)
        return await self.session_snapshot(session_id, action='terminate')

    async def _discard_cancelled_session(self, session_id):
        if session_id >= 1 << 48:
            return  # Remote cancellation must be reconciled, never discard its ticket.
        return await super()._discard_cancelled_session(session_id)

    def close_idle(self):
        if self.execution_work or self.remote_foreground:
            raise ShellRejected("execution_busy: remote operations are still active")
        super().close_idle()
        # No retained tickets remain; this task can only be finishing a read-only poll.
        self._poll_closing = True
        if self._poller is not None:
            self._poller.stop()
            self._poll_cleanup = self.loop.create_task(self._poller.close())
            self._poll_cleanup.add_done_callback(self._poll_cleanup_finished)
        if self.output_cache is not None:
            self.output_cache.close_idle()
        self.cache.cleanup()

    @staticmethod
    def _poll_cleanup_finished(task):
        if not task.cancelled() and task.exception() is not None:
            LOGGER.error('shell poll cleanup failed', exc_info=task.exception())

    async def close(self):
        self._poll_closing = True
        if self._poller is not None:
            self._poller.stop()
        remote_tasks = [task for task in self.remote_foreground if task is not asyncio.current_task()]
        for task in remote_tasks:
            task.cancel()
        await asyncio.gather(*remote_tasks, return_exceptions=True)
        if self._poller is not None:
            await self._poller.close()
        if self._poll_cleanup is not None:
            await asyncio.shield(self._poll_cleanup)
        if self.output_cache is not None:
            await self.output_cache.close()
        await super().close()
        self.cache.cleanup()
