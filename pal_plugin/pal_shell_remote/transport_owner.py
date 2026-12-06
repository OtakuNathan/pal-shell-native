"""Asyncio call/close adapter over the native Slot generation owner."""
import asyncio
from .admission import RequestAdmission
from pal_shell_worker.protocol import RemoteError


class _Capability:
    __slots__ = ('owner', 'identity')
    def __init__(self, owner, identity):
        self.owner, self.identity = owner, identity


class TransportOwner:
    def __init__(self, *, drain_timeout=5):
        import _pal_shell_host as native
        if getattr(native, 'SLOT_TRANSPORT_VERSION', 0) != 1:
            raise RemoteError('native_incompatible', 'Hub requires matching native Slot transport owners')
        self.native = native.SlotTransport()
        self._serial = RequestAdmission(1, 2**64 - 1, timeout=None)
        self.drain_timeout = drain_timeout
        self.close_error = ''
        self._close_task = None
        self._quiesced = None

    def guard(self):
        return self._serial.permit()

    @property
    def connection(self):
        return self.native.connection

    @property
    def generation(self):
        return self.native.generation

    @property
    def detached(self):
        return self.native.detached

    def detach(self):
        self.native.detach()

    def publish(self, connection):
        try:
            self.native.publish(connection)
        except RuntimeError as exc:
            raise RemoteError('backend_unavailable' if self.detached else 'transport_quarantined', str(exc)) from exc
        self._close_task = None
        self._quiesced = None
        self.close_error = ''

    def acquire(self):
        try:
            identity = self.native.acquire(asyncio.current_task())
        except RuntimeError as exc:
            raise RemoteError('transport_unavailable', 'Transport admission changed before sending the request') from exc
        try:
            return _Capability(self.native, identity)
        except BaseException:
            self.native.release(*identity, True)
            raise

    def _identity(self, capability):
        if capability.owner is not self.native:
            raise ValueError('capability belongs to another Slot transport')
        return capability.identity

    async def call(self, capability, method, params):
        identity = self._identity(capability)
        connection = self.native.begin(*identity)
        try:
            # Connection decodes detached MessagePack values at the wire boundary.
            return await connection.request(method, params,
                timeout_ms=max(35000, int(params.get('wait_ms') or 0) + 5000))
        finally:
            if not self.native.end(*identity):
                raise RuntimeError('native transport call was not active')
            if self._quiesced is not None and not self._quiesced.done() and not self.native.inflight(identity[1]):
                self._quiesced.set_result(None)

    def _interrupt(self):
        try:
            loop = asyncio.get_running_loop()
            for task in self.native.interrupts():
                loop.call_soon_threadsafe(task.cancel)
        except BaseException as exc:
            # An interrupt failure never grants permission to close a live call.
            # The close task still requires quiescence, or retains quarantine.
            self.close_error = f'{type(exc).__name__}: {exc}'

    def _start_close(self, generation):
        coroutine = None
        try:
            self._quiesced = asyncio.get_running_loop().create_future()
            coroutine = self._finish_close(generation)
            self._close_task = asyncio.create_task(coroutine)
        except BaseException:
            if coroutine is not None:
                coroutine.close()
            self.native.settle(generation, False)
            raise

    async def _finish_close(self, generation):
        try:
            if self.native.inflight(generation):
                await asyncio.wait_for(asyncio.shield(self._quiesced), self.drain_timeout)
            connection = self.native.start_close(generation)
            await connection.close()
        except BaseException as exc:
            self.close_error = f'{type(exc).__name__}: {exc}'
            self.native.settle(generation, False)
        else:
            if not self.native.settle(generation, True):
                raise RuntimeError('native transport close receipt was rejected')

    async def release(self, capability, *, reuse):
        identity = self._identity(capability)
        decision = self.native.release(*identity, reuse)
        if decision == 2:
            self._start_close(identity[1])
        self._interrupt()
        if decision == 2:
            await asyncio.shield(self._close_task)

    async def revoke(self):
        generation = self.generation
        if self.native.force(generation):
            self._start_close(generation)
            self._interrupt()
        if self._close_task is not None:
            await asyncio.shield(self._close_task)
        return self.native.state == 'Closed'
