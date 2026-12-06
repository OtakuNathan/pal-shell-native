"""Host DTO associations with native-owned session policy fields."""
from collections.abc import MutableMapping

from .observation_ledger import NativeObservationError, _checked


class OutputOffsets(MutableMapping):
    def __init__(self, context):
        self.context = context

    def _value(self):
        return self.context._get_policy('output_offsets')

    def __getitem__(self, key):
        return self._value()[key]

    def __iter__(self):
        return iter(self._value())

    def __len__(self):
        return len(self._value())

    def __setitem__(self, key, value):
        current = self._value()
        current[key] = value
        self.context['output_offsets'] = current

    def __delitem__(self, key):
        if key not in self._value():
            raise KeyError(key)
        raise TypeError('delivered output progress cannot be removed from a live session')


class SessionContext(MutableMapping):
    __slots__ = ('index', 'stamp', 'payload')

    def __init__(self, index, stamp, payload):
        self.index, self.stamp, self.payload = index, stamp, payload

    def _get_policy(self, key):
        code, value = self.index.native.session_get(self.stamp, key)
        if code == 2:
            raise KeyError(key)
        _checked(code)
        return value

    def __getitem__(self, key):
        if key in self.index.fields:
            value = self._get_policy(key)
            return OutputOffsets(self) if key == 'output_offsets' else value
        return self.payload[key]

    def __iter__(self):
        yield from self.payload
        for key in self.index.fields:
            try:
                self._get_policy(key)
            except KeyError:
                continue
            yield key

    def __len__(self):
        return sum(1 for _ in self)

    def __bool__(self):
        return bool(self.payload) or len(self) != 0

    def __setitem__(self, key, value):
        self.update({key: value})

    def __delitem__(self, key):
        if key in self.index.fields:
            code = self.index.native.session_unset(self.stamp, key)
            if code == 2:
                raise KeyError(key)
            _checked(code)
        else:
            del self.payload[key]

    def update(self, other=(), **kwargs):
        values = {**dict(other), **kwargs}
        policy = {key: dict(value) if key == 'output_offsets' else value
            for key, value in values.items() if key in self.index.fields}
        payload = {**self.payload, **{key: value for key, value in values.items() if key not in self.index.fields}}
        code = self.index.native.session_update(self.stamp, policy)
        _checked(code, accepted=(3,))
        if code == 0:
            self.payload = payload

    def snapshot(self):
        return {key: dict(value) if isinstance(value, OutputOffsets) else value for key, value in self.items()}

    def __deepcopy__(self, memo):
        from copy import deepcopy
        return deepcopy(self.snapshot(), memo)


class SessionContexts(MutableMapping):
    def __init__(self, ledger):
        self.native = ledger.native
        from .host_owners import load_host
        self.fields = frozenset(load_host().SESSION_POLICY_FIELDS)
        self.contexts = {}

    def __getitem__(self, sid):
        return self.contexts[sid]

    def __iter__(self):
        return iter(self.contexts)

    def __len__(self):
        return len(self.contexts)

    def __setitem__(self, sid, value):
        if type(sid) is not int or not 0 < sid < 2**64:
            raise ValueError('native session ID must be a positive unsigned integer')
        data = value.snapshot() if isinstance(value, SessionContext) else dict(value)
        policy = {key: dict(item) if key == 'output_offsets' else item for key, item in data.items() if key in self.fields}
        payload = {key: item for key, item in data.items() if key not in self.fields}
        previous = self.contexts.get(sid)
        reply = self.native.session_prepare(str(sid), policy)
        published = False
        try:
            code, stamp, _ = _checked(reply)
            context = SessionContext(self, stamp, payload)
            self.contexts[sid] = context
            _checked(self.native.session_publish(stamp))
            published = True
        finally:
            if not published and reply[0] == 0:
                code = self.native.session_discard(reply[1])
                if code not in (0, 2, 9):
                    raise NativeObservationError(code)
                if previous is None:
                    self.contexts.pop(sid, None)
                else:
                    self.contexts[sid] = previous

    def __delitem__(self, sid):
        context = self.contexts[sid]
        _checked(self.native.forget(str(sid)), accepted=(9,))
        _checked(self.native.session_erase(context.stamp), accepted=(2, 9))
        del self.contexts[sid]

    def pop(self, sid, *default):
        if sid not in self.contexts:
            if default:
                return default[0]
            raise KeyError(sid)
        value = self.contexts[sid].snapshot()
        del self[sid]
        return value

    def clear(self):
        for sid in tuple(self.contexts):
            del self[sid]
