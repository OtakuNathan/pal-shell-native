"""Presentation of a native retained result through an OS wake descriptor.

FF owns the producing operation. Cancelling a socket wait never consumes its
result or cancels the producer. Callers explicitly cancel/join that operation.
The event loop's socket API is the sole scheduling boundary.
"""
import asyncio
import socket


class Reply:
    def __init__(self, binding):
        self._reader, self._writer = socket.socketpair()
        self._reader.setblocking(False)
        self._writer.setblocking(False)
        self._slot = binding.RetainedReply(self._writer)
        self._waiting = False

    @property
    def pending(self):
        return self._slot.pending

    def publish(self, value, failed=False):
        return self._slot.publish(value, failed)

    def retire(self):
        return self._slot.retire()

    def read(self):
        return self._slot.read()

    async def wait(self):
        if self._waiting:
            raise RuntimeError('Native reply permits one presentation consumer')
        self._waiting = True
        try:
            while True:
                code, value = self._slot.read()
                if code == 1:
                    return value
                if code == 2:
                    raise asyncio.CancelledError
                if code == 3:
                    raise value
                if not await asyncio.get_running_loop().sock_recv(self._reader, 1):
                    raise RuntimeError('Native reply notification closed before completion')
        finally:
            self._waiting = False

    async def join(self):
        """Join an accepted producer even through repeated caller cancellation."""
        while True:
            try:
                return await self.wait()
            except asyncio.CancelledError:
                if self._slot.read()[0] in (2, 3):
                    raise

    def __await__(self):
        return self.wait().__await__()

    def __del__(self):
        for name in ('_reader', '_writer'):
            channel = getattr(self, name, None)
            if channel is not None:
                channel.close()

