"""Run the real local worker through its private Portal protocol."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'pal_plugin/pal_shell_native'))
import local_wire
sys.path.pop(0)

WORKER = Path(os.environ.get('PAL_SHELL_LOCAL_WORKER', ROOT / 'build/check/pal-shell-local-worker'))


class Worker:
    def __init__(self, directory, pool, scope='resident'):
        self.directory = directory
        self.sock, child = socket.socketpair()
        self.sock.settimeout(8)
        self.reader = self.sock.makefile('rb')
        self.number = 1
        with child:
            self.process = subprocess.Popen(
                [WORKER, str(child.fileno()), 'a' * 32, '32', '1', '10000000', directory, scope],
                pass_fds=(child.fileno(),), stdin=subprocess.DEVNULL,
                env=dict(os.environ, PAL_SHELL_BASH_POOL=str(pool)))
        self.sock.sendall(local_wire.request('Hello', 1))
        ticket, body = self.receive()
        assert ticket == 1 and local_wire.response('Hello', body)['pid'] == self.process.pid

    def receive(self):
        size, = struct.unpack('!I', self.reader.read(4))
        ticket, = struct.unpack('!Q', self.reader.read(8))
        return ticket, self.reader.read(size - 8)

    def run(self, text, **kwargs):
        self.number += 1
        args = dict(operation='run', shell='/bin/bash', text=text, cwd=self.directory, wait=5000)
        args.update(kwargs)
        self.sock.sendall(local_wire.request('Submit', self.number, dict(request=self.number, **args)))
        ack = event = None
        while ack is None or event is None:
            ticket, body = self.receive()
            if ticket:
                ack = local_wire.response('Submit', body)
                if ack:
                    raise RuntimeError(ack)
            else:
                value = local_wire.decode('Event', body)
                if value['request'] == self.number:
                    event = value
        for name in ('stdout', 'stderr'):
            path = event[name + '_path']
            event[name] = Path(os.fsdecode(path)).read_bytes() if path else b''
        return event

    def close(self):
        self.reader.close()
        self.sock.close()
        if self.process.wait(timeout=5):
            raise RuntimeError('local worker failed during shutdown')

    def children(self, parent=None):
        tasks = Path(f'/proc/{parent or self.process.pid}/task')
        children = set()
        for path in tasks.glob('*/children'):
            try:
                children.update(int(pid) for pid in path.read_text().split())
            except (FileNotFoundError, ProcessLookupError):
                pass
        return children

    def received_child(self, pid):
        # Bash can already be blocked in read while Template::prepare still
        # waits for its SCM_PIDFD. Check the worker's receipt, not the template's.
        for entry in Path(f'/proc/{self.process.pid}/fdinfo').iterdir():
            try:
                if f'Pid:\t{pid}' in entry.read_text().splitlines():
                    return True
            except (FileNotFoundError, ProcessLookupError):
                pass
        return False

    def ready(self):
        limit = time.monotonic() + 3
        previous = set()
        while time.monotonic() < limit:
            candidates = self.children()
            if os.environ.get('PAL_TEST_FORK') == '1':
                candidates = {job for template in candidates for job in self.children(template)}
            waiting = set()
            for pid in candidates:
                try:
                    if 'unix_stream' not in Path(f'/proc/{pid}/wchan').read_text():
                        continue
                    if os.environ.get('PAL_TEST_FORK') == '1' and not self.received_child(pid):
                        continue
                    # Fill::publish runs asynchronously on the reactor. Require
                    # the same waiting job across consecutive observations.
                    if pid in previous:
                        return pid
                    waiting.add(pid)
                except (FileNotFoundError, ProcessLookupError):
                    pass
            previous = waiting
            time.sleep(.005)
        raise AssertionError(f'no warm shell: {self.children()}')


@unittest.skipUnless(sys.platform.startswith('linux') and WORKER.exists(), 'requires Linux local worker')
class BashPoolTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = temp.name
        self.worker = Worker(self.root, 1)
        self.addCleanup(self.worker.close)

    def test_isolated_shells(self):
        w = self.worker
        self.assertEqual(w.run('true')['returncode'], 0)
        pid = w.ready()
        e = w.run('echo $$:$BASHPID; export LEAK=yes; cd /; umask 077; echo error >&2; exit 7')
        self.assertEqual((e['stdout'], e['stderr'], e['returncode']), (f'{pid}:{pid}\n'.encode(), b'error\n', 7))
        other = w.ready()
        self.assertNotEqual(pid, other)
        e = w.run('printf "%s|%s|%s|%s" "$$" "$PWD" "${LEAK-unset}" "${__pal_job-unset}"')
        self.assertEqual(e['stdout'], f'{other}|{self.root}|unset|unset'.encode())
        w.ready()
        self.assertEqual(w.run("cat <<'TEXT'\n中文 $HOME\nTEXT\n")['stdout'], '中文 $HOME\n'.encode())

    def test_replaced_directory(self):
        w = self.worker
        path = Path(self.root) / 'work'
        path.mkdir()
        w.run('true', cwd=str(path))
        pid = w.ready()
        old = path.rename(path.with_name('old'))
        path.mkdir()
        e = w.run('echo $$ > marker', cwd=str(path))
        self.assertEqual(e['returncode'], 0)
        self.assertNotEqual(int((path / 'marker').read_text()), pid)
        self.assertFalse((old / 'marker').exists())

    def test_dead_slot(self):
        w = self.worker
        w.run('true')
        pid = w.ready()
        os.kill(pid, 9)
        for _ in range(200):
            try:
                state = Path(f'/proc/{pid}/stat').read_text().split()[2]
            except (FileNotFoundError, ProcessLookupError):
                break
            if state == 'Z':
                break
            time.sleep(.005)
        self.assertEqual(w.run('echo once >> marker')['returncode'], 0)
        self.assertEqual(Path(self.root, 'marker').read_text(), 'once\n')
        self.assertNotEqual(w.ready(), pid)

    def test_cancel_and_shutdown(self):
        with tempfile.TemporaryDirectory() as tmp:
            w = Worker(tmp, 1)
            try:
                w.run('true')
                pid = w.ready()
                e = w.run('echo $$; exec sleep 10', wait=100)
                self.assertEqual(e['status'], b'running')
                self.assertEqual(e['stdout'], f'{pid}\n'.encode())
                w.run('', operation='terminate', session=e['session'])
                self.assertEqual(w.run('', operation='read', session=e['session'])['status'], b'cancelled')
                idle = w.ready()
            finally:
                w.close()
            self.assertFalse(Path(f'/proc/{idle}').exists())
            self.assertFalse(list(Path(tmp).glob('pal-native-shell-output-*')))

    def test_disabled_and_role(self):
        for size, scope in ((0, 'resident'), (1, 'role')):
            w = Worker(self.root, size, scope)
            try:
                self.assertEqual(w.run('true')['returncode'], 0)
                time.sleep(.05)
                self.assertFalse(w.children())
            finally:
                w.close()

    def test_cold_paths_and_timeout(self):
        w = self.worker
        w.run('true')
        pid = w.ready()
        self.assertEqual(w.run('cat', stdin=b'a\0b', has_stdin=True)['stdout'], b'a\0b')
        self.assertEqual(w.run('echo sh', shell='/bin/sh')['stdout'], b'sh\n')
        self.assertEqual(w.run('echo long #' + 'x' * 4096)['stdout'], b'long\n')
        self.assertEqual(w.run('test -t 0', tty=True)['returncode'], 0)
        self.assertEqual(w.ready(), pid)
        e = w.run('echo $$; exec sleep 10', timeout=150)
        self.assertEqual(e['stdout'], f'{pid}\n'.encode())
        self.assertEqual(e['status'], b'timed_out')
        self.assertFalse(Path(f'/proc/{pid}').exists())
        w.ready()
        self.assertEqual(w.run('pwd')['stdout'], os.fsencode(self.root + '\n'))


if __name__ == '__main__':
    unittest.main()
