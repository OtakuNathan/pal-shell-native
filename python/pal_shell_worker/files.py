"""File protocol v1 over the existing authenticated RPC and operation journal."""
from __future__ import annotations

import asyncio
import base64
import hashlib
import json
import os
from uuid import uuid4

from ._file_core.file_registry import FileRegistry, FileRegistryError, _execution_error
from ._file_core.contracts import ToolExecutionError
from ._file_core.native_file_registry import NativeFileRegistry
from .protocol import RemoteError, integer, text

FILE_PROTOCOL_VERSION = 1
CHUNK = 128 * 1024
MAX_BLOB = 32 * 1024 * 1024


class WorkerFiles:
    def __init__(self, worker):
        import _pal_shell_runtime as native
        self.worker = worker
        self.transfers = native.FileTransfers(worker.config.retained_limit)
        self.logical_owner = None
        if (getattr(native, 'FILE_LOGICAL_VERSION', 0) == 1 and getattr(native, 'FILE_REGISTRY_VERSION', 0) == 2
                and getattr(native, 'FILE_COMMIT_VERSION', 0) == 1 and getattr(native, 'FILE_IO_VERSION', 0) == 1
                and getattr(native, 'FILE_READ_VERSION', 0) == 1 and getattr(native, 'FILE_TEXT_VERSION', 0) == 1
                and getattr(native, 'FILE_CANCEL_VERSION', 0) == 1
                and (os.name == 'nt' or getattr(native, 'FILE_ASYNC_VERSION', 0) == 1)):
            owner = native.FileAuthority(32)
            try:
                if getattr(native, 'FILE_ASYNC_VERSION', 0) == 1:
                    for name in ('file_registry_submit', 'file_registry_take', 'file_registry_feedback'):
                        if not callable(getattr(owner, name, None)):
                            raise RemoteError('native_incompatible', f'Native file ingress capability missing: {name}')
                self.registry = FileRegistry(native_registry=NativeFileRegistry(owner,
                    capacity=worker.config.operation_limit))
            except BaseException:
                owner.close()
                raise
            self.logical_owner = owner
        elif worker.runtime.owner_version() == 0:
            # Only the explicitly compiled legacy oracle uses Python grants.
            self.registry = FileRegistry(capacity=worker.config.operation_limit)
        else:
            raise RemoteError('native_incompatible', 'Worker requires matching native shared file authority')
        self.native_async = self.logical_owner is not None and getattr(native, 'FILE_ASYNC_VERSION', 0) == 1

    async def close(self):
        # Native drain waits for accepted operations, metadata and physical
        # callbacks. The explicit compatibility profiles retain their cold
        # synchronous scope join; cancelling its waiter does not end that scope.
        try:
            if self.native_async:
                await self.registry.aclose()
                return
            try:
                await asyncio.to_thread(self.registry.close)
            except asyncio.CancelledError:
                # Cancellation only detached the compatibility wait. This
                # cold ABI join must still finish before retiring the owner;
                # it cannot depend on the cancelled loop task resuming again.
                self.registry.close()
                raise
        finally:
            if self.logical_owner is not None:
                code = self.logical_owner.close()
                if code:
                    raise RemoteError('file_authority_close_failed', f'Native file authority retirement failed ({code})', effect='unknown')

    @property
    def reserved(self):
        return self.transfers.reserved()

    def _transfer_result(self, result):
        if result == 0:
            return
        code, message = {
            1: ('file_capacity', 'Retained file transfer capacity reached'),
            2: ('file_transfer_conflict', 'Conflicting file transfer ID or repeated chunk'),
            3: ('invalid_file_blob', 'File transfer is unavailable'),
            4: ('invalid_file_blob', 'File chunk exceeds transfer bounds'),
            5: ('invalid_file_blob', 'File upload digest mismatch'),
        }[result]
        raise RemoteError(code, message)

    def _transfer_limit(self):
        self.transfers.set_limit(self.worker.config.retained_limit)

    def _store(self, value, retiring=None):
        data = json.dumps(value, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
        integer(len(data), 'size', 0, MAX_BLOB)
        token = uuid4().hex
        self._transfer_limit()
        digest = hashlib.sha256(data).hexdigest()
        self._transfer_result(self.transfers.store(token, data) if retiring is None
                              else self.transfers.replace(retiring, token, data))
        return {'blob': token, 'size': len(data), 'sha256': digest}

    def _load(self, ref):
        token = ref.get('blob')
        data = self.transfers.read(token, False) if isinstance(token, str) else None
        if data is None or len(data) != ref.get('size') or hashlib.sha256(data).hexdigest() != ref.get('sha256'):
            raise RemoteError('invalid_file_blob', 'File transfer size or digest mismatch')
        return json.loads(data)

    def _finish_result(self, op, result):
        try:
            reference = self._store(result)
        except Exception as exc:
            if not self.native_async:
                raise
            # A full blob budget cannot erase the original native receipt.
            # Use the operation journal's small error channel, without another
            # filesystem attempt or a replacement operation identity.
            effect = (result.get('effect_receipt') or {}).get('outcome')
            facts = None
            if self.native_async:
                try:
                    code, retained = self.logical_owner.file_registry_effect((op.args['scope'], op.operation_id))
                except Exception as receipt_error:
                    facts = {'receipt_query_error': str(receipt_error)[:256]}
                else:
                    if code == 0 and retained is not None:
                        stage, uv, system, applied, synced, cancelled, started, failure, owner_code, digest, total = retained
                        facts = dict(stage=stage, uv_error=uv, system_error=system, applied=applied,
                            directory_synced=synced, cancellation=cancelled, work_started=started,
                            native_failure=failure, owner_code=owner_code, digest=digest, total_lines=total)
                        if applied:
                            effect = 'applied'
                        elif not effect:
                            effect = 'unknown' if started else 'not_started'
            if not effect:
                effect = ('not_started' if op.args['action'] == 'read' else 'applied'
                    if result.get('status') == 'ok' and op.args['action'] in ('write', 'edit') else 'unknown')
            message = 'File result could not be retained. Reconcile this original operation and read the current file before further writes.'
            message += '\nRetention error: ' + str(exc)[:256]
            if facts is not None:
                message += '\nNative receipt: ' + json.dumps(facts, separators=(',', ':'))
            self.worker._finish(op, error=RemoteError('file_result_unavailable', message,
                effect=effect, operation_id=op.operation_id))
        else:
            self.worker._finish(op, reference)

    async def execute(self, op, pending=None):
        try:
            args = op.args
            if pending is not None:
                result = await pending.result()
            else:
                # The explicitly selected compatibility/oracle profile.
                result = await asyncio.to_thread(self.registry.execute, args['scope'], args['revision'],
                    op.operation_id, args['action'], args['args'])
            self._finish_result(op, result)
        except FileRegistryError as exc:
            self.worker._finish(op, error=RemoteError('file_authority', str(exc)))
        except Exception:
            self.worker._finish(op, error=RemoteError('file_outcome_unknown',
                'File result could not be retained; reconcile the original operation before further writes',
                effect='unknown', operation_id=op.operation_id))
        finally:
            op.args.pop('args', None)
        if pending is not None and pending.interrupted is not None:
            raise pending.interrupted

    async def handle(self, method, args):
        if method == 'file_cancel':
            oid = text(args.get('operation_id'), 'operation_id', limit=128)
            scope = text(args.get('scope'), 'scope', limit=512)
            op = self.worker.operations.get(oid)
            if op is None or op.method != 'file_execute':
                raise RemoteError('invalid_file_operation', 'No matching file operation')
            if op.args.get('scope') != scope:
                raise RemoteError('file_authority', 'File cancellation scope mismatch')
            # Acknowledges the FF cancellation request, not physical completion.
            # The original execution task retains and publishes its receipt.
            return {'requested': False if op.state == 'complete' else self.registry.cancel(scope, oid)}
        if method == 'file_result_release':
            oid = text(args.get('operation_id'), 'operation_id', limit=128)
            op = self.worker.operations.get(oid)
            if op is None or op.method != 'file_execute' or op.state != 'complete':
                raise RemoteError('invalid_file_operation', 'No completed file receipt')
            payload = self._load(op.result)
            if not payload.get('result_retired'):
                structured = payload.get('structured') or {}
                receipt = {key: structured[key] for key in ('file_path', 'error_code',
                    'bytes_written', 'created', 'operation', 'applied_edit_indices') if key in structured}
                summary = {'status': payload['status'], 'llm_text': 'Original file text retired; operation receipt retained.',
                    'structured': receipt, 'effect_receipt': payload.get('effect_receipt'), 'result_retired': True}
                op.result = self._store(summary, retiring=op.result['blob'])
            return {}
        if method == 'file_upload_begin':
            token = text(args.get('blob'), 'blob', limit=128)
            size = integer(args.get('size'), 'size', 0, MAX_BLOB)
            sha = text(args.get('sha256'), 'sha256', limit=64)
            self._transfer_limit()
            self._transfer_result(self.transfers.begin(token, size, sha))
            return {'blob': token}
        if method == 'file_upload_chunk':
            token = text(args.get('blob'), 'blob', limit=128)
            if self.transfers.status(token) != 1:
                raise RemoteError('invalid_file_blob', 'Upload does not exist')
            offset = integer(args.get('offset'), 'offset', 0, self.transfers.size(token))
            try:
                chunk = base64.b64decode(args['data'], validate=True)
            except (ValueError, TypeError):
                raise RemoteError('invalid_file_blob', 'Invalid file chunk encoding') from None
            self._transfer_result(self.transfers.append(token, offset, chunk))
            received = self.transfers.received(token)
            if self.transfers.ready(token):
                data = self.transfers.read(token, True)
                self._transfer_result(self.transfers.finish(token, hashlib.sha256(data).hexdigest()))
            return {'offset': received}
        if method == 'file_blob_read':
            token = args.get('blob')
            if not isinstance(token, str) or self.transfers.status(token) != 2:
                raise RemoteError('invalid_file_blob', 'File transfer is unavailable')
            offset = integer(args.get('offset', 0), 'offset', 0, self.transfers.size(token))
            data = self.transfers.chunk(token, offset)
            if data is None:
                raise RemoteError('invalid_file_blob', 'File transfer is unavailable or offset exceeds size')
            return {'data': base64.b64encode(data).decode('ascii')}
        if method == 'file_blob_release':
            token = args.get('blob')
            if isinstance(token, str):
                self.transfers.release(token)
            return {}
        if method == 'file_sync':
            value = self._load(args['payload'])
            try:
                if self.native_async:
                    return await self.registry.async_sync(**value)
                return await asyncio.to_thread(self.registry.sync, **value)
            except FileRegistryError as exc:
                raise RemoteError('file_authority', str(exc)) from exc
        if method == 'file_execute':
            if self.worker.closed or self.worker.draining:
                raise RemoteError('worker_draining', 'Worker is not admitting new file operations')
            value = self._load(args['payload'])
            oid = text(args.get('operation_id'), 'operation_id', limit=128)
            op, fresh = self.worker._record(oid, 'file_execute', value)
            if fresh:
                pending = None
                if self.native_async:
                    try:
                        # Publish the native control before returning file_execute
                        # admission, so an immediate file_cancel finds this ID.
                        pending = self.registry.submit(value['scope'], value['revision'], oid,
                            value['action'], value['args'])
                    except ToolExecutionError as exc:
                        self._finish_result(op, _execution_error(exc))
                        return op.snapshot()
                    except FileRegistryError as exc:
                        self.worker._finish(op, error=RemoteError('file_authority', str(exc)))
                        return op.snapshot()
                    except Exception:
                        self.worker._finish(op, error=RemoteError('file_outcome_unknown',
                            'File submission could not be confirmed; reconcile the original operation',
                            effect='unknown', operation_id=oid))
                        return op.snapshot()
                    finally:
                        if pending is None:
                            op.args.pop('args', None)
                task = asyncio.create_task(self.execute(op, pending))
                self.worker.tasks.add(task)
                task.add_done_callback(self.worker.tasks.discard)
            return op.snapshot()
        raise RemoteError('unknown_method', 'Unknown file protocol method')
