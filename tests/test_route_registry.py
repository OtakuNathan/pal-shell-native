"""Resident route indexes retain records across removal and stale replies."""
import copy
import gc
import random
import unittest
from pal_shell_native.host_owners import Routes


class RouteRegistryTests(unittest.TestCase):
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


if __name__ == '__main__':
    unittest.main()
