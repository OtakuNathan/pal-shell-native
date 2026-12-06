"""Stream one complete shell receipt without loading the full log into Python."""
from __future__ import annotations

import asyncio
import codecs
from pathlib import Path

from .output_contract import SHELL_SNAPSHOT_COVERAGE, shell_payload, shell_receipt_text

_STREAMS = ("stdout", "stderr")
_CHUNK_BYTES = 256 * 1024
_OMITTED = "\n... [output omitted] ...\n"


def _raw_chunks(stream, paths, start, end):
    if not 0 <= start <= end:
        raise OSError("shell output snapshot bounds moved backwards")
    if start == end:
        return
    path = paths.get(stream + "_path")
    if path:
        with Path(path).open("rb") as source:
            source.seek(start)
            remaining = end - start
            while remaining:
                chunk = source.read(min(_CHUNK_BYTES, remaining))
                if not chunk:
                    raise OSError("shell output file is shorter than its snapshot")
                remaining -= len(chunk)
                yield chunk
    else:
        raw = paths.get(stream + "_bytes", b"")
        if len(raw) < end:
            raise OSError(f"captured {stream} is missing from the shell snapshot")
        for position in range(start, end, _CHUNK_BYTES):
            yield raw[position:min(position + _CHUNK_BYTES, end)]


def _stream_chunks(stream, paths, start, end):
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    for chunk in _raw_chunks(stream, paths, start, end):
        yield decoder.decode(chunk).encode("utf-8")
    yield decoder.decode(b"", final=True).encode("utf-8")


def _inline_interval(paths, offsets, limit):
    loaded = {**paths, "_output_offsets": offsets}
    chars = 0
    for stream in _STREAMS:
        raw = b"".join(_raw_chunks(stream, paths, offsets.get(stream, 0), paths.get(stream + "_total", 0)))
        loaded[stream + "_bytes"] = raw
        loaded[stream] = raw.decode("utf-8", errors="replace")
        chars += len(loaded[stream])
    return loaded if chars <= limit else None


def _receipt_chunks(header, paths, offsets, spans):
    yield header
    position = len(header)
    for stream in _STREAMS:
        start = int(offsets.get(stream, 0))
        end = int(paths.get(stream + "_total", 0))
        label = f"{stream} (from byte {start})" if start else stream
        heading = f"{label}:\n".encode()
        yield heading
        position += len(heading)
        begin = position
        for chunk in _stream_chunks(stream, paths, start, end):
            yield chunk
            position += len(chunk)
        spans.append((label, begin, position))
        yield b"\n"
        position += 1


def _preview(ref, spans, allowance):
    def read_edge(source, remaining, *, tail):
        parts = []
        for label, start, end in reversed(spans) if tail else spans:
            if start == end or remaining <= 0:
                continue
            size = min(end - start, 4 * remaining)
            source.seek(end - size if tail else start)
            chars = source.read(size).decode("utf-8", errors="ignore")
            chars = chars[-remaining:] if tail else chars[:remaining]
            remaining -= len(chars)
            parts.append(f"{label}:\n{chars}")
        return "\n".join(reversed(parts) if tail else parts)

    with Path(ref.path).open("rb") as source:
        head = read_edge(source, (allowance + 1) // 2, tail=False)
        tail = read_edge(source, allowance // 2, tail=True)
        return head + _OMITTED + tail if head or tail else ""


async def materialize_delivery(owner, event, *, runtime, turn_id, call_id, budget, offsets=None):
    # Capture owning byte cursors before I/O can retire the live session handle.
    offsets = dict(offsets or {})
    limit = runtime._resolve_char_limit(budget) if runtime is not None and budget is not None else None
    total = sum(event.get(s + "_total", 0) for s in _STREAMS)
    if limit is None or total <= limit:
        return await owner.shell.materialize(event)
    paths = await owner.shell.materialize(event, load_output=False)
    if any(paths.get(s + "_total") and not paths.get(s + "_path") and s + "_bytes" not in paths for s in _STREAMS):
        paths = await owner.shell.materialize(event)
    # UTF-8 uses at most four bytes per character. Decode only a bounded interval
    # to decide the ambiguous case, including the unseen suffix of a session.
    if total - sum(offsets.get(s, 0) for s in _STREAMS) <= 4 * limit:
        inline = await asyncio.to_thread(_inline_interval, paths, offsets, limit)
        if inline is not None:
            return inline
    projected = {key: value for key, value in event.items() if key not in _STREAMS}
    projected["truncated"] = True
    facts = shell_receipt_text(shell_payload(projected))
    header = (facts + "\n\n").encode("utf-8")
    lifetime = runtime.logical_context_for_turn(turn_id or call_id).execution_lifetime_id
    spans = []
    worker = asyncio.create_task(asyncio.to_thread(
        runtime.result_snapshots.capture_chunks,
        _receipt_chunks(header, paths, offsets, spans),
        call_id=call_id, lifetime=lifetime, coverage=SHELL_SNAPSHOT_COVERAGE,
    ))
    ref = None
    try:
        ref = await asyncio.shield(worker)
        hint = f"Output snapshot: {ref.path} (shell status and captured stdout/stderr; search with rg)"
        allowance = min(int(budget.preview_chars or 1000), limit)
        preview = _preview(ref, spans, max(0, allowance))
    except BaseException:
        if ref is None:
            try:
                ref = await worker
            except Exception:
                pass
        if ref is not None:
            runtime.result_snapshots.finish_references((ref,))
        raise
    return {**projected, "_output_snapshots": (ref,),
            "_snapshot_text": preview + "\n\n" + hint if preview else hint}
