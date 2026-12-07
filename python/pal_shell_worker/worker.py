from __future__ import annotations

import asyncio
import base64
from dataclasses import dataclass, field
from enum import IntEnum
import hashlib
import hmac
import json
import os
from pathlib import Path
import secrets
import socket
import sys
import time
from uuid import uuid4

import _pal_shell_runtime as native
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

from . import PROTOCOL_VERSION
from .metadata import probe, shell_info
from .protocol import (RemoteError, TERMINAL, OUTPUT_BYTES, RETAINED_BYTES, CHUNK_BYTES,
                       canonical, digest, integer, text)


@dataclass(frozen=True)
class WorkerConfig:
    worker_id: str
    client_id: str
    client_public_key: str
    socket_path: Path
    shell: str = '/bin/bash'
    output_limit: int = OUTPUT_BYTES
    retained_limit: int = RETAINED_BYTES
    operation_limit: int = 4096
    shutdown_argv: tuple[str, ...] = ()
    protected_machine_ids: tuple[str, ...] = ()
    shutdown_policy: str = 'approval'
    approvers: tuple[str, ...] = ()
    credential_ref: str = ''
    privilege_helper: str = ''
    askpass_helper: str = ''
    management_helper: str = ''
    management_actions: tuple[str, ...] = ()
    tcp_port: int | None = None

    def __post_init__(self):
        if self.tcp_port is not None:
            integer(self.tcp_port, 'tcp_port', 0, 65535)
        if os.name == 'nt' and (self.shutdown_argv or self.privilege_helper or self.askpass_helper or self.management_helper or self.management_actions):
            raise ValueError('Windows worker has no power or privilege management')
        if set(self.management_actions) - {'apt_update','apt_install','shell_command','shutdown'}:
            raise ValueError('Unsupported management action')
        text(self.worker_id, 'worker_id', limit=128)
        text(self.client_id, 'client_id', limit=128)
        Ed25519PublicKey.from_public_bytes(bytes.fromhex(self.client_public_key))
        if not Path(self.socket_path).is_absolute():
            raise ValueError('Worker socket must be absolute')
        if self.shutdown_argv and (not all(isinstance(x, str) and '\0' not in x for x in self.shutdown_argv) or not Path(self.shutdown_argv[0]).is_absolute()):
            raise ValueError('Shutdown action requires an absolute executable and literal argv')
        if not Path(self.shell).is_absolute():
            raise ValueError('Worker shell must be absolute')
        integer(self.output_limit, 'output_limit', 1, OUTPUT_BYTES)
        integer(self.retained_limit, 'retained_limit', self.output_limit, 2**31 - 1)
        integer(self.operation_limit, 'operation_limit', 1, 100000)
        if self.shutdown_policy not in {'approval', 'preauthorized', 'disabled'}:
            raise ValueError('Invalid shutdown policy')


class OperationAdmission(IntEnum):
    # Stable ABI values of native OperationIndex::Admission.
    CREATED = 0
    REPLAY = 1
    CONFLICT = 2
    CAPACITY = 3
    INVALID = 4


@dataclass
class Operation:
    operation_id: str
    _index: object = field(repr=False)
    _generation: int = field(repr=False)
    method: str
    args: dict
    done: asyncio.Event = field(default_factory=asyncio.Event)
    nonce: str = ''
    expires_at: float = 0
    auth_consumed: bool = False
    auth_available: bool = False
    approval_signature: str = ''

    @property
    def fingerprint(self):
        return self._index.fingerprint(self.operation_id, self._generation)

    @property
    def state(self):
        return self._index.state(self.operation_id, self._generation)

    @property
    def result(self):
        return json.loads(self._index.payload(self.operation_id, self._generation, False))

    @result.setter
    def result(self, value):
        if not self._index.replace_result(self.operation_id, self._generation, canonical(value).decode()):
            raise RuntimeError('stale or incomplete operation result')

    @property
    def error(self):
        return json.loads(self._index.payload(self.operation_id, self._generation, True))

    def prepare(self):
        if not self._index.prepare(self.operation_id, self._generation):
            raise RuntimeError('invalid operation approval transition')

    def commit(self):
        if not self._index.commit(self.operation_id, self._generation):
            raise RuntimeError('invalid operation commit transition')

    def settle(self, result, error):
        if not self._index.settle(self.operation_id, self._generation,
                                  canonical(result).decode(), canonical(error).decode(), error is not None):
            raise RuntimeError('stale operation settlement')

    def snapshot(self):
        return {'operation_id': self.operation_id, 'state': self.state,
                'result': self.result, 'error': self.error}


class OutputReservations:
    """Thin compatibility surface; native owner retains all identities/budget."""
    def __init__(self, output_bytes, retained_bytes):
        self._native = native.OutputReservations(output_bytes, retained_bytes)

    def __len__(self):
        return self._native.count()

    def available(self):
        return self._native.available()

    def reserved_bytes(self):
        return self._native.reserved_bytes()

    def add(self, operation_id):
        if not self._native.add(operation_id):
            raise RemoteError('output_capacity', 'Release retained output before submitting')

    def discard(self, operation_id):
        self._native.discard(operation_id)


class WorkerEvents:
    """Wire adapter; native owner retains cursor, event payloads and association."""
    def __init__(self):
        self._native = native.WorkerEvents(0)

    def __len__(self):
        return self._native.count()

    def publish(self, output, result, watching):
        payload = {key: value for key, value in result.items() if key != 'execution_id'}
        self._native.publish(output, result['status'], watching, canonical(payload).decode(), result['execution_id'])

    def associate(self, output, operation):
        self._native.associate(output, operation)

    def discard(self, output):
        self._native.discard(output)

    def after(self, cursor):
        return self._native.after(cursor)

    def page(self, cursor, limit=32):
        result = []
        for record in self._native.page(cursor, limit):
            payload = json.loads(record['payload'])
            payload['execution_id'] = record['execution_id']
            result.append({'cursor': record['cursor'], 'result': payload})
        return result

    def values(self):
        return self.page(0, len(self))


class WorkerOutputs:
    """No Python metadata maps: snapshots and both identity associations are native."""
    def __init__(self):
        self._native = native.WorkerOutputs(True)

    def __len__(self):
        return self._native.count()

    def __contains__(self, native_id):
        return self._native.known(native_id)

    def active(self):
        return self._native.active()

    def terminal(self, native_id):
        return self._native.terminal(native_id)

    def execution(self, native_id):
        return self._native.execution(native_id)

    def associate(self, native_id, operation):
        self._native.associate(native_id, operation)

    def observe(self, event):
        payload = dict(event)
        # Native Events can include empty inline bytes even with inline_limit=0.
        # Encode those known binary fields without dropping metadata or paths.
        for key in ('stdout_bytes', 'stderr_bytes'):
            if key in payload:
                payload[key] = base64.b64encode(payload[key]).decode()
        return self._native.observe(event['output_id'], event['status'], canonical(payload).decode(), uuid4().hex)

    def get(self, token):
        record = self._native.get(token)
        if record is None:
            return None
        event = json.loads(record['payload'])
        for key in ('stdout_bytes', 'stderr_bytes'):
            if key in event:
                event[key] = base64.b64decode(event[key])
        return {'native_id': record['native_id'], 'event': event}

    def __getitem__(self, token):
        record = self.get(token)
        if record is None:
            raise KeyError(token)
        return record

    def retire(self, token):
        return self._native.retire(token)


class Worker:
    def __init__(self, config: WorkerConfig):
        self.config = config
        self.epoch = uuid4().hex
        self.loop = asyncio.get_running_loop()
        self._helper_runtime = None
        if (native.API_VERSION != 2 or not hasattr(native.Runtime, "watch")
                or not hasattr(native, "OutputReservations") or not hasattr(native, "OperationIndex")
                or getattr(native, "WORKER_JOURNAL_VERSION", 0) != 4
                or getattr(native, 'OUTPUT_CHUNK_VERSION', 0) != 1
                or getattr(native, 'PRIVILEGE_GATE_VERSION', 0) != 1
                or getattr(native, 'COMMON_WORKER_VERSION', 0) != 1):
            raise RemoteError("native_incompatible", "Worker requires the matching native extension with privilege admission")
        self._close_task = None
        self.pending = {}
        self.operation_index = native.OperationIndex(config.operation_limit)
        self.operations: dict[str, Operation] = {}
        from .files import WorkerFiles
        try:
            self.files = WorkerFiles(self)
        except BaseException:
            raise
        self.outputs = WorkerOutputs()
        self.events = WorkerEvents()
        self.changed = asyncio.Event()
        self.tasks = set()
        self.connections = set()
        self.closed = False
        self._portal = None
        self.reservations = OutputReservations(config.output_limit, config.retained_limit)
        self.snapshot_key = secrets.token_bytes(32)
        self._common = native.CommonWorker(
            self.epoch, self.snapshot_key, config.output_limit, config.retained_limit, config.operation_limit,
        )
        self.info = None
        self.management_probe = None
        self.privilege_stdin_probe = None
        from .transport import Executor
        self.rpc_executor = Executor()
        self.server = None
        self.socket_identity = None

    @property
    def runtime(self):
        # Protected helper execution is an independent authority. Ordinary
        # commands never construct this compatibility ABI/second Engine.
        if self._helper_runtime is None:
            self._helper_runtime = native.Runtime(32)
            native.connect(self._helper_runtime, lambda event: self.loop.call_soon_threadsafe(self._deliver, dict(event)))
        return self._helper_runtime

    @property
    def draining(self):
        return self._common.draining()

    @draining.setter
    def draining(self, value):
        self._common.set_draining(bool(value))
        if self._portal is not None:
            self._portal.native.set_draining(bool(value))

    @property
    def native_outputs(self):
        # Compatibility view for existing inspection; no second identity map.
        return self.outputs

    @property
    def output_count(self):
        return len(self.outputs) + (self._portal.native.counts()[1] if self._portal else 0)

    @property
    def reserved_output_bytes(self):
        return self._portal.native.counts()[2] if self._portal else self.reservations.reserved_bytes()

    async def start(self):
        shell = await asyncio.to_thread(shell_info, self.config.shell)
        self.info = await asyncio.to_thread(probe, shell)
        if not shell['verified']:
            raise RemoteError('shell_unsupported', 'Configured executable is not a supported verified shell')
        path = self.config.socket_path
        path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        if os.name != 'nt' and (path.parent.stat().st_uid != os.getuid() or path.parent.stat().st_mode & 0o077):
            raise RemoteError('unsafe_endpoint', 'Worker socket directory must be private to its user')
        # Never unlink an endpoint that may still belong to a live worker.
        if path.exists() or path.is_symlink():
            raise RemoteError('endpoint_exists', 'Worker endpoint already exists; inspect its owner before removal')
        from .portal_service import Server, OperationIndex, HelperReservations
        self._portal = Server(self)
        self.operation_index = OperationIndex(self._portal.native)
        self.reservations = HelperReservations(self._portal.native)
        if os.name == 'nt':
            import json
            if self.config.tcp_port is None:
                raise RemoteError('endpoint_unsupported', 'Windows worker requires a loopback tcp_port')
            self._listen(socket.AF_INET, ('127.0.0.1', self.config.tcp_port))
            with path.open('x') as endpoint:
                json.dump({'port': self.server.sockets[0].getsockname()[1], 'pid': os.getpid(), 'runtime_epoch': self.epoch}, endpoint)
        else:
            self._listen(socket.AF_UNIX, str(path))
            os.chmod(path, 0o600)
        self.socket_identity = (path.stat().st_dev, path.stat().st_ino)
        return self

    async def close(self):
        if self._close_task is None:
            self._close_task = asyncio.create_task(self._finish_close())
        await asyncio.shield(self._close_task)

    async def _finish_close(self):
        self.closed = True
        self._common.begin_close()
        if self._portal is not None:
            self._portal.native.set_draining(True)
        self.changed.set()
        if self.server:
            self.server.close()
        await asyncio.gather(*(c.close() for c in list(self.connections)), return_exceptions=True)
        if self.server:
            await self.server.wait_closed()
        if self._helper_runtime is not None:
            await asyncio.to_thread(self._helper_runtime.close)
        await asyncio.sleep(0)
        for task in list(self.tasks):
            if not task.done():
                task.cancel()
        await asyncio.gather(*self.tasks, return_exceptions=True)
        for reply in tuple(self.pending.values()):
            reply.publish(RemoteError('worker_closed', 'Worker stopped', effect='unknown'), True)
        if self._portal is not None:
            await self._portal.quiesce()
        try:
            await self.files.close()
        finally:
            self._common.finish_close()
            if self._portal is not None:
                await self._portal.close()
            await self.rpc_executor.close()
            path = self.config.socket_path
            try:
                s = path.lstat()
                if (s.st_dev, s.st_ino) == self.socket_identity:
                    path.unlink()
            except FileNotFoundError:
                pass

    def _task(self, coroutine):
        task = asyncio.create_task(coroutine)
        self.tasks.add(task)
        task.add_done_callback(self.tasks.discard)
        return task

    def _listen(self, family, address):
        from .transport import Listener
        sock = socket.socket(family, socket.SOCK_STREAM)
        sock.setblocking(False)
        sock.bind(address)
        sock.listen(32)
        self.server = Listener(self.rpc_executor, sock, self._portal.accept)

    async def _native(self, method, *args):
        request = self._common.next_request_id()
        if not request:
            raise RemoteError('execution_unknown', 'Worker request identities exhausted', effect='unknown')
        from .async_reply import Reply
        reply = Reply()
        self.pending[request] = reply
        try:
            getattr(self.runtime, method)(request, *args)
            try:
                event = await reply
            except asyncio.CancelledError:
                # The execution owner must produce its terminal receipt before
                # this callback association can be retired.
                await reply.join()
                raise
            if event['status'] == 'rejected':
                raise RemoteError(event['error'].partition(':')[0], event['error'])
            return event
        finally:
            self.pending.pop(request, None)

    def _deliver(self, event):
        request = event['request_id']
        if request:
            reply = self.pending.get(request)
            if reply is not None:
                reply.publish(event)
        elif event['output_id']:
            result = self._snapshot(event)
            self.events.publish(event['output_id'], result, event.get('watching', True))
            self.changed.set()

    def _snapshot(self, event):
        output = event['output_id']
        # v3 proofs require measured lengths. Never sign an unknown or
        # malformed count, or treat failed observation as not_started.
        if output and any(type(event.get(name)) is not int or not 0 <= event[name] < (1 << 64)
                          for name in ('stdout_total', 'stderr_total')):
            raise RemoteError('output_metadata_unavailable', 'Output lengths are not confirmed', effect='unknown')
        result = {k: v for k, v in event.items() if not k.endswith(('_path', '_bytes')) and k != 'request_id'}
        if output:
            token = self.outputs.observe(event)
            owner = self.operations.get(self.outputs.execution(output))
            if owner and self.outputs.terminal(output):
                owner.auth_available = False
            common = getattr(self, '_common', None)
            if common is None:
                common = native.CommonWorker(self.epoch, self.snapshot_key, OUTPUT_BYTES, RETAINED_BYTES, 4096)
                self._common = common
            snapshot = common.sign_snapshot(token, event['stdout_total'], event['stderr_total'])
            if not snapshot:
                raise RemoteError('output_metadata_unavailable', 'Output snapshot proof could not be signed', effect='unknown')
            result.update(output_id=token, snapshot=snapshot,
                          output_complete=not event.get('truncated', False))
        result['runtime_epoch'] = self.epoch
        result['shell'] = self.info['shell'] if self.info else {'executable': self.config.shell}
        result['execution_id'] = self.outputs.execution(output)
        return result

    def _record(self, operation_id, method, args):
        operation_id = text(operation_id, 'operation_id', limit=128)
        fingerprint = digest([method, args])
        # Native index owns admission and the retained fingerprint. Python
        # records below hold only the still-unmigrated result/approval payload.
        if not self.operation_index.set_limit(self.config.operation_limit):
            raise RemoteError('invalid_request', 'Invalid operation journal capacity')
        admission = self.operation_index.admit(operation_id, fingerprint)
        if admission == OperationAdmission.REPLAY:
            return self.operations[operation_id], False
        if admission == OperationAdmission.CONFLICT:
            raise RemoteError('operation_conflict', 'Operation ID already has different arguments')
        if admission == OperationAdmission.CAPACITY:
            raise RemoteError('operation_capacity', 'Operation journal full; existing records remain queryable')
        if admission != OperationAdmission.CREATED:
            raise RemoteError('invalid_request', 'Invalid operation identity or fingerprint')
        generation = self.operation_index.generation(operation_id)
        try:
            op = Operation(operation_id, self.operation_index, generation, method, dict(args))
            self.operations[operation_id] = op
        except BaseException:
            # No task has been scheduled; rollback only this fresh admission.
            self.operation_index.forget_unsubmitted(operation_id, generation)
            raise
        return op, True

    def _forget_unsubmitted(self, operation_id):
        op = self.operations.get(operation_id)
        if op is not None and self.operation_index.forget_unsubmitted(operation_id, op._generation):
            self.operations.pop(operation_id)

    def _finish(self, op, result=None, error=None):
        # Native execution owns its input by the first result, even if the child
        # is still running. Replays compare the retained fingerprint, not args;
        # keep approval metadata but never retain the input body in the journal.
        op.args.pop('stdin', None)
        if error or (result or {}).get('status') in TERMINAL | {'accepted'}:
            op.auth_available = False
        op.settle(result, error.payload() if error else None)
        op.done.set()
        self.changed.set()

    async def _execute(self, op):
        try:
            args = op.args
            if op.method == 'submit':
                stdin = args.get('stdin')
                result = await self._native('run_limited_with_stdin' if stdin is not None else 'run_limited',
                    self.config.shell, args['cmd'], os.path.expanduser(args.get('cwd', '')),
                    args.get('tty', False), args['wait_ms'], args.get('timeout_ms') or 0, 0, self.config.output_limit,
                    *((stdin,) if stdin is not None else ()))
                if result.get('output_id'):
                    self.outputs.associate(result['output_id'], op.operation_id)
                snapshot = self._snapshot(result)
                # Completion can be queued before this task resumes from the initial result.
                self.events.associate(result['output_id'], op.operation_id)
                self._finish(op, snapshot)
            else:
                sid, action = args['session_id'], args['action']
                arguments = {'read': (sid, args.get('wait_ms', 0)), 'write': (sid, args.get('text', '')),
                             'resize': (sid, args.get('rows'), args.get('columns')), 'terminate': (sid,),
                             'watch': (sid, args.get('wait_ms', 0), args.get('extend_by_ms', 0)),
                             'extend': (sid, args.get('extend_by_ms', 0)), 'unwatch': (sid,)}
                result = self._snapshot(await self._native(action, *arguments[action]))
                if action in {'watch', 'unwatch'}:
                    self.events.discard(sid)
                self._finish(op, result)
        except RemoteError as exc:
            if op.method == 'submit':
                self.reservations.discard(op.operation_id)
            self._finish(op, error=exc)
        except Exception:
            self._finish(op, error=RemoteError('execution_unknown', 'Worker could not confirm operation outcome', effect='unknown', operation_id=op.operation_id))
        finally:
            self._common.settle_active_op()

    async def handle(self, method, args):
        if method.startswith('file_'):
            return await self.files.handle(method, args)
        if method == 'metadata':
            from .privilege import trusted_executable, privileged_stdin_version
            if args.get('refresh'):
                self.privilege_stdin_probe = None
                self.info = await asyncio.to_thread(probe, await asyncio.to_thread(shell_info, self.config.shell))
                if sys.platform.startswith('linux'):
                    from .privilege import management_status
                    self.management_probe = await management_status(self)
            active = self.outputs.active()
            return {**self.info, 'worker_id': self.config.worker_id, 'runtime_epoch': self.epoch,
                    'file_protocol_version': 1,
                    'stdin_version': getattr(native, 'STDIN_VERSION', 0),
                    'privilege_gate_version': native.PRIVILEGE_GATE_VERSION,
                    'observation_methods': ['observe'],
                    'protocol_version': PROTOCOL_VERSION, 'active_tasks': active, 'draining': self.draining,
                    'retained_outputs': len(self.outputs), 'reserved_bytes': self.reservations.reserved_bytes(),
                    'limits': {'output_bytes': self.config.output_limit, 'retained_bytes': self.config.retained_limit,
                               'chunk_bytes': CHUNK_BYTES}, 'privilege': {'mode': 'signed_sudoers' if sys.platform.startswith('linux') else ('keychain' if sys.platform == 'darwin' else 'unsupported'),
                               'stdin_version': await privileged_stdin_version(self),
                               'allowed_actions': list(self.config.management_actions),
                               'installation': self.management_probe or {'ok':False,'reason':'not_probed'},
                               'configured': bool(self.config.management_helper or self.config.privilege_helper),
                               'supported': trusted_executable(self.config.management_helper) if sys.platform.startswith('linux') else trusted_executable(self.config.privilege_helper) and trusted_executable(self.config.askpass_helper),
                               'credential_state': 'not_required' if sys.platform.startswith('linux') else 'remote_only_not_probed', 'approval_required': True}, 'power': {'shutdown': bool(
                                   'shutdown' in self.config.management_actions and trusted_executable(self.config.management_helper)
                                   and (self.management_probe or {}).get('ok')
                                   and (self.management_probe or {}).get('shutdown_schedule_version') == 1
                               ) if sys.platform.startswith('linux') else bool(self.config.shutdown_argv),
                               'policy': self.config.shutdown_policy}}
        if method == 'observe':
            if set(args) != {'session_id'}:
                raise RemoteError('invalid_request', 'observe accepts only session_id')
            sid = integer(args.get('session_id'), 'session_id', 1, 2**63 - 1)
            if sid not in self.outputs:
                raise RemoteError('invalid_session', 'Session is unknown or released')
            # Observation never enters the side-effect operation journal. A lost
            # reply can be read again without creating or replaying an operation.
            return self._snapshot(await self._native('read', sid, 0))
        if method == 'query':
            op = self.operations.get(text(args.get('operation_id'), 'operation_id', limit=128))
            if not op:
                raise RemoteError('execution_unknown', 'No operation record; this is not proof it never executed', effect='unknown', operation_id=args['operation_id'])
            wait = integer(args.get('wait_ms', 0), 'wait_ms', 0, 300000)
            if op.state == 'pending' and not op.done.is_set() and wait:
                try:
                    await asyncio.wait_for(op.done.wait(), wait / 1000)
                except TimeoutError:
                    pass
            snapshot = op.snapshot()
            if op.method == 'privileged' and sys.platform.startswith('linux'):
                from .privilege import management_status
                snapshot['management_journal'] = await management_status(self, op.operation_id)
            return snapshot
        if method in {'submit', 'session'}:
            params = {k: v for k, v in args.items() if k != 'operation_id'}
            if method == 'submit':
                if set(params) - {'cmd', 'cwd', 'tty', 'wait_ms', 'timeout_ms', 'stdin'}:
                    raise RemoteError('invalid_request', 'Unsupported execution arguments')
                text(params.get('cmd'), 'cmd')
                text(params.get('cwd', ''), 'cwd', empty=True)
                if type(params.get('tty', False)) is not bool:
                    raise RemoteError('invalid_request', 'tty must be boolean')
                from .input import stdin_bytes
                try:
                    stdin = params.get('stdin')
                    raw_stdin = stdin_bytes(stdin)
                except ValueError as exc:
                    raise RemoteError('invalid_stdin', str(exc)) from exc
                if stdin is None:
                    params.pop('stdin', None)
                has_wait = 'wait_ms' in params
                wait_val = integer(params.get('wait_ms', 1000 if params.get('tty') else 300000), 'wait_ms', 0, 300000)
                has_timeout = params.get('timeout_ms') is not None
                timeout_val = integer(params.get('timeout_ms') or 0, 'timeout_ms')
                ok, err_code, err_msg = self._common.check_submit((
                    params['cmd'], params.get('cwd', ''), bool(params.get('tty', False)),
                    stdin is not None, len(raw_stdin) if raw_stdin is not None else 0,
                    has_wait, wait_val, has_timeout, timeout_val,
                    getattr(native, 'STDIN_VERSION', 0) == 1, os.name == 'nt',
                ))
                if not ok:
                    raise RemoteError(err_code, err_msg)
                params['wait_ms'] = wait_val
            else:
                sid = integer(params.get('session_id'), 'session_id', 1, 2**63-1)
                action = params.get('action', 'read')
                allowed = {'read': {'wait_ms'}, 'write': {'text'}, 'resize': {'rows', 'columns'}, 'terminate': set(),
                           'watch': {'wait_ms', 'extend_by_ms'}, 'extend': {'extend_by_ms'}, 'unwatch': set()}
                if not isinstance(action, str) or action not in allowed or set(params) - {'session_id', 'action'} - allowed[action]:
                    if sid not in self.outputs:
                        raise RemoteError('invalid_session', 'Session is unknown or released')
                    raise RemoteError('invalid_request', 'Unsupported session action or arguments')
                params['action'] = action
                has_wait = 'wait_ms' in params
                wait_val = integer(params.get('wait_ms', 0), 'wait_ms', 0, 300000) if has_wait else 0
                has_extend = 'extend_by_ms' in params
                extend_val = integer(params.get('extend_by_ms', 0), 'extend_by_ms', 0) if has_extend else 0
                has_rows = 'rows' in params
                rows_val = integer(params.get('rows', 0), 'rows', 0, 65535) if has_rows else 0
                has_cols = 'columns' in params
                cols_val = integer(params.get('columns', 0), 'columns', 0, 65535) if has_cols else 0
                if action == 'write':
                    text(params.get('text'), 'text', empty=True)
                owner = self.operations.get(self.outputs.execution(sid)) if sid in self.outputs else None
                ok, err_code, err_msg = self._common.check_session((
                    sid, action, has_wait, wait_val, has_extend, extend_val,
                    has_rows, rows_val, has_cols, cols_val,
                    bool(owner and owner.method == 'privileged'), sid in self.outputs,
                ))
                if not ok:
                    raise RemoteError(err_code, err_msg)
            op, fresh = self._record(args.get('operation_id'), method, params)
            if fresh:
                if self.draining:
                    self._finish(op, error=RemoteError('worker_draining', 'Worker is not accepting new operations'))
                elif method == 'submit' and not self.reservations.available():
                    self._finish(op, error=RemoteError('output_capacity', 'Release retained output before submitting'))
                else:
                    if method == 'submit':
                        self.reservations.add(op.operation_id)
                    if not self._common.admit_active_op():
                        if method == 'submit':
                            self.reservations.discard(op.operation_id)
                        self._finish(op, error=RemoteError('worker_draining', 'Worker is not accepting new operations'))
                    else:
                        self._task(self._execute(op))
            return op.snapshot()
        if method == 'events':
            after = integer(args.get('after', 0), 'after', 0, 2**63-1)
            wait = integer(args.get('wait_ms', 30000), 'wait_ms', 0, 30000)
            if not self.events.after(after) and wait:
                self.changed.clear()
                try:
                    await asyncio.wait_for(self.changed.wait(), wait/1000)
                except TimeoutError:
                    pass
            return {'events': self.events.page(after), 'runtime_epoch': self.epoch}
        if method == 'output':
            snapshot_arg = args.get('snapshot')
            if not isinstance(snapshot_arg, str) or not snapshot_arg:
                raise RemoteError('invalid_output', 'Invalid output snapshot')
            proof = self._common.verify_snapshot(snapshot_arg)
            if proof is None:
                raise RemoteError('invalid_output', 'Invalid output snapshot')
            token, out, err = proof
            item = self.outputs.get(token)
            if not item:
                raise RemoteError('output_released', 'Output was already released')
            stream = args.get('stream')
            if stream not in {'stdout', 'stderr'}:
                raise RemoteError('invalid_request', 'Unknown output stream')
            size = out if stream == 'stdout' else err
            offset = integer(args.get('offset', 0), 'offset', 0, size)
            length = integer(args.get('length', CHUNK_BYTES), 'length', 1, CHUNK_BYTES)
            try:
                chunk = await self._native('read_output_chunk', item['native_id'], stream == 'stderr',
                                           offset, min(length, size - offset))
                return {'data': chunk[stream + '_bytes'], 'offset': offset, 'total': size}
            except (RemoteError, RuntimeError) as exc:
                raise RemoteError('output_unavailable', 'Retained output cannot currently be read', effect='applied') from exc
        if method == 'release':
            token = text(args.get('output_id'), 'output_id', limit=128)
            item = self.outputs.get(token)
            if item:
                nid = item['native_id']
                await self._native('release_output', nid)
                operation = self.outputs.retire(token)
                self.events.discard(nid)
                self.reservations.discard(operation)
            return {'status': 'output_released'}
        if method in {'prepare_privileged', 'commit_privileged'}:
            from .privilege import handle_privileged
            return await handle_privileged(self, method, args)
        raise RemoteError('unknown_method', 'Unknown worker operation')
