"""Check local passive mailbox publication ordering and wake obligation."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

jar = Path(sys.argv[1]).resolve(strict=True)
spec = Path(__file__).resolve().parents[1] / "spec/session"
if hashlib.sha256(jar.read_bytes()).hexdigest() != "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88":
    raise SystemExit("Expected pinned TLC 2.19")
with tempfile.TemporaryDirectory(prefix="shell-reply-mailbox-") as temp:
    for name, unsafe in (("ShellReplyMailbox", False), ("ShellReplyMailboxUnsafe", True)):
        proc = subprocess.run(
            ["java", "-jar", str(jar), "-workers", "2", "-metadir", str(Path(temp) / name),
             "-config", name + ".cfg", "ShellReplyMailbox.tla"],
            cwd=spec, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        okay = (
            proc.returncode == 12 and "Invariant NoLostWake is violated" in proc.stdout
            if unsafe else proc.returncode == 0 and "Model checking completed. No error" in proc.stdout
        )
        if not okay:
            raise SystemExit(proc.stdout)
        print(name, "expected counterexample" if unsafe else "verified")
