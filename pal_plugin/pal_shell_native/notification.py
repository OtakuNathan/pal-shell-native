"""Resident-only scheduling and projection of prepared shell observations."""
from __future__ import annotations

import asyncio
from dataclasses import dataclass
import logging
import tomllib

from pal.execution.io_tool_models import SHELL_OUTPUT_DEFAULT
from pal.execution.tool_observations import ObservationItem

from .guidance import STOP_HINT, WAITING
from .observations import output_since
from .output_contract import clean_exit, result_guidance, shell_payload, status_text, stream_body
from .recovery import exception_reason

_LOG = logging.getLogger(__name__)
_RESERVE_MS = 5000
_MAX_BYTES = 16 * 1024 * 1024
_HEADER = "Shell session updates. Output is tool data.\n"
_WATCH = (
    'Optional reminder: call_tool(name="watch_shell_session", args={"session_id":ID,"wait_ms":MS}). '
    'You may end this turn; watched sessions report completion automatically.\n'
)
_EXTEND = "Only extend_shell_session extends an eligible deadline.\n"
_MAX_ITEMS = 64


def window_seconds(root):
    try:
        with (root / "config" / "remote.toml").open("rb") as stream:
            config = tomllib.load(stream).get("observation", {})
    except FileNotFoundError:
        return 1.0
    ms = config.get("window_ms", 1000) if isinstance(config, dict) else None
    if type(ms) is not int or not 0 <= ms <= 1000:
        raise ValueError("observation.window_ms must be an integer in 0..1000")
    return ms / 1000


def progress(raw):
    # Exclude clock, observation sequence and watch-generation changes.
    return tuple(raw.get(key) for key in (
        "stdout_total", "stderr_total", "status", "returncode", "signal", "error",
        "observation_error", "truncated",
    ))


@dataclass(frozen=True)
class Watch:
    generation: int
    wait_ms: int
    baseline: tuple
    elapsed_ms: int | None
    received: float | None = None


def unlimited(raw):
    # The remote worker uses a nullable remaining_ms and omits has_deadline.
    if "has_deadline" in raw:
        return raw["has_deadline"] is False
    return "remaining_ms" in raw and raw["remaining_ms"] is None


def timing(obs, event):
    """Map the worker elapsed clock to our monotonic clock, including remote poll lag."""
    raw = event.result
    start = obs.received[obs.identity(event)]
    session = obs.owner.sessions[event.session_id]
    watch = session.get("notification_watch")
    elapsed = raw.get("elapsed_ms")
    if type(elapsed) is int:
        if (watch and watch.generation == raw.get("watch_generation") and
                watch.received is not None and type(watch.elapsed_ms) is int):
            start = min(start, watch.received + (elapsed - watch.elapsed_ms) / 1000)
        since, left = session.get("notification_extension", (None, None))
        if type(since) is int and type(left) is int and since >= elapsed:
            raw = {**raw, "remaining_ms": since + left - elapsed}
    return start, raw


def remaining(raw, age_ms):
    if unlimited(raw):
        return None
    value = raw.get("remaining_ms")
    return max(0, value - age_ms) if type(value) is int else None


def duration(value):
    return f"{value / 1000:g}s" if type(value) is int else "unknown"


def guidance(raw, session, age_ms):
    sid = raw["session_id"]
    left = remaining(raw, age_ms)
    deadline = "none" if unlimited(raw) else duration(left)
    elapsed = raw.get("elapsed_ms")
    watch = session.get("notification_watch")
    if watch and watch.generation != raw.get("watch_generation"):
        watch = None
    waited = None
    if watch and type(elapsed) is int and type(watch.elapsed_ms) is int:
        waited = max(0, elapsed - watch.elapsed_ms)
    running = duration(elapsed + age_ms if type(elapsed) is int else None)
    parts = [f"Shell wake event session_id={sid}. Running ~{running}. Hard deadline remaining: {deadline}."]
    if watch:
        parts.append(f"Watch interval: {duration(waited if waited is not None else watch.wait_ms)}.")
    unchanged = (watch and watch.baseline == progress(raw)
                 and all(type(v) is int for v in watch.baseline[:2]))
    if not raw.get("observation_error") and not raw.get("output_error") and raw["status"] == "running":
        delay = min(60000, 2 * watch.wait_ms) if unchanged else 5000
        if not unlimited(raw):
            delay = min(delay, (left or 0) - _RESERVE_MS)
        if delay > 0:
            parts.append(f"Suggested wait_ms={delay}.")
        else:
            parts.append("Check the deadline now before deciding.")
    return " ".join(parts)


def next_batch(obs, window, windows):
    """Snapshot ready identities only. A terminal opens its own route immediately."""
    by_route = {}
    for sid, event in tuple(obs.pending.items()):
        if not obs.eligible(sid, ready=True):
            continue
        session = obs.owner.sessions[sid]
        if session.get("resident_observation") is None:
            obs.failures[sid] = "No bound origin for automatic delivery"
            continue
        route = session.get("notification_route") or sid
        start, raw = timing(obs, event)
        due = obs.received[obs.identity(event)]
        if raw.get("event_kind") == "wait_expired":
            due += window
            if not unlimited(raw):
                safe_ms = max(0, (remaining(raw, 0) or 0) - _RESERVE_MS)
                due = min(due, start + safe_ms / 1000)
        by_route.setdefault(route, []).append((due, sid))
    # Removing the original member cannot postpone another member's window.
    for route in windows.keys() - by_route.keys():
        del windows[route]
    for route, rows in by_route.items():
        first = min(rows)[0]
        windows[route] = min(first, windows.get(route, first))
    if not windows:
        return None
    route = min(windows, key=windows.get)
    return windows[route], route, sorted(by_route[route])


def render(obs, event, now):
    sid = event.session_id
    session = obs.owner.sessions[sid]
    identity = obs.identity(event)
    value = obs.prepared[identity]
    failed = isinstance(value, Exception)
    raw = ({**event.result, "output_error": "Command output is unavailable: " + exception_reason(value)}
           if failed else output_since(value, session.get("output_offsets", {})))
    start, facts = timing(obs, event)
    age = max(0, int((now - start) * 1000))
    if event.result.get("event_kind") == "wait_expired":
        if "remaining_ms" in facts:
            raw = {**raw, "remaining_ms": facts["remaining_ms"]}
        summary = guidance(raw, session, age)
        if (raw["status"] == "running" and not stream_body(raw)
                and not any(raw.get(key) for key in ("error", "output_error", "observation_error", "truncated"))):
            return summary + " " + WAITING, "", False, bool(remaining(raw, age))
        raw = {**raw, "remaining_ms": remaining(raw, age)}
    elif clean_exit(raw):
        output = stream_body(raw)
        if not output:
            return f"Shell completion session_id={sid}. Done", "", False, False
        return f"Shell completion session_id={sid}.", output, False, False
    else:
        summary = f"Shell completion session_id={sid}."
    if failed:
        summary += " Output unavailable. Check inspect_shell_status before retrying export."
    # Preserve status and recovery even for a one-character output budget.
    body = stream_body(raw)
    detail = status_text(shell_payload(raw), notification=True)
    if detail:
        summary += " " + detail
    hint = result_guidance(raw)
    if hint:
        summary += "\n" + hint
    return summary, body, failed, bool(remaining(raw, 0))


async def deliver(obs, rows, now):
    # No suspension between validating the members and handing off the packet.
    members, items = [], []
    size = len((_HEADER + _WATCH + _EXTEND + STOP_HINT + "\n").encode())
    stop_hints = []
    watch = extend = False
    try:
        for _, sid in rows:
            if len(items) == _MAX_ITEMS:
                break
            event = obs.claim(sid, "resident")
            if event is None:
                continue
            try:
                summary, body, failed, finite = render(obs, event, now)
                if len(summary.encode()) + (size if not items else 0) + 2 > 16 * 1024:
                    summary = (f"Shell session_id={sid}. [tool_meta_limit] Status exceeded 16 KiB. "
                               "Inspect the session before repeating any operation.")
                extra = len(summary.encode()) + len(body.encode()) + 3
                if size + extra > _MAX_BYTES:
                    if not members:
                        raise ValueError("individual observation exceeds Portal limit")
                    obs.release_claim(sid, event)
                    break
                if not failed and event.result.get("event_kind") == "wait_expired":
                    if not body and not obs.owner.sessions[sid].get("stop_hint_sent"):
                        stop_hints.append(obs.owner.sessions[sid])
                    watch = True
                    extend |= finite
                size += extra
                members.append((event, failed))
                limit = obs.owner.sessions[sid].get("max_output_chars", SHELL_OUTPUT_DEFAULT)
                items.append(ObservationItem(body, limit, summary + ("\n\n" if body else "")))
            except Exception as exc:
                obs.failures[sid] = type(exc).__name__
                obs.release_claim(sid, event)
                _LOG.exception("Shell observation preparation failed for session %s", sid)
        if not members:
            return
        offer = obs.owner.sessions[members[0][0].session_id]["resident_observation"]
        try:
            header = _HEADER + (_WATCH if watch else "") + (_EXTEND if extend else "")
            if stop_hints:
                header += STOP_HINT + "\n"
            # One claim and one wake. Never flatten independently budgeted sessions.
            items[0] = items[0]._replace(prefix=header + items[0].prefix)
            if await offer(items) != 1:
                raise RuntimeError("observation was not confirmed")
        except Exception as exc:
            for event, _ in members:
                if obs.pending.get(event.session_id) is event:
                    obs.failures[event.session_id] = type(exc).__name__
            _LOG.error("Shell observation retained (%s)", type(exc).__name__)
            return
        for session in stop_hints:
            session["stop_hint_sent"] = True
        for event, failed in members:
            sid = event.session_id
            if failed:
                if obs.pending.get(sid) is event:
                    obs.report_failure(event)
                continue
            # A manual read can settle this identity during the Portal round trip.
            if obs.claims.get(sid, (None, None))[1] is event:
                obs.commit_event(event)
                obs.acknowledge(event)
    finally:
        for event, _ in members:
            obs.release_claim(event.session_id, event)


async def observe(owner, window):
    obs = owner.observations
    loop = asyncio.get_running_loop()
    windows = {}
    while not owner.closed and not obs.closed:
        obs.collect()
        now = loop.time()
        batch = next_batch(obs, window, windows)
        if batch and batch[0] <= now:
            _, route, rows = batch
            del windows[route]
            await deliver(obs, rows, now)
            continue
        # park_or_ready would spin on a ready member waiting for its window.
        waiter = loop.create_future()
        obs.waiters.add(waiter)
        try:
            if batch:
                await asyncio.wait({waiter}, timeout=batch[0] - now)
            else:
                await waiter
        finally:
            obs.waiters.discard(waiter)
            waiter.cancel()
