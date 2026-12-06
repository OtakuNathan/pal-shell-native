"""Compare the exact exported Pal Jacquard relations and run their TLC gates."""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
spec = root / 'python/pal_shell_worker/_file_core/native/spec'
jar = Path(sys.argv[1]).resolve(strict=True)
if hashlib.sha256(jar.read_bytes()).hexdigest() != '936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88':
    raise SystemExit('Expected pinned TLC 2.19')
with tempfile.TemporaryDirectory(prefix='shared-file-tlc-') as directory:
    for name, executable in zip(('LogicalLifetimePhase', 'LogicalRestorePhase'), sys.argv[2:], strict=True):
        for suffix, arguments in (('tla', []), ('cfg', ['cfg'])):
            if subprocess.check_output([str(Path(executable).resolve()), *arguments]) != (spec / f'{name}.{suffix}').read_bytes():
                raise SystemExit(f'{name}: shared generated relation drift')
        safety = name.replace('Phase', 'Safety')
        for model in (name, safety):
            run = subprocess.run(['java', '-jar', str(jar), '-workers', '2', '-metadir', str(Path(directory) / model),
                                  '-config', model + '.cfg', model + '.tla'], cwd=spec,
                                 text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=45)
            if run.returncode or 'Model checking completed. No error' not in run.stdout:
                raise SystemExit(run.stdout)
            print(model, 'verified')
