"""Private local, unprivileged shell-engine baseline; no Pal/provider/remote I/O."""
from __future__ import annotations

import argparse
import itertools
import json
import math
import queue
import resource
import sys
import time

import _pal_shell_runtime as native


def stats(samples: list[float]) -> dict[str, float]:
    ordered = sorted(samples)
    return {f"p{p}_ms": round(ordered[math.ceil(p / 100 * len(ordered)) - 1], 3)
            for p in (50, 95, 99)}


def benchmark(rounds: int) -> dict:
    events = queue.Queue()
    ids = itertools.count(1)
    started = time.perf_counter_ns()
    runtime = native.Runtime(32)
    native.connect(runtime, events.put)
    startup = (time.perf_counter_ns() - started) / 1e6
    result = {}

    def send(method, *args):
        request = next(ids)
        start = time.perf_counter_ns()
        getattr(runtime, method)(request, *args)
        return request, start

    def receive(pending):
        values = {}
        limit = time.monotonic() + 20
        while len(values) < len(pending):
            event = events.get(timeout=max(0, limit - time.monotonic()))
            req = event["request_id"]
            if req in pending:
                if req in values:
                    raise RuntimeError("duplicate benchmark request receipt")
                values[req] = (event, (time.perf_counter_ns() - pending[req]) / 1e6)
        return values

    def call(method, *args):
        req, start = send(method, *args)
        return receive({req: start})[req]

    def run(command, wait=5000):
        return call("run", "/bin/sh", command, "", False, wait, 0, 4096)

    def release(event):
        receipt, _ = call("release_output", event["output_id"])
        assert receipt["status"] != "failed", receipt

    try:
        for _ in range(10):
            event, _ = run("printf warm")
            assert event["returncode"] == 0
            release(event)
        samples = []
        for _ in range(rounds):
            event, ms = run("printf fixture; printf error >&2")
            assert (event["status"], event["stdout_bytes"], event["stderr_bytes"]) == ("exited", b"fixture", b"error")
            samples.append(ms)
            release(event)
        result["foreground"] = stats(samples)

        samples = []
        handoffs = []
        for _ in range(max(10, rounds // 4)):
            event, ms = run("sleep 0.01; printf done", wait=0)
            assert event["status"] == "running" and event["session_id"] > 0
            handoffs.append(ms)
            session = event["session_id"]
            receipt, _ = call("acknowledge", session, False)
            assert receipt["status"] == "acknowledged"
            terminal, elapsed = call("read", session, 5000)
            assert (terminal["status"], terminal["stdout_bytes"]) == ("exited", b"done")
            samples.append(elapsed)
            release(terminal)
        result["background_handoff"] = stats(handoffs)
        result["background_read"] = stats(samples)

        samples = []
        for _ in range(max(4, rounds // 8)):
            pending = dict(send("run", "/bin/sh", "printf parallel", "", False, 5000, 0, 4096)
                           for _ in range(8))
            values = receive(pending)
            for event, ms in values.values():
                assert (event["status"], event["stdout_bytes"]) == ("exited", b"parallel")
                samples.append(ms)
                release(event)
        result["concurrent_8"] = stats(samples)
    finally:
        runtime.close()
    usage = resource.getrusage(resource.RUSAGE_SELF)
    return {"engine_path": native.__file__, "python": sys.version.split()[0], "rounds": rounds,
            "startup_ms": round(startup, 3), "process_cpu_seconds": round(usage.ru_utime + usage.ru_stime, 4),
            "peak_rss_raw": usage.ru_maxrss, "rss_units": "bytes" if sys.platform == "darwin" else "KiB",
            "workloads": result}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=150)
    args = parser.parse_args()
    if args.rounds < 8:
        parser.error("--rounds must be at least 8")
    print(json.dumps(benchmark(args.rounds), indent=2))
