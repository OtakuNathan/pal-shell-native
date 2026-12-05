"""Unknown output lengths cannot acquire an authenticated v3 proof."""
import pytest

from pal_shell_worker.protocol import RemoteError
from pal_shell_worker.worker import Worker


@pytest.mark.parametrize("unknown", [None, -1, True, "0", 1 << 64])
def test_unknown_output_length_cannot_enter_snapshot_proof(unknown):
    event = {"output_id": 1, "stdout_total": unknown, "stderr_total": 0}
    # Deliberately no worker state: rejection must precede any proof or
    # output-registry access.
    with pytest.raises(RemoteError) as exc:
        Worker._snapshot(None, event)
    assert exc.value.code == "output_metadata_unavailable"
    assert exc.value.effect == "unknown"
