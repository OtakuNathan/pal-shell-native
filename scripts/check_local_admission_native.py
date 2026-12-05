"""Compare compiled frame admission against the existing independent Python guard."""
from pathlib import Path
import runpy
import subprocess
import sys
root = Path(__file__).resolve().parents[1]
accepts = runpy.run_path(str(root / "pal_plugin/pal_shell_native/local_wire.py"))["accepts_frame"]
rows = subprocess.check_output([sys.argv[1], "table"], text=True).splitlines()
seen = set()
for row in rows:
    c, q, k, s, o, g, accepted = map(int, row.split())
    key = c, q, k, s, o, g
    assert key not in seen, key
    seen.add(key)
    assert bool(accepted) == accepts(bool(c), q, s, o, g, g+1, bool(k)), key
assert len(seen) == 144
print("144 local admission facts match the legacy guard")


if len(sys.argv)>2:
    import hashlib
    import tempfile
    emitter, jar = (Path(value).resolve(strict=True) for value in sys.argv[2:])
    if hashlib.sha256(jar.read_bytes()).hexdigest() != "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88":
        raise SystemExit("Expected pinned TLC 2.19")
    spec = root / "spec/session"
    for suffix, args in (("tla", []), ("cfg", ["cfg"])):
        assert subprocess.check_output([str(emitter), *args]) == (spec / f"ShellLocalAdmission.{suffix}").read_bytes()
    with tempfile.TemporaryDirectory(prefix="shell-admission-tlc-") as temp:
        for module in ("ShellLocalAdmission", "ShellLocalAdmissionGuards"):
            result = subprocess.run(["java", "-jar", str(jar), "-workers", "2", "-metadir", str(Path(temp)/module),
                                     "-config", module+".cfg", module+".tla"], cwd=spec,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if result.returncode or "Model checking completed. No error" not in result.stdout:
                raise SystemExit(result.stdout)
            print(module, "verified")
