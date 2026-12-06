"""Asyncio waiter adapter over native Slot request/permit ownership."""
import asyncio
from contextlib import asynccontextmanager
from pal_shell_worker.protocol import RemoteError


class _Scope:
    __slots__ = ('owner', 'token')
    def __init__(self, owner, token):
        self.owner, self.token = owner, token


class RequestAdmission:
    def __init__(self, capacity=32, queue_limit=128, timeout=30):
        import _pal_shell_host as native
        if getattr(native, 'SLOT_REQUEST_VERSION', 0) != 1:
            raise RemoteError('native_incompatible', 'Hub requires matching native Slot request owners')
        self.native = native.SlotRequests(capacity, queue_limit)
        self.timeout = timeout
        self._waiters = {}  # ABI Future references only; native owns order/state.

    @property
    def capacity(self):
        return self.native.capacity()

    @capacity.setter
    def capacity(self, value):
        self.native.set_capacity(value)

    @property
    def queue_limit(self):
        return self.native.queue_limit()

    @queue_limit.setter
    def queue_limit(self, value):
        self.native.set_queue_limit(value)

    @property
    def active(self):
        return self.native.active()

    @property
    def closed(self):
        return self.native.closed()

    @property
    def waiters(self):
        return self.native.queued()

    def begin(self, operation='', *, guarded=False):
        result, token = self.native.begin(operation, guarded)
        if result == 1:
            raise RemoteError('target_busy', 'This operation request is still in flight; query its original ID',
                              effect='unknown', operation_id=operation)
        if result != 0:
            raise RemoteError('transport_capacity', 'Target request identities exhausted; no request was sent')
        try:
            return _Scope(self.native, token)
        except BaseException:
            self._wake(self.native.finish(token))
            raise

    def _token(self, scope):
        if scope.owner is not self.native:
            raise ValueError('request scope belongs to another Slot')
        return scope.token

    def claim_session(self, scope, epoch, session):
        return self.native.claim_session(self._token(scope), epoch or '', epoch is not None, session)

    def _wake(self, token):
        while token:
            future = self._waiters.get(token)
            if future is not None and not future.done():
                future.set_result(True)
                return
            token = self.native.cancel_permit(token)

    async def acquire(self, scope=None):
        own_scope = scope is None
        scope = self.begin() if own_scope else scope
        token = self._token(scope)
        touched = False
        try:
            decision = self.native.admit(token)
            touched = decision in (0, 1, 2)
            if decision == 2:
                raise RemoteError('backend_unavailable', 'Target admission is closed')
            if decision == 3:
                raise RemoteError('transport_capacity', 'Target request queue is full; no request was sent')
            if decision not in (0, 1):
                raise RuntimeError('invalid native request admission state')
            if decision == 1:
                future = asyncio.get_running_loop().create_future()
                self._waiters[token] = future
                if not await asyncio.wait_for(future, self.timeout):
                    raise RemoteError('backend_unavailable', 'Target detached while queued; no request was sent')
            if not self.native.acknowledge(token):
                raise RuntimeError('native request grant is no longer current')
            return scope
        except BaseException as exc:
            if touched:
                self._wake(self.native.cancel_permit(token))
            if own_scope:
                self._wake(self.native.finish(token))
            if isinstance(exc, TimeoutError):
                raise RemoteError('transport_queue_timeout', 'Target request queue wait expired; no request was sent') from exc
            raise
        finally:
            self._waiters.pop(token, None)

    def release(self, scope):
        self._wake(self.native.finish(self._token(scope)))

    def close(self):
        for token in self.native.close():
            future = self._waiters.get(token)
            if future is not None and not future.done():
                future.set_result(False)

    @asynccontextmanager
    async def permit(self, scope=None):
        own_scope = scope is None
        scope = self.begin() if own_scope else scope
        entered = False
        try:
            await self.acquire(scope)
            entered = True
            yield scope
        finally:
            if own_scope:
                self.release(scope)
            elif entered:
                self._wake(self.native.cancel_permit(self._token(scope)))
