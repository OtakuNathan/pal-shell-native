"""Use the isolated private Bash pair through the real local Portal worker."""
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

from test_bash_pool import Worker, WORKER


@unittest.skipUnless(sys.platform == 'darwin' and os.getenv('PAL_SHELL_BASH_ROOT'), 'Darwin pair only')
class DarwinJobs(unittest.TestCase):
    def setUp(self):
        self.shell = os.environ['PAL_SHELL_BASH_ROOT'] + '/bash'
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        profile = self.root / 'profile'
        profile.write_text('export ROOT_PID=$BASHPID\n')
        with patch.dict(os.environ, BASH_ENV=str(profile)):
            self.w = Worker(tmp.name, 'demand')
        self.addCleanup(self.w.close)
        event = self.job('echo "$ROOT_PID $$ $PPID"')
        self.assertEqual(event['status'], b'exited', event)
        self.template, job, guard = map(int, event['stdout'].split())
        self.assertEqual(len({self.template, job, guard}), 3)

    def job(self, cmd, **kwargs):
        return self.w.run(cmd, shell=self.shell, **kwargs)

    def read(self, event):
        return self.w.run('', operation='read', session=event['session'], wait=3000)

    def gone(self, pid):
        for _ in range(150):
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                return
            time.sleep(.01)
        self.fail(f'process {pid} still exists')

    def test_pty_and_environment(self):
        a = self.job('echo "$ROOT_PID"; export LEAK=1; umask 077; cd /; exit 7')
        self.assertEqual(a['returncode'], 7)
        b = self.job('echo "$ROOT_PID ${LEAK-none}"; stty size; read answer; echo "$answer"; stty size',
                     tty=True, wait=120, timeout=5000)
        self.assertEqual(b['stdout'].splitlines(), [f'{self.template} none'.encode(), b'24 80'])
        self.w.run('', operation='resize', session=b['session'], rows=31, columns=92)
        self.w.run('hello\n', operation='write', session=b['session'])
        done = self.read(b)
        self.assertEqual(done['returncode'], 0)
        self.assertEqual(done['stdout'].splitlines()[-2:], [b'hello', b'31 92'])

    def test_paused_template_deadline(self):
        for tty in (False, True):
            a = self.job("trap '' TERM; echo $$; exec sleep 20", tty=tty, wait=100, timeout=400)
            self.assertEqual(a['status'], b'running', a)
            os.kill(self.template, signal.SIGSTOP)
            try:
                done = self.read(a)
                self.assertEqual(done['status'], b'timed_out', done)
                self.assertEqual(done['signal'], signal.SIGKILL)
                self.gone(int(a['stdout']))
            finally:
                os.kill(self.template, signal.SIGCONT)
            self.assertEqual(int(self.job('echo "$ROOT_PID"')['stdout']), self.template)

    def test_template_loss(self):
        a = self.job('echo $$; echo once >>marker; exec sleep 20', wait=100)
        os.kill(self.template, signal.SIGKILL)
        done = self.read(a)
        self.assertEqual(done['status'], b'failed', done)
        self.assertFalse(done['has_returncode'])
        self.assertIn(b'unconfirmed', done['error'])
        self.gone(int(a['stdout']))
        self.assertNotEqual(int(self.job('echo "$ROOT_PID"')['stdout']), self.template)
        self.assertEqual((self.root / 'marker').read_text(), 'once\n')

    def test_cwd_drain_and_independent_cancel(self):
        a = self.job('echo $$; exec sleep 20', tty=True, wait=100)
        b = self.job('read answer; echo got=$answer', tty=True, wait=100, timeout=5000)
        other = self.root / 'other'
        other.mkdir()
        self.assertNotEqual(int(self.job('echo "$ROOT_PID"', cwd=str(other))['stdout']), self.template)
        self.w.run('', operation='terminate', session=a['session'])
        self.assertEqual(self.read(a)['status'], b'cancelled')
        self.w.run('ok\n', operation='write', session=b['session'])
        self.assertIn(b'got=ok', self.read(b)['stdout'])
        self.gone(self.template)

    def test_cold_shell_and_stdin_stay_separate(self):
        cold = self.w.run('echo "$ROOT_PID $$"', shell='/bin/bash')
        self.assertEqual(cold['returncode'], 0)
        self.assertNotEqual(cold['stdout'].split()[0], str(self.template).encode())
        literal = self.job('cat', stdin=b'abc\0def', has_stdin=True)
        self.assertEqual(literal['stdout'], b'abc\0def')
        self.assertEqual(int(self.job('echo "$ROOT_PID"')['stdout']), self.template)

    def test_modified_bundle_is_refused_before_start(self):
        pair = self.root / 'pair'
        shutil.copytree(os.environ['PAL_SHELL_BASH_ROOT'], pair)
        with (pair / 'slot.bundle').open('ab') as stream:
            stream.write(b'mismatch')
        parent, peer = socket.socketpair()
        with parent, peer:
            result = subprocess.run(
                [WORKER, str(peer.fileno()), 'a' * 32, '32', '1', '999', self.root, 'resident'],
                env=dict(os.environ, PAL_SHELL_BASH_ROOT=str(pair), PAL_SHELL_BASH_POOL='demand'),
                pass_fds=(peer.fileno(),), capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b'Bash fork backend unavailable', result.stderr)

    def test_stopped_before_admission(self):
        os.kill(self.template, signal.SIGSTOP)
        a = self.job('touch unexpected')
        self.assertEqual(a['status'], b'failed', a)
        self.assertFalse(a['has_returncode'])
        self.gone(self.template)
        self.assertFalse((self.root / 'unexpected').exists())
        self.assertEqual(self.job('echo ok')['stdout'], b'ok\n')


if __name__ == '__main__':
    unittest.main()
