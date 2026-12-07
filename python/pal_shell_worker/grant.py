"""Single-use protected grant receipt through the matched Portal transport.

The helper process uses this cold synchronous boundary. Grant verification and
consumption remain in the original protected authority; this never authenticates
an ordinary execution connection.
"""
import asyncio
import socket
from .protocol import encode, decode


def consume_grant(path, approval, signature, *, management=False):
    async def invoke():
        from .portal_service import Connection, NativeLoop, native
        connection = Connection(path, client_id='', private_key=None, worker_id='')
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.setblocking(False)
        connection.socket = sock
        try:
            async with asyncio.timeout(5):
                await asyncio.get_running_loop().sock_connect(sock, str(path))
            connection.native = native.PortalPeer(sock.fileno(), '')
            connection.driver = NativeLoop(connection.native, connection._complete)
            method = 'consume_management' if management else 'consume_privileged'
            _, request = native.prepare_grant(method, encode({'approval': approval, 'signature': signature,
                'runtime_epoch': approval['runtime_epoch']}))
            payload, _, _ = await connection._wait(connection.native.submit(request), 5000)
            return decode(native.parse_grant(payload))
        finally:
            await connection.close()
    return asyncio.run(invoke())
