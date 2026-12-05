"""Read-only native observation metadata projection; independent of the Hub."""
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import sysconfig

from pal_shell_contracts.package_layout import packaged_hub


def _load():
    root = Path(__file__).resolve().parent.parent
    if not (root / 'backend').exists():
        # Explicit development / installed-wheel path. Packaged plugins never
        # silently borrow a different generation from sys.path.
        if (root / '.pal-package.json').is_file():
            raise ImportError('packaged shell observation dependency is missing')
        import _pal_shell_observation
        return _pal_shell_observation
    suffix = sysconfig.get_config_var('EXT_SUFFIX')
    path = packaged_hub(root) / ('_pal_shell_observation' + (suffix or ''))
    if not suffix or not path.is_file():
        raise ImportError('shell package has no observation projection for this interpreter')
    spec = spec_from_file_location('_pal_shell_observation', path)
    if spec is None or spec.loader is None:
        raise ImportError('cannot load shell observation projection')
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def select_metadata(*, resident):
    if resident:
        metadata = _load()
        return metadata.semantic_state, metadata.snapshot_is_older
    # Explicit sandbox role contract: no dependency on the resident DSO.
    from .role_observation import semantic_state
    from pal_shell_contracts.remote_lifecycle import snapshot_is_older
    return semantic_state, snapshot_is_older
