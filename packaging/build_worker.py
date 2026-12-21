"""Build a standalone directory bundle for the current OS/architecture.

Run in an isolated build environment with pal-shell-native and PyInstaller installed.
The privileged helper requires separate root-owned installation, never setuid.
"""
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parent
repo = root.parent
# PyInstaller writes its specification into the working directory unless told
# otherwise; keep generated files inside the ignored build tree so neither the
# bundle nor the absolute paths it records land in the checkout.
generated = repo / 'build' / 'pyinstaller'
bundle = repo / 'dist' / 'pal-shell-worker'
generated.mkdir(parents=True, exist_ok=True)
subprocess.run([sys.executable, '-m', 'PyInstaller', '--clean', '--noconfirm', '--onedir',
    '--name', 'pal-shell-worker', '--hidden-import', '_pal_shell_runtime',
    '--hidden-import', '_pal_shell_rpc', '--collect-all', 'pal_shell_worker',
    '--distpath', str(bundle.parent), '--workpath', str(generated / 'work'),
    '--specpath', str(generated), str(root / 'worker_entry.py')], check=True)

# Keep the root monitor separate from the user service; installation never elevates it.
import importlib.metadata
import shutil
helper = Path(importlib.metadata.distribution('pal-shell-native').locate_file('libexec/pal-shell-privileged'))
if helper.is_file():
    shutil.copy2(helper, bundle / 'pal-shell-privileged')
shutil.copy2(repo / 'THIRD_PARTY.md', bundle / 'THIRD_PARTY.md')
