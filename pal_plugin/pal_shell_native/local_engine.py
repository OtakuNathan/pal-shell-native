"""Supervise one owned C++ subprocess and its private Typed RPC connection."""
from __future__ import annotations

import asyncio
from contextlib import suppress
import fcntl
import importlib.metadata
import itertools
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
from uuid import uuid4

from pal_shell_contracts.package_layout import packaged_engine, platform_key

from . import local_wire

VERSION = "0.9.2"
_RANGE = 1 << 20
_FIRST = 1 << 47
_END = 1 << 48
_PENDING_LIMIT = 128
_PRIVATE_IDS = itertools.count(1, _RANGE)


def _engine_source(package_root):
    if package_root is not None and (package_root / "backend").exists():
        source = packaged_engine(package_root)
    elif package_root is not None and (package_root / ".pal-package.json").is_file():
        raise RuntimeError("remote package is missing its bundled local engine")
    elif path := os.environ.get("PAL_SHELL_LOCAL_WORKER"):
        # Explicit source-tree test/development launch. Never used by a .palpkg.
        source = Path(path)
    else:
        source = Path(importlib.metadata.distribution("pal-shell-native").locate_file("libexec/pal-shell-local-worker"))
    if not source.is_file() or source.is_symlink():
        raise RuntimeError(f"Missing local engine for {platform_key()}")
    return source


def _reserve_ids(directory):
    if directory is None:
        # Isolated role/test owners do not share IDs with the resident plugin.
        first = next(_PRIVATE_IDS)
        return first, first + _RANGE
    with (directory / "ids.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        path = directory / "next-id"
        first = json.loads(path.read_text())["next"] if path.exists() else _FIRST
        if not _FIRST <= first <= _END - _RANGE or first % _RANGE:
            raise RuntimeError("Local engine session ID range is invalid or exhausted")
        from pal.packages.process import atomic_json

        atomic_json(path, {"next": first + _RANGE})
        return first, first + _RANGE


def _header(data):
    size, = struct.unpack("!I", data)
    if not 8 <= size <= local_wire.FRAME_LIMIT:
        raise ValueError("invalid local engine frame")
    return size


def _sync_read(sock, size):
    chunks = bytearray()
    while len(chunks) < size:
        chunk = sock.recv(size - len(chunks))
        if not chunk:
            raise EOFError("local engine closed before ready")
        chunks.extend(chunk)
    return bytes(chunks)


_SESSION_FIELDS = {
    "read": ("wait",), "watch": ("wait", "timeout"), "extend": ("timeout",),
    "write": ("text",), "resize": ("rows", "columns"), "acknowledge": ("terminal",),
    "unwatch": (), "terminate": (), "release": (), "release_output": (),
    "cancel_request": (), "release_write": (),
}


def _command(number, operation, args, approval, epoch):
    value = {"request": number, "operation": operation}
    if operation == "run":
        shell, text, cwd, tty, wait, timeout, stdin = args
        value.update(shell=shell, text=text, cwd=cwd or os.getcwd(),
                     tty=tty, wait=wait, timeout=timeout, has_stdin=stdin is not None,
                     stdin=stdin if stdin is not None else b"", authorized=approval is not None,
                     approval=approval or b"", epoch=epoch)
    elif operation != "acquire_write":
        session, *rest = args
        value.update(session=session, **dict(zip(_SESSION_FIELDS[operation], rest, strict=True)))
    return value


class LocalEngine:
    def __init__(self, *, package_root=None, runtime_root=None, role=False, capacity=32):
        from pal_shell_native.native_local import load_local
        self.reply_module = load_local(package_root)
        state = Path(runtime_root) / "data" / "local-shell" if runtime_root and not role else None
        if state is not None:
            state.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.first, self.end = _reserve_ids(state)
        source = _engine_source(package_root)
        self.directory = tempfile.TemporaryDirectory(prefix="pal-local-engine-", dir=state)
        self.output_dir = Path(self.directory.name)
        self.epoch = uuid4().hex
        self.role = bool(role)
        self.closed = False
        self.process = None
        self.socket = None
        self._native = None
        self._loop = None
        self._loop_thread = None
        self._reader_fd = None
        self._driving = False
        try:
            executable = self.output_dir / "pal-shell-local-worker"
            shutil.copyfile(source, executable)
            executable.chmod(0o700)
            self.socket, child = socket.socketpair()
            with child:
                self.process = subprocess.Popen(
                    [str(executable), str(child.fileno()), self.epoch, str(capacity),
                     str(self.first), str(self.end), self.directory.name, "role" if role else "resident"],
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, pass_fds=(child.fileno(),),
                    start_new_session=True,
                )
            self.socket.settimeout(5)
            self.socket.sendall(local_wire.request("Hello", 1))
            packet = _sync_read(self.socket, _header(_sync_read(self.socket, 4)))
            if packet[:8] != struct.pack("!Q", 1):
                raise ValueError("unexpected local engine handshake identity")
            hello = local_wire.response("Hello", packet[8:])
            if hello != {"pid": self.process.pid, "epoch": self.epoch.encode(), "version": VERSION.encode()}:
                raise RuntimeError("local engine handshake did not match the installed package")
            self.socket.setblocking(False)
        except BaseException:
            self.close()
            raise

    @property
    def inflight(self):
        if self._native is not None:
            return self._native.inflight_size()
        return 0

    @property
    def awaiting_admission(self):
        if self._native is not None:
            return self._native.awaiting_size()
        return 0

    def connect(self, event, failed):
        self.event, self.failed = event, failed
        if os.name != "nt":
            # Both resident and isolated role clients use the same generic
            # transport. No resident host owner or target configuration loads.
            module = self.reply_module
            if getattr(module, "LOCAL_HOST_TRANSPORT_VERSION", 0) != 1:
                raise ImportError("matching native local host transport required")
            loop = asyncio.get_running_loop()
            transport = module.LocalHostTransport(self.socket.fileno(), self.first, self.end, str(self.output_dir))
            if transport.transport_status() != 0:
                transport.close_transport()
                raise RuntimeError("native local host transport initialization failed")
            descriptor = transport.backend_fd()
            if descriptor < 0:
                transport.close_transport()
                raise RuntimeError("native local host transport requires an async backend descriptor")
            self._native = transport
            self._loop = loop
            self._loop_thread = threading.get_ident()
            self._reader_fd = descriptor
            try:
                loop.add_reader(descriptor, self._drive_native)
            except BaseException:
                self._reader_fd = None
                self._native = None
                transport.close_transport()
                raise
            return
        raise RuntimeError("Native local transport is unavailable on this platform")

    def _drive_native(self):
        if self._driving or self._native is None:
            return
        self._driving = True
        try:
            while self._native is not None:
                self._native.drive()
                code, lost, lost_error, events = self._native.drain()
                if code != 0:
                    raise RuntimeError("native local host transport accessed from foreign owner")
                for item in events:
                    if not self.closed:
                        self.event(item)
                if lost:
                    self._lost(RuntimeError(lost_error or "local engine connection closed"))
                    break
                if not events:
                    break
        finally:
            self._driving = False

    def submit(self, operation, number, args, *, approval=None):
        if self.closed or self.process.poll() is not None:
            raise RuntimeError("local engine is unavailable")
        command = _command(number, operation, args, approval, self.epoch)
        if self._native is not None:
            code, diagnostic = self._native.submit(command, operation == "cancel_request")
            if code != 0:
                if code in (3, 5):
                    raise ValueError(diagnostic or "invalid local engine request")
                raise RuntimeError(diagnostic or "local engine request rejected")
            self._drive_native()
            return
        raise RuntimeError("Local engine transport is not connected")

    def _lost(self, error):
        if not self.closed:
            self._disconnect()
            self.failed(error)

    def _close_native_on_owner(self):
        if self._reader_fd is not None and self._loop is not None:
            with suppress(Exception):
                self._loop.remove_reader(self._reader_fd)
            self._reader_fd = None
        if self._native is not None:
            native = self._native
            self._native = None
            native.close_transport()

    def _disconnect(self):
        self.closed = True
        if self._native is not None:
            if threading.get_ident() == self._loop_thread:
                self._close_native_on_owner()
            elif self._loop is not None and self._loop.is_running():
                module = self.reply_module
                receipt = module.LifecycleReply(True)
                if receipt.ready():
                    def finish():
                        try:
                            self._close_native_on_owner()
                        except BaseException as error:
                            receipt.complete(True, error)
                        else:
                            receipt.complete(False, None)
                    with suppress(RuntimeError):
                        self._loop.call_soon_threadsafe(finish)
                        receipt.take()
        if self.socket is not None:
            with suppress(OSError):
                self.socket.shutdown(socket.SHUT_RDWR)
            self.socket.close()

    def close(self):
        self._disconnect()
        if self.process is not None:
            # EOF closes admission and reaps the engine's command groups.
            self.process.wait(timeout=10)
        self.directory.cleanup()
