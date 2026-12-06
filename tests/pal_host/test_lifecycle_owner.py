"""Cold lifecycle callers wait through native receipts while the owner runs."""
import asyncio
import threading

import _pal_shell_host as native
import pytest
from pal_shell_native.lifecycle_owner import LifecycleOwner


def test_foreign_lifecycle_calls_execute_on_owner_and_preserve_values_and_errors():
    async def scenario():
        owner = LifecycleOwner()
        thread, marker = threading.get_ident(), object()
        result = await asyncio.to_thread(owner.call, lambda: (threading.get_ident(), marker))
        assert result[0] == thread and result[1] is marker
        error = ValueError('injected lifecycle failure')
        def fail():
            raise error
        with pytest.raises(ValueError) as actual:
            await asyncio.to_thread(owner.call, fail)
        assert actual.value is error
    asyncio.run(scenario())


def test_lifecycle_receipt_settles_once_and_transfers_the_original_object():
    receipt, marker = native.LifecycleReply(True), object()
    assert receipt.ready() and receipt.complete(False, marker) == 0
    assert receipt.complete(False, object()) == 7
    assert receipt.take() is marker
    with pytest.raises(RuntimeError):
        receipt.take()


def test_physically_closed_recovery_facade_can_be_released_on_a_package_thread():
    async def scenario():
        holder = [native.HostRecovery(1)]
        assert holder[0].shutdown() == 0
        def release():
            value = holder.pop()
            del value
        await asyncio.to_thread(release)
        assert not holder
    asyncio.run(scenario())
