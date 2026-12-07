"""Real FF/uv recovery through the Portal host-callback boundary."""
import asyncio
import threading
from unittest.mock import patch
import pytest

import _pal_shell_host as native
from pal_shell_native.host_recovery import HostRecovery


def test_periodic_ff_scope_repeats_and_close_joins_through_repeated_cancellation():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        entered, cancelled, release = asyncio.Event(), asyncio.Event(), asyncio.Event()
        attempts = []
        async def operation(ticket, attempt):
            assert recovery.current(ticket, attempt)
            attempts.append(attempt)
            if attempt < 8:
                return
            entered.set()
            try:
                await release.wait()
            except asyncio.CancelledError:
                cancelled.set()
                await release.wait()
            assert not recovery.current(ticket, attempt)
        poll = recovery.start_poll('periodic', operation, lambda *_: None)
        await asyncio.wait_for(entered.wait(), 3)
        marker = object()
        async def independent():
            return marker
        assert await recovery.run(independent, stage='read', identity='independent') is marker
        closing = asyncio.create_task(recovery.close())
        await asyncio.wait_for(cancelled.wait(), 2)
        closing.cancel()
        await asyncio.sleep(0)
        closing.cancel()
        await asyncio.sleep(0)
        assert not closing.done() and not poll.done() and recovery.native.pending() == 1
        release.set()
        with pytest.raises(asyncio.CancelledError):
            await closing
        assert poll.cancelled() and not recovery.calls and recovery.native.pending() == 0
        assert recovery.native.start_poll('closed')[0] == 9
        assert attempts == list(range(1, 9))
    asyncio.run(scenario())


def test_cancelled_result_handoff_compensates_the_returned_value_once():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        marker, discarded = object(), []
        caller = None
        async def operation():
            asyncio.get_running_loop().call_soon(caller.cancel)
            return marker
        caller = asyncio.create_task(recovery.run(operation, stage='output', identity='handoff', discard=discarded.append))
        with pytest.raises(asyncio.CancelledError):
            await caller
        assert discarded == [marker]
        assert not recovery.calls and recovery.native.pending() == 0
        await recovery.close()
    asyncio.run(scenario())


def test_native_recovery_retries_once_per_attempt_and_reconnect_keeps_budget():
    async def scenario():
        recovery = HostRecovery(delay_unit=1000)
        attempts, finished = [], []
        async def operation():
            attempts.append(len(attempts) + 1)
            raise OSError('injected retryable host failure')
        task = recovery.start('output:one', 'event:one', True, operation, lambda *value: finished.append(value))
        assert recovery.start('output:one', 'event:two', True, operation, lambda *_: None) is task
        ticket = next(iter(recovery.calls))
        while not task.done():
            await asyncio.sleep(0)
            if recovery.native.inspect(ticket)[2] == 3:
                recovery.wake()
        await task
        assert attempts == [1, 2, 3, 4, 5] and finished[0][0] == 1
        assert not recovery.calls and recovery.native.pending() == 0
        await recovery.close()
    asyncio.run(scenario())


def test_native_recovery_orders_new_live_events_and_permanent_failure_does_not_retry():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        gate, started = asyncio.Event(), asyncio.Event()
        order = []
        async def first():
            started.set()
            await gate.wait()
            order.append(1)
        async def second():
            order.append(2)
            raise ValueError('permanent host failure')
        results = []
        one = recovery.start('session:7', 'event:1', False, first, lambda *value: results.append(value))
        two = recovery.start('session:7', 'event:2', False, second, lambda *value: results.append(value))
        await started.wait()
        assert order == [] and not two.done()
        gate.set()
        await asyncio.gather(one, two)
        assert order == [1, 2] and [value[0] for value in results] == [0, 2]
        await recovery.close()
    asyncio.run(scenario())


def test_native_recovery_cancellation_waits_for_accepted_host_call_to_join():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        started, cancelled, release = asyncio.Event(), asyncio.Event(), asyncio.Event()
        async def operation():
            started.set()
            try:
                await asyncio.Event().wait()
            finally:
                cancelled.set()
                await release.wait()
        task = recovery.start('output:one', 'event:1', True, operation, lambda *_: None)
        await started.wait()
        close = asyncio.create_task(recovery.close())
        await cancelled.wait()
        recovery.wake()
        recovery.wake()
        await asyncio.sleep(0)
        assert not close.done() and not task.done() and recovery.native.pending() == 1
        release.set()
        await close
        assert task.done() and recovery.native.pending() == 0
    asyncio.run(scenario())


def test_cancellation_before_python_callbacks_start_does_not_orphan_native_work():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        calls, results = [], []
        async def operation():
            calls.append(1)
        task = recovery.start('output:one', 'event:1', True, operation, lambda *value: results.append(value))
        task.cancel()
        for _ in range(5):
            await asyncio.sleep(0)
        assert not calls and recovery.native.pending() == 0
        await recovery.close()
        assert not calls and results[0][0] == 3
        assert not recovery.calls and recovery.native.pending() == 0
    asyncio.run(scenario())


def test_native_recovery_rejects_foreign_thread_mutation():
    recovery = native.HostRecovery(1)
    replies = []
    thread = threading.Thread(target=lambda: replies.extend((recovery.start('key', 'event', True, 5, '')[0], recovery.drive(), recovery.close(), recovery.pending())))
    thread.start()
    thread.join(3)
    assert not thread.is_alive() and replies == [10, 10, 10, -10]
    assert recovery.close() == 0


def test_native_read_recovery_returns_owning_values_and_preserves_host_errors():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        marker, error = object(), ValueError('host conversion rejected')
        attempts = []
        async def read():
            attempts.append(1)
            if len(attempts) == 1:
                raise OSError('temporary host read failure')
            return marker
        assert await recovery.run(read, stage='event_output', identity='one') is marker
        assert len(attempts) == 2
        async def invalid():
            raise error
        try:
            await recovery.run(invalid, stage='output', identity='two')
        except ValueError as actual:
            assert actual is error
        else:
            assert False, 'permanent host errors must reach the read caller'
        await recovery.close()
    asyncio.run(scenario())


def test_native_readiness_waiters_park_signal_cancel_and_keep_idle_inventory_clear():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        parked = recovery.park(False)
        assert recovery.native.pending() == 1 and not recovery.has_work
        recovery.signal(False)
        await asyncio.sleep(0)
        assert not parked.done()
        recovery.signal(True)
        assert await asyncio.wait_for(parked, 1) is None
        assert recovery.native.pending() == 0 and not recovery.has_work
        assert await asyncio.wait_for(recovery.park(True), 1) is None
        abandoned = recovery.park(False)
        await recovery.close()
        assert abandoned.cancelled() and recovery.native.pending() == 0
    asyncio.run(scenario())


def test_single_attempt_work_does_not_acquire_the_ack_retry_budget():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        calls, results = [], []
        async def operation():
            calls.append(1)
            raise OSError('one refresh failure')
        await recovery.start('', 'refresh', False, operation, lambda *value: results.append(value), maximum=1)
        assert calls == [1] and results[0][0] == 1
        await recovery.close()
    asyncio.run(scenario())


def test_failed_python_callback_publication_discards_only_the_new_native_stamp():
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        class Refused(dict):
            def __setitem__(self, key, value):
                raise MemoryError('injected host callback publication failure')
        recovery.calls = Refused()
        async def operation():
            assert False, 'unpublished callbacks cannot execute'
        try:
            recovery.start('output:one', 'event:1', True, operation, lambda *_: None)
        except MemoryError:
            pass
        else:
            assert False, 'injected publication failure must reach the caller'
        assert recovery.native.pending() == 0
        await recovery.close()
    asyncio.run(scenario())


@pytest.mark.parametrize('failed_task', ['join', '_invoke'])
def test_python_task_preparation_failure_cannot_start_or_orphan_host_work(failed_task):
    async def scenario():
        recovery = HostRecovery(delay_unit=1)
        calls = []
        async def operation():
            calls.append(1)
        create = asyncio.create_task
        def refused(coroutine):
            if coroutine.cr_code.co_name == failed_task:
                raise MemoryError('injected Python task preparation failure')
            return create(coroutine)
        with patch('asyncio.create_task', side_effect=refused), pytest.raises(MemoryError):
            recovery.start('output:one', 'event:1', True, operation, lambda *_: None)
        await asyncio.sleep(0)
        assert not calls and recovery.native.pending() == 0
        await recovery.close()
        assert not recovery.calls
    asyncio.run(scenario())
