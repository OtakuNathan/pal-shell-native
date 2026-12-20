"""On-demand remote onboarding manual; no remote dependency is imported here."""

PAL_REMOTE_SETUP_SKILL_ID = "pal.remote.setup"

PAL_REMOTE_SETUP_MANUAL = """# Pal Remote Host Setup

Help users install the independent remote worker and connect it to Pal's native
shell. Explain the concrete steps directly; do not make reading repository docs
a prerequisite. For implementation and package details consult docs/remote-shell.md.
This manual is contributed while the optional shell plugin is attached.
Its availability does not prove that this Pal process supports remote execution.

Before inspecting configuration, identify the selected runtime and plugin host.
For pal.sidecar.v1 the Shell state root is <runtime-root>/sidecars/remote.
For older in-process installations it is <runtime-root>. Use only the matching
<shell-root> below. If the host plan is unclear, ask the operator before editing.
Never duplicate identities or copy the resident master key into plugin storage.

## Establish the host and authorized scope

A newly reachable SSH host is not automatically a remote target. Offer enrollment
when useful and obtain the user's agreement before installing a worker or changing
target configuration. Reuse known configuration and authorization. Ask only for missing connection
details: SSH destination/account/port, available key reference, target purpose,
and whether the user wants an isolated test or a persistent user service. Inspect
existing SSH configuration before asking the user to repeat it. Never ask them to
paste a private key, login password or sudo password into the conversation.

Verify host identity with trusted known_hosts enrollment and use noninteractive
public-key authentication. Do not bypass host-key checking to make setup work.
If an unknown host needs enrollment, provide its fingerprint for verification
through a trusted channel; a key obtained by scanning alone is not verification.
An authentication failure calls for checking the account/key enrollment, not
password collection through chat or a switch to another target.

Inspect actual OS/version, CPU architecture, Bash, available resources, worker
installations and user service ownership. Match both architecture and platform
runtime requirements of the artifact; a Debian-built binary is not automatically
portable to every Linux distribution. Linux/macOS workers use Bash. An experimental Windows worker supports native
noninteractive PowerShell sessions, but no ConPTY, power or privilege management.
Windows SSH success alone does not establish that this matching worker is installed.
Inspect actual support and use the Windows prototype instructions in docs/remote-shell.md.

On Pal's side verify the execution:extensions port and remote plugin discovery.
Use `install_package` (or pal package install for offline preparation) with
plugin-remote-0.9.3.palpkg. It contains the local engine and Hub RPC client.
Check activation status and use an idle plugin reload if installation only
prepared files. If the runtime still contains the retired managed
plugins/_builtin/remote manifest, the first migration requires an offline CLI
installation while Pal is stopped. The installer archives the old directory under
packages/previous/builtin/remote and restores it on publication failure. Do not
delete manifests or bypass the live-host lock; hand off this one-time stop/start
to the user. Remote configuration, credentials, and workers remain in place.
Its verification hook checks prerequisites; it does not
install dependencies or activate resident code. Python
shell does not support remote and must not silently fall back or change backend.
Missing resident support requires a separately planned Pal activation; never
restart the active Pal host from its own turn to finish onboarding.

## Upgrade an existing worker

Reuse its enrolled identity, config, service and target; do not repeat onboarding.
Inspect the running process and effective service ExecStart/drop-ins to establish
its installation path and service owner. An administrative SSH login is not the
worker account. On Linux, query another user's manager as root with
`systemctl --user --machine=USER@.host ...`; setting XDG_RUNTIME_DIR alone does
not switch the caller's identity. Do not guess the installed version if the old
binary lacks a version command.

Use the release API to list matching standalone assets and their checksums;
prefer structured release information to browsing a page full of navigation
links. Match the host OS/architecture and verify SHA256SUMS. Read build machinery
only if a compatible published bundle is unavailable. The worker host needs no
Pal installation or host plugin/wheel upgrade unless separately requested.

Stage into a new versioned directory, preserving the existing bundle and config.
Ensure the extraction user can read the archive and traverse the staging path:
a root-owned mode-0700 directory cannot be read through runuser. Either prepare
worker-owned staging or extract as administrator and set the release ownership.
Validate the executable as the service user, then prepare the service change and
rollback. Check for active work before restarting: restart loses old sessions.
After authorized activation, verify the effective executable/service, then use
`list_targets(target=ID, refresh=true)` and one harmless command on that target.
Use `view=detail` only when summary readiness leaves a concrete diagnostic need.

## Prepare the remote worker and identities

Prefer a verified matching standalone worker bundle. Preserve its directory
contents, including bundled libraries. The remote machine needs the worker and
Bash, not another Pal core. Use a private directory belonging to the execution
user; an administrative SSH account is not a reason to run the worker as root.
Keep existing services and configuration intact. If building is necessary, use an
isolated environment and resource limits appropriate to the host's capacity.

SSH private keys stay on the client. RPC enrollment uses a separate Ed25519 client
identity, also private to the client. Reuse the enrolled identity when appropriate;
do not overwrite or rotate it during routine reconnects. Generate a new identity
only when needed, in an existing owner-private directory:

```sh
pal-shell-worker --generate-client-key /private/client/remote-client.key
```

That command prints only the public key. Copy the public key into remote worker
TOML, with distinct worker_id/client_id, an absolute private socket_path and the
verified Bash path. A minimal remote configuration is:

```toml
worker_id = "build-worker"
client_id = "pal-main"
client_public_key = "PUBLIC_ED25519_HEX"
socket_path = "/home/worker/.local/run/pal-shell/worker.sock"
shell = "/bin/bash"
shutdown_policy = "disabled"
```

The socket directory must belong to the worker user and have mode 0700. Never
unlink an existing socket until its owner and liveness are established. Start the
worker independently of the SSH connection: native Runtime owns the processes,
PTYs and output. No tmux layer is required for connection-loss survival.

For persistent installation, generate the platform's user-service definition:

```sh
pal-shell-worker --config /absolute/worker.toml --write-service /staging/service --executable /absolute/pal-shell-worker
```

This only writes a systemd user unit or Mac LaunchAgent plist. Inspect its paths
and existing service state, then install/load it within the user's authorized
scope using the actual platform service manager. Do not confuse writing the file
with starting a service. Honor existing authorization without repeated approval.
If user interaction is required, prepare the exact remaining command and expected
check. Explain the relevant login/logout and reboot lifetime: a user agent is not
a system daemon. An isolated test worker need not become an auto-start service.

## Connect Pal and expose only supported operations

Preserve existing entries in <shell-root>/config/remote.toml. Allocate an unused
positive target ID; 0 is permanently local. Add a [[targets]] entry with target,
name, worker_id, client_id, client_key (local private-key path), socket_path (remote
path), ssh_host, ssh_port, ssh_identity and known_hosts (both local paths). Use
explicit paths. Do not copy actual credential values into configuration examples,
tool parameters, results, logs or checkpoints. One worker endpoint has one
authenticated client identity; use separate endpoints for separate ownership.
The built-in local target 0 is configured separately in
<shell-root>/config/local-worker.toml. The plugin provisions and runs that
unprivileged worker. Never add target 0 to remote.toml.

Leave start_actions absent unless the machine has an explicitly configured startup
method. Reuse existing tested wake commands rather than implementing WOL again.
For a cloud shell-only target, leave shutdown_argv absent and shutdown_policy
disabled. For a Windows target without a configured wake method, report startup
as unsupported. Unsupported management calls return a clear no-effect result;
never substitute a shell shutdown command, sudo, reboot or another target.

list_targets reports configured capabilities and timestamped probes separately.
Unprobed is not unsupported, and offline does not make a configured target vanish.
Shell readiness does not prove GUI/Automation permission or a logged-in desktop.
Sudo setup is optional and separate. Matching protocol-3 worker and native/palpkg use
protocol 2. Linux uses signed sudoers management without a stored password or
unlocked Secret Service dependency. By default only apt/apt-get update and apt/apt-get install
PACKAGE... are accepted through run_shell(sudo=True), without extra flags, package
files or root shell scripts. Each operation requires trusted approval of normalized
action/packages. To support CachyOS/Arch or other root commands, the owner can type
YES at the general root command prompt in --setup-sudo. This enables shell_command
in BOTH the worker fragment and protected root policy. Pal then displays and signs
the exact full script and absolute cwd. Use sudo=True, tty=False and cmd without a
sudo prefix; for example cmd="pacman -S --noconfirm cmake". Existing policies remain
APT-only until explicitly changed. Shutdown remains shutdown_remote_target, enabled only for a configured
Ubuntu desktop; cloud, Windows and Mac power remain disabled.

The machine owner runs
`pal-shell-worker --config /absolute/worker.toml --setup-sudo`
in their own remote terminal as the ordinary worker account. Enter target 0 for
the built-in local worker or the configured positive remote target ID. Linux selects target,
optional shutdown and general root commands (both default disabled), protected bundle and output paths. It generates
sudoers, a fixed no-argument root helper, policy and worker fragments. Never allow
NOPASSWD for a shell, apt itself or the old arbitrary-command helper. An administrator
reviews files, installs the complete protected bundle and runs visudo -c. The wizard
does not restart services. Retain the root journal on upgrades/rollback; never remove
it to retry an unknown operation.

macOS retains Keychain and protected askpass: the OS tool prompts without echo.
Never enroll passwords via Pal shell/PTY or conversation. Windows has neither sudo
nor power management. Ordinary shell remains available without sudo setup.
On Linux hand off the actual shell-quoted install-root.py invocation printed by
the wizard and the worker fragment location. Do not ask the user to open a
separate instruction file. On macOS hand off the actual NEXT_STEPS.txt path and
quoted cat command for its distinct setup flow. The default remote directory is
~/.local/share/pal-shell-sudo-setup/setup-*/. If lost, inspect filenames; do not
repeat credential enrollment just to locate instructions. Distinguish generated
templates, installed protected helpers, installation probe and an approved operation
verified. On Mac also distinguish stored credentials from readable Keychain.
Metadata supported/configured alone is not E2E. On Linux verify approved id when
shell_command is enabled, or apt update under the default policy;
never enable power to test access. PTY prompts never authorize credential injection.

When authorized to connect the live instance, inspect `list_plugins` and use the
control appropriate to its state. `rescan_plugins` discovers manifests;
`manage_plugin(name="remote", operation="enable")` enables and attaches a disabled plugin.
`manage_plugin(name="remote", operation="attach")` loads a detached enabled plugin and preserves an
already attached instance. Use `manage_plugin(name="remote", operation="reload")` to load changed
plugin code or target configuration. Do not repeat activation already completed
by an installer. Remote defaults to enabled when native execution is available;
missing/empty remote.toml attaches with no remote targets or Hub process. Existing
explicit disable preferences are preserved. After adding target configuration,
use `manage_plugin(name="remote", operation="reload")` for the enabled plugin.
An optional unique shortcut in each target configuration creates run_shell_<shortcut>
with that target fixed; omit it when no shortcut is needed. Shortcuts are compiled
at plugin activation, so changing one requires a coordinated plugin reload.
Configuration edits alone do not reload the Hub. Coordinate any
existing sessions and pending output before reload; detach does not kill remote
tasks or erase their resident tickets. Do not reset away unresolved execution.

## Verify and hand off

Refresh list_targets and verify the intended target, OS/architecture, actual shell,
capacity and supported management operations. cwd expands ~ using the executing
worker account's home (the local process account for target 0); it does not use
the SSH client's home or expand environment variables. Run a harmless command through
run_shell(target=...), checking execution identity and remote cwd. File tools use
the same target when the worker advertises file_protocol_version=1; their default
target=0 still accesses the Pal host. Record the exact remote checkout and
how local uncommitted changes were transferred before claiming remote test results.

For an isolated acceptance task, disconnect the transport and reconnect to the
same Runtime; verify the original session/output is accessible. A lost submission
acknowledgment is uncertain and the host queries the original operation; never submit a fresh command to recover its result.
Check a PTY when supported, output snapshot/recovery, completion delivery and output
release. Worker restart changes Runtime identity and is not connection recovery.
An idle worker can restart and reconnect within its own slot without reloading
the Hub or local shell. Old UNKNOWN operations still block that target; other
targets and local execution remain independent. Avoid fault injection against unrelated live tasks.

Report separately: files installed, worker running identity, user-service/autostart
state, Pal configuration and plugin activation, verified behavior, and unsupported
or untested capabilities. Preserve the worker when the user requests continued
use; otherwise clean up only the isolated resources created for the test. Give
the actual retained paths and next action. Never claim a saved config or successful
SSH login means Pal already has a working remote execution target.
"""
