"""Host callback adapter for native FF recovery; no retry policy lives here."""
import asyncio
from dataclasses import dataclass, field

from pal_shell_contracts import RemoteFailure
from .host_owners import load_host
from .observation_ledger import _checked
from .recovery import PERMANENT, LOGGER


@dataclass
class _Call:
    operation: object
    finished: object
    propagate: bool = False
    done: asyncio.Event = field(default_factory=asyncio.Event)
    task: object = None
    worker: object = None
    cancel_sent: bool = False
    accepted: bool = False
    error: BaseException | None = None
    outcome: int = 0
    value: object = None


class HostRecovery:
    def __init__(self, *, delay_unit=1000, native=None, binding=None):
        module = binding if binding is not None else load_host()
        if getattr(module, 'HOST_RECOVERY_VERSION', 0) != 3:
            raise ImportError('matching native host recovery required')
        self.native = module.HostRecovery(delay_unit) if native is None else native
        if self.native.status():
            raise RuntimeError('native host recovery initialization failed')
        self.calls = {}  # Owning callback/task associations, keyed by native stamps.
        self.timer = None
        self.driving = False
        self.closed = False
        self._closing = None

    def start(self, key, identity, terminal, operation, finished, *, propagate=False, maximum=5, scope=''):
        return self._adopt(self.native.start(key, identity, terminal, maximum, scope), operation, finished, propagate=propagate)

    def start_poll(self, key, operation, finished):
        reply = self.native.start_poll(key)
        async def invoke():
            _, ticket, _, attempt, _ = _checked(self.native.inspect(reply[1]))
            return await operation(ticket, attempt)
        return self._adopt(reply, invoke, finished)

    def current(self, ticket, attempt):
        return _checked(self.native.current(ticket, attempt), accepted=(2, 7)) == 0

    def stop(self):
        self.closed = True
        _checked(self.native.close())
        self._drive()

    def cancel_scope(self, scope):
        _checked(self.native.cancel_scope(scope))
        self._drive()

    @property
    def has_work(self):
        count = self.native.active()
        if count < 0:
            raise RuntimeError('native host recovery inventory queried from a foreign owner')
        return bool(count)

    def park(self, ready):
        return self._adopt(self.native.park(ready), None, lambda *_: None)

    def signal(self, ready):
        _checked(self.native.signal(ready))
        self._drive()

    def _adopt(self, reply, operation, finished, *, propagate=False):
        installed = False
        try:
            code, ticket, *_ = _checked(reply)
            if ticket in self.calls:
                installed = True
                return self.calls[ticket].task
            call = _Call(operation, finished, propagate)
            self.calls[ticket] = call

            async def join():
                cancelled = False
                try:
                    while not call.done.is_set():
                        try:
                            await call.done.wait()
                        except asyncio.CancelledError:
                            cancelled = True
                            _checked(self.native.cancel(ticket), accepted=(2,))
                            self._drive()
                    if cancelled or call.outcome == 3:
                        raise asyncio.CancelledError
                    if call.propagate and call.outcome:
                        if call.error is not None:
                            raise call.error
                        raise RuntimeError('native host recovery could not complete the host callback')
                    return call.value
                finally:
                    if call.done.is_set() and ticket in self.calls:
                        self._finish(ticket, call)

            join_coroutine = join()
            try:
                call.task = asyncio.create_task(join_coroutine)
            except BaseException:
                join_coroutine.close()
                raise
            def unstarted_join(task):
                if task.cancelled() and ticket in self.calls:
                    _checked(self.native.cancel(ticket), accepted=(2,))
                    self._drive()
                    if call.done.is_set() and ticket in self.calls:
                        self._finish(ticket, call)
            call.task.add_done_callback(unstarted_join)
            installed = True
            try:
                self._drive()
            except BaseException:
                # The caller has not received its host task association. Roll
                # back startup without running its business completion hook.
                call.finished = lambda *_: None
                _checked(self.native.cancel(ticket), accepted=(2,))
                self._drive()
                raise
            return call.task
        finally:
            if not installed and reply[0] == 0:
                failed = self.calls.pop(reply[1], None)
                if failed is not None and failed.task is not None:
                    failed.task.cancel()
                _checked(self.native.abandon(reply[1]), accepted=(2,))

    def _finish(self, ticket, call):
        try:
            call.finished(call.outcome, call.error, call.value)
        finally:
            self.calls.pop(ticket, None)
            _checked(self.native.retire(ticket), accepted=(2,))
            self._drive()

    async def run(self, operation, *, stage, identity, discard=None):
        # Empty key requests a fresh native stamp, independently of every ACK
        # key or concurrent read with the same diagnostic identity.
        returned = None
        async def invoke():
            nonlocal returned
            value = await operation()
            returned = value
            return value
        try:
            return await self.start('', str(identity), False, invoke, lambda *_: None, propagate=True)
        except BaseException as error:
            if discard is not None and returned is not None:
                discard(returned)
            if isinstance(error, Exception):
                LOGGER.warning('shell recovery exhausted stage=%s identity=%s error=%s', stage, identity, type(error).__name__)
            raise

    async def _invoke(self, ticket, attempt, call, gate):
        outcome = 0
        try:
            await gate.wait()
            if call.task.cancelling():
                _checked(self.native.cancel(ticket), accepted=(2,))
                raise asyncio.CancelledError
            call.value = await call.operation()
            call.error = None
        except asyncio.CancelledError as exc:
            outcome, call.error = 3, exc
        except Exception as exc:
            call.error = exc
            permanent = isinstance(exc, (ValueError, TypeError)) or (isinstance(exc, RemoteFailure) and exc.code in PERMANENT)
            outcome = 2 if permanent else 1
        finally:
            call.worker = None
            if call.accepted:
                _checked(self.native.feedback(ticket, attempt, outcome))
            self._drive()

    def _drive(self):
        if self.driving:
            return
        self.driving = True
        try:
            if self.timer is not None:
                self.timer.cancel()
                self.timer = None
            _checked(self.native.drive())
            for ticket, call in tuple(self.calls.items()):
                _, _, stage, attempt, outcome = _checked(self.native.inspect(ticket))
                if stage == 1 and call.worker is None:
                    gate = asyncio.Event()
                    call.accepted = False
                    coroutine = self._invoke(ticket, attempt + 1, call, gate)
                    worker = None
                    try:
                        worker = call.worker = asyncio.create_task(coroutine)
                        call.cancel_sent = False
                        def unstarted_worker(task, ticket=ticket, attempt=attempt + 1, call=call):
                            if call.worker is task:
                                call.worker = None
                                if call.accepted:
                                    _checked(self.native.feedback(ticket, attempt, 3))
                                self._drive()
                        call.worker.add_done_callback(unstarted_worker)
                        _checked(self.native.accept(ticket))
                        call.accepted = True
                        gate.set()
                    except BaseException:
                        if worker is None:
                            coroutine.close()
                        else:
                            call.cancel_sent = True
                            worker.cancel()
                        _checked(self.native.cancel(ticket), accepted=(2,))
                        raise
                elif stage == 4 and call.worker is not None and not call.cancel_sent:
                    call.cancel_sent = True
                    call.worker.cancel()  # Requested by FF; feedback drains the accepted host callback.
                elif stage == 6:
                    call.outcome = outcome
                    call.done.set()
                    if call.task.cancelled():
                        self._finish(ticket, call)
            delay = self.native.timeout()
            if delay >= 0:
                loop = asyncio.get_running_loop()
                self.timer = loop.call_later(delay / 1000, self._drive)
        finally:
            self.driving = False

    def wake(self):
        for ticket in tuple(self.calls):
            _checked(self.native.wake(ticket), accepted=(2,))
        self._drive()

    def close_idle(self):
        if self.has_work:
            raise RuntimeError('host callbacks must join before idle closure')
        self.closed = True
        _checked(self.native.close())
        self._drive()
        if self.native.pending():
            raise RuntimeError('idle host recovery did not join its readiness waiters')
        _checked(self.native.shutdown())
        if self.timer is not None:
            self.timer.cancel()
            self.timer = None

    async def close(self):
        if self._closing is None:
            self.stop()
            self._closing = asyncio.create_task(self._close())
        cancelled = False
        while not self._closing.done():
            try:
                await asyncio.shield(self._closing)
            except asyncio.CancelledError:
                cancelled = True
        self._closing.result()
        if cancelled:
            raise asyncio.CancelledError

    async def _close(self):
        self.stop()
        calls = tuple(self.calls.values())
        await asyncio.gather(*(call.done.wait() for call in calls))
        await asyncio.gather(*(call.task for call in calls), return_exceptions=True)
        if self.timer is not None:
            self.timer.cancel()
            self.timer = None
        if self.native.pending():
            raise RuntimeError('native host recovery did not join its accepted callbacks')
        _checked(self.native.shutdown())
