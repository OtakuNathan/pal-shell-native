"""Compare the pure native predicate with the unmodified Python oracle.

Only extract the dependency-free function body, so the oracle does not
start Pal or load any plugin/transport.
"""
from pathlib import Path
import ast
import subprocess
import sys
from typing import Mapping, Any

root = Path(__file__).resolve().parents[1]
source = root / "pal_plugin/pal_shell_native/observations.py"
tree = ast.parse(source.read_text())
function, = (node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name == "observation_is_current")
namespace = {"Mapping": Mapping, "Any": Any, "TERMINAL": frozenset(("exited","cancelled","timed_out","failed"))}
exec(compile(ast.Module(body=[function], type_ignores=[]), str(source), "exec"), namespace)
oracle = namespace[function.name]
states = ("running","terminating","exited","cancelled","timed_out","failed")
seen = set()
for row in subprocess.check_output([sys.argv[1],"table"],text=True).splitlines():
    watching,retained,observed,prior,current,answer = map(int,row.split())
    key = watching,retained,observed,prior,current
    assert key not in seen
    seen.add(key)
    assert bool(answer) == oracle({"watch_generation":observed,"status":states[current]},
        {"watching":bool(watching),"watch_generation":retained,"latest_status":states[prior]}),key
assert len(seen)==648
print("648 current-observation facts match the previous guard")
