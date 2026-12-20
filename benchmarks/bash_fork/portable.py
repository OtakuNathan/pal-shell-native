"""Isolated COW microbenchmark. No RPC service, host plugin or caller commands."""
import argparse
import array
import contextlib
import ctypes
import errno
import os
from pathlib import Path
import select
import shlex
import signal
import socket
import statistics
import struct
import sys
import subprocess
import tempfile
import time


def timeout(*_):
    raise TimeoutError("probe exceeded its deadline")


def exact(sock, count):
    data = bytearray()
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise RuntimeError('incomplete template receipt')
        data.extend(chunk)
    return bytes(data)


@contextlib.contextmanager
def template(bash, module, directory):
    control, peer = socket.socketpair()
    with control, peer:
        fd = peer.fileno()
        script = (
            f'builtin enable -f {shlex.quote(str(module))} pal_fork_slot || exit 125; '
            f'builtin pal_fork_slot {fd} || exit 125; builtin enable -d pal_fork_slot || exit 125; '
            f'builtin printf R >&{fd} || exit 125; '
            f"IFS= builtin read -r -d '' -u {fd} __pal_job || exit 125; "
            f'exec {fd}<&-; '
            'builtin eval -- "builtin unset __pal_job; ${__pal_job}"'
        )
        with subprocess.Popen([*bash, script], cwd=directory, stdin=subprocess.DEVNULL,
                              pass_fds=(fd,), start_new_session=True) as parent:
            peer.close()
            try:
                yield control, parent.pid
            finally:
                control.close()
                try:
                    status = parent.wait(4)
                except subprocess.TimeoutExpired:
                    parent.kill()
                    raise
                if status:
                    raise RuntimeError(f'template exited with {status}')


def drain(master, data, wait):
    if master is None:
        return
    while select.select([master], [], [], wait)[0]:
        try:
            block = os.read(master, 1024)
        except OSError as exc:
            if exc.errno == errno.EIO:
                break
            raise
        if not block:
            break
        data.extend(block)
        wait = 0


def warm(control, cmd, out, err, master, data, cancel=False):
    reader, peer = socket.socketpair()
    receipt, supervisor = socket.socketpair()
    with reader, peer, receipt, supervisor:
        reader.settimeout(4)
        receipt.settimeout(4)
        rights = array.array('i', [peer.fileno(), out, err, supervisor.fileno(),
                                   master if master is not None else out])
        if control.sendmsg([b'T' if master is not None else b'F'],
                           [(socket.SOL_SOCKET, socket.SCM_RIGHTS, rights)]) != 1:
            raise RuntimeError('descriptor handoff failed')
        peer.close()
        supervisor.close()
        ready = exact(reader, 6 if sys.platform == 'darwin' else 2)
        if ready[:1] != b'C' or ready[-1:] != b'R':
            raise RuntimeError('job failed to initialize')
        reader.sendall(cmd.encode() + bytes(1))
        if cancel:
            if not select.select([master], [], [], 3)[0] or os.read(master, 64) != b'ready':
                raise RuntimeError('terminal job did not start')
            receipt.sendall(bytes([signal.SIGKILL]))
        else:
            drain(master, data, 0 if cmd == 'true' else 3)
        return os.waitstatus_to_exitcode(struct.unpack('i', exact(receipt, 4))[0])


def launch(bash, directory, control, cmd, tty, native=None):
    # Darwin can wait for the master to drain during terminal teardown.
    # Read the bounded probe output before waiting for exit on both paths.
    data = bytearray()
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as errors:
        master, slave = os.openpty() if tty and not native else (None, None)
        try:
            out, err = (slave, slave) if tty else (output.fileno(), errors.fileno())
            if control is not None:
                code = warm(control, cmd, out, err, master, data)
            elif native:
                fd = ctypes.c_int(-1)
                pid = native(os.fsencode(bash[0]), cmd.encode(), os.fsencode(directory),
                             tty, output.fileno(), errors.fileno(), ctypes.byref(fd))
                if pid <= 0:
                    raise RuntimeError('native spawn failed')
                master = fd.value if tty else None
                signal.alarm(6)
                try:
                    drain(master, data, 0 if cmd == 'true' else 3)
                    code = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
                except ChildProcessError:
                    raise
                except BaseException:
                    if master is not None:
                        os.close(master)
                        master = None
                    os.kill(pid, signal.SIGKILL)
                    os.waitpid(pid, 0)
                    raise
                finally:
                    signal.alarm(0)
            else:
                with subprocess.Popen([*bash, cmd], cwd=directory, start_new_session=True,
                                      stdin=slave if tty else subprocess.DEVNULL,
                                      stdout=out, stderr=err) as child:
                    signal.alarm(6)
                    try:
                        drain(master, data, 0 if cmd == 'true' else 3)
                        code = child.wait()
                    finally:
                        signal.alarm(0)
                        if child.poll() is None:
                            child.kill()
            if code:
                errors.seek(0)
                raise RuntimeError((cmd, code, errors.read(256)))
            if not tty:
                output.seek(0)
                return output.read().strip()
            if slave is not None:
                os.close(slave)
                slave = None
            drain(master, data, 0)
            return bytes(data).strip()
        finally:
            for fd in (master, slave):
                if fd is not None:
                    os.close(fd)


def measure(bash, directory, control, count, native=None):
    for tty in (False, True):
        for cmd in ('true', 'printf ok'):
            samples = []
            for _ in range(count + 1):
                start = time.monotonic_ns()
                value = launch(bash, directory, control, cmd, tty, native)
                elapsed = (time.monotonic_ns() - start) / 1e6
                if value != (b'ok' if cmd == 'printf ok' else b''):
                    raise RuntimeError((cmd, value))
                samples.append(elapsed)
            samples.pop(0)
            print('cold' if control is None else 'fork', 'pty' if tty else 'file', cmd,
                  f'p50={statistics.median(samples):.3f}ms',
                  f'p95={statistics.quantiles(samples, n=20)[18]:.3f}ms', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('bash', type=Path)
    parser.add_argument('module', type=Path, nargs='?')
    parser.add_argument('--count', type=int, default=100)
    parser.add_argument('--native', type=Path, help='benchmark the actual POSIX cold launcher')
    parser.add_argument('--clean', action='store_true', help='skip login profiles on both paths')
    args = parser.parse_args()
    if args.count < 2:
        parser.error('count must be at least 2')
    signal.signal(signal.SIGALRM, timeout)
    flags = ['--noprofile', '--norc', '-c'] if args.clean else ['-lc']
    if args.clean:
        os.environ.pop('BASH_ENV', None)
    bash = [str(args.bash.absolute()), *flags]
    native = None
    if args.native:
        if args.clean:
            parser.error('the native launcher always uses login Bash')
        native = ctypes.CDLL(str(args.native.resolve())).benchmark_spawn
        native.argtypes = [ctypes.c_char_p] * 3 + [ctypes.c_int] * 3 + [ctypes.POINTER(ctypes.c_int)]
    with tempfile.TemporaryDirectory() as directory:
        measure(bash, directory, None, args.count, native)
        if not args.module:
            return
        with template(bash, args.module.resolve(), directory) as (control, parent):
            master, slave = os.openpty()
            try:
                code = warm(control, 'printf ready; exec sleep 10', slave, slave,
                            master, bytearray(), cancel=True)
                if code != -signal.SIGKILL:
                    raise RuntimeError(('unexpected cancellation receipt', code))
            finally:
                os.close(master)
                os.close(slave)
            jobs = set()
            for tty in (False, True, False):
                cmd = ('test -t 0 && test -t 1 && test -t 2 && test -r /dev/tty && ' if tty else '')
                owner = '$(ps -p "$PPID" -o ppid=)' if sys.platform == 'darwin' else '$PPID'
                cmd += 'echo "$$ $BASHPID ' + owner + ' ${PAL_BENCH_VAR-unset}"; export PAL_BENCH_VAR=yes'
                value = launch(bash, directory, control, cmd, tty)
                pid, actual, ppid, state = value.split()
                if pid != actual or int(ppid) != parent or state != b'unset' or pid in jobs:
                    raise RuntimeError(('job isolation', value))
                jobs.add(pid)
            measure(bash, directory, control, args.count)


if __name__ == '__main__':
    main()
