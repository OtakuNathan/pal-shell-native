"""Exercise source plugin facades against the installed wheel's native owners.

The wheel intentionally ships Worker plus native modules; plugin facades are
packaged separately. Only add pal_plugin, never the source Worker/build trees.
"""
from pathlib import Path
import os
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
environment = os.environ.copy()
paths = [str(root / 'pal_plugin')]
if inherited := environment.get('PYTHONPATH'):
    paths.append(inherited)
environment['PYTHONPATH'] = os.pathsep.join(paths)
for name in ('test_slot_transport.py', 'test_slot_requests.py', 'test_route_registry.py', 'test_native_remote_gate.py'):
    subprocess.run([sys.executable, str(root / 'tests' / name)], env=environment, check=True)
