"""Native-owned tool guidance; importing contracts does not load native binaries."""
from pal.execution.io_tool_models import PRIVILEGED_COMMAND_DESCRIPTION
from pal.execution.shell_exec import SHELL_EXEC_GUIDANCE
from pal.execution.tool_facade import ToolGuidance


SHELL_RESULT_GUIDANCE = (
    "kind=complete means a shell result was returned, not that the command succeeded. "
    "effect=applied means execution or control took effect; it does not confirm task success. "
    "Check status, returncode, signal and error before deciding what happened."
)
NONZERO_EXIT_GUIDANCE = (
    "Read stdout and stderr before changing or repeating the command: a non-zero exit is the command's "
    "reported result, not necessarily a mistake. rg/grep exit 1 means no matches, diff exit 1 means "
    "differences, and test runners can report failing tests. Earlier command steps may already have "
    "changed state; do not repeat them automatically."
)
WAITING = "No new output. Still waiting for the process to finish."
STOP_HINT = "To stop early, use terminate_shell_session via call_tool with the session_id."
RUNNING_SESSION_GUIDANCE = (
    "This shell is still running in the background. You may continue calling tools. "
    "Avoid changing its input files or writing to the same output locations with other operations: "
    "results may become inconsistent. If relevant inputs change, the result may need to be verified again."
)


# The direct surface stays identical when the enhanced provider detaches.
# Session actions depend on the actual receipt, never on the first successful command.
RUN_GUIDANCE = SHELL_EXEC_GUIDANCE.model_copy(update={
    "search_domain_aliases": ("terminal",),
    "search_domain_description": "Shell command execution and retained session output.",
    "search_terms": ("execute", "run", "command", "terminal", "local", "remote", "build", "test", "delete", "remove", "unlink", "file", "directory", "folder"),
    "search_objects": ("command", "commands"),
})

SESSION_GUIDANCE = ToolGuidance(
    search_domain="shell", search_domain_aliases=("terminal",),
    search_domain_description="Shell command execution and retained session output.",
    search_terms=("pty", "terminal", "input", "output", "progress", "cancel", "notification", "deadline"),
    search_objects=("session", "sessions", "output"),
    search_enum_fields=("action",),
    purpose="Inspect or control an existing shell session without rerunning its command.",
    use_when=(
        "Use the returned session_id. read returns a full snapshot; wait_ms waits for exit (default zero,"
        " maximum five minutes). Read for progress or interactive prompts, not in a short polling loop."
        " watch(wait_ms, extend_by_ms=0) immediately arms one background decision event, optionally extending the "
        " existing deadline atomically. extend(extend_by_ms) adds to the existing finite deadline only. "
        " unwatch disables future unsolicited notifications without stopping the process; watch restores attention. "
        " A read never extends a deadline or rearms notifications. No deadline means no extension is needed. "
        " write queues exact PTY text (include a newline to submit); acceptance does not prove processing."
        " resize changes a live PTY. terminate requests cancellation; read terminal status to confirm exit."
        " release discards completed output."
        " Controls by action: read accepts optional wait_ms; write requires text; resize requires rows and columns;"
        " watch requires positive wait_ms and accepts optional extend_by_ms; extend requires positive extend_by_ms;"
        " terminate/release/unwatch accept no controls. Omit controls not listed for the action."
        " Supply exactly one of session_id or output_ref. output_ref supports only read/release with no controls, including wait_ms."
        " Deadline extension requires an unexpired, extendable finite deadline. "
    ) + SHELL_RESULT_GUIDANCE,
    do_not_use_when=(
        "Do not invent IDs or use zero. Do not write or resize a non-PTY session, or release a running one."
        " Large output is preserved in an immutable local snapshot; search its file or use read_file."
    ),
)

REMOTE_RUN_GUIDANCE = RUN_GUIDANCE
RESIDENT_SESSION_GUIDANCE = SESSION_GUIDANCE
