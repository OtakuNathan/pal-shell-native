"""Round-trip latency including local Portal submission and both output files."""
from pathlib import Path
import statistics
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from test_bash_pool import Worker


def benchmark(size, command, interval, count=40):
    with tempfile.TemporaryDirectory() as tmp:
        worker = Worker(tmp, size)
        samples = []
        try:
            worker.run('', operation='release_output', session=worker.run('true')['output'])
            for _ in range(count):
                if interval:
                    time.sleep(interval)
                start = time.monotonic_ns()
                event = worker.run(command)
                elapsed = (time.monotonic_ns() - start) / 1e6
                if event['returncode'] or event['status'] != b'exited':
                    raise RuntimeError(event)
                worker.run('', operation='release_output', session=event['output'])
                samples.append(elapsed)
        finally:
            worker.close()
        print(f'{command:<20} gap={interval*1000:3.0f}ms pool={size} '
              f'p50={statistics.median(samples):.3f}ms p95={statistics.quantiles(samples,n=20)[18]:.3f}ms',
              flush=True)


if __name__ == '__main__':
    for command in ('true', 'pwd', '/usr/bin/true', 'git --version'):
        for size in (0, 1):
            benchmark(size, command, .03)
    for size in (0, 1, 4):
        benchmark(size, 'true', 0)
