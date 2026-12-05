"""Verify the compiled cleanup topology, plus guarded positive/negative models."""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile

emitter, jar = map(lambda p: Path(p).resolve(strict=True), sys.argv[1:])
spec = Path(__file__).resolve().parents[1] / "spec/session"
if hashlib.sha256(jar.read_bytes()).hexdigest() != "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88":
    raise SystemExit("Expected pinned TLC 2.19")
for suffix, args in [("tla", []), ("cfg", ["cfg"])]:
    if subprocess.check_output([str(emitter), *args]) != (spec / f"ShellOutputCleanup.{suffix}").read_bytes():
        raise SystemExit("Generated cleanup relation drift")
with tempfile.TemporaryDirectory(prefix="shell-cleanup-tlc-") as temp:
    for module, config, marker in (
        ("ShellOutputCleanup", "ShellOutputCleanup", None),
        ("ShellOutputCleanupGuards", "ShellOutputCleanupGuards", None),
        ("ShellOutputCleanupGuards", "ShellOutputCleanupUnsafe", "Invariant ConfirmedRelease is violated"),
    ):
        proc = subprocess.run(["java", "-jar", str(jar), "-workers", "2", "-metadir", str(Path(temp)/config),
                               "-config", config+".cfg", module+".tla"], cwd=spec, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        okay = proc.returncode == 12 and marker in proc.stdout if marker else (
            proc.returncode == 0 and "Model checking completed. No error" in proc.stdout)
        if not okay:
            raise SystemExit(proc.stdout)
        print(config, "verified" if marker is None else "expected counterexample")
