"""Emit the immutable Pal checkout recorded by the File Core exporter."""
import json
from pathlib import Path
import re


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    source = root / "python/pal_shell_worker/_file_core/SOURCE.json"
    revision = json.loads(source.read_bytes()).get("pal_revision")
    if not isinstance(revision, str) or not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise SystemExit("File Core must identify a full Pal commit SHA")
    print(f"ref={revision}")


if __name__ == "__main__":
    main()
