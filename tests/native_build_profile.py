"""Verify the Engine image selected by CMake/wheel through its Portal API."""
import sys
import _pal_shell_runtime as native

runtime = native.Runtime(1)
try:
    actual = runtime.owner_version()
    assert actual == int(sys.argv[1]), (native.__file__, actual, sys.argv[1])
finally:
    runtime.close()
print('Engine owner version:', actual)
