"""Compare actual Jacquard dispatch with the independent legacy reducer oracle."""
from pathlib import Path
import runpy
import subprocess
import sys
root = Path(__file__).resolve().parents[1]
oracle = runpy.run_path(str(root/"pal_plugin/pal_shell_contracts/_remote_transitions.py"))
subprocess.run([sys.executable, str(root/"scripts/project_remote_audit_relation.py")], check=True)
actual = {}
for line in subprocess.check_output([sys.argv[1]], text=True).splitlines():
    kind, hold, phase, event, target = line.split()
    key = kind, bool(int(hold)), phase, event
    assert key not in actual
    actual[key] = target
expected = {(k,h,p,e):oracle["TRANSITIONS"].get((k,h,p,e),p)
            for k,p in oracle["VALID_PHASES"] for h in (False,True) for e in oracle["EVENTS"]}
assert actual == expected, (expected.keys()-actual.keys(),actual.keys()-expected.keys(),
                            [k for k in (expected.keys()&actual.keys()) if expected[k]!=actual[k]][:10])
print(f"{len(actual)} detached Jacquard transitions match the frozen oracle")
