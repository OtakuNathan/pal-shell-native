import os
import subprocess
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from pal_shell_worker import metadata
from pal_shell_worker.environment import restore_subprocess_environment


class PowerShellProbeTests(unittest.TestCase):
    def test_cold_start_has_a_bounded_probe_and_never_retries_or_assumes_success(self):
        executable = 'powershell.exe'
        with patch.object(metadata, 'os', SimpleNamespace(name='nt')), \
                patch.object(subprocess, 'CREATE_NO_WINDOW', 0, create=True), \
                patch.object(subprocess, 'run') as run:
            run.return_value = subprocess.CompletedProcess([], 0, stdout=b'5.1.0\r\n')
            self.assertTrue(metadata.shell_info(executable)['verified'])
            run.assert_called_once()
            self.assertEqual(run.call_args.kwargs['timeout'], 20)
            self.assertIn('-NoProfile', run.call_args.args[0])
            self.assertFalse(metadata.shell_info('unrecognized.exe')['verified'])
            run.reset_mock()
            run.side_effect = subprocess.TimeoutExpired(executable, 20)
            self.assertFalse(metadata.shell_info(executable)['verified'])
            run.assert_called_once()


class WorkerEnvironmentTests(unittest.TestCase):
    def test_frozen_linux_restores_original_including_empty_value(self):
        for original in ('/user/libraries', ''):
            with self.subTest(original=original), patch.dict(os.environ, {
                'LD_LIBRARY_PATH': '/bundle/libraries',
                'LD_LIBRARY_PATH_ORIG': original,
                'PATH': '/user/bin',
            }, clear=True), patch.object(sys, 'frozen', True, create=True), patch.object(sys, 'platform', 'linux'):
                restore_subprocess_environment()
                restore_subprocess_environment()
                self.assertEqual(os.environ['LD_LIBRARY_PATH'], original)
                self.assertEqual(os.environ['PATH'], '/user/bin')

    def test_frozen_linux_removes_bundle_path_without_original(self):
        with patch.dict(os.environ, {'LD_LIBRARY_PATH': '/bundle/libraries'}, clear=True), \
                patch.object(sys, 'frozen', True, create=True), patch.object(sys, 'platform', 'linux'):
            restore_subprocess_environment()
            self.assertNotIn('LD_LIBRARY_PATH', os.environ)

    def test_unfrozen_and_other_platforms_preserve_environment(self):
        for frozen, platform in ((False, 'linux'), (True, 'darwin'), (True, 'win32')):
            with self.subTest(frozen=frozen, platform=platform), patch.dict(os.environ, {
                'LD_LIBRARY_PATH': '/user/libraries', 'LD_LIBRARY_PATH_ORIG': '/other',
            }, clear=True), patch.object(sys, 'frozen', frozen, create=True), patch.object(sys, 'platform', platform):
                before = dict(os.environ)
                restore_subprocess_environment()
                self.assertEqual(dict(os.environ), before)


if __name__ == '__main__':
    unittest.main()
