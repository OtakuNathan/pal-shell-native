"""Owning host payloads associated with stamped native output decisions."""
from collections.abc import MutableMapping

from .observation_ledger import NativeObservationError, _checked
from .output_contract import PendingOutput


class PendingView:
    __slots__ = ('index', 'stamp', '_result', '_turn', '_recovery', '_raw', '_failure')

    def __init__(self, index, stamp, value):
        self.index, self.stamp = index, stamp
        self._result = dict(value.result)
        self._turn, self._recovery = value.turn_id, value.recovery_of
        self._raw, self._failure = value.raw, value.failure

    def _flags(self):
        code, flags, _ = _checked(self.index.native.pending_flags(self.stamp), accepted=(2,))
        if code == 2:
            raise KeyError('retired pending output')
        return flags

    def _mark(self, flag, value):
        if not value:
            if self._flags() & flag:
                raise ValueError('pending output evidence cannot be withdrawn')
            return
        _checked(self.index.native.pending_mark(self.stamp, flag))

    # Result metadata is an owning copy. Mutating a caller's DTO cannot change
    # the native target/epoch/output identity or a later release callback.
    @property
    def result(self):
        return dict(self._result)

    @property
    def turn_id(self):
        return self._turn

    @property
    def recovery_of(self):
        return self._recovery

    prepared = property(lambda self: bool(self._flags() & 1), lambda self, value: self._mark(1, value))
    delivered = property(lambda self: bool(self._flags() & 2), lambda self, value: self._mark(2, value))
    covers_output = property(lambda self: bool(self._flags() & 8))
    borrowed = property(lambda self: bool(self._flags() & 16))

    @property
    def raw(self):
        return self._raw

    @raw.setter
    def raw(self, value):
        previous = self._raw
        self._raw = value
        try:
            self._mark(32, value is not None)
        except BaseException:
            self._raw = previous
            raise

    @property
    def failure(self):
        return self._failure if self._flags() & 4 else ''

    @failure.setter
    def failure(self, value):
        if not isinstance(value, str):
            raise TypeError('output failure must be text')
        previous = self._failure
        self._failure = value
        try:
            self._mark(4, bool(value))
        except BaseException:
            self._failure = previous
            raise

    def snapshot(self):
        flags = self._flags()
        return PendingOutput(self.result, self._turn, self._raw, bool(flags & 1), self._recovery,
            bool(flags & 2), self._failure if flags & 4 else '', bool(flags & 8), bool(flags & 16))


class PendingOutputs(MutableMapping):
    def __init__(self, ledger):
        self.native = ledger.native
        self.payloads = {}

    def __getitem__(self, call):
        value = self.payloads[call]
        code = _checked(self.native.pending_flags(value.stamp), accepted=(2, 9))[0]
        if code:
            self.payloads.pop(call, None)
            raise KeyError(call)
        return value

    def __iter__(self):
        # This map holds owning DTO associations only. Native retirement is
        # authoritative even if an obsolete association has not been swept yet.
        for call in tuple(self.payloads):
            try:
                self[call]
            except KeyError:
                continue
            yield call

    def __len__(self):
        return _checked(self.native.pending_work(False, 0), accepted=(9,))[2]

    def __setitem__(self, call, value):
        value = value.snapshot() if isinstance(value, PendingView) else value
        flags = (int(bool(value.prepared)) | int(bool(value.delivered)) * 2 | int(bool(value.failure)) * 4 |
            int(bool(value.covers_output)) * 8 | int(bool(value.borrowed)) * 16 | int(value.raw is not None) * 32)
        # Construct all owning payloads before native admission/publication.
        context = PendingView(self, 0, value)
        previous = self.payloads.get(call)
        reply = self.native.pending_prepare(call, value.turn_id, value.recovery_of, context.result, flags)
        published = False
        try:
            _, context.stamp, _ = _checked(reply)
            self.payloads[call] = context
            _checked(self.native.pending_publish(context.stamp))
            published = True
        finally:
            if not published and reply[0] == 0:
                _checked(self.native.pending_discard(reply[1]), accepted=(2, 9))
                if previous is None:
                    self.payloads.pop(call, None)
                else:
                    self.payloads[call] = previous

    def __delitem__(self, call):
        value = self[call]
        _checked(self.native.pending_erase(value.stamp), accepted=(2, 9))
        del self.payloads[call]

    def setdefault(self, call, default=None):
        try:
            return self[call]
        except KeyError:
            self[call] = default
            return self[call]

    def pop(self, call, *default):
        try:
            value = self[call].snapshot()
        except KeyError:
            if default:
                return default[0]
            raise
        del self[call]
        return value

    def clear(self):
        _checked(self.native.pending_clear(), accepted=(9,))
        self.payloads.clear()

    def work(self, target=None):
        return _checked(self.native.pending_work(target is not None, target or 0), accepted=(9,))[1]

    def reserve(self, call, limit):
        return _checked(self.native.pending_reserve(self[call].stamp, limit), accepted=(5,)) == 0

    def matching(self, raw, *, retire=False):
        return _checked(self.native.pending_matching(raw, retire), accepted=(9,))[1]

    def commit(self, call):
        try:
            view = self[call]
        except KeyError:
            return None
        # Prepare receipt/payload before the native turn can retire the view.
        receipt = [0, view.snapshot(), _checked(self.native.pending_flags(view.stamp))[2]]
        action = self.native.pending_commit(view.stamp)
        if action < 0:
            raise NativeObservationError(-action)
        receipt[0] = action
        return receipt
