"""Passive native metadata uses the artifact from its own plugin generation."""
import importlib.util
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch

import _pal_shell_observation
from pal_shell_contracts.package_layout import packaged_hub
from pal_shell_native import observation_metadata


class ObservationMetadataPackaging(unittest.TestCase):
    def stage_loader(self, root):
        source = Path(observation_metadata.__file__)
        loader = root / 'pal_shell_native' / source.name
        loader.parent.mkdir()
        shutil.copyfile(source, loader)
        return importlib.util.spec_from_file_location('observation_metadata_fixture', loader)

    def test_uses_exact_packaged_artifact(self):
        with tempfile.TemporaryDirectory(prefix='shell-observation-') as directory:
            root = Path(directory)
            spec = self.stage_loader(root)
            artifact = Path(_pal_shell_observation.__file__)
            native = packaged_hub(root) / artifact.name
            native.parent.mkdir(parents=True)
            shutil.copyfile(artifact, native)
            original = Path(_pal_shell_observation.__file__)
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            self.assertEqual(Path(module._load().__file__).resolve(), native.resolve())
            self.assertEqual(Path(_pal_shell_observation.__file__), original)
            project, older = module.select_metadata(resident=True)
            self.assertTrue(older({'status': 'running'}, {'status': 'exited'}))
            self.assertEqual(project({'returncode': None}), {'returncode': None})

    def test_role_profile_never_loads_native_extension(self):
        with patch.object(observation_metadata, '_load', side_effect=AssertionError('native import in role')):
            project, older = observation_metadata.select_metadata(resident=False)
            self.assertEqual(project({'returncode': None}), {'returncode': None})
            self.assertTrue(older({'status': 'running'}, {'status': 'exited'}))

    def test_no_fallback_to_already_imported_extension(self):
        with tempfile.TemporaryDirectory(prefix='shell-observation-') as directory:
            root = Path(directory)
            spec = self.stage_loader(root)
            (root / 'backend').mkdir()
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            with self.assertRaisesRegex(ImportError, 'no observation projection'):
                module.select_metadata(resident=True)


if __name__ == '__main__':
    unittest.main()
