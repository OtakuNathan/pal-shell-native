"""Cold package workers transfer lifecycle calls to the existing callback owner."""
import asyncio
import threading

from .host_owners import load_host
from .observation_ledger import _checked


class LifecycleOwner:
    def __init__(self, core=None):
        self.core = core
        self.thread = threading.get_ident()
        try:
            current = asyncio.get_running_loop()
        except RuntimeError:
            current = None
        bound = core.main_loop._wakeup_loop if core is not None else None
        self.loop = bound or current
        if current is not None and core is not None and bound is None:
            core.main_loop.bind_async_loop()

    def call(self, operation):
        try:
            current = asyncio.get_running_loop()
        except RuntimeError:
            current = None
        loop = self.loop or (self.core.main_loop._wakeup_loop if self.core is not None else None)
        if current is not None and current is loop:
            self.thread = threading.get_ident()
            return operation()
        if (loop is None or (loop is self.loop and not loop.is_running())) and threading.get_ident() == self.thread:
            return operation()
        if loop is None or not loop.is_running():
            raise RuntimeError('the lifecycle callback owner is not running')
        module = load_host()
        if getattr(module, 'HOST_LIFECYCLE_VERSION', 0) != 1:
            raise ImportError('matching native lifecycle reply boundary required')
        receipt = module.LifecycleReply(True)
        if not receipt.ready():
            raise MemoryError('lifecycle reply capacity is unavailable')
        def execute():
            self.thread = threading.get_ident()
            try:
                value = operation()
            except BaseException as error:
                _checked(receipt.complete(True, error))
            else:
                _checked(receipt.complete(False, value))
        loop.call_soon_threadsafe(execute)
        return receipt.take()
