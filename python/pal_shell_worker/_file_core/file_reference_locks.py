"""Process stripes loaded only by the reference file CAS implementation."""
import threading

from .file_tool_contracts import MUTATION_LOCK_BUCKET_COUNT

MUTATION_LOCKS = tuple(threading.RLock() for _ in range(MUTATION_LOCK_BUCKET_COUNT))
