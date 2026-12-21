"""Single-use signed approval, independent of a transport or a sudo timestamp."""
from __future__ import annotations

import asyncio
import base64
import os
from pathlib import Path
import secrets
import shlex
import time
import sys
import subprocess

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

from .environment import expand_account_path
from .protocol import RemoteError, canonical, digest, text, TERMINAL


def trusted_executable(path):
    p = Path(path)
    if not p.is_absolute():
        return False
    try:
        for part in (p, *p.parents):
            s = part.lstat()
            if part.is_symlink() or s.st_uid != 0 or s.st_mode & 0o022:
                return False
        return p.is_file() and os.access(p, os.X_OK)
    except OSError:
        return False


def approval_payload(worker, op):
    return {'protocol': 'pal-shell-approval.v1', 'client_id': worker.config.client_id,
            'worker_id': worker.config.worker_id, 'runtime_epoch': worker.epoch,
            'operation_id': op.operation_id, 'fingerprint': op.fingerprint,
            'nonce': op.nonce, 'expires_at': op.expires_at, 'target': op.args['target']}


async def privileged_stdin_version(worker):
    import _pal_shell_runtime as native
    if getattr(native, 'STDIN_VERSION', 0) != 1:
        return 0
    if sys.platform.startswith('linux'):
        probe = worker.management_probe or {}
        return 1 if probe.get('ok') and probe.get('stdin_version') == 1 else 0
    if sys.platform == 'darwin' and trusted_executable(worker.config.privilege_helper):
        if worker.privilege_stdin_probe is not None:
            return worker.privilege_stdin_probe
        try:
            result = await asyncio.to_thread(subprocess.run,
                [worker.config.privilege_helper, '--stdin-capabilities'],
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                timeout=2, check=False)
            worker.privilege_stdin_probe = 1 if result.returncode == 0 and result.stdout == b'1\n' else 0
            return worker.privilege_stdin_probe
        except (OSError, subprocess.TimeoutExpired):
            pass
    return 0


async def execute_privileged(worker, op):
    try:
        args = op.args
        if args['action'] == 'shutdown':
            # Admission and the busy check have no intervening await.
            worker.draining = True
            if worker.reservations or worker.outputs or any(x.state == 'pending' and x is not op for x in worker.operations.values()):
                worker.draining = False
                raise RemoteError('target_busy', 'Active tasks, unresolved operations or undelivered outputs prevent shutdown')
            if sys.platform.startswith('linux'):
                await execute_management(worker, op)
                return
            try:
                process = await asyncio.create_subprocess_exec(*worker.config.shutdown_argv,
                    stdin=asyncio.subprocess.DEVNULL, stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)
            except OSError:
                worker.draining = False
                raise RemoteError('shutdown_not_started', 'Configured shutdown action could not start')
            worker._finish(op, {'status': 'accepted', 'operation_id': op.operation_id,
                                'runtime_epoch': worker.epoch, 'power_state': 'unconfirmed'})
            code = await process.wait()
            if code:
                worker.draining = False
                worker._finish(op, error=RemoteError('shutdown_failed', 'Configured shutdown action failed', effect='applied'))
            return
        worker.reservations.add(op.operation_id)
        if sys.platform.startswith('linux'):
            await execute_management(worker, op)
            return
        # Only the trusted sudo process reads askpass output. It never shares
        # authentication stdin with the approved child command, even on cache hits.
        envelope = {'approval': approval_payload(worker, op), 'args': op.args, 'signature': op.approval_signature}
        grant = base64.urlsafe_b64encode(canonical(envelope)).decode()
        from .input import stdin_identity
        identity = stdin_identity(args.get('stdin'))
        command = 'exec ' + shlex.join(['/usr/bin/env', 'SUDO_ASKPASS=' + worker.config.askpass_helper,
            'PAL_SHELL_APPROVAL=' + grant,
            '/usr/bin/sudo', '-A', '-k', '--', worker.config.privilege_helper,
            worker.config.shell, args['cmd'], *([str(identity[0]), identity[1]] if identity is not None else [])])
        result = await worker._native('run_limited_authorized_with_stdin' if identity is not None else 'run_limited_authorized',
            worker.config.shell, command, args.get('cwd', ''),
            False, args.get('wait_ms', 300000), args.get('timeout_ms') or 0, 0, worker.config.output_limit,
            *((args['stdin'],) if identity is not None else ()))
        worker.native_owners[result['output_id']] = op.operation_id
        snapshot = worker._snapshot(result)
        if result['output_id'] in worker.events:
            worker.events[result['output_id']]['result']['execution_id'] = op.operation_id
        worker._finish(op, snapshot)
    except RemoteError as exc:
        worker.reservations.discard(op.operation_id)
        worker._finish(op, error=exc)
    except Exception:
        worker._finish(op, error=RemoteError('execution_unknown', 'Privileged operation outcome is unknown', effect='unknown', operation_id=op.operation_id))


async def handle_privileged(worker, method, args):
    if os.name == 'nt':
        raise RemoteError('management_unsupported', 'Windows target does not support power or privilege management')
    if method in {'preview_privileged', 'prepare_privileged'}:
        params = {k: v for k, v in args.items() if k not in {'operation_id', 'expected_intent'}}
        action = params.get('action')
        if action not in {'sudo', 'shutdown'} or set(params) - {'action', 'target', 'cmd', 'cwd', 'wait_ms', 'timeout_ms', 'protected_machine_id', 'stdin'}:
            raise RemoteError('invalid_request', 'Unsupported privilege request')
        from .input import stdin_bytes
        try:
            stdin_bytes(params.get('stdin'))
        except ValueError as exc:
            raise RemoteError('invalid_stdin', str(exc)) from exc
        if params.get('stdin') is None:
            params.pop('stdin', None)
        elif action != 'sudo':
            raise RemoteError('invalid_request', 'Shutdown does not accept stdin')
        from .protocol import integer
        integer(params.get('target'), 'target', 0)
        if action == 'sudo':
            text(params.get('cmd'), 'cmd', limit=32768)
            text(params.get('cwd', ''), 'cwd', empty=True)
            # Empty cwd selects fixed management actions before general shell approval.
            params['cwd'] = expand_account_path(params.get('cwd', ''))
            integer(params.get('wait_ms', 300000), 'wait_ms', 0, 300000)
            integer(params.get('timeout_ms') or 0, 'timeout_ms')
            if not sys.platform.startswith('linux') and not (trusted_executable(worker.config.privilege_helper) and trusted_executable(worker.config.askpass_helper)):
                raise RemoteError('privilege_unavailable', 'Install the protected privilege and authentication helpers on this target')
        else:
            if worker.config.shutdown_policy == 'disabled' or (not sys.platform.startswith('linux') and not worker.config.shutdown_argv):
                raise RemoteError('shutdown_unsupported', 'Target does not permit shutdown')
            own_machine = worker.info.get('machine_identity')
            protected = set(worker.config.protected_machine_ids) | {params.get('protected_machine_id')}
            if not own_machine or not params.get('protected_machine_id') or own_machine in protected:
                raise RemoteError('protected_host', 'Cannot shut down an unidentified machine or the client host')
        if sys.platform.startswith('linux'):
            from .management import normalize
            params['management'] = normalize(params)
            if params['management']['action'] not in worker.config.management_actions or not trusted_executable(worker.config.management_helper):
                raise RemoteError('management_unavailable', 'Install the signed management helper and enable this action')
            installed = await management_status(worker)
            worker.management_probe = installed
            if not installed.get('ok') or params['management']['action'] not in installed.get('allowed_actions', []):
                raise RemoteError('management_unavailable', 'Signed management installation is not ready; run the remote setup instructions')
            if action == 'shutdown' and installed.get('shutdown_schedule_version') != 1:
                raise RemoteError('management_upgrade_required', 'Upgrade the protected management helper for scheduled shutdown receipts (requires systemd-run)')
        if params.get('stdin') is not None and await privileged_stdin_version(worker) != 1:
            raise RemoteError('stdin_unsupported', 'Update the worker and protected helper to support stdin')
        # Preview allocates no operation, nonce or authorization. After the
        # user answers, repeat all policy checks and normalization above.
        oid = text(args.get('operation_id'), 'operation_id', limit=128)
        intent = {'protocol': 'pal-shell-intent.v1', 'worker_id': worker.config.worker_id,
                  'client_id': worker.config.client_id, 'runtime_epoch': worker.epoch,
                  'operation_id': oid, 'target': params['target'], 'fingerprint': digest(['privileged', params])}
        if method == 'preview_privileged':
            return {'intent': intent, 'normalized_args': params}
        reviewed = 'expected_intent' in args
        if reviewed and (args['expected_intent'] != intent or oid in worker.operations):
            raise RemoteError('approval_invalid', 'Operation changed or was already prepared. Request a fresh review.')
        op, fresh = worker._record(oid, 'privileged', params)
        if fresh:
            op.state = 'approval_required'
            op.nonce, op.expires_at = secrets.token_hex(32), time.time() + (60 if reviewed else 600)
            if sys.platform.startswith('linux') or params.get('stdin') is not None:
                from .management import MAX_ENVELOPE_BYTES
                envelope = {'approval': approval_payload(worker, op), 'args': params, 'signature': '0' * 128}
                if len(base64.b64encode(canonical(envelope))) > MAX_ENVELOPE_BYTES:
                    worker.operations.pop(op.operation_id, None)
                    raise RemoteError('privilege_command_unsupported',
                        'Approved command envelope exceeds 64 KiB; shorten the command, stdin or working directory')
        return {**op.snapshot(), 'approval': approval_payload(worker, op), 'normalized_args': params}
    op = worker.operations.get(text(args.get('operation_id'), 'operation_id', limit=128))
    if op is None or op.method != 'privileged':
        raise RemoteError('invalid_operation', 'No privilege preparation for this operation')
    if op.state != 'approval_required':
        return op.snapshot()  # A consumed grant cannot repeat its effect.
    if time.time() > op.expires_at:
        worker._finish(op, error=RemoteError('approval_expired', 'Approval expired before execution'))
        return op.snapshot()
    signature = args.get('signature', '')
    try:
        key = Ed25519PublicKey.from_public_bytes(bytes.fromhex(worker.config.client_public_key))
        key.verify(bytes.fromhex(signature), canonical(approval_payload(worker, op)))
    except Exception as exc:
        raise RemoteError('approval_invalid', 'Single-use client approval signature rejected') from exc
    if worker.draining:
        raise RemoteError('worker_draining', 'Worker is draining')
    if op.args['action'] == 'sudo' and (len(worker.reservations)+1)*worker.config.output_limit > worker.config.retained_limit:
        raise RemoteError('output_capacity', 'Release retained output before approving execution')
    op.approval_signature = signature
    op.auth_available = True
    op.state = 'pending'
    # Reserve at admission, not in the asynchronously scheduled executor.
    if op.args['action'] == 'sudo':
        worker.reservations.add(op.operation_id)
    worker._task(execute_privileged(worker, op))
    return op.snapshot()


def consume_authentication(worker, args, *, management=False):
    # This one unauthenticated RPC is usable only with the already signed grant.
    # It returns permission, never a credential. The protected askpass launcher
    # pins this endpoint in its root-owned configuration.
    grant = args.get('approval', {})
    op = worker.operations.get(grant.get('operation_id'))
    if op is None or op.method != 'privileged' or (not management and op.args['action'] != 'sudo'):
        raise RemoteError('approval_invalid', 'No approved sudo operation')
    if (worker.closed or not op.auth_available or op.auth_consumed or time.time() > op.expires_at or
        grant != approval_payload(worker, op)):
        raise RemoteError('approval_invalid', 'Authentication grant is unavailable or consumed')
    try:
        key = Ed25519PublicKey.from_public_bytes(bytes.fromhex(worker.config.client_public_key))
        key.verify(bytes.fromhex(args['signature']), canonical(grant))
    except Exception as exc:
        raise RemoteError('approval_invalid', 'Authentication grant signature rejected') from exc
    op.auth_consumed = True
    op.auth_available = False
    return {'authorized': True}


async def execute_management(worker, op):
    envelope = {'approval': approval_payload(worker, op), 'args': op.args, 'signature': op.approval_signature}
    payload = base64.b64encode(canonical(envelope)).decode()
    # The envelope is public authorization data, not a password. Only the fixed
    # helper gets NOPASSWD; it verifies the signature/policy before executing
    # either the fixed APT operation or the exact approved root command.
    command = 'printf %s ' + shlex.quote(payload) + ' | ' + shlex.join([
        '/usr/bin/sudo', '-n', '--', worker.config.management_helper])
    if op.args['action'] == 'shutdown':
        try:
            process = await asyncio.create_subprocess_exec('/bin/sh','-c',command,
                stdin=asyncio.subprocess.DEVNULL,stdout=asyncio.subprocess.DEVNULL,stderr=asyncio.subprocess.DEVNULL)
        except OSError as exc:
            worker.draining = False
            raise RemoteError('shutdown_not_started', 'Management launcher could not start') from exc
        code = await process.wait()
        if code:
            # Scheduling may have succeeded before journal/receipt delivery
            # failed. Keep admission closed until the outcome is reconciled.
            raise RemoteError('shutdown_unconfirmed', 'Management helper did not confirm shutdown; query the original operation', effect='unknown')
        worker._finish(op, {'status':'accepted','operation_id':op.operation_id,'runtime_epoch':worker.epoch,
                           'shutdown_initiated': True, 'power_state':'unconfirmed',
                           'shutdown_schedule': {'scheduler': 'systemd', 'delay_ms': 2000}})
        return
    if op.args.get('stdin') is not None:
        command = 'exec ' + shlex.join(['/usr/bin/sudo', '-n', '--', worker.config.management_helper])
    result = await worker._native('run_limited_authorized_with_stdin' if op.args.get('stdin') is not None else 'run_limited_authorized',
        '/bin/sh', command, '', False,
        op.args.get('wait_ms',300000),op.args.get('timeout_ms') or 0,0,worker.config.output_limit,
        *((payload,) if op.args.get('stdin') is not None else ()))
    worker.native_owners[result['output_id']] = op.operation_id
    snapshot = worker._snapshot(result)
    if result['output_id'] in worker.events:
        worker.events[result['output_id']]['result']['execution_id'] = op.operation_id
    worker._finish(op,snapshot)


async def management_status(worker, operation=None):
    import json
    if not trusted_executable(worker.config.management_helper):
        return {'ok':False,'reason':'protected_helper_missing'}
    request = {'mode':'status'} if operation is None else {
        'mode':'query','runtime_epoch':worker.epoch,'operation_id':operation}
    try:
        process = await asyncio.create_subprocess_exec('/usr/bin/sudo','-n','--',worker.config.management_helper,
            stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.DEVNULL)
        try:
            process.stdin.write(base64.b64encode(canonical(request)))
            await process.stdin.drain(); process.stdin.close()
            async with asyncio.timeout(5):
                raw = await process.stdout.read(8193)
                if len(raw)>8192:
                    raise ValueError('Invalid helper status size')
                code = await process.wait()
            if code: return {'ok':False,'reason':'sudoers_or_helper_unavailable'}
            return json.loads(raw)
        finally:
            if process.returncode is None:
                process.kill(); await process.wait()
    except (OSError,ValueError,TimeoutError):
        return {'ok':False,'reason':'helper_status_unavailable'}
