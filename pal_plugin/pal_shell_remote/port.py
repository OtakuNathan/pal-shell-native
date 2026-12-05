"""Detached-value port; no resident shell object depends on plugin implementation."""
from pal.foundation.sidecar import SidecarRpcClient
from pal_shell_contracts import RemoteFailure


class HubPort:
    def __init__(self, endpoint):
        # Include bounded queueing, SSH/handshake and the maximum RPC wait.
        self.client = SidecarRpcClient(endpoint, request_timeout_seconds=375, unix_only=True) if endpoint else None
        self.closed = False

    async def call(self, method, params):
        if self.closed:
            raise RemoteFailure('backend_unavailable', 'Remote plugin is detached')
        if self.client is None:
            if method == 'list':
                return {'targets': []}
            if method == 'resolve_local_privilege':
                raise RemoteFailure('privilege_unconfigured', 'Local privilege requires a configured same-machine worker')
            raise RemoteFailure('invalid_target', 'No remote targets configured; add config/remote.toml and reload remote')
        try:
            response = await self.client.request(method, params)
        except Exception as exc:
            raise RemoteFailure('hub_unavailable', 'Hub could not confirm the response', effect='unknown') from exc
        if self.closed:
            raise RemoteFailure('backend_unavailable', 'Remote plugin generation retired during request', effect='unknown')
        if 'error' in response:
            error = response['error']
            raise RemoteFailure(error['code'], error['message'], effect=error.get('effect', 'unknown'),
                                operation_id=error.get('operation_id', ''))
        return response['result']

    async def resolve(self, target):
        return await self.call('resolve', {'target': target})

    async def request(self, target, method, params, epoch=None, *, binding=''):
        return await self.call('request', {'target': target, 'method': method, 'params': params,
                                          'runtime_epoch': epoch, 'binding': binding})

    async def list(self, refresh=False, *, target=None, wait_ready_ms=0):
        return (await self.call('list', {'refresh': refresh, 'target': target, 'wait_ready_ms': wait_ready_ms}))['targets']
