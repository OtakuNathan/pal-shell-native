"""Private, unprivileged worker/client workloads for matched-profile comparison."""
import argparse
import asyncio
import json
import math
from pathlib import Path
import resource
import tempfile
import time
from uuid import uuid4

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from pal_shell_worker import PROTOCOL_VERSION
from pal_shell_worker.client import Connection
from pal_shell_worker.worker import Worker, WorkerConfig
import _pal_shell_runtime as native


def distribution(values):
    values = sorted(values)
    return {f'p{p}_ms': round(values[math.ceil(len(values) * p / 100) - 1], 4) for p in (50, 95, 99)}


async def benchmark(rounds, allocations=False):
    if allocations:
        import tracemalloc
        tracemalloc.start()
    cpu_before = resource.getrusage(resource.RUSAGE_SELF)
    with tempfile.TemporaryDirectory(prefix='shell-portal-bench-') as directory:
        key = Ed25519PrivateKey.generate()
        worker = await Worker(WorkerConfig('benchmark', 'client', key.public_key().public_bytes_raw().hex(),
            Path(directory) / 'worker.sock', output_limit=4096, retained_limit=131072)).start()
        client = Connection(worker.config.socket_path, client_id='client', private_key=key, worker_id='benchmark')
        calls = 0
        async def request(method, values=None):
            nonlocal calls
            calls += 1
            return await client.request(method, values or {})
        async def timed(method, values=None):
            started = time.perf_counter_ns()
            await request(method, values)
            return (time.perf_counter_ns() - started) / 1e6
        try:
            await client.connect()
            for _ in range(10):
                await request('metadata')
            metadata = [await timed('metadata') for _ in range(rounds)]
            submit, workflow = [], []
            for _ in range(rounds):
                operation = uuid4().hex
                started = time.perf_counter_ns()
                receipt = await request('submit', {'operation_id': operation,
                    'cmd': 'printf fixture; printf error >&2', 'wait_ms': 5000})
                if receipt['state'] == 'pending':
                    receipt = await request('query', {'operation_id': operation, 'wait_ms': 5000})
                assert receipt['state'] == 'complete' and receipt['error'] is None, receipt
                submit.append((time.perf_counter_ns() - started) / 1e6)
                result = receipt['result']
                assert result['returncode'] == 0
                for stream, expected in (('stdout', b'fixture'), ('stderr', b'error')):
                    output = await request('output', {'snapshot': result['snapshot'], 'stream': stream})
                    assert output['data'] == expected
                await request('release', {'output_id': result['output_id']})
                workflow.append((time.perf_counter_ns() - started) / 1e6)
            query = [await timed('query', {'operation_id': operation}) for _ in range(rounds)]
            concurrent = []
            for _ in range(max(4, rounds // 8)):
                concurrent.extend(await asyncio.gather(*(timed('query', {'operation_id': operation}) for _ in range(8))))
            cpu = resource.getrusage(resource.RUSAGE_SELF)
            allocation_info = {}
            if allocations:
                current, peak = tracemalloc.get_traced_memory()
                blocks = sum(item.count for item in tracemalloc.take_snapshot().statistics('traceback'))
                allocation_info = {'python_traced_current_bytes': current, 'python_traced_peak_bytes': peak, 'python_live_traced_blocks': blocks}
                tracemalloc.stop()
            return {**allocation_info, 'scope': 'same-process worker+client; child CPU excluded', 'allocation_instrumentation': allocations, 'protocol': PROTOCOL_VERSION, 'engine': native.__file__, 'rounds': rounds, 'rpc_calls': calls,
                'cpu_seconds': round(cpu.ru_utime + cpu.ru_stime - cpu_before.ru_utime - cpu_before.ru_stime, 4),
                'peak_rss_kib': cpu.ru_maxrss,
                'context_switches': cpu.ru_nvcsw + cpu.ru_nivcsw - cpu_before.ru_nvcsw - cpu_before.ru_nivcsw,
                'workloads': {name: distribution(values) for name, values in (
                    ('metadata_cold_boundary', metadata), ('confirmed_submit', submit),
                    ('submit_read_release', workflow), ('journal_query', query), ('concurrent_8_queries', concurrent))}}
        finally:
            await client.close()
            await worker.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rounds', type=int, default=150)
    parser.add_argument('--allocations', action='store_true', help='separate instrumented Python allocation sample')
    args = parser.parse_args()
    if args.rounds < 8:
        parser.error('at least 8 rounds required')
    print(json.dumps(asyncio.run(benchmark(args.rounds, args.allocations)), indent=2))
