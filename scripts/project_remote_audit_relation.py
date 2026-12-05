"""Project the frozen TLC-derived transition facts into a detached Jacquard audit.

Does not replace the Python authority or install a runtime route.
"""
from collections import defaultdict
from pathlib import Path
import argparse
import runpy

root = Path(__file__).resolve().parents[1]
table = runpy.run_path(str(root / "pal_plugin/pal_shell_contracts/_remote_transitions.py"))
kinds = sorted(table["KINDS"])
edges = defaultdict(int)
for (kind, hold, phase, event), target in table["TRANSITIONS"].items():
    if (kind, phase) in table["VALID_PHASES"]:
        assert (kind, target) in table["VALID_PHASES"]
        edges[phase, event, target] |= 1 << (2*kinds.index(kind)+int(hold))
fields = ["// Generated audit projection from the checked-in TLC oracle; not dispatch authority.",
          "BEGIN_MACHINE(ShellRemoteAudit)"]
fields += [f" STATE({x})" for x in sorted(table["PHASES"])]
fields += [f" EVENT({x})" for x in sorted(table["EVENTS"])]
fields += [" INIT(absent)", " TERMINAL(retired)"]
fields += [f" SHELL_AUDIT_EDGE({p}, {e}, {t}, 0x{mask:02x})"
           for (p,e,t),mask in sorted(edges.items())]
fields += ["END_MACHINE", ""]
source = "\n".join(fields)
path = root / "tests/remote_audit_edges.inc"
parser = argparse.ArgumentParser()
parser.add_argument("--write", action="store_true")
args = parser.parse_args()
if args.write:
    path.write_text(source)
elif path.read_text() != source:
    raise SystemExit("remote audit topology differs from the existing TLC-derived oracle")
