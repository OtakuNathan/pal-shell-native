"""Portal handles for native claims and coverage; Python owns payload DTOs only."""
from .host_owners import load_host


class NativeObservationError(RuntimeError):
    def __init__(self, code):
        super().__init__(f'native observation ledger refused: {code}')
        self.code = code


def _checked(reply, *, accepted=()):
    code = reply if type(reply) is int else reply[0]
    if code != 0 and code not in accepted:
        raise NativeObservationError(code)
    return reply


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
    def __init__(self, *, check_state, check_order, binding=None):
        module = binding if binding is not None else load_host()
        if getattr(module, 'OBSERVATION_LEDGER_VERSION', 0) != 5:
            raise ImportError('matching native observation ledger required')
        self.session_fields = frozenset(module.SESSION_POLICY_FIELDS)
        self.native = module.ObservationLedger(True)
        self.check_state, self.check_order = check_state, check_order
        # Opaque native IDs and owning host DTO associations; no coverage or
        # claim decision is retained in this map.
        self.handles = {}
        self.covered = CoverageView(self)

    def work_begin(self, sid, event=None):
        node = self.handles.get(self.identity(event)) if event is not None else None
        if event is not None and node is None:
            return None
        reply = self.native.work_begin(str(sid), event is not None, node[0] if node else 0)
        handed_off = False
        try:
            _checked(reply, accepted=(2, 3, 7))
            handed_off = True
            return reply if reply[0] == 0 else None
        finally:
            if not handed_off and reply[0] == 0:
                self.work_abort(reply[1])

    def work_start(self, ticket):
        return _checked(self.native.work_start(ticket), accepted=(2, 3, 7, 9)) == 0

    def work_finish(self, ticket):
        return _checked(self.native.work_finish(ticket), accepted=(2, 3, 7, 9)) == 0

    def work_abort(self, ticket):
        _checked(self.native.work_abort(ticket), accepted=(2, 3, 9))

    def ready(self):
        return bool(_checked(self.native.ready(), accepted=(9,))[1])

    def capture(self, raw):
        reply = None
        handed_off = False
        try:
            reply = self.native.capture(str(raw['session_id']), raw)
            _checked(reply, accepted=(3,))
            handed_off = True
            return reply if reply[0] == 0 else None
        except (TypeError, NativeObservationError) as exc:
            if isinstance(exc, NativeObservationError) and exc.code != 1:
                raise
            # Portal reports an argument conversion failure as TypeError. The
            # existing native, read-only codecs preserve precise counter/clock
            # diagnostics on this cold error path. Never retry or publish facts.
            self.check_order(raw, raw)
            self.check_state(raw)
            raise
        finally:
            if not handed_off and reply is not None and reply[0] == 0:
                code = self.native.discard_capture(reply[1])
                if code not in (0, 2, 9):
                    raise NativeObservationError(code)

    def publish_capture(self, stamp):
        _checked(self.native.publish_capture(stamp))

    def discard_capture(self, stamp):
        _checked(self.native.discard_capture(stamp), accepted=(2,9))

    def matches_snapshot(self, raw):
        return _checked(self.native.matches_snapshot(str(raw['session_id']), raw), accepted=(2,7)) == 0

    @staticmethod
    def identity(event):
        from .observations import event_metadata
        return event_metadata(event)['event_id']

    @staticmethod
    def key(raw):
        return f"{raw.get('runtime_epoch', 'local')}:{raw['session_id']}"

    def offer(self, event, revision):
        raw, identity = event.result, self.identity(event)
        reply = self.native.offer(str(event.session_id), self.key(raw), identity,
            revision, raw)
        try:
            code, handle, _ = _checked(reply, accepted=(3,))
            if code == 3:
                return False
            if identity not in self.handles:
                self.handles[identity] = (handle, 0, event.session_id)
            return True
        except BaseException:
            if reply[0] == 0 and reply[2]:
                self.native.retire(reply[1])
            raise

    def prepared(self, event, *, expected=None):
        handle = self.handles.get(self.identity(event))
        return (handle is not None and (expected is None or handle[0] == expected)
            and _checked(self.native.prepared(handle[0]), accepted=(2, 7)) == 0)

    def eligible(self, event, *, ready, claimed):
        handle = self.handles.get(self.identity(event))
        return handle is not None and _checked(self.native.eligible(handle[0], ready, claimed), accepted=(2, 3, 7)) == 0

    def claim(self, event):
        identity = self.identity(event)
        handle = self.handles.get(identity)
        if handle is None:
            return False
        reply = self.native.claim(handle[0])
        try:
            code, number, generation = _checked(reply, accepted=(2, 3, 7))
            if code:
                return False
            self.handles[identity] = (number, generation, event.session_id)
        except BaseException:
            if reply[0] == 0:
                self.native.release(reply[1], reply[2])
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

    def retire(self, identity, *, expected=None):
        handle = self.handles.get(identity)
        if handle is not None and (expected is None or handle[0] == expected):
            code = _checked(self.native.retire(handle[0]), accepted=(2, 7))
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

    def session_work(self, target=None):
        return _checked(self.native.session_work(target is not None, target or 0), accepted=(9,))[1]

    def session_scope(self, sid):
        return _checked(self.native.session_scope(str(sid)), accepted=(9,))[1]
