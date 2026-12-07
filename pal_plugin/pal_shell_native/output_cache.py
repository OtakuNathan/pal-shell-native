"""RPC and await adapter for the native FF-owned output cache."""
import asyncio
import json
from uuid import uuid4

from pal_shell_contracts import RemoteFailure
from .host_owners import load_host
from .host_recovery import HostRecovery
from .observation_ledger import _checked
from .recovery import LOGGER


def _admission(reply):
    if reply[0] == 5:
        raise RemoteFailure('output_capacity', 'Local output cache full; deliver or release retained output', effect='applied')
    _checked(reply)
    return reply


class OutputCache(HostRecovery):
    def __init__(self, directory, *, binding=None):
        module = binding if binding is not None else load_host()
        if getattr(module, 'OUTPUT_CACHE_VERSION', 0) != 2:
            raise ImportError('matching native output cache required')
        self.io_events = {}
        self._remote_tasks = set()
        self._local_reads = 0
        self.closing = False
        self.reader = None
        super().__init__(native=module.OutputCache(str(directory)), binding=module)
        descriptor = self.native.backend_fd()
        if descriptor < 0:
            super().close_idle()
            raise RuntimeError('native output cache requires an async libuv backend notification')
        self.reader = descriptor
        try:
            asyncio.get_running_loop().add_reader(descriptor, self._drive)
        except BaseException:
            self.reader = None
            super().close_idle()
            raise

    @property
    def retained(self):
        count = self.native.cache_count()
        if count < 0:
            raise RuntimeError('output cache inventory queried from a foreign owner')
        return count

    @property
    def has_work(self):
        return super().has_work or bool(self.retained) or bool(self.native.io_pending())

    @property
    def has_remote_work(self):
        return bool(self._remote_tasks) or self.retained > self._local_reads

    def _track_remote(self, task):
        if task is not None and not task.done():
            self._remote_tasks.add(task)
            task.add_done_callback(self._remote_tasks.discard)
        return task

    @staticmethod
    def _key(ticket):
        return 'worker', ticket.target, ticket.epoch, ticket.output_id

    @staticmethod
    def _serial(key):
        return json.dumps(key, separators=(',', ':'))

    def _drive(self):
        super()._drive()
        for ticket, event in tuple(self.io_events.items()):
            reply = _checked(self.native.cache_inspect(ticket), accepted=(2,))
            if reply[0] == 2 or reply[2] != 0:
                event.set()

    async def _ready(self, ticket, event):
        # Register first, then recheck; the backend descriptor wakes the existing
        # callback loop after physical I/O. No timer polls worker completion.
        event.clear()
        reply = _checked(self.native.cache_inspect(ticket))
        if reply[2] != 0:
            return reply
        self._drive()
        await event.wait()
        return _checked(self.native.cache_inspect(ticket))

    async def _consume(self, reply, *, rpc=None, snapshot=None, consumer=None):
        ticket = _admission(reply)[1]
        if not ticket:
            return None
        installed = False
        try:
            event = asyncio.Event()
            self.io_events[ticket] = event
            installed = True
            while True:
                _, _, stage, stream, offset, length, total, error = await self._ready(ticket, event)
                if stage == 3:
                    code, error, out_path, err_path, out_bytes, err_bytes = _checked(self.native.cache_result(ticket))
                    if error:
                        raise OSError(-error, self._error(error))
                    if consumer is not None:
                        _checked(self.native.cache_use(ticket))
                        return await consumer((out_path, err_path), (out_bytes, err_bytes))
                    return (out_path, err_path), (out_bytes, err_bytes)
                if stage == 1:
                    if rpc is None:
                        raise RuntimeError('cleanup offered an unexpected RPC')
                    _checked(self.native.cache_accept(ticket))
                    chunk = await rpc({'snapshot': snapshot, 'stream': ('stdout', 'stderr')[stream],
                        'offset': offset, 'length': length})
                    try:
                        code = self.native.cache_chunk(ticket, chunk['data'], chunk.get('offset', offset), chunk.get('total', total))
                    except (TypeError, ValueError, KeyError) as exc:
                        raise RemoteFailure('invalid_output', 'Remote output violated snapshot bounds', effect='applied') from exc
                    if code == 1:
                        raise RemoteFailure('invalid_output', 'Remote output violated snapshot bounds', effect='applied')
                    _checked(code)
        finally:
            if not installed:
                _checked(self.native.cache_abandon(ticket))
                self._drive()
            else:
                # The RPC has returned before this feedback. FF cancellation
                # requests the physical worker to stop, then waits for its join.
                # This callback has returned, including its mandatory worker
                # joins. Cancellation alone could not retire an accepted use.
                _checked(self.native.cache_used(ticket))
                _checked(self.native.cache_cancel(ticket))
                _checked(self.native.cache_returned(ticket))
                while _checked(self.native.cache_inspect(ticket))[2] != 3:
                    try:
                        await self._ready(ticket, event)
                    except asyncio.CancelledError:
                        _checked(self.native.cache_cancel(ticket))
                _checked(self.native.cache_retire(ticket))
                self.io_events.pop(ticket, None)

    def _error(self, error):
        return self.native.cache_error(error)

    async def materialize(self, ticket, event, rpc, *, load_output, consumer=None):
        if self.closing:
            raise RuntimeError('output cache is closing')
        key = self._key(ticket)
        captured = dict(event)
        async def consume(paths, data):
            result = dict(captured)
            for stream, path, raw in zip(('stdout', 'stderr'), paths, data):
                result[stream + '_path'] = path
                if load_output:
                    result[stream + '_bytes'] = raw
                    result[stream] = raw.decode('utf-8', errors='replace')
            return await consumer(result) if consumer is not None else result
        async def operation():
            reply = self.native.cache_begin(*key[1:], captured.get('stdout_total', 0), captured.get('stderr_total', 0), load_output)
            return await self._consume(reply, rpc=rpc, snapshot=captured['snapshot'], consumer=consume)
        task = self._track_remote(self.start(self._serial(key), uuid4().hex, False, operation, lambda *_: None,
            propagate=True, maximum=1, scope='cache-read'))
        return await task

    @staticmethod
    def _local_key(event):
        return 'local', 0, event['runtime_epoch'], json.dumps(event['output_id'], separators=(',', ':'))

    async def materialize_local(self, event, *, load_output, consumer=None):
        captured = dict(event)
        key = self._local_key(captured)
        async def consume(paths, data):
            result = dict(captured)
            for stream, path, raw in zip(('stdout', 'stderr'), paths, data):
                result[stream + '_path'] = path
                if load_output or stream + '_bytes' in captured:
                    result[stream + '_bytes'] = raw
                    result[stream] = raw.decode('utf-8', errors='replace')
            return await consumer(result) if consumer is not None else result
        async def operation():
            reply = self.native.cache_local_begin(key[2], key[3], captured, load_output)
            return await self._consume(reply, consumer=consume)
        self._local_reads += 1
        try:
            return await self.start(self._serial(key), uuid4().hex, False, operation, lambda *_: None,
                propagate=True, maximum=1, scope='cache-read')
        finally:
            self._local_reads -= 1

    async def read_range(self, path, offset, length):
        result = await self.materialize_local(dict(runtime_epoch='snapshot-range', output_id=path,
            stdout_path=path, stdout_offset=offset, stdout_total=length, stderr_total=0), load_output=True)
        return result['stdout_bytes']

    def forget(self, ticket):
        return self._forget(self._key(ticket))

    def _forget(self, key):
        if self.closing:
            return None
        async def operation():
            await self._consume(self.native.cache_forget(*key[1:], False))
        def finished(outcome, error, value):
            if outcome:
                LOGGER.warning('shell native cache cleanup failed output=%s error=%s', key, type(error).__name__ if error else outcome)
        return self._track_remote(self.start(self._serial(key), 'cleanup', False, operation, finished, maximum=5, scope='cache-cleanup'))

    async def release(self, ticket, operation):
        # The native FF predecessor owns remote release admission too: an
        # accepted reader must return before its backend output may be freed.
        key = self._key(ticket)
        return await self._release(key, operation)

    async def release_local(self, event, operation):
        return await self._release(self._local_key(event), operation)

    async def _release(self, key, operation):
        async def released():
            receipt = [None]
            await operation()
            return receipt
        def finished(outcome, error, value):
            if outcome == 0 and key[0] == 'worker':
                value[0] = self._forget(key)
        task = self.start(self._serial(key), 'backend-release', False, released, finished,
            propagate=True, maximum=1, scope='cache-release')
        if key[0] == 'worker':
            self._track_remote(task)
        cleanup = await task
        if cleanup[0] is not None:
            await asyncio.shield(cleanup[0])

    def _remove_reader(self):
        if self.reader is not None:
            asyncio.get_running_loop().remove_reader(self.reader)
            self.reader = None

    def close_idle(self):
        if self.has_work:
            raise RuntimeError('native output cache still retains work')
        _checked(self.native.cache_stop())
        self.closing = True
        self._remove_reader()
        super().close_idle()

    async def close(self):
        if self.closed:
            await super().close()
            return
        _checked(self.native.cache_stop())
        self.closing = True
        self.cancel_scope('cache-read')
        await asyncio.gather(*(call.task for call in tuple(self.calls.values())), return_exceptions=True)
        async def cleanup():
            await self._consume(self.native.cache_forget(0, '', '', True))
        task = self.start('cache-shutdown', 'close', True, cleanup, lambda *_: None,
            propagate=True, maximum=5, scope='cache-cleanup')
        cancelled = False
        try:
            while not task.done():
                try:
                    await asyncio.shield(task)
                except asyncio.CancelledError:
                    cancelled = True
            task.result()
        finally:
            self._remove_reader()
            await super().close()
        if cancelled:
            raise asyncio.CancelledError
