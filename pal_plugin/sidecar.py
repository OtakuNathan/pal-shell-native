"""One Shell plugin process with its own private state and worker generation."""
from dataclasses import replace
from functools import partial
import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from pal.plugins.tool_sidecar import ToolProcess
from pal.skill.native_publication import publish_declarations
from pal_shell_native.capabilities import RemoteTargetProvider
from pal_shell_native.native_tools import describe_tools, register_native_tools


class ShellProcess(ToolProcess):
    def delegate_original(self, alias, arguments):
        # Keep local read authority and write CAS in the same base owner across
        # attach/detach. A worker target must never be treated as local.
        target = arguments.get("target", 0)
        return alias in {"read_file", "edit_file", "write_file"} and type(target) is int and target == 0


def plugin(root, registration):
    def bind(register, state, policy):
        # Only the Portal service publishes skills. The legacy tool facet
        # cannot claim a service port. Describe and Attach share this binding.
        manual = publish_declarations(RemoteTargetProvider().declared_skills())
        return replace(registration(register, state, policy), publication=manual)

    app = ShellProcess("remote", root, bind, destinations=("run_shell",))
    app.capabilities["replaces"] = {"group": "execution.v1", "surface": "pal_shell_native/native_direct.json"}
    return app


def main():
    if sys.argv[1:] == ["--describe"]:
        with TemporaryDirectory() as scratch:
            plugin(Path(scratch), describe_tools).run()
        return
    # The host dispatches local File operations on its persistent authority.
    plugin(Path(os.environ["PAL_PLUGIN_STATE"]), partial(register_native_tools, local_files={})).run()


if __name__ == "__main__":
    main()
