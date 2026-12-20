"""Compare the same Portal request against cold, prewarmed and COW Bash."""
from pathlib import Path
import os
import resource
import statistics
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tests'))
import test_bash_pool as fixture


def cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def run(binary, capacity, command, gap, count, tty=False):
    fixture.WORKER = binary
    shell = os.environ['PAL_SHELL_BASH_ROOT'] + '/bash' if sys.platform == 'darwin' else '/bin/bash'

    samples = []
    with tempfile.TemporaryDirectory() as tmp:
        start_cpu = cpu()
        worker = fixture.Worker(tmp, capacity)
        try:
            for i in range(count + 1):
                if gap and i:
                    time.sleep(gap)
                start = time.monotonic_ns()
                event = worker.run(command, tty=tty, shell=shell)
                elapsed = (time.monotonic_ns() - start) / 1e6
                if event['returncode'] or event['status'] != b'exited':
                    raise RuntimeError(event)
                if i:
                    samples.append(elapsed)
                worker.run('', operation='release_output', session=event['output'])
        finally:
            worker.close()
        cost = 1000 * (cpu() - start_cpu) / count
    print(f'{command:<16} tty={int(tty)} gap={gap*1000:2.0f}ms {binary.name:<22} slots={capacity} '
          f'p50={statistics.median(samples):.3f} p95={statistics.quantiles(samples,n=20)[18]:.3f} '
          f'cpu/job={cost:.3f}ms', flush=True)


if __name__ == '__main__':
    directory = Path(sys.argv[1]).resolve()
    normal = directory / 'pal-shell-local-worker'
    if sys.platform == 'darwin':
        for tty in (False, True):
            for capacity in (0, 'demand'):
                run(normal, capacity, 'true', 0, 100, tty)
                run(normal, capacity, 'printf ok', 0, 100, tty)
        sys.exit(0)
    for command, gap, count in [('true', .02, 80), ('git --version', .02, 80), ('true', 0, 300)]:
        for target, slots in [(normal, 0), (normal, 1), (normal, "demand")]:
            run(target, slots, command, gap, count)
        if not gap:
            run(normal, 4, command, gap, count)
    for target, slots in [(normal, 0), (normal, "demand")]:
        run(target, slots, "true", 0, 300, tty=True)
        run(target, slots, "stty size", 0, 150, tty=True)
