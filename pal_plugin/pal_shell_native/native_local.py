"""Load only the packaged local transport; no remote dependency path changes."""
from functools import lru_cache
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import sys
import sysconfig
from pal_shell_contracts.package_layout import packaged_hub


@lru_cache(maxsize=None)
def load_local(package_root=None):
    root = Path(package_root) if package_root is not None else Path(__file__).resolve().parent.parent
    if not (root / 'backend').exists():
        if (root / '.pal-package.json').is_file():
            raise ImportError('Matched packaged local transport is missing')
        import _pal_shell_local as module
    else:
        suffix = sysconfig.get_config_var('EXT_SUFFIX')
        path = packaged_hub(root) / ('_pal_shell_local' + (suffix or ''))
        if not suffix or not path.is_file() or path.is_symlink():
            raise ImportError('Package has no local transport for this interpreter')
        spec = spec_from_file_location('_pal_shell_local', path)
        if spec is None or spec.loader is None:
            raise ImportError('Cannot load local transport')
        missing = object()
        previous = sys.modules.get('_pal_shell_local', missing)
        try:
            module = module_from_spec(spec)
            spec.loader.exec_module(module)
        finally:
            if previous is missing:
                sys.modules.pop('_pal_shell_local', None)
            else:
                sys.modules['_pal_shell_local'] = previous
    if getattr(module, 'LOCAL_HOST_TRANSPORT_VERSION', 0) != 1 or getattr(module, 'RETAINED_REPLY_VERSION', 0) != 1:
        raise ImportError('Matched local transport and reply ABI required')
    return module
