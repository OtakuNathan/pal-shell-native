# Native session lifecycle

Run `scripts/check_session_tla.sh /path/to/tla2tools.jar`. The model is independent
of Pal. It treats reactor time as a monotonic discrete clock; a zero deadline means
unlimited execution. It models two sessions, two watch generations, and one uniquely
identified extension per session. A repeated extension operation stutters: the
operation journal must return the original receipt, not apply the delta again.

Actions map to native owner transitions: Watch arms/replaces a one-shot timer,
Extend adds to the existing deadline, Unwatch disables unsolicited delivery without
stopping execution, Wake creates a generation-scoped event, Stop/Expire begin
termination, Finish records exit, and Deliver commits the observation. Stale timer
callbacks must not invoke Wake; callbacks carry the generation captured at arming.
The delivery adapter serializes Unwatch and Deliver and deduplicates committed IDs.
Transport retransmission is not a second Deliver action.

Safety checks cover duplicate observations, exact extension accounting, quiet
unwatched sessions, and obsolete pending waits. Time progresses fairly up to the
bounded horizon; expiration and reaping a terminating process are fair. Natural exit
of an unlimited process is deliberately not assumed. FiniteTerminates assumes that
requested process termination eventually succeeds. This model does not prove OS
signal delivery, L1 persistence, transport correctness, or the implementation itself;
those require the corresponding native and host regressions.

The checked TLC jar is version 2.19 (08 August 2024, revision 5a47802), SHA256
`936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`.

## Local Engine ingress publication lifetime

`ShellEngineIngress` is generated from `native/domain/engine_ingress.inc`.
The checked implementation reduces this exact deterministic relation and
publisher count together in one atomic compare-exchange. The guarded model
bounds outstanding publishers, requires a registered callback before admission,
separates an overlapping bind from ordinary close, and proves that Drain/Join
cannot precede publication receipts. The `RequireDrain=FALSE` mutant must violate
`NoEarlyDrain`. This is a publication lifetime model, not an operation
authorization, FF queue-progress, or physical OS handle proof. The actual FF
queue capacity, callback reentrancy, producer/close races, and drain receipts are
covered by the native runtime fixture; the physical handle ledger remains
`ShellPhysicalJoin`.

## Local reply writer

`ShellReplyWriter` is generated from `native/domain/reply_writer.inc`.
Its guarded extension bounds the number of pending bytes (not the active,
partially sent frame) and distinguishes logical stop, OS poll close receipt,
and owner join. The unsafe receipt mutant must violate `NoEarlyJoin`.
Readiness, partial nonblocking sends, FIFO/per-producer order, queue pressure,
and peer teardown are verified separately by the socketpair fixture. This
model is not a proof of the peer receiving or admitting an operation.

## Passive reply mailbox publication

`ShellReplyMailbox` is a low-level data-structure model, not a second
business lifecycle machine. It models byte reservation/rollback, atomic
tail exchange, potentially delayed predecessor link, notification owed
after linking, coalesced wake claim, and single-consumer FIFO take.
`ByteAccount` includes unlinked reservations, `FIFO` compares exchange
order with taken order plus suffix, and `NoLostWake` requires either an
owner drain, a pending notification, or an owed publisher wake when a
head is visible. The unsafe visibility mutant must violate NoLostWake.
The C++ memory-order obligation (producer release link, coalesced
acq_rel exchange, consumer acquire link) is explicit; the finite model
does not prove the language memory model, allocator behavior, or fairness.
The writer lifecycle remains the generated `ShellReplyWriter` machine.

## Owned local output release

`ShellOwnedOutputRelease` is the backend resource-retirement machine,
distinct from the host delivery/cleanup retry policy in `ShellOutputCleanup`.
A release attempt makes the output unavailable for new observations, but the
owner retains the exact identity until the acquired pathname/descriptor
cleanup is confirmed. A failed or partially successful attempt cannot
advance to Released. The guarded TLC model checks the confirmation
obligation and its unsafe mutant; actual pathname operations, capacity
eviction, and retry are tested using private files and a local fault fixture.
It does not prove OS cleanup at process shutdown or atomic identity against
external pathname replacement.
