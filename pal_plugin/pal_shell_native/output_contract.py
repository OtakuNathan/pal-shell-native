"""Shared output projection and pending delivery state; no owner dependency."""
from __future__ import annotations

from dataclasses import dataclass

from pal.execution.contracts import CapabilityResult
from pal.execution.tool_facade import CompleteResult, EffectOutcome, EffectReceipt
from pal.shared.result_rendering import render_structured_for_llm
from pal.shared import RuntimeStatus
from pal.shared.diagnostics import diagnostic_reason

from .adapter import TERMINAL
from .guidance import NONZERO_EXIT_GUIDANCE, RUNNING_SESSION_GUIDANCE

SHELL_SNAPSHOT_COVERAGE = "shell status and captured stdout/stderr"


def result_guidance(result):
    status = result.get("status")
    if status in {"running", "terminating"}:
        return RUNNING_SESSION_GUIDANCE
    if status == "failed" and "returncode" in result and result["returncode"] is None:
        return "The command did not start. Read error and correct the reported launch problem before retrying."
    if status == "failed":
        return ("Shell execution failed; read error and retained stdout/stderr for the cause. "
                "The command may have changed state before the failure; inspect it before repeating work.")
    if status == "timed_out":
        return ("The command exceeded its execution deadline. This is not a successful completion. "
                "Read retained stdout/stderr and inspect any changes before deciding whether to retry.")
    if status == "cancelled":
        return ("The command was cancelled. Cancellation does not undo earlier effects; "
                "inspect retained output and any changes before repeating work.")
    if status == "exited" and result.get("signal"):
        return ("The command terminated on the reported signal. Read retained stdout/stderr and "
                "inspect any changes before deciding whether to retry.")
    if status == "exited" and result.get("returncode") not in (None, 0):
        return NONZERO_EXIT_GUIDANCE
    return ""


def shell_payload(result):
    # Control receipts, epochs, cursors and journal IDs never enter model text.
    fields = ("session_id", "target", "target_name", "status", "returncode", "signal", "error",
              "stdout", "stderr", "tty", "watching", "has_deadline", "remaining_ms",
              "has_wake", "wake_remaining_ms", "truncated", "output_error", "observation_error")
    payload = {key: result[key] for key in fields if key in result}
    if result.get("status") not in TERMINAL and result.get("status") != "released":
        payload["returncode"] = None
    for key in ("error", "output_error", "observation_error"):
        if payload.get(key):
            payload[key] = diagnostic_reason(payload[key])
    return payload


def with_target_label(text, payload):
    if payload.get('target_name'):
        text += f"\nTarget: {payload['target_name']} ({payload.get('target', 0)})"
    return text


def clean_exit(facts):
    return (facts.get("status") == "exited" and facts.get("returncode") == 0
            and not any(facts.get(key) for key in ("signal", "error", "truncated", "output_error", "observation_error")))


def status_text(facts, *, notification=False):
    """Render public process facts. Notifications already identify the session and deadline."""
    parts = []
    sid = facts.get("session_id")
    if sid and not notification:
        parts.append(f"session_id={sid}")
    status = facts.get("status")
    if status and (not notification or status != "running"):
        parts.append(f"Status: {status}")
    if facts.get("returncode") is not None:
        parts.append(f"Exit code: {facts['returncode']}")
    if facts.get("signal"):
        parts.append(f"Signal: {facts['signal']}")
    if facts.get("tty") and not notification:
        parts.append("PTY")
    if status in ("running", "terminating") and not notification:
        for label, flag, key in (("Deadline", "has_deadline", "remaining_ms"),
                                 ("Wake", "has_wake", "wake_remaining_ms")):
            value = facts.get(key)
            if facts.get(flag) is False or (flag not in facts and key in facts and value is None):
                if label == "Deadline":
                    parts.append("No deadline")
            elif type(value) is int:
                parts.append(f"{label} in {value} ms")
    if facts.get("truncated"):
        parts.append("Output truncated by worker")
    target = facts.get("target_name") or facts.get("target")
    if target:
        parts.append(f"Target: {target}")
    for key, label in (("error", "Error"), ("output_error", "Output error"), ("observation_error", "Notification error")):
        if facts.get(key):
            parts.append(f"{label}: {facts[key]}")
    return ". ".join(parts)


def shell_receipt_text(payload):
    return with_target_label(render_structured_for_llm(payload), payload)


@dataclass(frozen=True)
class ShellOutput(CapabilityResult):
    stream_body: str = ""


class ShellCompleteResult(CompleteResult):
    shell_metadata: dict


def stream_body(result):
    return result.get("_snapshot_text") or "\n".join(
        f"{stream}:\n{result[stream]}" for stream in ("stdout", "stderr") if result.get(stream)
    )


def output_result(result):
    payload = shell_payload(result)
    text = shell_receipt_text(payload)
    if result.get("_snapshot_text"):
        text += "\n" + result["_snapshot_text"]
    # The native snapshot has returncode=None on terminal failure only when no
    # process was spawned (runtime.cpp: snapshot/has_returncode). A failure after
    # spawn still has a returncode and cannot erase already-applied effects.
    not_started = result.get("status") == "failed" and "returncode" in result and result["returncode"] is None
    return ShellOutput(status=RuntimeStatus.OK, structured=payload, text=text, llm_text=text, stream_body=stream_body(result),
                            effect_receipt=EffectReceipt(outcome=EffectOutcome.NOT_STARTED if not_started else EffectOutcome.APPLIED),
                            recovery_hint=result_guidance(result),
                            snapshot_refs=tuple(result.get("_output_snapshots", ())))


@dataclass
class PendingOutput:
    result: dict
    turn_id: str
    raw: CapabilityResult | None = None
    prepared: bool = False
    recovery_of: str = ""
    delivered: bool = False
    failure: str = ""
    covers_output: bool = True
    borrowed: bool = False  # This reader cannot acknowledge the original owner's output.
