"""Authenticated plugin-owned remote file evidence for the resident facet."""
from __future__ import annotations

import os
from pathlib import Path
from tempfile import NamedTemporaryFile

from pal.foundation.encryption import EncryptedJsonEnvelopeCodec
from .files import RemoteFiles


class FileCheckpoint:
    def __init__(self, root: Path):
        self.path = root / "data" / "remote" / "files.v1"
        self.codec = EncryptedJsonEnvelopeCodec(root, "pal.remote.files.v1")

    def load(self):
        if self.path.parent.is_symlink() or self.path.is_symlink():
            raise ValueError("Remote file checkpoint must be a regular file")
        try:
            token = self.path.read_text(encoding="ascii")
        except FileNotFoundError:
            return None
        snapshot = self.codec.decrypt(token)
        self.validate(snapshot)
        return snapshot

    @staticmethod
    def validate(snapshot):
        if set(snapshot) != {"scopes", "calls"}:
            raise ValueError("Unsupported remote file checkpoint")
        RemoteFiles.validate_snapshot(snapshot)

    @classmethod
    def validate_transfer(cls, snapshot):
        cls.validate(snapshot)
        if any(row["pending"] or row["unresolved"] or row["live"] for row in snapshot["scopes"].values()):
            raise ValueError("Reconcile retained remote file work with the previous owner before changing sessions")

    def save(self, snapshot):
        self.validate(snapshot)
        parent = self.path.parent
        if parent.is_symlink():
            raise ValueError("Remote file checkpoint directory cannot be a symlink")
        parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        token = self.codec.encrypt(snapshot)
        with NamedTemporaryFile(dir=parent, delete=False) as out:
            try:
                out.write(token.encode("ascii"))
                out.flush()
                os.fsync(out.fileno())
                out.close()
                os.replace(out.name, self.path)
                fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
                try:
                    os.fsync(fd)
                finally:
                    os.close(fd)
            finally:
                Path(out.name).unlink(missing_ok=True)

    def restore(self, files):
        snapshot = self.load()
        if snapshot is None:
            return
        # Recovery owns the old checkpoint. Unlike offline transfer it can
        # retire settled reads, but must never discard an in-flight operation.
        scopes = snapshot["scopes"].values()
        if any(row["pending"] or row["unresolved"] for row in scopes):
            raise ValueError("Reconcile pending or unresolved remote file operations before recovery")
        if any(row["closed"] and row["live"] for row in scopes):
            raise ValueError("Closed remote file scope still contains live authority")
        files.restore(snapshot)
        # Retain call IDs, worker bindings and revisions. A new facet cannot
        # inherit the prior session's edit authority, even for the same lifetime.
        files.retire_scope()


def transfer_offline_copy(root: Path):
    """Run only against a stopped private copy, retaining the original rollback root."""
    from pal.packages.process import runtime_lease

    with runtime_lease(root):
        _transfer(root)


def _transfer(root: Path):
    from copy import deepcopy
    from pal.memory.persistence.mapped_journal import MappedJournalStore

    journal = MappedJournalStore(root)
    original = journal.read()
    candidate = deepcopy(original)
    execution = candidate["modules"]["execution"]
    if execution["schema_version"] != "2":
        raise ValueError("Unsupported legacy execution schema")
    state = execution["payload"].pop("remote_files")
    store = FileCheckpoint(root)
    store.validate_transfer(state)
    existing = store.load()
    if existing is not None and existing != state:
        raise ValueError("A different remote file checkpoint already exists")
    if existing is None:
        store.save(state)
    if store.load() != state:
        raise ValueError("Remote file checkpoint verification failed")
    if not journal.save(candidate, rebase=True):
        raise ValueError("Execution checkpoint was not transferred")
    recovered = MappedJournalStore(root, read_only=True).read()
    recovered["sequence"] = original["sequence"]
    recovered["modules"]["execution"]["payload"]["remote_files"] = store.load()
    if recovered != original:
        raise ValueError("Execution checkpoint round-trip failed")
