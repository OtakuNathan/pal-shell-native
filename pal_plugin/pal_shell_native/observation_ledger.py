"""Portal handles for native claims and coverage; Python owns payload DTOs only."""
from .host_owners import load_host


def _checked(reply, *, accepted=()):
    code, value, generation = (reply, 0, 0) if type(reply) is int else reply
    if code != 0 and code not in accepted:
        raise RuntimeError(f'native observation ledger refused: {code}')
    return code, value, generation


class CoverageView:
    def __init__(self, ledger):
        self.ledger = ledger

    def __len__(self):
        return _checked(self.ledger.native.coverage_count(), accepted=(9,))[1]

    def get(self, key, default=None):
        code, value, _ = _checked(self.ledger.native.frontier(key), accepted=(2, 9))
        return value if code == 0 else default

    def __getitem__(self, key):
        value = self.get(key)
        if value is None:
            raise KeyError(key)
        return value


class NativeObservationLedger:
    def __init__(self):
        module = load_host()
        if getattr(module, 'OBSERVATION_LEDGER_VERSION', 0) != 1:
            raise ImportError('matching native observation ledger required')
        self.native = module.ObservationLedger(True)
        # Opaque native IDs and owning host DTO associations; no coverage or
        # claim decision is retained in this map.
        self.handles = {}
        self.covered = CoverageView(self)

    @staticmethod
    def identity(event):
        from .observations import event_metadata
        return event_metadata(event)['event_id']

    @staticmethod
    def key(raw):
        return f"{raw.get('runtime_epoch', 'local')}:{raw['session_id']}"

    def offer(self, event, revision):
        raw, identity = event.result, self.identity(event)
        code, handle, _ = _checked(self.native.offer(str(event.session_id), self.key(raw), identity,
            raw.get('event_sequence', 0), revision, raw.get('stdout_total', 0), raw.get('stderr_total', 0)), accepted=(3,))
        if code == 3:
            return False
        if identity not in self.handles:
            try:
                self.handles[identity] = (handle, 0, event.session_id)
            except BaseException:
                self.native.retire(handle)
                raise
        return True

    def prepared(self, event):
        handle = self.handles.get(self.identity(event))
        return handle is not None and _checked(self.native.prepared(handle[0]), accepted=(2, 7))[0] == 0

    def eligible(self, event, *, ready, claimed):
        handle = self.handles.get(self.identity(event))
        return handle is not None and _checked(self.native.eligible(handle[0], ready, claimed), accepted=(2, 3, 7))[0] == 0

    def claim(self, event):
        identity = self.identity(event)
        handle = self.handles.get(identity)
        if handle is None:
            return False
        code, number, generation = _checked(self.native.claim(handle[0]), accepted=(2, 3, 7))
        if code:
            return False
        try:
            self.handles[identity] = (number, generation, event.session_id)
        except BaseException:
            self.native.release(number, generation)
            raise
        return True

    def release(self, event):
        handle = self.handles.get(self.identity(event))
        if handle is not None:
            _checked(self.native.release(*handle[:2]), accepted=(2, 7, 8))

    def finish(self, event, *, delivered, event_covered=False):
        handle = self.handles.get(self.identity(event))
        if handle is None or not handle[1]:
            if self.covered.get(self.key(event.result), -1) >= event.result.get('event_sequence', 0):
                return
            raise RuntimeError('observation completion has no native claim')
        _checked(self.native.finish(*handle[:2], delivered, event_covered), accepted=(7,))

    def acknowledge(self, event):
        handle = self.handles.get(self.identity(event))
        if handle is not None:
            _checked(self.native.acknowledge(*handle[:2]), accepted=(2, 7, 8))
            self.retire(self.identity(event))

    def retire(self, identity):
        handle = self.handles.get(identity)
        if handle is not None:
            code, _, _ = _checked(self.native.retire(handle[0]), accepted=(2, 7))
            # Committed output remains retained until its actual native ACK.
            if code != 7:
                self.handles.pop(identity, None)

    def cover(self, raw):
        _checked(self.native.cover(str(raw['session_id']), self.key(raw), raw.get('event_sequence', 0)))

    def forget(self, sid):
        _checked(self.native.forget(str(sid)))
        for identity, handle in tuple(self.handles.items()):
            if handle[2] == sid:
                self.handles.pop(identity)

    def close(self):
        _checked(self.native.close())
        self.handles.clear()
