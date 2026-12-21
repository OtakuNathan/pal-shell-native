"""Worker account paths and subprocess environment."""
from __future__ import annotations

import os
import sys


def _account_home() -> str:
    """The worker account's home; launchd and other services may start elsewhere."""
    try:
        import pwd
        return pwd.getpwuid(os.getuid()).pw_dir or os.path.expanduser('~')
    except (ImportError, KeyError, OSError):
        return os.path.expanduser('~')


def expand_account_path(value: str) -> str:
    """Resolve the worker's own tilde independently of a service's private HOME."""
    if value == '~':
        return _account_home()
    if value.startswith('~/'):
        return _account_home().rstrip('/') + value[1:]
    return os.path.expanduser(value)


def restore_subprocess_environment() -> None:
    """Run once at startup, after importing the worker's bundled dependencies.

    PyInstaller prepends its own libraries to LD_LIBRARY_PATH. Native execv
    inherits this environment too, so subprocess-only Python wrappers cannot
    protect commands launched by the extension.
    """
    if not sys.platform.startswith('linux') or not getattr(sys, 'frozen', False):
        return
    if 'LD_LIBRARY_PATH_ORIG' in os.environ:
        os.environ['LD_LIBRARY_PATH'] = os.environ['LD_LIBRARY_PATH_ORIG']
    else:
        os.environ.pop('LD_LIBRARY_PATH', None)
