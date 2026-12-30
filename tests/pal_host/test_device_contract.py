"""The enhanced device owns target selection. Its base grant is file-only."""
import json
from pathlib import Path
import runpy
from importlib.util import find_spec
from unittest import skipUnless


def test_device_declares_one_replacement_and_reverse_events():
    root = Path(__file__).resolve().parents[2] / "pal_plugin"
    contract = json.loads((root / "sidecar.json").read_bytes())
    assert contract["post_events"] == "origin.v1"
    assert contract["replaces"] == {"group": "execution.v1", "surface": "pal_shell_native/native_direct.json"}
    assert {"tool_observations", "execution_surface"}.isdisjoint(contract)


@skipUnless(find_spec("_pal_sidecar") is not None, "requires installed Pal Portal SDK")
def test_delegation_only_for_exact_local_file_operations():
    root = Path(__file__).resolve().parents[2] / "pal_plugin"
    shell = runpy.run_path(str(root / "sidecar.py"))["ShellProcess"]
    for alias in ("read_file", "write_file", "edit_file", "run_shell", "watch_shell_session"):
        local = alias in {"read_file", "write_file", "edit_file"}
        assert shell.delegate_original(None, alias, {}) is local
        assert shell.delegate_original(None, alias, {"target": 0}) is local
        for target in (False, None, 0.0, "0", -1, 1):
            assert not shell.delegate_original(None, alias, {"target": target})
