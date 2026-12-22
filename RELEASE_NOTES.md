## Unreleased — Shell watch reminders

- The resident sidecar coalesces same-route watch reminders for up to one
  second. Terminal results bypass the window. Set `[observation] window_ms`
  in the private `config/remote.toml` to tune the wait.
- An idle session suggests a longer next watch, capped at 60 seconds. Explicit
  waits, process deadlines and completion subscriptions keep their semantics.
- Update the plugin package including the matching sidecar declaration. The
  worker protocol and the model's direct tool descriptions are unchanged.

## 0.9.3 — Resident plugin for Pal Tool Facet v2

- The host plugin awaits invocation, delivery and shutdown on the facet loop.
  The packaged provider registers `run_shell`, the session actions and the
  remote file tools through the Pal resident tool facet.
- Local privilege uses the built-in target 0 worker. The plugin provisions
  the unprivileged `config/local-worker.toml` identity and runs that worker;
  no `remote.toml` entry or `local_privilege_target` setting is required.
  Installing the root-owned helper stays an explicit one-time administrator
  step using target 0. Ordinary target 0 execution remains the direct native
  engine and the target 0 worker keeps its own session and receipt identity.
- Interaction approvals and resident execution consent share one text: the
  exact command or script in a shell code block, optional working directory
  and standard input, and single-use wording. Telegram renders that text
  through its shared segment delivery and falls back to an attached document
  when it cannot be one message.
- The bundled file engine is re-exported from the current Pal revision, and
  the package acceptance check validates the current host contract: module
  capability publication, the resident control port, the resident tool facet
  and single-use consent interface, diagnostics, file delivery and Bunshin
  shell evidence.
- Acceptance tests target the current Pal contracts: an isolated
  `MainContext` host context, the declared resident control contract and a
  fake resident for background observation admission. Tests that drove the
  retired Python turn loop were removed together with that host. Facet tests
  run when the Pal resident execution images are available.
- Requires a Pal host with Tool Facet API 2 and the current module, control
  and file-delivery contracts. The packaged local engine and worker remain
  at 0.9.2 with unchanged protocols and user-facing tools.

## 0.9.2 — Stable model-facing shell contract

- The privileged-command field and guidance describe only user-visible
  behavior: single approved execution, non-PTY, target authorization,
  explicit result. Backend topology and helper implementation remain
  internal, with failures reported by the execution receipt.
- No change to the 0.9.1 worker, authorization, routing or shell semantics.
  This is an intentional provider tool description change; activate at
  a safe Compact/continuity boundary rather than reusing incompatible
  opaque reasoning from the previous frozen surface.

## 0.9.1 — Native resident compatibility and shared privilege path

- The package acceptance hook checks current resident control/observation
  contracts, including NativeCoreHost. The isolated host integration test
  installs the actual package, mounts it into the Native resident, and tests
  ordinary local execution, background session reads, and unconfigured
  local privilege refusal without using OS sudo or a live model.
- A local privileged request now uses the existing worker's protected
  authorization/management path, selected only through an explicitly
  configured same-machine Unix-socket target. Missing or mismatched identity
  refuses before approval. The direct local engine no longer accepts a
  privileged request, even at its private wire boundary.
- The actual worker owns session, output and unknown-submission receipts.
  Cancellation before signed submission releases the input lease; cancellation
  after submission preserves it until reconciliation. There is no silent
  fallback to another backend or direct sudo.
- Ordinary local execution stays C++ and remote protocol 3 / native API 2
  remain unchanged. No automatic enrollment, root helper installation or
  OS privilege-policy modification is part of the package update.
- Validated locally against Pal Native ABI 79 / IR 21, main at f9482c97.
  The public CI pin can be advanced only after the matching host revision
  is published; the current local validation does not push either repository.

## 0.9.0

- The remote plugin package bundles a C++ local worker and the Python Hub's
  native RPC dependencies. An idle reload replaces both processes in the running
  Pal host. Bunshin uses a separate worker inside its sandbox.
- Local execution uses Portal Typed RPC over a private inherited socket.
  Existing remote protocol-v3 workers remain compatible.

# 0.8.0 — remote readiness and actionable results (unreleased)

- New live local/remote sessions include one exact `call_tool` invocation for
  `read_shell_session`, with the returned session ID. Completed results and
  ordinary reads do not repeat that guidance; output recovery still takes priority.
- `list_remote` summaries include management/privilege capabilities, observation
  time and provenance. Successful probes persist capability-only observations
  across Hub recreation, bound to the configured endpoint and identity. Cached
  capabilities never establish current readiness or authorize privileged work.
- `list_remote(refresh=true)` and `start_remote_target` accept `wait_ready_ms`
  (0–300000). Only metadata probes retry with bounded backoff; startup runs once.
  Authentication/configuration failures stop waiting; cancellation drains the probe.
- Linux shutdown uses a systemd-owned two-second timer and reports acceptance
  only after the scheduler returns. The signed helper journal retains the timer
  identity and suppresses replay. Acceptance is not proof of power-off; lost
  receipts remain unknown and must not be blindly retried.
- Upgrade the host wheel/plugin to 0.8.0. For scheduled shutdown, also upgrade the
  remote worker and regenerate/install its protected helper using `--setup-sudo`.
  A new worker rejects shutdown through an old helper before asking for approval.
  Ordinary shell/file RPCs remain protocol 3 / file protocol 1; native API 2 is
  unchanged. macOS configured shutdown commands retain their existing behavior.

No running Pal host or remote worker is restarted by this source change.

# 0.7.0 — current Pal host interfaces

- Register asynchronous control actions with `ControlActionSpec`; deliver decision replies through `CORE_CONTROL`.
- Use tool-declared lifecycle access for native admission and retain the module owner for background completion turns.
- Migrate removed host facade imports and update Android Companion separately to 0.4.0.
- Rebuild against Flux Foundry a93d246 and Portal d0510e4. Local build provenance records any working-tree dependency changes.
- Native API 2, RPC protocol 3 and file protocol 1 remain unchanged. Existing compatible remote workers do not require redeployment for this host upgrade.

The host upgrade includes current approval presentation and tests against the
current Pal interfaces. Release wheels and worker bundles are rebuilt from the
checksum-pinned dependency commits; local working-tree build artifacts are not
published. Existing compatible remote workers can remain deployed.

0.6.1 fixes file submissions refused before execution.

- A `file_execute` refusal with `effect=not_started` now clears the host's
  unresolved and pending records and reports the original rejection code.
  Worker draining and a full operation journal no longer leave phantom work
  blocking later file calls or plugin lifecycle changes.
- Lost submission replies still retain their original operation ID. A query
  refusal, even with `effect=not_started`, describes only the query and cannot
  settle an earlier write. Reconciliation never replays the write.
- Four regression tests cover draining, journal capacity, a lost submission reply
  after execution, and a refused query after submission.
- Native API 2, remote protocol 3 and file protocol 1 are unchanged; 0.6.0 workers
  remain compatible. This fix is in the host plugin. Install
  plugin-remote-0.6.1.palpkg through Pal's package lifecycle at an idle boundary
  and verify activation. Existing native binaries and worker processes do not
  need replacement for this fix alone.
- CI retains the matching Pal file-engine baseline
  `c26c25fb45cd122a2ac92cd602dceb6a48ad3674`.

0.6.0 adds the remote file protocol and one exact target resolver.

- `read_file`, `edit_file` and `write_file` now work on remote targets through an
  explicit worker file protocol (version 1). The worker keeps file authority:
  read-before-edit digests, stale-content rejection and bounded chunked transfers
  return the same receipts as local calls. A worker that does not advertise the
  protocol rejects these calls with `file_protocol_unsupported` instead of
  guessing at a fallback.
- Every entry point resolves a target with one exact registry lookup: an integer
  ID, or an exact configured name or shortcut. Numeric strings are aliases, never
  IDs; unknown, ambiguous or non-positive values fail closed with `invalid_target`
  or `ambiguous_target`. Zero remains the local host.
- Plugin 0.6.0 verifies the host at load for the worker input and file modules,
  file delivery protocol v1 and history retirement, and refuses to load against
  an older host runtime instead of starting partially.
- Activation: install the 0.6.0 native wheel on the Pal host, install
  plugin-remote-0.6.0.palpkg, then replace each worker bundle and its running
  process. Host and plugin move together; a worker on an older bundle keeps its
  execution tools and gains the file trio only after its bundle and process are
  replaced.
- Native API 2 and remote protocol 3 are unchanged.
- CI checks the exported file engine against Pal
  `c26c25fb45cd122a2ac92cd602dceb6a48ad3674`; a later unrelated Pal commit does not
  change the exported engine.

Unreleased: temporary side-question execution ownership.

- Calls marked `transient_execution` retain temporary shell-session ownership.
  Automatic observations and completion turns do not deliver their output to
  the resident conversation. The host drains acknowledgements, terminates and
  releases remaining temporary sessions at the end of the one-shot turn, while
  preserving main-owned sessions. Tool schemas and permissions are unchanged.
- Cleanup survives cancellation of the side turn. Unconfirmed remote operations
  retain their original tickets; reconnect queries those tickets and retires late
  sessions and output without resubmitting commands or restoring a conversation.
- Temporary readers borrow main-owned session/output data without acknowledging
  or releasing it. Read failures and cleanup leave the original delivery pending.
- Backend tests exercise the temporary-invocation metadata and native retirement
  boundary against the workflow's pinned Core. Pal owns the `/btw` fork/lifecycle
  integration tests, so these plugin tests do not require an unreleased Core API.
- Deploy these host-plugin changes together with Core's temporary-turn lifecycle.
  They do not require a native C++ rebuild; the worker environment fix below does
  require rebuilding the standalone worker bundle.

Unreleased: frozen Linux worker subprocess environment.

- Bundled workers restore `LD_LIBRARY_PATH_ORIG` before launching external
  programs, or remove the bundle's `LD_LIBRARY_PATH` when no original existed.
  User-provided paths survive; an explicitly saved empty original is restored
  exactly. PyInstaller may normalize an initially empty path to an unset value;
  both retain system-default lookup. Unfrozen workers are unchanged. This prevents
  bundled OpenSSL from overriding system tool libraries.
- Shell guidance explains that `pkill -f` can match the outer shell command line.
- Activation requires rebuilding and restarting the remote worker. Updating host
  plugin guidance alone does not replace an already running worker.

Unreleased: concurrent shell sessions without session-wide write exclusion.

- Pal continues to dispatch each turn's tool calls sequentially. A retained shell
  session no longer prevents another shell command or other write tools from
  running, locally or on the same remote target.
- Running results remind the agent to avoid conflicting input-file changes and
  output writes, and to verify results again if relevant inputs changed.
- Classified verification uses the same admission policy and still waits for its
  execution result before recording evidence. Nested execution no longer rejects
  itself through a host write lock.
- CI and the documented Pal baseline now use
  `9d8cbe906906522e1f4a0d2a50a709385a4209f3`, which supports the plugin's
  enum-field tool discovery. Host CI uses pytest to include both unittest and
  pytest integration cases.
- Session ownership, output delivery, cancellation, capacity limits and lifecycle
  checks remain. UNKNOWN remote operations stay retained and are not replayed;
  independent commands can proceed. Controls on one session remain serialized.
- Running sessions reserve retained-result capacity before spawning; concurrent
  completions cannot evict unacknowledged output or exceed the configured bound.
- Native API 2 lease methods retain releasable tokens for compatibility, without
  granting exclusive write access. Remote protocol 3 is unchanged.
- Activation requires the updated native binary and host plugin. Remote workers
  need the updated native binary to allow concurrent sessions on their target.
  Fixing the host verification self-lock alone does not require a worker update;
  older workers remain compatible and keep their single-session restriction.
  Source edits and successful tests do not activate an existing Pal or worker.

0.4.2 names the owner in write admission rejections.

- The native Runtime appends the active writer id to `write_busy` errors, so a
  rejected write identifies the session or lease holding the context.
- The host plugin reports its live session and pending-request ids when another
  host write is active, pointing the caller at the blocking work directly.
- No behavior, API or protocol changes: Native API 2 and remote protocol 3 are
  unchanged. 0.4.1 peers interoperate; workers gain the detailed messages
  after upgrading.
- Activation: install the 0.4.2 native wheel and plugin-remote-0.4.2.palpkg on
  the Pal host and update worker bundles to 0.4.2 as convenient.

The verified Pal integration baseline remains
3a75d38ffed0c992f110520647dc857bc3985666.
Windows remains experimental and has no power or privilege management.

0.4.1 isolates Native shell execution admission by target.

- Local execution and each remote slot have independent execution barriers. A busy
  or UNKNOWN remote operation blocks only its own target. Busy submissions fail
  immediately; transport admission retains its existing bounded queue.
- An idle worker can restart and reconnect through its own slot without reloading
  the Hub or local Runtime. Old sessions remain bound to their original Runtime;
  UNKNOWN effects are never forgotten or replayed.
- Retained execution claims survive Hub replacement. Output downloads and event
  polling no longer serialize unrelated remote targets.
- Each configured unique shortcut generates run_shell_<shortcut> with a fixed
  target, preserving ordinary approval, output delivery and caller permissions.
- Native run_shell offers consent-based enrollment of newly reachable SSH hosts
  through pal.remote.setup.
- cwd expands ~ on the execution endpoint: Pal's home for local commands and the
  worker's home for remote commands, including privileged command preparation.

This reissued 0.4.1 also includes the POSIX TMPDIR compatibility fix used by the
user's phone worker: output files use a nonempty TMPDIR, falling back to /tmp only
when unset or empty. An unusable configured directory fails before spawning the
command; file privacy and cleanup are unchanged. This helps environments with a
nonstandard temporary directory, such as Termux. Android binaries are not part of
the release matrix; update phone builds from source using the existing setup.

This intentionally replaces the first 0.4.1 artifacts. Identify the reissue by its
Git tag commit and SHA256SUMS, not the version string alone.

Activation: install the 0.4.1 native wheel and plugin-remote-0.4.1.palpkg on the
Pal host, and update remote worker bundles to 0.4.1 for remote cwd expansion.
Coordinate active sessions and retained output before replacing loaded code or
restarting a worker. Publishing/installing files is not runtime activation.

Native API 2 and remote protocol 3 are unchanged; 0.4.0 workers remain compatible
but do not gain remote cwd expansion until updated. No Pal core, FF, Portal,
native session state machine or privilege policy changes are required.
The verified Pal integration baseline remains
3a75d38ffed0c992f110520647dc857bc3985666.
Windows remains experimental and has no power or privilege management.
