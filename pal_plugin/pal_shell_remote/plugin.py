from __future__ import annotations

import os
from pathlib import Path
import subprocess
import signal
import sys
import tempfile
import time
import tomllib

from pal.foundation.sidecar import SidecarEndpoint, SidecarRpcClient, python_subprocess_env
from pal_shell_contracts.package_layout import hub_dependency_root
from .port import HubPort


class RemoteHubClient:
    def __init__(self, runtime_root, owner, *, dispatch=None):
        self.runtime_root = Path(runtime_root)
        self.process = self.directory = self.port = None
        self.owner = owner
        self.dispatch = dispatch or (lambda operation: operation())

    def start(self):
        config = self.runtime_root / 'config' / 'remote.toml'
        try:
            config_data = tomllib.loads(config.read_text())
        except FileNotFoundError:
            config_data = {}
        targets = config_data.get('targets', [])
        if not isinstance(targets, list):
            raise ValueError('remote.toml targets must be an array of tables')
        if not targets:
            if config_data.get('local_privilege_target') is not None:
                raise ValueError('local_privilege_target requires an explicit configured worker')
            # Default-enabled local-only installations need no RPC package or sidecar.
            self.port = HubPort(None)
            return self._attach()
        self.directory = tempfile.TemporaryDirectory(prefix='pal-hub-')
        endpoint = SidecarEndpoint(self.runtime_root, 'remote', runtime_dir_override=Path(self.directory.name))
        self.port = HubPort(endpoint)
        try:
            env = python_subprocess_env()
            # palpkg places this module under runtime/plugins/community/remote,
            # outside site-packages. The sidecar must load this installed generation.
            plugin_root = Path(__file__).resolve().parent.parent
            dependency = hub_dependency_root(plugin_root)
            prefix = [str(plugin_root)]
            if dependency is not None:
                prefix.insert(0, str(dependency))
                env["PAL_SHELL_HUB_DEPENDENCIES"] = str(dependency)
            env['PYTHONPATH'] = os.pathsep.join([*prefix, *filter(None, env.get('PYTHONPATH', '').split(os.pathsep))])
            self.process = subprocess.Popen([sys.executable, '-m', 'pal_shell_remote.hub', '--config', str(config),
                '--directory', self.directory.name], env=env, start_new_session=True,
                stdin=subprocess.DEVNULL)
            for _ in range(100):
                if self.process.poll() is not None:
                    raise RuntimeError('Remote hub exited during startup')
                if endpoint.socket_path.exists():
                    health = SidecarRpcClient(endpoint, request_timeout_seconds=2, unix_only=True).request_sync('health', {})['result']
                    if health['pid'] != self.process.pid or health['protocol'] != 1:
                        raise RuntimeError('Remote hub ownership mismatch')
                    break
                time.sleep(.05)
            else:
                raise RuntimeError('Remote hub startup timed out')
            return self._attach()
        except BaseException:
            self.close()
            raise

    def _attach(self):
        try:
            if self.port.client and self.owner._shell is not None:
                for target in {t.target for t in self.owner.shell.operations.values()}:
                    reply = self.port.client.request_sync('restore_execution', {
                        'target': target, 'records': self.owner.shell.execution_records(target)})
                    if 'error' in reply:
                        raise RuntimeError('Cannot restore retained remote execution admission')
            self.dispatch(lambda: self.owner.attach_remote(self.port))
            return self.port
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.port:
            self.port.closed = True
            if self.owner:
                self.dispatch(lambda: self.owner.detach_remote(self.port))
        if self.process:
            if self.process.poll() is None:
                self.process.terminate()
                try:
                    self.process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    # Killing the local hub does not signal the independent worker.
                    os.killpg(self.process.pid, signal.SIGKILL)
                    self.process.wait(timeout=5)
            self.process = None
        if self.directory:
            self.directory.cleanup()
            self.directory = None
