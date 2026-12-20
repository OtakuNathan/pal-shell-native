"""Embed the private builtin and the build host's Bash ABI marker."""
from pathlib import Path
import re
import subprocess
import sys


def array(name: str, data: bytes) -> str:
    rows = (','.join(map(str, data[i:i+32])) for i in range(0, len(data), 32))
    return f'static constexpr unsigned char {name}[] = {{\n' + ',\n'.join(rows) + '\n};\n'


notes = subprocess.check_output([sys.argv[3], '-n', '/bin/bash'], env={'LC_ALL': 'C'})
marker = re.search(rb'Build ID: ([0-9a-f]+)', notes)
if not marker:
    raise SystemExit('Bash must have a GNU build ID')
build_id = bytes.fromhex(marker[1].decode())
if build_id not in Path('/bin/bash').read_bytes()[:4096]:
    raise SystemExit('Bash build ID outside the first ELF page')
Path(sys.argv[2]).write_text(array('bash_image', Path(sys.argv[1]).read_bytes()) +
                             array('bash_build_id', build_id))
