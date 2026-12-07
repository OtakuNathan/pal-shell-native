"""Bounded RPC envelopes over a caller-owned native libuv loop."""
import asyncio
from collections import deque
import struct
import socket
import _pal_shell_rpc as wire
from .protocol import RemoteError, MAX_FRAME
from .async_reply import Reply


class Executor:
    def __init__(self):
        self.native = wire.loop_new()
        self.closed = False
        self._close_task = None

    async def close(self):
        if self._close_task is None:
            self.closed = True
            self._close_task = asyncio.create_task(asyncio.to_thread(wire.loop_close, self.native))
        await asyncio.shield(self._close_task)


class Channel:
    def __init__(self, executor, sock, *, accepted=None):
        self.loop = asyncio.get_running_loop()
        self.executor, self.socket = executor, sock
        if hasattr(socket, "SO_NOSIGPIPE"):
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_NOSIGPIPE, 1)
        self._inbox = deque()
        self._waiter = None
        self._inbox_limit = 33
        self.closed = False
        self.error = ''
        self._close_task = None
        self.on_response = None
        self.on_frame = None
        self.on_closed = None
        self.accepted = accepted
        self.stopped = Reply()
        self.native = wire.channel_open(executor.native, sock.fileno(), self._event, accepted is not None)

    def _event(self, kind, data, error):
        self.loop.call_soon_threadsafe(self._deliver, kind, data, error)

    def _deliver(self, kind, data, error):
        if kind == 'accepted':
            sock = socket.socket(fileno=struct.unpack('!Q', data)[0])
            sock.setblocking(False)
            if self.closed or self.executor.closed:
                sock.close()
            else:
                self.accepted(sock)
        elif kind == 'closed':
            self.closed = True
            self.error = error
            self.stopped.publish(None)
            waiter = self._waiter
            self._waiter = None
            if waiter is not None:
                waiter.publish(None)
            if self.on_closed:
                self.on_closed(error)
        elif kind == 'response':
            if self.on_response:
                self.on_response(struct.unpack('!Q', data[:8])[0], data[8:], error)
        elif not self.closed:
            if self.on_frame:
                self.on_frame(data)
            elif self._waiter is not None and self._waiter.pending:
                waiter = self._waiter
                self._waiter = None
                waiter.publish(data)
            elif len(self._inbox) >= self._inbox_limit:
                wire.channel_close(self.native)
            else:
                self._inbox.append(data)

    def request(self, identifier, payload, timeout):
        if self.closed or self.executor.closed:
            raise RemoteError('transport_closed', 'RPC channel is closed')
        try:
            wire.channel_request(self.native, identifier, payload, timeout)
        except RuntimeError as exc:
            raise RemoteError('transport_capacity', str(exc)) from exc

    def cancel(self, identifier):
        if not self.closed:
            wire.channel_cancel(self.native, identifier)

    def send(self, request_id, payload):
        if self.closed or self.executor.closed:
            raise RemoteError('transport_closed', 'RPC channel is closed')
        frame = struct.pack('!Q', request_id) + payload if request_id else payload
        if len(frame) > MAX_FRAME:
            raise RemoteError('frame_limit', 'RPC envelope exceeds frame limit')
        try:
            wire.channel_send(self.native, frame)
        except RuntimeError as exc:
            raise RemoteError('transport_capacity', str(exc)) from exc

    async def receive(self):
        if self._inbox:
            return self.parse_frame(self._inbox.popleft())
        if self.closed:
            raise RemoteError('transport_lost', self.error, effect='unknown')
        if self._waiter is not None:
            raise RuntimeError('RPC channel permits one receive consumer')
        waiter = Reply()
        self._waiter = waiter
        try:
            frame = await waiter
        finally:
            if self._waiter is waiter:
                self._waiter = None
            if waiter.pending:
                waiter.retire()
        if frame is None:
            raise RemoteError('transport_lost', self.error, effect='unknown')
        return self.parse_frame(frame)

    @staticmethod
    def parse_frame(frame):
        # Only hello/authentication and the Mac askpass one-shot use legacy frames.
        if frame[:4] in (b'DRPC', b'DRPR'):
            return 0, frame
        if len(frame) < 9:
            raise RemoteError('invalid_frame', 'RPC request ID is missing', effect='unknown')
        identifier = struct.unpack('!Q', frame[:8])[0]
        if not identifier:
            raise RemoteError('invalid_frame', 'RPC request ID must be nonzero', effect='unknown')
        return identifier, frame[8:]

    async def _finish_close(self):
        if not self.closed and not self.executor.closed:
            wire.channel_close(self.native)
        await self.stopped
        self.socket.close()
        self.native = None

    async def close(self):
        if self._close_task is None:
            self._close_task = asyncio.create_task(self._finish_close())
        await asyncio.shield(self._close_task)


class Listener:
    """Accept and connected socket I/O share the native RPC executor."""
    def __init__(self, executor, sock, connected):
        self.sockets = [sock]
        self.closing = False
        self.task = None
        def accepted(client):
            if self.closing:
                client.close()
            else:
                connected(client)
        self.channel = Channel(executor, sock, accepted=accepted)

    def close(self):
        if not self.closing:
            self.closing = True
            self.task = asyncio.create_task(self.channel.close())

    async def wait_closed(self):
        if self.task:
            await self.task
