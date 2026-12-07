"""The dict-shaped facade owns host DTOs; the native owner owns policy."""
from types import SimpleNamespace
import asyncio

import pytest
import _pal_shell_host as native

from pal_shell_native.observation_ledger import NativeObservationError
from pal_shell_native.session_contexts import SessionContexts


@pytest.fixture
def contexts():
    owner = native.ObservationLedger(True)
    index = SessionContexts(SimpleNamespace(native=owner, session_fields=frozenset(native.SESSION_POLICY_FIELDS)))
    try:
        yield owner, index
    finally:
        owner.close()


def test_context_payload_cannot_replace_native_policy_or_nested_offsets(contexts):
    owner, index = contexts
    source = dict(committed=True, watching=True, target=0, latest_status='running', output_offsets={}, budget=object())
    index[7] = source
    context = index[7]
    source['watching'] = False
    assert context['watching'] is True
    assert not set(context.payload) & set(native.SESSION_POLICY_FIELDS)
    context['output_offsets']['stdout'] = 8
    assert dict(context['output_offsets']) == {'stdout': 8}
    context['output_offsets'] = {'stdout': 3, 'stderr': 10}
    assert dict(context['output_offsets']) == {'stdout': 8, 'stderr': 10}
    with pytest.raises(TypeError):
        del context['output_offsets']['stdout']
    context.payload['watching'] = False
    assert context['watching'] is True
    context.payload.clear()
    assert context['committed'] is True and context['watching'] is True
    context.update(watching=False, watch_generation=2)
    assert owner.session_work(False, 0)[1] == 1
    assert owner.session_work(True, 1)[1] == 0
    assert dict(context['output_offsets']) == {'stdout': 8, 'stderr': 10}


def test_replaced_context_handles_are_stale_and_pop_returns_owning_data(contexts):
    owner, index = contexts
    index[7] = dict(committed=True, watching=True, output_offsets={'stdout': 3})
    old = index[7]
    index[7] = dict(committed=False, watching=False, latest_status='exited', output_offsets={'stdout': 8})
    with pytest.raises(NativeObservationError):
        old['committed'] = True
    with pytest.raises(NativeObservationError):
        old.get('watching', True)
    value = index.pop(7)
    assert value['output_offsets'] == {'stdout': 8} and value['committed'] is False
    assert owner.session_work(False, 0)[1] == 0


def test_policy_regression_or_malformed_patch_does_not_partly_update_context(contexts):
    _, index = contexts
    marker = object()
    index[7] = dict(committed=True, watching=True, watch_generation=3, latest_status='exited', budget=marker)
    context = index[7]
    context.update(watching=False, watch_generation=2, budget=object())
    assert context['watching'] is True and context['watch_generation'] == 3 and context['budget'] is marker
    context.update(watching=False, latest_status='running')
    assert context['watching'] is True and context['latest_status'] == 'exited'
    context.update(latest_status=None)
    assert context['latest_status'] == 'exited'
    with pytest.raises((TypeError, NativeObservationError)):
        context.update(watching=False, watch_generation=None)
    assert context['watching'] is True
    with pytest.raises(TypeError):
        context['output_offsets'] = {'unknown': 3}
    index[8] = dict(latest_status='terminating')
    index[8]['latest_status'] = 'running'
    assert index[8]['latest_status'] == 'terminating'
    index[8]['latest_status'] = 'exited'
    assert index[8]['latest_status'] == 'exited'


def test_failed_context_dto_publication_keeps_previous_native_policy(contexts):
    owner, index = contexts
    index[7] = dict(committed=True, watching=True)
    previous = index[7]
    class Refused(dict):
        failed = False
        def __setitem__(self, key, value):
            if not self.failed:
                self.failed = True
                raise MemoryError('injected session DTO publication failure')
            super().__setitem__(key, value)
    index.contexts = Refused(index.contexts)
    with pytest.raises(MemoryError):
        index[7] = dict(committed=False, watching=False)
    assert index[7] is previous and previous['committed'] is True
    assert owner.session_work(False, 0)[1] == 3
    index[7] = dict(committed=False, watching=False, latest_status='exited')
    assert owner.session_work(False, 0)[1] == 0


def test_materialization_copies_live_offsets_before_session_retirement(contexts):
    from pal_shell_native.snapshot_delivery import materialize_delivery
    _, index = contexts
    index[7] = dict(output_offsets={'stdout': 2})

    async def scenario():
        started, release = asyncio.Event(), asyncio.Event()
        async def materialize(event, **kwargs):
            started.set()
            await release.wait()
            return dict(stdout_total=3, stderr_total=0, stdout_bytes=b'abc')
        runtime = SimpleNamespace(_resolve_char_limit=lambda budget: 1)
        task = asyncio.create_task(materialize_delivery(SimpleNamespace(shell=SimpleNamespace(materialize=materialize)),
            dict(stdout_total=3), runtime=runtime, turn_id='t', call_id='c', budget=object(),
            offsets=index[7]['output_offsets']))
        await started.wait()
        index.pop(7)
        release.set()
        loaded = await task
        assert loaded['_output_offsets'] == {'stdout': 2} and loaded['stdout'] == 'c'
    asyncio.run(scenario())
