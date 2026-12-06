"""Verify the Engine image selected by CMake/wheel through its Portal API."""
import sys
import _pal_shell_runtime as native

runtime = native.Runtime(1)
try:
    actual = runtime.owner_version()
    assert actual == int(sys.argv[1]), (native.__file__, actual, sys.argv[1])
    if actual == 1:
        assert native.FILE_LOGICAL_VERSION == 1, native.__file__
        assert native.FILE_REGISTRY_VERSION == 2, native.__file__
        assert native.FILE_COMMIT_VERSION == 1, native.__file__
        owner = native.FileAuthority(1)
        assert owner.status() == 0
        from pathlib import Path
        import tempfile
        from pal_shell_worker._file_core.file_state import atomic_compare_and_swap_utf8, native_file_commit_port
        from pal_shell_worker._file_core.native_file_commit import NativeFileCommit
        try:
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / 'native-cas'
                token = native_file_commit_port.set(NativeFileCommit(owner))
                try:
                    assert owner.file_registry_scope(lambda: atomic_compare_and_swap_utf8(
                        path, expected_content=None, new_content='\ufeffnative\r\n')) == (0, True)
                finally:
                    native_file_commit_port.reset(token)
                assert path.read_bytes() == '\ufeffnative\r\n'.encode()
            assert 'pal_shell_worker._file_core.file_reference_locks' not in sys.modules
        finally:
            assert owner.close() == 0
finally:
    runtime.close()
print('Engine owner version:', actual)
