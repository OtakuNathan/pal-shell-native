# pal-shell-native

Optional shell plugin for [Pal](https://github.com/OtakuNathan/Pal). Its `.palpkg`
owns the `run_shell` schema and guidance, session controls, remote routing,
observations, approvals and Bunshin integration. Its bundled C++ sidecar runs
local POSIX commands over a private Portal Typed RPC connection. The engine uses
Flux Foundry and statically linked libuv.

[Native Shell second-stage architecture and migration plan](docs/native-shell-migration-plan.md) — audited 0.9.1 baseline and staged native ownership/contract work.

Install the plugin package through Pal and attach it. The device replaces the
`execution.v1` group (`run_shell`, `read_file`, `edit_file`, `write_file`) as
one unit. It delegates local file operations to Pal's existing file owner.
The plugin selects the worker for other targets. A fault holds the binding
unavailable until recovery or confirmed detach. Only a completed detach
restores the basic tools. Installing a wheel alone leaves routing unchanged.

After a sidecar crash, recovery closes settled remote file scopes and preserves
the operation ledger. Exact edits verify current text at commit. Read the full file again before overwriting it. Pending or unresolved
file operations still require reconciliation. Recovery never resubmits a command.

## Approval lifetime

With a native presenter and a Worker advertising `privilege_preview_version=1`,
the first RPC validates and normalizes the operation without allocating a
Worker ticket or issuing a grant. Waiting for human input has no timer.
After approval, the Worker repeats validation and compares the reviewed intent,
including target, worker epoch and normalized operation fingerprint. A change
requires a fresh approval. The single-use grant has a 60-second lifetime from
preparation. The original turn and provider must remain active throughout.
Older Workers use their existing finite preparation deadline. Upgrade the
Worker as well as the plugin to enable preview.

## Literal standard input

`run_shell` shares `cmd`, `cwd`, `target`, `stdin`, and `timeout_ms` with Pal's
built-in shell. `target` defaults to `0` (local); the built-in backend rejects
other targets before execution. Native also retains its session and privilege
options, including `tty`, `wait_ms`, and `sudo`.

Ordinary commands with omitted or empty `cwd` start in the execution account's
home. On POSIX, explicit `cwd` values of `~` and `~/…` use that account's home
even when the service has a private `HOME`. This applies before privilege
approval too. It does not rewrite the command text or the child environment.
Relative paths remain relative to the worker's working directory.

```json
{"cmd": "python3 -", "target": 0, "stdin": "print('hello')\n"}
```

`stdin` is optional UTF-8 text followed by EOF. Omit it or use `null` for no
supplied input; `""` supplies empty input. Bytes, including whitespace and NUL,
are preserved without adding a newline. Supplying input requires `tty=false`.
Input is a finite temporary file inherited by the command, not a live input
session; shell redirections still follow the selected shell's ordinary rules.
Use `write_shell_session` for interactive PTY input.

Version 0.5.0 adds native `STDIN_VERSION=1` and worker metadata `stdin_version=1`
while preserving native API 2 and remote protocol 3. Calls without input continue
to work with older compatible workers. Calls with input check capability before
submission and fail without execution if the worker or protected helper lacks
support. Remote operation identities and privilege approvals bind the exact
input. Local Typed RPC allows up to 512 KiB of UTF-8 stdin. Remote RPC-frame
and approval-envelope size limits still apply. Oversize input is rejected. Approval cards include the supplied input.
The worker drops stdin from its operation journal after the initial execution
result or failure. A running child keeps its input file; replay checks keep the
original fingerprint without retaining the input body.

For remote privileged input, the remote worker and its management helpers must
advertise support. An already compatible protocol-v3 worker can keep running
when the Pal plugin is upgraded. Settle active sessions and retained outputs before
activation.

## Targeted file tools

Version 0.6.0 adds remote `read_file`, `edit_file` and `write_file` through the
same target resolver as `run_shell`. `target` accepts an integer ID or an exact
configured name/shortcut; unknown or ambiguous names are rejected. Results echo
the configured name and ID, such as `surface (5)`.

The worker owns file versions and read grants. Pal acknowledges only the source
spans committed to its context after output budgeting. Context removal revokes
the corresponding grants; a disconnected worker must synchronize before another
mutation. Current request visibility also gates edits. A lost write response is
queried by operation ID and is never automatically replayed. File calls require
worker metadata `file_protocol_version=1`; shell compatibility stays on protocol 3.

Version 0.6.1 clears pending file work when submission is explicitly refused before
execution. Lost submission replies and failed queries retain the original operation
for reconciliation; they never authorize replaying a write.

The private worker file engine is exported from the matching Pal source.
CI reads the exact Pal commit from `python/pal_shell_worker/_file_core/SOURCE.json`
and checks the exported files against that checkout. To change the pairing,
export from a clean, published Pal commit and run the check before committing
the generated files. Set `PAL` to the corresponding checkout.

```sh
python "$PAL/scripts/export_file_core.py" python/pal_shell_worker/_file_core
python "$PAL/scripts/export_file_core.py" python/pal_shell_worker/_file_core --check
```

## Compatibility

- The worker wheel exports `_pal_shell_runtime`, `API_VERSION = 2`.
- Pal must support file delivery protocol v1, request visibility and history
  retirement. The exported engine's `SOURCE.json` records the exact source hashes.
  Compatible versions must preserve the existing host contracts, including
  `pal.shared.diagnostics`, `pal.bunshin.verification_builder`, and
  `ToolGuidance.search_enum_fields`, explicit background-turn owners and asynchronous `ControlActionSpec` handlers. This release targets Pal 34a3163 or newer.
- Release wheels target regular CPython 3.11–3.13 on Linux glibc 2.28+ (x86_64,
  aarch64) and macOS arm64. Linux aarch64 includes 64-bit Raspberry Pi OS with a
  matching Python/glibc. Use pip to check tags; never rename an incompatible wheel.
- No Windows, musl, free-threaded Python or subinterpreter support. Source builds
  also support macOS x86_64; binary availability is shown in each release.
- A wheel matches one CPython ABI and platform. libuv is bundled statically;
  the platform C/C++ runtime is still required.

## Install a release

Download the plugin package and `SHA256SUMS` from the release, then verify the
package checksum. Download the separate worker bundle when setting up a remote
machine. The worker wheel is also available for development and worker hosts
that run directly from a Python environment. [Release assets](https://github.com/OtakuNathan/pal-shell-native/releases)

Install `plugin-remote-0.9.3.palpkg` using Pal's package installation flow. For
offline preparation:

```sh
pal package install /absolute/path/to/plugin-remote-0.9.3.palpkg --runtime-root <runtime-root>
```

For a host using `pal.sidecar.v1`, verify that this build includes
`sidecar.py`, `sidecar.json` and the per-platform backend. Existing archives
with the same version can predate this interface. Match the archive digest
and check [the Portal host contract](docs/resident-facet.md). Shell state
and the `config/` paths below live under `<runtime-root>/sidecars/remote/`.
Keep `--runtime-root` pointed at the Pal runtime itself.

The package retains the `remote` plugin ID for upgrades from 0.4.0. Its entrypoint
is now `pal_shell_native.plugin`; `execution:extensions` is the required Pal port.
`PAL_SHELL_BACKEND` no longer selects an implementation. Preserve other launch
settings and import paths. Reload `remote` at an idle lifecycle boundary to replace its local engine and Hub.
A Pal core upgrade still requires restarting Pal. `manage_plugin(operation="attach")` loads an enabled detached plugin and preserves an already
attached instance.
Never overwrite a mapped binary or drop unresolved work to force a reload.

Check the installed plugin's `run_shell`
schema contains `wait_ms`, `tty` and `target`, discover `read_shell_session` and the needed simple session actions, and run a
harmless command. Test a background wait and observation before real work. The
acceptance suite also covers failed activation, busy detach, restored built-in
schema, remote routing and Bunshin sandbox dependencies without paid LLM calls.

To roll back the plugin, settle live sessions and retained output, then detach or
disable `remote` through Pal's lifecycle. The built-in shell becomes available.
Reverting to an older package may require its matching host wheel. Pal core
changes require activation through the host supervisor. Keep previous artifacts
and runtime data. Never automatically retry an uncertain command on another backend.

## Build from source

Requirements: regular CPython 3.11+, its development headers, a C++17 compiler,
network access to download the checksum-pinned dependencies. pip's build
isolation supplies scikit-build-core, CMake (>=3.24) and Ninja when needed. Portal
includes the GIL lifetime fix upstream, so the build needs no local dependency
patch, sibling FF/Portal checkout or system libuv installation.

Runtime and RPC scheduling use FF's bounded libuv executor directly. Runtime
admission allows up to 256 queued external requests and reserves executor
capacity for process completion and shutdown. Excess requests raise before
execution; admitted work still drains during close.

```bash
python3 -m venv .venv
. .venv/bin/activate
python -m pip install --upgrade pip build
CMAKE_BUILD_PARALLEL_LEVEL=2 python -m build
python -m pip install dist/*.whl
python tests/test_backend.py
```

Run this with the same CPython minor version as Pal. A locally built Linux wheel
has a local `linux_*` tag; release CI builds and repairs `manylinux_2_28` wheels
with cibuildwheel. The source archive includes the build files and patch; building
it still requires fetching the pinned third-party archives.

For the 1,000-capture embedded-Python GIL lifetime regression, also install the
Python embedding development library and run:

```bash
cmake -S . -B build/check -DBUILD_TESTING=ON -DPython3_EXECUTABLE="$VIRTUAL_ENV/bin/python"
cmake --build build/check --parallel 2
ctest --test-dir build/check --output-on-failure
```

This repository owns the resident, Bunshin, output snapshots and cancellation integration
suite in `tests/pal_host`. CI installs the pinned Pal baseline and this backend.
For local source checkouts, install Pal's test dependencies and this wheel, then:

```sh
PYTHONPATH=pal_plugin:tests/pal_host_support python -m pytest -q tests/pal_host
```

Resident facet tests need Pal's built native execution images. An installed Pal
wheel locates them itself; a source checkout points the tests at its build
directory with `PAL_NATIVE_BUILD=/path/to/Pal/build/native-release`. Without
them those two tests skip and the rest of the suite still runs.

## Linux Bash worker

Compatible builds use one initialized login Bash per active working directory.
Each command runs in a fresh copy-on-write child with its own process group,
session and optional PTY. Switching directories retires the previous template
after its jobs finish. The resident local worker and the RPC worker share
this path, including the RPC output quota. The worker holds a pidfd to
escalate cancellation independently. The template owns waitpid. Missing exit
evidence yields an unconfirmed failure and the worker never replays a command.

CMake defaults to `PAL_BASH_FORK=AUTO`. Use `ON` to require the embedded
backend or `OFF` to exclude it. The current build targets native Linux x86-64
with Bash 5.2 builtin headers, Lease and Jacquard. Runtime selection requires
procfs, matching Bash GNU build ID and Linux pidfd group signalling (6.9+).
A missing build dependency or incompatible runtime selects ordinary launches
in automatic mode. Rebuild after a Bash upgrade to restore template reuse.
See [build instructions and benchmarks](benchmarks/bash_fork/README.md).

Set `PAL_SHELL_BASH_POOL=0` before starting the worker to force cold starts.
Use `demand` to require template support. Numeric modes 1–4 are local-only
prewarming experiments. Role workers, approved helper launches, explicit
stdin, other shells, relative working directories and commands of 4096 bytes
or more retain the ordinary launcher.

Use trusted, single-threaded login startup hooks. They run once without a
terminal and their output stays with the template. Jobs inherit that snapshot,
including file descriptions opened by the profile. External resources remain
shared. Profiles that depend on per-command startup, a TTY, tracing or the
exact value of `BASH_EXECUTION_STRING` should use cold starts. Job text is
read from a private socket and evaluated once with Bash's builtin eval.

## Optional macOS Bash worker

The [Darwin build and validation guide](benchmarks/bash_fork/README.md#darwin-worker)
covers the private Bash 5.2 pair and explicit worker configuration. Local
Portal and RPC requests selecting that executable share the same job service.
Darwin adds a dedicated wait parent per job so cancellation works with the
template paused. The system Bash, default build and installed services stay
unchanged. The tested target is Intel macOS 14.6.1.

## Ownership and limits

The extension owns native executors, process groups, PTYs, output files and
session IDs. The plugin connects asyncio delivery, approvals and model wakeups
to Pal's generic event, L1, result pager and tool registry contracts. A response wait
expiring exposes a session; a hard timeout cancels the process. Small output is
returned inline and large output is retained in files for Pal's existing pager.

Pal dispatches a turn's tool calls sequentially. After a command returns a running
session, later tools and other shell commands can execute while it continues,
including on the same remote target. Running results remind the agent to avoid
changing that command's input files or writing the same output locations; changed
inputs may require verification again. Sessions retain their own output, input,
cancellation and completion state without holding exclusive write access.
Each running command reserves a retained-result slot before spawning. The
configured capacity bounds running commands plus retained results; only delivered
terminal results may be evicted to admit a new command.

This is a process execution backend, not a sandbox or durable process supervisor.
Close runtimes before Python finalization. Live sessions cannot resume after a
crash/restart. Descendants deliberately escaping process groups are outside its
ownership; an escaped descendant holding an output FD can delay cleanup. The
spawn exec-error handshake is not covered by a cancellable startup deadline.

See [THIRD_PARTY.md](THIRD_PARTY.md) for dependency provenance and licenses.

## Independent remote worker (0.3)

This distribution also provides `pal-shell-worker` and `_pal_shell_rpc`.
The worker owns the existing Runtime independently of client connections; no tmux
or second Pal core is required. Its private Unix endpoint uses enrolled client
signatures, normally reached over strict public-key SSH forwarding. Portal
provides the shell RPC projection and FF/libuv provides the async exchange.

Run `pal-shell-worker --help`. `--generate-client-key PATH` creates a mode-0600
identity without printing the private key. `--config FILE --write-service DIR
--executable PATH` writes a systemd user unit or LaunchAgent without activation.
`packaging/build_worker.py` builds a platform-specific standalone directory bundle
with PyInstaller; CI archives it preserving executable permissions. Linux x86_64,
Linux ARM64, Mac ARM64 and Mac Intel have separate build jobs.

The worker config includes worker/client identity, client public key, socket path,
Bash path, byte quotas and optional protected privilege helpers. Use a private
socket directory. A worker restart changes its epoch and cannot recover prior
sessions. Never remove a live worker socket or automatically replay an unknown
execution. Real sudo/key-store, logout and physical power behavior require target
acceptance. The service is a user process; the optional root-owned monitor is
invoked only through actual sudo and must never be installed setuid.

See the matching Pal tree's `docs/remote-shell.md` for complete configuration,
permission, output delivery and lifecycle contracts. The new remote tests run as
`python tests/test_remote.py` against the installed package. Existing `Runtime.run`
callers retain their behavior; `run_limited` is an additional bounded-output entry.
## Remote sudo setup

Run `pal-shell-worker --config /absolute/worker.toml --setup-sudo` in the
ordinary remote worker user's own terminal. On Linux it prepares signed
management without passwords or Secret Service. The default allowed forms are `apt update`
and `apt install PACKAGE...` (also `apt-get`), approved individually through Pal's
existing `run_shell(sudo=True)` path. No flags, local packages, repository changes,
upgrades/removal or arbitrary root commands under the default policy. The wizard
also offers an explicit `YES` opt-in for `shell_command`, which permits any exact
approved root script and absolute working directory, including CachyOS/Arch
commands such as `run_shell(target=1, sudo=True, cmd="pacman -S --noconfirm cmake")`.
Enable it in both the installed root policy and worker configuration; old policies
keep their APT-only permissions. Shutdown is separately opt-in and
still requires approval; cloud/Windows/Mac power must remain disabled.

The Linux wizard generates a fixed no-argument sudoers helper, root policy,
worker fragment, a complete extracted standalone worker bundle,
`install-root.py` and `INSTALL_MANIFEST.json`. It prints the exact shell-quoted
installer command, including for output directories containing spaces; no separate
`NEXT_STEPS.txt` is generated. The default directory is
`~/.local/share/pal-shell-sudo-setup/setup-*/`. When running from a wheel/venv,
provide the extracted bundle path; when running the standalone worker, its own
bundle is the default. A venv is not a protected standalone bundle.

After reviewing the generated script, policy and sudoers, run the exact printed
command in your own terminal:

```sh
sudo /usr/bin/python3 -I /absolute/setup-directory/install-root.py
```

This requires system Python 3.10+ and asks only for the system's one-time sudo
authentication. The installer verifies a root-owned staged copy, strips writable
and setuid/setgid modes, checks `visudo -cf` and `visudo -c`, and backs up replaced
configuration. A failed configuration publication is rolled back. It reuses an
identical installed bundle; different content requires a new destination. The
default destination is versioned by bundle content, keeping the old bundle intact.
Pending root journal records block installation and are never deleted. Coordinate
remote submissions before installing; configuration installation is not a drain
or authorization to interrupt tasks. The manifest detects changes since setup,
not publisher authenticity: start with trusted release assets.

Installation does not run apt, store passwords, merge the worker configuration or
restart services. Merge the generated worker configuration fragment, coordinate
active work before restarting the worker, and verify one approved operation separately. The helper
independently verifies signed operations and durably reserves each ID before
execution. Retain its root journal through upgrades; an uncertain operation must
be queried, never reexecuted by deleting state. NOPASSWD must not be granted to a
shell, apt directly, or the old arbitrary-command helper.

macOS retains Keychain, protected askpass, its explicit STORE prompt and
`NEXT_STEPS.txt` for the separate macOS setup path. Windows
remains unsupported for sudo/power. The wizard neither activates services nor
claims E2E. Verify approved `id` when general Linux commands are enabled, or
`apt update` under the default APT policy (approved `id` on Mac), separately.

Local privilege uses the same protected worker admission and helper as
remote privilege through the built-in target 0 worker. Ordinary target 0
execution remains the standalone native engine. The plugin provisions the
unprivileged `config/local-worker.toml` identity and runs that local worker;
the signed helper installation is still an explicit one-time administrator
step using target 0. No `remote.toml` entry or `local_privilege_target` is
required. Neither a direct sudo fallback nor a password prompt exists.
Missing authorization or worker configuration is an explicit refusal.

Approval details separate the exact command/script into a shell code block and
standard input into its own code block. The target, runtime and directory remain
outside the blocks. The matching Pal Telegram provider displays details separately
from a short decision card, sending long text as a file. A decision updates only
the short card. This presentation change
needs only the updated `remote` plugin and Telegram provider activated at an idle
boundary; it requires no worker update, native binary replacement or core restart.

Ordinary local and remote Linux children set `no_new_privs` before shell startup.
Nested scripts, pipelines, absolute sudo paths and PTY input therefore cannot gain
privilege via setuid/setgid executables or file capabilities. A literal `sudo`
inside `cmd` does not infer privileged mode: use `sudo=True` explicitly. No
permission failure triggers an automatic privileged retry. This is an elevation
guard, not a sandbox: it does not remove an account's existing privileges or block
access to privileged IPC services. The host/worker must run as an ordinary account.
The plugin/worker reject an older Linux native binary without the privilege gate;
install matching binaries before activation. Approved launchers skip login scripts.

## Multiplexed transport and upgrades

Install matching 0.6.1 wheel, worker and palpkg: protocol-v3 negotiation rejects an
old worker before command submission. A 64-bit transport request ID wraps the
unchanged Portal payload. One caller-owned libuv RPC loop/executor per Hub or
worker owns accepts, connected I/O and FF request awaits. Python business callbacks
and the native process Runtime keep their existing owner loops. Slot locking is
limited to connection lifecycle; slow replies do not block unrelated requests.

Limits are 32 in-flight calls per connection, 1 MiB frames and 8 MiB queued sends.
Slots asynchronously queue up to 128 more calls in FIFO order for at most 30 seconds;
queued cancellation/detach never sends a request, and waiting timeout/overflow is
NOT_STARTED. This does not serialize active RPC round trips.
Cancellation/timeouts retain the channel and discard late replies without replay.
Idle authenticated connections no longer expire after 90 seconds. Handshake and
partial-frame deadlines remain 30 seconds. Runtime epochs and execution IDs remain
independent of transport IDs. Upgrade during a coordinated window after resolving
active sessions and retained outputs; building/installing files does not reload Pal.

## Companion Pal plugin

`pal_plugin/` owns the Native execution implementation, tools, session lifecycle
adapter, Bunshin driver, remote Hub, target Slots, setup skill and manifest.
It ships as `plugin-remote-0.9.3.palpkg`, with a standalone engine per platform
and separate Hub RPC dependencies per supported Python ABI. The remote worker
bundles still use protocol v3.

Build from release wheels using Pal's package tools:

```sh
python packaging/build_palpkg.py --output dist wheelhouse/*.whl
```

Use `--complete` when assembling a release with every supported platform and
Python ABI. Use `pal package install dist/plugin-remote-0.9.3.palpkg --runtime-root <runtime-root>`
for offline preparation, or the running host's authorized package installation
flow. Verify the installation's activation status. If it only prepared files,
`manage_plugin(name="remote", operation="reload")` replaces the running generation
once it is idle. A missing or empty target configuration starts no remote Hub.
Bunshin starts its own local engine inside its sandbox.

Pal integration tests need `pal_plugin` on PYTHONPATH when testing source checkouts.
Standalone worker bundles intentionally contain only the worker-side package.

## Experimental Windows worker

The Windows adapter reuses Runtime's session/reactor and FF completion state, with
CreateProcessW and Job Objects owning noninteractive PowerShell processes and
descendants. It supports background sessions, query/terminate, timeouts and bounded
UTF-8 output. ConPTY, input/resize, privilege and machine power management are not
implemented; unsupported operations fail before execution. This does not enable
Pal's Python shell or claim Windows Pal client support.

Build with CMake, a Windows C++ toolchain and matching Python development files.
Run `tests/test_windows_worker.py` with both compiled extensions and `python/` on
PYTHONPATH. `packaging/build_windows_worker.ps1` assembles an isolated directory
bundle from a complete Python distribution with msgpack/cryptography installed,
plus the compiled `.pyd` files. The independent `windows-prototype.yml` CI runs on
Windows x64 / Python 3.13 for pull requests, main pushes and manual dispatch. It
builds both native extensions, tests PowerShell sessions, then repeats those tests
using the bundled interpreter and uploads a prototype ZIP with its SHA-256.
Windows artifacts remain outside the official release matrix. This checks the
worker, not Windows Pal clients or an SSH deployment.

Configure an absolute PowerShell path, a private endpoint JSON path (`socket_path`),
`tcp_port` and `shutdown_policy = "disabled"`. The server listens only on loopback;
Pal's `worker_port` target setting forwards to it through authenticated SSH.
RPC client identity enrollment is unchanged. Start the worker independently of
the SSH session under an ordinary user, for example with a manually triggered,
limited-privilege interactive Scheduled Task. No startup/shutdown actions are
configured for this target. See Pal's `docs/remote-shell.md` for the full contract.


## Session observation and deadlines (0.4.0)

`run` retains its existing response wait: no result is returned until exit or that
wait expires. Expiry returns a live session, not failure. The process deadline is
independent and optional. Native control methods take a request ID and session ID:
`watch(request, session, wait_ms, extend_by_ms)`, `extend(request, session, delta)`
and `unwatch(request, session)`. Watch returns immediately, replaces one pending
watch, and can atomically extend a finite deadline. Unwatch suppresses future model
notifications; it does not terminate the process or detach it from its Runtime's
lifetime. Read never rearms or renews anything.

Snapshots carry `event_kind`, `event_sequence`, `watch_generation`, `watching`,
`elapsed_ms`, nullable `remaining_ms`, and nullable `wake_remaining_ms`. Unsolicited
native terminal snapshots still reach the delivery adapter for bookkeeping when
unwatched; they must not start an agent turn. The host rechecks observation generation
before delivery and uses stable event IDs for L1 deduplication. It appends updates
instead of editing old tool results. Output is retained under the existing bounded
lifetime: a retired output is not evidence that its command never ran.

### Resident notification timing

The enhanced Shell sidecar batches ready watch reminders for the same original
reply route, including sessions from different turns. The first ready reminder
sets a fixed window. Later arrivals cannot postpone it. Idle sessions need no
aggregation timer. Missing route information keeps a session separate.

The device offers the batch through the reverse Portal call with the
`origin.v1` grant. Each member keeps its own output budget, snapshot and
event identity. The Hub routes the receipt back to the issuing attachment.
Shell settles the member claims only after receiving their disposition.

Set the optional window in the plugin's private `config/remote.toml` and reload
the plugin when idle. The default is 1000 ms. Use an integer from 0 to 1000.
Zero disables the added wait.

```toml
[observation]
window_ms = 1000
```

A prepared completion, failure, timeout or cancellation immediately flushes its
route with any other ready updates. A newer terminal event replaces an unsent
reminder for that session. The window leaves five seconds for decisions before
a finite deadline. Worker transport, output preparation, previous claims and
Resident scheduling can add latency beyond the aggregation window.

A watch is one-shot. On expiry the model sees the running time, remaining
deadline and an optional next wait. An unchanged session suggests twice the
last requested interval up to 60 seconds. New output or changed execution
state resets the suggestion to five seconds. Suggestions respect the remaining
decision time. The model may end its turn and receive completion automatically
while the session remains watched. Waiting never implicitly extends a deadline.

`run_shell` accepts an optional positive integer `max_output_chars`.
The default is 8,192 Unicode characters and requests above 40,000 are
clamped. The combined stdout/stderr preview, manual session reads and
later notifications inherit that command's budget. A small preview leaves
the session identity, controls and snapshot lookup hint visible.
The worker receives no output-budget option. Shell renders session details,
exit codes and diagnostics as plain text outside the output preview. Clean
foreground success needs only the streams or `Done`. Automatic notifications
keep the session ID and timing in a separate prefix. An explicit status query
can still return structured data.

The sidecar sends one text part per session in a single observation. Execution
budgets each part independently and keeps a separate snapshot for each spill.
Groups split at session boundaries before exceeding 64 parts or 16 MiB.
Install the Resident with list support before updating the sidecar. Single
session notifications also carry their own preview budget. Each member retains
its own event identity, generation, snapshot and output cursor. Only confirmed
delivery permits the corresponding ACK. A failed output export keeps that
session's output available for recovery without replaying its command.

Finite deadline extensions are additive and rejected at/after expiry or termination.
No deadline returns `no_deadline`; extensions do not invent a new finite budget.
The remote operation ID is an idempotency key: query/retry that operation after a
lost reply instead of submitting a fresh extension. Signed management operations
reject renewal with `deadline_not_extendable`.

Run `scripts/check_session_tla.sh /path/to/tla2tools.jar` for the independent model,
`ctest --test-dir build/check --output-on-failure` for native transitions and lifetime,
and `python tests/test_session_lifecycle.py` for installed-extension acceptance.

## POSIX temporary directory

Native output files use a nonempty `TMPDIR`; if it is unset or empty they use
`/tmp`. Configure an existing writable directory in the worker's environment
before starting it. This supports setups such as a source-built Termux worker
where `/tmp` is unavailable. An invalid configured directory fails before command
execution instead of silently falling back. Private output directories/files and
release cleanup retain their existing permissions and ownership.

The release matrix does not produce Android binaries; the Linux artifacts do not
replace the phone's existing source-build procedure.

Tool-surface consolidation requires Pal commit `364f898` or later. CI pins this host revision. The public session API retains simple tools; `manage_shell_session` is withdrawn. Local targeted verification passed 115 tests and 19 subtests; the two remaining sandbox/package cases passed individually after reducing contention and installing extensions/worker code into a disposable test environment. No live Pal instance was updated.
