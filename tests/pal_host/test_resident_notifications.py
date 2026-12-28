"""Opt-in end-to-end probe against a staged package, local Resident and offline model."""
import os
import re
import threading
import time

import pytest


@pytest.mark.skipif(not (os.getenv("PAL_TEST_SHELL_PACKAGE") and os.getenv("PAL_NATIVE_RELEASE_TEST_PREFIX")),
                    reason="requires a staged Shell plugin and installed Pal native prefix")
@pytest.mark.parametrize("count, wait_ms", [(10, 300), (1, 40000)])
def test_resident_wakes_once(tmp_path, count, wait_ms):
    from tests.native_service_fixture import installed_services
    from tests.isolated_demo.developer.test_native_active_tools import (
        _send_socket_turn, _start_model_server, _text_reply, _tool_calls_reply,
    )

    seen = []
    ids = []
    woke = threading.Event()
    expiry = count > 1

    def model(req):
        messages = req["messages"]
        seen.append((time.monotonic(), str(messages[-1]["content"])))
        if len(seen) == 1:
            cmd = "sleep 8" if expiry else "sleep 3; printf finished"
            return _tool_calls_reply("start", [(f"run{i}", "run_shell", {"cmd": cmd, "wait_ms": 10})
                                               for i in range(count)])
        if len(seen) == 2:
            for m in messages:
                if m["role"] == "tool":
                    ids.append(int(re.search(r'"session_id"\s*:\s*(\d+)', str(m["content"]))[1]))
            return _tool_calls_reply("arm", [
                (f"watch{i}", "call_tool", {"name": "watch_shell_session",
                                            "args": {"session_id": sid, "wait_ms": wait_ms}})
                for i, sid in enumerate(ids)
            ])
        if len(seen) >= 4:
            woke.set()
        return _text_reply("answer", "done")

    server, url = _start_model_server(model)
    try:
        with installed_services(tmp_path, url, shell_execution=True):
            _send_socket_turn(tmp_path / "pal.sock", "exercise shell watches")
            assert woke.wait(5)
            time.sleep(.4)
            assert len(ids) == count
            assert len(seen) == 4
            stamp, packet = seen[-1]
            assert all(f"session_id={sid}." in packet for sid in ids)
            if expiry:
                assert packet.count("Suggested wait_ms=600.") == count
                assert "Shell completion" not in packet
                assert packet.count("Still waiting") == count
                assert "terminate_shell_session" not in packet
                assert "returncode" not in packet
            else:
                assert "Shell completion" in packet and "finished" in packet
                assert "returncode" not in packet and "remaining_ms" not in packet
                assert "wake event" not in packet
                assert stamp - seen[0][0] < 3.95
    finally:
        server.shutdown()
        server.server_close()
