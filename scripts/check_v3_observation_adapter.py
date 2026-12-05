"""Compare passive native projection to the existing worker snapshot conversion.

Uses only synthetic events and disposable test objects. No subprocess command,
socket, remote connection, credential or real worker is created.
"""
from pathlib import Path
from types import SimpleNamespace
import ast
import json
import subprocess
import sys
from pal_shell_worker.worker import Worker

root = Path(__file__).resolve().parents[1]
source = root / "pal_plugin/pal_shell_native/observation_owner.py"
tree = ast.parse(source.read_text())
function, = (node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name == "semantic_state")
namespace = {"TERMINAL": frozenset(("exited", "cancelled", "timed_out", "failed"))}
exec(compile(ast.Module(body=[function], type_ignores=[]), str(source), "exec"), namespace)
semantic_state = namespace[function.name]
worker = SimpleNamespace(epoch="fixture-epoch", info=None, native_outputs={}, outputs={},
                         operations={}, native_owners={}, snapshot_key=b"test-fixture-only",
                         config=SimpleNamespace(shell="fixture-shell"))
samples = []
expected = []
for status in ("running", "terminating", "exited", "cancelled", "timed_out", "failed"):
    for deadline in (None, 0, 7):
        for wake in (None, 0, 12):
            terminal = status in namespace["TERMINAL"]
            event = dict(request_id=1, session_id=0 if terminal else 12,
                         output_id=0 if status == "failed" else 25,
                         event_kind="snapshot", event_sequence=3, watch_generation=2,
                         watching=True, elapsed_ms=5, has_deadline=deadline is not None,
                         remaining_ms=deadline, has_wake=wake is not None, wake_remaining_ms=wake,
                         status=status, error="fixture diagnostic" if status == "failed" else "",
                         stdout_path="not-read", stderr_path="not-read", stdout_total=10,
                         stderr_total=11, signal=0, tty=False, truncated=False,
                         returncode=7 if terminal and status != "failed" else None)
            result = Worker._snapshot(worker, event)
            facts = semantic_state(result)
            facts.pop("status")
            for key in ("stdout_total", "stderr_total", "event_sequence", "watch_generation", "output_id"):
                facts[key] = result[key]
            samples.append(result)
            expected.append(facts)
proc = subprocess.run([sys.argv[1], "fixture"], input="\n".join(map(json.dumps, samples))+"\n",
                      text=True, stdout=subprocess.PIPE, check=True)
actual = [json.loads(line) for line in proc.stdout.splitlines()]
assert len(actual) == len(expected) == 54
for index, (a,b) in enumerate(zip(actual, expected)):
    assert a == b, (index,a,b)
print(f"{len(actual)} existing v3 snapshot projections match the native passive adapter")
