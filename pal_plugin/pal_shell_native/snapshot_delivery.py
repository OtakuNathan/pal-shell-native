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


def _native_receipt_chunks(header, paths, offsets, spans, *, resident=True):
    if resident:
        from .host_owners import load_host
        module = load_host()
    else:
        from .native_local import load_local
        module = load_local()
    if getattr(module, "SNAPSHOT_STREAMER_VERSION", 0) != 1:
        raise ImportError("matching native snapshot streamer required")

    def spec(stream):
        start = int(offsets.get(stream, 0))
        end = int(paths.get(stream + "_total", 0))
        path = paths.get(stream + "_path")
        raw = None if path else paths.get(stream + "_bytes", b"")
        return (str(path) if path else None, raw, start, end)

    streamer = module.SnapshotStreamer(header, spec("stdout"), spec("stderr"))
    try:
        while True:
            code, data, error = streamer.next_chunk()
            if code == 2:
                raise OSError(error or "native snapshot stream failed")
            if code == 1:
                break
            yield data
        spans.extend(streamer.spans())
    finally:
        streamer.close()


def _receipt_chunks(header, paths, offsets, spans, *, resident=True):
    yield from _native_receipt_chunks(header, paths, offsets, spans, resident=resident)


async def _joined(worker):
    cancelled = False
    while not worker.done():
        try:
            await asyncio.shield(worker)
        except asyncio.CancelledError:
            cancelled = True
    try:
        result = worker.result()
    except BaseException as error:
        if cancelled:
            raise asyncio.CancelledError from error
        raise
    return result, cancelled


async def _inline_output(shell, paths, offsets, limit):
    loaded = {**paths, "_output_offsets": offsets}
    chars = 0
    for stream in _STREAMS:
        start, end = offsets.get(stream, 0), paths.get(stream + "_total", 0)
        if not 0 <= start <= end:
            raise OSError("shell output snapshot bounds moved backwards")
        if path := paths.get(stream + "_path"):
            raw = await shell.read_output_range(path, start, end - start)
        else:
            source = paths.get(stream + "_bytes", b"")
            if len(source) < end:
                raise OSError("captured output is shorter than its snapshot")
            raw = source[start:end]
        loaded[stream + "_bytes"] = raw
        loaded[stream] = raw.decode("utf-8", errors="replace")
        chars += len(loaded[stream])
    return loaded if chars <= limit else None


async def _preview_output(shell, ref, spans, allowance):
    async def edge(remaining, tail):
        parts = []
        for label, start, end in reversed(spans) if tail else spans:
            if start == end or remaining <= 0:
                continue
            size = min(end - start, 4 * remaining)
            raw = await shell.read_output_range(ref.path, end - size if tail else start, size)
            chars = raw.decode("utf-8", errors="ignore")
            chars = chars[-remaining:] if tail else chars[:remaining]
            remaining -= len(chars)
            parts.append(f"{label}:\n{chars}")
        return "\n".join(reversed(parts) if tail else parts)
    head = await edge((allowance + 1) // 2, False)
    tail = await edge(allowance // 2, True)
    return head + _OMITTED + tail if head or tail else ""


async def materialize_delivery(owner, event, *, runtime, turn_id, call_id, budget, offsets=None):
    offsets = dict(offsets or {})
    limit = runtime._resolve_char_limit(budget) if runtime is not None and budget is not None else None
    total = sum(event.get(s + "_total", 0) for s in _STREAMS)
    if limit is None or total <= limit:
        return await owner.shell.materialize(event)
    captured_ref = None

    async def consume(paths):
        nonlocal captured_ref
        if any(paths.get(s + "_total") and not paths.get(s + "_path") and s + "_bytes" not in paths for s in _STREAMS):
            raise OSError("output provider did not supply owned bytes or a scoped path")
        if total - sum(offsets.get(s, 0) for s in _STREAMS) <= 4 * limit:
            inline = await _inline_output(owner.shell, paths, offsets, limit)
            if inline is not None:
                return inline
        projected = {key: value for key, value in event.items() if key not in _STREAMS}
        projected["truncated"] = True
        facts = shell_receipt_text(shell_payload(projected))
        header = (facts + "\n\n").encode("utf-8")
        lifetime = runtime.logical_context_for_turn(turn_id or call_id).execution_lifetime_id
        spans = []
        # Pal owns publication and its receipt. Its compatibility callback is
        # joined before returning native use evidence, including repeated cancel.
        worker = asyncio.create_task(asyncio.to_thread(
            runtime.result_snapshots.capture_chunks,
            _receipt_chunks(header, paths, offsets, spans, resident=getattr(owner, 'resident', True)),
            call_id=call_id, lifetime=lifetime, coverage=SHELL_SNAPSHOT_COVERAGE,
        ))
        ref, cancelled = await _joined(worker)
        captured_ref = ref
        if cancelled:
            raise asyncio.CancelledError
        hint = f"Output snapshot: {ref.path} (shell status and captured stdout/stderr; search with rg)"
        allowance = min(int(budget.preview_chars or 1000), limit)
        preview = await _preview_output(owner.shell, ref, spans, max(0, allowance))
        return {**projected, "_output_snapshots": (ref,),
                "_snapshot_text": preview + "\n\n" + hint if preview else hint}

    try:
        if scoped := getattr(owner.shell, 'consume_output', None):
            return await scoped(event, consume, load_output=False)
        # Owning-only adapters need no file-use loan. A provider returning a
        # path must implement the scoped protocol.
        paths = await owner.shell.materialize(event, load_output=False)
        if any(paths.get(s + '_path') for s in _STREAMS):
            raise RuntimeError('scoped output provider required for filesystem paths')
        return await consume(paths)
    except BaseException:
        # Include failure to hand off a successfully captured value, after its
        # FF callback has returned but before the awaiter receives the result.
        if captured_ref is not None:
            runtime.result_snapshots.finish_references((captured_ref,))
        raise
