"""Local presentation bridge, available without the remote Worker package."""
from pal_shell_bridge import Reply as RetainedReply
from .native_local import load_local


class Reply(RetainedReply):
    def __init__(self, binding=None):
        super().__init__(binding if binding is not None else load_local())
