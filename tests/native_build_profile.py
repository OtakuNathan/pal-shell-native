"""Verify the Engine image selected by CMake/wheel through its Portal API."""
import sys
import _pal_shell_runtime as native

runtime = native.Runtime(1)
try:
    actual = runtime.owner_version()
    assert actual == int(sys.argv[1]), (native.__file__, actual, sys.argv[1])
    if actual == 1:
        assert native.FILE_LOGICAL_VERSION == 1, native.__file__
        assert native.FILE_REGISTRY_VERSION == 1, native.__file__
        owner = native.FileAuthority(1)
        assert owner.status() == 0
        assert owner.close() == 0
finally:
    runtime.close()
print('Engine owner version:', actual)
