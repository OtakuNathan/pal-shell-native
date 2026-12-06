"""Both images compile the shared Lease core without interposing owner state."""
import importlib.util
import subprocess
import sys

import pytest


@pytest.mark.parametrize('first', ['pal', 'shell'])
def test_shared_native_authorities_are_isolated_across_dso_import_orders(first):
    import _pal_shell_runtime as shell
    if getattr(shell, 'FILE_LOGICAL_VERSION', 0) != 1:
        pytest.skip('explicit legacy oracle')
    if importlib.util.find_spec('_pal_native_resident') is None:
        pytest.skip('resident native build not provided')
    script = '''
import importlib
import sys
names = ('_pal_native_resident', '_pal_shell_runtime')
if sys.argv[1] == 'shell':
    names = names[::-1]
for name in names:
    importlib.import_module(name)
import _pal_native_resident as resident
import _pal_shell_runtime as shell
import asyncio
from pal.foundation.native_lifecycle_gate import native_lifecycle_gate
from pal.execution.native_logical_state import native_logical_state
from pal_shell_worker._file_core.native_logical_state import NativeLogicalState
from pathlib import Path
from tempfile import TemporaryDirectory
gate = native_lifecycle_gate(resident, registry=True, workers=True)
owner = shell.FileAuthority(2)
one = native_logical_state(resident, gate)
two = NativeLogicalState(owner)
directory = TemporaryDirectory()
path = Path(directory.name) / 'source'
path.write_bytes('\\ufeffhello\\r\\n世界\\n'.encode())
def read(state):
    return state.read_file_view(path, session='scope', offset=1, blocks=((1, 10),), multi=False,
        defer=False, cache_visible=None, display_visible=None)
try:
    assert one.begin_input(execution_lifetime_id='scope', input_id='pal').current_user_turn == 1
    assert two.context('scope').current_user_turn == 0
    assert two.begin_input(execution_lifetime_id='scope', input_id='shell').current_user_turn == 1
    assert one.begin_input(execution_lifetime_id='scope', input_id='pal-next').current_user_turn == 2
    assert two.context('scope').current_user_turn == 1
    pal_read, shell_read = read(one), read(two)
    assert pal_read.status == shell_read.status == 'ok'
    assert pal_read.text == shell_read.text
    assert pal_read.context_delivery == shell_read.context_delivery
    assert resident.EXECUTION_FILE_ASYNC_ENABLED == shell.FILE_ASYNC_VERSION == 2
    async def concurrent_reads():
        return await asyncio.gather(*(state.ainvoke_file_tool('read', {'file_path': str(path)},
            session='scope', defer=True) for state in (one, two)))
    pal_async, shell_async = asyncio.run(concurrent_reads())
    assert pal_async.status == shell_async.status == 'ok'
    assert pal_async.text == shell_async.text
    assert pal_async.context_delivery == shell_async.context_delivery
    text_request = (0, str(path), 'before\\r\\n'.encode(), 'after 世界\\r\\n'.encode(), False, (), ())
    pal_plan, shell_plan = one.file_text_plan(text_request), two.file_text_plan(text_request)
    assert pal_plan == shell_plan and pal_plan[0] == 0
    assert pal_plan[1][2] == 'after 世界\\r\\n'.encode()
    one.close()
    gate.close()
    assert two.begin_input(execution_lifetime_id='scope', input_id='shell-next').current_user_turn == 2
    assert read(two).text == shell_read.text
    assert two.file_text_plan(text_request) == shell_plan
finally:
    one.close()
    two.close()
    gate.close()
    assert owner.close() == 0
    directory.cleanup()
'''
    result = subprocess.run([sys.executable, '-c', script, first], capture_output=True, text=True, timeout=20)
    assert result.returncode == 0, result.stdout + result.stderr
