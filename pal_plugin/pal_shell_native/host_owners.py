"""Native route handles and views; no Python routing state tables."""
from collections.abc import MutableMapping
from functools import lru_cache
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import sysconfig
import sys
import asyncio
import threading
from pal_shell_contracts.package_layout import packaged_hub


@lru_cache(maxsize=1)
def load_host():
    root = Path(__file__).resolve().parent.parent
    if not (root / 'backend').exists():
        if (root / '.pal-package.json').is_file():
            raise ImportError('packaged shell host owners are missing')
        import _pal_shell_host
        return _pal_shell_host
    suffix = sysconfig.get_config_var('EXT_SUFFIX')
    path = packaged_hub(root) / ('_pal_shell_host' + (suffix or ''))
    if not suffix or not path.is_file():
        raise ImportError('shell package has no native host owners for this interpreter')
    spec = spec_from_file_location('_pal_shell_host', path)
    if spec is None or spec.loader is None:
        raise ImportError('cannot load shell host owners')
    # A single-phase extension loader can publish its module in sys.modules.
    # Keep this plugin generation private, including on a failed initialization.
    missing = object()
    previous = sys.modules.get('_pal_shell_host', missing)
    try:
        module = module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if previous is missing:
            sys.modules.pop('_pal_shell_host', None)
        else:
            sys.modules['_pal_shell_host'] = previous
    return module


_TEXT = frozenset(('epoch', 'operation_id', 'origin_turn', 'output_id', 'kind', 'binding', 'target_name'))
_NUMBER = frozenset(('target', 'native_id', 'public_id'))


class Ticket:
    """An owning reference to a record in one native route registry."""
    __slots__ = ('_native', '_handle')

    @classmethod
    def _wrap(cls, native, handle, *, transferred=False):
        try:
            result = cls.__new__(cls)
        except BaseException:
            if transferred:
                native.release(handle)
            raise
        object.__setattr__(result, '_handle', 0)
        object.__setattr__(result, '_native', native)
        if not transferred:
            native.retain(handle)
        object.__setattr__(result, '_handle', handle)
        return result

    def __getattr__(self, name):
        if name in _TEXT:
            return self._native.read_text(self._handle, name)
        if name in _NUMBER:
            return self._native.read_number(self._handle, name)
        if name == 'latest_result':
            return json.loads(self._native.read_text(self._handle, name))
        raise AttributeError(name)

    def __setattr__(self, name, value):
        if name in _TEXT:
            self._native.write_text(self._handle, name, value)
        elif name in _NUMBER:
            self._native.write_number(self._handle, name, value)
        elif name == 'latest_result':
            self._native.write_text(self._handle, name, json.dumps(value, ensure_ascii=False, separators=(',', ':')))
        else:
            raise AttributeError(name)

    def __del__(self):
        try:
            handle = object.__getattribute__(self, '_handle')
        except AttributeError:
            return
        if handle:
            object.__setattr__(self, '_handle', 0)
            self._native.release(handle)

    def __copy__(self):
        return self._wrap(self._native, self._handle)

    def __deepcopy__(self, memo):
        result = self.__copy__()
        memo[id(self)] = result
        return result


class TicketIndex(MutableMapping):
    def __init__(self, native, sessions, removed=None):
        self.native, self.sessions, self.removed = native, sessions, removed

    def _key(self, key):
        return (key, '') if self.sessions else (0, key)

    def __getitem__(self, key):
        handle = self.native.lookup(self.sessions, *self._key(key))
        if not handle:
            raise KeyError(key)
        return Ticket._wrap(self.native, handle)

    def __contains__(self, key):
        return bool(self.native.lookup(self.sessions, *self._key(key)))

    def __setitem__(self, key, ticket):
        if not isinstance(ticket, Ticket) or ticket._native is not self.native:
            raise ValueError('ticket belongs to another route owner')
        previous = self.native.lookup(self.sessions, *self._key(key))
        self.native.bind(self.sessions, *self._key(key), ticket._handle)
        if previous and previous != ticket._handle and self.removed is not None:
            self.removed(previous)
        self.native.changed()

    def __delitem__(self, key):
        handle = self.native.detach(self.sessions, *self._key(key))
        if not handle:
            raise KeyError(key)
        if self.removed is not None:
            self.removed(handle)
        self.native.release(handle)
        self.native.changed()

    def pop(self, key, *default):
        handle = self.native.detach(self.sessions, *self._key(key))
        if handle:
            if self.removed is not None:
                self.removed(handle)
            ticket = Ticket._wrap(self.native, handle, transferred=True)
            self.native.changed()
            return ticket
        if default:
            return default[0]
        raise KeyError(key)

    def __iter__(self):
        return iter(key for key, handle in self.native.index(self.sessions))

    def __len__(self):
        return self.native.index_count(self.sessions)

    def items(self):
        return [(key, Ticket._wrap(self.native, handle)) for key, handle in self.native.index(self.sessions)]

    def values(self):
        return [ticket for key, ticket in self.items()]


class Cursors:
    def __init__(self, native):
        self.native = native

    def get(self, key, default=0):
        return self.native.cursor(*key)

    def __setitem__(self, key, value):
        self.native.set_cursor(*key, value)

    def __len__(self):
        return len(self.native.cursors())

    def clear(self):
        self.native.clear_cursors()


class _LazyOwner:
    """No remote state exists before first use; local sandbox needs no host DSO."""
    _empty_reads = {
        'index': lambda *args: [], 'index_count': lambda *args: 0,
        'lookup': lambda *args: 0, 'detach': lambda *args: 0,
        'count': lambda: 0, 'epochs': lambda: ({}, {}),
        'cursor': lambda *args: 0, 'cursors': lambda: {},
        'clear_cursors': lambda: None,
        'context_index': lambda: [], 'context_present': lambda *args: False,
        'work': lambda *args: False, 'poll_groups': lambda *args: [],
        'execution_records': lambda *args: [], 'consumed': lambda *args: False,
    }

    def __init__(self, changed=None):
        self.owner = None
        self.changed_callback = changed
        self.thread = None
        self.loop = None

    def changed(self):
        if self.changed_callback is not None:
            self.changed_callback()

    def release(self, handle):
        if self.owner is None:
            return
        if threading.get_ident() != self.thread and self.loop is not None and self.loop.is_running():
            # Finalizers may run on a physical callback thread. The posted
            # bound method pins the native facade until its owner retires it.
            self.loop.call_soon_threadsafe(self.owner.release, handle)
            return
        self.owner.release(handle)

    def __getattr__(self, name):
        if self.owner is None:
            if name in self._empty_reads:
                return self._empty_reads[name]
            module = load_host()
            if getattr(module, 'ROUTE_REGISTRY_VERSION', 0) != 3:
                raise ImportError('shell native route registry version mismatch')
            self.owner = module.RouteRegistry(True)
            self.thread = threading.get_ident()
            try:
                self.loop = asyncio.get_running_loop()
            except RuntimeError:
                pass
        return getattr(self.owner, name)


class OperationContext(MutableMapping):
    """Owning Pal associations projected alongside native route policy."""
    __slots__ = ('index', 'handle')

    def __init__(self, index, handle):
        self.index, self.handle = index, handle

    def _policy(self):
        if not self.index.native.context_present(self.handle):
            raise KeyError('retired route context')
        return self.index.native.context_values(self.handle)

    def __getitem__(self, key):
        policy = self._policy()
        return policy[key] if key in self.index.fields else self.index.payloads.get(self.handle, {})[key]

    def __iter__(self):
        yield from self._policy()
        yield from self.index.payloads.get(self.handle, {})

    def __len__(self):
        return sum(1 for _ in self)

    def __setitem__(self, key, value):
        self.update({key: value})

    def __delitem__(self, key):
        self._policy()
        if key in self.index.fields:
            raise TypeError('native route policy cannot be removed from a live operation')
        del self.index.payloads[self.handle][key]

    def update(self, other=(), **kwargs):
        self._policy()
        self.index._write(self.handle, {**dict(other), **kwargs}, replace=False)


class OperationContexts(MutableMapping):
    def __init__(self, native):
        self.native = native
        self.payloads = {}
        self._fields = None

    @property
    def fields(self):
        if self._fields is None:
            self._fields = frozenset(load_host().ROUTE_POLICY_FIELDS)
        return self._fields

    def _handle(self, key):
        handle = self.native.lookup(False, 0, key)
        if not handle:
            raise KeyError(key)
        return handle

    def __getitem__(self, key):
        handle = self._handle(key)
        if not self.native.context_present(handle):
            raise KeyError(key)
        return OperationContext(self, handle)

    def __setitem__(self, key, value):
        self._write(self._handle(key), dict(value), replace=True)

    def _write(self, handle, values, *, replace):
        for key, field, read in (('target', 'target', self.native.read_number), ('origin_turn', 'origin_turn', self.native.read_text)):
            if key in values and values[key] != read(handle, field):
                raise ValueError('route context cannot change its captured target or originating turn')
        policy = {key: value for key, value in values.items() if key in self.fields and key not in {'target', 'origin_turn'}}
        previous = self.payloads.get(handle)
        payload = {**({} if replace else previous or {}), **{key: value for key, value in values.items() if key not in self.fields}}
        self.payloads[handle] = payload
        try:
            if self.native.context_update(handle, policy) != 0:
                raise RuntimeError('native route policy refused this transition')
        except BaseException:
            if previous is None:
                self.payloads.pop(handle, None)
            else:
                self.payloads[handle] = previous
            raise
        self.native.changed()

    def __delitem__(self, key):
        handle = self._handle(key)
        if not self.native.context_present(handle):
            raise KeyError(key)
        self.native.context_erase(handle)
        self.discard(handle)
        self.native.changed()

    def __iter__(self):
        return iter(key for key, handle in self.native.context_index())

    def __len__(self):
        return len(self.native.context_index())

    def discard(self, handle):
        self.payloads.pop(handle, None)

    def prune(self):
        for handle in tuple(self.payloads):
            if not self.native.context_present(handle):
                self.discard(handle)


class Routes:
    def __init__(self, changed=None):
        self.native = _LazyOwner(changed)
        self.contexts = OperationContexts(self.native)
        self.operations = TicketIndex(self.native, False, self.contexts.discard)
        self.tickets = TicketIndex(self.native, True)
        self.cursors = Cursors(self.native)

    def ticket(self, target, epoch, operation_id, origin_turn, native_id=0, output_id='', public_id=0,
               kind='execution', latest_result=None, binding='', target_name=''):
        handle = self.native.create(target, epoch, operation_id, origin_turn, kind)
        ticket = Ticket._wrap(self.native, handle, transferred=True)
        ticket.native_id, ticket.output_id, ticket.public_id = native_id, output_id, public_id
        ticket.latest_result, ticket.binding, ticket.target_name = latest_result, binding, target_name
        return ticket

    def adopt(self, ticket, result):
        from pal_shell_contracts import RemoteFailure
        code, session, serialized = self.native.adopt(ticket._handle, result,
            json.dumps(result, ensure_ascii=False, separators=(',', ':')))
        if code:
            self.contexts.prune()
            if code == 3:
                raise RemoteFailure('runtime_changed', 'Remote result belongs to another Runtime', effect='unknown')
            if code == 4:
                raise RemoteFailure('output_released', 'Session output was released while awaiting this response', effect='applied')
            raise RuntimeError(f'native route adoption refused: {code}')
        return json.loads(serialized)

    def event_owner(self, target, epoch, execution, session):
        decision, handle = self.native.event_owner(target, epoch, execution, session)
        return decision, Ticket._wrap(self.native, handle) if handle else None

    def retire_output(self, ticket):
        try:
            self.native.retire_output(ticket._handle)
        finally:
            self.contexts.prune()

    @property
    def worker_epochs(self):
        return self.native.epochs()[0]

    @property
    def retired_worker_epochs(self):
        return self.native.epochs()[1]
