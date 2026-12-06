"""Authenticated shell RPC client. Own sockets, never remote processes."""
from __future__ import annotations

import asyncio
from pathlib import Path
import socket

import _pal_shell_rpc as wire
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from . import PROTOCOL_VERSION
from .protocol import RemoteError, auth_message, decode, encode


class Connection:
    def __init__(self, path, *, client_id, private_key, worker_id, epoch=None, executor=None):
        from .transport import Executor
        if getattr(wire, 'CLIENT_REQUEST_VERSION', None) != 1:
            raise RemoteError('native_incompatible', 'Install matching native RPC client owner')
        self._requests = wire.ClientRequests()
        self.path = str(path)
        self.client_id, self.key, self.worker_id = client_id, private_key, worker_id
        self.epoch = epoch
        self.executor = executor or Executor()
        self.owns_executor = executor is None
        self.channel = None
        self.socket = None
        self._close_task = None

    @property
    def closed(self):
        return self._requests.closed

    @property
    def pending(self):
        return self._requests.pending()

    @property
    def sequence(self):
        return self._requests.sequence

    async def connect(self):
        from .transport import Channel
        if self.closed:
            raise RemoteError('backend_unavailable', 'Connection has been retired')
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.setblocking(False)
        self.socket = sock
        try:
            await asyncio.wait_for(asyncio.get_running_loop().sock_connect(sock, self.path), 5)
            self.channel = Channel(self.executor, sock)
            self.channel.on_response = self._response
            self.channel.on_frame = self._frame
            self.channel.on_closed = self._lost
            hello = await self._exchange('hello', {}, 5000, legacy=True)
            if hello.get('protocol_version') != PROTOCOL_VERSION:
                raise RemoteError('protocol_mismatch', 'Install matching protocol-v3 worker and client')
            if hello.get('worker_id') != self.worker_id:
                raise RemoteError('worker_identity_mismatch', 'Connected worker is not the configured identity')
            if self.epoch and hello.get('runtime_epoch') != self.epoch:
                raise RemoteError('runtime_changed', 'Worker Runtime changed; reconcile prior effects', effect='unknown')
            self.epoch = hello['runtime_epoch']
            signature = self.key.sign(auth_message(hello['nonce'], self.worker_id, self.epoch, self.client_id)).hex()
            await self._exchange('authenticate', {'client_id': self.client_id, 'signature': signature}, 5000, legacy=True)
        except BaseException:
            await self.close()
            raise
        return self

    def _response(self, identifier, frame, error):
        if self._requests.classify(identifier) != 0:
            return
        if error:
            effect = 'not_started' if 'before send' in error else 'unknown'
            self._requests.settle(identifier, RemoteError('transport_timeout' if 'timed out' in error else 'transport_lost', error, effect=effect), True)
            return
        try:
            self._requests.settle(identifier, decode(wire.response_payload(frame)))
        except (RuntimeError, ValueError) as exc:
            self._requests.settle(identifier, RemoteError('invalid_response', str(exc), effect='unknown'), True)

    def _frame(self, envelope):
        from .transport import Channel
        try:
            identifier, frame = Channel.parse_frame(envelope)
            state = self._requests.classify(identifier)
            if state == 2:  # Expired requests never receive another request's response.
                return
            if state == 3:
                raise RemoteError('invalid_response', 'Unexpected RPC request ID', effect='unknown')
            if state == 1:
                raise RemoteError('invalid_response', 'Duplicate RPC response', effect='unknown')
            self._requests.settle(identifier, decode(wire.response_payload(frame)))
        except RemoteError as exc:
            self._requests.fail_all(exc)
        except (RuntimeError, ValueError) as exc:
            self._requests.fail_all(RemoteError('invalid_response', str(exc), effect='unknown'))

    def _lost(self, error):
        self._requests.fail_all(RemoteError('transport_lost', error or 'RPC connection closed before confirmation', effect='unknown'))

    async def _exchange(self, method, params, timeout, *, legacy=False):
        channel = self.channel
        if self.closed or channel is None or channel.closed:
            raise RemoteError('backend_unavailable', 'RPC connection is closed')
        try:
            identifier, generation, future = self._requests.begin(asyncio.get_running_loop(), legacy)
        except RuntimeError as exc:
            raise RemoteError('transport_capacity', str(exc)) from exc
        try:
            channel.request(identifier, wire.pack(encode({'method': method, 'params': params})), timeout)
            try:
                response = await future
            except asyncio.CancelledError:
                channel.cancel(identifier)
                raise
            if not response.get('ok'):
                error = response['error']
                raise RemoteError(error['code'], error['message'], effect=error.get('effect', 'unknown'), operation_id=error.get('operation_id', ''))
            return response['result']
        finally:
            self._requests.finish(identifier, generation)

    async def request(self, method, params=None, *, timeout_ms=35000):
        return await self._exchange(method, {**(params or {}), 'runtime_epoch': self.epoch}, timeout_ms)

    async def _finish_close(self):
        if self.channel:
            await self.channel.close()
            self.channel = None
        elif self.socket:
            self.socket.close()
        self._lost('RPC connection closed before confirmation')
        if self.owns_executor:
            await self.executor.close()

    async def close(self):
        self._requests.retire()
        if self._close_task is None:
            self._close_task = asyncio.create_task(self._finish_close())
        await asyncio.shield(self._close_task)


def load_private_key(path):
    path = Path(path)
    import os
    if path.is_symlink() or path.stat().st_uid != os.getuid() or path.stat().st_mode & 0o077:
        raise ValueError('Client identity file must be private to its owner')
    return Ed25519PrivateKey.from_private_bytes(bytes.fromhex(path.read_text().strip()))
