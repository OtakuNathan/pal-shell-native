"""Exercise real CMake profiles and read-only dependency overrides offline."""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser()
for name in ('source', 'cmake', 'python', 'generator', 'ff', 'portal', 'libuv', 'jacquard', 'lease'):
    parser.add_argument('--' + name, required=True)
args = parser.parse_args()
source = Path(args.source).resolve()
dependencies = {name: Path(getattr(args, name)).resolve() for name in ('ff', 'portal', 'libuv', 'jacquard', 'lease')}


def snapshot(root):
    return {str(path.relative_to(root)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in root.rglob('*') if path.is_file()}


def cache(binary):
    result = {}
    for line in (binary / 'CMakeCache.txt').read_text().splitlines():
        if line and not line.startswith(('#', '//')) and '=' in line:
            name, value = line.split('=', 1)
            result[name.split(':', 1)[0]] = value
    return result


def targets(binary):
    reply = binary / '.cmake/api/v1/reply'
    index = json.loads(next(reply.glob('index-*.json')).read_text())
    model = json.loads((reply / index['reply']['codemodel-v2']['jsonFile']).read_text())
    return {target['name']: json.loads((reply / target['jsonFile']).read_text())
            for target in model['configurations'][0]['targets']}


def configure(root, name, extra=(), *, omit=(), error=None):
    binary = root / name
    query = binary / '.cmake/api/v1/query'
    query.mkdir(parents=True)
    (query / 'codemodel-v2').touch()
    command = [args.cmake, '-S', str(source), '-B', str(binary), '-G', args.generator,
               '-DCMAKE_BUILD_TYPE=Release', '-DBUILD_TESTING=OFF', '-DFETCHCONTENT_FULLY_DISCONNECTED=ON',
               '-DPython3_EXECUTABLE=' + args.python]
    command.extend('-DFETCHCONTENT_SOURCE_DIR_' + name.upper() + '=' + str(path)
                   for name, path in dependencies.items() if name not in omit)
    completed = subprocess.run([*command, *extra], capture_output=True, text=True, timeout=90)
    output = completed.stdout + completed.stderr
    if error:
        assert completed.returncode and error in output, output
    else:
        assert completed.returncode == 0, output
    return binary


def engine_profile(binary, *, native, lease_root=None):
    values = cache(binary)
    assert values['PAL_SHELL_GENERATED_CLOCK'] == ('ON' if native else 'OFF'), values
    model = targets(binary)
    for name in ('pal-shell-engine', 'pal-shell-local-worker'):
        if name not in model:
            continue  # Windows has no POSIX local worker target.
        groups = model[name]['compileGroups']
        definitions = {value['define'] for group in groups for value in group.get('defines', ())}
        assert ('PAL_SHELL_GENERATED_CLOCK=1' in definitions) == native, (name, definitions)
    if lease_root is not None:
        includes = {Path(value['path']).resolve() for group in model['pal-shell-engine']['compileGroups']
                    for value in group.get('includes', ())}
        assert lease_root.resolve() in includes, includes


with tempfile.TemporaryDirectory(prefix='shell build profiles ') as directory:
    root = Path(directory)
    default = configure(root, 'default')
    engine_profile(default, native=True, lease_root=dependencies['lease'])
    assert cache(default)['PAL_SHELL_NATIVE_DOMAIN'] == 'ON'
    legacy = configure(root, 'oracle', ['-DPAL_SHELL_LEGACY_ORACLE=ON'], omit=('lease',))
    engine_profile(legacy, native=False)
    assert not (legacy / '_deps/lease-subbuild').exists()
    configure(root, 'implicit-legacy', ['-DPAL_SHELL_NATIVE_DOMAIN=OFF', '-DPAL_SHELL_GENERATED_CLOCK=OFF'],
              error='PAL_SHELL_LEGACY_ORACLE=ON')
    local = root / 'local lease source'
    shutil.copytree(dependencies['lease'], local)
    (local / 'local-note.txt').write_text('This caller-owned source tree must remain untouched.\n')
    with (local / 'README.md').open('a') as stream:
        stream.write('\nLocal documentation work must survive configuration.\n')
    before = snapshot(local)
    alias = configure(root, 'alias', ['-DPAL_SHELL_LEASE_ROOT=' + str(local),
                                     '-DPAL_SHELL_JACQUARD_ROOT=' + str(dependencies['jacquard'])], omit=('lease',))
    engine_profile(alias, native=True, lease_root=local)
    assert snapshot(local) == before
    configure(root, 'conflict', ['-DPAL_SHELL_LEASE_ROOT=' + str(local)], error='conflicts with FETCHCONTENT_SOURCE_DIR_LEASE')
    assert snapshot(local) == before
    configure(root, 'missing', ['-DPAL_SHELL_LEASE_ROOT=' + str(root / 'missing')], omit=('lease',),
              error='source root is missing lease/lease.hpp')
print('default/native/oracle profiles, compile definitions and read-only source overrides verified')
