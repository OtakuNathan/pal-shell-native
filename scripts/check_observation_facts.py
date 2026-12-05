"""Finite parity for read-only observation admission and stale snapshot predicates."""
from pathlib import Path
import runpy
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
oracle = runpy.run_path(str(root / "pal_plugin/pal_shell_contracts/_remote_transitions.py"))
seen = set()
for row in subprocess.check_output([sys.argv[1], "facts"], text=True).splitlines():
    tag, *values = row.split()
    *facts, result = map(int, values)
    key = tag, tuple(map(bool, facts))
    assert key not in seen
    seen.add(key)
    assert bool(result) == oracle[key[0]][key[1]], key
assert len(seen) == len(oracle["ADOPT"]) + len(oracle["STALE"]) == 24
print("24 observation facts match the TLC-derived oracle")
