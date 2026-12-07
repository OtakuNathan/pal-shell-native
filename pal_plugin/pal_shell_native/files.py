"""Pal context references and delivery intent backed by native HostFileRetention."""
from __future__ import annotations

import asyncio
import base64
from collections.abc import Mapping
from copy import deepcopy
from dataclasses import replace
import hashlib
import json
from uuid import uuid4

from pal.execution.contracts import CapabilityResult
from pal.execution.session_state import FileDeliveryManifest
from pal.execution.tool_facade import (EffectOutcome, EffectReceipt, RetryDirective,
                                      ToolExecutionError, ToolRejectedError)
from pal_shell_contracts import RemoteFailure

CHUNK = 128 * 1024
MAX_BLOB = 32 * 1024 * 1024


def _decode_live(live_pairs):
    return {rid: {'operation_id': oid, 'manifest': json.loads(man)} for rid, (oid, man) in live_pairs.items()}


def _encode_live(live_dict):
    return {rid: (item['operation_id'], json.dumps(item['manifest'], ensure_ascii=False, separators=(',', ':')))
            for rid, item in live_dict.items()}


def _project_scope(view):
    result = {
        'target': view['target'],
        'target_name': view['target_name'],
        'worker_id': view['worker_id'],
        'binding': view['binding'],
        'epoch': view['epoch'],
        'lifetime': view['lifetime'],
        'scope': view['scope'],
        'revision': view['revision'],
        'acked': view['acked'],
        'live': _decode_live(view['live']),
        'pending': list(view['pending']),
        'unresolved': deepcopy(view['unresolved']),
        'closed': view['closed'],
    }
    if view['visible'] is not None:
        result['visible'] = list(view['visible'])
    if view['garbage']:
        result['garbage'] = list(view['garbage'])
    if view['receipt_releases']:
        result['receipt_releases'] = list(view['receipt_releases'])
    return result


class _ScopeView(Mapping):
    """Live read view over one native HostFileRetention scope."""
    __slots__ = ('_native', '_key')

    def __init__(self, native, key):
        self._native = native
        self._key = key

    def _data(self):
        view = self._native.scope_view(self._key)
        if view is None:
            raise KeyError(self._key)
        return _project_scope(view)

    def __getitem__(self, key):
        return self._data()[key]

    def __iter__(self):
        return iter(self._data())

    def __len__(self):
        return len(self._data())


class RemoteFiles:
    def __init__(self, owner):
        self.owner = owner
        self._native_owner = None
        self._scheduler = None
        self._closing = False
        self.tasks = set()
        self.histories = {}
        self.history_refs = {}
        self.handed_off = False

    def _get_scheduler(self):
        if self._scheduler is None:
            from .host_recovery import HostRecovery
            self._scheduler = HostRecovery()
        return self._scheduler

    def _serialize(self, scope_id, operation, *, identity=None, propagate=True, scope='file-scope'):
        return self._get_scheduler().start(
            f'file-scope:{scope_id}', identity or uuid4().hex, False,
            operation, lambda *_: None, propagate=propagate, maximum=1, scope=scope,
        )

    def _native(self):
        if self._native_owner is None:
            from .host_owners import load_host
            module = load_host()
            if getattr(module, 'HOST_FILE_RETENTION_VERSION', 0) != 1:
                raise ImportError('matching native host file retention required')
            self._native_owner = module.HostFileRetention(True)
        return self._native_owner

    @property
    def scopes(self):
        if self._native_owner is None:
            return {}
        raw_scopes, _ = self._native_owner.snapshot_all()
        return {key: _ScopeView(self._native_owner, key) for key in raw_scopes}

    @property
    def calls(self):
        if self._native_owner is None:
            return {}
        _, raw_calls = self._native_owner.snapshot_all()
        return raw_calls

    @property
    def has_work(self):
        return bool(self._native_owner is not None and self._native_owner.has_work())

    def reconnect(self):
        if self._native_owner is None:
            return
        for key in self._native_owner.dirty_keys():
            self._schedule_sync(key)

    def detach_histories(self):
        for history, listener in self.histories.values():
            history.remove_change_listener(listener)
        self.histories.clear()
        self.history_refs.clear()

    def unbind_history(self, history):
        previous = self.history_refs.pop(id(history), {})
        pair = self.histories.pop(id(history), None)
        if pair:
            history.remove_change_listener(pair[1])
        if self._native_owner is None:
            return
        dirty = set()
        for rid in previous:
            if not any(rid in refs for refs in self.history_refs.values()):
                dirty.update(self._native_owner.retire_result_globally(rid, ''))
        for key in dirty:
            self._schedule_sync(key)

    @staticmethod
    def lifetime_for(runtime, turn):
        lifetime = runtime.logical_context_for_turn(turn).execution_lifetime_id
        if getattr(runtime, 'transient', False):
            lifetime = f'transient:{runtime._file_namespace}:{lifetime}'
        return lifetime

    def bind_history(self, history):
        if id(history) in self.histories:
            return
        def references(turns):
            refs = {}
            for turn in turns:
                for message in turn.messages:
                    for result in message.parts:
                        remote = (getattr(result, 'context_delivery', None) or {}).get('remote') or {}
                        if remote.get('scope'):
                            refs[result.call_id] = remote['scope']
                for rid in dict(turn.metadata or {}).get('compact_retained_result_refs', ()):
                    refs.setdefault(str(rid), '')
            return refs
        def changed(old, new):
            previous, current = references(old), references(new)
            self.history_refs[id(history)] = current
            if self._native_owner is None:
                return
            dirty = set()
            for result_id in previous.keys() - current.keys():
                if any(result_id in refs for refs in self.history_refs.values()):
                    continue
                dirty.update(self._native_owner.retire_result_globally(result_id, previous[result_id] or ''))
            for key in dirty:
                self._schedule_sync(key)
        history.add_change_listener(changed)
        self.histories[id(history)] = (history, changed)
        self.history_refs[id(history)] = references(history.turns)

    def project(self, runtime, turn):
        if self._native_owner is None:
            return
        lifetime = self.lifetime_for(runtime, turn)
        visible = runtime.execution_sessions.projected_visible_results(turn)
        has_visible = visible is not None
        for key in self._native_owner.set_visible_for_lifetime(lifetime, has_visible, list(visible) if has_visible else []):
            self._schedule_sync(key)

    def _set_visible(self, key, visible):
        has_visible = visible is not None
        if self._native().set_visible_for_scope(key, has_visible, list(visible) if has_visible else []):
            self._schedule_sync(key)

    async def _request(self, view, method, params):
        port = self.owner.remote_port
        if port is None:
            raise RemoteFailure('backend_unavailable', 'Remote plugin is unavailable')
        result = await port.request(view['target'], method, params, view['epoch'], binding=view['binding'])
        if port is not self.owner.remote_port or port.closed:
            raise RemoteFailure('backend_unavailable', 'Remote plugin changed during file operation', effect='unknown')
        return result

    async def _upload(self, state, value):
        key = state._key if isinstance(state, _ScopeView) else state['key']
        data = json.dumps(value, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
        if len(data) > MAX_BLOB:
            raise ToolRejectedError('File transfer exceeds 32 MiB', error_code='file_transfer_limit')
        ref = {'blob': uuid4().hex, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
        try:
            await self._request(state, 'file_upload_begin', ref)
            for offset in range(0, len(data), CHUNK):
                await self._request(state, 'file_upload_chunk', {'blob': ref['blob'], 'offset': offset,
                    'data': base64.b64encode(data[offset:offset + CHUNK]).decode('ascii')})
        except BaseException:
            await self._release(key, state, ref)
            raise
        return ref

    async def _release(self, key, view, ref):
        try:
            await self._request(view, 'file_blob_release', {'blob': ref['blob']})
        except Exception:
            self._native().add_garbage(key, ref['blob'])

    async def _flush_releases(self, key, view):
        garbage, receipts = self._native().pending_releases(key)
        for token in garbage:
            await self._request(view, 'file_blob_release', {'blob': token})
            self._native().remove_garbage(key, token)
        for oid in receipts:
            await self._request(view, 'file_result_release', {'operation_id': oid})
            self._native().remove_receipt_release(key, oid)

    async def _download(self, view, ref):
        if type(ref.get('size')) is not int or not 0 <= ref['size'] <= MAX_BLOB:
            raise RemoteFailure('invalid_file_blob', 'Invalid file result size', effect='unknown')
        data = bytearray()
        while len(data) < ref['size']:
            chunk = await self._request(view, 'file_blob_read', {'blob': ref['blob'], 'offset': len(data)})
            raw = base64.b64decode(chunk['data'], validate=True)
            if not raw or len(raw) > CHUNK or len(data) + len(raw) > ref['size']:
                raise RemoteFailure('invalid_file_blob', 'Invalid file result chunk', effect='unknown')
            data.extend(raw)
        if hashlib.sha256(data).hexdigest() != ref['sha256']:
            raise RemoteFailure('invalid_file_blob', 'File result digest mismatch', effect='unknown')
        return json.loads(data)

    async def _sync(self, key):
        native = self._native()
        view = native.scope_view(key)
        if view is None:
            return
        await self._flush_releases(key, view)
        # Take one immutable native revision before awaiting transport. A concurrent
        # retirement changes the native revision and forces another synchronization.
        while True:
            view = native.scope_view(key)
            if view is None or not view['needs_sync']:
                break
            revision = view['revision']
            value = {
                'scope': view['scope'],
                'revision': revision,
                'live': _decode_live(view['live']),
                'pending': list(view['pending']),
                'closed': view['closed'],
                'visible': list(view['visible']) if view['visible'] is not None else None,
            }
            ref = await self._upload(_ScopeView(native, key), value)
            try:
                result = await self._request(view, 'file_sync', {'payload': ref})
                if result.get('revision') != revision:
                    raise RemoteFailure('file_authority', 'Worker did not confirm file context revision')
                native.confirm_sync(key, revision)
            finally:
                await self._release(key, view, ref)

    async def _query(self, key, view, oid):
        response = await self._request(view, 'query', {'operation_id': oid, 'wait_ms': 1000})
        while response['state'] == 'pending':
            response = await self._request(view, 'query', {'operation_id': oid, 'wait_ms': 1000})
        if response.get('error'):
            error = response['error']
            return {'status': 'error', 'llm_text': error['message'], 'text': error['message'],
                    'structured': {'error_code': error['code'], 'operation_id': oid},
                    'effect_receipt': {'outcome': error.get('effect', 'unknown'), 'receipt': {'operation_id': oid}}}
        payload = await self._download(view, response['result'])
        # The operation journal keeps the outcome; full output is now owned by
        # Pal delivery/snapshot retention, not a second worker text cache.
        try:
            await self._request(view, 'file_result_release', {'operation_id': oid})
        except RemoteFailure:
            self._native().add_receipt_release(key, oid)
        return payload

    async def execute(self, runtime, action, call):
        if getattr(runtime, '_file_scope_closed', False):
            raise ToolRejectedError('Temporary file context has ended', error_code='file_scope_closed')
        port = self.owner.remote_port
        if port is None:
            raise ToolRejectedError('Remote plugin is unavailable', error_code='unsupported_target')
        route = await port.resolve(call.args.get('target', 0))
        metadata = await port.request(route['target'], 'metadata', {}, binding=route['binding'])
        if port is not self.owner.remote_port:
            raise ToolRejectedError('Remote plugin changed', error_code='backend_unavailable')
        if metadata.get('file_protocol_version') != 1:
            raise ToolRejectedError('This worker requires an upgrade for remote file tools.', error_code='file_protocol_unsupported')
        if metadata.get('worker_id') != route['worker_id']:
            raise ToolRejectedError('Worker identity does not match target', error_code='worker_identity_mismatch')
        turn = str(call.meta.get('turn_id') or call.meta.get('direct_context_id') or '')
        if not turn:
            raise ToolRejectedError('File tools require a logical context', error_code='missing_execution_lifetime')
        lifetime = self.lifetime_for(runtime, turn)
        epoch = metadata['runtime_epoch']
        key = json.dumps([route['binding'], epoch, lifetime])
        native = self._native()
        scope_id = native.open_scope(
            key, uuid4().hex, int(route['target']), str(route.get('target_name', '')),
            str(route['worker_id']), str(route['binding']), str(epoch), str(lifetime),
        )
        async def run_execute():
            self._set_visible(key, runtime.execution_sessions.projected_visible_results(turn))
            view = native.scope_view(key)
            # Query the existing journal before admitting another mutation.
            # Return the recovered receipt to the caller; never replay its args.
            unresolved_oid = native.first_unresolved(key)
            if unresolved_oid:
                try:
                    recovered = await self._query(key, view, unresolved_oid)
                except RemoteFailure as exc:
                    raise self._unknown(exc, unresolved_oid) from exc
                native.clear_unresolved(key, unresolved_oid, True)
                raise ToolExecutionError('Recovered the previous file operation. Inspect its receipt and read the current file before another mutation.',
                    error_code='file_operation_reconciled', retry=RetryDirective.DO_NOT_RETRY,
                    effect_receipt=EffectReceipt(outcome=EffectOutcome.NONE),
                    details={'operation_id': unresolved_oid, 'previous_result': recovered})
            oid = uuid4().hex
            call_id = getattr(call.meta.get('tool_call'), 'call_id', '') or oid
            revision = native.begin_call(key, oid, call_id, turn)
            if revision < 0:
                raise ToolRejectedError('Remote file scope is closed', error_code='file_scope_closed')
            try:
                await self._sync(key)
                view = native.scope_view(key)
                value = {'scope': view['scope'], 'revision': view['revision'], 'action': action,
                         'args': {k: v for k, v in call.args.items() if k != 'target'}}
                ref = await self._upload(_ScopeView(native, key), value)
            except BaseException:
                self.discard(call_id)
                raise
            if value['revision'] != native.scope_revision(key):
                # Upload can yield while history retirement or projection
                # changes the context. Do not dispatch with its old authority.
                self.discard(call_id)
                await self._release(key, view, ref)
                raise ToolRejectedError('File context changed before execution; inspect the current context before retrying.',
                                        error_code='file_context_changed')
            native.mark_unresolved(key, oid, action, call_id)
            try:
                try:
                    await self._request(view, 'file_execute', {'operation_id': oid, 'payload': ref})
                except RemoteFailure as exc:
                    if exc.effect != 'not_started':
                        raise
                    # Only the submission's own refusal proves no file effect.
                    # A query refusal cannot settle an already submitted write.
                    native.clear_unresolved(key, oid, False)
                    self.discard(call_id)
                    raise ToolRejectedError(str(exc), error_code=exc.code,
                                            details={'operation_id': oid}) from exc
                payload = await self._query(key, view, oid)
            except RemoteFailure as exc:
                # A failure to query says nothing about the preceding write.
                raise self._unknown(exc, oid) from exc
            finally:
                await self._release(key, view, ref)
            native.clear_unresolved(key, oid, False)
            manifest = FileDeliveryManifest.from_dict(payload.get('context_delivery'))
            if manifest is not None:
                payload['context_delivery'] = replace(manifest,
                    remote={'scope': view['scope'], 'operation_id': oid}).to_dict()
            else:
                self.discard(call_id)
            receipt = payload.get('effect_receipt')
            if receipt:
                payload['effect_receipt'] = EffectReceipt(outcome=EffectOutcome(receipt['outcome']), receipt=receipt.get('receipt', {}))
            payload['structured'] = {**(payload.get('structured') or {}),
                'target': route['target'], 'target_name': route['target_name'], 'operation_id': oid}
            payload['llm_text'] += f"\nTarget: {route['target_name']} ({route['target']})"
            from pal.execution.file_capabilities import _reject_pre_effect_failure, _READ_RECOVERY_HINTS, _EDIT_RECOVERY_HINTS, _WRITE_RECOVERY_HINTS
            result = _reject_pre_effect_failure(CapabilityResult(**payload),
                {'read': _READ_RECOVERY_HINTS, 'edit': _EDIT_RECOVERY_HINTS, 'write': _WRITE_RECOVERY_HINTS}[action])
            return result
        return await self._serialize(scope_id, run_execute)

    @staticmethod
    def _unknown(exc, oid):
        return ToolExecutionError(str(exc), error_code='file_operation_unresolved',
            retry=RetryDirective.RECONCILE_FIRST,
            effect_receipt=EffectReceipt(outcome=EffectOutcome.UNKNOWN, receipt={'operation_id': oid}),
            details={'operation_id': oid}, recovery_hint='Do not repeat the write. The next file call queries this operation first.')

    def commit(self, delivery, result_id):
        remote = delivery.get('remote') or {}
        scope_id = str(remote.get('scope') or '')
        oid = str(remote.get('operation_id') or '')
        manifest = dict(delivery)
        manifest.pop('remote', None)
        manifest_json = json.dumps(manifest, ensure_ascii=False, separators=(',', ':'))
        code = self._native().commit(scope_id, oid, str(result_id), manifest_json)
        if code == 1:
            raise RuntimeError('Remote file delivery has no active scope')
        if code == 2:
            raise RuntimeError('Remote file result identity is immutable')
        if code == 3:
            raise RuntimeError('Remote file result was retired before delivery')

    async def acknowledge(self, call_id):
        if self._native_owner is None:
            return
        info = self._native_owner.call_info(call_id)
        if info is None:
            return
        key, oid, _ = info
        view = self._native_owner.scope_view(key)
        if view is None:
            return
        # A result may have lost all source proof during output budgeting.
        # Reaching L1 with no manifest must retire its staged read too.
        if oid in view['pending']:
            self.discard(call_id)
        # Delivery is already in L1. Failure leaves a pending revision that
        # the next dependent operation must synchronize successfully.
        try:
            await self._serialize(view['scope'], lambda: self._sync(key))
        except (RemoteFailure, OSError):
            return

    def _schedule_sync(self, key):
        if self._native_owner is None or self._closing:
            return
        view = self._native_owner.scope_view(key)
        if view is None:
            return
        scope_id = view['scope']
        async def flush():
            try:
                await self._sync(key)
            except Exception:
                pass  # Keep the revision dirty; writes cannot bypass _sync.
        try:
            asyncio.get_running_loop()
        except RuntimeError:
            return
        task = self._serialize(scope_id, flush, identity=f'sync:{view["revision"]}', propagate=False, scope='file-sync')
        self.tasks.add(task)
        task.add_done_callback(self.tasks.discard)

    def discard(self, call_id):
        if self._native_owner is None:
            return
        key = self._native_owner.discard_call(call_id)
        if key:
            self._schedule_sync(key)

    def retire(self, lifetime, result_ids):
        if self._native_owner is None:
            return
        for key in self._native_owner.retire_results_for_lifetime(lifetime, [str(r) for r in result_ids]):
            self._schedule_sync(key)

    def retire_scope(self, lifetime=None):
        if self._native_owner is None:
            return
        has_lifetime = lifetime is not None
        for key in self._native_owner.retire_scopes(has_lifetime, str(lifetime) if has_lifetime else ''):
            self._schedule_sync(key)

    def snapshot(self):
        if self._native_owner is None:
            return {'scopes': {}, 'calls': {}}
        raw_scopes, raw_calls = self._native_owner.snapshot_all()
        return deepcopy({'scopes': {k: _project_scope(v) for k, v in raw_scopes.items()}, 'calls': raw_calls})

    def restore(self, value):
        self.validate_snapshot(value)
        scopes = value.get('scopes', {})
        calls = value.get('calls', {})
        if not scopes and not calls and self._native_owner is None:
            return
        encoded_scopes = {}
        for key, state in scopes.items():
            encoded_scopes[key] = {
                **state,
                'live': _encode_live(state.get('live', {})),
                'pending': list(state.get('pending', ())),
                'unresolved': dict(state.get('unresolved', {})),
                'visible': list(state['visible']) if state.get('visible') is not None else None,
                'garbage': list(state.get('garbage', ())),
                'receipt_releases': list(state.get('receipt_releases', ())),
            }
        self._native().restore_all((encoded_scopes, dict(calls)))

    @staticmethod
    def validate_snapshot(value):
        if not isinstance(value, dict) or not isinstance(value.get('scopes', {}), dict) or not isinstance(value.get('calls', {}), dict):
            raise ValueError('Invalid remote file checkpoint')
        scopes = value.get('scopes', {})
        for key, state in scopes.items():
            if (not isinstance(key, str) or not isinstance(state, dict)
                    or type(state.get('target')) is not int or state['target'] <= 0
                    or type(state.get('revision')) is not int or state['revision'] < 0
                    or not all(isinstance(state.get(k), str) and state[k]
                               for k in ('scope', 'epoch', 'binding', 'worker_id', 'lifetime'))
                    or not isinstance(state.get('live'), dict)
                    or not isinstance(state.get('pending'), list)
                    or not isinstance(state.get('unresolved'), dict)
                    or (state.get('visible') is not None and (not isinstance(state['visible'], list)
                        or not all(isinstance(rid, str) and rid for rid in state['visible'])))
                    or type(state.get('closed')) is not bool):
                raise ValueError('Invalid remote file scope checkpoint')
            for rid, item in state['live'].items():
                if not isinstance(rid, str) or not isinstance(item, dict) or not item.get('operation_id') or FileDeliveryManifest.from_dict(item.get('manifest')) is None:
                    raise ValueError('Invalid remote file delivery checkpoint')
        for item in value.get('calls', {}).values():
            if not isinstance(item, dict) or item.get('key') not in scopes:
                raise ValueError('Remote file call has no owning scope')

    def reconcile_restored_history(self):
        if self._native_owner is None:
            return
        present = list(set().union(*(set(refs) for refs in self.history_refs.values())))
        for key in self._native_owner.reconcile_history(present):
            self._schedule_sync(key)

    def close_idle(self):
        self._closing = True
        if self._scheduler is not None:
            scheduler = self._scheduler
            self._scheduler = None
            if not scheduler.has_work:
                scheduler.close_idle()
            else:
                scheduler.stop()
                try:
                    task = asyncio.get_running_loop().create_task(scheduler.close())
                except RuntimeError:
                    return
                self.tasks.add(task)
                task.add_done_callback(self.tasks.discard)

    async def close(self):
        self.retire_scope()
        self.detach_histories()
        if self.tasks:
            await asyncio.gather(*tuple(self.tasks), return_exceptions=True)
        self._closing = True
        if self._scheduler is not None:
            await self._scheduler.close()
            self._scheduler = None
