"""The Portal boundary never lets a foreign thread borrow the host owner."""
import threading
import random
import pytest

import _pal_shell_host as native


def test_native_observation_ledger_rejects_foreign_thread_reads_and_writes():
    assert native.OBSERVATION_LEDGER_VERSION == 5
    ledger = native.ObservationLedger(True)
    replies = []
    thread = threading.Thread(target=lambda: replies.extend((
        ledger.offer('7', 'epoch:7', 'wrong', 1, {'status':'running','event_sequence':1,'stdout_total':4}), ledger.frontier('epoch:7'),
        ledger.session_prepare('7', {'committed': True}), ledger.session_get(1, 'committed'), ledger.session_work(False, 0),
        ledger.work_begin('7', False, 0), ledger.ready(),
        ledger.pending_prepare('call', 'turn', '', {'status': 'exited'}, 8), ledger.pending_flags(1),
        ledger.pending_mark(1, 1), ledger.pending_reserve(1, 5), ledger.pending_commit(1), ledger.pending_erase(1),
        ledger.pending_work(False, 0), ledger.pending_matching({'status': 'exited'}, True), ledger.session_scope('7'), ledger.pending_clear(), ledger.close())))
    thread.start()
    thread.join(3)
    # Commit uses a signed small-integer action receipt; other methods use positive codes.
    assert not thread.is_alive()
    assert [abs(reply[0] if type(reply) is tuple else reply) for reply in replies] == [10] * 18
    code, stamp, _ = ledger.session_prepare('7', {'committed': True})
    assert code == 0 and ledger.session_publish(stamp) == 0
    code, handle, _ = ledger.offer('7', 'epoch:7', 'correct', 1, {'status':'running','event_sequence':1,'stdout_total':4})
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


def test_snapshot_revision_matches_reference_projection_without_python_state_ownership():
    from pal_shell_native.role_observation import semantic_state
    rng = random.Random(20261206)
    ledger = native.ObservationLedger(True)
    for index in range(160):
        before = dict(session_id=7, status='running', returncode=None, event_sequence=1, stdout_total=4,
            elapsed_ms=10, remaining_ms=90, wake_remaining_ms=40, has_deadline=True, has_wake=True)
        after = dict(before, event_sequence=2, stdout_total=8)
        key, value = rng.choice((('status', 'exited'), ('returncode', 0), ('error', '失败\0😀'),
            ('observation_error', None), ('target', 'local'), ('watching', True), ('has_wake', False),
            ('elapsed_ms', 11), ('remaining_ms', 89), ('wake_remaining_ms', 39), ('has_deadline', 1)))
        after[key] = value
        if index % 3 == 0:
            after.update(elapsed_ms=11, remaining_ms=89, wake_remaining_ms=39)
        code, stamp, revision = ledger.capture('7', before)
        assert code == 0 and revision == 1
        assert ledger.publish_capture(stamp) == 0
        assert ledger.matches_snapshot('7', before) == 0
        expected = 1 + (semantic_state(before) != semantic_state(after))
        code, stamp, revision = ledger.capture('7', after)
        assert code == 0 and revision == expected, (index, before, after)
        assert ledger.publish_capture(stamp) == 0
        assert ledger.matches_snapshot('7', before) == (0 if expected == 1 else 7)
        assert ledger.matches_snapshot('7', after) == 0
        assert ledger.forget('7') == 0
    assert ledger.close() == 0


def test_malformed_snapshot_input_cannot_replace_current_native_facts():
    ledger = native.ObservationLedger(True)
    before = dict(session_id=7, status='running', event_sequence=1, stdout_total=4)
    code, stamp, revision = ledger.capture('7', before)
    assert code == 0 and revision == 1 and ledger.publish_capture(stamp) == 0
    for key, value, error in (('stdout_total', None, TypeError), ('event_sequence', -1, TypeError),
            ('status', None, TypeError), ('error', [], TypeError)):
        with pytest.raises(error):
            ledger.capture('7', {**before, key: value})
        assert ledger.matches_snapshot('7', before) == 0
    assert ledger.capture('7', {**before, 'has_deadline': True, 'elapsed_ms': 2**64 - 1, 'remaining_ms': 1})[0] == 1
    assert ledger.matches_snapshot('7', before) == 0
    assert ledger.close() == 0
