"""Worker-specific policy on the resident's call-bound human consent port."""
from __future__ import annotations

from contextvars import ContextVar
from copy import deepcopy
import hashlib
import json

from pal.execution.native_approval import Decision, Prompt, Request
from pal_shell_contracts import RemoteFailure

from .approval import approval_card_text


current_request: ContextVar[tuple[str, Request] | None] = ContextVar("shell_execution_consent", default=None)


class ResidentApprovals:
    supports_preview = True

    def __init__(self, owner):
        self.owner = owner

    async def request(self, turn_id, target, args, approval):
        binding = current_request.get()
        if binding is None or not turn_id or binding[0] != turn_id:
            raise RemoteFailure("approval_unavailable", "This invocation has no human approval route")
        ticket = self.owner.shell.operations.get(approval["operation_id"])
        bound = deepcopy((args, approval))
        canonical = json.dumps(["privileged", args], sort_keys=True, separators=(",", ":"),
                               ensure_ascii=True, allow_nan=False).encode()
        if (ticket is None or ticket.origin_turn != turn_id or ticket.target != target
                or ticket.epoch != approval["runtime_epoch"] or approval["protocol"] not in {"pal-shell-approval.v1", "pal-shell-intent.v1"}
                or approval["target"] != target or args["target"] != target
                or hashlib.sha256(canonical).hexdigest() != approval["fingerprint"]):
            raise RemoteFailure("approval_invalid", "Prepared operation differs from the worker request")
        # Only the user sees the exact normalized operation. Signing material stays in the hub.
        expiry = None if approval["protocol"] == "pal-shell-intent.v1" else approval["expires_at"]
        prompt = Prompt(approval_card_text(target, args, approval), expiry)
        answer = await binding[1](prompt)
        if answer is not Decision.APPROVED:
            code = "approval_rejected" if answer is Decision.DENIED else "approval_" + answer.value
            raise RemoteFailure(code, f"Human authorization {answer.value}. The operation was not submitted.")
        if (bound != (args, approval) or self.owner.shell.operations.get(approval["operation_id"]) is not ticket
                or ticket.origin_turn != turn_id or ticket.epoch != approval["runtime_epoch"] or ticket.target != target):
            raise RemoteFailure("approval_invalid", "The prepared operation changed during approval")
