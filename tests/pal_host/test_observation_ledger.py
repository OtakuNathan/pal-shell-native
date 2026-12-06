"""The Portal boundary never lets a foreign thread borrow the host owner."""
import threading

import _pal_shell_host as native


def test_native_observation_ledger_rejects_foreign_thread_reads_and_writes():
    assert native.OBSERVATION_LEDGER_VERSION == 1
    ledger = native.ObservationLedger(True)
    replies = []
    thread = threading.Thread(target=lambda: replies.extend((
        ledger.offer('7', 'epoch:7', 'wrong', 1, 1, 4, 0), ledger.frontier('epoch:7'), ledger.close())))
    thread.start()
    thread.join(3)
    assert not thread.is_alive() and [reply[0] if type(reply) is tuple else reply for reply in replies] == [10, 10, 10]
    code, handle, _ = ledger.offer('7', 'epoch:7', 'correct', 1, 1, 4, 0)
    assert code == 0 and handle
    assert ledger.prepared(handle) == 0
    code, _, old = ledger.claim(handle)
    assert code == 0 and old
    assert ledger.release(handle, old) == 0
    code, _, current = ledger.claim(handle)
    assert code == 0 and current != old
    assert ledger.finish(handle, old, True, True) == 8
    assert ledger.frontier('epoch:7')[0] == 2
    assert ledger.finish(handle, current, True, True) == 0
    assert ledger.frontier('epoch:7') == (0, 1, 0)
    assert ledger.close() == 0 and ledger.eligible(handle, True, False) == 9
