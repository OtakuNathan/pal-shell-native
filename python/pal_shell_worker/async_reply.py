"""Remote ABI selection for the shared native result presentation bridge."""
import _pal_shell_rpc as wire
from pal_shell_bridge import Reply as RetainedReply


class Reply(RetainedReply):
    def __init__(self):
        super().__init__(wire)


def new_reply():
    return Reply()
