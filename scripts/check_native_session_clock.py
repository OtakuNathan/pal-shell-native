"""Check exact generated topology and guarded model, including negative witnesses."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("emitter", type=Path)
parser.add_argument("jar", type=Path)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
spec = root / "spec/session"
jar = args.jar.resolve(strict=True)
if hashlib.sha256(jar.read_bytes()).hexdigest() != "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88":
    raise SystemExit("Supply the verified TLC 2.19 jar used by the session specification")
subprocess.run([sys.executable, str(root / "scripts/check_session_clock_relation.py"),
                str(args.emitter.resolve(strict=True)), str(spec)], check=True)
cases = [
    ("ShellSessionClock", "ShellSessionClock", None),
    ("ShellSessionClockGuards", "ShellSessionClockGuards", None),
    ("ShellSessionClockGuards", "ShellSessionClockStale", "NoStale"),
    ("ShellSessionClockGuards", "ShellSessionClockExpired", "NoLate"),
]
with tempfile.TemporaryDirectory(prefix="shell-clock-tlc-") as scratch:
    for model, config, expected in cases:
        run = subprocess.run(["java", "-XX:+UseParallelGC", "-jar", str(jar), "-workers", "2",
                              "-metadir", str(Path(scratch) / config), "-config", str(spec / (config + ".cfg")),
                              str(spec / (model + ".tla"))], cwd=spec, text=True, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT)
        if expected is None:
            passed = run.returncode == 0 and "Model checking completed. No error has been found." in run.stdout
        else:
            passed = run.returncode == 12 and f"Invariant {expected} is violated." in run.stdout
        if not passed:
            raise SystemExit(f"{config}: unexpected TLC result ({run.returncode})\n{run.stdout}")
        print(f"{config}: {'expected witness ' + expected if expected else 'verified'}")
