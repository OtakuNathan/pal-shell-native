"""Resident image location for a local Pal development build.

An installed Pal wheel already locates its own ``lib/pal-native`` images. A
source checkout points the tests at the same images through PAL_NATIVE_BUILD.
"""
import os
import sys
from pathlib import Path


def _locate_resident_images() -> None:
    if "_pal_language_image" in vars(sys):
        return
    build = os.environ.get("PAL_NATIVE_BUILD")
    if not build:
        return
    directory = Path(build)
    if not (directory / "_pal_execution_logical.so").is_file():
        return
    image = directory / "libpal_native_python_channel_image.so"
    if image.is_file():
        sys._pal_language_image = str(image)


_locate_resident_images()
