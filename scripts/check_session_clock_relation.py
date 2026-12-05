"""Compare the checked-in TLA relation byte-for-byte with the Jacquard emitter."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("emitter", type=Path)
parser.add_argument("spec", type=Path)
parser.add_argument("--write", action="store_true")
args = parser.parse_args()
for suffix, flags in (("tla", []), ("cfg", ["cfg"])):
    output = subprocess.check_output([str(args.emitter.resolve()), *flags])
    path = args.spec / f"ShellSessionClock.{suffix}"
    if args.write:
        path.write_bytes(output)
    elif path.read_bytes() != output:
        raise SystemExit(f"Jacquard relation drift: {path}")
