"""One optional sidecar with a long-lived loop, containing all configured slots."""
from __future__ import annotations

import argparse
import asyncio
import os
from pathlib import Path
import signal
import tomllib

from pal.foundation.sidecar import (SidecarEndpoint, start_sidecar_server, cleanup_sidecar_endpoint,
                                    handle_sidecar_client, dispatch_sidecar_request)
from pal_shell_worker.protocol import RemoteError
from pal_shell_contracts import Target, RemoteFailure, resolve_target
from .slot import RemoteSlot


def _target_fields(config):
    from dataclasses import asdict
    import hashlib
    import json
    binding = hashlib.sha256(json.dumps(asdict(config), sort_keys=True).encode()).hexdigest()
    direct_local_unix = (not config.ssh_host and not config.worker_port
                         and Path(config.socket_path).is_absolute())
    return (config.target, config.name, config.shortcut, config.worker_id, binding, direct_local_unix)


class _SlotMap(dict):
    def __init__(self, registry):
        super().__init__()
        self._registry = registry

    def __setitem__(self, key, slot):
        config = getattr(slot, 'config', None)
        if config is not None:
            self._registry.upsert_target(*_target_fields(config))
        super().__setitem__(key, slot)


class RemoteHub:
    def __init__(self, targets, *, cache_directory=None, local_privilege_target=None):
        import _pal_shell_host as native_host
        from pal_shell_worker.transport import Executor
        if getattr(native_host, 'HUB_REGISTRY_VERSION', 0) != 1:
            raise ImportError('matching native hub registry required')
        targets = list(targets)
        self.registry = native_host.HubRegistry(True)
        self.slots = _SlotMap(self.registry)
        for config in targets:
            code = self.registry.add_target(*_target_fields(config))
            if code == 3:
                raise ValueError('Duplicate remote target')
            if code == 4:
                raise ValueError('Target shortcuts must be unique')
            if code != 0:
                raise ValueError('Invalid remote target configuration')
        self.local_privilege_target = None
        if local_privilege_target is not None:
            if type(local_privilege_target) is not int or local_privilege_target <= 0:
                raise ValueError('local_privilege_target must be a positive configured target ID')
            rc = self.registry.set_local_privilege_target(local_privilege_target)
            if rc != 0:
                raise ValueError('local_privilege_target requires an explicit direct local Unix socket worker')
            self.local_privilege_target = local_privilege_target
        self.registry.freeze()
        self.executor = Executor() if targets else None
        from .capability_cache import CapabilityCache
        cache = CapabilityCache(Path(cache_directory)) if cache_directory is not None else None
        for config in targets:
            dict.__setitem__(self.slots, config.target, RemoteSlot(config, self.executor, capability_cache=cache))

    def _resolve(self, value):
        if type(value) is int:
            reply = self.registry.resolve_id(value)
        elif isinstance(value, str):
            reply = self.registry.resolve_alias(value)
        else:
            reply = (False, 'invalid_target', 'Target is not configured. Use an exact name, shortcut or JSON integer ID from list_targets.', '')
        if not reply[0]:
            raise RemoteFailure(reply[1], reply[2])
        return reply[1]

    async def call(self, method, params):
        if not self.registry.begin_dispatch():
            return {'error': {'code': 'backend_unavailable', 'message': 'Remote hub is closed', 'effect': 'not_started'}}
        try:
            if method == 'health':
                result = {'pid': os.getpid(), 'protocol': 1}
            elif method == 'identity':
                from pal_shell_worker.metadata import machine_identity
                result = {'machine_identity': machine_identity()}
            elif method == 'resolve_local_privilege':
                reply = self.registry.resolve_local_privilege()
                if not reply[0]:
                    raise RemoteError(reply[1], reply[2])
                result = reply[1]
            elif method == 'resolve':
                result = self._resolve(params.get('target'))
            elif method == 'list':
                wait_ready_ms = params.get('wait_ready_ms', 0)
                if type(wait_ready_ms) is not int or not 0 <= wait_ready_ms <= 300000:
                    raise RemoteError('invalid_request', 'wait_ready_ms must be between 0 and 300000')
                target = params.get('target')
                if target is not None:
                    target = self._resolve(target)['target']
                selected = self.slots.values() if target is None else (self.slots[target],)
                result = {'targets': await asyncio.gather(*(s.describe(params.get('refresh', False),
                    wait_ready_ms=wait_ready_ms) for s in selected))}
            else:
                resolved = self._resolve(params.get('target'))
                if params.get('binding') and not self.registry.verify_binding(resolved['target'], params['binding']):
                    raise RemoteError('target_changed', 'Target configuration changed; resolve it again')
                slot = self.slots[resolved['target']]
                if method == 'restore_execution':
                    slot.execution.restore(params['records'])
                    result = slot.execution.status()
                elif method == 'cancel_prepared':
                    slot.execution.cancel_prepared(params['operation_id'])
                    result = slot.execution.status()
                elif method == 'start':
                    wait_ready_ms = params.get('wait_ready_ms', 0)
                    if type(wait_ready_ms) is not int or not 0 <= wait_ready_ms <= 300000:
                        raise RemoteError('invalid_request', 'wait_ready_ms must be between 0 and 300000')
                    result = await slot.start(params.get('action'))
                    result['readiness'] = 'unverified'
                    if wait_ready_ms and result.get('returncode') == 0:
                        observation = await slot.describe(True, wait_ready_ms=wait_ready_ms)
                        result.update(readiness=observation['readiness'], observation=observation)
                elif method == 'approve':
                    from pal_shell_worker.client import load_private_key
                    from pal_shell_worker.protocol import canonical
                    grant = params['approval']
                    c = slot.config
                    if (grant['client_id'] != c.client_id or grant['worker_id'] != c.worker_id or
                        grant['target'] != c.target or grant['runtime_epoch'] != slot.epoch):
                        raise RemoteError('approval_invalid', 'Approval identity changed')
                    signature = load_private_key(c.client_key).sign(canonical(grant)).hex()
                    result = await slot.request('commit_privileged', {'operation_id': grant['operation_id'], 'signature': signature}, grant['runtime_epoch'])
                    if params.get('action') == 'shutdown':
                        if result.get('state') == 'pending':
                            result = await slot.request('query', {'operation_id': grant['operation_id'], 'wait_ms': 1000}, grant['runtime_epoch'])
                        if (result.get('result') or {}).get('status') == 'accepted':
                            slot.expected_offline = True
                elif method == 'request':
                    result = await slot.request(params['method'], params.get('params', {}), params.get('runtime_epoch'))
                else:
                    raise RemoteError('unknown_method', 'Unknown hub method')
            return {'result': result}
        except RemoteError as exc:
            return {'error': exc.payload()}
        except RemoteFailure as exc:
            return {'error': {'code': exc.code, 'message': str(exc), 'effect': exc.effect}}
        finally:
            self.registry.end_dispatch()

    async def close(self):
        self.registry.begin_close()
        await asyncio.gather(*(slot.close() for slot in self.slots.values()))
        if self.executor:
            await self.executor.close()
        self.registry.finish_close()


async def serve(config, directory):
    if dependency := os.environ.get("PAL_SHELL_HUB_DEPENDENCIES"):
        import _pal_shell_host
        if (getattr(_pal_shell_host, 'REMOTE_GATE_VERSION', 0) != 1
                or getattr(_pal_shell_host, 'SLOT_REQUEST_VERSION', 0) != 1
                or getattr(_pal_shell_host, 'SLOT_TRANSPORT_VERSION', 0) != 1
                or getattr(_pal_shell_host, 'HUB_REGISTRY_VERSION', 0) != 1
                or not Path(_pal_shell_host.__file__).resolve().is_relative_to(Path(dependency).resolve())):
            raise RuntimeError("Hub loaded native owners from outside its plugin generation")
        import _pal_shell_rpc
        if (getattr(_pal_shell_rpc, 'CLIENT_REQUEST_VERSION', 0) != 1
                or not Path(_pal_shell_rpc.__file__).resolve().is_relative_to(Path(dependency).resolve())):
            raise RuntimeError("Hub loaded RPC from outside its plugin generation")
    config_data = tomllib.loads(config.read_text())
    targets = [Target(**item) for item in config_data.get('targets', [])]
    hub = RemoteHub(targets, cache_directory=config.parent.parent / 'data' / 'remote-capabilities',
                    local_privilege_target=config_data.get('local_privilege_target'))
    endpoint = SidecarEndpoint(directory, 'remote', runtime_dir_override=directory)
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for signum in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(signum, stop.set)
    async def dispatch(request):
        return await dispatch_sidecar_request(request, hub.call)
    clients = set()
    async def connected(reader, writer):
        task = asyncio.current_task()
        clients.add(task)
        try:
            await handle_sidecar_client(reader, writer, dispatch)
        finally:
            clients.discard(task)
    server, transport = await start_sidecar_server(endpoint, connected)
    if transport['transport'] != 'unix':
        server.close()
        await server.wait_closed()
        await cleanup_sidecar_endpoint(endpoint)
        raise RuntimeError('Remote hub requires a private Unix endpoint')
    try:
        await stop.wait()
    finally:
        server.close()
        for task in list(clients):
            task.cancel()
        await asyncio.gather(*clients, return_exceptions=True)
        await server.wait_closed()
        await hub.close()
        await cleanup_sidecar_endpoint(endpoint)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--config', required=True, type=Path)
    parser.add_argument('--directory', required=True, type=Path)
    args = parser.parse_args()
    asyncio.run(serve(args.config, args.directory))


if __name__ == '__main__':
    main()
