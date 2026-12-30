# Resident Shell via Portal

The candidate 0.9.3 archive includes the transport entry `sidecar.py`.
The host checks `sidecar.json` against live Describe and keeps the
host's direct tool surface fixed. The plugin owns worker selection,
sessions and operation evidence. Each reload creates a new attachment.
Inspect the actual package contents and checksum before selecting it.

The current 0.9.3 host requires a Pal build that grants
`post_events: origin.v1` and the `execution.v1` replacement group. Update
the host package and Pal together. The worker wire protocol is unchanged.
One attachment replaces all four direct routes. Failure keeps them unavailable
until recovery or an explicit detach. Only the enhanced device interprets the
target. For local file calls it returns a single-use request to execute the
original, validated invocation on the base file owner. This preserves overwrite
protection and exact edit comparisons across a switch. The reply cannot select
a different tool or supply arguments. Shell commands and worker targets never
use this grant. Session notifications travel in the reverse direction over
Portal. Only the receipt for the submitted event can settle its members.

Use `execution: true` and `management: true` with the `remote` provider in
a reviewed `pal.sidecar.v1` host plan. The private Shell root is
`<runtime-root>/sidecars/remote`. Configuration, local session numbering
and settled file receipts move there during Pal's offline copy. The
migration reseals the receipts under a different key. Retain the
predecessor and use Pal's reverse migration to a fresh path for rollback.

When Skill is present, the link
`{"consumer":"skill","provider":"remote","service":"pal.declared-skills.v1"}`
lets Skill read the current `pal.remote.setup` declaration. Detaching Shell
withdraws the manual. No direct tools are added, and the link carries no
worker credentials. Only the Portal entry publishes the manual. The old
in-process tool entry has no service port and remains usable for rollback.
Validate the lifecycle with Pal's
`tests/test_native_shell_switch.py` using an isolated installation.
The approval port remains specific to the originating actor and operation.

## Historical in-process candidate for 0.9.2

The legacy extension still uses `pal_shell_native.plugin`. The optional resident
entry is `pal_shell_native.native_tools`. It reuses the packaged local engine,
the authenticated hub, worker and the provider's compiled schemas. Pin the
artifact digest because the original 0.9.2 archive lacks this entry.

### Historical staging

Use an isolated host environment and a protected offline copy of the runtime.
Keep the original root, interpreter and service configuration for rollback.
Install the verified host package with its backend tree intact. Make that
specific package importable by the resident interpreter. Keep role interpreters
separate. Never add every community plugin directory to the import path.

In the private root's `config/native_tool_providers.json`, replace just
`pal.execution.native_tools` with `pal_shell_native.native_tools`. Both own
the file and shell aliases. Preserve all other modules. This cold selection
does not grant plugin management, channel control, or role permission.
The resident owns `search_tools`, `man_tool` and `call_tool`.

For an execution schema 2 journal containing `remote_files`, run
`pal_shell_native.resident_state.transfer_offline_copy(root)` on the copy.
The importer takes the offline lease, validates quiescence and writes
`data/remote/files.v1` using the runtime's purpose-separated authenticated
codec. It verifies the reconstituted journal with the sequence advance
accounted for. If any step fails keep the original root and reconcile through
the previous owner. Never remove pending work, a live read grant, or an
unresolved operation to force a successful transfer.

## Acceptance

Run `tests/pal_host/test_resident_facet.py` with the installed Pal facet, the
packaged plugin and matching worker wheel. The fixture uses a temporary key,
a private Unix socket and disposable files. Exercise a second native start with
the transferred journal, one skill reload and an actual shell invocation over
the resident socket. Confirm the operator's configured target list separately.

Keep the original host serving until human approval reaches the originating
actor and route, and completion notifications and retained outputs are
verified. The plain tool provider can read background sessions explicitly.
For protected operations the provider uses Execution's on_request consent
port. The Telegram physical provider (0.3.20) presents the exact worker
operation. Check the operation ticket and fingerprint before presentation
and the same ticket and payload after approval. Only the existing hub can
sign the challenge. Missing or expired consent cannot authorize execution.
This entry still cannot publish task events, declared skills or
resident snapshot references. The legacy approval owner refuses execution
without a trusted originating route. Never synthesize that route, approve by
default or change the worker's authorization policy during migration.
