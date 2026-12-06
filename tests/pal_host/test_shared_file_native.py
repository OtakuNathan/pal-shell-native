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
from pal.foundation.native_lifecycle_gate import native_lifecycle_gate
from pal.execution.native_logical_state import native_logical_state
from pal_shell_worker._file_core.native_logical_state import NativeLogicalState
gate = native_lifecycle_gate(resident, registry=True, workers=True)
owner = shell.FileAuthority(2)
one = native_logical_state(resident, gate)
two = NativeLogicalState(owner)
try:
    assert one.begin_input(execution_lifetime_id='scope', input_id='pal').current_user_turn == 1
    assert two.context('scope').current_user_turn == 0
    assert two.begin_input(execution_lifetime_id='scope', input_id='shell').current_user_turn == 1
    assert one.begin_input(execution_lifetime_id='scope', input_id='pal-next').current_user_turn == 2
    assert two.context('scope').current_user_turn == 1
    one.close()
    gate.close()
    assert two.begin_input(execution_lifetime_id='scope', input_id='shell-next').current_user_turn == 2
finally:
    one.close()
    two.close()
    gate.close()
    assert owner.close() == 0
'''
    result = subprocess.run([sys.executable, '-c', script, first], capture_output=True, text=True, timeout=20)
    assert result.returncode == 0, result.stdout + result.stderr
