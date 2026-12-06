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
        assert native.FILE_IO_VERSION == 1, native.__file__
        assert native.FILE_READ_VERSION == 1, native.__file__
        assert native.FILE_TEXT_VERSION == 1, native.__file__
        assert native.FILE_CANCEL_VERSION == 1, native.__file__
        owner = native.FileAuthority(1)
        assert owner.status() == 0
        from pathlib import Path
        import tempfile
        from pal_shell_worker._file_core.file_state import (atomic_compare_and_swap_utf8, native_file_commit_port,
            native_file_observation_port, read_utf8_snapshot, file_is_file, make_file_parents)
        from pal_shell_worker._file_core.native_file_commit import NativeFileCommit
        from pal_shell_worker._file_core.native_file_io import NativeFileIo
        try:
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / 'native-cas'
                token = native_file_commit_port.set(NativeFileCommit(owner))
                io_token = native_file_observation_port.set(NativeFileIo(owner))
                try:
                    def round_trip():
                        make_file_parents(Path(directory) / 'nested' / 'parent')
                        atomic_compare_and_swap_utf8(path, expected_content=None, new_content='\ufeffnative\r\n')
                        assert file_is_file(path)
                        content, mtime = read_utf8_snapshot(path)
                        assert content == '\ufeffnative\r\n' and isinstance(mtime, int)
                    assert owner.file_registry_scope(round_trip) == (0, True)
                finally:
                    native_file_observation_port.reset(io_token)
                    native_file_commit_port.reset(token)
                assert path.read_bytes() == '\ufeffnative\r\n'.encode()
            assert 'pal_shell_worker._file_core.file_reference_locks' not in sys.modules
        finally:
            assert owner.close() == 0
finally:
    runtime.close()
print('Engine owner version:', actual)
