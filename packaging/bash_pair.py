"""Record the exact ABI pair for the private Darwin Bash worker."""
import hashlib
from pathlib import Path
import sys


def digest(name, path):
    data = hashlib.sha256(Path(path).read_bytes()).digest()
    return f'static constexpr unsigned char {name}[] = {{' + ','.join(map(str, data)) + '};\n'


Path(sys.argv[3]).write_text(digest('shell_digest', sys.argv[1]) +
                             digest('bundle_digest', sys.argv[2]))
