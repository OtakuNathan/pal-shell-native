"""Matched native Portal client and owner-private identity loading."""
import os
import stat
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from .portal_service import Connection


def load_private_key(path):
    # Inspect the opened object, so replacement/symlink races cannot select a
    # different identity between permission checks and reading.
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise ValueError('Client identity file must be private to its owner')
        data = os.read(fd, 129)
        if len(data) > 128:
            raise ValueError('Invalid client identity length')
    finally:
        os.close(fd)
    return Ed25519PrivateKey.from_private_bytes(bytes.fromhex(data.decode('ascii').strip()))
