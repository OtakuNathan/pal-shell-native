"""Resident route indexes retain records across removal and stale replies."""
import copy
import asyncio
import gc
import random
import unittest
from pal_shell_native.host_owners import Routes


class RouteRegistryTests(unittest.TestCase):
    def test_native_policy_and_restore_keep_unknown_control_separate_from_execution(self):
        from pal_shell_contracts import RemoteFailure
        routes = Routes()
        ticket = routes.ticket(0, 'epoch', 'command', 'turn')
        routes.operations['command'] = ticket
        binding = object()
        routes.contexts['command'] = dict(origin_turn='turn', target=0, binding=binding,
            privileged=True, signed=False, submitted=True, transient=True)
        context = routes.contexts['command']
        self.assertIs(context['binding'], binding)
        self.assertEqual(routes.native.execution_records(0, False)[0]['kind'], 'privileged')
        self.assertTrue(routes.native.execution_records(0, False)[0]['unsigned'])
        with self.assertRaisesRegex(RuntimeError, 'refused'):
            context.update(submitted=False, binding=object())
        self.assertIs(context['binding'], binding)
        context['signed'] = True
        raw = dict(runtime_epoch='epoch', session_id=7, output_id='output', status='running', stdout_total=2, event_sequence=1)
        routes.adopt(ticket, raw)
        sid = ticket.public_id
        complete = {**raw, 'status': 'exited', 'stdout_total': 5, 'event_sequence': 2}
        routes.adopt(ticket, complete)
        self.assertEqual(routes.adopt(ticket, raw), complete)
        for field, value in [('latest_result', raw), ('native_id', 99), ('public_id', sid + 1), ('output_id', 'foreign'), ('epoch', 'foreign')]:
            with self.assertRaisesRegex(RuntimeError, 'typed adoption'):
                setattr(ticket, field, value)
        self.assertTrue(context['resolved'])
        with self.assertRaisesRegex(RuntimeError, 'refused'):
            context['resolved'] = False
        control = routes.ticket(0, 'epoch', 'control', 'turn', 7, 'output', sid)
        routes.operations['control'] = control
        routes.contexts['control'] = {**dict(context), 'control': True, 'resolved': False, 'input_lease_id': 'pin'}
        captured = dict(routes.contexts['control'])
        routes.tickets[sid] = control
        decision, execution = routes.event_owner(0, 'epoch', '', 7)
        self.assertEqual((decision, execution.operation_id), (0, 'command'))
        self.assertEqual(routes.event_owner(0, 'epoch', 'foreign', 7), (1, None))
        self.assertEqual(routes.event_owner(0, 'epoch', '', 99), (2, None))
        restored = routes.native.execution_records(0, False)
        self.assertEqual([r['state'] for r in restored], ['delivery', 'unknown'])
        routes.retire_output(ticket)
        self.assertNotIn('command', routes.contexts)
        self.assertIn('control', routes.operations)
        with self.assertRaises(RemoteFailure) as error:
            routes.adopt(control, complete)
        self.assertEqual(error.exception.code, 'output_released')
        self.assertFalse(routes.operations)
        self.assertFalse(routes.tickets)
        self.assertFalse(routes.contexts.payloads)
        self.assertEqual(captured['input_lease_id'], 'pin')
        self.assertFalse(routes.native.work([]))

    def test_index_parity_and_handle_lifetime(self):
        rng = random.Random(71)
        routes = Routes()
        handles = [routes.ticket(1, 'epoch', str(i), 'turn') for i in range(20)]
        expected = {}
        for step in range(1500):
            key = str(rng.randrange(20))
            if rng.randrange(3):
                ticket = handles[rng.randrange(20)]
                routes.operations[key] = ticket
                expected[key] = ticket.operation_id
            else:
                old = routes.operations.pop(key, None)
                previous = expected.pop(key, None)
                self.assertEqual(old.operation_id if old else None, previous)
            self.assertEqual([(k, t.operation_id) for k, t in routes.operations.items()], list(expected.items()))
        ticket = handles[0]
        routes.tickets[1 << 48] = ticket
        view = routes.tickets[1 << 48]
        view.epoch = 'new'
        self.assertEqual(ticket.epoch, 'new')
        for field, value in [('target', 2), ('operation_id', 'changed')]:
            with self.assertRaises(RuntimeError):
                setattr(view, field, value)
        with self.assertRaises(ValueError):
            Routes().operations['foreign'] = ticket
        routes.operations.clear(); routes.tickets.clear()
        self.assertEqual(view.epoch, 'new')
        other = copy.copy(view)
        snapshot = {'status': 'running', 'nested': [1]}
        view.latest_result = snapshot
        snapshot['nested'].append(2)
        self.assertEqual(other.latest_result['nested'], [1])
        handles.clear()
        del ticket, view, old, other
        gc.collect()
        self.assertEqual(routes.native.count(), 0)

    def test_epoch_frontier_trace_matches_old_router(self):
        rng = random.Random(72)
        routes = Routes()
        workers, retired = {}, {}
        for step in range(3000):
            target, epoch, sequence = rng.randrange(1, 5), str(rng.randrange(20)), rng.randrange(500)
            observed = workers.get(target)
            if rng.randrange(3):
                dead = retired.setdefault(target, set())
                if epoch not in dead and (observed is None or observed[1] is None or sequence >= observed[0]):
                    if observed and observed[1] is not None and observed[1] != epoch:
                        dead.add(observed[1])
                    workers[target] = (max(sequence, observed[0] if observed else 0), epoch)
                routes.native.observe_epoch(target, epoch, sequence)
            else:
                if observed is None or observed[1] in {None, epoch}:
                    retired.setdefault(target, set()).add(epoch)
                    workers[target] = (max(sequence, observed[0] if observed else 0), None)
                routes.native.reject_epoch(target, epoch, sequence)
            self.assertEqual(routes.worker_epochs, workers)
            self.assertEqual(routes.retired_worker_epochs, retired)

    def test_independent_counters_and_cursors(self):
        a, b = Routes(), Routes()
        self.assertEqual(a.native.allocate(True), 1 << 48)
        self.assertEqual(a.native.allocate(True), (1 << 48) + 1)
        self.assertEqual(b.native.allocate(True), 1 << 48)
        self.assertEqual(a.native.allocate(False), 1)
        a.cursors[(1, 'old')] = 5
        a.cursors[(1, 'new')] = 3
        self.assertEqual(a.cursors.get((1, 'old')), 5)
        self.assertEqual(a.cursors.get((2, 'old')), 0)
        self.assertFalse(b.cursors)
        a.cursors.clear()
        self.assertFalse(a.cursors)

    def test_adoption_requires_ticket_and_observed_worker_epoch(self):
        routes = Routes()
        ticket = routes.ticket(1, '', 'op', 'turn')
        self.assertTrue(routes.native.same_epoch(ticket._handle, 'old'))
        routes.native.observe_epoch(1, 'new', 5)
        self.assertFalse(routes.native.same_epoch(ticket._handle, 'old'))
        self.assertTrue(routes.native.same_epoch(ticket._handle, 'new'))
        ticket.epoch = 'old'
        self.assertFalse(routes.native.same_epoch(ticket._handle, 'new'))
        self.assertFalse(routes.native.same_epoch(ticket._handle, 'old'))
        routes.native.reject_epoch(1, 'new', 6)
        self.assertFalse(routes.native.same_epoch(ticket._handle, 'old'))


class RouteOwnerThreads(unittest.IsolatedAsyncioTestCase):
    async def test_foreign_access_refuses_and_ticket_finalization_returns_to_owner(self):
        routes = Routes()
        ticket = routes.ticket(1, 'epoch', 'operation', 'turn')
        def foreign_access():
            for call in (lambda: routes.native.count(), lambda: setattr(ticket, 'epoch', 'foreign')):
                with self.assertRaisesRegex(RuntimeError, 'owner thread'):
                    call()
        await asyncio.to_thread(foreign_access)
        self.assertEqual(ticket.epoch, 'epoch')
        holder = [ticket]
        del ticket
        await asyncio.to_thread(holder.clear)
        await asyncio.sleep(0)
        self.assertEqual(routes.native.count(), 0)


if __name__ == '__main__':
    unittest.main()
