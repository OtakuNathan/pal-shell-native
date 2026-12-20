"""Verify the override against the matching Pal host without opening a worker."""
import argparse
import json
from importlib.resources import files
from pathlib import Path

from pal.plugins_builtin.provider_surface import direct_surface
from pal_shell_native.capabilities import NativeExecutionProvider


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    base = files("pal.execution").joinpath("native_direct.json").read_text(encoding="utf-8")
    names = ("read_file", "edit_file", "write_file", "run_shell")
    rows = direct_surface(NativeExecutionProvider(runtime=None), names)
    text = json.dumps(rows, indent=2, ensure_ascii=False) + "\n"
    if text != base:
        raise SystemExit("Shell provider differs from the host's frozen direct surface")
    path = Path(__file__).resolve().parents[1] / "pal_plugin/pal_shell_native/native_direct.json"
    if args.check:
        if not path.is_file() or path.read_text(encoding="utf-8") != text:
            raise SystemExit("Stale shell direct declaration")
    else:
        path.write_text(text, encoding="utf-8")


if __name__ == "__main__":
    main()
