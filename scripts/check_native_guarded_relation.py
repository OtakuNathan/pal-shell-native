"""Verify a generated relation and run its guarded safe/mutant TLC cases."""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile

emitter, jar = (Path(value).resolve(strict=True) for value in sys.argv[1:3])
model, invariant = sys.argv[3:5]
guard_model = sys.argv[5] if len(sys.argv) > 5 else model + "Guards"
unsafe_config = guard_model.removesuffix("Guards") + "Unsafe"
spec = Path(__file__).resolve().parents[1] / "spec/session"
if hashlib.sha256(jar.read_bytes()).hexdigest() != "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88":
    raise SystemExit("Expected pinned TLC 2.19")
for suffix, args in [("tla", []), ("cfg", ["cfg"])]:
    if subprocess.check_output([str(emitter), *args]) != (spec / f"{model}.{suffix}").read_bytes():
        raise SystemExit(f"{model}: generated relation drift")
with tempfile.TemporaryDirectory(prefix="shell-guarded-tlc-") as temp:
    for module, config, marker in (
        (model, model, None),
        (guard_model, guard_model, None),
        (guard_model, unsafe_config, f"Invariant {invariant} is violated"),
    ):
        proc = subprocess.run(["java", "-jar", str(jar), "-workers", "2", "-metadir", str(Path(temp)/config),
                               "-config", config+".cfg", module+".tla"], cwd=spec, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        okay = proc.returncode == 12 and marker in proc.stdout if marker else (
            proc.returncode == 0 and "Model checking completed. No error" in proc.stdout)
        if not okay:
            raise SystemExit(proc.stdout)
        print(config, "verified" if marker is None else "expected counterexample")
