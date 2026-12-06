"""Host owners load the extension from their own package generation."""
import importlib.util
from pathlib import Path
import shutil
import tempfile
import sys
import unittest
import _pal_shell_host
from pal_shell_contracts.package_layout import packaged_hub
from pal_shell_native import host_owners


class HostOwnersPackaging(unittest.TestCase):
    def fixture(self, root):
        source = Path(host_owners.__file__)
        loader = root / 'pal_shell_native' / source.name
        loader.parent.mkdir()
        shutil.copyfile(source, loader)
        spec = importlib.util.spec_from_file_location('host_owners_fixture', loader)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def test_exact_packaged_extension_and_independent_owners(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = self.fixture(root)
            imported = sys.modules['_pal_shell_host']
            artifact = Path(_pal_shell_host.__file__)
            destination = packaged_hub(root) / artifact.name
            destination.parent.mkdir(parents=True)
            shutil.copyfile(artifact, destination)
            self.assertEqual(Path(module.load_host().__file__).resolve(), destination.resolve())
            routes = module.Routes()
            ticket = routes.ticket(1, 'epoch', 'operation', 'turn')
            routes.operations['operation'] = ticket
            self.assertFalse(module.Routes().operations)
            self.assertEqual(Path(_pal_shell_host.__file__).resolve(), artifact.resolve())
            self.assertFalse(hasattr(module.load_host(), 'Runtime'))
            self.assertIs(sys.modules['_pal_shell_host'], imported)

    def test_missing_artifact_refuses_imported_extension(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = self.fixture(root)
            (root / 'backend').mkdir()
            with self.assertRaisesRegex(ImportError, 'no native host owners'):
                module.Routes().ticket(1, 'epoch', 'op', 'turn')

    def test_package_marker_requires_payload(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = self.fixture(root)
            (root / '.pal-package.json').write_text('{}')
            with self.assertRaisesRegex(ImportError, 'host owners are missing'):
                module.Routes().ticket(1, 'epoch', 'op', 'turn')
