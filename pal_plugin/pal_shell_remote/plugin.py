from __future__ import annotations

import json
import logging
import os
from pathlib import Path
import subprocess
import signal
import sys
import tempfile
import time
import tomllib

from pal.foundation.sidecar import SidecarEndpoint, SidecarRpcClient, python_subprocess_env
from pal_shell_contracts import (load_local_target, local_worker_config_path, parse_remote_targets)
from pal_shell_contracts.package_layout import hub_dependency_root
from .port import HubPort


LOGGER = logging.getLogger(__name__)


def _provision_local_worker(runtime_root):
    """Create the unprivileged built-in target 0 worker configuration once."""
    config = local_worker_config_path(runtime_root)
    if config.is_file():
        return
    key_path = runtime_root / 'remote' / 'pal-main-remote.key'
    if not key_path.is_file():
        return
    try:
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        key = Ed25519PrivateKey.from_private_bytes(bytes.fromhex(key_path.read_text().strip()))
        public_key = key.public_key().public_bytes_raw().hex()
        config.parent.mkdir(parents=True, exist_ok=True)
        socket_path = runtime_root / 'data' / 'local-worker' / 'worker.sock'
        socket_path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        values = {'worker_id': 'local-worker', 'client_id': 'pal-main', 'client_public_key': public_key,
                  'socket_path': str(socket_path), 'shell': '/bin/bash', 'shutdown_policy': 'disabled'}
        text = ''.join(f'{name} = {json.dumps(value)}\n' for name, value in values.items())
        fd = os.open(config, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        with os.fdopen(fd, 'w') as stream:
            stream.write(text)
    except FileExistsError:
        pass
    except Exception as exc:
        LOGGER.warning('Could not provision built-in local worker configuration: %s', exc)


class RemoteHubClient:
    def __init__(self, runtime_root, owner):
        self.runtime_root = Path(runtime_root)
        self.process = self.worker_process = self.directory = self.port = None
        self.owner = owner

    def start(self):
        config = self.runtime_root / 'config' / 'remote.toml'
        try:
            config_data = tomllib.loads(config.read_text())
        except FileNotFoundError:
            config_data = {}
        if 'local_privilege_target' in config_data:
            raise ValueError('local_privilege_target was removed; target 0 is the built-in local worker')
        targets = parse_remote_targets(config_data.get('targets', []))
        _provision_local_worker(self.runtime_root)
        local_target = load_local_target(self.runtime_root)
        if not targets and local_target is None:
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
            if local_target is not None:
                self.worker_process = subprocess.Popen([sys.executable, '-m', 'pal_shell_worker', '--config',
                    str(local_worker_config_path(self.runtime_root))], env=env, start_new_session=True,
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    if self.worker_process.poll() is not None:
                        LOGGER.warning('Built-in local worker exited during startup with status %s', self.worker_process.returncode)
                        break
                    if Path(local_target.socket_path).exists():
                        time.sleep(.1)
                        if self.worker_process.poll() is None:
                            break
                        LOGGER.warning('Built-in local worker exited during startup with status %s', self.worker_process.returncode)
                        break
                    time.sleep(.05)
                else:
                    LOGGER.warning('Built-in local worker socket did not appear during startup')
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
            self.owner.attach_remote(self.port)
            return self.port
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.port:
            self.port.closed = True
            if self.owner:
                self.owner.detach_remote(self.port)
        for attribute, message in (('process', 'hub'), ('worker_process', 'built-in local worker')):
            process = getattr(self, attribute)
            if process:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        # Killing the local sidecar does not signal independent remote workers.
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait(timeout=5)
                setattr(self, attribute, None)
        if self.directory:
            self.directory.cleanup()
            self.directory = None
