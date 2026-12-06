"""Private local typed wire against a built worker; optional legacy trace oracle."""
from contextlib import contextmanager
from pathlib import Path
import runpy
import socket
import struct
import subprocess
import sys
import tempfile

wire = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'pal_plugin/pal_shell_native/local_wire.py'))
request, response = wire['request'], wire['response']


@contextmanager
def peer(worker):
    with tempfile.TemporaryDirectory(prefix='local-frame-wire-') as directory:
        parent, child = socket.socketpair()
        parent.settimeout(5)
        process = subprocess.Popen([str(worker), str(child.fileno()), '0' * 32, '32', '1', str(1 << 20), directory, 'role'],
                                   pass_fds=(child.fileno(),), stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        child.close()
        try:
            yield parent, process
        finally:
            parent.close()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise
            diagnostic = process.stderr.read().decode(errors='replace')
            process.stderr.close()
            if process.returncode:
                raise AssertionError((worker, process.returncode, diagnostic))


def exact(peer, size):
    result = bytearray()
    while len(result) < size:
        part = peer.recv(size - len(result))
        if not part:
            raise EOFError('local worker closed before the complete response')
        result.extend(part)
    return bytes(result)


def reply(peer):
    size, = struct.unpack('!I', exact(peer, 4))
    assert 8 <= size <= 1024 * 1024
    identifier, = struct.unpack('!Q', exact(peer, 8))
    return identifier, exact(peer, size - 8)


def trace(worker):
    observed = []
    with peer(worker) as (channel, process):
        for byte in request('Hello', 1):
            channel.sendall(bytes([byte]))
        identifier, body = reply(channel)
        value = response('Hello', body)
        assert identifier == 1 and value['pid'] == process.pid
        assert value['epoch'] == b'0' * 32 and value['version'] == b'0.9.2'
        observed.append((identifier, {**value, 'pid': 0}))
        channel.sendall(request('Hello', 2) + request('Hello', 3))
        for number in (2, 3):
            identifier, body = reply(channel)
            value = response('Hello', body)
            assert identifier == number and value['pid'] == process.pid
            observed.append((identifier, {**value, 'pid': 0}))
        # A rejected semantic operation exercises Portal method dispatch without
        # starting a process or mutating any session.
        channel.sendall(request('Submit', 4, {'request': 1, 'operation': 'not_a_method'}))
        identifier, body = reply(channel)
        value = response('Submit', body)
        assert identifier == 4 and value == b'unknown local engine operation'
        observed.append((identifier, value))
        channel.sendall(request('Hello', 4))
        assert channel.recv(1) == b''  # Outer request IDs cannot be replayed.
    for invalid in (b'\x00\x00\x00\x07', b'\x00\x10\x00\x01', b'\x00\x00\x00', b'\x00\x00\x00\x0c\x00'):
        with peer(worker) as (channel, _):
            channel.sendall(invalid)
            channel.shutdown(socket.SHUT_WR)
            assert channel.recv(1) == b''
        observed.append(('closed', invalid))
    return observed


if __name__ == '__main__':
    current = trace(Path(sys.argv[1]).resolve(strict=True))
    if len(sys.argv) == 3:
        assert current == trace(Path(sys.argv[2]).resolve(strict=True))
        print('native/legacy private wire traces match')
    else:
        print('private typed wire, framing and close contract verified')
