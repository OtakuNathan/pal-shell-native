"""Prepare a Linux signed-sudoers installation; never elevate or activate."""
import json
import os
from pathlib import Path
import shlex
import sys
import tempfile
import hashlib
import importlib.resources
import shutil


def main(config):
    if os.getuid()!=os.geteuid() or os.geteuid()==0:
        print('Run setup as the ordinary worker account; an administrator installs the generated files.',file=sys.stderr)
        return 1
    if not sys.stdin.isatty():
        print('Open your own terminal to select management actions.',file=sys.stderr)
        return 1
    installer_path = None
    try:
        print('Linux signed management: no sudo password or keyring is used. Each action requires Pal approval.')
        print('To change an existing installation, rerun this wizard and install the new policy, then merge worker-sudo.toml.')
        target = int(input('Pal target number [1; use 0 for the built-in local target]: ').strip() or '1')
        if target < 0: raise ValueError('Target must be non-negative')
        shutdown = input('Allow approved shutdown on this machine? Type YES to enable [disabled]: ').strip()=='YES'
        shell_commands = input('Allow any exact root shell command after Pal approval? Type YES to enable [disabled]: ').strip()=='YES'
        default_bundle = str(Path(sys.executable).parent) if getattr(sys, 'frozen', False) else ''
        bundle_text = input(f'Complete extracted worker bundle directory [{default_bundle or "required; contains pal-shell-worker and _internal"}]: ').strip() or default_bundle
        bundle = Path(bundle_text).expanduser().resolve()
        if not bundle_text or not (bundle/'pal-shell-worker').is_file() or not (bundle/'_internal').is_dir():
            raise ValueError('A complete standalone worker bundle is required, not a virtualenv')
        template = importlib.resources.files('pal_shell_worker').joinpath('resources/install_root.py.txt').read_text()
        # The same stdlib implementation checks both prepared and installed trees.
        installer = {'__name__':'prepared_installer'}
        exec(compile(template, 'install-root.py', 'exec'), installer)
        inventory = installer['inventory'](bundle)
        bundle_id = hashlib.sha256(json.dumps(inventory, sort_keys=True).encode()).hexdigest()[:16]
        default_executable = f'/usr/local/libexec/pal-shell-worker-{bundle_id}/pal-shell-worker'
        executable = Path(input(f'Protected worker executable [{default_executable}]: ').strip() or default_executable)
        if not executable.is_absolute() or any(c in str(executable) for c in '\n\r\0'): raise ValueError('Absolute executable required')
        if executable.name != 'pal-shell-worker' or executable.parent.parent != Path('/usr/local/libexec') or not executable.parent.name.startswith('pal-shell-worker-'):
            raise ValueError('Choose /usr/local/libexec/pal-shell-worker-VERSION/pal-shell-worker')
        output = Path(input('Setup output directory [~/.local/share/pal-shell-sudo-setup]: ').strip() or '~/.local/share/pal-shell-sudo-setup').expanduser().resolve()
        if output.is_relative_to(bundle):
            raise ValueError('Setup output must be outside the worker bundle')
        output.mkdir(parents=True,exist_ok=True,mode=0o700)
        directory = Path(tempfile.mkdtemp(prefix='setup-',dir=output))
        import pwd
        account = pwd.getpwuid(os.getuid()).pw_name
        if not account.replace('_','').replace('-','').isalnum(): raise ValueError('Unsupported sudoers account name')
        actions = ['apt_update','apt_install'] + (['shell_command'] if shell_commands else []) + (['shutdown'] if shutdown else [])
        policy = {'worker_uid':os.getuid(),'worker_id':config.worker_id,'client_id':config.client_id,
                  'client_public_key':config.client_public_key,'target':target,'worker_socket':str(config.socket_path),
                  'allowed_actions':actions,'protected_machine_ids':list(config.protected_machine_ids),
                  'state_directory':'/var/lib/pal-shell-management'}
        def toml(values):
            return '\n'.join(k+' = '+json.dumps(v) for k,v in values.items())+'\n'
        (directory/'management.toml').write_text(toml(policy))
        (directory/'pal-shell-manage').write_text('#!/bin/sh\nexec '+shlex.quote(str(executable))+' --management-helper\n')
        (directory/'pal-shell-management.sudoers').write_text(
            account+' ALL=(root) NOPASSWD: /usr/local/libexec/pal-shell-manage ""\n')
        (directory/'worker-sudo.toml').write_text(toml({'management_helper':'/usr/local/libexec/pal-shell-manage',
            'management_actions':actions,'shutdown_policy':'approval' if shutdown else 'disabled'}))
        shutil.copytree(bundle, directory/'bundle', symlinks=True)
        if installer['inventory'](directory/'bundle') != inventory:
            raise ValueError('Worker bundle changed during preparation')
        (directory/'install-root.py').write_text(template)
        manifest = {'destination':str(executable.parent), 'bundle':inventory,
                    'files':{name:installer['file_hash'](directory/name) for name in
                             ('management.toml','pal-shell-manage','pal-shell-management.sudoers')}}
        (directory/'INSTALL_MANIFEST.json').write_text(json.dumps(manifest, sort_keys=True, indent=2)+'\n')
        installer_path = directory/'install-root.py'
        print(f'Signed management for worker {config.worker_id}, target {target}, account {account}.')
        print('No password was requested or saved. No service or installed configuration was changed.')
        print('Review the installer, INSTALL_MANIFEST.json, policy and sudoers files; use trusted release assets.')
        print('The manifest detects changes since preparation, not publisher authenticity.')
        print('The installer verifies the staged bundle, validates sudoers with visudo -cf and visudo -c,')
        print('backs up configuration, and rolls back failed publication. Reconcile pending root operations first; retain the journal.')
        print('No apt command, worker configuration change or service restart is performed by the installer.')
        print(f'After installation, merge {directory / "worker-sudo.toml"} into the existing worker configuration.')
        print('Preserve SSH, identity and runtime paths; settle outstanding work before a user-managed restart.')
        print(f'Allowed actions: {", ".join(actions)}. Ordinary commands remain unprivileged.')
        print(f'General root commands: {"enabled; the entire exact script and cwd require approval" if shell_commands else "disabled; only the fixed APT actions are enabled"}.')
        print(f'Shutdown policy: {"approval" if shutdown else "disabled"}; do not use it as an installation probe.')
        print(f'After installation and activation, verify an individually approved {"id" if shell_commands else "apt update"} operation with Pal.')
        print('Never grant NOPASSWD directly to a shell, apt or the old arbitrary-command helper.')
        print('Existing credentials remain untouched. Installation and approved execution are separate checks.')
        print('Management templates prepared; administrator installation is still required.')
        return 0
    except (ValueError,OSError,EOFError) as error:
        print(f'Setup did not complete; installed configuration is unchanged: {error}',file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print('Setup cancelled; installed configuration is unchanged.',file=sys.stderr)
        return 130
    finally:
        if installer_path is not None:
            print(f'Install from your own terminal on THIS remote machine:\n  sudo /usr/bin/python3 -I {shlex.quote(str(installer_path))}')
