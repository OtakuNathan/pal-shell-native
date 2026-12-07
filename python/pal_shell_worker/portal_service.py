"""Host presentation for the matched FF/Lease/Portal service endpoints."""
import asyncio
import socket
import _pal_shell_service as native
from .async_reply import Reply
from .protocol import RemoteError, encode, decode
from . import PROTOCOL_VERSION

if getattr(native, 'SERVICE_VERSION', 0) != 2 or getattr(native, 'PROTOCOL_VERSION', 0) != PROTOCOL_VERSION:
    raise ImportError('Install the matched native Portal plugin and worker kernel')


class OperationIndex:
    """Cold approval/file value facade over the worker's single native index."""
    def __init__(self, endpoint):
        self.native = endpoint

    def _call(self, action, operation='', generation=0, first='', second='', flag=False):
        valid, number, _, text = self.native.index(action, operation, generation, first, second, flag)
        if not valid:
            raise RuntimeError('Native worker operation identity is stale or closed')
        return number, text

    def count(self): return self._call(0)[0]
    def set_limit(self, limit): return bool(self._call(1, generation=limit)[0])
    def admit(self, operation, fingerprint): return self._call(2, operation, first=fingerprint)[0]
    def generation(self, operation): return self._call(3, operation)[0]
    def fingerprint(self, operation, generation): return self._call(4, operation, generation)[1]
    def state(self, operation, generation): return self._call(5, operation, generation)[1]
    def payload(self, operation, generation, error): return self._call(6, operation, generation, flag=error)[1]
    def prepare(self, operation, generation): return bool(self._call(7, operation, generation)[0])
    def commit(self, operation, generation): return bool(self._call(8, operation, generation)[0])
    def settle(self, operation, generation, result, error, failed): return bool(self._call(9, operation, generation, result, error, failed)[0])
    def replace_result(self, operation, generation, result): return bool(self._call(10, operation, generation, result)[0])
    def forget_unsubmitted(self, operation, generation): return bool(self._call(11, operation, generation)[0])


class HelperReservations:
    """Protected-output shares the native budget with ordinary executions."""
    def __init__(self, endpoint):
        self.native = endpoint

    def _call(self, action, operation=''):
        valid, number, aux, _ = self.native.helper_quota(action, operation)
        if not valid:
            raise RuntimeError('Native worker budget has retired')
        return number, aux

    def __len__(self): return self._call(0)[0]
    def available(self): return bool(self._call(1)[0])
    def reserved_bytes(self): return self._call(0)[1]
    def add(self, operation):
        if not self._call(2, operation)[0]:
            raise RemoteError('output_capacity', 'Release retained output before submitting')
    def discard(self, operation): self._call(3, operation)


class NativeLoop:
    """Drive the caller-owned native loop from its readiness descriptor."""
    def __init__(self, endpoint, consume):
        self.native = endpoint
        self.consume = consume
        self.loop = asyncio.get_running_loop()
        self.timer = None
        self.driving = False
        self.closed = False
        if endpoint.status():
            raise RemoteError('native_unavailable', 'Native service loop could not initialize')
        endpoint.drive()
        endpoint.drive()
        self.fd = endpoint.backend_fd()
        if self.fd < 0:
            endpoint.close_endpoint()
            raise RemoteError('native_unavailable', 'Native service readiness descriptor unavailable')
        self.loop.add_reader(self.fd, self.drive)
        self.drive()

    def drive(self):
        if self.closed or self.driving:
            return
        if self.timer is not None:
            self.timer.cancel()
            self.timer = None
        self.driving = True
        try:
            self.native.drive()
            for value in self.native.drain():
                self.consume(value)
            delay = self.native.timeout()
            if delay >= 0:
                self.timer = self.loop.call_later(delay / 1000, self.drive)
        finally:
            self.driving = False

    def close(self):
        if self.closed:
            return
        self.native.close_endpoint()
        for value in self.native.drain():
            self.consume(value)
        self.closed = True
        self.loop.remove_reader(self.fd)
        if self.timer is not None:
            self.timer.cancel()
            self.timer = None


class Connection:
    def __init__(self, path, *, client_id, private_key, worker_id, epoch=None, executor=None):
        self.path = str(path)
        self.client_id, self.key, self.worker_id = client_id, private_key, worker_id
        self.epoch = epoch
        self.socket = None
        self.native = None
        self.driver = None
        self._closed = False
        self.pending = {}  # Host wait associations; native owns request stamps/results.
        self.info = None
        self._close_task = None

    @property
    def closed(self):
        return self._closed or (self.native is not None and not self.native.connected())

    def _complete(self, value):
        identifier, payload, error, epoch, boundary = value
        reply = self.pending.get(identifier)
        if reply is None:
            return
        if error:
            reply.publish(RemoteError(error, 'Native service could not confirm the response', effect='unknown'), True)
        else:
            reply.publish((payload, epoch, boundary))

    async def _wait(self, identifier, timeout_ms):
        if not identifier:
            raise RemoteError('transport_capacity', 'Native service request was not admitted')
        reply = Reply()
        self.pending[identifier] = reply
        try:
            self.driver.drive()
            async with asyncio.timeout(timeout_ms / 1000):
                return await reply
        except TimeoutError as exc:
            self.native.cancel_request(identifier)
            self.driver.drive()
            raise RemoteError('transport_timeout', 'Native service response timed out', effect='unknown') from exc
        except asyncio.CancelledError:
            self.native.cancel_request(identifier)
            self.driver.drive()
            raise
        finally:
            self.pending.pop(identifier, None)

    async def connect(self):
        if self.closed:
            raise RemoteError('backend_unavailable', 'Connection has been retired')
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.setblocking(False)
        self.socket = sock
        try:
            async with asyncio.timeout(5):
                await asyncio.get_running_loop().sock_connect(sock, self.path)
            self.native = native.PortalPeer(sock.fileno(), self.epoch or '')
            self.driver = NativeLoop(self.native, self._complete)
            identifier = self.native.authenticate(self.worker_id, self.client_id, self.key.private_bytes_raw().hex())
            _, self.epoch, _ = await self._wait(identifier, 5000)
        except BaseException:
            await self.close()
            raise
        return self

    async def request(self, method, params=None, *, timeout_ms=35000):
        if self.closed or self.native is None:
            raise RemoteError('backend_unavailable', 'Native service connection is closed')
        values = {**(params or {}), 'runtime_epoch': self.epoch}
        boundary = method == 'metadata' or method.startswith('file_') or method in {'prepare_privileged', 'commit_privileged'}
        if method in {'session', 'observe'} and 0 < values.get('session_id', 0) < (1 << 40):
            boundary, method = True, 'privileged_' + method
        if method == 'output':
            token = native.proof_token(values.get('snapshot'))
            if token and not token.startswith('n:'):
                boundary, method = True, 'privileged_output'
        if method in {'read', 'release'} and not str(values.get('output_id', '')).startswith('n:'):
            boundary, method = True, 'privileged_' + method
        try:
            projection, request = native.prepare_boundary(method, encode(values)) if boundary else native.prepare(method, values)
            if method == 'query':
                _, other = native.prepare_boundary('owned_query', encode(values))
                identifier = self.native.lookup_owners(request, other)
            else:
                identifier = self.native.submit(request)
            payload, _, boundary_result = await self._wait(identifier, timeout_ms)
            response = decode(native.parse_boundary(payload)) if projection == 'boundary' or boundary_result else native.parse(projection, payload)
        except RemoteError:
            raise
        except (ValueError, TypeError) as exc:
            raise RemoteError(getattr(exc, 'code', 'invalid_request'), str(exc)) from exc
        except RuntimeError as exc:
            raise RemoteError('invalid_response', str(exc), effect='unknown') from exc
        if not response.get('ok'):
            error = response['error']
            raise RemoteError(error['code'], error['message'], effect=error.get('effect', 'unknown'), operation_id=error.get('operation_id', ''))
        result = response['result']
        if projection == 'read_session':
            result = {'operation_id': values.get('operation_id', ''), 'state': 'complete' if result else 'pending', 'result': result or None, 'error': None}
        if method == 'metadata':
            self.info = result
        return result

    async def close(self):
        if self._close_task is None:
            self._closed = True
            self._close_task = asyncio.create_task(self._finish_close())
        await asyncio.shield(self._close_task)

    async def _finish_close(self):
        if self.driver is None and self.socket is None:
            return
        if self.driver is not None:
            self.driver.close()
        if self.socket is not None:
            self.socket.close()
        self.driver = None
        self.socket = None
        for reply in tuple(self.pending.values()):
            reply.publish(RemoteError('transport_lost', 'Native service connection closed', effect='unknown'), True)


class Server:
    def __init__(self, worker):
        self.owner = worker
        config = worker.config
        self.native = native.PortalServer(worker.epoch, worker.snapshot_key.hex(), '', config.worker_id, config.client_id,
            config.client_public_key, config.output_limit, config.retained_limit, config.operation_limit)
        if not self.native.ready():
            self.native.close_endpoint()
            raise RemoteError('native_unavailable', 'Native worker could not initialize')
        self.tasks = set()
        self.closing = False
        self.native.set_shell(config.shell)
        self.driver = NativeLoop(self.native, self._boundary)

    def accept(self, sock):
        try:
            if not self.closing:
                self.native.accept(sock.fileno())
                self.driver.drive()
        finally:
            sock.close()

    def _boundary(self, request):
        async def invoke():
            identifier, method, payload = request
            try:
                if self.closing:
                    raise RemoteError('worker_closed', 'Worker is closing')
                if method.startswith('privileged_'):
                    method = method.removeprefix('privileged_')
                elif method == 'owned_query':
                    method = 'query'
                values = decode(payload)
                if values.pop('runtime_epoch', None) != self.owner.epoch:
                    raise RemoteError('runtime_changed', 'Worker epoch changed', effect='unknown')
                if method in {"consume_privileged", "consume_management"}:
                    from .privilege import consume_authentication
                    result = consume_authentication(self.owner, values, management=method == "consume_management")
                else:
                    result = await self.owner.handle(method, values)
                if method == 'metadata':
                    active, retained, reserved, draining = self.native.counts()
                    result.update(active_tasks=active + result['active_tasks'], retained_outputs=retained + result['retained_outputs'],
                                  reserved_bytes=reserved + result['reserved_bytes'], draining=draining or result['draining'])
                response = {'ok': True, 'result': result}
            except RemoteError as exc:
                response = {'ok': False, 'error': exc.payload()}
            except asyncio.CancelledError:
                response = {'ok': False, 'error': RemoteError('operation_canceled', 'Boundary canceled', effect='unknown').payload()}
            except Exception:
                response = {'ok': False, 'error': RemoteError('boundary_failed', 'File/helper boundary did not confirm completion', effect='unknown').payload()}
            self.native.feedback(identifier, encode(response))
            self.driver.drive()
        task = asyncio.create_task(invoke())
        self.tasks.add(task)
        task.add_done_callback(self.tasks.discard)

    async def quiesce(self):
        self.closing = True
        self.native.set_draining(True)
        for task in tuple(self.tasks):
            task.cancel()
        await asyncio.gather(*tuple(self.tasks), return_exceptions=True)

    async def close(self):
        await self.quiesce()
        self.driver.close()
