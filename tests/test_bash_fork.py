"""Exercise the optional COW worker. No live Pal instance or remote worker."""
import os
import signal
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

from test_bash_pool import Worker, WORKER, local_wire


@unittest.skipUnless(sys.platform == 'linux' and os.environ.get('PAL_TEST_FORK') == '1', 'embedded Bash only')
class ForkTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        startup = self.root / 'profile'
        startup.write_text('export PROFILE_PID=$BASHPID\necho "$BASHPID" >> "$PWD/starts"\n')
        with patch.dict(os.environ, BASH_ENV=str(startup)):
            self.worker = Worker(str(self.root), 1)
        self.addCleanup(self.worker.close)
        first = self.worker.run('echo "$PROFILE_PID"')
        self.cold = int(first['stdout'])
        self.worker.ready()

    def identity(self):
        pid = self.worker.ready()
        event = self.worker.run(
            'echo "$PROFILE_PID" "$$" "$BASHPID" "$PPID"; '
            'type -t pal_fork_slot && exit 123; '
            'echo "${FROM_JOB-unset}"; export FROM_JOB=1; '
            'ps -p $$ -o pid=,ppid=,pgid=,sid=; :')
        self.assertEqual(event['returncode'], 0)
        values, state, process = event['stdout'].splitlines()
        template, shell, actual, parent = map(int, values.split())
        self.assertEqual((shell, actual, parent), (pid, pid, template))
        self.assertEqual(list(map(int, process.split())), [pid, parent, pid, pid])
        self.assertEqual(state, b'unset')
        self.assertNotEqual(pid, template)
        self.assertIn(template, self.worker.children())
        return template

    def test_one_initialization_and_template_wait_parent(self):
        template = self.identity()
        for _ in range(10):
            self.assertEqual(self.identity(), template)
        self.assertEqual(set(map(int, (self.root / 'starts').read_text().split())), {self.cold, template})
        self.assertEqual(len((self.root / 'starts').read_text().splitlines()), 2)

    def test_self_signal_cannot_kill_template(self):
        template = self.identity()
        self.worker.ready()
        result = self.worker.run('kill -TERM "$$"')
        self.assertEqual(result['signal'], 15)
        self.assertEqual(self.identity(), template)

    def test_dead_template_discards_unsubmitted_slot(self):
        template = self.identity()
        slot = self.worker.ready()
        os.kill(template, 9)
        for _ in range(200):
            if Path(f'/proc/{template}/stat').read_text().split()[2] == 'Z':
                break
            time.sleep(.005)
        result = self.worker.run('echo "$PROFILE_PID" "$BASHPID"')
        self.assertEqual(result['returncode'], 0)
        self.assertNotEqual(int(result['stdout'].split()[1]), slot)
        self.assertNotEqual(self.identity(), template)
        self.assertFalse(Path(f'/proc/{template}').exists())


@unittest.skipUnless(sys.platform == 'linux' and os.environ.get('PAL_TEST_FORK') == '1', 'embedded Bash only')
class DemandTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        startup = self.root / 'profile'
        startup.write_text('export PROFILE_PID=$BASHPID\n')
        with patch.dict(os.environ, BASH_ENV=str(startup)):
            self.worker = Worker(str(self.root), 'demand')
        self.addCleanup(self.worker.close)
        event = self.worker.run('test ! -t 0 && echo "$PROFILE_PID"')
        self.template = int(event['stdout'])
        self.assertEqual(self.worker.children(), {self.template})

    def terminal(self, command):
        event = self.worker.run(
            'test -t 0 && test -t 1 && test -t 2 || exit 125; '
            'echo "$PROFILE_PID" "$BASHPID" "$PPID"; tty; stty size; ' + command,
            tty=True, wait=100, timeout=5000)
        self.assertEqual(event['status'], b'running', event)
        identity, device, size = event['stdout'].splitlines()[:3]
        template, pid, parent = map(int, identity.split())
        self.assertEqual((template, parent), (self.template, self.template))
        self.assertEqual(os.getsid(pid), pid)
        self.assertEqual(os.getpgid(pid), pid)
        self.assertEqual(size, b'24 80')
        self.assertTrue(device.startswith(b'/dev/pts/'))
        return event['session'], device

    def test_independent_controlling_terminals(self):
        w = self.worker
        a, first = self.terminal('exec sleep 40')
        b, second = self.terminal('read -r answer </dev/tty; echo "got=$answer"; stty size')
        self.assertNotEqual(first, second)
        w.run('', operation='resize', session=b, rows=33, columns=97)
        w.run('\x03', operation='write', session=a)
        killed = w.run('', operation='read', session=a, wait=1500)
        self.assertEqual(killed['signal'], 2, killed)
        w.run('hello\n', operation='write', session=b)
        result = w.run('', operation='read', session=b, wait=1500)
        self.assertEqual(result['status'], b'exited')
        self.assertIn(b'got=hello', result['stdout'])
        self.assertIn(b'33 97', result['stdout'])
        self.assertNotIn(b'^C', result['stdout'])
        self.assertEqual(w.children(), {self.template})

    def test_pty_timeout_and_cancel_do_not_poison_next_job(self):
        w = self.worker
        event = w.run('exec sleep 40', tty=True, timeout=100)
        self.assertEqual(event['status'], b'timed_out')
        session, _ = self.terminal('stty -echo; exec sleep 40')
        w.run('', operation='terminate', session=session)
        self.assertEqual(w.run('', operation='read', session=session)['status'], b'cancelled')
        result = w.run('read -r value; echo "$value"', tty=True, wait=50)
        w.run('fresh\n', operation='write', session=result['session'])
        done = w.run('', operation='read', session=result['session'])
        self.assertEqual(done['stdout'].splitlines(), [b'fresh', b'fresh'])
        self.assertEqual(w.children(), {self.template})

    def test_deadline_survives_stopped_template(self):
        w = self.worker
        started = w.run("trap '' TERM; echo $$; exec sleep 10", wait=100, timeout=300)
        pid = int(started['stdout'])
        os.kill(self.template, signal.SIGSTOP)
        try:
            result = w.run('', operation='read', session=started['session'], wait=2200)
            self.assertEqual(result['status'], b'timed_out', result)
            self.assertEqual(result['signal'], signal.SIGKILL)
            self.assertFalse(Path(f'/proc/{pid}').exists())
        finally:
            os.kill(self.template, signal.SIGCONT)
        self.assertEqual(w.run('echo ok')['stdout'], b'ok\n')

    def test_paused_admission_expires_without_replay(self):
        w = self.worker
        os.kill(self.template, signal.SIGSTOP)
        result = w.run('touch unexpected')
        self.assertEqual(result['status'], b'failed', result)
        self.assertFalse(result['has_returncode'])
        self.assertEqual(w.run('echo ok')['stdout'], b'ok\n')
        for _ in range(100):
            if self.template not in w.children():
                break
            time.sleep(.01)
        self.assertNotIn(self.template, w.children())
        self.assertFalse((self.root / 'unexpected').exists())

    def test_cancel_while_template_is_paused(self):
        w = self.worker
        os.kill(self.template, signal.SIGSTOP)
        try:
            w.number += 1
            request = w.number
            command = dict(request=request, operation='run', text='touch unexpected',
                           shell='/bin/bash', tty=True, cwd=str(self.root), wait=5000)
            w.sock.sendall(local_wire.request('Submit', request, command))
            ticket, response = w.receive()
            self.assertEqual(ticket, request)
            self.assertFalse(local_wire.response('Submit', response))
            event = w.run('', operation='cancel_request', session=request)
            self.assertEqual(event['status'], b'cancel_requested')
        finally:
            os.kill(self.template, signal.SIGCONT)
        ticket, response = w.receive()
        self.assertEqual(ticket, 0)
        terminal = local_wire.decode('Event', response)
        self.assertEqual((terminal['request'], terminal['status']), (request, b'cancelled'))
        self.assertFalse((self.root / 'unexpected').exists())
        self.assertEqual(w.run('echo ok', tty=True)['stdout'].strip(), b'ok')

    def test_interactive_foreground_interrupt(self):
        w = self.worker
        event = w.run('PS1="READY> " exec /bin/bash --noprofile --norc -i', tty=True, wait=150, timeout=5000)
        session = event['session']
        self.assertIn(b'READY> ', event['stdout'])
        w.run('sleep 30\n', operation='write', session=session)
        w.run('', operation='read', session=session, wait=100)
        w.run('\x03', operation='write', session=session)
        again = w.run('', operation='read', session=session, wait=150)
        self.assertEqual(again['status'], b'running')
        self.assertGreaterEqual(again['stdout'].count(b'READY> '), 2)
        w.run('echo alive; exit 7\n', operation='write', session=session)
        done = w.run('', operation='read', session=session)
        self.assertIn(b'alive', done['stdout'].splitlines())
        self.assertEqual(done['returncode'], 7)

    def test_fork_child_lost_before_admission(self):
        import shlex
        path = shlex.quote(str(WORKER.resolve().with_name("libpal_clock_probe.so")))
        (self.root / 'profile').write_text(f'enable -f {path} pal_fail_child && pal_fail_child\n')
        other = self.root / 'fault'
        other.mkdir()
        result = self.worker.run('touch unexpected', cwd=str(other))
        self.assertEqual(result['status'], b'failed', result)
        self.assertFalse(result['has_returncode'])
        self.assertFalse((other / 'unexpected').exists())
        for _ in range(100):
            if not self.worker.children():
                break
            time.sleep(.01)
        self.assertFalse(self.worker.children())
        (self.root / 'profile').write_text('')
        self.assertEqual(self.worker.run('echo ok')['stdout'], b'ok\n')

    def test_glibc_thread_clock_in_bash(self):
        import shlex
        path = shlex.quote(str(WORKER.resolve().with_name("libpal_clock_probe.so")))
        for tty in (False, True):
            result = self.worker.run(f'enable -f {path} pal_clock_probe && pal_clock_probe', tty=tty)
            self.assertEqual(result['returncode'], 0, result)
            pid, tid, clock_tid, rc = map(int, result['stdout'].split())
            self.assertEqual((tid, clock_tid, rc), (pid, pid, 0))
            self.assertNotEqual(pid, self.template)

    def test_owner_loss_reports_unknown_without_replay(self):
        w = self.worker
        e = w.run('echo once >> marker; exec sleep 30', wait=100)
        os.kill(self.template, signal.SIGKILL)
        result = w.run('', operation='read', session=e['session'], wait=2000)
        self.assertEqual(result['status'], b'failed', result)
        self.assertIn(b'unconfirmed', result['error'])
        self.assertFalse(result['has_returncode'])
        self.assertEqual(w.run('echo recovered')['stdout'], b'recovered\n')
        self.assertEqual((self.root / 'marker').read_text(), 'once\n')

    def test_cwd_change_drains_previous_template(self):
        w = self.worker
        first, _ = self.terminal('read -r answer; echo "got=$answer"; exit 23')
        other = self.root / 'other'
        other.mkdir()
        second = w.run('echo "$PROFILE_PID"', cwd=str(other))
        self.assertNotEqual(int(second['stdout']), self.template)
        w.run('done\n', operation='write', session=first)
        result = w.run('', operation='read', session=first)
        self.assertEqual(result['returncode'], 23, result)
        self.assertIn(b'got=done', result['stdout'])
        for _ in range(100):
            if self.template not in w.children():
                break
            time.sleep(.01)
        self.assertNotIn(self.template, w.children())

    def test_regular_jobs_use_no_idle_slots(self):
        for _ in range(10):
            event = self.worker.run('echo "$PROFILE_PID" "${LEAK-no}"; export LEAK=yes')
            self.assertEqual(event['stdout'].split(), [str(self.template).encode(), b'no'])
            self.assertEqual(self.worker.children(), {self.template})


if __name__ == '__main__':
    unittest.main()
