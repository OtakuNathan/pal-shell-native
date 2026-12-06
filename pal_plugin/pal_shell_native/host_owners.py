"""Native route handles and views; no Python routing state tables."""
from collections.abc import MutableMapping
from functools import lru_cache
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import sysconfig
import sys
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
    def __init__(self, native, sessions):
        self.native, self.sessions = native, sessions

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
        self.native.bind(self.sessions, *self._key(key), ticket._handle)

    def __delitem__(self, key):
        handle = self.native.detach(self.sessions, *self._key(key))
        if not handle:
            raise KeyError(key)
        self.native.release(handle)

    def pop(self, key, *default):
        handle = self.native.detach(self.sessions, *self._key(key))
        if handle:
            return Ticket._wrap(self.native, handle, transferred=True)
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
    }

    def __init__(self):
        self.owner = None

    def __getattr__(self, name):
        if self.owner is None:
            if name in self._empty_reads:
                return self._empty_reads[name]
            module = load_host()
            if getattr(module, 'ROUTE_REGISTRY_VERSION', 0) != 1:
                raise ImportError('shell native route registry version mismatch')
            self.owner = module.RouteRegistry(True)
        return getattr(self.owner, name)


class Routes:
    def __init__(self):
        self.native = _LazyOwner()
        self.operations = TicketIndex(self.native, False)
        self.tickets = TicketIndex(self.native, True)
        self.cursors = Cursors(self.native)

    def ticket(self, target, epoch, operation_id, origin_turn, native_id=0, output_id='', public_id=0,
               kind='execution', latest_result=None, binding='', target_name=''):
        handle = self.native.create(target, epoch, operation_id, origin_turn, kind)
        ticket = Ticket._wrap(self.native, handle, transferred=True)
        ticket.native_id, ticket.output_id, ticket.public_id = native_id, output_id, public_id
        ticket.latest_result, ticket.binding, ticket.target_name = latest_result, binding, target_name
        return ticket

    @property
    def worker_epochs(self):
        return self.native.epochs()[0]

    @property
    def retired_worker_epochs(self):
        return self.native.epochs()[1]
