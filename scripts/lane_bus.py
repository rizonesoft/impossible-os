#!/usr/bin/env python3
"""Direct local inter-lane coordination bus and atomic lease manager for Impossible OS.

State lives in `$XDG_STATE_HOME/impossible-os/lanes/bus/` (separate from top-level `<lane>.json`
liveness records owned by `scripts/lanes.py` and separate from cross-repo Heliograph).

Commands:
    status [--json]
    beat <lane> --pid P [--task T] [--status S] [--branch B]
    claim-next <lane> [--repo-root R] [--candidates-json F] [--paths p1,p2]
    assign <lane> --todo PATH --section N --paths p1,p2 [--base-sha SHA] [--notes TEXT]
    expand-lease <lane> --paths p1,p2
    handoff <lane> --base SHA --head SHA --summary TEXT [--astra-receipts p1,p2] [--checks TEXT] [--ecosystem-request JSON]
    poll <lane> [--ack] [--json]
    hook-inbox <lane>
    integrate-begin <handoff_id>
    integrate-done <handoff_id> --main-sha SHA [--note TEXT]
    integrate-reject <handoff_id> --stage STAGE --reason TEXT [--artifact PATH]
    ecosystem-list [--json]
    ecosystem-resolve <req_id> --resolution TEXT
    release <lane> [--force]
    reap-stale [--apply]
"""
from __future__ import annotations

import argparse
import bisect
import codecs
import collections
import contextlib
import fcntl
import errno
import hashlib
import importlib.util
import functools
import itertools
import json
import math
import os
import posixpath
import re
import signal
import select
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path
from typing import NamedTuple

HERE = Path(__file__).resolve().parent


def _load_lanes():
    spec = importlib.util.spec_from_file_location("lanes", HERE / "lanes.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _load_review_pin():
    pin_path = HERE / "review_pin.py"
    if not pin_path.is_file():
        return None
    spec = importlib.util.spec_from_file_location("review_pin_bus", pin_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod



@functools.lru_cache(maxsize=1)
@functools.lru_cache(maxsize=1)
def _todo_fence():
    """scripts/todo_fence.py, loaded once per process."""
    return _load_todo_fence()


def _load_todo_fence():
    """scripts/todo_fence.py by path, as this script loads its other siblings (a pin narrowed to files reads their
    successors the way the todo tools do)."""
    spec = importlib.util.spec_from_file_location("todo_fence_bus", HERE / "todo_fence.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _load_review_scope():
    path = HERE / "review_scope.py"
    if not path.is_file():
        return None
    spec = importlib.util.spec_from_file_location("review_scope_bus", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def receipt_counted_level(final_resp: str, parsed_highest: str, rec: dict, is_plan: bool) -> tuple[str, str]:
    """The level a receipt's transcript counts, recomputed the way codex-dispatch.sh counted it, or ("", why).

    A scoped pass records the reviewer's own HIGHEST as declared_highest and the counted level as highest:
    outside the kernel and boot tier a finding in settled code counts only as a P1 (scripts/review_scope.py).
    Reading the declared level as the verdict refused every worker handoff whose last round listed P2s the
    reviewer placed in settled code (lane-3, 2026-12-02, the input-system section)."""
    declared = str(rec.get("declared_highest") or "").strip()
    if is_plan or not declared:
        return parsed_highest, ""
    if parsed_highest != declared:
        return "", f"transcript declared HIGHEST: {parsed_highest!r}, receipt records {declared!r}"
    scope = _load_review_scope()
    if scope is None:
        return "", f"cannot recount a scoped pass without {HERE / 'review_scope.py'}"
    counted = scope.counted_level(final_resp, declared, bool(rec.get("deep")))
    if not counted:
        return "", "transcript has a missing, conflicting or contradictory SCOPED-HIGHEST line"
    return counted, ""

lanes = _load_lanes()

SCHEMA_VERSION = 1
WAIT_OFFLINE_EXIT = 3
def _plan_deadline() -> float:
    """LANE_BUS_PLAN_DEADLINE_S, a finite number of seconds above 0 (default 30); a bad value falls back to
    the default rather than breaking every bus command at import."""
    try:
        val = float(os.environ.get("LANE_BUS_PLAN_DEADLINE_S") or 30)
    except ValueError:
        return 30.0
    return val if math.isfinite(val) and val > 0 else 30.0


PLAN_DEADLINE_S = _plan_deadline()
PLAN_CLEANUP_S = 5.0
SEC_SIGN = "\u00a7"
# The passes codex-dispatch.sh still runs after a section's rounds reach the cap.
CLOSING_KINDS = ("performance", "completion", "reconciliation")
PASS_KINDS_ALL = ("plan", "round") + CLOSING_KINDS
CLEAN_WORKTREE = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
KNOWN_CODE_PREFIXES = (
    "src/",
    "include/",
    "user/",
    "tools/",
    "scripts/",
    "docs/",
    "resources/",
    "tests/",
    ".github/",
    ".claude/",
    ".agents/",
    ".githooks/",
)


class BusError(RuntimeError):
    """Refusal from the lane bus with a concrete repair hint."""


class ReadError(BusError):
    """Git could not read what a check needed (a missing object, a damaged tree, a failed read). It is no
    evidence about the change: a caller judging survival or rollback treats it as undecided."""


class BusRetry(BusError):
    """Nothing was written and the same call can succeed later: a held review lock, bus contention, a pass
    of main still running, or the handoff changing under the call."""
    code = 75


class BusManifestDamage(BusError):
    """Main's manifest has a damaged line that may be this section's; the runner repairs it in the primary."""
    code = 65


class BusChainRefused(BusError):
    """The handoff's review chain does not transfer to the integrated code; main reviews the section."""
    code = 66


class BusStaleAttempt(BusError):
    """The call was made for an attempt that is no longer the handoff's current one (another attempt began,
    or this one was archived): nothing was written, and retrying the same call cannot succeed."""
    code = 67


def _refuse_archived(handoff: dict, hid: str, attempt: str | None) -> None:
    """A call naming an attempt the handoff archived (requeued, deferred or replaced) is stale, whatever
    state the handoff is in now: checked before any state check, so the class never depends on timing."""
    if attempt and attempt != handoff.get("attempt") and attempt in {
            str(a.get("attempt")) for a in handoff.get("attempts") or []}:
        raise BusStaleAttempt(f"attempt {attempt!r} of handoff {hid} was archived; begin a new attempt id")


def _same_attempt(now: dict, snap: dict, hid: str) -> None:
    """At a verb's final lock: the handoff is still on the attempt it was read on, else the call is stale."""
    if (now.get("attempt"), now.get("attempt_tree")) != (snap.get("attempt"), snap.get("attempt_tree")):
        raise BusStaleAttempt(f"handoff {hid} began another attempt ({snap.get('attempt')!r} -> "
                              f"{now.get('attempt')!r}) during the call; nothing was written")


def _bind_terminal(handoff: dict, hid: str, attempt: str | None, tree: Path | None) -> None:
    """At the first read of rollback-begin, done or reject: the call names the attempt it was decided for, so a
    call delivered after a successor began is stale (67), whatever it would find. The runner's own attempts
    keep the form without `--attempt`; the integrator's need `--attempt` and `--tree`."""
    _refuse_archived(handoff, hid, attempt)
    if handoff.get("state") in ("integrating", "rolling-back") or handoff.get("attempt_tree"):
        # An attempt in flight, or one the integrator ended whose landing or rejection is still being finished.
        if attempt and handoff.get("attempt") == attempt and handoff.get("attempt_tree") and tree is None:
            raise BusError(f"attempt {attempt!r} of handoff {hid} is the integrator's: name its --tree")
        _bind_attempt(handoff, hid, attempt, tree)
    elif attempt and handoff.get("attempt") != attempt:
        raise BusStaleAttempt(f"handoff {hid} is on attempt {handoff.get('attempt')!r}, not {attempt!r}")


def _stale_before(hid: str, attempt: str | None, snap: dict | None = None) -> None:
    """Under the bus lock, BusStaleAttempt when the call's attempt was archived or the handoff is on another
    attempt (than `snap`'s, or than `attempt`): a verb runs this before reporting any other refusal, so a call
    delivered after its attempt ended always reads stale (67), whatever else went wrong for it."""
    with lanes.bus_lock():
        handoff = _load_handoffs()["handoffs"].get(hid)
    if not handoff:
        return
    _refuse_archived(handoff, hid, attempt)
    if snap is not None:
        _same_attempt(handoff, snap, hid)
    elif attempt and handoff.get("attempt") != attempt:
        raise BusStaleAttempt(f"handoff {hid} is on attempt {handoff.get('attempt')!r}, not {attempt!r}")


@contextlib.contextmanager
def _stale_first(hid: str, attempt: str | None, snap: dict | None = None):
    """Any BusError or git timeout inside is reported as stale when the call's attempt has ended meanwhile; for
    a current attempt it propagates unchanged."""
    try:
        yield
    except BusStaleAttempt:
        raise
    except (BusError, subprocess.TimeoutExpired, OSError):
        _stale_before(hid, attempt, snap)
        raise


def _terminal_tree(repo_root: Path, args: argparse.Namespace) -> Path | None:
    tree = getattr(args, "tree", None)
    if tree and not getattr(args, "attempt", None):
        raise BusError("--tree needs --attempt")
    if not tree:
        return None
    with _stale_first(args.handoff_id, args.attempt):   # a retired checkout of an ended attempt is stale
        return _candidate_tree(repo_root, tree)


def _refuse_pending_requeue(handoff: dict, hid: str) -> None:
    """A requeue or deferral whose intent is on the handoff owns it until it finishes: no other verb writes
    the handoff meanwhile, so the reaper can always finish the intent without undoing anything."""
    if handoff.get("requeue_intent"):
        raise BusRetry(f"handoff {hid} is being requeued; run reap-stale --apply first")


INTEGRATOR_MARKER = "integrator-owned"   # in the integrator worktree's private git dir (integrate.py writes it)


def _now() -> float:
    return time.time()


# An integrator attempt id: what integrate-begin accepts and every recovery reader may take as evidence that
# an attempt owns a handoff (scripts/overnight/integrate.py reads the same pattern).
ATTEMPT_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._:-]{0,127}")


def _bus_root() -> Path:
    d = lanes.bus_dir()
    d.mkdir(parents=True, exist_ok=True)
    return d


def _atomic_write_bytes(path: Path, raw: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    try:
        with open(tmp, "wb") as fh:
            fh.write(raw)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp, path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def _atomic_write_json(path: Path, data: dict) -> None:
    raw = (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")
    _atomic_write_bytes(path, raw)


_ORIG_ATOMIC_WRITE_JSON = _atomic_write_json
_ORIG_PATH_READ_TEXT = Path.read_text


def _check_claims_capacity(claims_data: dict) -> bytes:
    raw = (json.dumps(claims_data, indent=2, sort_keys=True) + "\n").encode("utf-8")
    claims = claims_data.get("claims") if isinstance(claims_data, dict) else None
    pending_notifies = (
        sum(
            1 for c in claims.values()
            if isinstance(c, dict) and "assign_notified_at" in c and c["assign_notified_at"] is None
        )
        if isinstance(claims, dict) else 0
    )
    if len(raw) + pending_notifies * 64 > lanes.CLAIMS_MAX:
        raise BusError(f"bus/claims.json would exceed {lanes.CLAIMS_MAX} bytes; release old claims first")
    return raw


def _write_claims_checked(claims_data: dict, *, encoded: bytes | None = None) -> None:
    raw = encoded if encoded is not None else _check_claims_capacity(claims_data)
    if _atomic_write_json is _ORIG_ATOMIC_WRITE_JSON:
        _atomic_write_bytes(_claims_path(), raw)
    else:
        _atomic_write_json(_claims_path(), claims_data)


def _read_json(path: Path, default: dict) -> dict:
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    except FileNotFoundError:
        return json.loads(json.dumps(default))
    except OSError as exc:
        raise BusError(f"cannot read {path.name}: {exc}") from exc
    with open(fd, "rb") as fh:
        raw = fh.read()
    try:
        data = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        raise BusError(f"corrupt bus state file {path.name}: {exc}") from exc
    if not isinstance(data, dict):
        raise BusError(f"invalid bus state file {path.name}: expected JSON object")
    return data


def _claims_path() -> Path:
    return _bus_root() / "claims.json"


def _handoffs_path() -> Path:
    return _bus_root() / "handoffs.json"


def _ecosystem_path() -> Path:
    return _bus_root() / "ecosystem.json"


def _main_record_path() -> Path:
    return _bus_root() / "main.json"


def _messages_path(lane: str) -> Path:
    d = _bus_root() / "messages"
    d.mkdir(parents=True, exist_ok=True)
    return d / f"{lane}.jsonl"


def _load_claims() -> dict:
    return _read_json(_claims_path(), {"version": SCHEMA_VERSION, "claims": {}})


def _load_handoffs() -> dict:
    return _read_json(_handoffs_path(), {"version": SCHEMA_VERSION, "handoffs": {}})


def _load_ecosystem() -> dict:
    return _read_json(_ecosystem_path(), {"version": SCHEMA_VERSION, "requests": []})


def _load_map(repo_root: Path) -> dict:
    return lanes.working_map(repo_root)


def _check_lane(lane_map: dict, lane: str) -> dict:
    if lane not in lane_map["lanes"]:
        raise BusError(f"unknown lane {lane!r}; expected one of {sorted(lane_map['lanes'])}")
    return lane_map["lanes"][lane]


def _validate_paths(paths: list[str], *, allow_orchestrator: bool = False) -> list[str]:
    seen: set[str] = set()
    clean: list[str] = []
    for raw in paths:
        p = raw.strip()
        if not p:
            continue
        if not lanes._canonical(p) or len(p) > lanes.ENTRY_MAX or p.count("/") > lanes.DEPTH_MAX:
            raise BusError(f"invalid repository path {p!r}")
        if not allow_orchestrator and lanes.covers_orchestrator_only(p):
            raise BusError(f"path {p!r} belongs exclusively to the orchestrator (main)")
        if p not in seen:
            seen.add(p)
            clean.append(p)
    return _collapse_paths(clean)


def _refuse_claude_routed(lane_map: dict, paths: list[str], is_main: bool) -> str | None:
    """Why a worker may not hold `paths` because one is lifecycle code routed to the Claude Orchestrator
    ([routing] claude in .conclave/lanes.toml), or None. main may hold them."""
    if is_main:
        return None
    for p in paths:
        entry = lanes.routed_to_claude(lane_map, p)
        if entry is not None:
            return (f"path {p!r} holds lifecycle code routed to the Claude Orchestrator ({entry!r} in "
                    "[routing] claude); main takes it")
    return None


def _collapse_paths(paths: list[str]) -> list[str]:
    """Drop child entries covered by a parent entry in the same list, preserving canonical sorted order (O(n * depth))."""
    ordered = sorted(set(paths), key=lambda s: (s.count("/"), len(s), s))
    kept_dirs: set[str] = set()
    kept: list[str] = []
    for p in ordered:
        covered = False
        idx = p.find("/")
        while idx != -1:
            if p[:idx + 1] in kept_dirs:
                covered = True
                break
            idx = p.find("/", idx + 1)
        if covered:
            continue
        kept.append(p)
        if p.endswith("/"):
            kept_dirs.add(p)
    return sorted(kept)


def _entries_overlap(a: str, b: str) -> bool:
    if a == b:
        return True
    if lanes._covers(a, b) or lanes._covers(b, a):
        return True
    if not a.endswith("/") and b.startswith(a + "/"):
        return True
    if not b.endswith("/") and a.startswith(b + "/"):
        return True
    return False


def _lists_overlap(a_list: list[str], b_list: list[str]) -> bool:
    """Symmetric ancestor/exact overlap between two path lists in O((|a| + |b|) * depth)."""
    if not a_list or not b_list:
        return False
    b_norm: set[str] = set()
    b_ancestors: set[str] = set()
    for b in b_list:
        bn = b.rstrip("/")
        if not bn:
            continue
        b_norm.add(bn)
        idx = bn.find("/")
        while idx != -1:
            b_ancestors.add(bn[:idx])
            idx = bn.find("/", idx + 1)
    for a in a_list:
        an = a.rstrip("/")
        if not an:
            continue
        if an in b_norm or an in b_ancestors:
            return True
        idx = an.find("/")
        while idx != -1:
            if an[:idx] in b_norm:
                return True
            idx = an.find("/", idx + 1)
    return False


def _orchestrator_state(lane_map: dict, now: float | None = None) -> tuple[str, dict | None]:
    path = _main_record_path()
    try:
        raw = lanes._read_record(path)
    except FileNotFoundError:
        return lanes.OFF, None
    except OSError:
        return lanes.DAMAGED, None
    try:
        rec = json.loads(raw)
        pid, beat_ts = rec["pid"], rec["heartbeat"]
        ok = (isinstance(rec, dict) and rec.get("lane") == lanes.MAIN and lanes._pid_ok(pid)
              and isinstance(beat_ts, (int, float)) and not isinstance(beat_ts, bool) and math.isfinite(beat_ts))
    except (ValueError, KeyError, TypeError, OverflowError, RecursionError):
        return lanes.DAMAGED, None
    if not ok:
        return lanes.DAMAGED, None
    now = _now() if now is None else now
    if now - beat_ts > lane_map["stale_secs"] or not lanes._pid_exists(pid):
        return lanes.OFF, rec
    return lanes.LIVE, rec


def _post_message(to_lane: str, from_lane: str, kind: str, payload: dict, *, event_id: str | None = None) -> dict:
    msg = {
        "id": uuid.uuid4().hex[:12],
        "from": from_lane,
        "to": to_lane,
        "kind": kind,
        "payload": payload,
        "created_at": _now(),
        "acked": False,
    }
    if event_id:
        msg["event_id"] = event_id
    path = _messages_path(to_lane)
    needs_nl = False
    if path.exists() and path.stat().st_size > 0:
        with open(path, "rb") as rf:
            rf.seek(-1, os.SEEK_END)
            needs_nl = rf.read(1) != b"\n"
    with open(path, "a", encoding="utf-8") as fh:
        if needs_nl:
            fh.write("\n")
        fh.write(json.dumps(msg, sort_keys=True) + "\n")
        fh.flush()
        os.fsync(fh.fileno())
    return msg


def _handoff_payload(ho: dict) -> dict:
    """The handoff event main's inbox gets for a ready handoff (sent once, by event id)."""
    return {"handoff_id": ho["handoff_id"], "todo_file": ho["todo_file"], "section": ho["section"],
            "branch": ho.get("branch"), "base_sha": ho.get("base_sha"), "head_sha": ho.get("head_sha"),
            "summary": ho.get("summary"), "ecosystem_requests": ho.get("ecosystem_requests") or []}


def _post_message_once(to_lane: str, from_lane: str, kind: str, payload: dict, *, event_id: str) -> dict:
    path = _messages_path(to_lane)
    if path.exists():
        for ln in path.read_text(encoding="utf-8").splitlines():
            s = ln.strip()
            if not s:
                continue
            try:
                obj = json.loads(s)
            except ValueError:
                continue
            if obj.get("event_id") == event_id:
                return obj
    return _post_message(to_lane, from_lane, kind, payload, event_id=event_id)


def _ack_message_ids(lane: str, msg_ids: set[str]) -> int:
    if not msg_ids:
        return 0
    path = _messages_path(lane)
    if not path.exists():
        return 0
    lines = path.read_text(encoding="utf-8").splitlines()
    all_msgs: list[dict] = []
    acked_count = 0
    for ln in lines:
        s = ln.strip()
        if not s:
            continue
        try:
            obj = json.loads(s)
        except ValueError:
            continue
        if isinstance(obj, dict) and str(obj.get("id") or "") in msg_ids and not obj.get("acked"):
            obj["acked"] = True
            acked_count += 1
        all_msgs.append(obj)
    if acked_count:
        tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
        content = "".join(json.dumps(m, sort_keys=True) + "\n" for m in all_msgs)
        tmp.write_text(content, encoding="utf-8")
        os.replace(tmp, path)
    return acked_count


def _read_messages(lane: str, *, ack: bool = False) -> list[dict]:
    path = _messages_path(lane)
    if not path.exists():
        return []
    lines = path.read_text(encoding="utf-8").splitlines()
    all_msgs: list[dict] = []
    unread: list[dict] = []
    for ln in lines:
        s = ln.strip()
        if not s:
            continue
        try:
            obj = json.loads(s)
        except ValueError:
            continue
        all_msgs.append(obj)
        if not obj.get("acked"):
            unread.append(obj)
    if ack and unread:
        for obj in all_msgs:
            obj["acked"] = True
        tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
        content = "".join(json.dumps(m, sort_keys=True) + "\n" for m in all_msgs)
        tmp.write_text(content, encoding="utf-8")
        os.replace(tmp, path)
    return unread


_GIT_DEADLINE: list[float | None] = [None]   # a caller's time.monotonic() deadline for every git call (or None)


@contextlib.contextmanager
def git_deadline(deadline: float | None):
    """Every bus git call inside gets only the time left before `deadline` (the tighter one when nested), and
    one that would start after it raises subprocess.TimeoutExpired: the integrator's report bounds its whole
    landing scan with one clock this way."""
    prev = _GIT_DEADLINE[0]
    if deadline is not None:
        _GIT_DEADLINE[0] = deadline if prev is None else min(prev, deadline)
    try:
        yield
    finally:
        _GIT_DEADLINE[0] = prev


def _git_timeout(limit: float = 15) -> float:
    """The timeout for one git process: `limit`, cut to what `git_deadline` leaves; none starts after it."""
    deadline = _GIT_DEADLINE[0]
    if deadline is None:
        return limit
    rest = deadline - time.monotonic()
    if rest <= 0:
        raise subprocess.TimeoutExpired(["git"], 0)
    return min(limit, rest)


def _git_output(repo_root: Path, *args: str) -> str:
    res = subprocess.run(
        ["git", "-C", str(repo_root), *args],
        capture_output=True, text=True, timeout=_git_timeout(),
    )
    if res.returncode != 0:
        raise ReadError(f"git {' '.join(args)} failed: {res.stderr.strip() or res.stdout.strip()}")
    return res.stdout.strip()


def _clean_index_name(repo_root: Path, commit: str) -> str:
    """The name review_candidate.launch() gives an index that holds exactly `commit`'s tree: "staged-" and the
    sha256 of what `git ls-files -s -z` prints for it. A round receipt records that name, never a tree id, so a
    handoff compares against this (lane-1, 2026-12-01: every clean handoff was refused on a tree id)."""
    raw = _git_bytes(repo_root, "ls-tree", "-r", "-z", "--full-tree", commit)
    entries = []
    for entry in raw.split(b"\0"):
        if entry:
            meta, path = entry.split(b"\t", 1)
            mode, _kind, obj = meta.split(b" ")
            entries.append((path, mode, obj))
    entries.sort(key=lambda e: e[0])
    h = hashlib.sha256()
    for path, mode, obj in entries:
        h.update(mode + b" " + obj + b" 0\t" + path + b"\0")
    return "staged-" + h.hexdigest()


def _git_bytes(repo_root: Path, *args: str, timeout: float = 15, input: bytes | None = None) -> bytes:
    res = subprocess.run(
        ["git", "-C", str(repo_root), *args],
        capture_output=True, timeout=_git_timeout(timeout), input=input,
    )
    if res.returncode != 0:
        err = res.stderr.decode(errors="replace").strip() or res.stdout.decode(errors="replace").strip()
        raise ReadError(f"git {' '.join(args)} failed: {err}")
    return res.stdout


def _git_ok(repo_root: Path, *args: str) -> bool:
    res = subprocess.run(
        ["git", "-C", str(repo_root), *args],
        capture_output=True, timeout=_git_timeout(),
    )
    return res.returncode == 0


def _worker_path(raw: str, git_tree: Path, review_pin) -> str:
    """A path a worker's receipt records, as it is now in the worker's own checkout: a relative one under it,
    an absolute one from before the checkout moved resolved in its reviews directory (review_pin.resolve_log,
    the module the caller already loaded)."""
    if not Path(raw).is_absolute():
        return str((git_tree / raw).resolve())
    return review_pin.resolve_log(raw, git_tree, prefer=True)


def _worker_paths(receipt: dict, git_tree: Path, review_pin) -> dict:
    """A copy of a worker's receipt whose transcript and broker log name where they are now."""
    line = dict(receipt)
    line.pop("_manifest_root", None)
    for key in ("logFile", "parent_log"):
        raw = str(line.get(key) or "").strip()
        if raw:
            line[key] = _worker_path(raw, git_tree, review_pin)
    return line


def _git_try(repo_root: Path, *args: str) -> str | None:
    """A git query with a yes-or-no exit: its output on exit 0, None on exit 1 (git's "no", as merge-base with
    no common ancestor gives), and BusError on any other exit or a timeout, which is never a negative answer."""
    timeout = _git_timeout()               # past the caller's deadline: its TimeoutExpired, not a retry hint
    try:
        res = subprocess.run(["git", "-C", str(repo_root), *args], capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise BusError(f"git {args[0]} could not be run ({type(exc).__name__}); try again") from exc
    if res.returncode == 0:
        return res.stdout.strip()
    if res.returncode == 1 and not res.stderr.strip():
        return None
    raise BusError(f"git {' '.join(args)} could not be read (git exit {res.returncode}: "
                   f"{res.stderr.strip()[-200:]}); try again")


def _is_ancestor(repo_root: Path, ancestor: str, descendant: str) -> bool:
    """Whether `ancestor` is on `descendant`'s history, read strictly: a commit this repository does not hold
    is no descendant, and any other failure (git exiting 128, a timeout) raises rather than reading as "no",
    where "no" lets an import proceed (section 18 of the lanes-and-integration TODO)."""
    def _run(*args: str) -> tuple[int, str]:
        timeout = _git_timeout()
        try:
            r = subprocess.run(["git", "-C", str(repo_root), *args], capture_output=True, timeout=timeout)
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise BusError(f"git {args[0]} could not be run ({type(exc).__name__}); try again") from exc
        return r.returncode, r.stderr.decode("utf-8", "replace").strip()

    def _unread(rc: int, err: str) -> BusError:
        return BusError(f"whether {ancestor[:12]} is on {descendant[:12]}'s history could not be read (git exit "
                        f"{rc}{': ' + err.splitlines()[-1] if err else ''}); try again")
    held, err = _run("rev-parse", "--quiet", "--verify", f"{descendant}^{{commit}}")
    if held == 1 and not err:
        return False                                # cleanly not here (an object store error says so on stderr)
    if held != 0:
        raise _unread(held, err)
    rc, err = _run("merge-base", "--is-ancestor", ancestor, descendant)
    if rc not in (0, 1):
        raise _unread(rc, err)
    return rc == 0


def _cwd_lane_in_repo(repo_root: Path, lane_map: dict) -> str | None:
    cwd = Path.cwd().resolve()
    try:
        common_cwd = lanes._rev_path(cwd, "--path-format=absolute", "--git-common-dir").resolve()
    except lanes.LaneError:
        return None
    common_repo = lanes._rev_path(repo_root, "--path-format=absolute", "--git-common-dir").resolve()
    if common_cwd != common_repo:
        return None
    top = lanes._rev_path(cwd, "--show-toplevel")
    return lanes.committer(lane_map, top)


def _assert_repo_bus_owner(repo_root: Path) -> None:
    if not (repo_root / ".git").exists():
        raise BusError(f"bus mutation requires a valid git checkout ({repo_root})")
    common_repo = str(lanes._rev_path(repo_root, "--path-format=absolute", "--git-common-dir").resolve())
    meta_path = lanes.bus_dir() / "repo.json"
    with lanes.bus_lock():
        if meta_path.exists():
            try:
                data = json.loads(meta_path.read_text(encoding="utf-8"))
            except (OSError, ValueError) as exc:
                raise BusError(f"bus owner file {meta_path} is unreadable: {exc}") from exc
            if not isinstance(data, dict):
                raise BusError(f"bus owner file {meta_path} must be a JSON object")
            owner_common = str(data.get("common_dir") or "").strip()
            if not owner_common:
                raise BusError(f"bus owner file {meta_path} has empty common_dir")
            if owner_common != common_repo:
                raise BusError(
                    f"bus state under {lanes.bus_dir()} is bound to repository {owner_common}, refusing caller in {common_repo}"
                )
        else:
            _atomic_write_json(meta_path, {
                "common_dir": common_repo,
                "repo_root": str(repo_root.resolve()),
                "bound_at": _now(),
            })


def _assert_orchestrator_caller(repo_root: Path, lane_map: dict) -> None:
    ident = lanes.caller_identity()
    env_role = str(ident["role"])
    env_lane = str(ident["lane"])
    if env_role == "worker" or (env_lane and env_lane != lanes.MAIN):
        raise BusError(f"orchestrator operation refused for lane {env_lane or env_role}")
    cwd_lane = _cwd_lane_in_repo(repo_root, lane_map)
    if cwd_lane != lanes.MAIN:
        if cwd_lane:
            raise BusError(f"orchestrator operation cannot be invoked from worker worktree ({cwd_lane})")
        raise BusError("orchestrator operation cannot be invoked from unidentified directory")
    _assert_repo_bus_owner(repo_root)


_MECHANICS_ALIASES = frozenset({"lane-10", "mechanics"})


def _mechanics_registry_entry(repo_root: Path) -> dict | None:
    """Return the .conclave/registry.toml entry for the mechanics session (number 10), or None."""
    primary = _primary_root(repo_root)
    reg_path = primary / ".conclave" / "registry.toml"
    if not reg_path.is_file():
        return None
    scripts_dir = str(Path(__file__).resolve().parent)
    if scripts_dir not in sys.path:
        sys.path.insert(0, scripts_dir)
    import lane_registry                              # noqa: PLC0415
    try:
        entries = lane_registry.parse_registry(lane_registry._read_registry(primary))
    except (OSError, UnicodeDecodeError, lane_registry.RegistryError):
        return None
    return next(
        (e for e in entries if e.get("kind") == "session" and (e.get("number") == 10 or e.get("name") == "mechanics")),
        None,
    )


def _canonical_message_lane(repo_root: Path, lane: str) -> str | None:
    """Return 'lane-10' when LANE names the registered mechanics session ('lane-10' or 'mechanics'), else None."""
    if lane not in _MECHANICS_ALIASES:
        return None
    if _mechanics_registry_entry(repo_root) is not None or lane == "lane-10":
        return "lane-10"
    return None


def _assert_mechanics_caller(repo_root: Path, lane_map: dict) -> None:
    """Verify the caller is either the mechanics session checkout or the orchestrator (main)."""
    ident = lanes.caller_identity()
    env_role = str(ident["role"])
    env_lane = str(ident["lane"])
    if env_role == "worker" and env_lane not in _MECHANICS_ALIASES:
        raise BusError(f"mechanics session operation refused for worker lane {env_lane or env_role}")
    if env_lane and env_lane not in (lanes.MAIN, *_MECHANICS_ALIASES):
        raise BusError(f"lane {env_lane} cannot act on behalf of the mechanics session (lane-10)")
    cwd_top = lanes._rev_path(Path.cwd().resolve(), "--show-toplevel").resolve()
    entry = _mechanics_registry_entry(repo_root)
    expected_repo = (
        (_primary_root(repo_root) / str(entry["repository"])).resolve()
        if isinstance(entry, dict) and entry.get("repository")
        else None
    )
    cwd_lane = _cwd_lane_in_repo(repo_root, lane_map)
    if cwd_lane == lanes.MAIN or (expected_repo is not None and cwd_top == expected_repo):
        _assert_repo_bus_owner(repo_root)
        return
    raise BusError(
        f"mechanics session operation must run from its checkout ({expected_repo or 'impossible-os-mechanics'}) "
        f"or main, not {cwd_top}"
    )


def _manual_registry_entry(repo_root: Path, lane: str) -> dict | None:
    """Return the .conclave/registry.toml entry if LANE is a registered manual lane (lane-17..lane-19), else None."""
    if lane not in lanes.MANUAL_LANE_NAMES:
        return None
    primary = _primary_root(repo_root)
    reg_path = primary / ".conclave" / "registry.toml"
    if not reg_path.is_file():
        return None
    scripts_dir = str(Path(__file__).resolve().parent)
    if scripts_dir not in sys.path:
        sys.path.insert(0, scripts_dir)
    import lane_registry                              # noqa: PLC0415
    try:
        entries = lane_registry.parse_registry(lane_registry._read_registry(primary))
    except (OSError, UnicodeDecodeError, lane_registry.RegistryError):
        return None
    return next((e for e in entries if e.get("name") == lane and e.get("kind") == "manual"), None)


def _assert_manual_caller(repo_root: Path, lane_map: dict, target_lane: str) -> None:
    ident = lanes.caller_identity()
    env_role = str(ident["role"])
    env_lane = str(ident["lane"])
    if env_role == "worker":
        raise BusError(f"manual lane operation for {target_lane} refused under IMPOSSIBLE_OS_LANE_ROLE=worker")
    if env_lane and env_lane not in (lanes.MAIN, target_lane):
        raise BusError(f"lane {env_lane} cannot act on behalf of manual lane {target_lane}")
    cwd_top = lanes._rev_path(Path.cwd().resolve(), "--show-toplevel")
    cwd_common = lanes._rev_path(cwd_top, "--path-format=absolute", "--git-common-dir").resolve()
    repo_common = lanes._rev_path(repo_root, "--path-format=absolute", "--git-common-dir").resolve()
    if cwd_common != repo_common:
        raise BusError(f"manual operation for {target_lane} cannot be invoked from a different repository ({cwd_top})")
    cwd_lane = _cwd_lane_in_repo(repo_root, lane_map)
    cwd_manual = lanes.manual_lane_for_worktree(cwd_top)
    if cwd_lane != lanes.MAIN and cwd_manual != target_lane:
        where = cwd_manual or cwd_lane or "unidentified directory"
        raise BusError(f"manual operation for {target_lane} cannot be invoked from {where}")
    _assert_repo_bus_owner(repo_root)


def _manual_claim_dead(
    claim: dict,
    *,
    probe_cache: dict[tuple[str, str], bool] | None = None,
    probe_deadline: float | None = None,
) -> bool:
    """True only when a manual claim's tmux session is positively absent AND its recorded pid is positively dead.
    Uncertain tmux or process liveness (or an expired aggregate liveness budget) preserves the claim."""
    import lane_registry                              # noqa: PLC0415
    owner = claim.get("owner")
    if not isinstance(owner, str) or not owner:
        return False
    raw_session = claim.get("session")
    if not isinstance(raw_session, str) or lane_registry.SESSION_RE.fullmatch(raw_session) is None:
        return False
    raw_server = claim.get("server", "")
    if not isinstance(raw_server, str) or "\x00" in raw_server or (
        raw_server != ""
        and not raw_server.startswith("/")
        and re.fullmatch(r"-L [A-Za-z0-9_.-]{1,64}", raw_server) is None
    ):
        return False
    pid = claim.get("pid")
    if not lanes._pid_ok(pid) or pid <= 1:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        pass
    except (PermissionError, OverflowError, ValueError, OSError):
        return False
    else:
        return False
    session = raw_session
    sock = lane_registry.socket_of(raw_server)
    sock_timeout_key = ("__socket_timeout__", sock)
    if probe_cache is not None and sock_timeout_key in probe_cache:
        return False
    cache_key = (sock, session)
    if probe_cache is not None and cache_key in probe_cache:
        session_absent = probe_cache[cache_key]
    else:
        probe_timeout = 0.3
        if probe_deadline is not None:
            rem = probe_deadline - time.monotonic()
            if rem <= 0.05:
                if probe_cache is not None:
                    probe_cache[cache_key] = False
                return False
            probe_timeout = min(0.3, rem)
        try:
            r = lanes._tmux(sock, "has-session", "-t", f"={session}", timeout=probe_timeout)
        except ValueError:
            session_absent = False
        else:
            if r.returncode == 124 or "timed out" in (r.stderr or "").lower():
                session_absent = False
                if probe_cache is not None:
                    probe_cache[sock_timeout_key] = False
            else:
                session_absent = r.returncode != 0 and lanes._absent(r)
        if probe_cache is not None:
            probe_cache[cache_key] = session_absent
    return bool(session_absent)


def _assert_worker_caller(repo_root: Path, lane_map: dict, target_lane: str) -> None:
    ident = lanes.caller_identity()
    env_role = str(ident["role"])
    env_lane = str(ident["lane"])
    if env_role == "orchestrator":
        raise BusError("worker operation refused under IMPOSSIBLE_OS_LANE_ROLE=orchestrator")
    if env_lane and env_lane != target_lane:
        raise BusError(f"worker lane {env_lane} cannot act on behalf of {target_lane}")
    cwd_lane = _cwd_lane_in_repo(repo_root, lane_map)
    if cwd_lane not in (lanes.MAIN, target_lane):
        where = cwd_lane or "unidentified directory"
        raise BusError(f"worker operation for {target_lane} cannot be invoked from {where}")
    _assert_repo_bus_owner(repo_root)


def _assert_worker_record_ready(
    lane_map: dict,
    lane: str,
    *,
    leased_paths: list[str] | None = None,
    section: str = "",
    todo_file: str = "",
    status: str = "working",
) -> None:
    if lane == lanes.MAIN:
        return
    st, rec = lanes.read_lane_record(lane_map, lane)
    if st == lanes.DAMAGED:
        raise BusError(f"lane {lane} has a damaged record; inspect or clear it first")
    if leased_paths is not None:
        lcfg = lane_map["lanes"][lane]
        base_pid = rec.get("pid") if isinstance(rec, dict) and lanes._pid_ok(rec.get("pid")) else os.getpid()
        base_task = str(rec.get("task") or f"lane-{lane}") if isinstance(rec, dict) else f"lane-{lane}"
        base_branch = str(rec.get("branch") or lcfg.get("branch") or f"lane/{lane}") if isinstance(rec, dict) else str(lcfg.get("branch") or f"lane/{lane}")
        cand = {
            "lane": lane,
            "pid": base_pid,
            "heartbeat": _now(),
            "task": section or base_task,
            "leased_paths": list(leased_paths),
            "section": section,
            "todo_file": todo_file,
            "status": status,
            "role": str(lcfg.get("role") or "worker"),
            "branch": base_branch,
        }
        if not lanes._valid_record_optional_fields(cand):
            raise BusError(f"lease metadata for {lane} violates record field limits")
        encoded = lanes.encode_record(cand)
        if len(encoded) > lanes.RECORD_MAX:
            raise BusError(f"lease payload for {lane} exceeds {lanes.RECORD_MAX} byte record limit")


def _worktree_path(repo_root: Path, lane_map: dict, lane: str) -> Path:
    rel = lane_map["lanes"][lane]["worktree"]
    return (repo_root / rel).resolve()


def _integrator_holds(claim: dict, handoffs: dict | None) -> bool:
    """Whether the scripted integrator holds this claim's handoff: owner `main`, but an integrator attempt (one in
    its own worktree, `attempt_tree`) still has its paths in flight (the integrator handover)."""
    h = (handoffs or {}).get(str(claim.get("handoff_id") or ""))
    return bool(isinstance(h, dict) and h.get("attempt_tree") and h.get("state") in HANDOFF_ON_MAIN)


def _other_reserved_paths(lane_map: dict, claims_data: dict, exclude_lane: str,
                          handoffs: dict | None = None) -> list[str]:
    """Every path another reservation holds. `handoffs`: main's own claims an integrator attempt holds count as
    another reservation for a main claim."""
    held: list[str] = []
    lane_states = lanes.states(lane_map)
    dyn = lanes.dynamic_leases(lane_map, lane_states)
    for lname, lcfg in lane_map["lanes"].items():
        if lname in (lanes.MAIN, exclude_lane):
            continue
        if lane_states.get(lname) in (lanes.LIVE, lanes.DAMAGED):
            held.extend(lcfg["paths"])
        if lane_states.get(lname) == lanes.LIVE:
            held.extend(dyn.get(lname, []))
    for ckey, c in claims_data.get("claims", {}).items():
        if not isinstance(c, dict):
            continue
        if c.get("state") == "landed" or (c.get("owner") == exclude_lane and not _integrator_holds(c, handoffs)):
            continue
        if "leased_paths" not in c:
            continue
        lp = c["leased_paths"]
        if not lanes._strings(lp):
            raise BusError(f"claims.json contains damaged leased_paths for claim {ckey!r}; inspect or repair bus/claims.json")
        held.extend(lp)
    return held


def _landed_section_missing(repo_root: Path, handoffs: dict, todo_file: str, sec: int) -> dict | None:
    """A landed handoff of this section whose main commit the primary checkout's HEAD does not contain: the
    integrator landed it after this checkout last fast-forwarded (the integrator handover)."""
    for h in handoffs.values():
        if (isinstance(h, dict) and h.get("state") == "landed" and h.get("main_sha")
                and h.get("todo_file") == todo_file and str(h.get("section")) == str(sec)):
            sha = str(h["main_sha"])
            if not (_git_ok(repo_root, "cat-file", "-e", f"{sha}^{{commit}}")
                    and _git_ok(repo_root, "merge-base", "--is-ancestor", sha, "HEAD")):
                return h
    return None


def _sync_worker_record(lane_map: dict, lane: str, *, leased_paths: list[str], section: str,
                        todo_file: str, status: str, task: str | None = None,
                        pid: int | None = None, branch: str | None = None) -> Path:
    if lane == lanes.MAIN:
        raise BusError("worker record sync cannot target main")
    st, old = lanes.read_lane_record(lane_map, lane)
    if st == lanes.DAMAGED:
        raise BusError(f"lane {lane} has a damaged record; inspect or clear it first")
    use_pid = pid or (old["pid"] if old else os.getpid())
    use_task = task if task is not None else (section or f"lane-{lane}")
    lcfg = lane_map["lanes"][lane]
    # Write directly under caller's bus_lock without calling lanes.beat() (which also takes bus_lock).
    if not lanes._pid_ok(use_pid):
        raise BusError(f"invalid pid {use_pid}")
    rec = {
        "lane": lane,
        "pid": use_pid,
        "heartbeat": _now(),
        "task": use_task,
        "leased_paths": list(leased_paths),
        "section": section,
        "todo_file": todo_file,
        "status": status,
        "branch": branch or lcfg.get("branch", f"lane/{lane}"),
        "role": lcfg.get("role", "worker"),
    }
    if not lanes._valid_record_optional_fields(rec):
        raise BusError(f"worker lease record for {lane} contains invalid lease or metadata")
    raw = json.dumps(rec).encode("utf-8")
    if len(raw) > lanes.RECORD_MAX:
        raise BusError(f"worker lease record for {lane} exceeds {lanes.RECORD_MAX} bytes")
    path = lanes.state_dir() / f"{lane}.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{lane}.json.{os.getpid()}.tmp")
    with open(tmp, "wb") as fh:
        fh.write(raw)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, path)
    return path


_SECTIONS: dict[tuple, dict[int, str]] = {}


def _section_index(repo_root: Path, todo_file: str) -> dict[int, str]:
    """Every section of TODO_FILE by number (the first section of each number), read and split once per version of
    the file: the cache is keyed by its identity, modification time and size, so an edit is always read again.
    A file that cannot be stat-ed, is not a regular file, or cannot be read or decoded raises (OSError or
    UnicodeDecodeError): an empty mapping always means the file was read and holds no sections."""
    p = repo_root / todo_file
    st0 = p.stat()
    if not stat.S_ISREG(st0.st_mode):
        raise OSError(f"{todo_file} is not a regular file")
    fd = os.open(p, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise OSError(f"{todo_file} is not a regular file")
        if st.st_size > 4 * 1024 * 1024:
            raise OSError(f"{todo_file} exceeds 4 MiB limit")
        key = (str(p), st.st_ino, st.st_mtime_ns, st.st_size)
        got = _SECTIONS.get(key)
        if got is None:
            if Path.read_text is _ORIG_PATH_READ_TEXT:
                chunks: list[bytes] = []
                total = 0
                while True:
                    buf = os.read(fd, 65536)
                    if not buf:
                        break
                    total += len(buf)
                    if total > 4 * 1024 * 1024:
                        raise OSError(f"{todo_file} exceeds 4 MiB limit")
                    chunks.append(buf)
                text = b"".join(chunks).decode("utf-8")
            else:
                text = p.read_text(encoding="utf-8")
            got = {}
            fence = _todo_fence()
            reason = fence.scan_text(text).unclosed_reason()
            if reason:       # an unfinished fence or comment hides every section after it: no evidence, like a failed read
                raise OSError(f"{todo_file} is not well-formed ({reason})")
            # The roadmap's one section splitter (todo_fence.section_blocks): an indented heading is a section, a
            # heading inside a code fence (an example) is not, exactly as the planner and the todo tools read them.
            for n, _title, lines in fence.section_blocks(text):
                got.setdefault(n, "\n".join(lines))
            if len(_SECTIONS) > 256:
                _SECTIONS.clear()
            _SECTIONS[key] = got
        return got
    finally:
        os.close(fd)


def _section_text(repo_root: Path, todo_file: str, section_n: int) -> str:
    """The section's text, strictly: "" when the file was read and holds no such section, and an OSError or
    UnicodeDecodeError when it could not be read. What a lease is inferred from, never a guess."""
    return _section_index(repo_root, todo_file).get(int(section_n), "")


def _infer_section_text(repo_root: Path, todo_file: str, section_n: int) -> str:
    """The section's text, or "" when it cannot be read: a candidate's descriptive text only. A lease is inferred
    from _section_text and admission decided by _protected_row, both of which refuse on a failed read."""
    try:
        return _section_text(repo_root, todo_file, section_n)
    except (OSError, UnicodeDecodeError):
        return ""


PROTECTED_HANDOFF_ENABLED = True
PROTECTED_EDIT_MAX_BYTES = 512 * 1024
PROTECTED_EDITS_TOTAL_MAX_BYTES = 1024 * 1024
_IMPORT_MARK_RE = re.compile(r"^\*\*Import:\*\*[ \t]*\S+", re.MULTILINE)
_BRAND_CONTRACT_SCRIPT = "scripts/brand_contract.py"
_IMPORTS_LEDGER_PATH = "todo/imports.json"
_BRAND_CONTRACT_PATH = "docs/design/brand-contract.json"
_SHA256_RE = re.compile(r"^[0-9a-f]{64}$")


def _named_orchestrator_paths(todo_file: str, section_text: str) -> list[str]:
    """Every distinct orchestrator-only file a row touches: its TODO file, any path or unique bare file name its
    section names, todo/imports.json when the section carries `**Import:** <name>`, and docs/design/brand-contract.json
    when the section names scripts/brand_contract.py. No existence checks and no path collapsing."""
    found: list[str] = []
    seen: set[str] = set()

    def add(p: str) -> None:
        if p and p not in seen:
            seen.add(p)
            found.append(p)

    if lanes.covers_orchestrator_only(todo_file):
        add(todo_file)
    folder = posixpath.dirname(todo_file)
    by_name = _guarded_by_name(None)
    for w in lanes._paths_named(section_text, folder, bare=True):
        if "/" not in w and w in by_name:
            add(by_name[w])
    for tok in lanes._paths_named(section_text, folder, bare=False):
        tok = tok.strip()
        if tok and lanes._canonical(tok):
            if lanes.covers_orchestrator_only(tok):
                add(tok)
            elif tok == _BRAND_CONTRACT_SCRIPT:
                add(_BRAND_CONTRACT_PATH)
    masked_text = _todo_fence().mask_text(section_text or "")
    if _IMPORT_MARK_RE.search(masked_text):
        add(_IMPORTS_LEDGER_PATH)
    return found


def _names_orchestrator_only(todo_file: str, section_text: str) -> str | None:
    """First orchestrator-only file a row edits, or None."""
    named = _named_orchestrator_paths(todo_file, section_text)
    return named[0] if named else None


def _section_has_non_protected_work(root: Path, todo_file: str, section_text: str) -> bool:
    """Cheaply check whether SECTION_TEXT names at least one non-protected path (other than TODO_FILE) that a worker
    can lease and build, without calling _collapse_paths."""
    folder = posixpath.dirname(todo_file)
    for tok in lanes._paths_named(section_text, folder, bare=False):
        tok = tok.strip()
        if not tok or not lanes._canonical(tok):
            continue
        if len(tok) > lanes.ENTRY_MAX or tok.count("/") > lanes.DEPTH_MAX:
            continue
        if lanes.covers_orchestrator_only(tok):
            continue
        if tok.startswith(("todo/", "../")) or "/../" in tok:
            continue
        stripped = tok.rstrip("/")
        last = stripped.rpartition("/")[2]
        known_code = tok.startswith(KNOWN_CODE_PREFIXES) and (tok.endswith("/") or bool(re.search(r"[._A-Z0-9]", last)))
        if known_code or (root / stripped).exists():
            return True
    return False


def _has_unacked_kind(lane: str, kind: str) -> bool:
    return any(m.get("kind") == kind for m in _read_messages(lane, ack=False))


def _guarded_by_name(lane_map: dict | None) -> dict[str, str]:
    """The file name of each main-only file (orchestrator-only, or routed to Claude) that no other such file
    shares, mapped to its path. A section that names one of these files without its directory still touches it
    (2026-12-08: a section wrote `codex-dispatch.sh` with no directory, a lane claimed it and had to release it)."""
    files = list(lanes.ORCHESTRATOR_ONLY_PATHS) + [e for e in (lane_map or {}).get("claude_paths", ())
                                                    if not e.endswith("/")]
    seen: dict[str, list[str]] = {}
    for f in files:
        seen.setdefault(posixpath.basename(f), []).append(f)
    return {name: paths[0] for name, paths in seen.items() if len(set(paths)) == 1}


def _infer_leased_paths(repo_root: Path, todo_file: str, section_text: str,
                        *, allow_orchestrator: bool = False,
                        allow_protected_handoff: bool | None = None,
                        lane_map: dict | None = None) -> tuple[list[str], str | None]:
    use_handoff = (PROTECTED_HANDOFF_ENABLED if allow_protected_handoff is None else allow_protected_handoff)
    paths: list[str] = []
    if lanes.covers_orchestrator_only(todo_file):
        if allow_orchestrator:
            paths.append(todo_file)
        elif not (use_handoff and lanes.is_handoff_protected(todo_file)):
            return [], f"touches orchestrator-only path {todo_file}"
    else:
        paths.append(todo_file)
    folder = posixpath.dirname(todo_file)
    by_name = _guarded_by_name(lane_map)
    named = [by_name[w] for w in lanes._paths_named(section_text, folder, bare=True) if "/" not in w and w in by_name]
    for tok in [*lanes._paths_named(section_text, folder, bare=False), *named]:
        tok = tok.strip()
        if not tok or not lanes._canonical(tok):
            continue
        if len(tok) > lanes.ENTRY_MAX or tok.count("/") > lanes.DEPTH_MAX:
            continue
        if lanes.covers_orchestrator_only(tok):
            if allow_orchestrator:
                paths.append(tok)
                continue
            if use_handoff and lanes.is_handoff_protected(tok):
                continue
            return [], f"touches orchestrator-only path {tok}"
        if tok.startswith(("todo/", "../")) or "/../" in tok:
            continue
        stripped = tok.rstrip("/")
        exists = (repo_root / stripped).exists()
        last = stripped.rpartition("/")[2]
        known_code = tok.startswith(KNOWN_CODE_PREFIXES) and (tok.endswith("/") or bool(re.search(r"[._A-Z0-9]", last)))
        if exists or known_code:
            paths.append(tok)
    if not paths:
        return [], f"no non-protected paths to lease for {todo_file}"
    return _collapse_paths(paths), None


def _parse_ref(ref: str) -> tuple[str, int] | None:
    m = re.fullmatch(rf"(D\d{{2}}\s+T[0-9A-Za-z]+)\s+{SEC_SIGN}(\d+)", ref.strip())
    if not m:
        return None
    return m.group(1), int(m.group(2))


def _load_candidates_json_hints(candidates_json: Path) -> tuple[list[dict], str]:
    """Parse --candidates-json into validated candidate identities and optional path hints via one bounded
    descriptor-first read, returning (hints, sha256_digest) without opening any live TODO file."""
    raw, digest = _read_todo_entry_bytes(candidates_json)
    if raw is None:
        raise BusError(f"--candidates-json {candidates_json} cannot be read ({digest})")
    try:
        data = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise BusError(f"--candidates-json {candidates_json} is not valid JSON: {exc}") from None
    if not isinstance(data, list):
        raise BusError("--candidates-json must contain a JSON array")
    hints: list[dict] = []
    for idx, item in enumerate(data):
        if not isinstance(item, dict):
            raise BusError(f"--candidates-json[{idx}] must be a JSON object")
        tf = item.get("todo_file")
        if not isinstance(tf, str) or not _todo_file_ok(tf):
            raise BusError(f"--candidates-json[{idx}].todo_file must be a canonical todo/*.md path")
        sec = item.get("section")
        if not isinstance(sec, int) or isinstance(sec, bool) or sec < 1:
            raise BusError(f"--candidates-json[{idx}].section must be a positive integer")
        paths = item.get("paths")
        if paths is not None:
            if not isinstance(paths, list) or not all(isinstance(p, str) for p in paths):
                raise BusError(f"--candidates-json[{idx}].paths must be a JSON array of strings or null")
            bounded: list[str] = []
            for raw_p in paths:
                p = raw_p.strip()
                if not p:
                    continue
                if len(p) > lanes.ENTRY_MAX or p.count("/") > lanes.DEPTH_MAX:
                    raise BusError(f"--candidates-json[{idx}].paths contains an oversized or over-deep path")
                bounded.append(p)
            paths = _collapse_paths(bounded)
            if len(lanes.encode_record({"leased_paths": paths})) > lanes.RECORD_MAX:
                raise BusError(f"--candidates-json[{idx}].paths exceeds {lanes.RECORD_MAX} byte worker record budget")
        hints.append({"todo_file": tf, "section": sec, "paths": paths})
    return hints, digest


def _load_ready_candidates(repo_root: Path, candidates_json: Path | None, *,
                           script_root: Path | None = None) -> list[dict]:
    if candidates_json is not None:
        data = json.loads(candidates_json.read_text(encoding="utf-8"))
        if not isinstance(data, list):
            raise BusError("--candidates-json must contain a JSON array")
        out: list[dict] = []
        for item in data:
            tf = str(item["todo_file"])
            sec = int(item["section"])
            # The section's own text on disk wins: a supplied text can neither invent nor hide a follow-up marker.
            on_disk = (repo_root / tf).is_file()
            text = _infer_section_text(repo_root, tf, sec) if on_disk else str(item.get("text") or "")
            needs = _parse_section_needs(text) if on_disk else list(item.get("needs") or [])
            disk_title = _title_from_section_text(text) if on_disk else ""
            out.append({
                "todo_file": tf,
                "section": sec,
                "title": disk_title or str(item.get("title") or f"{tf} {SEC_SIGN}{sec}"),
                "text": text,
                "needs": needs,
                "paths": item.get("paths"),
            })
        return out
    # The planner and the graph build it starts share one deadline: on expiry the whole group gets TERM
    # (the planner then removes its private cache), and KILL only if it outlasts the grace.
    tool_root = script_root or repo_root
    proc = subprocess.Popen(
        [sys.executable, str(tool_root / "scripts" / "todo-plan.py"), "--next", "0", "--json", "--repo-root", str(repo_root)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        # LIFECYCLE-WAIVER: the planner in its own group so its deadline stops it and its graph build
        # as one; claim-next supervises and reaps it, nothing outlives the claim.
        start_new_session=True,
    )
    try:
        out, err = proc.communicate(timeout=PLAN_DEADLINE_S)
    except subprocess.TimeoutExpired:
        for sig in (signal.SIGTERM, signal.SIGKILL):
            with contextlib.suppress(ProcessLookupError, PermissionError):   # the group already ended
                os.killpg(proc.pid, sig)
            try:
                proc.communicate(timeout=PLAN_CLEANUP_S)
                break
            except subprocess.TimeoutExpired:
                continue
        raise BusError(f"todo-plan.py --next timed out after {PLAN_DEADLINE_S}s and was stopped; retry claim-next") from None
    if proc.returncode != 0:
        raise BusError(f"todo-plan.py --next failed: {err.strip() or out.strip()}")
    rows = json.loads(out or "[]")
    out = []
    for row in rows:
        tf = row.get("file") or ""
        sec = row.get("section")
        if not tf or not isinstance(sec, int):
            continue
        on_disk = (repo_root / tf).is_file()
        text = _infer_section_text(repo_root, tf, sec)
        # Derive Needs and title from the same first-occurrence section block as provenance so duplicate headings never mix.
        needs = _parse_section_needs(text) if on_disk else (
            list(row["needs"]) if "needs" in row else _parse_section_needs(text))
        disk_title = _title_from_section_text(text) if on_disk else ""
        out.append({
            "todo_file": tf,
            "section": sec,
            "title": disk_title or str(row.get("title") or f"{tf} {SEC_SIGN}{sec}"),
            "text": text,
            "needs": needs,
            "paths": None,
        })
    return out


def _load_lane5_pile_ready(repo_root: Path, *, script_root: Path | None = None) -> list[dict]:
    """Load buildable ready review-debt rows from scripts/lane5/pile.py (the live TODO graph, even before
    todo/implementation-plan.md has been synchronized)."""
    tool_root = script_root or repo_root
    pile_script = tool_root / "scripts" / "lane5" / "pile.py"
    if not pile_script.is_file():
        pile_script = Path(__file__).resolve().parent / "lane5" / "pile.py"
    if not pile_script.is_file():
        raise BusError("scripts/lane5/pile.py is missing; cannot establish lane 5 review-debt readiness")
    proc = subprocess.Popen(
        [sys.executable, str(pile_script), "--json", "--repo-root", str(repo_root)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        # LIFECYCLE-WAIVER: bounded subprocess in its own group, matching todo-plan.py --next above.
        start_new_session=True,
    )
    try:
        out, err = proc.communicate(timeout=PLAN_DEADLINE_S)
    except subprocess.TimeoutExpired:
        for sig in (signal.SIGTERM, signal.SIGKILL):
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.killpg(proc.pid, sig)
            try:
                proc.communicate(timeout=PLAN_CLEANUP_S)
                break
            except subprocess.TimeoutExpired:
                continue
        raise BusError(f"lane5/pile.py timed out after {PLAN_DEADLINE_S}s and was stopped; retry") from None
    if proc.returncode != 0:
        raise BusError(f"lane5/pile.py failed: {err.strip() or out.strip()}")
    rows = json.loads(out or "[]")
    result: list[dict] = []
    for row in rows:
        if not row.get("ready"):
            continue
        tf = str(row.get("file") or "")
        sec = row.get("section")
        if not tf or not isinstance(sec, int):
            continue
        text = _infer_section_text(repo_root, tf, sec)
        disk_title = _title_from_section_text(text) if (repo_root / tf).is_file() else ""
        result.append({
            "todo_file": tf,
            "section": sec,
            "title": disk_title or str(row.get("title") or f"{tf} {SEC_SIGN}{sec}"),
            "text": text,
            "needs": _parse_section_needs(text),
            "paths": None,
        })
    return result


def _load_lane5_authoritative_ready(repo_root: Path, *, script_root: Path | None = None) -> list[dict]:
    """Authoritative ready set for lane 5: every buildable review-debt section from the live TODO graph
    (even if implementation-plan.md has not synced yet) plus all planner-ready rows in plan order."""
    auth_ready = _load_ready_candidates(repo_root, None, script_root=script_root)
    pile_ready = _load_lane5_pile_ready(repo_root, script_root=script_root)
    seen = {(c["todo_file"], int(c["section"])) for c in auth_ready}
    extra = [c for c in pile_ready if (c["todo_file"], int(c["section"])) not in seen]
    return extra + auth_ready


_MAX_TODO_SNAP_BYTES = 16 * 1024 * 1024


def _read_todo_entry_bytes(path: Path) -> tuple[bytes | None, str]:
    """Descriptor-first non-blocking reader for TODO corpus entries. Opens with O_NONBLOCK | O_NOFOLLOW,
    validates S_ISREG on the opened fd, and reads bounded bytes from that same fd so concurrent FIFO/symlink
    replacement can never hang inside bus_lock()."""
    fd = -1
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    except OSError as exc:
        if exc.errno == errno.ENOENT:
            return None, "<missing>"
        if exc.errno == errno.ELOOP:
            return None, "<non-regular>"
        return None, "<unreadable>"
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            return None, "<non-regular>"
        chunks: list[bytes] = []
        total = 0
        while True:
            buf = os.read(fd, 65536)
            if not buf:
                break
            total += len(buf)
            if total > _MAX_TODO_SNAP_BYTES:
                return None, "<too-large>"
            chunks.append(buf)
        data = b"".join(chunks)
        return data, hashlib.sha256(data).hexdigest()
    except OSError:
        return None, "<unreadable>"
    finally:
        os.close(fd)


class _SnapCorpus:
    """Immutable snapshot of todo/**/*.md bytes with per-file first-occurrence section index and per-pin
    continuation closure cache so locked admission checks never re-parse files or touch live disk."""
    __slots__ = ("files", "_sections", "pin_files_cache")

    def __init__(self, files: dict[str, bytes]):
        self.files = files
        self._sections: dict[str, dict[int, str]] = {}
        self.pin_files_cache: dict[tuple[str, ...], set[str]] = {}

    def section_text(self, todo_file: str, section: int) -> str:
        idx = self._sections.get(todo_file)
        if idx is None:
            raw = self.files.get(todo_file)
            idx = {}
            if raw is not None:
                for s, _title, body in _todo_fence().section_blocks(raw.decode("utf-8", errors="replace"), unmasked=True):
                    idx.setdefault(int(s), "\n".join(body) if isinstance(body, list) else str(body))
            self._sections[todo_file] = idx
        return idx.get(int(section), "")

    def prewarm_files(self, todo_files: set[str]) -> None:
        for tf in todo_files:
            if tf in self.files and tf not in self._sections:
                self.section_text(tf, 0)


def _load_lane5_snapshot(root: Path, *, candidates_json: Path | None = None,
                         load_ready: bool = True) -> tuple[tuple, set[str] | None, list[dict] | None,
                                                           dict[int, set[tuple[str, int]]] | None,
                                                           _SnapCorpus, list[dict] | None]:
    """Capture one immutable copy of ROOT/todo via descriptor-first bounded reads, hash its exact bytes
    (and optional candidates_json bytes) into snap_sig, and compute lane 5's tracked plan refs, focus rows,
    indexed corpus, and authoritative ready set exclusively from that immutable snapshot."""
    cjson_hints: list[dict] | None = None
    cjson_sig = None
    if candidates_json is not None:
        cjson_hints, cjson_digest = _load_candidates_json_hints(candidates_json)
        cjson_sig = (str(candidates_json), cjson_digest)
    with tempfile.TemporaryDirectory(prefix="lane5-snap-") as tmp:
        snap_dir = Path(tmp)
        todo_dir = root / "todo"
        items: list[tuple[str, str]] = []
        corpus_files: dict[str, bytes] = {}
        bad_entry: tuple[str, str] | None = None
        track_bad = False
        if todo_dir.is_dir():
            for p in sorted(todo_dir.rglob("*.md")):
                rel = p.relative_to(root).as_posix()
                data, digest = _read_todo_entry_bytes(p)
                items.append((rel, digest))
                if data is None:
                    if p.parent == todo_dir and p.name.endswith("-plan.md") and p.name != "implementation-plan.md":
                        track_bad = True
                    elif bad_entry is None:
                        bad_entry = (rel, digest)
                    continue
                corpus_files[rel] = data
                dst = snap_dir / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
        if (root / "scripts").is_dir():
            os.symlink((root / "scripts").resolve(), snap_dir / "scripts")
        snap_sig = (str(root), tuple(items), cjson_sig)
        snap_corpus = _SnapCorpus(corpus_files)
        if track_bad:
            return snap_sig, None, None, None, snap_corpus, cjson_hints
        if bad_entry is not None:
            raise BusError(f"cannot snapshot {bad_entry[0]} ({bad_entry[1]}); lane 5 requires regular readable TODO files")
        tracked = _tracked_plan_refs(snap_dir)
        if tracked is None:
            return snap_sig, None, None, None, snap_corpus, cjson_hints
        try:
            snap_rows: dict[int, set[tuple[str, int]]] | None = (
                _focus_rows(snap_dir) if (snap_dir / FOCUS_PLAN).is_file() else None
            )
        except PinUnreadable:
            snap_rows = None
        if snap_rows:
            snap_corpus.prewarm_files({k[0] for ph in snap_rows for k in snap_rows[ph]})
        if not load_ready:
            return snap_sig, tracked, None, snap_rows, snap_corpus, cjson_hints
        ready = _load_lane5_authoritative_ready(snap_dir, script_root=root)
        return snap_sig, tracked, ready, snap_rows, snap_corpus, cjson_hints


def _effective_claim_lease(lane_map: dict, lane: str, claim: dict, old_rec: dict | None = None) -> list[str]:
    """Return validated leased_paths for CLAIM; if absent, recover from the worker's live record; raise BusError if damaged."""
    if "leased_paths" in claim:
        if not lanes._strings(claim["leased_paths"]):
            raise BusError(f"claim for {lane} has damaged leased_paths")
        return list(claim["leased_paths"])
    if old_rec is None and lane in lane_map["lanes"] and lane != lanes.MAIN:
        _, old_rec = lanes.read_lane_record(lane_map, lane)
    if isinstance(old_rec, dict) and "leased_paths" in old_rec and lanes._strings(old_rec["leased_paths"]):
        return list(old_rec["leased_paths"])
    return []


def _malformed_claim_info(
    lane_map: dict, claims: dict, handoffs: dict
) -> tuple[set[str], set[str], set[str]]:
    """Classify malformed claims and handoffs -> (malformed_claim_keys, malformed_handoff_ids, protected_workers)."""
    malformed_claim_keys: set[str] = {
        k for k, cl in claims.items()
        if not isinstance(cl, dict)
        or not isinstance(cl.get("owner"), str)
        or not cl.get("owner")
        or (cl.get("handoff_id") is not None and not isinstance(cl.get("handoff_id"), str))
        or ("leased_paths" in cl and not lanes._strings(cl["leased_paths"]))
        or (bool(cl.get("manual")) and cl.get("owner") not in lanes.MANUAL_LANE_NAMES)
    }
    malformed_workers: set[str] = {
        claims[k]["owner"]
        for k in malformed_claim_keys
        if isinstance(claims.get(k), dict) and isinstance(claims[k].get("owner"), str)
    }
    has_unowned_malformed = any(
        not isinstance(claims.get(k), dict) or not isinstance(claims[k].get("owner"), str) or not claims[k].get("owner")
        for k in malformed_claim_keys
    )
    malformed_handoff_ids: set[str] = {
        hid for hid, ho in handoffs.items()
        if isinstance(ho, dict)
        and ho.get("state") not in ("landed", "superseded")
        and "leased_paths" in ho
        and not lanes._strings(ho["leased_paths"])
    }
    protected_workers: set[str] = set(malformed_workers)
    for hid in malformed_handoff_ids:
        hlane = handoffs[hid].get("lane")
        if isinstance(hlane, str) and hlane:
            protected_workers.add(hlane)
    if malformed_claim_keys:
        for wname in lane_map["lanes"]:
            if wname == lanes.MAIN:
                continue
            if has_unowned_malformed:
                protected_workers.add(wname)
                continue
            wst, wrec = lanes.read_lane_record(lane_map, wname)
            if wst == lanes.LIVE and isinstance(wrec, dict) and str(wrec.get("section") or "") in malformed_claim_keys:
                protected_workers.add(wname)
    return malformed_claim_keys, malformed_handoff_ids, protected_workers


def cmd_beat(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    lcfg = _check_lane(lane_map, args.lane)
    if args.lane == lanes.MAIN:
        _assert_orchestrator_caller(repo_root, lane_map)
    else:
        _assert_worker_caller(repo_root, lane_map, args.lane)
    pid = int(args.pid)
    if not lanes._pid_ok(pid):
        raise BusError(f"invalid pid {pid}")
    with lanes.bus_lock():
        if args.lane == lanes.MAIN:
            rec = {
                "lane": lanes.MAIN,
                "pid": pid,
                "heartbeat": _now(),
                "task": args.task or "orchestrator",
                "status": args.status or "working",
                "branch": lcfg.get("branch", "main"),
                "role": "orchestrator",
            }
            _atomic_write_json(_main_record_path(), rec)
            print(json.dumps({"ok": True, "lane": lanes.MAIN, "pid": pid}))
            return 0
        claims_data = _load_claims()
        claims_map = claims_data.get("claims", {})
        mine = [(k, c) for k, c in claims_map.items()
                if isinstance(c, dict) and c.get("owner") == args.lane and c.get("state") != "landed"]
        need_handoffs = (not mine) or (mine[0][1].get("handoff_id") is not None)
        handoffs_map = _load_handoffs().get("handoffs", {}) if need_handoffs else {}
        _, _, protected_workers = _malformed_claim_info(lane_map, claims_map, handoffs_map)
        _, old = lanes.read_lane_record(lane_map, args.lane)
        if args.lane in protected_workers and isinstance(old, dict):
            leased = list(old["leased_paths"]) if "leased_paths" in old and lanes._strings(old["leased_paths"]) else []
            sec = str(old.get("section") or "")
            tf = str(old.get("todo_file") or "")
            default_status = str(old.get("status") or "working")
        elif mine:
            key, claim = mine[0]
            if "leased_paths" in claim and lanes._strings(claim["leased_paths"]):
                leased = list(claim["leased_paths"])
            elif isinstance(old, dict) and "leased_paths" in old and lanes._strings(old["leased_paths"]):
                leased = list(old["leased_paths"])
            else:
                leased = []
            sec = key
            tf = claim.get("todo_file") or ""
            default_status = "waiting-integration" if claim.get("state") == "ready" else "working"
        else:
            leased = []
            sec = ""
            tf = ""
            # A worker whose handoff is on main (integrating or rolling back) holds no claim, but it is
            # not idle: it waits for that handoff, exactly as assign and the claims refuse it.
            on_main = [h for h in handoffs_map.values()
                       if isinstance(h, dict) and h.get("lane") == args.lane and h.get("state") in HANDOFF_ON_MAIN]
            default_status = "integrating" if on_main else "idle"
        # The status is derived from the bus every beat (a ready claim, a handoff on main, a claim being
        # worked on, or none), never carried over from the previous record; --status overrides it.
        use_status = args.status or default_status
        old_task = old.get("task") if isinstance(old, dict) else ""
        use_task = args.task or (sec if mine else (old_task or f"lane-{args.lane}"))
        path = _sync_worker_record(
            lane_map, args.lane,
            leased_paths=leased, section=sec, todo_file=tf,
            status=use_status, task=use_task, pid=pid, branch=args.branch,
        )
    print(json.dumps({"ok": True, "lane": args.lane, "path": str(path)}))
    return 0


def _pending_worker_reset(repo_root: Path, lane_map: dict, lane: str, handoffs_data: dict,
                          wt: Path | None = None) -> dict | None:
    """Return latest landed handoff whose main_sha is not yet an ancestor of the worker worktree HEAD. WT, when
    given, is the worktree the caller resolved (and will verify); otherwise it resolves against the primary
    checkout, as the map's paths are written."""
    if lane == lanes.MAIN:
        return None
    landed = [
        h for h in handoffs_data.get("handoffs", {}).values()
        if h.get("lane") == lane and h.get("state") == "landed" and h.get("main_sha")
    ]
    if not landed:
        return None
    latest = max(landed, key=lambda h: float(h.get("updated_at") or h.get("created_at") or 0))
    if wt is None:
        wt = _lane_worktree(repo_root, lane_map, lane)
    if not (wt / ".git").exists():
        return latest
    main_sha = str(latest["main_sha"])
    if not _git_ok(wt, "cat-file", "-e", f"{main_sha}^{{commit}}"):
        return latest
    if not _git_ok(wt, "merge-base", "--is-ancestor", main_sha, "HEAD"):
        return latest
    return None


def _armed_recovery_active(owner: str, claim: dict, lane_map: dict) -> bool:
    """True when a worker session is still armed for crash recovery within the heartbeat backoff window."""
    if owner not in lane_map["lanes"] or owner == lanes.MAIN:
        return False
    armed, armed_at = lanes.life_armed(owner)      # the lane's lifecycle record (lanes.py)
    if not armed:
        return False
    grace_secs = max(int(lane_map.get("stale_secs", 180)) * 4, 3600)
    timestamps = [float(claim.get("updated_at") or 0), armed_at]
    try:
        timestamps.append((lanes.state_dir() / f"{owner}.json").stat().st_mtime)
    except FileNotFoundError:
        pass
    return (_now() - max(timestamps)) <= grace_secs


def _resolve_handoff_lease(ho: dict, claim: dict | None) -> tuple[list[str] | None, bool]:
    """Resolve validated leased_paths for a handoff transition -> (paths_or_None, valid).
    Rejects explicit null or non-string-list leases; preserves existing leases when absent."""
    if "leased_paths" in ho:
        if not lanes._strings(ho["leased_paths"]):
            return None, False
        return list(ho["leased_paths"]), True
    if isinstance(claim, dict) and "leased_paths" in claim:
        if not lanes._strings(claim["leased_paths"]):
            return None, False
        return list(claim["leased_paths"]), True
    return None, True


def _reap_stale_locked(
    lane_map: dict,
    claims_data: dict,
    *,
    apply: bool = False,
    handoffs_data: dict | None = None,
    eco_data: dict | None = None,
    reap_main: bool = False,
) -> list[dict]:
    """Identify stale claims, armed recoveries, interrupted handoffs, and un-notified transitions."""
    claims = claims_data.get("claims", {})
    ho_obj = handoffs_data if handoffs_data is not None else _load_handoffs()
    handoffs = ho_obj.get("handoffs", {})
    eco_obj = eco_data if eco_data is not None else _load_ecosystem()
    lane_states = lanes.states(lane_map)
    stale: list[dict] = []
    mutated_claims = False
    mutated_handoffs = False
    mutated_eco = False

    malformed_claim_keys, malformed_handoff_ids, protected_workers = _malformed_claim_info(
        lane_map, claims, handoffs
    )

    deferred_worker_syncs: list[tuple[str, dict]] = []

    def _sync_if_unprotected(wname: str, **kw) -> None:
        if wname in protected_workers:
            return
        deferred_worker_syncs.append((wname, kw))

    # An interrupted requeue is finished first, so the repairs below read its records whole.
    for hid, ho in handoffs.items():
        if not ho.get("requeue_intent"):
            continue
        k = f"{ho.get('todo_file')} {SEC_SIGN}{ho.get('section')}"
        ho_lane = ho.get("lane")
        if k in malformed_claim_keys or (isinstance(ho_lane, str) and ho_lane in protected_workers):
            continue
        if ho["requeue_intent"].get("rollback"):
            # Finished only by the integrator, after it checks on a fresh tip that the member is still undone:
            # a runner may have reverted the rollback since, and a revived member must not go back to ready.
            stale.append({"handoff": hid, "claim": k, "owner": ho.get("lane"), "state": "post-rollback-requeue"})
            continue
        stale.append({"handoff": hid, "claim": k, "owner": ho.get("lane"), "state": "interrupted-requeue"})
        if apply:
            def _reap_requeue_write(which: str) -> None:
                if which == "handoffs":
                    _atomic_write_json(_handoffs_path(), ho_obj)
                else:
                    _write_claims_checked(claims_data)
            _requeue_steps(lane_map, hid, ho, claims, _reap_requeue_write)

    ready_ordered = sorted(
        [(hid, ho) for hid, ho in handoffs.items() if ho.get("state") == "ready"],
        key=lambda item: float(item[1].get("created_at") or item[1].get("updated_at") or 0),
        reverse=True,
    )
    replaced_by_newer: set[str] = set()
    for _hid, ho in ready_ordered:
        rep = ho.get("replaces_handoff_id")
        if rep:
            replaced_by_newer.add(str(rep))

    for hid, ho in ready_ordered:
        k = f"{ho.get('todo_file')} {SEC_SIGN}{ho.get('section')}"
        if k in malformed_claim_keys:
            continue
        cl = claims.get(k)
        worker = ho.get("lane")
        rep_id = str(ho.get("replaces_handoff_id") or "")
        if hid in replaced_by_newer:
            stale.append({"handoff": hid, "claim": k, "owner": worker, "state": "orphan-ready-handoff"})
            if apply:
                ho["state"] = "superseded"
                ho["updated_at"] = _now()
                mutated_handoffs = True
            continue
        can_reconnect_first = (
            cl is not None
            and cl.get("owner") == worker
            and cl.get("state") in ("claimed", "assigned", "fix-requested")
            and cl.get("handoff_id") in (None, hid)
            and cl.get("base_sha") == ho.get("base_sha")
        )
        can_reconnect_replacement = (
            cl is not None
            and cl.get("owner") == worker
            and cl.get("base_sha") == ho.get("base_sha")
            and bool(rep_id)
            and cl.get("handoff_id") == rep_id
            and cl.get("state") in ("claimed", "assigned", "fix-requested", "ready")
        )
        if can_reconnect_first or can_reconnect_replacement:
            stale.append({"handoff": hid, "claim": k, "owner": worker, "state": "interrupted-handoff-reconnect"})
            if apply:
                cl["state"] = "ready"
                cl["head_sha"] = ho.get("head_sha")
                cl["handoff_id"] = hid
                cl["updated_at"] = _now()
                mutated_claims = True
                prev_ho = handoffs.get(rep_id) if rep_id else None
                if prev_ho and prev_ho.get("state") in ("ready", "rejected"):
                    prev_ho["state"] = "superseded"
                    prev_ho["updated_at"] = _now()
                    mutated_handoffs = True
                if isinstance(worker, str) and worker in lane_map["lanes"] and worker != lanes.MAIN:
                    rec_lp = (
                        list(cl["leased_paths"]) if "leased_paths" in cl and lanes._strings(cl["leased_paths"])
                        else list(ho["leased_paths"]) if "leased_paths" in ho and lanes._strings(ho["leased_paths"])
                        else _effective_claim_lease(lane_map, worker, cl)
                    )
                    if "leased_paths" not in cl:
                        cl["leased_paths"] = rec_lp
                    if "leased_paths" not in ho:
                        ho["leased_paths"] = rec_lp
                        mutated_handoffs = True
                    _sync_if_unprotected(
                        worker,
                        leased_paths=rec_lp,
                        section=k, todo_file=ho["todo_file"], status="waiting-integration",
                    )
        elif cl is None or cl.get("handoff_id") != hid or cl.get("owner") != worker:
            stale.append({"handoff": hid, "claim": k, "owner": worker, "state": "orphan-ready-handoff"})
            if apply:
                ho["state"] = "superseded"
                ho["updated_at"] = _now()
                mutated_handoffs = True

    # A post-rollback requeue is the integrator's to finish (above): its claim and its worker's record stay as the
    # unfinished transition left them, never "repaired" back to integrating or to a lease.
    rollback_pending = {hid for hid, ho in handoffs.items()
                        if isinstance(ho.get("requeue_intent"), dict) and ho["requeue_intent"].get("rollback")}
    manual_probe_cache: dict[tuple[str, str], bool] = {}
    manual_probe_deadline = time.monotonic() + 0.5
    for key, claim in list(claims.items()):
        if key in malformed_claim_keys:
            bad_owner = claim.get("owner") if isinstance(claim, dict) else None
            stale.append({"claim": key, "owner": repr(bad_owner), "state": "malformed-owner"})
            continue
        owner = claim.get("owner")
        state = claim.get("state")
        hid = claim.get("handoff_id")
        if hid in rollback_pending:
            continue
        ho = handoffs.get(hid) if hid else None
        if state == "ready" and hid and ho is None:
            stale.append({"claim": key, "owner": owner, "state": "broken-handoff-ref"})
            if apply:
                claim["handoff_id"] = None
                claim["state"] = "claimed"
                claim["updated_at"] = _now()
                mutated_claims = True
            continue
        if ho and ho.get("state") == "landed":
            stale.append({"claim": key, "owner": owner, "state": "orphan-landed"})
            if apply:
                del claims[key]
                mutated_claims = True
            continue
        if ho and ho.get("state") == "rejected" and claim.get("handoff_id") == hid and (
            state != "fix-requested" or owner != ho.get("lane")
        ):
            worker = ho["lane"]
            leased, lease_ok = _resolve_handoff_lease(ho, claim)
            if not lease_ok:
                stale.append({"claim": key, "owner": owner, "state": "malformed-handoff-lease"})
                continue
            stale.append({"claim": key, "owner": owner, "state": "interrupted-integrate-reject"})
            if apply:
                claim["owner"] = worker
                claim["state"] = "fix-requested"
                if leased is not None:
                    claim["leased_paths"] = leased
                claim["updated_at"] = _now()
                mutated_claims = True
                if leased is not None:
                    _sync_if_unprotected(
                        worker,
                        leased_paths=leased, section=key, todo_file=ho["todo_file"], status="working",
                    )
            # The repaired claim is the worker's now: it goes through the same stale-owner check below,
            # so a claim handed back to a worker that is no longer running is released in this same pass.
            owner, state = worker, "fix-requested"
            if lane_states.get(owner) != lanes.OFF:
                continue
        if ho and ho.get("state") == "rolling-back":
            if state != "rolling-back" or owner != lanes.MAIN:
                stale.append({"claim": key, "owner": owner, "state": "interrupted-rollback"})
                if apply:
                    lease_lane = ho.get("lane") if isinstance(ho.get("lane"), str) and ho.get("lane") else owner
                    leased_ho, leased_ok = _resolve_handoff_lease(ho, claim)
                    if leased_ok:
                        if leased_ho is None:
                            leased_ho = _effective_claim_lease(lane_map, lease_lane, claim)
                        if "leased_paths" not in claim:
                            claim["leased_paths"] = list(leased_ho)
                        if "leased_paths" not in ho:
                            ho["leased_paths"] = list(leased_ho)
                            mutated_handoffs = True
                    claim["state"] = "rolling-back"
                    claim["owner"] = lanes.MAIN
                    claim["attempt_tree"] = str(ho.get("attempt_tree") or "")
                    claim["updated_at"] = _now()
                    mutated_claims = True
                    if owner in lane_map["lanes"] and owner != lanes.MAIN:
                        _sync_if_unprotected(
                            owner,
                            leased_paths=[], section="", todo_file="", status="integrating",
                        )
            elif owner == lanes.MAIN and "attempt_tree" not in claim:
                if apply:
                    claim["attempt_tree"] = str(ho.get("attempt_tree") or "")
                    mutated_claims = True
            continue
        if ho and ho.get("state") == "integrating" and (state != "integrating" or owner != lanes.MAIN):
            stale.append({"claim": key, "owner": owner, "state": "interrupted-integrate-begin"})
            if apply:
                lease_lane = ho.get("lane") if isinstance(ho.get("lane"), str) and ho.get("lane") else owner
                leased_ho, leased_ok = _resolve_handoff_lease(ho, claim)
                if leased_ok:
                    if leased_ho is None:
                        leased_ho = _effective_claim_lease(lane_map, lease_lane, claim)
                    if "leased_paths" not in claim:
                        claim["leased_paths"] = list(leased_ho)
                    if "leased_paths" not in ho:
                        ho["leased_paths"] = list(leased_ho)
                        mutated_handoffs = True
                claim["state"] = "integrating"
                claim["owner"] = lanes.MAIN
                claim["attempt_tree"] = str(ho.get("attempt_tree") or "")
                claim["updated_at"] = _now()
                mutated_claims = True
                if owner in lane_map["lanes"] and owner != lanes.MAIN:
                    _sync_if_unprotected(
                        owner,
                        leased_paths=[], section="", todo_file="", status="integrating",
                    )
            continue
        if state in ("integrating", "rolling-back") or state == "ready":
            if state in ("integrating", "rolling-back") and owner == lanes.MAIN and "attempt_tree" not in claim and ho:
                if apply:
                    claim["attempt_tree"] = str(ho.get("attempt_tree") or "")
                    mutated_claims = True
            continue
        if owner == lanes.MAIN:
            orch_st, _ = _orchestrator_state(lane_map)
            main_armed = lanes.life_armed(lanes.MAIN)[0]     # main's lifecycle record (scripts/lanes.py)
            age = _now() - float(claim.get("updated_at") or claim.get("claimed_at") or 0)
            if orch_st == lanes.OFF and not main_armed and (reap_main or age > float(lane_map["stale_secs"])):
                stale.append({"claim": key, "owner": lanes.MAIN, "state": "stale-main-claim"})
                if apply:
                    del claims[key]
                    mutated_claims = True
            continue
        if owner in lanes.MANUAL_LANE_NAMES and owner not in lane_map["lanes"]:
            if _manual_claim_dead(claim, probe_cache=manual_probe_cache, probe_deadline=manual_probe_deadline):
                stale.append({"claim": key, "owner": owner, "state": "stale-manual-claim"})
                if apply:
                    del claims[key]
                    mutated_claims = True
            continue
        if lane_states.get(owner) == lanes.OFF:
            if _armed_recovery_active(owner, claim, lane_map):
                stale.append({"claim": key, "owner": owner, "state": "recovering-armed"})
                continue
            stale.append({"claim": key, "owner": owner, "state": state})
            if apply:
                del claims[key]
                mutated_claims = True
                if owner in lane_map["lanes"] and owner != lanes.MAIN and owner not in protected_workers:
                    lanes.clear(owner)

    # Reconstruct missing claims for interrupted rejected handoffs (notified_at is None) before worker reconciliation.
    for hid, ho in handoffs.items():
        if not isinstance(ho, dict) or ho.get("state") != "rejected" or ho.get("notified_at") is not None:
            continue
        if hid in malformed_handoff_ids:
            continue
        worker = ho.get("lane")
        if not (isinstance(worker, str) and worker in lane_map["lanes"] and worker != lanes.MAIN):
            continue
        if lane_states.get(worker) == lanes.OFF:
            continue
        if not ho.get("todo_file") or ho.get("section") is None:
            continue
        k = f"{ho['todo_file']} {SEC_SIGN}{ho['section']}"
        if k in claims or k in malformed_claim_keys:
            continue
        leased, lease_ok = _resolve_handoff_lease(ho, None)
        if not lease_ok:
            protected_workers.add(worker)
            malformed_handoff_ids.add(hid)
            continue
        stale.append({"claim": k, "owner": worker, "state": "interrupted-reject-missing-claim"})
        if apply:
            claims[k] = {
                "claim_id": uuid.uuid4().hex[:10],
                "owner": worker,
                "todo_file": ho["todo_file"],
                "section": ho["section"],
                "title": k,
                "branch": ho.get("branch") or "",
                "base_sha": ho.get("base_sha") or "",
                "head_sha": ho.get("head_sha") or "",
                **({"leased_paths": list(leased)} if leased is not None else {}),
                "handoff_id": hid,
                "state": "fix-requested",
                "claimed_at": _now(),
                "updated_at": _now(),
                "notes": "",
            }
            mutated_claims = True
        else:
            protected_workers.add(worker)

    if apply and mutated_handoffs:
        _atomic_write_json(_handoffs_path(), ho_obj)
        mutated_handoffs = False
    if apply and mutated_claims:
        _write_claims_checked(claims_data)
        mutated_claims = False
    for hid, ho in handoffs.items():
        if isinstance(ho, dict) and ho.get("state") in ("ready", "integrating", "rolling-back") and ho.get("pending_ecosystem"):
            stale.append({"handoff": hid, "owner": ho.get("lane"), "state": "pending-eco-publish"})
            if apply:
                try:
                    if _apply_pending_ecosystem(ho, eco_obj):
                        mutated_eco = True
                    ho.pop("pending_ecosystem", None)
                    mutated_handoffs = True
                except BusError:
                    pass
    if apply and mutated_eco:
        _atomic_write_json(_ecosystem_path(), eco_obj)
        mutated_eco = False
    if apply and deferred_worker_syncs:
        for wname, kw in deferred_worker_syncs:
            if wname in protected_workers:
                continue
            st_w, _ = lanes.read_lane_record(lane_map, wname)
            if st_w != lanes.OFF:
                _sync_worker_record(lane_map, wname, **kw)

    # Reconcile worker `<lane>.json` records against authoritative `claims.json` after durable persistence.
    valid_claims = {k: c for k, c in claims.items() if k not in malformed_claim_keys and isinstance(c, dict)}
    for worker_name in sorted(lane_map["lanes"]):
        if worker_name == lanes.MAIN:
            continue
        st, rec = lanes.read_lane_record(lane_map, worker_name)
        if st != lanes.LIVE or not isinstance(rec, dict):
            continue
        rec_sec = str(rec.get("section") or "")
        if worker_name in protected_workers or rec_sec in malformed_claim_keys:
            continue
        if any(
            isinstance(c.get("handoff_id"), str) and c.get("handoff_id") in rollback_pending
            for c in valid_claims.values()
            if c.get("owner") == worker_name
            or (isinstance(c.get("handoff_id"), str) and handoffs.get(c["handoff_id"], {}).get("lane") == worker_name)
        ):
            continue
        active_for_worker = [
            (k, c) for k, c in valid_claims.items()
            if c.get("owner") == worker_name and c.get("state") not in ("landed", "integrating", "rolling-back")
        ]
        rec_leased = list(rec.get("leased_paths") or [])
        if not active_for_worker:
            if rec_leased:
                stale.append({"lane": worker_name, "state": "orphan-worker-lease"})
                if apply:
                    _sync_worker_record(
                        lane_map, worker_name,
                        leased_paths=[], section="", todo_file="", status="idle",
                    )
        else:
            k, c = active_for_worker[0]
            if "leased_paths" not in c:
                continue
            c_leased = list(c["leased_paths"])
            if rec_leased != c_leased or rec_sec != k:
                stale.append({"lane": worker_name, "claim": k, "state": "unsynced-worker-lease"})
                if apply:
                    _sync_worker_record(
                        lane_map, worker_name,
                        leased_paths=c_leased, section=k, todo_file=str(c.get("todo_file") or ""),
                        status="waiting-integration" if c.get("state") == "ready" else "working",
                    )

    # Flush notifications only AFTER repaired claims and handoffs are safely persisted.
    for hid, ho in handoffs.items():
        if ho.get("state") == "ready" and "ready_notified_at" in ho and ho["ready_notified_at"] is None \
                and ho.get("lane") in lane_map["lanes"] and ho.get("lane") != lanes.MAIN:
            stale.append({"handoff": hid, "owner": ho.get("lane"), "state": "pending-ready-notify"})
            if apply:                                # the worker died between its handoff and its event
                _post_message_once(lanes.MAIN, ho["lane"], "handoff", _handoff_payload(ho), event_id=f"handoff:{hid}")
                ho["ready_notified_at"] = _now()
                mutated_handoffs = True
        if ho.get("notified_at") is not None or hid in malformed_handoff_ids:
            continue
        ho_claim_key = f"{ho.get('todo_file')} {SEC_SIGN}{ho.get('section')}"
        if ho_claim_key in malformed_claim_keys:
            continue
        worker = ho.get("lane")
        if not (isinstance(worker, str) and worker in lane_map["lanes"] and worker != lanes.MAIN):
            continue
        if lane_states.get(worker) == lanes.OFF:
            continue
        if ho.get("state") == "landed" and ho.get("main_sha"):
            stale.append({"handoff": hid, "owner": worker, "state": "pending-landed-notify"})
            if apply:
                _post_message_once(worker, lanes.MAIN, "landed", {
                    "handoff_id": hid,
                    "todo_file": ho["todo_file"],
                    "section": ho["section"],
                    "main_sha": ho["main_sha"],
                    "expected_worker_head": ho["head_sha"],
                    "landing_mode": ho.get("landing_mode") or "verified",
                    "note": ho.get("landed_note") or "",
                }, event_id=f"landed:{hid}")
                ho["notified_at"] = _now()
                mutated_handoffs = True
        elif ho.get("state") == "rejected":
            seq = int(ho.get("reject_seq") or 1)
            stale.append({"handoff": hid, "owner": worker, "state": "pending-reject-notify"})
            if apply:
                _post_message_once(worker, lanes.MAIN, "fix_request", {
                    "handoff_id": hid,
                    "todo_file": ho["todo_file"],
                    "section": ho["section"],
                    "stage": ho.get("reject_stage") or "",
                    "reason": ho.get("reject_reason") or "",
                    "artifact_path": ho.get("artifact_path") or "",
                }, event_id=f"reject:{hid}:{seq}")
                ho["notified_at"] = _now()
                mutated_handoffs = True

    for key, claim in list(valid_claims.items()):
        owner = claim.get("owner")
        if (
            claim.get("state") == "assigned"
            and "assign_notified_at" in claim
            and claim.get("assign_notified_at") is None
            and isinstance(owner, str)
            and owner in lane_map["lanes"]
            and owner != lanes.MAIN
        ):
            stale.append({"claim": key, "owner": owner, "state": "pending-assign-notify"})
            if apply:
                _post_message_once(owner, lanes.MAIN, "assign", {
                    "claim": claim,
                    "base_sha": claim.get("base_sha") or "",
                    "notes": claim.get("notes") or "",
                }, event_id=f"assign:{claim.get('claim_id') or key}")
                claim["assign_notified_at"] = _now()
                mutated_claims = True

    for req in eco_obj.get("requests", []):
        if req.get("state") == "handled" and req.get("notified_at") is None:
            from_lane = req.get("from_lane")
            if isinstance(from_lane, str) and from_lane in lane_map["lanes"] and from_lane != lanes.MAIN:
                eid = str(req.get("id") or "")
                stale.append({"ecosystem_request": eid, "owner": from_lane, "state": "pending-eco-notify"})
                if apply and eid:
                    _post_message_once(from_lane, lanes.MAIN, "ecosystem_resolved", {
                        "id": eid,
                        "target": req.get("target"),
                        "kind": req.get("kind"),
                        "summary": req.get("summary"),
                        "resolution": req.get("resolution") or "",
                    }, event_id=f"eco-resolved:{eid}")
                    req["notified_at"] = _now()
                    mutated_eco = True
    if apply and mutated_claims:
        _write_claims_checked(claims_data)
    if apply and mutated_handoffs:
        _atomic_write_json(_handoffs_path(), ho_obj)
    if apply and mutated_eco:
        _atomic_write_json(_ecosystem_path(), eco_obj)
    return stale


def cmd_reap_stale(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    if args.apply:
        _assert_orchestrator_caller(repo_root, lane_map)
    with lanes.bus_lock():
        claims_data = _load_claims()
        handoffs_data = _load_handoffs()
        eco_data = _load_ecosystem()
        stale = _reap_stale_locked(
            lane_map, claims_data, apply=args.apply, handoffs_data=handoffs_data, eco_data=eco_data,
            reap_main=bool(getattr(args, "include_main", False)),
        )
    print(json.dumps({"stale": stale, "applied": bool(args.apply)}))
    return 0


_KEPT_ON_STOP = ("integrating", "rolling-back", "ready")   # states a stopped owner's claim keeps (handoffs)


def cmd_release_stopped(args: argparse.Namespace, repo_root: Path) -> int:
    """Release the bus claims of LANE as the last step of its recorded stop (scripts/lanes.py
    _release_claims). Its authority is that recorded stop, checked under the bus lock at the point of
    the change: the bus must already be bound to this repository (an unbound bus holds no claims, and
    this never binds it), and LANE's lifecycle record must belong to this repository and show
    stopping=true, armed=false and no writer or heartbeat. It then deletes only LANE's own claims in
    states a stopped owner does not keep, and clears LANE's worker record; it repairs nothing else
    (handoff repair stays with reap-stale, which keeps its orchestrator check)."""
    lane_map = _load_map(repo_root)
    if args.lane not in lanes.LIFE_LANES:   # a helper removed from the map may still have a stop to finish
        _check_lane(lane_map, args.lane)
    if not (lanes.bus_dir() / "repo.json").exists():
        print(json.dumps({"released": [], "reason": "unbound bus"}))
        return 0
    _assert_repo_bus_owner(repo_root)
    released = []
    with lanes.bus_lock():
        life, malformed = lanes.read_life(args.lane)
        if malformed or life.get("root") != str(lanes.LIFE_ROOT) or life.get("stopping") is not True \
                or life.get("armed") is not False or life.get("writer") or life.get("heartbeat"):
            raise BusError(f"lane {args.lane} has no recorded stop in progress; release-stopped completes one")
        claims_data = _load_claims()
        if not isinstance(claims_data, dict) or not isinstance(claims_data.get("claims", {}), dict):
            raise BusError(f"{_claims_path()} is not one the bus writes; fix or remove it, then retry")
        # A claim one of the lane's own persisted handoffs can reconnect is kept: the worker may have died
        # between writing its handoff and moving its claim, and the orchestrator's reaper reconnects it.
        pending = {(h.get("todo_file"), h.get("section")) for h in _load_handoffs().get("handoffs", {}).values()
                   if h.get("lane") == args.lane and h.get("state") in _KEPT_ON_STOP}
        for key, claim in list(claims_data.get("claims", {}).items()):
            if claim.get("owner") == args.lane and claim.get("state") not in _KEPT_ON_STOP \
                    and (claim.get("todo_file"), claim.get("section")) not in pending:
                del claims_data["claims"][key]
                released.append(key)
        if released:
            _atomic_write_json(_claims_path(), claims_data)
        if args.lane != lanes.MAIN:
            lanes.clear(args.lane)                   # under the same lock as the stop check: never a newer start's
    print(json.dumps({"released": released}))
    return 0


# A follow-up section names the section whose review filed it; `**Spawned-by:** root` marks an ordinary roadmap
# section (215 of them on 2026-12-02) and is never review debt.
FOLLOW_UP_RE = re.compile(r"^> \*\*Spawned-by:\*\* section\b", re.M)
NEEDS_RE = re.compile(r"^(?:>\s*)?\*\*Needs:\*\*[ \t]*(?P<value>.*?)\s*$", re.M)
FENCE_RE = re.compile(r"^[ \t]*(`{3,}|~{3,})")
TRACK_REF_RE = re.compile(rf"`(D\d+ T\w+ {SEC_SIGN}\d+)`")
PATH_REF_RE = re.compile(r"^todo/(\d\d)-[^/]+/TODO-([A-Za-z0-9]+)(?:-|\.md$)")
LANE5_NAME = "lane-5"
# Shared with scripts/lane5/pile.py (todo/answers.md Q143): machinery, kernel/boot, drivers/storage, lane 8's
# inventory pile, and lane 14's files are owned outside lane 5.
LANE5_EXCLUDED_DOMAINS = ("00-", "01-", "02-", "03-", "04-", "05-")
LANE5_EXCLUDED_FILES = (
    "todo/08-graphics-ui/TODO-17-",
    "todo/08-graphics-ui/TODO-01-",
    "todo/08-graphics-ui/TODO-03-",
    "todo/08-graphics-ui/TODO-04-",
    "todo/08-graphics-ui/TODO-07-",
    "todo/09-desktop-shell/TODO-02-",
    "todo/11-apps/TODO-15-",
)
SNAPSHOT_RETRIES = 3


class _SnapshotStale(Exception):
    """Raised under bus_lock when the primary checkout's TODO corpus changed since candidate loading."""


def _title_from_section_text(text: str) -> str:
    """Extract the heading title from the first line of a section block (matching todo_fence.classify_heading)."""
    if not text:
        return ""
    head = _todo_fence().classify_heading(text.splitlines()[0])
    return head.title if head.kind == "ok" else ""


def _mask_section_meta(text: str) -> str:
    """Mask fenced code blocks (including blockquoted fences) and HTML comments via todo_fence."""
    return _todo_fence().mask_text(text or "")


def _parse_section_needs(text: str) -> list[str]:
    """Extract non-'none' **Needs:** tokens from a section's body text, ignoring fences and HTML comments."""
    needs: list[str] = []
    for m in NEEDS_RE.finditer(_mask_section_meta(text)):
        for raw in m.group("value").split(","):
            tok = raw.strip().strip("`")
            if tok and tok.lower() != "none" and tok not in needs:
                needs.append(tok)
    return needs


def _cand_needs(cand: dict) -> list[str]:
    """Return CAND's Needs tokens: preserve an explicit planner list (including []), else parse fence-aware text."""
    if "needs" in cand and cand["needs"] is not None:
        return [str(n) for n in cand["needs"] if str(n).strip() and str(n).strip().lower() != "none"]
    return _parse_section_needs(cand.get("text") or "")


def _read_regular_text(path: Path) -> str | None:
    """Read a regular UTF-8 file without ever blocking on a FIFO or device node; return None on non-regular/error."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    except OSError:
        return None
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            return None
        with os.fdopen(fd, "r", encoding="utf-8") as fh:
            fd = -1
            return fh.read()
    except (OSError, UnicodeDecodeError):
        return None
    finally:
        if fd >= 0:
            with contextlib.suppress(OSError):
                os.close(fd)


def _tracked_plan_refs(root: Path | None) -> set[str] | None:
    """Every section ref listed by any track plan (todo/*-plan.md other than implementation-plan.md).
    Returns None when any track plan cannot be read as a regular UTF-8 file so callers fail closed instead of
    silently transferring tracked sections into lane 5's untracked debt pile."""
    tracked: set[str] = set()
    if root is None:
        return tracked
    todo_dir = root / "todo"
    if not todo_dir.is_dir():
        return tracked
    for track in sorted(todo_dir.glob("*-plan.md")):
        if track.name != "implementation-plan.md":
            text = _read_regular_text(track)
            if text is None:
                return None
            tracked |= set(TRACK_REF_RE.findall(text))
    return tracked


def _todo_ref(todo_file: str, section: int) -> str | None:
    m = PATH_REF_RE.match(todo_file)
    return f"D{m.group(1)} T{m.group(2)} {SEC_SIGN}{section}" if m else None


def _lane5_excluded_path(todo_file: str) -> bool:
    parts = todo_file.split("/")
    if len(parts) < 2:
        return True
    return parts[1].startswith(LANE5_EXCLUDED_DOMAINS) or todo_file.startswith(LANE5_EXCLUDED_FILES)


def _lane5_debt_match(cand: dict, tracked: set[str] | None = None) -> bool:
    """True when CAND is in lane 5's review-debt pile (the same predicate as scripts/lane5/pile.py).
    Unreadable track plans (tracked is None) and hardware/person Needs are never debt."""
    if tracked is None:
        return False
    tf = cand["todo_file"]
    if _lane5_excluded_path(tf):
        return False
    if _cand_needs(cand):
        return False
    ref = _todo_ref(tf, int(cand["section"]))
    if ref and ref in tracked:
        return False
    return bool(FOLLOW_UP_RE.search(_mask_section_meta(cand.get("text") or "")))


def _todo_corpus_hashes(root: Path) -> tuple[tuple[str, str], ...]:
    """Deterministic SHA-256 manifest of every *.md entry under ROOT/todo via descriptor-first non-blocking reads."""
    items: list[tuple[str, str]] = []
    todo_dir = root / "todo"
    if todo_dir.is_dir():
        for p in sorted(todo_dir.rglob("*.md")):
            rel = p.relative_to(root).as_posix()
            _data, digest = _read_todo_entry_bytes(p)
            items.append((rel, digest))
    return tuple(items)


def _todo_snapshot_sig(root: Path, candidates_json: Path | None = None) -> tuple:
    """Content signature of the primary checkout's TODO corpus (and optional candidates_json SHA-256 digest)."""
    items = _todo_corpus_hashes(root)
    cjson_sig = None
    if candidates_json is not None:
        _raw, digest = _read_todo_entry_bytes(candidates_json)
        cjson_sig = (str(candidates_json), digest)
    return (str(root), items, cjson_sig)


def _pile_match(rule: str, cand: dict) -> bool:
    """One pile rule against a candidate section (docs/specs/2026-12-02-helper-lanes-design.md)."""
    tf = cand["todo_file"]
    if rule.startswith("file:"):
        return tf == rule[len("file:"):]
    dom = rule[len("spawned-by:"):]
    if not FOLLOW_UP_RE.search(_mask_section_meta(cand.get("text") or "")):
        return False
    return dom == "*" or tf.startswith(f"todo/{dom}/")


def _pile_home(lane_map: dict, cand: dict, root: Path | None = None, tracked: set[str] | None = None,
               *, tracked_known: bool = False) -> str | None:
    """The helper lane whose pile holds CAND, live or not. The most specific rule wins over every helper, so a
    kernel follow-up is lane-4's even while lane-4 is off, and `spawned-by:*` (lane-5) gets only its narrowed
    review-debt pile (never machinery, domains 01-05, tracked plan rows, hardware/person Needs, or other lanes' files)."""
    best = None
    if tracked_known:
        tset = tracked
    elif tracked is not None:
        tset = tracked
    elif root is not None:
        tset = _tracked_plan_refs(root)
    else:
        tset = set()
    for name, cfg in lane_map["lanes"].items():
        if not cfg.get("helper"):
            continue
        for rule in cfg.get("pile", []):
            if name == LANE5_NAME and rule == "spawned-by:*":
                if not _lane5_debt_match(cand, tset):
                    continue
            elif not _pile_match(rule, cand):
                continue
            rank = 1 if rule == "spawned-by:*" else 0
            if best is None or rank < best[0]:
                best = (rank, name)
    return best[1] if best else None


def _pile_owner(lane_map: dict, cand: dict, live: set[str], root: Path | None = None,
                tracked: set[str] | None = None, *, tracked_known: bool = False) -> str | None:
    """The live helper that owns CAND, or None: a pile whose helper is off returns to lanes 1 to 3."""
    home = _pile_home(lane_map, cand, root=root, tracked=tracked, tracked_known=tracked_known)
    return home if home in live else None


def _lane5_codex_suited(root: Path, lane_map: dict, cand: dict, live: set[str],
                        rows: dict[int, set[tuple[str, int]]], tracked: set[str] | None,
                        *, corpus: dict[str, bytes] | None = None) -> str | None:
    """Return None when CAND is a ready row suited to lane 5 (after its review-debt pile), else a refusal reason."""
    if tracked is None:
        return "a track plan in todo/*-plan.md cannot be read"
    tf = cand["todo_file"]
    if _lane5_excluded_path(tf):
        return f"{tf} is outside lane 5's product scope"
    pinned = _pin_owner(root, lane_map, cand, live, rows, but=LANE5_NAME, text=cand.get("text"), corpus=corpus)
    if pinned:
        return f"the section is pinned to live lane {pinned}"
    owner = _pile_owner(lane_map, cand, live, root=root, tracked=tracked, tracked_known=True)
    if owner and owner != LANE5_NAME:
        return f"the section is in live helper {owner}'s pile"
    # Static file piles of other helpers (e.g. lane 7 docs site, lane 8 inventory) stay theirs.
    for name, cfg in lane_map["lanes"].items():
        if name != LANE5_NAME and cfg.get("helper"):
            if any(r.startswith("file:") and tf == r[len("file:"):] for r in cfg.get("pile", [])):
                return f"the section belongs to helper {name}'s file pile"
    needs = _cand_needs(cand)
    if needs:
        return f"the section requires {', '.join(needs)}"
    return None


def _lane5_snapshot_cand(todo_file: str, sec: int, ready_cands: list[dict] | None,
                         corpus: _SnapCorpus | None) -> dict:
    """Resolve lane 5's candidate exclusively from the immutable snapshot (READY_CANDS or CORPUS) so direct
    claims of non-ready or excluded sections never reopen live TODO files under bus_lock()."""
    for c in ready_cands or ():
        if c["todo_file"] == todo_file and int(c["section"]) == sec:
            return c
    text = corpus.section_text(todo_file, sec) if corpus is not None else ""
    return {"todo_file": todo_file, "section": sec, "text": text}


def _merge_lane5_inferred_paths(root: Path, lane_map: dict, cand: dict,
                                base_paths: list[str],
                                *, corpus: _SnapCorpus | None = None) -> tuple[list[str], str | None]:
    """For any lane 5 candidate (debt or product fallback), merge its authoritative inferred lease with BASE_PATHS
    using exclusively the immutable snapshot section text (never rereading live files under bus_lock())."""
    tf, sec = cand["todo_file"], int(cand["section"])
    text = cand.get("text")
    if not text and corpus is not None:
        text = corpus.section_text(tf, sec)
    if not text:
        return [], f"{tf} {SEC_SIGN}{sec} is not present in snapshot"
    inferred, why = _infer_leased_paths(root, tf, text, allow_orchestrator=False,
                                        allow_protected_handoff=PROTECTED_HANDOFF_ENABLED, lane_map=lane_map)
    if why:
        return [], why
    try:
        return _validate_paths([*base_paths, *inferred], allow_orchestrator=False), None
    except BusError as exc:
        return [], str(exc)


def _worker_checkout_has_section(root: Path, prep: _WorkerPrep | None, todo_file: str, sec: int,
                                 snap_sig: tuple,
                                 candidates_json: Path | None = None) -> str | None:
    """Verify PREP's worker worktree holds TODO_FILE SEC and matches the exact TODO corpus digest in SNAP_SIG
    using descriptor-first bounded reads (never blocking Path.read_text under bus_lock())."""
    if prep is None or not prep.worktree:
        return None
    wt = Path(prep.worktree)
    wt_data, wt_digest = _read_todo_entry_bytes(wt / todo_file)
    if wt_data is None:
        if wt_digest == "<missing>":
            return f"worker checkout at {prep.base_sha[:12]} does not yet hold {todo_file} {SEC_SIGN}{sec}; commit on main and retry"
        return f"worker checkout at {prep.base_sha[:12]} cannot verify TODO state ({todo_file}: {wt_digest}); fix and retry"
    if not any(s == int(sec) for s, _t, _b in _todo_fence().section_blocks(
            wt_data.decode("utf-8", errors="replace"), unmasked=True)):
        return f"worker checkout at {prep.base_sha[:12]} does not yet hold {todo_file} {SEC_SIGN}{sec}; commit on main and retry"
    snap_items = dict(snap_sig[1]) if len(snap_sig) > 1 else {}
    wt_items = dict(_todo_corpus_hashes(wt))
    for rel in sorted(set(snap_items) | set(wt_items)):
        sd = snap_items.get(rel)
        wd = wt_items.get(rel)
        if (sd and sd.startswith("<")) or (wd and wd.startswith("<")):
            return f"worker checkout at {prep.base_sha[:12]} cannot verify TODO state ({rel}: {sd or wd}); fix and retry"
        if sd != wd:
            return f"worker checkout at {prep.base_sha[:12]} has stale TODO state ({rel}); commit on main and retry"
    if _todo_snapshot_sig(root, candidates_json) != snap_sig:
        raise _SnapshotStale()
    return None


def _lane5_waiting_debt(root: Path, lane_map: dict, ready_cands: list[dict], claims: dict,
                        live: set[str], rows: dict[int, set[tuple[str, int]]],
                        tracked: set[str], other_paths: list[str] | None = None,
                        *, corpus: dict[str, bytes] | None = None) -> str | None:
    """Return the key of the first unclaimed, leaseable review-debt section waiting for lane 5, or None."""
    reserved = other_paths or []
    for c in ready_cands:
        tf, sec = c["todo_file"], int(c["section"])
        if not _todo_file_ok(tf):
            continue
        if not _lane5_debt_match(c, tracked):
            continue
        if _pile_home(lane_map, c, root=root, tracked=tracked, tracked_known=True) != LANE5_NAME:
            continue
        if _pin_owner(root, lane_map, c, live, rows, but=LANE5_NAME, text=c.get("text"), corpus=corpus) is not None:
            continue
        key = f"{tf} {SEC_SIGN}{sec}"
        if key in claims and claims[key].get("state") != "landed":
            continue
        if _protected_row(root, tf, sec, text=c.get("text")):
            continue
        # Match claim-next's leaseability rules: debt blocked by another lane's lease or Claude routing does not
        # stall direct claims of disjoint product work.
        if c.get("paths"):
            try:
                base_list = [*c["paths"]] if lanes.covers_orchestrator_only(tf) else [tf, *c["paths"]]
                c_paths = _validate_paths(base_list, allow_orchestrator=False)
            except BusError:
                continue
        else:
            c_paths, why = _infer_leased_paths(root, tf, c.get("text") or "",
                                               allow_orchestrator=False,
                                               allow_protected_handoff=PROTECTED_HANDOFF_ENABLED,
                                               lane_map=lane_map)
            if why:
                continue
        if _refuse_claude_routed(lane_map, c_paths, False):
            continue
        if reserved and _lists_overlap(c_paths, reserved):
            continue
        return key
    return None


def _mem_available_gib() -> float | None:
    try:
        with open("/proc/meminfo", encoding="ascii") as fh:
            for line in fh:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) / (1024 * 1024)
    except (OSError, ValueError, IndexError):
        return None  # fail-direction: the caller treats unknown memory as too little and refuses
    return None


def _admission_refusal(lane_map: dict, handoffs_data: dict) -> str | None:
    """Why a helper lane may not claim now, or None: main's handoff queue or the host's free memory."""
    limits = lane_map.get("helpers") or {"max_queue": 3, "min_free_gib": 3}
    queued = sum(1 for h in handoffs_data.get("handoffs", {}).values()
                 if h.get("state") in ("ready", *HANDOFF_ON_MAIN))
    if queued > limits["max_queue"]:
        return f"main has {queued} handoffs waiting to land (max_queue {limits['max_queue']})"
    free = _mem_available_gib()
    if free is None and limits["min_free_gib"] > 0:
        return "available memory cannot be read (/proc/meminfo); a helper waits rather than risk the host"
    if free is not None and free < limits["min_free_gib"]:
        return f"{free:.1f} GiB of memory available (min_free_gib {limits['min_free_gib']})"
    return None


# Temporary lanes' pins. A pin names phases of the focus plan, so it resolves to that plan's rows: the plan sync files
# every open review follow-up of a focus section under its parent (one filed in a continuation file too), so
# follow-ups are rows as well. A "todo/<NN-domain>/TODO-<NN>" entry narrows the rows to that file and the successors it
# declares. Both are read from the primary checkout, the one the lane records name, never a worker's older copy.
FOCUS_PLAN = "todo/focus-plan.md"
# scripts/todo-plan.py ends every track with `<!-- track: end sha256=<hex> -->`, the hash of everything above it.
_TRACK_END_RE = re.compile(r"^<!-- track: end sha256=([0-9a-f]{64}) -->$")
FOCUS_MAX = 1024 * 1024
_FOCUS_REF_RE = re.compile(r"D(\d{2}) T([0-9A-Za-z]+) \u00a7(\d+)")   # a ref the writer's grammar returns


@functools.lru_cache(maxsize=1)
def _load_todo_plan():
    """scripts/todo-plan.py by path: its track grammar is the one the sync certified the focus plan with."""
    spec = importlib.util.spec_from_file_location("todo_plan_bus", HERE / "todo-plan.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod




class PinUnreadable(BusError):
    """The focus plan or a pinned file cannot be read: who owns a row cannot be told."""


_PRIMARY: dict[str, Path | str] = {}                 # repo_root -> its primary checkout, or why it cannot be had


def _primary_root(repo_root: Path) -> Path:
    """The primary checkout of REPO_ROOT's repository (its git common directory's parent). Resolved once per admission
    and passed to every read; when git cannot say, pins cannot be told and the admission refuses. Cached for the
    command, and resolved before any lock is taken (_warm_primary_root), so no git call runs under the bus lock."""
    key = str(repo_root)
    if key not in _PRIMARY:                           # one git call per command, its failure remembered too
        common = lanes._common_dir(repo_root)
        _PRIMARY[key] = Path(common).parent if common else \
            f"the primary checkout of {repo_root} cannot be resolved; which rows are pinned cannot be told"
    got = _PRIMARY[key]
    if isinstance(got, str):
        raise PinUnreadable(got)
    return got


def _read_small(path: Path) -> str:
    """A bounded, nonblocking read of a TODO input: a FIFO or an oversized file in its place never holds the bus lock."""
    return lanes._read_record(path, FOCUS_MAX).decode("utf-8")


def _focus_rows(root: Path) -> dict[int, set[tuple[str, int]]]:
    """The focus plan's rows by phase: {phase: {(todo_file, section)}}, from ROOT, the primary checkout. A plan that
    is missing, unreadable or holds no row (a delete-and-replace or a truncated write in progress) raises
    PinUnreadable, so ownership is never guessed."""
    try:
        text = _read_small(root / FOCUS_PLAN)
    except (OSError, UnicodeDecodeError) as exc:
        raise PinUnreadable(f"{FOCUS_PLAN} cannot be read ({exc}); which rows are pinned cannot be told") from None
    # Only the plan the sync certified is read: its end mark carries the hash of everything above it, so a save cut
    # short, or any edit made since the last sync (an indented or reshaped row included), is refused, not guessed.
    lines = text.replace("\r\n", "\n").split("\n")          # the writer hashes the text with LF line ends
    marks = [i for i, ln in enumerate(lines) if _TRACK_END_RE.match(ln.strip())]
    body = "\n".join(lines[:marks[-1]]).rstrip("\n") + "\n" if marks else ""
    if not marks or any(ln.strip() for ln in lines[marks[-1] + 1:]) or len(marks) != 1 or \
            hashlib.sha256(body.encode("utf-8")).hexdigest() != _TRACK_END_RE.match(lines[marks[-1]].strip()).group(1):
        raise PinUnreadable(f"{FOCUS_PLAN} is not the plan the last sync certified (cut short, or edited since: run "
                            "python3 scripts/todo-plan.py --sync); pins cannot be told")
    text = body
    # The writer's own grammar (scripts/todo-plan.py track_grammar): the sync certified exactly what it reads.
    plan = _load_todo_plan()
    phases, bad = plan.track_grammar(text)
    if bad:
        raise PinUnreadable(f"{FOCUS_PLAN} has a line that is no row ({bad[0][:60]!r}); pins cannot be told")
    files: dict[tuple[str, str], str | None] = {}
    rows: dict[int, set[tuple[str, int]]] = {}
    for phase, refs in phases.items():
        if phase is None:
            continue
        for ref in refs:
            m = _FOCUS_REF_RE.fullmatch(ref)
            if not m:
                raise PinUnreadable(f"{FOCUS_PLAN} names {ref!r}, which is no section address; pins cannot be told")
            dom, tok, sec = m.group(1), m.group(2), int(m.group(3))
            if (dom, tok) not in files:
                hits = sorted(p for d in (root / "todo").glob(f"{dom}-*") if d.is_dir()
                              for p in d.glob(f"TODO-{tok}-*.md"))
                files[(dom, tok)] = hits[0].relative_to(root).as_posix() if len(hits) == 1 else None
            tf = files[(dom, tok)]
            if not tf:                                # a row that names no one file: the plan is not whole
                raise PinUnreadable(f"{FOCUS_PLAN} names D{dom} T{tok}, which is not one TODO file; pins cannot be told")
            rows.setdefault(phase, set()).add((tf, sec))
    if not rows:
        raise PinUnreadable(f"{FOCUS_PLAN} holds no focus row; which rows are pinned cannot be told")
    return rows


PIN_SUCCESSOR_DEPTH = 20                             # continuation generations followed from one pinned file


_PIN_FILES: dict[tuple[str, tuple[str, ...]], set[str]] = {}   # one admission view's closures (_admission_view clears)


def _pin_files(root: Path, pin: list[str], *, corpus: _SnapCorpus | None = None) -> set[str]:
    """The TODO files a pin's file entries admit: each entry's file and every file it continues in, transitively (a
    continuation that fills names its own successor), read the way the todo tools read them (todo_fence.successors:
    linked or plain, never a fenced example). When CORPUS is given, resolves and caches purely in memory."""
    pin_key = tuple(pin)
    if corpus is not None:
        cached = corpus.pin_files_cache.get(pin_key)
        if cached is not None:
            return cached
    else:
        key = (str(root), pin_key)
        if key in _PIN_FILES:
            return _PIN_FILES[key]
    todo_fence = _todo_fence()                       # loaded only when a pin narrows to files
    todo_dir = root / "todo"
    out: set[str] = set()
    queue: list[tuple[str, int]] = []
    for entry in pin:
        if lanes.PIN_FILE_RE.fullmatch(entry):
            if corpus is not None:
                prefix = f"{entry}-"
                queue += [(rel, 0) for rel in sorted(corpus.files)
                          if rel.startswith(prefix) and rel.endswith(".md") and "/" not in rel[len(prefix):]]
            else:
                d, stem = entry.rsplit("/", 1)
                queue += [(p.relative_to(root).as_posix(), 0) for p in sorted((root / d).glob(f"{stem}-*.md"))]
    while queue:
        rel, depth = queue.pop()
        if rel in out:
            continue
        out.add(rel)
        if corpus is not None:
            raw = corpus.files.get(rel)
            if raw is None or not rel.startswith("todo/"):
                continue
            if depth >= PIN_SUCCESSOR_DEPTH:
                raise PinUnreadable(f"{rel} is more than {PIN_SUCCESSOR_DEPTH} continuations from its pinned file; "
                                    "which rows are pinned cannot be told")
            try:
                text = raw.decode("utf-8")
            except UnicodeDecodeError as exc:
                raise PinUnreadable(f"{rel} cannot be read ({exc}); its successors cannot be told") from None
        else:
            path = root / rel
            if not path.exists() or todo_dir not in path.parents:
                continue
            if depth >= PIN_SUCCESSOR_DEPTH:
                raise PinUnreadable(f"{rel} is more than {PIN_SUCCESSOR_DEPTH} continuations from its pinned file; "
                                    "which rows are pinned cannot be told")
            try:
                text = _read_small(path)
            except (OSError, UnicodeDecodeError) as exc:
                raise PinUnreadable(f"{rel} cannot be read ({exc}); its successors cannot be told") from None
        queue += [(succ, depth + 1) for succ, _title, _linked in todo_fence.successors(text, rel)]
    if corpus is not None:
        corpus.pin_files_cache[pin_key] = out
    else:
        _PIN_FILES[(str(root), pin_key)] = out
    return out


def _pin_match(root: Path, cfg: dict, cand: dict, rows: dict[int, set[tuple[str, int]]],
               *, text: str | None = None, corpus: dict[str, bytes] | None = None) -> bool:
    """Whether CAND is in a lane's pin (CFG): an exact pinned section, or a row of a pinned phase (narrowed to the
    pinned files and sections when any is named)."""
    pin = cfg.get("pin") or []
    key = (cand["todo_file"], int(cand["section"]))
    phases, files, sections = lanes.pin_parts(pin)
    exact = any(key[1] == n and key[0].startswith(f"{f}-") and key[0].endswith(".md") for f, n in sections)
    if phases:
        if not any(key in rows.get(ph, ()) for ph in phases):
            return False
        if (files or sections) and not exact and not (files and key[0] in _pin_files(root, sorted(files),
                                                                                       corpus=corpus)):
            return False
    elif not exact:
        return False
    # A pin owns only rows a worker's lease can hold: a row that names an orchestrator-only file (the SDK import, the
    # Brand contract) is main's until the handoff for it exists, so the pinned lane never waits on it and the pin
    # never keeps main or another lane off it (todo/answers.md Q147).
    return _worker_leasable(root, key, text=text)    # main's current section (or immutable snapshot), never stale worker copy


def _row_protected_paths(root: Path, todo_file: str, section: int, *, text: str | None = None,
                         require_non_protected: bool = True) -> tuple[list[str], str | None]:
    """Return (protected_paths, refusal_reason) for a worker claiming (TODO_FILE, SECTION).
    Fails closed when the primary checkout cannot read the section, when any named orchestrator-only file is outside
    HANDOFF_PROTECTED_PATHS, when PROTECTED_HANDOFF_ENABLED is False, or when a protected row has no non-protected
    work for a worker to build."""
    if text is None:
        try:
            # The index raises when the file cannot be stat-ed, read or decoded (no evidence); a readable file without
            # the section is evidence too: main holds no text for that row, protected or not.
            text = _section_index(root, todo_file).get(int(section), "")
        except (OSError, UnicodeDecodeError):
            return [], (f"{todo_file} {SEC_SIGN}{section} cannot be read from the primary checkout; no worker takes a row "
                        "whose section cannot be established")
    named = _named_orchestrator_paths(todo_file, text)
    if not named:
        return [], None
    blocked = [p for p in named if not lanes.is_handoff_protected(p)]
    if blocked:
        return [], (f"{todo_file} {SEC_SIGN}{section} names the orchestrator-only file {blocked[0]}; main takes it "
                    "(todo/answers.md Q147)")
    if not PROTECTED_HANDOFF_ENABLED:
        return [], (f"{todo_file} {SEC_SIGN}{section} names the orchestrator-only file {named[0]}; main takes it "
                    "(todo/answers.md Q147)")
    if require_non_protected and not _section_has_non_protected_work(root, todo_file, text):
        return [], (f"{todo_file} {SEC_SIGN}{section} names the orchestrator-only file {named[0]} and has no "
                    "non-protected paths for a worker; main takes it (todo/answers.md Q147)")
    return sorted(set(named)), None


def _protected_row(root: Path, todo_file: str, section: int, *, text: str | None = None,
                   require_non_protected: bool = True) -> str | None:
    """Why no worker may hold the row, or None when a worker may claim it (either plain or via protected handoff)."""
    _prot, why = _row_protected_paths(root, todo_file, section, text=text,
                                      require_non_protected=require_non_protected)
    return why


def _worker_leasable(root: Path, key: tuple[str, int], *, text: str | None = None) -> bool:
    """Whether a worker's lease could hold the row KEY: plain row, or a protected row when the protected-edit handoff
    path exists and the row has non-protected work to build."""
    return _protected_row(root, key[0], key[1], text=text) is None


def _pin_owner(root: Path, lane_map: dict, cand: dict, live: set[str],
               rows: dict[int, set[tuple[str, int]]], but: str | None = None,
               *, text: str | None = None, corpus: dict[str, bytes] | None = None) -> str | None:
    """The live pinned lane (other than BUT) whose pin holds CAND, or None: a pinned row returns to the others
    when its lane stops."""
    for name, cfg in lane_map["lanes"].items():
        if name != but and cfg.get("pin") and name in live and _pin_match(
                root, cfg, cand, rows, text=text, corpus=corpus):
            return name
    return None


def _warm_primary_root(repo_root: Path) -> None:
    """Resolve the primary checkout before the bus lock (the cache serves every locked attempt). A failure is
    left for the locked attempt to report, where it refuses the admission."""
    try:
        _primary_root(repo_root)
    except PinUnreadable:
        pass  # fail-direction: the locked attempt calls it again and refuses on the same failure


def _admission_view(repo_root: Path, lane: str, *,
                    snap_rows: dict[int, set[tuple[str, int]]] | None = None,
                    snap_corpus: dict[str, bytes] | None = None) -> tuple[Path, dict, set[str], dict[int, set[tuple[str, int]]] | None]:
    """One current view for a locked admission, every part from one resolved primary checkout: its root, its lane
    map, the live lanes, and the focus rows (None when the plan cannot be read). When SNAP_CORPUS is provided
    (lane 5 immutable snapshot), focus rows and pin closures come strictly from that snapshot."""
    root = _primary_root(repo_root)
    lane_map = _load_map(root)
    live = {n for n, st in lanes.states(lane_map).items() if st == lanes.LIVE}
    _PIN_FILES.clear()                              # files may have changed since the last attempt: read afresh
    me = lane_map["lanes"].get(lane) or {}
    if lane == lanes.MAIN or (not me.get("pin")
                              and not any(lane_map["lanes"][n].get("pin") for n in live if n in lane_map["lanes"])):
        return root, lane_map, live, {}            # no pin can decide this admission: nothing to read
    try:
        rows = snap_rows if snap_corpus is not None else _focus_rows(root)
        if rows is None:
            raise PinUnreadable(f"{FOCUS_PLAN} cannot be read")
        # Every phase a pin names must be in the plan: a plan cut short before one is not a plan without its rows.
        named = {int(m.group(1)) for cfg in lane_map["lanes"].values() for r in cfg.get("pin") or ()
                 for m in [lanes.PIN_PHASE_RE.fullmatch(r)] if m}
        if named - set(rows):
            raise PinUnreadable(f"{FOCUS_PLAN} lacks pinned phase(s) {sorted(named - set(rows))}")
        # Pins are disjoint as written (parse_map); a row reached through a continuation file must be too, or two
        # live lanes would each refuse it as the other's.
        owner: dict[tuple[str, int], str] = {}
        for name, cfg in lane_map["lanes"].items():
            if not cfg.get("pin"):
                continue
            phases = {int(m.group(1)) for r in (cfg.get("pin") or ()) for m in [lanes.PIN_PHASE_RE.fullmatch(r)] if m}
            pin_keys = {k for ph in phases for k in rows.get(ph, ())}
            for key in pin_keys:
                key_text = snap_corpus.section_text(key[0], key[1]) if snap_corpus is not None else None
                if _pin_match(root, cfg, {"todo_file": key[0], "section": key[1]}, rows,
                              text=key_text, corpus=snap_corpus):
                    if key in owner:
                        raise PinUnreadable(f"{key[0]} section {key[1]} is in both {owner[key]}'s and {name}'s pins; "
                                            "fix the pins in the lane map")
                    owner[key] = name
    except PinUnreadable:
        rows = None
    return root, lane_map, live, rows


def _todo_file_ok(tf) -> bool:
    """A TODO file named the one way a reservation key and a pin both spell it: a canonical repository path to a
    `.md` file, never a directory spelling (`x.md/`), which pathlib would read as the same file under another key."""
    return isinstance(tf, str) and lanes._canonical(tf) and tf.endswith(".md") and tf.startswith("todo/")


def _retired_refusal(lane_map: dict, lane: str) -> str | None:
    """Why LANE may not publish a claim now because it is being retired or no longer in LANE_MAP (the attempt's
    current view of the primary checkout's map), or None. Read inside each locked attempt: lane.sh retire holds the
    lane's worker-operation lock for its final bus check."""
    if lane == lanes.MAIN:
        return None
    if lanes._retiring(lane):
        return f"{lane} is being retired (lane.sh retire); it takes no work"
    if lane not in lane_map["lanes"]:
        return f"{lane} is no longer in the lane map"
    return None


def _helper_refusal(lane_map: dict, lane: str, cand: dict, live: set[str], root: Path,
                    rows: dict[int, set[tuple[str, int]]] | None,
                    tracked: set[str] | None = None,
                    ready_cands: list[dict] | None = None,
                    claims: dict | None = None,
                    other_paths: list[str] | None = None,
                    *, tracked_known: bool = False,
                    corpus: dict[str, bytes] | None = None) -> str | None:
    """Why LANE may not take CAND by a direct claim or an assignment, or None: a pinned lane takes only its pin,
    a helper only pile sections (lane 5: its review-debt pile first, then Codex-suited ready rows), and no worker a
    row another live pinned lane holds or a live helper's pile. With the focus plan unreadable (ROWS None) no
    worker is admitted while a pinned lane is live or LANE is one."""
    if lane == lanes.MAIN:
        return None
    cfg = lane_map["lanes"][lane]
    if rows is None and (cfg.get("pin") or any(lane_map["lanes"][n].get("pin") for n in live)):
        return f"{FOCUS_PLAN} cannot be read, so which rows are pinned cannot be told; try again"
    rows = rows or {}
    tset = tracked if tracked_known else (tracked if tracked is not None else _tracked_plan_refs(root))
    cand_text = cand.get("text") if corpus is not None else None
    pinned = _pin_owner(root, lane_map, cand, live, rows, but=lane, text=cand_text, corpus=corpus)
    if pinned:
        return f"the section is pinned to live lane {pinned}"
    if cfg.get("pin"):
        return None if _pin_match(root, cfg, cand, rows, text=cand_text, corpus=corpus) else \
            f"{lane} is pinned to {', '.join(cfg.get('pin', []))} and the section is outside its pin"
    if cfg.get("helper"):
        if lane == LANE5_NAME:
            if tset is None:
                return f"{lane} is a helper lane and a track plan in todo/*-plan.md cannot be read"
            if _lane5_excluded_path(cand["todo_file"]):
                return f"{lane} is a helper lane and {cand['todo_file']} is outside its scope"
            if ready_cands is None:
                return f"{lane} is a helper lane and planner readiness could not be established"
            ready_map = {(c["todo_file"], int(c["section"])): c for c in ready_cands}
            rcand = ready_map.get((cand["todo_file"], int(cand["section"])))
            if rcand is None:
                return f"{lane} is a helper lane and {cand['todo_file']} {SEC_SIGN}{cand['section']} is not ready in the planner"
            if _lane5_debt_match(rcand, tset) and _pile_home(lane_map, rcand, root=root, tracked=tset, tracked_known=True) == LANE5_NAME:
                return None
            why = _lane5_codex_suited(root, lane_map, rcand, live, rows, tset, corpus=corpus)
            if why:
                return f"{lane} is a helper lane: {why}"
            debt_key = _lane5_waiting_debt(root, lane_map, ready_cands, claims or {}, live, rows, tset, other_paths,
                                           corpus=corpus)
            if debt_key:
                return f"{lane} is a helper lane and must clear its review-debt pile first ({debt_key})"
            return None
        return None if _pile_home(lane_map, cand, root=root, tracked=tset, tracked_known=True) else \
            f"{lane} is a helper lane and takes only pile sections"
    owner = _pile_owner(lane_map, cand, live, root=root, tracked=tset, tracked_known=True)
    return f"the section is in live helper {owner}'s pile" if owner and owner != lane else None


def cmd_claim_next(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    lcfg = _check_lane(lane_map, args.lane)
    is_main = args.lane == lanes.MAIN
    if is_main:
        _assert_orchestrator_caller(repo_root, lane_map)
    else:
        if lcfg.get("role") != "worker":
            raise BusError("claim-next targets main or worker lanes (lane-1 to lane-8, lane-11 to lane-14)")
        _assert_worker_caller(repo_root, lane_map, args.lane)
    cjson_path = Path(args.candidates_json) if args.candidates_json else None
    explicit_paths = _validate_paths(args.paths.split(","), allow_orchestrator=is_main) if args.paths else None
    _warm_primary_root(repo_root)                  # git runs here, never under the bus lock
    snap_root = _primary_root(repo_root)
    snap_sig: tuple = ()
    candidates: list[dict] = []
    tracked: set[str] | None = set()
    snap_rows: dict[int, set[tuple[str, int]]] | None = None
    snap_corpus: dict[str, bytes] | None = None

    def load_snapshot() -> None:
        nonlocal snap_sig, candidates, tracked, snap_rows, snap_corpus
        if args.lane == LANE5_NAME:
            # Lane 5 ALWAYS computes tracked refs + focus rows + live TODO graph (pile.py) + planner readiness from
            # one immutable snapshot matching snap_sig: --candidates-json or concurrent edits on main can never
            # bypass readiness, omit waiting debt, or poison leases.
            snap_sig, tracked, auth_ready, snap_rows, snap_corpus, cjson_hints = _load_lane5_snapshot(
                snap_root, candidates_json=cjson_path, load_ready=True)
            if tracked is None or auth_ready is None:
                candidates = []
                return
            if cjson_path is not None:
                loaded = cjson_hints or []
                auth_map = {(c["todo_file"], int(c["section"])): c for c in auth_ready}
                auth_debt = [c for c in auth_ready if _lane5_debt_match(c, tracked)]
                debt_keys = {(c["todo_file"], int(c["section"])) for c in auth_debt}
                intersected: list[dict] = []
                seen_keys: set[tuple[str, int]] = set()
                for item in loaded:
                    k = (item["todo_file"], int(item["section"]))
                    rc = auth_map.get(k)
                    if rc is None or k in seen_keys or k in debt_keys:
                        continue
                    seen_keys.add(k)
                    merged = dict(rc)
                    if item.get("paths") is not None:
                        merged["paths"] = item["paths"]
                    intersected.append(merged)
                # Authoritative debt rows always come first with their authoritative (inferred) leases.
                candidates = auth_debt + intersected
            else:
                candidates = auth_ready
        else:
            snap_sig = _todo_snapshot_sig(snap_root, cjson_path)
            tracked = _tracked_plan_refs(snap_root)
            snap_rows = None
            snap_corpus = None
            candidates = _load_ready_candidates(snap_root, cjson_path)

    def attempt(prep: _WorkerPrep | None) -> int | None:
        with lanes.bus_lock():
            # One current view (the primary checkout's map and focus plan, the live lanes) for this whole attempt.
            pin_root, now_map, live, rows = _admission_view(
                repo_root, args.lane, snap_rows=snap_rows, snap_corpus=snap_corpus)
            if _todo_snapshot_sig(pin_root, cjson_path) != snap_sig:
                raise _SnapshotStale()
            retired = _retired_refusal(now_map, args.lane)
            if retired:
                raise BusError(retired)
            # One current view decides the whole attempt: the map and this lane's entry as main holds them now
            # (helper limits, piles, record checks and the published branch alike), never the command's first read.
            cur_map, cur_cfg = now_map, _check_lane(now_map, args.lane)
            claims_data = _load_claims()
            claims = claims_data["claims"]
            handoffs_data = _load_handoffs()
            _reap_stale_locked(cur_map, claims_data, apply=True, handoffs_data=handoffs_data)

            if not is_main:
                in_flight = [h for h in handoffs_data.get("handoffs", {}).values()
                             if h.get("lane") == args.lane and h.get("state") in HANDOFF_ON_MAIN]
                if in_flight:
                    print(json.dumps({
                        "status": "waiting-for-orchestrator",
                        "lane": args.lane,
                        "reason": f"handoff {in_flight[0]['handoff_id']} is {in_flight[0]['state']} on main; wait for landed/rejected before claiming another slice",
                        "integrating_handoff": in_flight[0]["handoff_id"],
                    }))
                    return WAIT_OFFLINE_EXIT
                if _has_unacked_kind(args.lane, "landed"):
                    print(json.dumps({
                        "status": "waiting-for-orchestrator",
                        "lane": args.lane,
                        "reason": f"lane {args.lane} has an unread 'landed' notification; run poll --ack and reset to main before claiming another slice",
                    }))
                    return WAIT_OFFLINE_EXIT
                pending_reset = _prepared_pending_reset(prep, handoffs_data, args.lane)
                if pending_reset:
                    print(json.dumps({
                        "status": "waiting-for-worker-reset",
                        "lane": args.lane,
                        "reason": f"lane {args.lane} has not reset onto landed main commit {pending_reset['main_sha'][:12]} yet",
                        "expected_main_sha": pending_reset["main_sha"],
                        "expected_worker_head": pending_reset["head_sha"],
                    }))
                    return WAIT_OFFLINE_EXIT
                st, _old = lanes.read_lane_record(cur_map, args.lane)
                if st == lanes.DAMAGED:
                    raise BusError(f"lane {args.lane} has a damaged record; inspect or clear it first")
                _, _, protected_workers = _malformed_claim_info(cur_map, claims, handoffs_data.get("handoffs", {}))
                if args.lane in protected_workers:
                    raise BusError(
                        f"cannot admit claim for {args.lane} while malformed claims obscure ownership; "
                        "inspect or repair bus/claims.json"
                    )

            my_claims = [c for c in claims.values() if isinstance(c, dict) and c.get("owner") == args.lane and c.get("state") != "landed"]
            orch_state, _ = _orchestrator_state(cur_map)
            if my_claims and not is_main:
                if orch_state != lanes.LIVE:
                    print(json.dumps({
                        "status": "waiting-for-orchestrator",
                        "lane": args.lane,
                        "reason": "offline cap: 1 active or queued slice per worker lane until Orchestrator integrates it",
                        "active_claim": my_claims[0],
                    }))
                    return WAIT_OFFLINE_EXIT
                raise BusError(f"lane {args.lane} already holds active claim {my_claims[0]['claim_id']}; complete or integrate it first")

            # Main's claims follow claim-section's two rules: paths an integrator attempt holds are another
            # reservation, and a section landed past this checkout is never taken again.
            other_paths = _other_reserved_paths(cur_map, claims_data, args.lane,
                                                handoffs_data.get("handoffs", {}) if is_main else None)
            affinities = list(cur_cfg.get("affinity") or [])
            pin_cfg = cur_cfg
            if rows is None and not is_main and (pin_cfg.get("pin") or any(
                    now_map["lanes"][n].get("pin") for n in live)):
                print(json.dumps({"status": "waiting-for-pin", "lane": args.lane,
                                  "reason": f"{FOCUS_PLAN} cannot be read, so which rows are pinned cannot be told"}))
                return WAIT_OFFLINE_EXIT
            rows = rows or {}

            def is_affinity(cand: dict) -> bool:
                tf = cand["todo_file"]
                return any(tf.startswith(f"todo/{dom}/") or tf.startswith(dom) for dom in affinities)

            if pin_cfg.get("pin"):
                # A pinned lane takes only its pin, and waits when none of it is claimable.
                ordered = [c for c in candidates if _pin_match(pin_root, pin_cfg, c, rows)
                           and _pin_owner(pin_root, now_map, c, live, rows, but=args.lane) is None]
            elif cur_cfg.get("helper"):
                why = _admission_refusal(cur_map, handoffs_data)
                if why:
                    print(json.dumps({"status": "waiting-for-admission", "lane": args.lane, "reason": why}))
                    return WAIT_OFFLINE_EXIT
                unpinned = [c for c in candidates if _pin_owner(
                    pin_root, now_map, c, live, rows,
                    text=c.get("text") if snap_corpus is not None else None,
                    corpus=snap_corpus) is None]
                if args.lane == LANE5_NAME:
                    if tracked is None:
                        raise BusError("lane-5 is a helper lane and a track plan in todo/*-plan.md cannot be read")
                    # Lane 5: its review-debt pile (scripts/lane5/pile.py) first, then ready rows suited to Codex
                    # that no other lane owns (todo/answers.md Q143).
                    debt = [c for c in unpinned if _lane5_debt_match(c, tracked)
                            and _pile_home(cur_map, c, root=pin_root, tracked=tracked, tracked_known=True) == LANE5_NAME]
                    suited = [c for c in unpinned if c not in debt
                              and _lane5_codex_suited(pin_root, cur_map, c, live, rows, tracked, corpus=snap_corpus) is None]
                    ordered = debt + suited
                else:
                    # Other helpers never take a plan row: own pile first, then any other helper's pile (general).
                    own = [c for c in unpinned if _pile_home(cur_map, c, root=pin_root, tracked=tracked, tracked_known=True) == args.lane]
                    piled = [c for c in unpinned if c not in own and _pile_home(cur_map, c, root=pin_root, tracked=tracked, tracked_known=True)]
                    # General: piles whose helper is off first, then a live helper's unclaimed sections.
                    general = [c for c in piled if _pile_owner(cur_map, c, live, root=pin_root, tracked=tracked, tracked_known=True) is None] + \
                        [c for c in piled if _pile_owner(cur_map, c, live, root=pin_root, tracked=tracked, tracked_known=True) is not None]
                    # Product before machinery (Operating Mandate): infrastructure follow-ups come last.
                    ordered = sorted(own, key=lambda c: c["todo_file"].startswith("todo/00-")) + \
                        sorted(general, key=lambda c: c["todo_file"].startswith("todo/00-"))
            else:
                # A section in a live helper's pile is that helper's; it returns to the builders when it stops.
                # A live pinned lane's row is that lane's; main is never kept off (the claim stops a
                # double take).
                mine = [c for c in candidates if is_main or (
                    _pile_owner(cur_map, c, live, root=pin_root, tracked=tracked, tracked_known=True) is None
                    and _pin_owner(pin_root, now_map, c, live, rows) is None)]
                ordered = [c for c in mine if is_affinity(c)] + [c for c in mine if not is_affinity(c)]
            chosen = None
            chosen_paths: list[str] = []
            chosen_protected: list[str] = []
            skipped: list[dict] = []
            for cand in ordered:
                tf, sec = cand["todo_file"], cand["section"]
                if not _todo_file_ok(tf):
                    skipped.append({"claim": f"{tf} {SEC_SIGN}{sec}", "reason": "invalid todo path"})
                    continue
                key = f"{tf} {SEC_SIGN}{sec}"
                if key in claims and claims[key].get("state") != "landed":
                    skipped.append({"claim": key, "reason": "already claimed"})
                    continue
                gone = _landed_section_missing(repo_root, handoffs_data.get("handoffs", {}), tf, sec) if is_main \
                    else None
                if gone:
                    skipped.append({"claim": key, "reason": f"landed at {str(gone['main_sha'])[:12]}, which this "
                                                            "checkout does not hold: fast-forward main"})
                    continue
                if is_main:
                    c_protected: list[str] = []
                    protected = None
                else:
                    c_protected, protected = _row_protected_paths(
                        pin_root, tf, int(sec), text=cand.get("text") if args.lane == LANE5_NAME else None)
                if protected:
                    skipped.append({"claim": key, "reason": protected})
                    continue
                if explicit_paths is not None:
                    try:
                        base_list = [*explicit_paths] if (not is_main and lanes.covers_orchestrator_only(tf)) else [tf, *explicit_paths]
                        c_paths = _validate_paths(base_list, allow_orchestrator=is_main)
                    except BusError as exc:
                        skipped.append({"claim": key, "reason": str(exc)})
                        continue
                    if args.lane == LANE5_NAME:
                        c_paths, why = _merge_lane5_inferred_paths(pin_root, now_map, cand, c_paths, corpus=snap_corpus)
                        if why:
                            skipped.append({"claim": key, "reason": why})
                            continue
                elif cand.get("paths"):
                    try:
                        base_list = [*cand["paths"]] if (not is_main and lanes.covers_orchestrator_only(tf)) else [tf, *cand["paths"]]
                        c_paths = _validate_paths(base_list, allow_orchestrator=is_main)
                    except BusError as exc:
                        skipped.append({"claim": key, "reason": str(exc)})
                        continue
                    if args.lane == LANE5_NAME:
                        c_paths, why = _merge_lane5_inferred_paths(pin_root, now_map, cand, c_paths, corpus=snap_corpus)
                        if why:
                            skipped.append({"claim": key, "reason": why})
                            continue
                else:
                    # The section as the primary checkout (pin_root, whatever checkout runs this) holds it now, not the
                    # text read when the candidate was listed: main may have tied the row to an orchestrator-only file
                    # since (todo/answers.md Q147).
                    if args.lane == LANE5_NAME:
                        text = cand.get("text") or (snap_corpus.section_text(tf, int(sec)) if snap_corpus else "")
                        if not text:
                            skipped.append({"claim": key, "reason": f"{tf} {SEC_SIGN}{sec} is not present in snapshot"})
                            continue
                    else:
                        try:
                            text = _section_text(pin_root, tf, int(sec))
                        except (OSError, UnicodeDecodeError) as exc:     # no lease is inferred from a failed read
                            skipped.append({"claim": key, "reason": f"{tf} cannot be read to infer the lease: {exc}"})
                            continue
                    c_paths, why = _infer_leased_paths(
                        pin_root, tf, text, allow_orchestrator=is_main,
                        allow_protected_handoff=(not is_main and PROTECTED_HANDOFF_ENABLED),
                        lane_map=now_map,
                    )
                    if why:
                        skipped.append({"claim": key, "reason": why})
                        continue
                if not is_main and any(lanes.covers_orchestrator_only(p) for p in c_paths):
                    skipped.append({"claim": key, "reason": "touches orchestrator-only path"})
                    continue
                # The map as it is now (this attempt's view), not as it was when the command started: main may have
                # routed a path to itself since.
                routed = _refuse_claude_routed(now_map, c_paths, is_main)
                if routed:
                    skipped.append({"claim": key, "reason": routed})
                    continue
                if _lists_overlap(c_paths, other_paths):
                    skipped.append({"claim": key, "reason": "overlaps active reservation"})
                    continue
                if not is_main:
                    try:
                        _assert_worker_record_ready(
                            cur_map, args.lane,
                            leased_paths=c_paths, section=key, todo_file=tf, status="working",
                        )
                    except BusError as exc:
                        if explicit_paths is not None:
                            raise
                        skipped.append({"claim": key, "reason": str(exc)})
                        continue
                chosen = cand
                chosen_paths = c_paths
                chosen_protected = c_protected
                break

            if chosen is None and pin_cfg.get("pin"):
                print(json.dumps({"status": "waiting-for-pin", "lane": args.lane,
                                  "reason": f"nothing in the pin ({', '.join(pin_cfg.get('pin', []))}) is claimable",
                                  "skipped": skipped[:10]}))
                return WAIT_OFFLINE_EXIT
            if chosen is None:
                print(json.dumps({"status": "no-disjoint-candidate", "lane": args.lane, "skipped": skipped[:10]}))
                return 1

            if prep is None:
                return None
            if args.lane == LANE5_NAME:
                wt_why = _worker_checkout_has_section(pin_root, prep, chosen["todo_file"], int(chosen["section"]),
                                                      snap_sig, candidates_json=cjson_path)
                if wt_why:
                    print(json.dumps({"status": "waiting-for-orchestrator", "lane": args.lane, "reason": wt_why}))
                    return WAIT_OFFLINE_EXIT
            base_sha = prep.base_sha
            key = f"{chosen['todo_file']} {SEC_SIGN}{chosen['section']}"
            _assert_worker_record_ready(
                cur_map, args.lane,
                leased_paths=chosen_paths, section=key, todo_file=chosen["todo_file"], status="working",
            )
            claim = {
                "claim_id": uuid.uuid4().hex[:10],
                "owner": args.lane,
                "todo_file": chosen["todo_file"],
                "section": chosen["section"],
                "title": chosen["title"],
                "branch": _prepared_branch(prep, repo_root, cur_map, args.lane),
                "base_sha": base_sha,
                "head_sha": base_sha,
                "leased_paths": chosen_paths,
                "protected_paths": chosen_protected,
                "state": "claimed",
                "handoff_id": None,
                "claimed_at": _now(),
                "updated_at": _now(),
                "notes": "",
            }
            claims[key] = claim
            _write_claims_checked(claims_data)
            if not is_main:
                _sync_worker_record(
                    cur_map, args.lane,
                    leased_paths=chosen_paths, section=key, todo_file=chosen["todo_file"], status="working",
                )
        print(json.dumps({"status": "claimed", "lane": args.lane, "claim": claim, "orchestrator": orch_state}))
        return 0

    with _worker_op_lock(args.lane):
        prep: _WorkerPrep | None = None
        for _ in range(SNAPSHOT_RETRIES):
            load_snapshot()
            try:
                if prep is None:
                    rc = attempt(None)
                    if rc is not None:
                        return rc
                    prep = _prepare_worker(repo_root, lane_map, args.lane, lcfg)
                return attempt(prep)
            except _SnapshotStale:
                prep = None
                continue
        raise BusError("TODO corpus changed during claim-next; retry")


def _claim_section_manual(args: argparse.Namespace, repo_root: Path, lane_map: dict, manual_entry: dict) -> int:
    _assert_manual_caller(repo_root, lane_map, args.lane)
    todo_file = args.todo.strip()
    if not _todo_file_ok(todo_file):
        raise BusError(f"invalid --todo path {todo_file!r}")
    sec = int(args.section)
    key = f"{todo_file} {SEC_SIGN}{sec}"
    explicit = _validate_paths([todo_file, *args.paths.split(",")], allow_orchestrator=True) if args.paths else None
    _warm_primary_root(repo_root)
    primary = _primary_root(repo_root)
    cur_map_pre = _load_map(primary)
    base_sha = lanes._git(primary, "rev-parse", "HEAD").decode("utf-8").strip()
    if explicit is not None:
        paths = explicit
    else:
        try:
            text = _section_text(primary, todo_file, sec)
        except (OSError, UnicodeDecodeError) as exc:
            raise BusError(f"{todo_file} cannot be read to infer the lease: {exc}") from exc
        paths, why = _infer_leased_paths(
            primary, todo_file, text, allow_orchestrator=True, allow_protected_handoff=False, lane_map=cur_map_pre,
        )
        if why:
            raise BusError(why)
    manual_wt = (primary / manual_entry["repository"]).resolve()
    check_tree = manual_wt if (manual_wt / ".git").exists() else primary
    pre_handoffs = _load_handoffs().get("handoffs", {})
    gone = _landed_section_missing(check_tree, pre_handoffs, todo_file, sec)
    if gone:
        raise BusError(f"{key} landed at {str(gone['main_sha'])[:12]} (handoff {gone.get('handoff_id')}), "
                       "which this checkout does not hold: fast-forward or rebase onto origin/main first")
    checked_landed = {
        (hid, str(h.get("main_sha") or ""))
        for hid, h in pre_handoffs.items()
        if isinstance(h, dict) and h.get("state") == "landed"
        and h.get("todo_file") == todo_file and str(h.get("section")) == str(sec)
    }
    with lanes.bus_lock():
        cur_map = _load_map(primary)
        claims_data = _load_claims()
        claims = claims_data["claims"]
        handoffs_data = _load_handoffs()
        _reap_stale_locked(cur_map, claims_data, apply=True, handoffs_data=handoffs_data)
        if key in claims and (not isinstance(claims[key], dict) or claims[key].get("state") != "landed"):
            who_holds = claims[key].get("owner") if isinstance(claims[key], dict) else "malformed claim"
            raise BusError(f"{key} is already claimed by {who_holds}")
        new_landed = {
            hid: h for hid, h in handoffs_data.get("handoffs", {}).items()
            if isinstance(h, dict) and h.get("state") == "landed"
            and h.get("todo_file") == todo_file and str(h.get("section")) == str(sec)
            and (hid, str(h.get("main_sha") or "")) not in checked_landed
        }
        if new_landed:
            gone = _landed_section_missing(check_tree, new_landed, todo_file, sec)
            if gone:
                raise BusError(f"{key} landed at {str(gone['main_sha'])[:12]} (handoff {gone.get('handoff_id')}), "
                               "which this checkout does not hold: fast-forward or rebase onto origin/main first")
        other_paths = _other_reserved_paths(cur_map, claims_data, args.lane)
        if _lists_overlap(paths, other_paths):
            raise BusError(f"requested paths {paths} overlap another active lane reservation")
        claim = {
            "claim_id": uuid.uuid4().hex[:10],
            "owner": args.lane,
            "manual": True,
            "session": str(manual_entry["session"]),
            "server": str(manual_entry.get("server") or ""),
            "pid": os.getppid(),
            "todo_file": todo_file,
            "section": sec,
            "title": key,
            "branch": "",
            "base_sha": base_sha,
            "head_sha": base_sha,
            "leased_paths": paths,
            "protected_paths": [],
            "state": "claimed",
            "handoff_id": None,
            "claimed_at": _now(),
            "updated_at": _now(),
            "notes": "",
        }
        claims[key] = claim
        _write_claims_checked(claims_data)
    print(json.dumps({"status": "claimed", "lane": args.lane, "claim": claim}))
    return 0


def cmd_claim_section(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    manual_entry = _manual_registry_entry(repo_root, args.lane)
    if manual_entry is not None:
        return _claim_section_manual(args, repo_root, lane_map, manual_entry)
    lcfg = _check_lane(lane_map, args.lane)
    is_main = args.lane == lanes.MAIN
    if is_main:
        _assert_orchestrator_caller(repo_root, lane_map)
    else:
        if lcfg.get("role") != "worker":
            raise BusError("claim-section targets main or worker lanes")
        _assert_worker_caller(repo_root, lane_map, args.lane)
    todo_file = args.todo.strip()
    if not _todo_file_ok(todo_file):
        raise BusError(f"invalid --todo path {todo_file!r}")
    if not is_main and lanes.covers_orchestrator_only(todo_file) and not (
            PROTECTED_HANDOFF_ENABLED and lanes.is_handoff_protected(todo_file)):
        raise BusError(f"path {todo_file!r} belongs exclusively to the orchestrator (main)")
    sec = int(args.section)
    key = f"{todo_file} {SEC_SIGN}{sec}"
    if args.paths:
        raw_explicit = args.paths.split(",")
        explicit_in = raw_explicit if (not is_main and lanes.covers_orchestrator_only(todo_file)) else [todo_file, *raw_explicit]
        explicit = _validate_paths(explicit_in, allow_orchestrator=is_main)
    else:
        explicit = None

    _warm_primary_root(repo_root)                  # git runs here, never under the bus lock
    snap_root = _primary_root(repo_root)
    snap_sig: tuple = ()
    tracked: set[str] | None = set()
    ready_cands: list[dict] | None = None
    snap_rows: dict[int, set[tuple[str, int]]] | None = None
    snap_corpus: dict[str, bytes] | None = None

    def load_snapshot() -> None:
        nonlocal snap_sig, tracked, ready_cands, snap_rows, snap_corpus
        if args.lane == LANE5_NAME:
            snap_sig, tracked, ready_cands, snap_rows, snap_corpus, _ = _load_lane5_snapshot(
                snap_root, load_ready=not _lane5_excluded_path(todo_file))
        else:
            snap_sig = _todo_snapshot_sig(snap_root)
            tracked = _tracked_plan_refs(snap_root)
            ready_cands = None
            snap_rows = None
            snap_corpus = None

    def admit(claims_data: dict, handoffs_data: dict) -> tuple[list[str], list[str], dict, Path]:
        """The lease, decided inside each locked attempt from one current view (the primary checkout and its lane
        map now, whatever checkout runs this and however stale it is): a lane that went live, a map, focus plan or
        section that changed since an earlier read is what decides (todo/answers.md Q147)."""
        root, now_map, live, rows = _admission_view(
            repo_root, args.lane, snap_rows=snap_rows, snap_corpus=snap_corpus)
        if _todo_snapshot_sig(root) != snap_sig:
            raise _SnapshotStale()
        _reap_stale_locked(now_map, claims_data, apply=True, handoffs_data=handoffs_data)
        cand = (_lane5_snapshot_cand(todo_file, sec, ready_cands, snap_corpus) if args.lane == LANE5_NAME
                else {"todo_file": todo_file, "section": sec, "text": _infer_section_text(root, todo_file, sec)})
        why = _retired_refusal(now_map, args.lane)
        protected_paths: list[str] = []
        if not why and not is_main:
            protected_paths, why = _row_protected_paths(
                root, todo_file, sec, text=cand.get("text") if args.lane == LANE5_NAME else None)
        if why:
            raise BusError(why)
        if explicit is not None:
            paths = explicit
            if args.lane == LANE5_NAME:
                if tracked is None:
                    raise BusError(f"{args.lane} is a helper lane and a track plan in todo/*-plan.md cannot be read")
                paths, why = _merge_lane5_inferred_paths(root, now_map, cand, paths, corpus=snap_corpus)
                if why:
                    raise BusError(why)
        else:
            if args.lane == LANE5_NAME:
                text = cand.get("text") or (snap_corpus.section_text(todo_file, sec) if snap_corpus else "")
                if not text:
                    raise BusError(f"{todo_file} {SEC_SIGN}{sec} is not present in snapshot")
            else:
                try:
                    text = _section_text(root, todo_file, sec)
                except (OSError, UnicodeDecodeError) as exc:      # no lease is inferred from a failed read
                    raise BusError(f"{todo_file} cannot be read to infer the lease: {exc}") from exc
            paths, why = _infer_leased_paths(
                root, todo_file, text, allow_orchestrator=is_main,
                allow_protected_handoff=(not is_main and PROTECTED_HANDOFF_ENABLED),
                lane_map=now_map,
            )
            if why:
                raise BusError(why)
        why = _refuse_claude_routed(now_map, paths, is_main)
        other_paths = _other_reserved_paths(now_map, claims_data, args.lane)
        why = why or _helper_refusal(now_map, args.lane, cand, live, root, rows,
                                     tracked=tracked, ready_cands=ready_cands, claims=claims_data["claims"],
                                     other_paths=other_paths, tracked_known=True, corpus=snap_corpus)
        if why:
            raise BusError(why)
        return paths, protected_paths, now_map, root

    def attempt(prep: _WorkerPrep | None) -> int | None:
        with lanes.bus_lock():
            # One current view decides the whole attempt: the map and this lane's entry as main holds them now
            # (limits, routing, record checks and the published branch alike), never the command's first read.
            claims_data = _load_claims()
            claims = claims_data["claims"]
            handoffs_data = _load_handoffs()
            paths, protected_paths, cur_map, admit_root = admit(claims_data, handoffs_data)
            cur_cfg = _check_lane(cur_map, args.lane)
            why = _admission_refusal(cur_map, handoffs_data) if cur_cfg.get("helper") else None
            if why:
                raise BusError(f"waiting-for-admission: {why}")
            if not is_main:
                in_flight = [h for h in handoffs_data.get("handoffs", {}).values()
                             if h.get("lane") == args.lane and h.get("state") in HANDOFF_ON_MAIN]
                if in_flight:
                    raise BusError(f"lane {args.lane} has handoff {in_flight[0]['handoff_id']} currently {in_flight[0]['state']} on main")
                if _has_unacked_kind(args.lane, "landed"):
                    raise BusError(f"lane {args.lane} has an unread 'landed' notification; run poll --ack and reset first")
                pending_reset = _prepared_pending_reset(prep, handoffs_data, args.lane)
                if pending_reset:
                    raise BusError(
                        f"lane {args.lane} has not reset onto landed main commit {pending_reset['main_sha'][:12]} yet; run git reset --hard {pending_reset['main_sha']}"
                    )
                st, _old = lanes.read_lane_record(cur_map, args.lane)
                if st == lanes.DAMAGED:
                    raise BusError(f"lane {args.lane} has a damaged record; inspect or clear it first")
                _, _, protected_workers = _malformed_claim_info(cur_map, claims, handoffs_data.get("handoffs", {}))
                if args.lane in protected_workers:
                    raise BusError(
                        f"cannot admit claim for {args.lane} while malformed claims obscure ownership; "
                        "inspect or repair bus/claims.json"
                    )
                my_claims = [c for c in claims.values() if isinstance(c, dict) and c.get("owner") == args.lane and c.get("state") != "landed"]
                if my_claims:
                    raise BusError(f"lane {args.lane} already holds active claim {my_claims[0]['claim_id']}")
            if key in claims and (not isinstance(claims[key], dict) or claims[key].get("state") != "landed"):
                who_holds = claims[key].get("owner") if isinstance(claims[key], dict) else "malformed claim"
                raise BusError(f"{key} is already claimed by {who_holds}")
            if is_main:
                gone = _landed_section_missing(repo_root, handoffs_data.get("handoffs", {}), todo_file, sec)
                if gone:
                    raise BusError(f"{key} landed at {str(gone['main_sha'])[:12]} (handoff {gone.get('handoff_id')}), "
                                   "which this checkout does not hold: fast-forward main, then triage again")
            other_paths = _other_reserved_paths(cur_map, claims_data, args.lane,
                                                handoffs_data.get("handoffs", {}) if is_main else None)
            if _lists_overlap(paths, other_paths):
                raise BusError(f"requested paths {paths} overlap another active lane reservation")
            if prep is None:
                return None
            if args.lane == LANE5_NAME:
                wt_why = _worker_checkout_has_section(admit_root, prep, todo_file, sec, snap_sig)
                if wt_why:
                    raise BusError(wt_why)
            base_sha = prep.base_sha
            _assert_worker_record_ready(
                cur_map, args.lane,
                leased_paths=paths, section=key, todo_file=todo_file, status="working",
            )
            claim = {
                "claim_id": uuid.uuid4().hex[:10],
                "owner": args.lane,
                "todo_file": todo_file,
                "section": sec,
                "title": key,
                "branch": _prepared_branch(prep, repo_root, cur_map, args.lane),
                "base_sha": base_sha,
                "head_sha": base_sha,
                "leased_paths": paths,
                "protected_paths": protected_paths,
                "state": "claimed",
                "handoff_id": None,
                "claimed_at": _now(),
                "updated_at": _now(),
                "notes": "",
            }
            claims[key] = claim
            _write_claims_checked(claims_data)
            if not is_main:
                _sync_worker_record(
                    cur_map, args.lane,
                    leased_paths=paths, section=key, todo_file=todo_file, status="working",
                )
        print(json.dumps({"status": "claimed", "lane": args.lane, "claim": claim}))
        return 0

    with _worker_op_lock(args.lane):
        prep: _WorkerPrep | None = None
        for _ in range(SNAPSHOT_RETRIES):
            load_snapshot()
            try:
                if prep is None:
                    rc = attempt(None)
                    if rc is not None:
                        return rc
                    prep = _prepare_worker(repo_root, lane_map, args.lane, lcfg)
                return attempt(prep)
            except _SnapshotStale:
                prep = None
                continue
        raise BusError("TODO corpus changed during claim-section; retry")


# A handoff in one of these states is on main: its worker takes no other slice until it lands or is
# rejected (assign, claim-section and claim-next all admit by this one set).
HANDOFF_ON_MAIN = ("integrating", "rolling-back")

class _WorkerPrep(NamedTuple):
    """A lane's checkout, checked and fast-forwarded outside the bus lock (see _prepare_worker)."""
    base_sha: str
    pending: dict | None
    landed: list
    branch: str            # the branch the checkout was verified on, the one a claim publishes
    worktree: str          # the checkout that was verified ("" for main, which works in the primary checkout)


@contextlib.contextmanager
def _worker_op_lock(lane: str):
    """Serialise one lane's claim and assign, so its checkout can be checked and fast-forwarded with
    git without holding the bus lock that every lane's hooks, polls and beats share."""
    d = lanes.bus_dir()
    d.mkdir(parents=True, exist_ok=True)
    fd = os.open(d / f"worker-{lane}.lock", os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def _landed_handoffs(handoffs_data: dict, lane: str) -> list:
    return sorted(
        (str(h.get("handoff_id")), str(h.get("main_sha")))
        for h in handoffs_data.get("handoffs", {}).values()
        if h.get("lane") == lane and h.get("state") == "landed"
    )


def _prepare_worker(
    repo_root: Path, lane_map: dict, lane: str, lcfg: dict, *, requested_base: str | None = None,
) -> _WorkerPrep:
    """The git half of claim and assign, run under the lane's op lock but not the bus lock: whether
    the worker still has to reset onto a landed commit, and otherwise its verified base."""
    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
    # The worktree is resolved once, against the primary checkout the map's paths are relative to, and that one
    # path is reset-checked, verified and recorded: a link redirected between them can never mix two checkouts.
    wt = None if lane == lanes.MAIN else _lane_worktree(repo_root, lane_map, lane)
    pending = _pending_worker_reset(repo_root, lane_map, lane, handoffs_data, wt=wt)
    base = "" if pending else _verify_and_prepare_worker_base(
        repo_root, lane_map, lane, lcfg, requested_base=requested_base, wt=wt,
    )
    branch = _lane_branch(lane, lcfg)
    return _WorkerPrep(base, pending, _landed_handoffs(handoffs_data, lane), branch, str(wt or ""))


def _lane_worktree(repo_root: Path, lane_map: dict, lane: str) -> Path:
    """LANE's worktree as the map names it: relative to the primary checkout, whatever checkout runs this."""
    return _worktree_path(_primary_root(repo_root), lane_map, lane)


def _lane_branch(lane: str, cfg: dict) -> str:
    return str(cfg.get("branch") or ("main" if lane == lanes.MAIN else f"lane/{lane}"))


def _prepared_branch(prep: _WorkerPrep, repo_root: Path, cur_map: dict, lane: str) -> str:
    """The branch a claim publishes: the one its checkout was verified on, provided main's lane map still names
    that branch and that checkout now. A branch or worktree the map changed meanwhile was never verified, so the
    claim is refused, not published for a checkout the lane no longer works in."""
    now = _lane_branch(lane, _check_lane(cur_map, lane))
    if now != prep.branch:
        raise BusError(f"lane {lane}'s branch changed from {prep.branch!r} to {now!r} while its checkout was "
                       "prepared; set the lane up on the new branch, then claim again")
    if lane != lanes.MAIN:
        wt = str(_lane_worktree(repo_root, cur_map, lane))
        if wt != prep.worktree:
            raise BusError(f"lane {lane}'s worktree moved from {prep.worktree} to {wt} while its checkout was "
                           "prepared; set the lane up in the new worktree, then claim again")
    return prep.branch


def _prepared_pending_reset(prep: _WorkerPrep | None, handoffs_data: dict, lane: str) -> dict | None:
    """In the publishing pass, the reset verdict the preparation reached, provided the lane's landed
    handoffs did not change meanwhile. None in the validate-only pass."""
    if prep is None:
        return None
    if _landed_handoffs(handoffs_data, lane) != prep.landed:
        raise BusError(f"lane {lane} landed handoffs changed while its checkout was prepared; retry")
    return prep.pending


def _verify_and_prepare_worker_base(
    repo_root: Path,
    lane_map: dict,
    lane: str,
    lcfg: dict,
    *,
    requested_base: str | None = None,
    wt: Path | None = None,
) -> str:
    """Validate checkout identity/branch/cleanliness and synchronize worker HEAD to a verified main base. WT, when
    given, is the worktree already resolved by the caller, verified exactly as the caller will record it."""
    if lane == lanes.MAIN:
        return _git_output(repo_root, "rev-parse", "--verify", "HEAD^{commit}")
    if wt is None:
        wt = _lane_worktree(repo_root, lane_map, lane)
    if not (wt / ".git").exists():
        raise BusError(f"worker worktree {wt} is missing; run bash scripts/lane.sh setup-worktrees first")
    wt_common = lanes._rev_path(wt, "--path-format=absolute", "--git-common-dir").resolve()
    repo_common = lanes._rev_path(repo_root, "--path-format=absolute", "--git-common-dir").resolve()
    if wt_common != repo_common:
        raise BusError(f"worker worktree {wt} belongs to {wt_common}, not repository {repo_common}")
    expected_branch = str(lcfg.get("branch") or f"lane/{lane}")
    cur_branch = _git_output(wt, "rev-parse", "--abbrev-ref", "HEAD")
    if cur_branch != expected_branch:
        raise BusError(
            f"worker {lane} checkout is on branch {cur_branch!r}, expected {expected_branch!r}"
        )
    dirty = _git_output(wt, "status", "--porcelain", "--untracked-files=no")
    if dirty:
        raise BusError(f"worker {lane} worktree has uncommitted tracked changes; commit or clean first")
    wt_head = _git_output(wt, "rev-parse", "--verify", "HEAD^{commit}")
    main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
    main_ref = f"refs/heads/{main_branch}"
    main_target = main_ref if _git_ok(repo_root, "show-ref", "--verify", "--quiet", main_ref) else "HEAD"
    main_head = _git_output(repo_root, "rev-parse", "--verify", f"{main_target}^{{commit}}")
    if requested_base:
        req_sha = _git_output(wt, "rev-parse", "--verify", f"{requested_base}^{{commit}}")
        if not _git_ok(repo_root, "merge-base", "--is-ancestor", req_sha, main_head):
            raise BusError(
                f"--base-sha {req_sha[:12]} is not on main ({main_head[:12]}); base must be an ancestor of main"
            )
        if req_sha != wt_head:
            if _git_ok(wt, "merge-base", "--is-ancestor", wt_head, req_sha):
                _git_output(wt, "merge", "--ff-only", req_sha)
                wt_head = _git_output(wt, "rev-parse", "--verify", "HEAD^{commit}")
            else:
                raise BusError(
                    f"--base-sha {req_sha[:12]} cannot fast-forward worker {lane} HEAD ({wt_head[:12]}) cleanly"
                )
        return wt_head
    if not _git_ok(repo_root, "merge-base", "--is-ancestor", wt_head, main_head):
        raise BusError(
            f"worker {lane} branch ({wt_head[:12]}) has unlanded commits ahead of main ({main_head[:12]}); reset cleanly first"
        )
    if wt_head != main_head:
        _git_output(wt, "merge", "--ff-only", main_head)
    return _git_output(wt, "rev-parse", "--verify", "HEAD^{commit}")


def cmd_assign(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    lcfg = _check_lane(lane_map, args.lane)
    if args.lane == lanes.MAIN or lcfg.get("role") != "worker":
        raise BusError("assign targets a worker lane")
    todo_file = args.todo.strip()
    if not _todo_file_ok(todo_file):
        raise BusError(f"invalid --todo path {todo_file!r}")
    if lanes.covers_orchestrator_only(todo_file) and not (
            PROTECTED_HANDOFF_ENABLED and lanes.is_handoff_protected(todo_file)):
        raise BusError(f"path {todo_file!r} belongs exclusively to the orchestrator (main)")
    raw_assign_paths = args.paths.split(",")
    assign_in = raw_assign_paths if lanes.covers_orchestrator_only(todo_file) else [todo_file, *raw_assign_paths]
    base_paths = _validate_paths(assign_in)
    sec = int(args.section)
    key = f"{todo_file} {SEC_SIGN}{sec}"
    _warm_primary_root(repo_root)                  # git runs here, never under the bus lock
    snap_root = _primary_root(repo_root)
    snap_sig: tuple = ()
    tracked: set[str] | None = set()
    ready_cands: list[dict] | None = None
    snap_rows: dict[int, set[tuple[str, int]]] | None = None
    snap_corpus: dict[str, bytes] | None = None

    def load_snapshot() -> None:
        nonlocal snap_sig, tracked, ready_cands, snap_rows, snap_corpus
        if args.lane == LANE5_NAME:
            snap_sig, tracked, ready_cands, snap_rows, snap_corpus, _ = _load_lane5_snapshot(
                snap_root, load_ready=not _lane5_excluded_path(todo_file))
        else:
            snap_sig = _todo_snapshot_sig(snap_root)
            tracked = _tracked_plan_refs(snap_root)
            ready_cands = None
            snap_rows = None
            snap_corpus = None

    def lane_refusal(claims_data: dict, handoffs_data: dict) -> tuple[str | None, dict, list[str], list[str], Path]:
        # Read again inside each locked attempt, from one current view: a lane that went live, or a map or focus
        # plan that changed, after an earlier read is what decides.
        root, now_map, live, rows = _admission_view(
            repo_root, args.lane, snap_rows=snap_rows, snap_corpus=snap_corpus)
        if _todo_snapshot_sig(root) != snap_sig:
            raise _SnapshotStale()
        _reap_stale_locked(now_map, claims_data, apply=True, handoffs_data=handoffs_data)
        cand = (_lane5_snapshot_cand(todo_file, sec, ready_cands, snap_corpus) if args.lane == LANE5_NAME
                else {"todo_file": todo_file, "section": sec, "text": _infer_section_text(root, todo_file, sec)})
        eff_paths = base_paths
        if args.lane == LANE5_NAME:
            if tracked is None:
                return f"{args.lane} is a helper lane and a track plan in todo/*-plan.md cannot be read", now_map, base_paths, [], root
            eff_paths, why_merge = _merge_lane5_inferred_paths(root, now_map, cand, base_paths, corpus=snap_corpus)
            if why_merge:
                return why_merge, now_map, base_paths, [], root
        other_paths = _other_reserved_paths(now_map, claims_data, args.lane)
        protected_paths, why_prot = _row_protected_paths(
            root, todo_file, sec, text=cand.get("text") if args.lane == LANE5_NAME else None)
        return (_retired_refusal(now_map, args.lane)
                or why_prot
                or _refuse_claude_routed(now_map, eff_paths, False)   # the map as it is now, not at the command's start
                or _helper_refusal(now_map, args.lane, cand, live, root, rows,
                                   tracked=tracked, ready_cands=ready_cands, claims=claims_data["claims"],
                                   other_paths=other_paths, tracked_known=True, corpus=snap_corpus)), now_map, eff_paths, protected_paths, root

    def attempt(prep: _WorkerPrep | None) -> int | None:
        with lanes.bus_lock():
            # One current view decides the whole attempt (see claim-section): limits, record checks, the branch.
            claims_data = _load_claims()
            claims = claims_data["claims"]
            handoffs_data = _load_handoffs()
            why, cur_map, paths, protected_paths, admit_root = lane_refusal(claims_data, handoffs_data)
            cur_cfg = None if why else _check_lane(cur_map, args.lane)
            if why:
                raise BusError(why)
            why = _admission_refusal(cur_map, handoffs_data) if cur_cfg.get("helper") else None
            if why:
                raise BusError(f"waiting-for-admission: {why}")
            in_flight = [h for h in handoffs_data.get("handoffs", {}).values()
                         if h.get("lane") == args.lane and h.get("state") in HANDOFF_ON_MAIN]
            if in_flight:
                raise BusError(f"lane {args.lane} has handoff {in_flight[0]['handoff_id']} currently {in_flight[0]['state']} on main")
            if _has_unacked_kind(args.lane, "landed"):
                raise BusError(f"lane {args.lane} has an unread 'landed' notification; run poll --ack and reset first")
            pending_reset = _prepared_pending_reset(prep, handoffs_data, args.lane)
            if pending_reset:
                raise BusError(
                    f"lane {args.lane} has not reset onto landed main commit {pending_reset['main_sha'][:12]} yet; worker must reset before assign"
                )
            st, _old = lanes.read_lane_record(cur_map, args.lane)
            if st == lanes.DAMAGED:
                raise BusError(f"lane {args.lane} has a damaged record; inspect or clear it first")
            _, _, protected_workers = _malformed_claim_info(cur_map, claims, handoffs_data.get("handoffs", {}))
            if args.lane in protected_workers:
                raise BusError(
                    f"cannot assign claim to {args.lane} while malformed claims obscure ownership; "
                    "inspect or repair bus/claims.json"
                )
            for existing in claims.values():
                if isinstance(existing, dict) and existing.get("owner") == args.lane and existing.get("state") != "landed":
                    raise BusError(f"lane {args.lane} already has active claim {existing['todo_file']} {SEC_SIGN}{existing['section']}")
            if key in claims and (not isinstance(claims[key], dict) or claims[key].get("state") != "landed"):
                who_holds = claims[key].get("owner") if isinstance(claims[key], dict) else "malformed claim"
                raise BusError(f"{key} is already claimed by {who_holds}")
            other_paths = _other_reserved_paths(cur_map, claims_data, args.lane)
            if _lists_overlap(paths, other_paths):
                raise BusError(f"requested paths {paths} overlap another active lane reservation")

            if prep is None:
                return None
            if args.lane == LANE5_NAME:
                wt_why = _worker_checkout_has_section(admit_root, prep, todo_file, sec, snap_sig)
                if wt_why:
                    raise BusError(wt_why)
            base_sha = prep.base_sha
            _assert_worker_record_ready(
                cur_map, args.lane,
                leased_paths=paths, section=key, todo_file=todo_file, status="working",
            )
            claim = {
                "claim_id": uuid.uuid4().hex[:10],
                "owner": args.lane,
                "todo_file": todo_file,
                "section": sec,
                "title": key,
                "branch": _prepared_branch(prep, repo_root, cur_map, args.lane),
                "base_sha": base_sha,
                "head_sha": base_sha,
                "leased_paths": paths,
                "protected_paths": protected_paths,
                "state": "assigned",
                "handoff_id": None,
                "claimed_at": _now(),
                "updated_at": _now(),
                "assign_notified_at": None,
                "notes": args.notes or "",
            }
            claims[key] = claim
            _write_claims_checked(claims_data)
            _sync_worker_record(
                cur_map, args.lane,
                leased_paths=paths, section=key, todo_file=todo_file, status="working",
            )
            _post_message_once(args.lane, lanes.MAIN, "assign", {
                "claim": claim,
                "base_sha": base_sha,
                "notes": args.notes or "",
            }, event_id=f"assign:{claim['claim_id']}")
            claim["assign_notified_at"] = _now()
            _write_claims_checked(claims_data)
        print(json.dumps({"status": "assigned", "lane": args.lane, "claim": claim}))
        return 0

    with _worker_op_lock(args.lane):
        prep: _WorkerPrep | None = None
        for _ in range(SNAPSHOT_RETRIES):
            load_snapshot()
            try:
                if prep is None:
                    rc = attempt(None)
                    if rc is not None:
                        return rc
                    prep = _prepare_worker(repo_root, lane_map, args.lane, lcfg, requested_base=args.base_sha)
                return attempt(prep)
            except _SnapshotStale:
                prep = None
                continue
        raise BusError("TODO corpus changed during assign; retry")


def cmd_expand_lease(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _check_lane(lane_map, args.lane)
    is_main = args.lane == lanes.MAIN
    if is_main:
        _assert_orchestrator_caller(repo_root, lane_map)
    else:
        _assert_worker_caller(repo_root, lane_map, args.lane)
    extra = _validate_paths(args.paths.split(","), allow_orchestrator=is_main)
    if not extra:
        raise BusError("--paths must name at least one path")
    routed = _refuse_claude_routed(lane_map, extra, is_main)
    if routed:
        raise BusError(routed)
    with lanes.bus_lock():
        claims_data = _load_claims()
        claims = claims_data["claims"]
        _, _, protected_workers = _malformed_claim_info(lane_map, claims, _load_handoffs().get("handoffs", {}))
        if args.lane in protected_workers:
            raise BusError(f"cannot expand lease for {args.lane} while malformed claims obscure ownership; inspect or repair bus/claims.json")
        mine = [(k, c) for k, c in claims.items()
                if isinstance(c, dict) and c.get("owner") == args.lane and c.get("state") in ("claimed", "assigned", "fix-requested")]
        if not mine:
            raise BusError(f"lane {args.lane} has no active claim to expand")
        key, claim = mine[0]
        other_paths = _other_reserved_paths(lane_map, claims_data, args.lane)
        if _lists_overlap(extra, other_paths):
            raise BusError(f"cannot expand lease: {extra} overlaps another active lane")
        merged = _collapse_paths([*_effective_claim_lease(lane_map, args.lane, claim), *extra])
        _assert_worker_record_ready(
            lane_map, args.lane,
            leased_paths=merged, section=key, todo_file=claim["todo_file"], status="working",
        )
        claim["leased_paths"] = merged
        claim["updated_at"] = _now()
        _write_claims_checked(claims_data)
        if not is_main:
            _sync_worker_record(
                lane_map, args.lane,
                leased_paths=merged, section=key, todo_file=claim["todo_file"], status="working",
            )
    print(json.dumps({"status": "expanded", "lane": args.lane, "leased_paths": merged}))
    return 0


MAX_MANIFEST_LINE = 1 << 20


def _iter_bounded_manifest_lines(
    stream,
    manifest: Path,
    *,
    max_line: int = MAX_MANIFEST_LINE,
    require_full_size: bool = False,
    oversized_cls=BusError,
):
    """Yield raw LF-delimited byte lines from an unbuffered binary regular-file stream in O(n) time
    and O(max_line) memory. Rejects any single record exceeding `max_line` before materializing it.
    When `require_full_size` is True, reads exactly the initial `fstat` byte range and raises BusRetry
    if EOF arrives early."""
    if require_full_size:
        try:
            initial_size = os.fstat(stream.fileno()).st_size
        except OSError as exc:
            raise BusRetry(f"cannot stat Astra review manifest {manifest} ({exc}); retry handoff")
    else:
        initial_size = None
    bytes_read = 0
    parts: list[bytes] = []
    parts_len = 0
    while True:
        if initial_size is not None:
            if bytes_read >= initial_size:
                break
            to_read = min(65536, initial_size - bytes_read)
        else:
            to_read = 65536
        chunk = stream.read(to_read)
        if not chunk:
            if initial_size is not None and bytes_read < initial_size:
                raise BusRetry(
                    f"Astra review manifest {manifest} shrank during capture "
                    f"({bytes_read} < {initial_size} bytes); retry handoff"
                )
            break
        bytes_read += len(chunk)
        pos = 0
        n = len(chunk)
        while pos < n:
            nl = chunk.find(b"\n", pos)
            if nl < 0:
                frag = chunk[pos:]
                parts_len += len(frag)
                if parts_len > max_line:
                    raise oversized_cls(
                        f"Astra review manifest {manifest} has an oversized line "
                        f"(>{max_line} bytes); repair or truncate the damaged line"
                    )
                parts.append(frag)
                break
            seg = chunk[pos:nl + 1]
            if parts:
                if parts_len + len(seg) > max_line:
                    raise oversized_cls(
                        f"Astra review manifest {manifest} has an oversized line "
                        f"(>{max_line} bytes); repair or truncate the damaged line"
                    )
                parts.append(seg)
                raw_line = b"".join(parts)
                parts.clear()
                parts_len = 0
            else:
                if len(seg) > max_line:
                    raise oversized_cls(
                        f"Astra review manifest {manifest} has an oversized line "
                        f"(>{max_line} bytes); repair or truncate the damaged line"
                    )
                raw_line = seg
            yield raw_line
            pos = nl + 1
    if parts:
        yield b"".join(parts)


def _open_regular_read(path: Path, label: str, *, binary: bool = False, buffering: int = -1):
    """Open `path` for reading with O_NOFOLLOW|O_NONBLOCK and S_ISREG validation so a FIFO/symlink
    never hangs a locked handoff or import. Returns None when the path does not exist."""
    try:
        fd = os.open(str(path), os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except FileNotFoundError:
        return None
    except OSError as exc:
        raise BusError(f"{label} {path} cannot be opened as a regular file ({exc})") from None
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise BusError(f"{label} {path} is not a regular file")
        fh = (
            os.fdopen(fd, "rb", buffering=buffering)
            if binary
            else os.fdopen(fd, "r", buffering=buffering, encoding="utf-8", errors="replace")
        )
        fd = -1
        return fh
    finally:
        if fd >= 0:
            os.close(fd)


def _validate_astra_receipts(
    git_tree: Path,
    todo_file: str,
    section: int,
    base_sha: str,
    head_sha: str,
    receipts: list[str],
    claim_base: str = "",
) -> tuple[list[str], list[dict], bool, tuple[list[str], int], list[dict]]:
    """Validate a worker's review chain against codex-dispatch.sh manifest, log, and .done artifacts.

    Returns (job ids, receipt lines, review_carry, (section jobs, torn lines) as _section_jobs reads them from the
    same read of the manifest): the section's newest plan, and the chain the stamp gate on
    main would judge, selected from the worker's manifest (never from the ids the worker chose, which could
    leave out a newer blocking pass): the newest round, the newest performance pass and the newer of the newest
    completion and reconciliation, each checked, clean (none or P3) and at the handoff head. At the pass cap the
    stamp gate waives levels it reads from main's own spend, which holds none of the worker's, so such a section
    hands off on its plan alone with review_carry False and no lines: main reviews it on its own budget.
    Each line carries `carry_base`, the base whose change to the line's head was reviewed, so
    `integrate-import` can match it to the integrated range. A chain the spiral detector stopped carries no round
    (the stamp gate needs none after a stop); its stop records are returned last, for the import to append to
    main's stop ledger.

    `claim_base` is the base the claim recorded. A handoff whose `base_sha` is later (the worker rebased onto
    main) keeps a pass whose head is the pre-rebase head when the rebase made exactly the reviewed change
    (review_pin.same_transition); otherwise the worker runs the pass again on the new head.
    """
    claim_base = claim_base or base_sha
    if not receipts:
        raise BusError("handoff requires --astra-receipts naming the section's plan jobId from "
                       ".claude/overnight/reviews/manifest.jsonl")
    reviews_dir = (git_tree / ".claude" / "overnight" / "reviews").resolve()
    manifest = reviews_dir / "manifest.jsonl"
    stream = _open_regular_read(manifest, "Astra review manifest", binary=True, buffering=0)
    if stream is None:
        raise BusError(f"missing Astra review manifest {manifest}; run the review passes via scripts/codex-dispatch.sh before handoff")
    review_pin = _load_review_pin()
    if review_pin is None:
        stream.close()
        raise BusError(f"missing {HERE / 'review_pin.py'}; cannot verify Astra transcript verdicts")
    # One decode of the worker's manifest, streamed in raw binary over the exact initial byte range so
    # LF-delimited JSON decoding matches review_pin._newest_first and mid-capture truncation raises BusRetry.
    by_job: dict[str, dict] = {}
    named_ids = set(receipts)
    section_jobs = _SectionJobs(todo_file, str(section), review_pin)
    section_entries: list[dict | None] = []
    manifest_root = review_pin._checkout_of(manifest)

    def _consume_manifest_line(raw_b: bytes) -> None:
        ln = raw_b.decode("utf-8", errors="replace")
        s = ln.strip()
        if not s:
            return
        try:
            obj = json.loads(s)
        except ValueError:
            section_jobs.torn_line(ln.rstrip("\n"))
            if review_pin.unreadable_line_may_be(ln.rstrip("\n"), todo_file):
                section_entries.append(None)
            return
        section_jobs.row(obj)
        if isinstance(obj, dict) and section_jobs.ours(obj):
            section_entries.append(obj)
        jid = str(obj.get("jobId") or "").strip() if isinstance(obj, dict) else ""
        if jid and (jid in named_ids or section_jobs.ours(obj)):
            by_job[jid] = obj

    with stream:
        for raw_line in _iter_bounded_manifest_lines(
            stream, manifest, require_full_size=True, oversized_cls=BusError,
        ):
            _consume_manifest_line(raw_line)
    section_rows = [e for e in section_entries if isinstance(e, dict)]
    start_memo: list[str] = []

    def _covering_start() -> str:
        """Where codex-dispatch.sh pins this section's passes: the start its first plan named. A follow-up
        claim on a section already under review (a fix round after main's review) is based at main's tip, but
        the dispatcher refuses that base and reviews from the section start instead (convergent review). Such
        a pass covers the handoff range when the start is an ancestor of the claim base, so it is accepted;
        anything else stays refused. Before this, a fix-round handoff was refused on either base (lane-1,
        the environment-variable fix round, 2026-12-01)."""
        if not start_memo:
            found = ""
            try:
                raw = str(review_pin.section_start_in(
                    reversed(section_entries), todo_file, section, root=manifest_root,
                ) or "").strip()
            except Exception:  # fail-direction: no start read means only the claim base is accepted
                raw = ""
            if raw and _git_ok(git_tree, "cat-file", "-e", f"{raw}^{{commit}}"):
                full = _git_output(git_tree, "rev-parse", "--verify", f"{raw}^{{commit}}")
                if full != claim_base and _git_ok(git_tree, "merge-base", "--is-ancestor", full, claim_base):
                    found = full
            start_memo.append(found)
        return start_memo[0]

    def _base_accepted(b: str) -> bool:
        return bool(b) and (b in (base_sha, claim_base) or b == _covering_start())

    def _spend() -> tuple[int, int, int]:
        """(passes spent, pass cap, closing cap) for the section, computed directly from the immutable
        `section_rows` snapshot read once at entry (never reopening `manifest` on disk, eliminating TOCTOU
        replacement/rewrite races). Any read/pin error propagates as BusRetry (exit 75)."""
        try:
            pin = review_pin.load_pin()
            changed = _git_output(git_tree, "diff", "--name-only", "-z", _covering_start() or base_sha, head_sha)
            paths = tuple(p for p in changed.split("\0") if p)
            deep = (pin["deep_pass_cap"] != pin["pass_cap"]
                    and review_pin.section_is_deep_in(pin, reversed(section_rows), todo_file, section, paths))
            cap = int(pin["deep_pass_cap"] if deep else pin["pass_cap"])
            closing = int(pin.get("closing_cap") or 0)
            root = review_pin._checkout_of(manifest)
            spent = int(review_pin.spent_passes_in(
                reversed(section_rows), todo_file, section, root=root, cap=cap + closing + 1,
            ))
            return spent, cap, closing
        except Exception as exc:  # fail-closed: an indeterminate spend must not make a capped chain importable
            raise BusRetry(
                f"review spend for {todo_file} section {section} could not be read ({exc}); retry handoff"
            ) from exc

    place_memo: dict[str, str] = {}
    index_memo: dict[str, str] = {}

    def _index_name(commit: str) -> str:
        if commit not in index_memo:
            index_memo[commit] = _clean_index_name(git_tree, commit)
        return index_memo[commit]

    def _place(rec_head: str) -> str:
        """_placed, once per head: the passes of a chain at one head share the answer."""
        if rec_head not in place_memo:
            place_memo[rec_head] = _placed(rec_head)
        return place_memo[rec_head]

    def _placed(rec_head: str) -> str:
        """The base whose change to `rec_head` stands for the handoff's change, or "" when none does. At the
        handoff head it is the handoff base. A pass from before a rebase is carried when the rebase made exactly
        the reviewed change,
        compared from where that pass's range met main (the merge base, so a second rebase after a fresh review
        compares the fresh range) or from the claim base (a fix-round claim based on the worker's own head)."""
        if not rec_head:
            return ""
        if rec_head == head_sha:
            return base_sha
        if _git_ok(git_tree, "merge-base", "--is-ancestor", rec_head, head_sha):
            return ""                            # an earlier head of this range: read before a later fix
        candidates = []
        meet = _git_try(git_tree, "merge-base", rec_head, base_sha) or ""
        for cand in (meet, claim_base):
            if cand and cand not in candidates and _git_ok(git_tree, "merge-base", "--is-ancestor", cand, rec_head):
                candidates.append(cand)
        for cand in candidates:
            try:
                if review_pin.same_transition(git_tree, cand, rec_head, base_sha, head_sha):
                    return cand
            except Exception as exc:  # fail-direction: an unanswered comparison carries nothing
                raise BusError(f"the rebased change of {rec_head[:12]} could not be compared ({exc})") from exc
        return ""

    def _check(rid: str, rec: dict) -> str:
        """Validate one receipt; return the base whose change to its head was reviewed (its carry base)."""
        if rec.get("rc") != 0 or rec.get("pass_checked") is not True:
            raise BusError(f"Astra receipt {rid!r} did not pass cleanly (rc={rec.get('rc')}, pass_checked={rec.get('pass_checked')})")
        if str(rec.get("route") or "").strip() != "codex-dispatch.sh":
            raise BusError(f"Astra receipt {rid!r} has invalid route {rec.get('route')!r}; must come from codex-dispatch.sh")
        if rec.get("done_file") is not True:
            raise BusError(f"Astra receipt {rid!r} is missing done_file=true marker")
        prompt_sha = str(rec.get("prompt_sha256") or "").strip()
        if not re.fullmatch(r"[0-9a-f]{64}", prompt_sha):
            raise BusError(f"Astra receipt {rid!r} has invalid prompt_sha256 {prompt_sha!r}")
        highest = str(rec.get("highest") or "").strip()
        # A plan pass reviews the design before the code, so its findings are what the code then fixes; the
        # round on the handed-off head is the pass that must end below blocking (lanes 2 and 3, 2026-12-01:
        # every handoff whose plan found a P2 was refused after a clean round). The stamp gate on main reads
        # passes the same way.
        is_plan = str(rec.get("kind") or "").strip() == "plan"
        allowed = ("none", "P3", "P2", "P1") if is_plan else ("none", "P3")
        if highest not in allowed:
            raise BusError(f"Astra receipt {rid!r} has blocking/missing severity {rec.get('highest')!r}")
        log_raw = str(rec.get("logFile") or "").strip()
        if not log_raw:
            raise BusError(f"Astra receipt {rid!r} is missing logFile")
        log_path = Path(_worker_path(log_raw, git_tree, review_pin)).resolve()
        if not log_path.is_relative_to(reviews_dir) or log_path == reviews_dir:
            raise BusError(f"Astra receipt {rid!r} logFile {log_raw!r} resolves outside {reviews_dir}")
        if not log_path.is_file():
            raise BusError(f"Astra receipt {rid!r} transcript file {log_path} is missing")
        done_path = Path(str(log_path) + ".done")
        try:
            done_status = review_pin.published_status(str(done_path))
        except review_pin.Refused as exc:
            raise BusError(f"Astra receipt {rid!r} done file {done_path} could not be read: {exc}") from None
        if done_status != "0":
            raise BusError(f"Astra receipt {rid!r} done file {done_path} does not report rc 0 (got {done_status!r})")
        # Stream the transcript once in bounded memory: check Turn completed (rc=0) and keep only
        # the bounded last final response (rejecting truncated responses).
        saw_turn_ok = False
        kept: list[str] = []
        size = 0
        seen_hdr = False
        truncated = False
        try:
            for raw in review_pin._transcript_lines(log_path):
                if "Turn completed (rc=0)" in raw:
                    saw_turn_ok = True
                for line in raw.splitlines() or [""]:
                    if line.strip() == review_pin.REVIEW_HEADER:
                        kept, size, seen_hdr, truncated = [], 0, True, False
                    elif seen_hdr:
                        if size < review_pin.FINAL_RESPONSE_MAX:
                            kept.append(line)
                            size += len(line) + 1
                        else:
                            truncated = True
        except OSError as exc:
            raise BusError(f"Astra receipt {rid!r} transcript {log_path} could not be read: {exc}") from None
        if not saw_turn_ok:
            raise BusError(f"Astra receipt {rid!r} transcript lacks 'Turn completed (rc=0)'")
        if truncated:
            raise BusError(f"Astra receipt {rid!r} transcript final response exceeded {review_pin.FINAL_RESPONSE_MAX} bytes")
        final_resp = "\n".join(kept) if seen_hdr else ""
        if not final_resp:
            raise BusError(f"Astra receipt {rid!r} transcript lacks '{review_pin.REVIEW_HEADER}' final response heading")
        parsed_highest = review_pin.highest(final_resp)
        if not parsed_highest:
            raise BusError(f"Astra receipt {rid!r} transcript has missing or conflicting HIGHEST verdict line")
        counted, why = receipt_counted_level(final_resp, parsed_highest, rec, is_plan)
        if not counted:
            raise BusError(f"Astra receipt {rid!r} {why}")
        if counted in ("P1", "P2") and not is_plan:
            raise BusError(f"Astra receipt {rid!r} transcript counts blocking level {counted}")
        if counted != highest:
            raise BusError(
                f"Astra receipt {rid!r} transcript counts {counted!r}, receipt records {highest!r}"
            )
        if str(rec.get("todo") or "").strip() != todo_file:
            raise BusError(f"Astra receipt {rid!r} targets {rec.get('todo')!r}, expected {todo_file!r}")
        rec_sec = rec.get("section")
        if rec_sec is None or int(rec_sec) != int(section):
            raise BusError(f"Astra receipt {rid!r} targets section {rec_sec!r}, expected {section}")
        kind = str(rec.get("kind") or "").strip()
        if kind == "plan":
            plan_head = str(review_pin.plan_start(rec) if rec.get("head") else "").strip()
            if not (_base_accepted(plan_head)
                    or (plan_head and _git_ok(git_tree, "merge-base", "--is-ancestor", plan_head, base_sha))):
                raise BusError(f"Astra plan receipt {rid!r} reviewed head {plan_head[:12]!r}, expected base {base_sha[:12]}")
            return ""
        rec_head = str(rec.get("head") or "").strip()
        rec_base = str(rec.get("base") or "").strip()
        if not _base_accepted(rec_base):
            raise BusError(f"Astra {kind} receipt {rid!r} used base {rec_base[:12]!r}, expected {base_sha[:12]}")
        if not review_pin.worktree_is_clean(rec):
            raise BusError(f"Astra {kind} receipt {rid!r} read uncommitted changes (worktree_sha256 != CLEAN_WORKTREE); re-run it on a clean commit")
        if str(rec.get("index_tree") or "").strip() != _index_name(rec_head or head_sha):
            raise BusError(f"Astra {kind} receipt {rid!r} index_tree mismatches {rec_head[:12]} tree; re-run it cleanly")
        carry = _place(rec_head)
        if not carry:
            raise BusError(f"Astra {kind} receipt {rid!r} reviewed head {rec_head[:12]!r}, expected handoff --head "
                           f"{head_sha[:12]} (a rebase keeps a pass only when it makes exactly the reviewed change)")
        return carry

    try:
        found, readable = review_pin.newest_receipts_in(
            reversed(section_entries), todo_file, section, PASS_KINDS_ALL, root=manifest_root,
        )
    except Exception as exc:  # fail-direction: an unreadable manifest proves no chain
        raise BusError(f"the review chain of {todo_file} section {section} could not be read from {manifest} ({exc})") from exc
    plan = found.get("plan", (None, 0))[0]
    if plan is None:
        raise BusError("handoff needs a passing 'plan' receipt for the section in the worker manifest")
    plan_id = str(plan.get("jobId") or "").strip()
    named = [r for r in receipts if str((by_job.get(r) or {}).get("kind") or "") == "plan"]
    for rid in receipts:
        if rid not in by_job:
            raise BusError(f"Astra receipt {rid!r} not found in {manifest}")
    if not named:
        raise BusError("handoff --astra-receipts must include a passing 'plan' receipt")
    if any(r != plan_id for r in named):
        raise BusError(f"handoff names plan {named[0]!r}, but the section's newest plan is {plan_id!r}; a newer "
                       "plan is the one the stamp gate on main reads")
    _check(plan_id, plan)
    plan_line = _worker_paths(plan, git_tree, review_pin)
    if not review_pin.receipt_complete(plan_line):
        raise BusError(f"Astra plan receipt {plan_id!r} is not complete as main reads it (its published status or "
                       "its broker's is not 0); dispatch the plan again")
    spent, cap, closing = _spend()
    exhausted = closing > 0 and spent >= cap + closing
    capped = spent >= cap
    completion, c_age = found.get("completion", (None, 0))
    reconciliation, r_age = found.get("reconciliation", (None, 0))
    final_kind, final = (("reconciliation", reconciliation)
                         if completion is not None and reconciliation is not None and r_age < c_age
                         else ("completion", completion))
    try:
        stops = list(review_pin.stop_records(manifest, todo_file, section))
    except review_pin.Refused as exc:
        raise BusError(f"cannot read spiral-stop ledger for {manifest}: {exc}") from None
    if capped or exhausted:
        # Past the pass cap the dispatcher runs no round (and past the closing cap nothing), so the stamp gate
        # waives levels it reads from main's own spend. Main's manifest holds none of the worker's spend, so a
        # waived pass cannot carry: such a section hands off on its plan and main reviews it on its own budget,
        # while still carrying any recorded spiral-stop obligations so main's stamp gate enforces their filing.
        return [plan_id], [], False, ([], 0), stops
    # A chain the spiral detector stopped runs no further round, and the stamp gate then needs no round
    # (section_commit_gate, `stopped`). Asking the same question here, of the worker's ledger, is what lets such
    # a section hand off at all (lanes 3 and 6, 2026-12-08: both sat finished and refused). The stop records go
    # with the chain, so main's gate reads the same stop and still requires what it left open to be filed.
    try:
        stop = review_pin.active_stop_from(
            stops, section_rows, todo_file, section, review_pin.load_pin(), root=manifest_root,
        )
    except Exception:  # fail-direction: an unread pin/clearance keeps the round required
        stop = None
    chain = ([] if stop else [("round", found.get("round", (None, 0))[0])]) + [
        ("performance", found.get("performance", (None, 0))[0]),
        (final_kind, final)]
    if not readable and any(rec is None for _, rec in chain):
        raise BusError(f"{manifest} has an unreadable line that may be a pass of this section, and a pass of the "
                       "chain is not found before it; dispatch that pass again")
    carries: dict[str, str] = {}
    for kind, rec in chain:
        if rec is None:
            raise BusError(f"handoff needs a passing {kind!r} pass for {head_sha[:12]} in {manifest} "
                           "(the whole chain: round, performance, completion, and reconciliation after gaps)")
        rid = str(rec.get("jobId") or "").strip()
        carries[rid] = _check(rid, rec)

    # The chain goes with the handoff, oldest first as the worker's manifest holds it: the plan, the round, the
    # performance pass, the final pass, and the completion a reconciliation answers (main's gate reads a
    # reconciliation only beside its completion). integrate-import places every pass after the plan on the
    # integrated range.
    wanted = {plan_id, *carries}
    if final_kind == "reconciliation" and completion is not None:
        wanted.add(str(completion.get("jobId") or "").strip())
    lines: list[dict] = []
    for rid, newest_row in by_job.items():       # first-seen order: the manifest's, oldest first
        if rid not in wanted:
            continue
        line = _worker_paths(newest_row, git_tree, review_pin)   # the newest row of a job is its record
        if not review_pin.receipt_complete(line):
            raise BusError(f"Astra receipt {rid!r} is not complete as main reads it (its published status or "
                           "its broker's is not 0); dispatch that pass again")
        if rid in carries:
            line["carry_base"] = carries[rid]
        lines.append(line)
    missing = sorted(wanted - {str(ln.get("jobId")) for ln in lines})
    if missing:
        raise BusError(f"Astra receipts {missing} are not rows of {todo_file} section {section} in {manifest}")
    # Every pass of the section the worker had run when it hands off, from the same read: integrate-import
    # refuses if the worker has reviewed it again since.
    return [plan_id], lines, True, section_jobs.result(), stops


def _protected_edit_paths(handoff: dict) -> list[str]:
    """Canonical protected paths carried as edit requests on HANDOFF."""
    out: list[str] = []
    seen: set[str] = set()
    for item in (handoff.get("protected_edits") or []):
        if isinstance(item, dict) and isinstance(item.get("path"), str) and item["path"] not in seen:
            seen.add(item["path"])
            out.append(item["path"])
    return out


def _read_nofollow_file(tree_root: Path, rel_path: str) -> bytes | None:
    """Read REL_PATH under TREE_ROOT refusing any symlink along every path component; None when absent."""
    parts = [p for p in rel_path.split("/") if p]
    if not parts or any(p in (".", "..") for p in parts):
        raise BusError(f"invalid protected path {rel_path!r}")
    dir_flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0)
    cur_fd = os.open(str(tree_root), dir_flags)
    try:
        for seg in parts[:-1]:
            try:
                nxt = os.open(seg, dir_flags, dir_fd=cur_fd)
            except FileNotFoundError:
                return None
            except OSError as exc:
                raise BusError(f"protected path {rel_path!r} crosses non-directory or symlink ({exc})") from exc
            os.close(cur_fd)
            cur_fd = nxt
        file_flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
        try:
            ffd = os.open(parts[-1], file_flags, dir_fd=cur_fd)
        except FileNotFoundError:
            return None
        except OSError as exc:
            raise BusError(f"protected path {rel_path!r} cannot be opened safely ({exc})") from exc
        try:
            st = os.fstat(ffd)
            if not stat.S_ISREG(st.st_mode):
                raise BusError(f"protected path {rel_path!r} is not a regular file")
            if st.st_size > PROTECTED_EDIT_MAX_BYTES:
                raise BusError(f"protected path {rel_path!r} exceeds size cap ({st.st_size} bytes)")
            chunks: list[bytes] = []
            total = 0
            while True:
                buf = os.read(ffd, 65536)
                if not buf:
                    break
                total += len(buf)
                if total > PROTECTED_EDIT_MAX_BYTES:
                    raise BusError(f"protected path {rel_path!r} exceeds size cap")
                chunks.append(buf)
            return b"".join(chunks)
        finally:
            os.close(ffd)
    finally:
        os.close(cur_fd)


def _write_nofollow_file(tree_root: Path, rel_path: str, payload: bytes) -> None:
    """Atomically write PAYLOAD to REL_PATH under TREE_ROOT, refusing symlinks on every component."""
    parts = [p for p in rel_path.split("/") if p]
    if not parts or any(p in (".", "..") for p in parts):
        raise BusError(f"invalid protected path {rel_path!r}")
    dir_flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0)
    cur_fd = os.open(str(tree_root), dir_flags)
    try:
        for seg in parts[:-1]:
            try:
                nxt = os.open(seg, dir_flags, dir_fd=cur_fd)
            except FileNotFoundError:
                os.mkdir(seg, 0o755, dir_fd=cur_fd)
                nxt = os.open(seg, dir_flags, dir_fd=cur_fd)
            except OSError as exc:
                raise BusError(f"protected path {rel_path!r} crosses non-directory or symlink ({exc})") from exc
            os.close(cur_fd)
            cur_fd = nxt
        try:
            st = os.lstat(parts[-1], dir_fd=cur_fd)
            if not stat.S_ISREG(st.st_mode):
                raise BusError(f"protected path {rel_path!r} is not a regular file")
        except FileNotFoundError:
            pass
        tmp_name = f".{parts[-1]}.{os.getpid()}.{uuid.uuid4().hex[:8]}.tmp"
        tfd = os.open(tmp_name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0), 0o644, dir_fd=cur_fd)
        try:
            view = memoryview(payload)
            written_n = 0
            while written_n < len(view):
                written_n += os.write(tfd, view[written_n:])
            os.fsync(tfd)
        except BaseException:
            os.close(tfd)
            with contextlib.suppress(OSError):
                os.unlink(tmp_name, dir_fd=cur_fd)
            raise
        os.close(tfd)
        try:
            os.replace(tmp_name, parts[-1], src_dir_fd=cur_fd, dst_dir_fd=cur_fd)
        except BaseException:
            with contextlib.suppress(OSError):
                os.unlink(tmp_name, dir_fd=cur_fd)
            raise
    finally:
        os.close(cur_fd)


def _worker_auto_protected_path(git_tree: Path) -> Path | None:
    gdir_r = subprocess.run(["git", "-C", str(git_tree), "rev-parse", "--git-dir"],
                            capture_output=True, text=True, timeout=_git_timeout())
    if gdir_r.returncode != 0 or not gdir_r.stdout.strip():
        return None
    gdir = Path(gdir_r.stdout.strip())
    if not gdir.is_absolute():
        gdir = (git_tree / gdir).resolve()
    return gdir / "protected-edits.json"


def _protected_blobs_dir() -> Path:
    d = lanes.bus_dir() / "protected-blobs"
    d.mkdir(parents=True, exist_ok=True)
    return d


def _store_protected_blob(payload: bytes) -> str:
    """Persist immutable protected-edit payload by SHA-256 digest outside handoffs.json."""
    digest = hashlib.sha256(payload).hexdigest()
    blob_path = _protected_blobs_dir() / f"{digest}.blob"
    if not blob_path.exists():
        tmp = blob_path.with_name(f".{digest}.{os.getpid()}.tmp")
        try:
            with open(tmp, "wb") as fh:
                fh.write(payload)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp, blob_path)
        except BaseException:
            tmp.unlink(missing_ok=True)
            raise
    return digest


def _load_protected_edit_payload(entry: dict) -> bytes:
    """Resolve payload bytes for a handoff protected-edit entry (supports both blob-ref and legacy inline entries)."""
    inline = entry.get("content")
    if isinstance(inline, str):
        if "\x00" in inline:
            raise BusError(f"protected edit for {entry.get('path')!r} contains NUL byte")
        payload = inline.encode("utf-8")
        if len(payload) > PROTECTED_EDIT_MAX_BYTES:
            raise BusError(f"protected edit for {entry.get('path')!r} exceeds size cap")
        return payload
    digest = str(entry.get("target_sha256") or "").strip()
    if not _SHA256_RE.fullmatch(digest):
        raise BusError(f"protected edit for {entry.get('path')!r} is missing valid target_sha256")
    blob_path = _protected_blobs_dir() / f"{digest}.blob"
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    try:
        fd = os.open(str(blob_path), flags)
    except OSError as exc:
        raise BusError(f"protected-edit blob {digest[:12]} for {entry.get('path')!r} is unreadable: {exc}") from exc
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise BusError(f"protected-edit blob {digest[:12]} is not a regular file")
        if st.st_size > PROTECTED_EDIT_MAX_BYTES:
            raise BusError(f"protected-edit blob {digest[:12]} exceeds size cap")
        with os.fdopen(fd, "rb") as fh:
            fd = -1
            payload = fh.read(PROTECTED_EDIT_MAX_BYTES + 1)
    finally:
        if fd >= 0:
            os.close(fd)
    if len(payload) > PROTECTED_EDIT_MAX_BYTES or b"\x00" in payload:
        raise BusError(f"protected-edit blob {digest[:12]} is invalid or oversized")
    if hashlib.sha256(payload).hexdigest() != digest:
        raise BusError(f"protected-edit blob {digest[:12]} failed SHA-256 verification")
    return payload


def _git_read_blobs_by_oid(repo_root: Path, oids: list[str]) -> dict[str, bytes]:
    """Read a set of Git blob OIDs in a single `git cat-file --batch` invocation."""
    unique = list(dict.fromkeys(o for o in oids if o))
    if not unique:
        return {}
    stdin_data = ("\n".join(unique) + "\n").encode("ascii")
    raw = _git_bytes(repo_root, "cat-file", "--batch", input=stdin_data)
    out: dict[str, bytes] = {}
    pos = 0
    for expected in unique:
        nl = raw.find(b"\n", pos)
        if nl < 0:
            raise ReadError(f"git cat-file --batch truncated header for {expected[:12]}")
        header = raw[pos:nl].decode("ascii", errors="replace").split()
        pos = nl + 1
        if len(header) >= 2 and header[1] == "missing":
            raise ReadError(f"git blob {expected[:12]} is missing")
        if len(header) < 3 or header[1] != "blob":
            raise ReadError(f"git object {expected[:12]} is not a blob ({' '.join(header)})")
        size = int(header[2])
        end = pos + size
        if end > len(raw):
            raise ReadError(f"git cat-file --batch truncated body for {expected[:12]}")
        out[expected] = raw[pos:end]
        pos = end + 1  # skip trailing LF
    return out


def _clear_worker_auto_protected(git_tree: Path, claim_id: str | None = None) -> None:
    """Retire pending auto-generated protected-edits.json entries belonging to CLAIM_ID (or all if claim_id is None)."""
    if not git_tree.exists():
        return
    auto_path = _worker_auto_protected_path(git_tree)
    if auto_path is None:
        return
    with contextlib.suppress(OSError, ValueError, TimeoutError):
        lanes.clear_protected_edits(auto_path, claim_id, timeout_s=2.0)


def _read_bounded_text_nofollow(fpath: Path, max_bytes: int, label: str) -> str:
    """Descriptor-first bounded UTF-8 reader using O_NOFOLLOW|O_NONBLOCK so FIFOs/symlinks never block or bypass caps."""
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    try:
        fd = os.open(str(fpath), flags)
    except OSError as exc:
        raise BusError(f"{label} {fpath} does not exist or is not a readable regular file: {exc}") from exc
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise BusError(f"{label} {fpath} is not a regular file")
        if st.st_size > max_bytes:
            raise BusError(f"{label} {fpath} exceeds size cap")
        with os.fdopen(fd, "rb") as fh:
            fd = -1
            raw = fh.read(max_bytes + 1)
    finally:
        if fd >= 0:
            os.close(fd)
    if len(raw) > max_bytes:
        raise BusError(f"{label} {fpath} exceeds size cap")
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise BusError(f"{label} {fpath} is not valid UTF-8: {exc}") from exc


def _validate_protected_edits(git_tree: Path, base_sha: str, allowed_protected: list[str],
                              raw_arg: str, *, claim_id: str = "", head_sha: str = "",
                              diff_names: list[str] | None = None) -> list[dict]:
    """Parse and validate worker-requested protected edits against HANDOFF_PROTECTED_PATHS, CLAIM.protected_paths,
    claim identity, BASE_SHA blob digests, and combined import ledger consistency.
    Combines claim-bound automatic requests from <git-dir>/protected-edits.json with explicit --protected-edits."""
    explicit_items: list[dict] = []
    raw_text = (raw_arg or "").strip()
    if raw_text:
        if raw_text.startswith("@"):
            raw_text = _read_bounded_text_nofollow(Path(raw_text[1:]), PROTECTED_EDITS_TOTAL_MAX_BYTES, "--protected-edits file")
        elif not raw_text.startswith("["):
            fpath = Path(raw_text)
            if fpath.exists() or fpath.is_symlink():
                raw_text = _read_bounded_text_nofollow(fpath, PROTECTED_EDITS_TOTAL_MAX_BYTES, "--protected-edits file")
        try:
            loaded = json.loads(raw_text)
        except json.JSONDecodeError as exc:
            raise BusError(f"invalid --protected-edits JSON: {exc}") from exc
        if not isinstance(loaded, list):
            raise BusError("--protected-edits must be a JSON list of edit objects")
        explicit_items = loaded

    auto_items: list[dict] = []
    auto_path = _worker_auto_protected_path(git_tree)
    if auto_path is not None and auto_path.exists():
        if auto_path.is_symlink() or not auto_path.is_file():
            raise BusError(f"{auto_path} is not a regular file")
        if auto_path.stat().st_size > PROTECTED_EDITS_TOTAL_MAX_BYTES:
            raise BusError(f"{auto_path} exceeds protected-edits size cap")
        try:
            auto_loaded = lanes.read_protected_edits(auto_path)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            raise BusError(f"unreadable or malformed {auto_path}: {exc}") from exc
        # Bind automatic requests to claim_id (not base_sha so rebases across unrelated main commits preserve them;
        # conflicting rebases are explicitly rejected below by the base_sha256 check against base_sha).
        if claim_id:
            auto_items = [e for e in auto_loaded if not e.get("claim_id") or e.get("claim_id") == claim_id]
        else:
            auto_items = auto_loaded

    # Combine explicit and claim-bound automatic requests by path, rejecting conflicting duplicates.
    # An empty explicit list simply contributes zero additional entries (never suppresses automatic requests).
    merged_by_path: dict[str, dict] = {}
    items: list[dict] = []
    for src_label, src_list in (("auto", auto_items), ("explicit", explicit_items)):
        for idx, item in enumerate(src_list):
            if not isinstance(item, dict):
                raise BusError(f"--protected-edits[{idx}] ({src_label}) must be a JSON object")
            path = str(item.get("path") or "").strip()
            if path and path in merged_by_path:
                prev = merged_by_path[path]
                if (prev.get("content") != item.get("content")
                        or prev.get("base_sha256") != item.get("base_sha256")):
                    raise BusError(
                        f"conflicting duplicate protected edit for {path!r} between automatic and explicit requests"
                    )
                continue
            if path:
                merged_by_path[path] = item
            items.append(item)

    allowed = set(allowed_protected)
    seen: set[str] = set()
    total_bytes = 0
    out: list[dict] = []
    base_blobs: dict[str, bytes | None] = {}
    req_contents: dict[str, str] = {}
    parsed_items: list[tuple[int, str, str, str, bytes]] = []
    for idx, item in enumerate(items):
        if not isinstance(item, dict):
            raise BusError(f"--protected-edits[{idx}] must be a JSON object")
        if claim_id and item.get("claim_id") and item.get("claim_id") != claim_id:
            raise BusError(f"--protected-edits[{idx}] belongs to claim {item.get('claim_id')!r}, not {claim_id!r}")
        path = str(item.get("path") or "").strip()
        if not path or not lanes._canonical(path):
            raise BusError(f"--protected-edits[{idx}] has invalid path {path!r}")
        if not lanes.is_handoff_protected(path):
            raise BusError(f"--protected-edits path {path!r} is not a handoff-requestable protected file")
        if path not in allowed:
            raise BusError(f"--protected-edits path {path!r} is not authorized by claim protected_paths {sorted(allowed)}")
        if path in seen:
            raise BusError(f"--protected-edits lists duplicate path {path!r}")
        seen.add(path)
        base_sha256 = str(item.get("base_sha256") or "").strip()
        if base_sha256 != "<absent>" and not _SHA256_RE.fullmatch(base_sha256):
            raise BusError(f"--protected-edits[{idx}] for {path!r} needs a 64-hex base_sha256 or '<absent>'")
        content = item.get("content")
        if not isinstance(content, str) or "\x00" in content:
            raise BusError(f"--protected-edits[{idx}] for {path!r} must carry UTF-8 text content without NUL bytes")
        payload = content.encode("utf-8")
        if len(payload) > PROTECTED_EDIT_MAX_BYTES:
            raise BusError(f"--protected-edits[{idx}] for {path!r} exceeds {PROTECTED_EDIT_MAX_BYTES} bytes")
        total_bytes += len(payload)
        if total_bytes > PROTECTED_EDITS_TOTAL_MAX_BYTES:
            raise BusError(f"--protected-edits total payload exceeds {PROTECTED_EDITS_TOTAL_MAX_BYTES} bytes")
        parsed_items.append((idx, path, base_sha256, content, payload))
    # Batch-read all requested base blobs (plus todo/imports.json if authorized) in one ls-tree + cat-file --batch.
    batch_paths = list(dict.fromkeys([p for _, p, _, _, _ in parsed_items] + (
        [_IMPORTS_LEDGER_PATH] if (head_sha and _IMPORTS_LEDGER_PATH in allowed) else []
    )))
    if batch_paths:
        b_entries = _tree_entries(git_tree, base_sha, batch_paths)
        b_oids = [b_entries[p][1] for p in batch_paths if b_entries[p][1]]
        b_data = _git_read_blobs_by_oid(git_tree, b_oids)
        for p in batch_paths:
            oid = b_entries[p][1]
            base_blobs[p] = b_data[oid] if oid else None
    for idx, path, base_sha256, content, payload in parsed_items:
        base_blob = base_blobs.get(path)
        actual_base = "<absent>" if base_blob is None else hashlib.sha256(base_blob).hexdigest()
        if base_sha256 != actual_base:
            raise BusError(
                f"--protected-edits[{idx}] for {path!r} base_sha256 {base_sha256[:12]} does not match "
                f"{base_sha[:12]} ({actual_base[:12]})"
            )
        target_sha256 = _store_protected_blob(payload)
        req_contents[path] = content
        out.append({
            "path": path,
            "base_sha256": base_sha256,
            "target_sha256": target_sha256,
            "size": len(payload),
        })
    # Verify combined worker tree + protected_edits consistency for todo/imports.json:
    # if the worker touched any imported source's path, bind each touched source to its authoritative original path.
    if head_sha and _IMPORTS_LEDGER_PATH in allowed:
        base_ledger_bytes = (base_blobs[_IMPORTS_LEDGER_PATH] if _IMPORTS_LEDGER_PATH in base_blobs
                             else _git_blob(git_tree, base_sha, _IMPORTS_LEDGER_PATH))
        if base_ledger_bytes is not None:
            try:
                base_ledger = json.loads(base_ledger_bytes.decode("utf-8"))
            except Exception:
                base_ledger = {}
            req_content = req_contents.get(_IMPORTS_LEDGER_PATH)
            sources = (base_ledger.get("sources") or {}) if isinstance(base_ledger, dict) else {}
            if diff_names is None:
                diff_names = [
                    p.decode("utf-8", errors="surrogateescape")
                    for p in _git_bytes(git_tree, "diff", "--no-renames", "--name-only", "-z",
                                        f"{base_sha}..{head_sha}").split(b"\0")
                    if p
                ]
            # Build all directory prefixes of changed paths once so matching against all sources is O(changed * depth).
            changed_set = set(diff_names)
            changed_prefixes: set[str] = set()
            for p in diff_names:
                parts = p.split("/")
                for i in range(1, len(parts)):
                    changed_prefixes.add("/".join(parts[:i]))
            touched_sources = [
                (sname, src) for sname, src in sources.items()
                if isinstance(src, dict) and isinstance(src.get("path"), str)
                and (src["path"].rstrip("/") in changed_set or src["path"].rstrip("/") in changed_prefixes)
            ]
            if touched_sources and req_content is None:
                raise BusError(
                    f"handoff changes imported copy {[s[0] for s in touched_sources]} without a matching "
                    f"protected edit for {_IMPORTS_LEDGER_PATH}"
                )
            if req_content is not None:
                try:
                    req_ledger = json.loads(req_content)
                except json.JSONDecodeError as exc:
                    raise BusError(f"protected edit for {_IMPORTS_LEDGER_PATH} is not valid JSON: {exc}") from exc
                if not isinstance(req_ledger, dict) or not isinstance(req_ledger.get("sources"), dict):
                    raise BusError(f"protected edit for {_IMPORTS_LEDGER_PATH} must be a valid imports ledger object")
                req_sources = req_ledger["sources"]
                orig_paths = [str(bsrc.get("path") or "").rstrip("/") for _sname, bsrc in touched_sources if bsrc.get("path")]
                tree_oids: dict[str, str] = {}
                if orig_paths:
                    ls_raw = _git_bytes(git_tree, "ls-tree", "-z", head_sha, "--", *orig_paths)
                    for entry_raw in ls_raw.split(b"\0"):
                        if not entry_raw:
                            continue
                        meta, _, pbytes = entry_raw.partition(b"\t")
                        parts = meta.decode("ascii", errors="replace").split()
                        if len(parts) >= 3:
                            tree_oids[pbytes.decode("utf-8", errors="surrogateescape").rstrip("/")] = parts[2]
                for sname, bsrc in touched_sources:
                    rsrc = req_sources.get(sname)
                    if not isinstance(rsrc, dict):
                        raise BusError(f"protected edit for {_IMPORTS_LEDGER_PATH} drops source {sname!r}")
                    orig_path = str(bsrc.get("path") or "")
                    req_path = str(rsrc.get("path") or "")
                    if req_path != orig_path:
                        raise BusError(
                            f"protected edit for {_IMPORTS_LEDGER_PATH} redirects source {sname!r} path from "
                            f"{orig_path!r} to {req_path!r}; path migrations require an explicit main operation"
                        )
                    expected_tree = (rsrc.get("open") or {}).get("tree") if isinstance(rsrc.get("open"), dict) else rsrc.get("tree")
                    actual_tree = tree_oids.get(orig_path.rstrip("/"))
                    if not expected_tree or actual_tree != expected_tree:
                        raise BusError(
                            f"protected edit for {_IMPORTS_LEDGER_PATH} pins {sname!r} tree {str(expected_tree)[:12]}, "
                            f"which does not match worker commit {head_sha[:12]} tree {str(actual_tree)[:12]}"
                        )
    return out


def cmd_handoff(args: argparse.Namespace, repo_root: Path) -> int:
    held: list = []
    try:
        return _handoff(args, repo_root, held)
    finally:
        for fh in held:
            fh.close()


def _apply_pending_ecosystem(ho: dict, eco_data: dict) -> bool:
    pending = ho.get("pending_ecosystem")
    if not isinstance(pending, list) or not pending:
        return False
    staged_requests = [dict(r) for r in eco_data["requests"]]
    by_dedupe = {str(r.get("dedupe_key")): r for r in staged_requests if r.get("dedupe_key")}
    hid = str(ho.get("handoff_id") or "")
    required_nonempty = ("id", "state", "target", "kind", "from_lane")
    for item in pending:
        if not isinstance(item, dict):
            raise BusError("pending_ecosystem contains non-dict entry")
        dedupe_key = str(item.get("dedupe_key") or "")
        existing_req = by_dedupe.get(dedupe_key)
        if existing_req is not None:
            existing_req["handoff_id"] = hid
        else:
            missing = [f for f in required_nonempty if not isinstance(item.get(f), str) or not item.get(f)]
            if "summary" not in item or not isinstance(item.get("summary"), str):
                missing.append("summary")
            if missing:
                raise BusError(
                    f"cannot reconstruct missing ecosystem request {item.get('id')!r}: missing {missing}"
                )
            new_copy = dict(item)
            staged_requests.append(new_copy)
            if dedupe_key:
                by_dedupe[dedupe_key] = new_copy
    eco_data["requests"] = staged_requests
    return True


def _handoff(args: argparse.Namespace, repo_root: Path, held: list) -> int:
    lane_map = _load_map(repo_root)
    lcfg = _check_lane(lane_map, args.lane)
    if args.lane == lanes.MAIN or lcfg.get("role") != "worker":
        raise BusError("handoff is only for worker lanes")
    _assert_worker_caller(repo_root, lane_map, args.lane)
    eco_items: list[dict] = []
    if args.ecosystem_request:
        parsed = json.loads(args.ecosystem_request)
        if isinstance(parsed, dict):
            eco_items = [parsed]
        elif isinstance(parsed, list):
            eco_items = [x for x in parsed if isinstance(x, dict)]
        else:
            raise BusError("--ecosystem-request must be a JSON object or array")
    receipts = [r.strip() for r in (args.astra_receipts or "").split(",") if r.strip()]

    with lanes.bus_lock():
        claims_data = _load_claims()
        claims = claims_data["claims"]
        _, _, protected_workers = _malformed_claim_info(lane_map, claims, _load_handoffs().get("handoffs", {}))
        if args.lane in protected_workers:
            raise BusError(f"cannot hand off {args.lane} while malformed claims obscure ownership; inspect or repair bus/claims.json")
        mine = [(k, c) for k, c in claims.items()
                if isinstance(c, dict) and c.get("owner") == args.lane and c.get("state") in ("claimed", "assigned", "fix-requested", "ready")]
        if not mine:
            raise BusError(f"lane {args.lane} has no active claim to hand off")
        key, claim_snap = mine[0]
        claim_snapshot = dict(claim_snap)
        leased = _effective_claim_lease(lane_map, args.lane, claim_snapshot)

    wt = _worktree_path(repo_root, lane_map, args.lane)
    git_tree = wt if wt.is_dir() else repo_root
    if not (git_tree / ".git").exists():
        raise BusError(f"worker worktree {git_tree} has no git checkout")
    head_sha = _git_output(git_tree, "rev-parse", "--verify", f"{args.head}^{{commit}}")
    base_sha = _git_output(git_tree, "rev-parse", "--verify", f"{args.base}^{{commit}}")
    claim_base = str(claim_snapshot.get("base_sha") or "").strip()
    if not claim_base or not _git_ok(git_tree, "cat-file", "-e", f"{claim_base}^{{commit}}"):
        raise BusError(f"claim {key} has invalid recorded base_sha {claim_base!r}")
    expected_base = _git_output(git_tree, "rev-parse", "--verify", f"{claim_base}^{{commit}}")
    if base_sha != expected_base:
        # A worker may rebase onto main before handing off: the new base must descend from the claim base and be
        # on main (the local branch or origin's), so the handoff range is the worker's own commits on main's tip.
        main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
        on_main = any(
            _git_ok(git_tree, "show-ref", "--verify", "--quiet", ref)
            and _git_ok(git_tree, "merge-base", "--is-ancestor", base_sha, ref)
            for ref in (f"refs/heads/{main_branch}", f"refs/remotes/origin/{main_branch}"))
        if not (on_main and _git_ok(git_tree, "merge-base", "--is-ancestor", expected_base, base_sha)):
            raise BusError(f"--base {base_sha[:12]} does not match recorded claim base {expected_base[:12]} "
                           f"and is not a {main_branch} commit descending from it (a rebase onto {main_branch})")
    if base_sha == head_sha:
        raise BusError(f"handoff commit range {base_sha[:12]}..{head_sha[:12]} is empty (base == head)")
    if not _git_ok(git_tree, "merge-base", "--is-ancestor", base_sha, head_sha):
        raise BusError(f"--base {base_sha[:12]} is not an ancestor of --head {head_sha[:12]}")
    branch_name = lcfg.get("branch", f"lane/{args.lane}")
    branch_ref = f"refs/heads/{branch_name}"
    if _git_ok(git_tree, "show-ref", "--verify", "--quiet", branch_ref):
        branch_tip = _git_output(git_tree, "rev-parse", branch_ref)
        if head_sha != branch_tip:
            raise BusError(f"--head {head_sha[:12]} does not match worker branch {branch_name} tip {branch_tip[:12]}")
    rev_list = _git_output(git_tree, "rev-list", "--reverse", f"{base_sha}..{head_sha}")
    commits = [c for c in rev_list.splitlines() if c]
    if not commits:
        raise BusError(f"handoff commit range {base_sha[:12]}..{head_sha[:12]} contains no commits")
    generated = set(lane_map["generated"])

    def _check_paths_allowed(raw_bytes: bytes, label: str) -> None:
        for p_raw in raw_bytes.split(b"\0"):
            if not p_raw:
                continue
            path = p_raw.decode("utf-8", errors="surrogateescape")
            if lanes.is_orchestrator_only(path):
                raise BusError(f"handoff ({label}) touches orchestrator-only path {path!r}")
            if path in generated:
                continue
            if not any(lanes._covers(entry, path) for entry in leased):
                raise BusError(f"handoff ({label}) touches {path!r} outside claim leased_paths {leased}")

    for commit_sha in commits:
        parents = _git_output(git_tree, "rev-list", "--parents", "-n", "1", commit_sha).split()
        if len(parents) > 2:
            raise BusError(f"handoff contains merge commit {commit_sha[:12]}; workers must use linear history")
        ct_raw = _git_bytes(git_tree, "diff-tree", "--no-commit-id", "--no-renames", "-r", "--name-only", "-z", commit_sha)
        _check_paths_allowed(ct_raw, f"commit {commit_sha[:12]}")
    diff_raw = _git_bytes(git_tree, "diff", "--no-renames", "--name-only", "-z", f"{base_sha}..{head_sha}")
    _check_paths_allowed(diff_raw, "range diff")
    diff_names = [p.decode("utf-8", errors="surrogateescape") for p in diff_raw.split(b"\0") if p]
    claim_protected = list(claim_snapshot.get("protected_paths") or [])
    protected_edits = _validate_protected_edits(
        git_tree, base_sha, claim_protected, getattr(args, "protected_edits", "") or "",
        claim_id=str(claim_snapshot.get("claim_id") or ""), head_sha=head_sha, diff_names=diff_names,
    )
    # The section's review lock (the dispatcher's, shared by every worktree through git-common-dir) is held from
    # choosing the chain until the handoff is recorded, so a pass still running cannot publish a newer verdict
    # behind the chain this handoff freezes.
    held.append(_section_review_lock(git_tree, claim_snapshot["todo_file"], str(claim_snapshot["section"])))
    # With them, every pass of the section the worker had run when it handed off (none for a chain that does not
    # carry, which no import reads): integrate-import refuses if the worker has reviewed it again since, because
    # a newer verdict may undo the chain this record froze. A torn line already there was judged by the
    # selection; one more at import may be a newer pass.
    receipts, receipt_lines, review_carry, (worker_jobs, worker_torn), stop_lines = _validate_astra_receipts(
        git_tree, claim_snapshot["todo_file"], int(claim_snapshot["section"]), base_sha, head_sha, receipts,
        claim_base=expected_base,
    )

    if _git_ok(git_tree, "show-ref", "--verify", "--quiet", branch_ref):
        tip_now = _git_output(git_tree, "rev-parse", branch_ref)
        if tip_now != head_sha:
            raise BusError(f"worker branch {branch_name} moved during handoff validation ({head_sha[:12]} -> {tip_now[:12]})")
    with lanes.bus_lock():
        claims_data = _load_claims()
        claims = claims_data["claims"]
        handoffs_data = _load_handoffs()
        _, _, protected_workers = _malformed_claim_info(lane_map, claims, handoffs_data.get("handoffs", {}))
        if args.lane in protected_workers:
            raise BusError(f"cannot hand off {args.lane} while malformed claims obscure ownership; inspect or repair bus/claims.json")
        claim = claims.get(key)
        if not claim or claim.get("owner") != args.lane or claim.get("state") not in ("claimed", "assigned", "fix-requested", "ready"):
            raise BusError(f"claim {key} changed during handoff validation")
        if claim.get("claim_id") != claim_snapshot.get("claim_id") or _effective_claim_lease(lane_map, args.lane, claim) != leased:
            raise BusError(f"claim {key} lease changed during handoff validation")
        if list(claim.get("protected_paths") or []) != claim_protected:
            raise BusError(f"claim {key} protected_paths changed during handoff validation")
        prior = handoffs_data["handoffs"].get(str(claim.get("handoff_id") or ""))
        if prior is not None:
            # The claim is back with its worker before the requeue's last step: the integrator still owns the
            # outcome (a rollback can be reverted before it finishes), so no replacement is published yet.
            _refuse_pending_requeue(prior, str(claim.get("handoff_id")))
        hid = uuid.uuid4().hex[:10]

        # Mark superseded older handoffs explicitly before storing replacements.
        for prev in handoffs_data["handoffs"].values():
            if (prev.get("lane") == args.lane and prev.get("todo_file") == claim["todo_file"]
                    and prev.get("section") == claim["section"] and prev.get("state") in ("ready", "rejected")):
                prev["state"] = "superseded"
                prev["updated_at"] = _now()

        eco_ids: list[str] = []
        eco_data: dict | None = None
        eco_pending: list[dict] = []
        if eco_items:
            eco_data = _load_ecosystem()
            by_dedupe = {
                str(r.get("dedupe_key")): r for r in eco_data["requests"] if r.get("dedupe_key")
            }
            for idx, item in enumerate(eco_items):
                target = str(item.get("target") or "heliograph")
                kind = str(item.get("kind") or "request")
                summary = str(item.get("summary") or args.summary)
                dedupe_key = hashlib.sha256(
                    f"{args.lane}:{claim.get('claim_id')}:{base_sha}:{head_sha}:{idx}:{target}:{kind}:{summary}".encode()
                ).hexdigest()[:16]
                existing_req = by_dedupe.get(dedupe_key)
                if existing_req is not None:
                    eid = str(existing_req["id"])
                    eco_ids.append(eid)
                    eco_pending.append({**dict(existing_req), "handoff_id": hid})
                    continue
                eid = uuid.uuid4().hex[:10]
                eco_ids.append(eid)
                new_req = {
                    "id": eid,
                    "dedupe_key": dedupe_key,
                    "from_lane": args.lane,
                    "handoff_id": hid,
                    "target": target,
                    "kind": kind,
                    "summary": summary,
                    "details": item,
                    "state": "open",
                    "created_at": _now(),
                    "handled_at": None,
                    "resolution": None,
                }
                eco_pending.append(new_req)
                by_dedupe[dedupe_key] = new_req

        prev_claim_hid = claim.get("handoff_id")
        handoff = {
            "handoff_id": hid,
            "replaces_handoff_id": prev_claim_hid if prev_claim_hid and prev_claim_hid != hid else None,
            "lane": args.lane,
            "branch": branch_name,
            "base_sha": base_sha,
            "head_sha": head_sha,
            "commits": commits,
            "todo_file": claim["todo_file"],
            "section": claim["section"],
            "leased_paths": leased,
            "protected_paths": claim_protected,
            "protected_edits": protected_edits,
            "summary": args.summary,
            "astra_receipts": receipts,
            "receipt_lines": receipt_lines,
            "stop_lines": stop_lines,
            "review_carry": review_carry,
            "worker_jobs": worker_jobs,
            "worker_torn": worker_torn,
            "checks_passed": args.checks or "",
            "ecosystem_requests": eco_ids,
            "state": "ready",
            "created_at": _now(),
            "updated_at": _now(),
            "main_sha": None,
            "reject_reason": None,
            "reject_stage": None,
            "artifact_path": None,
            "ready_notified_at": None,               # set once main's inbox has the handoff event
        }
        if claim_protected or protected_edits:
            handoff["route"] = "main"
            handoff["defer_reason"] = "protected-edits"
        if eco_pending:
            handoff["pending_ecosystem"] = eco_pending
        handoffs_data["handoffs"][hid] = handoff
        claim["state"] = "ready"
        claim["head_sha"] = head_sha
        claim["handoff_id"] = hid
        claim["leased_paths"] = leased
        claim["updated_at"] = _now()
        claims_raw = _check_claims_capacity(claims_data)
        _atomic_write_json(_handoffs_path(), handoffs_data)
        _write_claims_checked(claims_data, encoded=claims_raw)
        if eco_pending and eco_data is not None:
            _apply_pending_ecosystem(handoff, eco_data)
            _atomic_write_json(_ecosystem_path(), eco_data)
            handoff.pop("pending_ecosystem", None)
        _sync_worker_record(
            lane_map, args.lane,
            leased_paths=leased,
            section=key, todo_file=claim["todo_file"], status="waiting-integration",
        )
        _post_message_once(lanes.MAIN, args.lane, "handoff", _handoff_payload(handoff), event_id=f"handoff:{hid}")
        handoff["ready_notified_at"] = _now()
        _atomic_write_json(_handoffs_path(), handoffs_data)
    print(json.dumps({"status": "ready", "handoff": handoff}))
    return 0


def cmd_integrate_begin(args: argparse.Namespace, repo_root: Path) -> int:
    """Hand a ready handoff to main for integration, as an attempt.

    The runner calls it with no `--tree`: its range is started from main's tip (kept across retries of the
    same runner attempt). The integrator names its checkout (`--tree`, its own worktree only), the attempt
    id and the pre-pick base (`--base`, an ancestor of that checkout's HEAD). A new attempt id archives the
    previous attempt and starts an empty range (a requeue or deferral archives the integrator's attempt before
    the runner can begin), and the same id again keeps its base and picks. Every call writes the handoff, the
    claim (integrating, owner main) and the worker's record, so a call that returns has all three agreeing."""
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    tree = getattr(args, "tree", None)
    attempt = getattr(args, "attempt", None)
    base = getattr(args, "base", None)
    wt: Path | None = None
    if tree:
        if not attempt or not base:
            raise BusError("integrate-begin --tree needs --attempt and --base")
        if not ATTEMPT_RE.fullmatch(attempt):
            raise BusError(f"attempt id {attempt!r} is not one: letters, digits and ._:- up to 128 characters, "
                           "starting with a letter or digit")
        wt = _candidate_tree(repo_root, tree)
        head = _git_output(wt, "rev-parse", "--verify", "HEAD^{commit}")
        base = _git_output(repo_root, "rev-parse", "--verify", f"{base}^{{commit}}")
        if not _is_ancestor(repo_root, base, head):
            raise BusError(f"--base {base[:12]} is not an ancestor of {wt}'s HEAD {head[:12]}")
        main_tip = base
    elif attempt or base:
        raise BusError("--attempt and --base belong to the integrator's --tree begin")
    else:
        main_tip = _main_tip(repo_root, lane_map)[0] if (repo_root / ".git").exists() else ""
    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        claims_data = _load_claims()
        key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
        claim = claims_data["claims"].get(key)
        if not claim:
            raise BusError(f"missing claim for handoff {args.handoff_id} ({key})")
        if claim.get("handoff_id") != args.handoff_id:
            raise BusError(f"handoff {args.handoff_id} is obsolete; active claim references {claim.get('handoff_id')!r}")
        _refuse_pending_requeue(handoff, args.handoff_id)
        _refuse_archived(handoff, args.handoff_id, attempt)
        state = handoff.get("state")
        cur_tree = str(handoff.get("attempt_tree") or "")
        if wt is not None:
            if handoff.get("route") == "main":
                raise BusError(f"handoff {args.handoff_id} was deferred to the runner (route main: "
                               f"{handoff.get('defer_reason')!r}); the integrator does not take it")
            if state == "integrating" and cur_tree and cur_tree != str(wt):
                raise BusError(f"handoff {args.handoff_id} is integrating in {cur_tree}, not {wt}")
            if state not in ("ready", "integrating") or (state == "integrating" and not cur_tree):
                raise BusError(f"handoff {args.handoff_id} is in state {state!r}, not 'ready'")
            if handoff.get("attempt") != attempt:
                _archive_attempt(handoff, "new integrator attempt")
                handoff["attempt"] = attempt
                handoff["attempt_tree"] = str(wt)
                handoff["pre_integration_main_sha"] = base
        else:
            interrupted_recovery = (state == "integrating" and not cur_tree
                                    and (claim.get("state") != "integrating" or claim.get("owner") != lanes.MAIN))
            if state != "ready" and not interrupted_recovery:
                raise BusError(f"handoff {args.handoff_id} is in state {state!r}, not 'ready'")
            # A handoff the integrator held reaches the runner only through a requeue or a deferral, which
            # archived the integrator's attempt: none of its picks are in the runner's range.
            if not handoff.get("attempt"):
                handoff["attempt"] = f"runner-{len(handoff.get('attempts') or []) + 1}"
                handoff["attempt_tree"] = ""
            if main_tip and not handoff.get("pre_integration_main_sha"):
                handoff["pre_integration_main_sha"] = main_tip
        worker = handoff["lane"]
        malformed_claim_keys, malformed_handoff_ids, protected_workers = _malformed_claim_info(
            lane_map, claims_data.get("claims", {}), handoffs_data.get("handoffs", {})
        )
        if worker in protected_workers or key in malformed_claim_keys or args.handoff_id in malformed_handoff_ids:
            raise BusError(
                f"cannot begin integration for {args.handoff_id} ({worker}) while malformed claims or handoffs obscure ownership; "
                "inspect or repair bus state"
            )
        if "leased_paths" in handoff and not lanes._strings(handoff["leased_paths"]):
            raise BusError(f"handoff {args.handoff_id} has damaged leased_paths")
        if "leased_paths" in claim and not lanes._strings(claim["leased_paths"]):
            raise BusError(f"claim for {key} has damaged leased_paths")
        if "leased_paths" not in claim or "leased_paths" not in handoff:
            leased_ho, leased_ok = _resolve_handoff_lease(handoff, claim)
            if not leased_ok:
                raise BusError(f"handoff {args.handoff_id} or claim for {key} has damaged leased_paths")
            eff_lp = list(leased_ho) if leased_ho is not None else _effective_claim_lease(lane_map, worker, claim)
            if "leased_paths" not in claim:
                claim["leased_paths"] = list(eff_lp)
            if "leased_paths" not in handoff:
                handoff["leased_paths"] = list(eff_lp)
        if handoff.get("pending_ecosystem"):
            eco_data = _load_ecosystem()
            _apply_pending_ecosystem(handoff, eco_data)
            _atomic_write_json(_ecosystem_path(), eco_data)
            handoff.pop("pending_ecosystem", None)
        handoff["state"] = "integrating"
        handoff["updated_at"] = _now()
        claim["state"] = "integrating"
        claim["owner"] = lanes.MAIN
        claim["attempt_tree"] = str(handoff.get("attempt_tree") or "")
        claim["updated_at"] = _now()
        claims_raw = _check_claims_capacity(claims_data)
        _atomic_write_json(_handoffs_path(), handoffs_data)
        _write_claims_checked(claims_data, encoded=claims_raw)
        # Release worker's path lease in `<worker>.json` so `main` can cherry-pick cleanly;
        # `claims.json` remains locked with owner="main" so no other worker can touch the section/paths.
        st, _rec = lanes.read_lane_record(lane_map, worker)
        if st != lanes.OFF:
            _sync_worker_record(
                lane_map, worker,
                leased_paths=[], section="", todo_file="", status="integrating",
            )
    print(json.dumps({"status": "integrating", "handoff": handoff}))
    return 0


def _changed_paths_in_range(repo_root: Path, base_rev: str, head_rev: str) -> set[str]:
    raw = _git_bytes(repo_root, "diff", "--no-renames", "--name-only", "-z", f"{base_rev}..{head_rev}")
    return {p.decode("utf-8", errors="surrogateescape") for p in raw.split(b"\0") if p}


@functools.lru_cache(maxsize=8)
def _generated_pathspec_cached(root: str) -> tuple[str, ...]:
    return tuple(_generated_pathspec_uncached(Path(root)))


def _generated_pathspec(repo_root: Path) -> list[str]:
    # One read of the lane map per process: this runs for every patch identity and path list.
    return list(_generated_pathspec_cached(str(repo_root)))


def _worktree_entries(repo_root: Path, git_out=None) -> list[dict]:
    out_text = (git_out or _git_output)(repo_root, "worktree", "list", "--porcelain")
    out, cur = [], {}
    for line in out_text.splitlines() + [""]:
        if not line:
            if cur:
                out.append(cur)
            cur = {}
            continue
        key, _, val = line.partition(" ")
        cur[key] = val or True
    return out


def integrator_tree_problem(repo_root: Path, wt: Path, *, git_out=None, lane_trees=None) -> str | None:
    """Why `wt` is not the integrator's own worktree, or None: one rule for the integrator's resets and the
    bus's `--tree`. The resolved path is a root git lists for this repository, not its first (primary) entry,
    with a detached HEAD, not a lane's, and carries the marker the integrator wrote when it created it.
    `git_out(repo, *args) -> stdout` and `lane_trees(repo) -> paths` let the integrator run the reads under
    its own clock."""
    run = git_out or _git_output
    wt = Path(wt).resolve()
    entries = _worktree_entries(repo_root, run)
    match = [e for e in entries if Path(str(e.get("worktree", ""))).resolve() == wt]
    if not match:
        return f"{wt} is not a worktree registered with this repository"
    if entries and Path(str(entries[0].get("worktree", ""))).resolve() == wt:
        return f"{wt} is the primary checkout"
    if "detached" not in match[0]:
        return f"{wt} has a branch checked out, not a detached HEAD"
    if lane_trees is None:
        common = Path(run(repo_root, "rev-parse", "--path-format=absolute", "--git-common-dir"))
        trees = list(lanes.lane_trees(lanes.working_map(repo_root), repo_root, common=common))
    else:
        trees = list(lane_trees(repo_root))
    if wt in [Path(t).resolve() for t in trees]:
        return f"{wt} is a lane worktree"
    gitdir = Path(run(wt, "rev-parse", "--absolute-git-dir"))
    if not (gitdir / INTEGRATOR_MARKER).is_file():
        return f"{wt} was not created by the integrator (no {INTEGRATOR_MARKER} marker)"
    return None


def _candidate_tree(repo_root: Path, tree: str) -> Path:
    """The integrator's checkout named by `--tree`, or BusError when it is not the integrator's."""
    wt = Path(tree).resolve()
    problem = integrator_tree_problem(repo_root, wt)
    if problem:
        raise BusError(f"--tree refused: {problem}")
    return wt


LOCKED_TIP_SECS = 2.0   # a tip read while the bus lock is held: well inside other lanes' lock wait

_GIT_ENV_STRIP = frozenset({
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_COMMON_DIR",
    "GIT_INDEX_FILE",
    "GIT_OBJECT_DIRECTORY",
    "GIT_ALTERNATE_OBJECT_DIRECTORIES",
    "GIT_CEILING_DIRECTORIES",
})


class _CheckoutBinding:
    """Identity of one checkout's direct .git directory and common directory, captured at admission and
    revalidated before and after holding a ref so disappearance or gitfile replacement fails closed."""

    __slots__ = ("repo_root", "git_dir", "git_dir_id", "common_dir_id", "has_commondir")

    def __init__(
        self,
        repo_root: Path,
        git_dir: Path,
        git_dir_id: tuple[int, int],
        common_dir_id: tuple[int, int],
        has_commondir: bool = False,
    ) -> None:
        self.repo_root = repo_root
        self.git_dir = git_dir
        self.git_dir_id = git_dir_id
        self.common_dir_id = common_dir_id
        self.has_commondir = has_commondir


def _git_dir_env() -> dict[str, str]:
    """Environment for explicit --git-dir calls: strips GIT_* overrides so Git never redirects to another repo."""
    return {k: v for k, v in os.environ.items() if k not in _GIT_ENV_STRIP}


def _checkout_git_dir(
    repo_root: Path,
    *,
    expect_commondir: bool = False,
    expected_git_dir_id: tuple[int, int] | None = None,
) -> tuple[Path, tuple[int, int], tuple[int, int], bool]:
    """Resolve `repo_root / '.git'` directly without walking up parent directories or following a .git symlink.
    Returns (git_dir, (st_dev, st_ino) of git_dir, (st_dev, st_ino) of common_dir, has_commondir); raises
    BusRetry on transient disappearance (ENOENT) and ReadError when malformed."""
    dot_git = repo_root / ".git"
    try:
        st = os.lstat(dot_git)
    except FileNotFoundError as exc:
        raise BusRetry(f"checkout {repo_root} has no direct .git metadata ({exc}); retry") from exc
    except OSError as exc:
        raise ReadError(f"checkout {repo_root} .git metadata is unreadable ({exc})") from exc
    if stat.S_ISDIR(st.st_mode):
        git_dir = dot_git.resolve()
    elif stat.S_ISREG(st.st_mode):
        try:
            fd = os.open(str(dot_git), os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0))
            try:
                f_st = os.fstat(fd)
                if not stat.S_ISREG(f_st.st_mode):
                    raise ReadError(f"checkout {repo_root} .git is not a regular file")
                raw = os.read(fd, 8193)
            finally:
                os.close(fd)
        except FileNotFoundError as exc:
            raise BusRetry(f"checkout {repo_root} .git file disappeared during verification ({exc}); retry") from exc
        except OSError as exc:
            raise ReadError(f"checkout {repo_root} .git file is unreadable ({exc})") from exc
        if len(raw) > 8192:
            raise ReadError(f"checkout {repo_root} .git file exceeds 8192 bytes")
        first = raw.decode("utf-8", errors="replace").splitlines()
        if not first or not first[0].startswith("gitdir:"):
            raise ReadError(f"checkout {repo_root} .git file is malformed")
        rel = first[0][len("gitdir:"):].strip()
        if not rel:
            raise ReadError(f"checkout {repo_root} .git file names an empty gitdir")
        target = Path(rel)
        git_dir = (target if target.is_absolute() else (repo_root / target)).resolve()
    else:
        raise ReadError(f"checkout {repo_root} .git is neither a directory nor a regular gitfile")
    try:
        gd_st = os.stat(git_dir)
    except FileNotFoundError as exc:
        raise BusRetry(f"checkout {repo_root} git_dir {git_dir} disappeared during verification ({exc}); retry") from exc
    except OSError as exc:
        raise ReadError(f"checkout {repo_root} git_dir {git_dir} is unreadable ({exc})") from exc
    if not stat.S_ISDIR(gd_st.st_mode):
        raise ReadError(f"checkout {repo_root} git_dir {git_dir} is not a directory")
    gd_id = (gd_st.st_dev, gd_st.st_ino)
    if expected_git_dir_id is not None and gd_id != expected_git_dir_id:
        raise ReadError(
            f"checkout {repo_root} Git metadata changed during verification (refusing to trust new gitdir)"
        )
    common_dir = git_dir
    has_commondir = False
    commondir_file = git_dir / "commondir"
    try:
        cm_fd = os.open(
            str(commondir_file),
            os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0),
        )
    except FileNotFoundError as exc:
        if expect_commondir:
            raise BusRetry(
                f"checkout {repo_root} commondir disappeared during verification ({exc}); retry"
            ) from exc
        cm_fd = None
    except OSError as exc:
        raise ReadError(f"checkout {repo_root} commondir is unreadable ({exc})") from exc
    if cm_fd is not None:
        try:
            cm_st = os.fstat(cm_fd)
            if not stat.S_ISREG(cm_st.st_mode):
                raise ReadError(f"checkout {repo_root} commondir is not a regular file")
            cm_raw = os.read(cm_fd, 8193)
        except OSError as exc:
            raise ReadError(f"checkout {repo_root} commondir is unreadable ({exc})") from exc
        finally:
            os.close(cm_fd)
        if len(cm_raw) > 8192:
            raise ReadError(f"checkout {repo_root} commondir exceeds 8192 bytes")
        has_commondir = True
        rel_cm = cm_raw.decode("utf-8", errors="replace").strip()
        if not rel_cm:
            raise ReadError(f"checkout {repo_root} commondir is empty")
        cm_path = Path(rel_cm)
        common_dir = (cm_path if cm_path.is_absolute() else (git_dir / cm_path)).resolve()
    try:
        cd_st = os.stat(common_dir)
    except FileNotFoundError as exc:
        raise BusRetry(
            f"checkout {repo_root} common_dir {common_dir} disappeared during verification ({exc}); retry"
        ) from exc
    except OSError as exc:
        raise ReadError(f"checkout {repo_root} common_dir {common_dir} is unreadable ({exc})") from exc
    if not stat.S_ISDIR(cd_st.st_mode):
        raise ReadError(f"checkout {repo_root} common_dir {common_dir} is not a directory")
    return git_dir, gd_id, (cd_st.st_dev, cd_st.st_ino), has_commondir


def _bind_checkout(repo_root: Path) -> _CheckoutBinding:
    """Capture the direct Git directory and common-directory identity for `repo_root`."""
    git_dir, gd_id, cd_id, has_commondir = _checkout_git_dir(repo_root)
    return _CheckoutBinding(repo_root, git_dir, gd_id, cd_id, has_commondir)


def _verify_checkout_binding(binding: _CheckoutBinding) -> None:
    """Fail closed if `binding.repo_root`'s .git metadata disappeared or was replaced by another Git directory."""
    _gd, gd_id, cd_id, _has_cm = _checkout_git_dir(
        binding.repo_root,
        expect_commondir=binding.has_commondir,
        expected_git_dir_id=binding.git_dir_id,
    )
    if gd_id != binding.git_dir_id or cd_id != binding.common_dir_id:
        raise ReadError(
            f"checkout {binding.repo_root} Git metadata changed during verification (refusing to trust new gitdir)"
        )


def _ensure_binding(repo_root: Path | _CheckoutBinding) -> _CheckoutBinding:
    return repo_root if isinstance(repo_root, _CheckoutBinding) else _bind_checkout(repo_root)


def _git_dir_run(git_dir: Path, *args: str, timeout: float | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", "--git-dir", str(git_dir), *args],
        capture_output=True,
        text=True,
        timeout=_git_timeout() if timeout is None else timeout,
        env=_git_dir_env(),
    )


def _resolve_direct_ref(
    binding: _CheckoutBinding,
    lane_map: dict,
    main_ref: str | None = None,
    *,
    head_only: bool = False,
) -> tuple[str, str]:
    """Resolve `main_ref` (or the default main branch, or detached HEAD) against `binding.git_dir` directly.
    Refuses symbolic refs (even when their target ends with the supplied shorthand or is a full ref) and refuses
    ambiguous shorthand (even when colliding refs share an object ID)."""
    _verify_checkout_binding(binding)
    gd = binding.git_dir

    def _commit_oid(rev: str, label: str) -> str:
        r = _git_dir_run(gd, "rev-parse", "--verify", "--quiet", f"{rev}^{{commit}}")
        if r.returncode != 0 or not r.stdout.strip():
            raise ReadError(f"{label} could not be read (git exit {r.returncode}: {r.stderr.strip()[-200:]})")
        return r.stdout.strip()

    def _direct_head(label: str) -> tuple[str, str]:
        sym = _git_dir_run(gd, "symbolic-ref", "-q", "HEAD")
        if sym.returncode == 0:
            target = sym.stdout.strip()
            raise ReadError(f"{label} is not one direct ref (symbolic -> {target or 'branch'}): name the branch itself")
        if sym.returncode != 1:
            raise ReadError(f"{label} could not be read (git exit {sym.returncode}: {sym.stderr.strip()[-200:]})")
        return _commit_oid("HEAD", label), "HEAD"

    if head_only:
        return _direct_head("HEAD")

    ref = main_ref or f"refs/heads/{lane_map['lanes'][lanes.MAIN].get('branch', 'main')}"
    if ref == "HEAD":
        return _direct_head("HEAD")

    if ref.startswith("refs/"):
        fe = _git_dir_run(
            gd, "for-each-ref", "--format=%(refname)%00%(symref)%00%(objecttype)%00%(objectname)", "--", ref
        )
        if fe.returncode != 0:
            raise ReadError(f"{ref} could not be read (git exit {fe.returncode}: {fe.stderr.strip()[-200:]})")
        matches: list[tuple[str, str, str, str]] = []
        for ln in fe.stdout.splitlines():
            parts = ln.split("\0")
            if len(parts) == 4 and parts[0] == ref:
                matches.append((parts[0], parts[1], parts[2], parts[3]))
        if not matches:
            if main_ref is None:
                # Default local branch absent (e.g. detached HEAD repo): allow detached HEAD only.
                return _direct_head("HEAD")
            # Check if `ref` is an unborn symbolic ref so the error names it clearly.
            sym = _git_dir_run(gd, "symbolic-ref", "-q", ref)
            if sym.returncode == 0:
                raise ReadError(f"{ref} is not one direct ref (symbolic -> {sym.stdout.strip()}): name the branch itself")
            raise ReadError(f"{ref} could not be read")
        full, symref, objtype, oid = matches[0]
        if symref:
            raise ReadError(f"{ref} is not one direct ref (symbolic -> {symref}): name the branch itself")
        if objtype != "commit":
            kind = "annotated tag" if objtype == "tag" else objtype
            raise ReadError(f"{full} is a {kind} ({oid[:12]}), not a direct commit ref")
        return oid, full

    # Shorthand: check exact DWIM candidates and refuse ambiguity even for equal object IDs.
    candidates = [
        f"refs/{ref}",
        f"refs/heads/{ref}",
        f"refs/remotes/{ref}",
        f"refs/tags/{ref}",
        f"refs/remotes/{ref}/HEAD",
    ]
    cand_set = set(candidates)
    fe = _git_dir_run(
        gd, "for-each-ref", "--format=%(refname)%00%(symref)%00%(objecttype)%00%(objectname)", "--", *candidates
    )
    if fe.returncode != 0:
        raise ReadError(f"{ref} could not be read (git exit {fe.returncode}: {fe.stderr.strip()[-200:]})")
    matches = []
    for ln in fe.stdout.splitlines():
        parts = ln.split("\0")
        if len(parts) == 4 and parts[0] in cand_set:
            matches.append((parts[0], parts[1], parts[2], parts[3]))
    if len(matches) > 1:
        names = ", ".join(m[0] for m in matches)
        raise ReadError(f"{ref} is ambiguous ({names}): name the full ref")
    if not matches:
        raise ReadError(f"{ref} could not be read")
    full, symref, objtype, oid = matches[0]
    if symref:
        raise ReadError(f"{ref} is not one direct ref ({full} -> {symref}): name the branch itself")
    if objtype != "commit":
        kind = "annotated tag" if objtype == "tag" else objtype
        raise ReadError(f"{ref} resolves to {kind} {full} ({oid[:12]}), not a direct commit ref")
    return oid, full


class _Announced(Exception):
    """A landing already announced by another caller of the same attempt: its receipt, printed once the bus lock
    is released."""


def _tip_under_lock(
    repo_root: Path | _CheckoutBinding,
    lane_map: dict,
    main_ref: str | None = None,
    *,
    head_only: bool = False,
) -> tuple[str, str]:
    """`_main_tip`, read while the bus lock is held: bound to the checkout's own git_dir, refusing symbolic refs
    and ambiguous shorthand, everything inside LOCKED_TIP_SECS so a stalled read cannot hold the lock past another
    lane's wait. A read that does not finish in time is a retryable refusal, never an answer."""
    try:
        binding = _ensure_binding(repo_root)
        with git_deadline(time.monotonic() + LOCKED_TIP_SECS):
            return _resolve_direct_ref(binding, lane_map, main_ref, head_only=head_only)
    except (subprocess.TimeoutExpired, OSError) as exc:
        raise BusRetry(f"main could not be read within {LOCKED_TIP_SECS:g}s under the bus lock; retry") from exc


@contextlib.contextmanager
def _hold_tip(repo_root: Path | _CheckoutBinding, ref: str, sha: str):
    """Hold git's lock on `ref` at `sha` while the block runs: a `--no-deref` transaction on the checkout's own
    `--git-dir` that verifies the ref and is prepared, never committed, so a fetch or commit cannot move the ref
    until the block has written its records (git refuses that update and its caller retries). Revalidates the
    checkout binding before and after `prepare`. BusError when the ref is no longer at `sha`, BusRetry when git
    cannot take the lock inside LOCKED_TIP_SECS."""
    binding = _ensure_binding(repo_root)
    _verify_checkout_binding(binding)
    deadline = time.monotonic() + LOCKED_TIP_SECS
    try:
        proc = subprocess.Popen(
            ["git", "--git-dir", str(binding.git_dir), "update-ref", "--no-deref", "--stdin"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=_git_dir_env(),
            start_new_session=True,  # LIFECYCLE-WAIVER: isolated process group for bounded update-ref child reaping on timeout
        )
    except OSError as exc:
        raise BusRetry(f"git could not be started to hold {ref} ({exc}); retry") from exc

    def _kill_group() -> None:
        with contextlib.suppress(ProcessLookupError, OSError):
            os.killpg(proc.pid, signal.SIGKILL)
        with contextlib.suppress(ProcessLookupError, OSError):
            proc.kill()
        with contextlib.suppress(OSError, subprocess.TimeoutExpired):
            proc.wait(timeout=1.0)

    prepared = False
    try:
        proc.stdin.write(f"start\nverify {ref} {sha}\nprepare\n".encode())
        proc.stdin.flush()
        got = b""
        err_tail = b""
        out_fd = proc.stdout.fileno()
        err_fd = proc.stderr.fileno()
        err_open = True
        while got.count(b"\n") < 2:
            rest = deadline - time.monotonic()
            if rest <= 0:
                raise BusRetry(f"git could not lock {ref} within {LOCKED_TIP_SECS:g}s; retry")
            watch = [out_fd] + ([err_fd] if err_open else [])
            ready = select.select(watch, [], [], rest)[0]
            if not ready:
                raise BusRetry(f"git could not lock {ref} within {LOCKED_TIP_SECS:g}s; retry")
            if err_fd in ready:
                echunk = os.read(err_fd, 4096)
                if echunk:
                    err_tail = (err_tail + echunk)[-2048:]
                else:
                    err_open = False
            if out_fd in ready:
                chunk = os.read(out_fd, 4096)
                if not chunk:                   # git refused the transaction and closed stdout
                    # Drain any remaining stderr bytes strictly within the remaining preparation deadline.
                    while err_open:
                        erest = deadline - time.monotonic()
                        if erest <= 0:
                            break
                        if not select.select([err_fd], [], [], erest)[0]:
                            break
                        echunk = os.read(err_fd, 4096)
                        if not echunk:
                            err_open = False
                            break
                        err_tail = (err_tail + echunk)[-2048:]
                    err = err_tail.decode("utf-8", "replace").strip()
                    if "but expected" in err or "unable to resolve" in err:
                        raise BusError(f"{ref} moved from {sha[:12]} before the decision was written ({err[-200:]})")
                    raise BusRetry(f"git could not lock {ref}: {err[-200:]}; retry")
                got += chunk
        prepared = True
        _verify_checkout_binding(binding)
        yield
    finally:
        # Always give a started transaction a bounded graceful-abort window (even if preparation timed out
        # before the parent consumed both acks, Git may already hold the ref .lock file). Keep the grace
        # tight on preparation failure so stalled children stay within the hold budget, while draining
        # stdout/stderr concurrently so Git cannot block on a full pipe before unlinking its lockfile.
        if proc.poll() is None:
            with contextlib.suppress(OSError, ValueError):
                proc.stdin.write(b"abort\n")
            with contextlib.suppress(OSError, ValueError):
                proc.stdin.close()
            cleanup_grace = 1.0 if prepared else min(0.25, LOCKED_TIP_SECS)
            cleanup_deadline = time.monotonic() + cleanup_grace
            open_fds = [
                p.fileno()
                for p in (proc.stdout, proc.stderr)
                if p is not None and not p.closed
            ]
            while proc.poll() is None:
                rem = cleanup_deadline - time.monotonic()
                if rem <= 0:
                    break
                if open_fds:
                    ready = select.select(open_fds, [], [], min(rem, 0.05))[0]
                    for fd in ready:
                        try:
                            data = os.read(fd, 4096)
                        except OSError:
                            data = b""
                        if not data:
                            open_fds.remove(fd)
                else:
                    try:
                        proc.wait(timeout=rem)
                    except subprocess.TimeoutExpired:
                        _kill_group()
                    break
            if proc.poll() is None:
                _kill_group()
        for pipe in (proc.stdin, proc.stdout, proc.stderr):
            with contextlib.suppress(OSError):
                if pipe is not None and not pipe.closed:
                    pipe.close()


def _main_tip(
    repo_root: Path | _CheckoutBinding,
    lane_map: dict,
    main_ref: str | None = None,
) -> tuple[str, str]:
    """(tip, canonical_ref) of main as a verb reads it: bound to the checkout's own git_dir, refusing symbolic
    refs and ambiguous shorthand."""
    binding = _ensure_binding(repo_root)
    return _resolve_direct_ref(binding, lane_map, main_ref)


def _archive_attempt(handoff: dict, reason: str) -> bool:
    """Move the handoff's current attempt (id, checkout, base, picks, protected-apply state) into `attempts` and
    clear its range; False when there was none to move."""
    shas = [str(x) for x in (handoff.get("integrated_shas") or []) if x]
    if not (handoff.get("attempt") or shas or handoff.get("pre_integration_main_sha")
            or handoff.get("protected_apply_intent") or handoff.get("protected_applied_at")):
        return False
    handoff.setdefault("attempts", []).append({
        "attempt": handoff.get("attempt"),
        "tree": handoff.get("attempt_tree") or "",
        "base": handoff.get("pre_integration_main_sha"),
        "integrated_shas": shas,
        "protected_commit": handoff.get("protected_commit"),
        "protected_applied_paths": list(handoff.get("protected_applied_paths") or []),
        "archived_at": _now(),
        "reason": reason,
    })
    handoff["attempt"] = None
    handoff["attempt_tree"] = ""
    handoff["integrated_shas"] = []
    handoff["pre_integration_main_sha"] = None
    handoff.pop("protected_apply_intent", None)
    handoff.pop("protected_applied_at", None)
    handoff.pop("protected_applied_attempt", None)
    handoff.pop("protected_applied_paths", None)
    handoff.pop("protected_commit", None)
    handoff.pop("protected_noop", None)
    return True


def _protected_commits_of(handoff: dict) -> list[str]:
    """Return any protected-edit commit SHAs recorded on a handoff (published or prepared before crash)."""
    out: list[str] = []
    pc = str(handoff.get("protected_commit") or "").strip()
    if pc:
        out.append(pc)
    intent = handoff.get("protected_apply_intent")
    if isinstance(intent, dict):
        prep = str(intent.get("prepared_commit") or "").strip()
        if prep and prep not in out:
            out.append(prep)
    return out


@contextlib.contextmanager
def _primary_ledger_tx_lock(repo_root: Path, git_paths: list[str], timeout_s: float = 15.0):
    """Acquire primary's imports-ledger.lock around publication/reconcile when todo/imports.json is included."""
    if _IMPORTS_LEDGER_PATH not in git_paths:
        yield
        return
    dirs = lanes._git_dirs(repo_root)
    if dirs is None:
        raise BusError("cannot resolve primary git directory for imports-ledger.lock")
    lock_path = dirs[0] / "imports-ledger.lock"
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        lanes.acquire_flock(fd, timeout_s=timeout_s)
        yield
    finally:
        with contextlib.suppress(OSError):
            fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


@contextlib.contextmanager
def _protected_apply_lock(handoff_id: str, timeout_s: float = 30.0):
    """Per-handoff lock serializing concurrent integrate-apply-protected callers without holding bus_lock."""
    safe = re.sub(r"[^A-Za-z0-9._-]", "_", str(handoff_id))
    lock_path = lanes.bus_dir() / f"protected-apply-{safe}.lock"
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        lanes.acquire_flock(fd, timeout_s=timeout_s)
        yield
    finally:
        with contextlib.suppress(OSError):
            fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


def cmd_integrate_apply_protected(args: argparse.Namespace, repo_root: Path) -> int:
    """Apply a handoff's requested edits to HANDOFF_PROTECTED_PATHS on main only.
    Serialized per handoff via _protected_apply_lock so concurrent callers never clobber intent or receipts."""
    with _protected_apply_lock(str(args.handoff_id)):
        return _cmd_integrate_apply_protected_locked(args, repo_root)


def _cmd_integrate_apply_protected_locked(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    attempt = getattr(args, "attempt", None)
    tree = getattr(args, "tree", None)
    wt: Path | None = None
    if tree:
        if not attempt:
            raise BusError("integrate-apply-protected --tree needs --attempt")
        wt = _candidate_tree(repo_root, tree)

    main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
    main_ref = f"refs/heads/{main_branch}"
    if wt is None:
        if repo_root.resolve() != _primary_root(repo_root).resolve():
            raise BusError("integrate-apply-protected without --tree must run in the primary main checkout")
        try:
            head_sym = _git_output(repo_root, "symbolic-ref", "-q", "HEAD")
        except BusError:
            head_sym = ""
        if head_sym != main_ref:
            raise BusError(
                f"main checkout HEAD is {head_sym or 'detached'}, not {main_ref}; refusing direct protected apply"
            )

    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_pending_requeue(handoff, args.handoff_id)
        _refuse_archived(handoff, args.handoff_id, attempt)
        if handoff.get("state") != "integrating":
            raise BusError(f"handoff {args.handoff_id} is {handoff.get('state')!r}, not 'integrating'")
        _bind_attempt(handoff, args.handoff_id, attempt, wt)
        handoff_snapshot = dict(handoff)

    edits = list(handoff_snapshot.get("protected_edits") or [])
    if not edits:
        print(json.dumps({"status": "noop", "handoff_id": args.handoff_id, "paths": []}))
        return 0
    allowed = set(handoff_snapshot.get("protected_paths") or [])
    attempt_key = str(handoff_snapshot.get("attempt") or "runner")
    prior_intent = handoff_snapshot.get("protected_apply_intent")
    resuming = isinstance(prior_intent, dict) and prior_intent.get("attempt") == attempt_key

    # Validate every edit schema and authorization before touching any file.
    validated: list[tuple[str, str, str, bytes]] = []
    seen: set[str] = set()
    total_bytes = 0
    for idx, item in enumerate(edits):
        if not isinstance(item, dict):
            raise BusError(f"handoff {args.handoff_id} protected_edits[{idx}] is malformed")
        path = str(item.get("path") or "").strip()
        if not path or not lanes._canonical(path) or not lanes.is_handoff_protected(path):
            raise BusError(f"handoff {args.handoff_id} protected path {path!r} is not allowed")
        if path not in allowed:
            raise BusError(f"handoff {args.handoff_id} protected path {path!r} is outside handoff protected_paths")
        if path in seen:
            raise BusError(f"handoff {args.handoff_id} has duplicate protected path {path!r}")
        seen.add(path)
        base_sha256 = str(item.get("base_sha256") or "").strip()
        if base_sha256 != "<absent>" and not _SHA256_RE.fullmatch(base_sha256):
            raise BusError(f"handoff {args.handoff_id} invalid base_sha256 for {path!r}")
        payload = _load_protected_edit_payload(item)
        total_bytes += len(payload)
        if total_bytes > PROTECTED_EDITS_TOTAL_MAX_BYTES:
            raise BusError(f"handoff {args.handoff_id} total protected edits exceed size cap")
        target_sha256 = hashlib.sha256(payload).hexdigest()
        if item.get("target_sha256") and item.get("target_sha256") != target_sha256:
            raise BusError(f"handoff {args.handoff_id} target_sha256 mismatch for {path!r}")
        validated.append((path, base_sha256, target_sha256, payload))

    def _validate_tree_targets(target_root: Path) -> None:
        for path, base_sha256, target_sha256, _payload in validated:
            cur_bytes = _read_nofollow_file(target_root, path)
            cur_sha = "<absent>" if cur_bytes is None else hashlib.sha256(cur_bytes).hexdigest()
            if cur_sha == base_sha256:
                continue
            if resuming and cur_sha == target_sha256:
                continue
            raise BusError(
                f"protected file {path!r} changed on integration base (expected {base_sha256[:12]}, got {cur_sha[:12]})"
            )

    def _targets_match_commit(git_root: Path, rev: str) -> bool:
        paths = [p for p, _, _, _ in validated]
        entries = _tree_entries(git_root, rev, paths)
        for p in paths:
            if entries[p][0] != "100644" or not entries[p][1]:
                return False
        blobs = _git_read_blobs_by_oid(git_root, [entries[p][1] for p in paths])
        for path, _base, target_sha256, _payload in validated:
            if hashlib.sha256(blobs[entries[path][1]]).hexdigest() != target_sha256:
                return False
        return True

    def _targets_survive_at(git_root: Path, rev: str, worker_base_rev: str) -> bool:
        paths = [p for p, _, _, _ in validated]
        entries = _tree_entries(git_root, rev, paths)
        for p in paths:
            if entries[p][0] != "100644" or not entries[p][1]:
                return False
        cur_blobs = _git_read_blobs_by_oid(git_root, [entries[p][1] for p in paths])
        need_base = []
        for path, base_sha256, target_sha256, _payload in validated:
            cur_bytes = cur_blobs[entries[path][1]]
            if hashlib.sha256(cur_bytes).hexdigest() != target_sha256 and base_sha256 != "<absent>":
                need_base.append(path)
        base_blobs: dict[str, bytes] = {}
        if need_base:
            b_entries = _tree_entries(git_root, worker_base_rev, need_base)
            b_oids = [b_entries[p][1] for p in need_base if b_entries[p][1]]
            b_raw = _git_read_blobs_by_oid(git_root, b_oids)
            for p in need_base:
                oid = b_entries[p][1]
                base_blobs[p] = b_raw.get(oid, b"") if oid else b""
        for path, base_sha256, target_sha256, payload in validated:
            cur_bytes = cur_blobs[entries[path][1]]
            if hashlib.sha256(cur_bytes).hexdigest() == target_sha256:
                continue
            base_bytes = b"" if base_sha256 == "<absent>" else base_blobs.get(path, b"")
            remerged = _reapply_worker_change(cur_bytes, base_bytes, payload)
            if remerged is None or remerged != cur_bytes:
                return False
        return True

    def _run_protected_candidate_gates(target_root: Path, git_paths: list[str], base_rev: str,
                                       *, env: dict[str, str] | None = None) -> None:
        """Run mandatory staged gates (Check 42 + Brand contract) from the EXACT candidate index (never working tree)."""
        run_env = dict(env) if env is not None else dict(os.environ)

        def _extract_indexed(rel: str, dest: Path) -> bool:
            r = subprocess.run(["git", "-C", str(target_root), "show", f":{rel}"],
                               capture_output=True, timeout=15, env=run_env)
            if r.returncode != 0:
                return False
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(r.stdout)
            return True

        touches_imports_domain = any(p == _IMPORTS_LEDGER_PATH or p.startswith("todo/") for p in git_paths)
        ls_r = subprocess.run(
            ["git", "-C", str(target_root), "ls-files", "--", _IMPORTS_LEDGER_PATH],
            capture_output=True, text=True, timeout=15, env=run_env,
        )
        if ls_r.returncode != 0:
            raise BusError(f"failed to inspect candidate index for {_IMPORTS_LEDGER_PATH}: {ls_r.stderr.strip()}")
        idx_has_ledger = bool(ls_r.stdout.strip())
        base_cat = subprocess.run(
            ["git", "-C", str(target_root), "cat-file", "-e", f"{base_rev}:{_IMPORTS_LEDGER_PATH}"],
            capture_output=True, text=True, timeout=15, env=run_env,
        )
        if base_cat.returncode == 0:
            base_had_ledger = True
        elif "not a valid object name" in (base_cat.stderr or "").lower() or "does not exist" in (base_cat.stderr or "").lower():
            base_had_ledger = False
        else:
            raise BusError(f"failed to inspect {base_rev} for {_IMPORTS_LEDGER_PATH}: {base_cat.stderr.strip()}")
        if touches_imports_domain and base_had_ledger and not idx_has_ledger:
            raise BusError(f"protected candidate removed previously tracked {_IMPORTS_LEDGER_PATH}")
        def _run_gate_pgroup(cmd: list[str], *, gate_name: str, timeout_s: float = 60.0,
                             gate_env: dict[str, str] | None = None) -> None:
            """Run a candidate gate in its own process group so timeout/SIGTERM/interruption kills all nested children."""
            proc_ref: list[subprocess.Popen | None] = [None]
            terminated = {"flag": False}
            prev_sigterm = None

            def _on_sigterm(_signum, _frame):
                terminated["flag"] = True
                p = proc_ref[0]
                if p is not None:
                    with contextlib.suppress(ProcessLookupError, OSError):
                        os.killpg(p.pid, signal.SIGKILL)
                    raise SystemExit(128 + signal.SIGTERM)

            try:
                prev_sigterm = signal.signal(signal.SIGTERM, _on_sigterm)
            except (ValueError, OSError):
                prev_sigterm = None
            try:
                proc = subprocess.Popen(
                    cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                    env=gate_env, start_new_session=True,  # LIFECYCLE-WAIVER: candidate gate group killed on timeout
                )
                proc_ref[0] = proc
                if terminated["flag"]:
                    raise SystemExit(128 + signal.SIGTERM)
                out_s, err_s = proc.communicate(timeout=timeout_s)
            except subprocess.TimeoutExpired:
                p = proc_ref[0]
                if p is not None:
                    with contextlib.suppress(ProcessLookupError, OSError):
                        os.killpg(p.pid, signal.SIGKILL)
                    with contextlib.suppress(Exception):
                        p.communicate(timeout=5)
                raise BusError(f"protected candidate {gate_name} timed out after {timeout_s:g}s")
            except BaseException:
                p = proc_ref[0]
                if p is not None:
                    with contextlib.suppress(ProcessLookupError, OSError):
                        os.killpg(p.pid, signal.SIGKILL)
                    with contextlib.suppress(Exception):
                        p.wait(timeout=5)
                raise
            finally:
                if prev_sigterm is not None:
                    with contextlib.suppress(ValueError, OSError):
                        signal.signal(signal.SIGTERM, prev_sigterm)
            if proc.returncode != 0:
                detail = (err_s or out_s).strip()
                raise BusError(f"protected candidate failed {gate_name}: {detail}")

        if touches_imports_domain and idx_has_ledger:
            with tempfile.TemporaryDirectory(prefix="protected-check42-") as chk_dir:
                chk_p = Path(chk_dir)
                for dep, dest_rel in (
                    ("scripts/imports.py", "imports.py"),
                    ("scripts/todo_fence.py", "todo_fence.py"),
                    ("scripts/lanes.py", "lanes.py"),
                    ("scripts/todo-graph/cache_schema.py", "todo-graph/cache_schema.py"),
                ):
                    if not _extract_indexed(dep, chk_p / dest_rel):
                        raise BusError(f"protected candidate is missing indexed {dep} for Check 42")
                chk_env = dict(run_env)
                chk_env["PYTHONPATH"] = str(chk_p)
                _run_gate_pgroup(
                    [sys.executable, str(chk_p / "imports.py"), "--root", str(target_root), "--check"],
                    gate_name="Check 42 (imports.py --check)", timeout_s=60.0, gate_env=chk_env,
                )

        if "docs/design/brand-contract.json" in git_paths:
            with tempfile.TemporaryDirectory(prefix="protected-brand-") as bc_dir:
                bc_p = Path(bc_dir)
                if not _extract_indexed("scripts/brand_contract.py", bc_p / "brand_contract.py"):
                    raise BusError("protected candidate is missing indexed scripts/brand_contract.py for Brand gate")
                if not _extract_indexed("scripts/lanes.py", bc_p / "lanes.py"):
                    raise BusError("protected candidate is missing indexed scripts/lanes.py for Brand gate")
                bc_env = dict(run_env)
                bc_env["PYTHONPATH"] = str(bc_p)
                _run_gate_pgroup(
                    [sys.executable, str(bc_p / "brand_contract.py"),
                     "--root", str(target_root), "--staged", "--check"],
                    gate_name="Brand contract gate", timeout_s=60.0, gate_env=bc_env,
                )

    def _safe_undo_read_tree(target_root: Path, from_rev: str, to_rev: str, git_paths: list[str]) -> bool:
        """Undo our own clean read-tree transition only if index and working tree still match from_rev verbatim."""
        u_idx = subprocess.run(
            ["git", "-C", str(target_root), "diff", "--cached", "--quiet", from_rev, "--", *git_paths],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        u_wt = subprocess.run(
            ["git", "-C", str(target_root), "diff", "--quiet", from_rev, "--", *git_paths],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        if u_idx.returncode != 0 or u_wt.returncode != 0:
            return False
        ur = subprocess.run(
            ["git", "-C", str(target_root), "read-tree", "-m", "-u", from_rev, to_rev],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        return ur.returncode == 0

    def _reconcile_primary_checkout(target_root: Path, ref_name: str, old_rev: str, new_rev: str,
                                    git_paths: list[str]) -> None:
        """Safely advance primary index and working tree from old_rev to new_rev without overwriting concurrent edits."""
        sym_r = subprocess.run(
            ["git", "-C", str(target_root), "symbolic-ref", "HEAD"],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        if sym_r.returncode != 0:
            if "not a symbolic ref" in (sym_r.stderr or "").lower():
                return
            raise BusError(f"git symbolic-ref HEAD failed during checkout reconcile: {sym_r.stderr.strip()}")
        if sym_r.stdout.strip() != ref_name:
            return
        d_idx = subprocess.run(
            ["git", "-C", str(target_root), "diff", "--cached", "--quiet", new_rev, "--", *git_paths],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        d_wt = subprocess.run(
            ["git", "-C", str(target_root), "diff", "--quiet", new_rev, "--", *git_paths],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        if d_idx.returncode not in (0, 1):
            raise BusError(f"git diff --cached failed during checkout reconcile: {d_idx.stderr.strip()}")
        if d_wt.returncode not in (0, 1):
            raise BusError(f"git diff failed during checkout reconcile: {d_wt.stderr.strip()}")
        if d_idx.returncode == 0 and d_wt.returncode == 0:
            return
        rt_r = subprocess.run(
            ["git", "-C", str(target_root), "read-tree", "-m", "-u", old_rev, new_rev],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        if rt_r.returncode != 0:
            # An interrupted multi-file read-tree can leave the old index with some working files already at new_rev.
            # Advance ONLY index entries whose working files already match exact new_rev bytes+mode (never touching
            # any working file), then re-run conflict-preserving read-tree -m -u for the remaining paths.
            old_ent = _tree_entries(target_root, old_rev, git_paths)
            new_ent = _tree_entries(target_root, new_rev, git_paths)
            need_oids = [oid for ent in (old_ent, new_ent) for p in git_paths for oid in (ent[p][1],) if oid]
            rev_blobs = _git_read_blobs_by_oid(target_root, need_oids)
            partial_ok = True
            idx_advance: list[tuple[str, str, str]] = []
            for p in git_paths:
                old_mode, old_oid = old_ent[p]
                new_mode, new_oid = new_ent[p]
                old_b = rev_blobs[old_oid] if old_oid else None
                new_b = rev_blobs[new_oid] if new_oid else None
                ls_i = subprocess.run(
                    ["git", "-C", str(target_root), "ls-files", "-s", "--", p],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                if ls_i.returncode != 0:
                    partial_ok = False
                    break
                ls_parts = ls_i.stdout.strip().split()
                idx_mode = ls_parts[0] if len(ls_parts) >= 2 else None
                idx_oid = ls_parts[1] if len(ls_parts) >= 2 else None
                if (idx_mode, idx_oid) not in {(old_mode or None, old_oid or None), (new_mode or None, new_oid or None)}:
                    partial_ok = False
                    break
                wt_p = target_root / p
                if wt_p.exists() or wt_p.is_symlink():
                    try:
                        wt_b = _read_bounded_text_nofollow(wt_p, PROTECTED_EDIT_MAX_BYTES, p).encode("utf-8")
                        st_w = wt_p.lstat()
                    except (BusError, OSError):
                        partial_ok = False
                        break
                    wt_exec = bool(st_w.st_mode & 0o111)
                    wt_mode = "100755" if wt_exec else "100644"
                    matches_old = (old_b is not None and wt_b == old_b and wt_mode == (old_mode or "100644"))
                    matches_new = (new_b is not None and wt_b == new_b and wt_mode == (new_mode or "100644"))
                    if not (matches_old or matches_new):
                        partial_ok = False
                        break
                    if matches_new and new_oid and (idx_mode, idx_oid) != (new_mode, new_oid):
                        idx_advance.append((new_mode, new_oid, p))
                elif old_b is not None and new_b is not None:
                    partial_ok = False
                    break
            if not partial_ok or not idx_advance:
                detail = (rt_r.stderr or rt_r.stdout).strip()
                raise BusError(
                    f"primary checkout has conflicting changes after publishing {new_rev[:12]}: {detail}"
                )
            for m_str, o_str, p_str in idx_advance:
                ui_r = subprocess.run(
                    ["git", "-C", str(target_root), "update-index", "--add", "--cacheinfo", f"{m_str},{o_str},{p_str}"],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                if ui_r.returncode != 0:
                    raise BusError(
                        f"failed to advance partial index for {p_str} after publishing {new_rev[:12]}: {ui_r.stderr.strip()}"
                    )
            rt_r2 = subprocess.run(
                ["git", "-C", str(target_root), "read-tree", "-m", "-u", old_rev, new_rev],
                capture_output=True, text=True, timeout=_git_timeout(),
            )
            if rt_r2.returncode != 0:
                detail = (rt_r2.stderr or rt_r2.stdout).strip()
                raise BusError(
                    f"primary checkout has conflicting changes after publishing {new_rev[:12]}: {detail}"
                )
        # Verify HEAD did not switch concurrently during read-tree, distinguishing errors from real switches.
        sym_after = subprocess.run(
            ["git", "-C", str(target_root), "symbolic-ref", "HEAD"],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        if sym_after.returncode != 0 and "not a symbolic ref" not in (sym_after.stderr or "").lower():
            raise BusError(f"git symbolic-ref HEAD failed after checkout reconcile: {sym_after.stderr.strip()}")
        switched = (sym_after.returncode != 0) or (sym_after.stdout.strip() != ref_name)
        if switched:
            cur_head_r = subprocess.run(
                ["git", "-C", str(target_root), "rev-parse", "--verify", "HEAD^{commit}"],
                capture_output=True, text=True, timeout=_git_timeout(),
            )
            if cur_head_r.returncode != 0:
                raise BusError(f"git rev-parse HEAD failed after branch switch: {cur_head_r.stderr.strip()}")
            cur_head = cur_head_r.stdout.strip()
            # Compare cur_head's protected blobs against old_rev: a sibling commit with identical protected blobs
            # had its protected entries updated by read-tree, whereas a branch at new_rev already expects new_rev.
            if _tree_entries(target_root, cur_head, git_paths) == _tree_entries(target_root, old_rev, git_paths):
                pre_sym = subprocess.run(
                    ["git", "-C", str(target_root), "symbolic-ref", "HEAD"],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                pre_head = subprocess.run(
                    ["git", "-C", str(target_root), "rev-parse", "--verify", "HEAD^{commit}"],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                if pre_sym.returncode == 0 and pre_sym.stdout.strip() == ref_name:
                    switched = False
                elif pre_head.returncode != 0 or pre_head.stdout.strip() != cur_head:
                    raise BusError(
                        f"checkout changed before restoration after publishing {new_rev[:12]}; retry to reconcile"
                    )
                else:
                    undo_r = subprocess.run(
                        ["git", "-C", str(target_root), "read-tree", "-m", "-u", new_rev, old_rev],
                        capture_output=True, text=True, timeout=_git_timeout(),
                    )
                    if undo_r.returncode != 0:
                        raise BusError(
                            f"failed to restore switched branch checkout after publishing {new_rev[:12]}: "
                            f"{(undo_r.stderr or undo_r.stdout).strip()}"
                        )
                    post_sym = subprocess.run(
                        ["git", "-C", str(target_root), "symbolic-ref", "HEAD"],
                        capture_output=True, text=True, timeout=_git_timeout(),
                    )
                    post_head = subprocess.run(
                        ["git", "-C", str(target_root), "rev-parse", "--verify", "HEAD^{commit}"],
                        capture_output=True, text=True, timeout=_git_timeout(),
                    )
                    if post_sym.returncode == 0 and post_sym.stdout.strip() == ref_name:
                        # Switched back to ref_name right before undo_r: cleanly restore ref_name to new_rev.
                        _safe_undo_read_tree(target_root, old_rev, new_rev, git_paths)
                        raise BusError(
                            f"checkout switched back to {ref_name} during restoration after publishing {new_rev[:12]}; "
                            f"restored {ref_name} and refused receipt; retry to verify"
                        )
                    if post_head.returncode != 0 or post_head.stdout.strip() != cur_head:
                        raise BusError(
                            f"checkout changed during restoration after publishing {new_rev[:12]}; retry to reconcile"
                        )
            if switched:
                sw_idx = subprocess.run(
                    ["git", "-C", str(target_root), "diff", "--cached", "--quiet", cur_head, "--", *git_paths],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                sw_wt = subprocess.run(
                    ["git", "-C", str(target_root), "diff", "--quiet", cur_head, "--", *git_paths],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                if sw_idx.returncode != 0 or sw_wt.returncode != 0:
                    raise BusError(
                        f"switched checkout at {cur_head[:12]} left unexpected protected-path diff after publishing {new_rev[:12]}"
                    )
                return
        # Confirm ref_name has not moved concurrently (e.g. a revert during exact-tip recovery). If it moved,
        # cleanly undo our own read-tree so the reverted checkout is never left with a staged re-application.
        cur_ref_tip = _git_output(target_root, "rev-parse", "--verify", f"{ref_name}^{{commit}}")
        if cur_ref_tip != new_rev:
            _safe_undo_read_tree(target_root, new_rev, old_rev, git_paths)
            raise BusError(
                f"{ref_name} moved during checkout reconcile ({new_rev[:12]} -> {cur_ref_tip[:12]}); "
                f"restored checkout and refused receipt"
            )
        # Confirm BOTH primary index and working tree now match new_rev (read-tree carries forward an already-matching
        # index entry even when its working file is dirty).
        v_idx = subprocess.run(
            ["git", "-C", str(target_root), "diff", "--cached", "--quiet", new_rev, "--", *git_paths],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        v_wt = subprocess.run(
            ["git", "-C", str(target_root), "diff", "--quiet", new_rev, "--", *git_paths],
            capture_output=True, text=True, timeout=_git_timeout(),
        )
        if v_idx.returncode != 0 or v_wt.returncode != 0:
            raise BusError(
                f"primary checkout has conflicting changes on protected path(s) {git_paths} after publishing {new_rev[:12]}"
            )

    commit_msg = (getattr(args, "message", None) or "").strip() or (
        f"lanes: apply protected edits for handoff {args.handoff_id}"
    )

    # Persist attempt-bound intent BEFORE any mutation so a crash mid-apply is safely resumable.
    intent_record = {
        "attempt": attempt_key,
        "targets": {p: {"base_sha256": b, "target_sha256": t} for p, b, t, _ in validated},
        "started_at": (prior_intent.get("started_at") if resuming else None) or _now(),
    }
    if resuming and isinstance(prior_intent, dict):
        if prior_intent.get("prepared_commit"):
            intent_record["prepared_commit"] = prior_intent["prepared_commit"]
        if prior_intent.get("integration_base"):
            intent_record["integration_base"] = prior_intent["integration_base"]

    worker_base_rev = str(handoff_snapshot.get("base_sha") or "")
    # Verify already-applied retry OUTSIDE bus_lock() so expensive ancestry/blob/merge checks never stall the bus.
    if (handoff_snapshot.get("protected_applied_at")
            and handoff_snapshot.get("protected_applied_attempt") == attempt_key
            and (handoff_snapshot.get("protected_commit") or handoff_snapshot.get("protected_noop"))):
        prev_commit = handoff_snapshot.get("protected_commit")
        target_root = wt if wt is not None else repo_root
        tip_rev = "HEAD^{commit}" if wt is not None else f"{main_ref}^{{commit}}"
        verified_tip = _git_output(target_root, "rev-parse", "--verify", tip_rev)
        if ((prev_commit and not _is_ancestor(target_root, str(prev_commit), verified_tip))
                or not _targets_survive_at(target_root, verified_tip, worker_base_rev)):
            raise BusError(
                f"handoff {args.handoff_id} protected_commit {str(prev_commit or '<noop>')[:12]} no longer stands on "
                f"{verified_tip[:12]}; restart integration from a clean attempt"
            )
        with lanes.bus_lock(), git_deadline(time.monotonic() + LOCKED_TIP_SECS):
            handoffs_data = _load_handoffs()
            handoff = handoffs_data["handoffs"].get(args.handoff_id)
            if not handoff or handoff.get("state") != "integrating":
                raise BusError(f"handoff {args.handoff_id} changed state during protected retry")
            _same_attempt(handoff, handoff_snapshot, args.handoff_id)
            tip_now = _git_output(target_root, "rev-parse", "--verify", tip_rev)
            if tip_now != verified_tip:
                raise BusError(f"{tip_rev} moved during protected retry ({verified_tip[:12]} -> {tip_now[:12]})")
            print(json.dumps({
                "status": "applied",
                "handoff_id": args.handoff_id,
                "commit": handoff.get("protected_commit"),
                "noop": bool(handoff.get("protected_noop")),
                "paths": list(handoff.get("protected_applied_paths") or []),
            }))
            return 0

    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff or handoff.get("state") != "integrating":
            raise BusError(f"handoff {args.handoff_id} changed state before protected apply")
        _same_attempt(handoff, handoff_snapshot, args.handoff_id)
        if (handoff.get("protected_applied_at") and handoff.get("protected_applied_attempt") == attempt_key
                and (handoff.get("protected_commit") or handoff.get("protected_noop"))):
            raise BusRetry(f"handoff {args.handoff_id} was applied concurrently; retry to verify")
        handoff["protected_apply_intent"] = intent_record
        handoff["updated_at"] = _now()
        _atomic_write_json(_handoffs_path(), handoffs_data)

    commit_sha: str | None = None
    is_noop = False
    prior_prepared = str(intent_record.get("prepared_commit") or "").strip()
    prior_base = str(intent_record.get("integration_base") or "").strip()
    primary_binding: _CheckoutBinding | None = None
    wt_binding: _CheckoutBinding | None = None
    wt_verified_tip: str | None = None
    recovered_tip: str | None = None
    recovered_ref: str = main_ref
    if wt is not None:
        wt_binding = _bind_checkout(wt)
        wt_tip, _wt_ref = _resolve_direct_ref(wt_binding, lane_map, head_only=True)
        git_paths = [p for p, _, _, _ in validated]
        if (resuming and prior_prepared and _is_ancestor(wt, prior_prepared, wt_tip)
                and (not prior_base or _is_ancestor(wt, prior_base, prior_prepared))
                and _targets_match_commit(wt, prior_prepared)
                and _targets_survive_at(wt, wt_tip, worker_base_rev)):
            commit_sha = prior_prepared
            wt_verified_tip = wt_tip
        elif (resuming and prior_base and wt_tip != prior_base and _is_ancestor(wt, prior_base, wt_tip)
              and _targets_match_commit(wt, wt_tip)):
            # Recover an isolated-tree commit created right before a crash prior to final bus write:
            # require wt_tip's SOLE parent to equal prior_base (rejecting any intervening protected commit or merge)
            # and verify wt_tip touched only our protected paths.
            parents = _git_output(wt, "rev-list", "--parents", "-n", "1", wt_tip).split()[1:]
            touched = {p for p in _git_output(wt, "diff-tree", "--no-commit-id", "--name-only", "-r", wt_tip).splitlines() if p}
            if parents == [prior_base] and touched and touched <= set(git_paths):
                commit_sha = wt_tip
                wt_verified_tip = wt_tip
            else:
                raise BusError(
                    f"isolated tree advanced from {prior_base[:12]} to {wt_tip[:12]} with ambiguous ancestry or "
                    "non-protected paths; restart integration from a clean attempt"
                )
        else:
            # Persist integration_base BEFORE mutating the isolated candidate worktree so an interruption right
            # after git commit recovers the exact owned commit SHA on retry instead of classifying it as noop.
            if not prior_base:
                with lanes.bus_lock():
                    handoffs_data = _load_handoffs()
                    handoff = handoffs_data["handoffs"].get(args.handoff_id)
                    if not handoff or handoff.get("state") != "integrating":
                        raise BusError(f"handoff {args.handoff_id} changed state before isolated protected apply")
                    _same_attempt(handoff, handoff_snapshot, args.handoff_id)
                    cur_intent = dict(handoff.get("protected_apply_intent") or intent_record)
                    cur_intent["integration_base"] = wt_tip
                    handoff["protected_apply_intent"] = cur_intent
                    handoff["updated_at"] = _now()
                    _atomic_write_json(_handoffs_path(), handoffs_data)
            # Isolated candidate worktree provided by the caller: validate all, write all, commit cleanly.
            _validate_tree_targets(wt)
            for path, _base, _target, payload in validated:
                _write_nofollow_file(wt, path, payload)
            _git_output(wt, "add", "--", *git_paths)
            _run_protected_candidate_gates(wt, git_paths, wt_tip)
            if _git_ok(wt, "diff", "--cached", "--quiet", "--", *git_paths):
                # Already satisfied without creating a new commit: never record an unrelated HEAD as protected_commit.
                commit_sha = None
                is_noop = True
                wt_verified_tip = wt_tip
            else:
                _git_output(wt, "-c", "core.hooksPath=/dev/null", "commit", "-q", "--no-verify",
                            "-m", commit_msg, "--", *git_paths)
                commit_sha = _git_output(wt, "rev-parse", "--verify", "HEAD^{commit}")
                parents = _git_output(wt, "rev-list", "--parents", "-n", "1", commit_sha).split()[1:]
                touched = {
                    p for p in _git_output(wt, "diff-tree", "--no-commit-id", "--name-only", "-r", commit_sha).splitlines()
                    if p
                }
                if parents != [wt_tip] or not touched or not (touched <= set(git_paths)) or not _targets_match_commit(wt, commit_sha):
                    raise BusError(
                        f"isolated tree HEAD moved concurrently during protected commit ({wt_tip[:12]} -> "
                        f"{commit_sha[:12]}); restart integration from a clean attempt"
                    )
                wt_verified_tip = commit_sha
    else:
        # Direct main integration: if a prior interrupted apply already published prepared_commit onto main_ref,
        # recover that exact commit SHA instead of mistaking a later main commit for the protected commit.
        primary_binding = _bind_checkout(repo_root)
        base_tip, recovered_ref = _resolve_direct_ref(primary_binding, lane_map, main_ref)
        git_paths = [p for p, _, _, _ in validated]
        if (resuming and prior_prepared and _is_ancestor(repo_root, prior_prepared, base_tip)
                and (not prior_base or _is_ancestor(repo_root, prior_base, prior_prepared))
                and _targets_match_commit(repo_root, prior_prepared)
                and _targets_survive_at(repo_root, base_tip, worker_base_rev)):
            if base_tip == prior_prepared:
                with _primary_ledger_tx_lock(repo_root, git_paths):
                    _reconcile_primary_checkout(repo_root, main_ref, prior_base or f"{prior_prepared}^",
                                                prior_prepared, git_paths)
            else:
                d_stale_idx = subprocess.run(
                    ["git", "-C", str(repo_root), "diff", "--cached", "--quiet", base_tip, "--", *git_paths],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                d_stale_wt = subprocess.run(
                    ["git", "-C", str(repo_root), "diff", "--quiet", base_tip, "--", *git_paths],
                    capture_output=True, text=True, timeout=_git_timeout(),
                )
                if d_stale_idx.returncode != 0 or d_stale_wt.returncode != 0:
                    raise BusError(
                        f"primary checkout has uncommitted/stale protected changes after {prior_prepared[:12]}"
                    )
            recovered_tip = base_tip
            commit_sha = prior_prepared
        else:
            # Refuse if main's working tree or index already has uncommitted edits on any target protected path.
            if _git_output(repo_root, "status", "--porcelain", "--", *git_paths):
                raise BusError(f"main checkout has uncommitted changes on protected path(s) {git_paths}; commit or stash first")
            # Validate base_tip blobs directly in Git without checking out the repository.
            base_entries = _tree_entries(repo_root, base_tip, git_paths)
            base_oids = [base_entries[p][1] for p in git_paths if base_entries[p][1]]
            base_blobs = _git_read_blobs_by_oid(repo_root, base_oids)
            all_already_target = True
            for path, base_sha256, target_sha256, _payload in validated:
                mode, oid = base_entries[path]
                cur_sha = "<absent>" if not oid else hashlib.sha256(base_blobs[oid]).hexdigest()
                if cur_sha != target_sha256 or mode != "100644":
                    all_already_target = False
                if cur_sha == base_sha256:
                    continue
                if resuming and cur_sha == target_sha256:
                    continue
                raise BusError(
                    f"protected file {path!r} changed on integration base (expected {base_sha256[:12]}, got {cur_sha[:12]})"
                )
            if all_already_target:
                commit_sha = None
                is_noop = True
            else:
                # Build the protected commit with an isolated temporary index (zero full-repo checkout).
                with tempfile.TemporaryDirectory(prefix="protected-index-") as idx_dir:
                    idx_env = {**os.environ, "GIT_INDEX_FILE": str(Path(idx_dir) / "index")}
                    r_rt = subprocess.run(["git", "-C", str(repo_root), "read-tree", base_tip],
                                          capture_output=True, text=True, timeout=_git_timeout(), env=idx_env)
                    if r_rt.returncode != 0:
                        raise ReadError(f"git read-tree failed: {r_rt.stderr.strip()}")
                    for path, _base, _target, payload in validated:
                        r_ho = subprocess.run(["git", "-C", str(repo_root), "hash-object", "-w", "--stdin"],
                                              input=payload, capture_output=True, timeout=_git_timeout(), env=idx_env)
                        if r_ho.returncode != 0:
                            raise ReadError(f"git hash-object failed: {r_ho.stderr.decode(errors='replace').strip()}")
                        blob_oid = r_ho.stdout.decode("ascii").strip()
                        r_ui = subprocess.run(
                            ["git", "-C", str(repo_root), "update-index", "--add", "--cacheinfo", f"100644,{blob_oid},{path}"],
                            capture_output=True, text=True, timeout=_git_timeout(), env=idx_env,
                        )
                        if r_ui.returncode != 0:
                            raise ReadError(f"git update-index failed: {r_ui.stderr.strip()}")
                    # Run mandatory Check 42 + Brand contract gates from the exact candidate index.
                    _run_protected_candidate_gates(repo_root, git_paths, base_tip, env=idx_env)
                    r_wt = subprocess.run(["git", "-C", str(repo_root), "write-tree"],
                                          capture_output=True, text=True, timeout=_git_timeout(), env=idx_env)
                    if r_wt.returncode != 0:
                        raise ReadError(f"git write-tree failed: {r_wt.stderr.strip()}")
                    new_tree = r_wt.stdout.strip()
                    base_tree = _git_output(repo_root, "rev-parse", "--verify", f"{base_tip}^{{tree}}")
                    if new_tree == base_tree:
                        commit_sha = None
                        is_noop = True
                    else:
                        r_ct = subprocess.run(
                            ["git", "-C", str(repo_root), "commit-tree", new_tree, "-p", base_tip, "-m", commit_msg],
                            capture_output=True, text=True, timeout=_git_timeout(), env=idx_env,
                        )
                        if r_ct.returncode != 0:
                            raise ReadError(f"git commit-tree failed: {r_ct.stderr.strip()}")
                        commit_sha = r_ct.stdout.strip()
            # Short checked publication onto main under primary ledger lock + bus_lock() bounded by LOCKED_TIP_SECS.
            with _primary_ledger_tx_lock(repo_root, git_paths), lanes.bus_lock(), git_deadline(time.monotonic() + LOCKED_TIP_SECS):
                handoffs_data = _load_handoffs()
                handoff = handoffs_data["handoffs"].get(args.handoff_id)
                if not handoff or handoff.get("state") != "integrating":
                    raise BusError(f"handoff {args.handoff_id} changed state before protected publication")
                _same_attempt(handoff, handoff_snapshot, args.handoff_id)
                if (handoff.get("protected_applied_at") and handoff.get("protected_applied_attempt") == attempt_key
                        and (handoff.get("protected_commit") or handoff.get("protected_noop"))):
                    raise BusRetry(f"handoff {args.handoff_id} was applied concurrently; retry to verify")
                sym_now = _git_output(repo_root, "symbolic-ref", "-q", "HEAD")
                if sym_now != main_ref:
                    raise BusError(
                        f"primary checkout switched branch during protected apply (expected {main_ref}, got {sym_now})"
                    )
                tip_now = _git_output(repo_root, "rev-parse", "--verify", f"{main_ref}^{{commit}}")
                if tip_now != base_tip:
                    raise BusError(f"{main_ref} moved during protected apply ({base_tip[:12]} -> {tip_now[:12]})")
                if _git_output(repo_root, "status", "--porcelain", "--", *git_paths):
                    raise BusError(f"concurrent edit on protected path(s) {git_paths} in main checkout; refusing to overwrite")
                _validate_tree_targets(repo_root)
                if commit_sha:
                    cur_intent = dict(handoff.get("protected_apply_intent") or intent_record)
                    cur_intent["prepared_commit"] = commit_sha
                    cur_intent["integration_base"] = base_tip
                    handoff["protected_apply_intent"] = cur_intent
                    handoff["updated_at"] = _now()
                    _atomic_write_json(_handoffs_path(), handoffs_data)
                    # Atomic compare-and-swap on main_ref ONLY (never advances another branch if HEAD switched).
                    _git_output(repo_root, "update-ref", main_ref, commit_sha, base_tip)
                    _reconcile_primary_checkout(repo_root, main_ref, base_tip, commit_sha, git_paths)
                    after_tip = _git_output(repo_root, "rev-parse", "--verify", f"{main_ref}^{{commit}}")
                    if after_tip != commit_sha:
                        raise BusError(
                            f"protected apply did not advance {main_ref} to {commit_sha[:12]} (at {after_tip[:12]})"
                        )
                    recovered_tip = after_tip
                else:
                    recovered_tip = tip_now

    with lanes.bus_lock(), contextlib.ExitStack() as held:
        if wt is not None:
            if wt_binding is None or wt_verified_tip is None:
                raise BusRetry("isolated checkout binding unavailable during protected apply; retry")
            cur_wt_tip, wt_ref = _tip_under_lock(wt_binding, lane_map, head_only=True)
            if cur_wt_tip != wt_verified_tip:
                raise BusError(
                    f"{wt}'s HEAD moved during protected apply "
                    f"({wt_verified_tip[:12]} -> {cur_wt_tip[:12]}); retry to re-verify"
                )
            held.enter_context(_hold_tip(wt_binding, wt_ref, wt_verified_tip))
        elif recovered_tip is not None:
            if primary_binding is None:
                raise BusRetry("primary checkout binding unavailable during protected apply; retry")
            cur_main_tip, tip_ref = _tip_under_lock(primary_binding, lane_map, recovered_ref)
            if cur_main_tip != recovered_tip:
                raise BusError(
                    f"{tip_ref} moved during protected apply "
                    f"({recovered_tip[:12]} -> {cur_main_tip[:12]}); retry to re-verify"
                )
            held.enter_context(_hold_tip(primary_binding, tip_ref, recovered_tip))
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff or handoff.get("state") != "integrating":
            raise BusError(f"handoff {args.handoff_id} changed state during protected apply")
        _same_attempt(handoff, handoff_snapshot, args.handoff_id)
        # Never overwrite an already-recorded applied receipt (especially never replace a real commit with a noop).
        if (handoff.get("protected_applied_at") and handoff.get("protected_applied_attempt") == attempt_key
                and (handoff.get("protected_commit") or handoff.get("protected_noop"))):
            commit_sha = handoff.get("protected_commit")
            is_noop = bool(handoff.get("protected_noop"))
        else:
            existing_prepared = str((handoff.get("protected_apply_intent") or {}).get("prepared_commit") or "").strip()
            if is_noop and existing_prepared:
                raise BusRetry(
                    f"handoff {args.handoff_id} has concurrent prepared_commit {existing_prepared[:12]}; retry"
                )
            handoff["protected_applied_at"] = _now()
            handoff["protected_applied_attempt"] = attempt_key
            handoff["protected_applied_paths"] = [p for p, _, _, _ in validated]
            handoff["protected_commit"] = commit_sha
            handoff["protected_noop"] = is_noop
            handoff.pop("protected_apply_intent", None)
            handoff["updated_at"] = _now()
            _atomic_write_json(_handoffs_path(), handoffs_data)

    print(json.dumps({
        "status": "applied",
        "handoff_id": args.handoff_id,
        "commit": commit_sha,
        "noop": is_noop,
        "paths": [p for p, _, _, _ in validated],
    }))
    return 0


def _bind_attempt(handoff: dict, hid: str, attempt: str | None, tree: Path | None) -> None:
    """A record or import names the attempt it was started for: the integrator's id and checkout, or (no
    `--attempt`) a runner attempt. BusError when the handoff's current attempt is another one."""
    cur_tree = str(handoff.get("attempt_tree") or "")
    if attempt:
        if handoff.get("attempt") != attempt or cur_tree != str(tree or ""):
            raise BusStaleAttempt(f"handoff {hid} is on attempt {handoff.get('attempt')!r} "
                                  f"({cur_tree or 'runner'}), not {attempt!r}")
    elif cur_tree:
        raise BusStaleAttempt(f"handoff {hid} is held by the integrator's attempt {handoff.get('attempt')!r}; the "
                              "runner begins its own attempt first")


def _generated_pathspec_uncached(repo_root: Path) -> list[str]:
    """Pathspec that leaves out the lane map's `generated` paths. Main's post-commit hook folds a
    COUNT.md / README.md refresh into every commit made on main, a cherry-pick included, so a patch
    identity that hashed them could never match a worker commit (bootloader error recovery integration, 2026-12-01)."""
    try:
        generated = list(_load_map(repo_root).get("generated") or [])
    except Exception:  # noqa: BLE001  fail-direction: no exclusion hashes every path, which only refuses more
        generated = []
    return ["--", "."] + [f":(exclude,literal){p}" for p in generated] if generated else []


_PATCH_IDS: dict[tuple[str, str, bool, tuple[str, ...]], str] = {}
_PATCH_IDS_CAP = 50000
_FULL_SHA = re.compile(r"[0-9a-f]{40}|[0-9a-f]{64}")  # parser-allow: a git object name, not markup


def _commit_patch_id(repo_root: Path, sha: str, *, reverse: bool = False, deadline: float | None = None) -> str:
    """The commit's stable patch id over its non-generated paths ("" for an empty change). With `deadline` (a
    time.monotonic() value), each git process gets only the time left, and none starts after it: the
    integrator's report bounds its whole scan this way (subprocess.TimeoutExpired). A full object name's id
    is computed once per process: landing, mapping, revert and rollback checks all ask for the same ones."""
    key = (str(repo_root), sha, reverse, tuple(_generated_pathspec(repo_root)))
    if key in _PATCH_IDS:
        return _PATCH_IDS[key]
    pid = _commit_patch_id_uncached(repo_root, sha, reverse=reverse, deadline=deadline)
    if pid is not None and _FULL_SHA.fullmatch(sha):
        if len(_PATCH_IDS) >= _PATCH_IDS_CAP:
            _PATCH_IDS.clear()
        _PATCH_IDS[key] = pid
    return pid or ""


def _commit_patch_id_uncached(repo_root: Path, sha: str, *, reverse: bool, deadline: float | None) -> str | None:
    """`_commit_patch_id` without the cache; None when `git patch-id` failed (not cached)."""
    def left() -> float:
        limit = _git_timeout()
        if deadline is None:
            return limit
        rest = deadline - time.monotonic()
        if rest <= 0:
            raise subprocess.TimeoutExpired(["git", "patch-id"], 0)
        return min(limit, rest)
    spec = _generated_pathspec(repo_root)
    if reverse:
        parent = f"{sha}^" if _git_ok(repo_root, "rev-parse", "--verify", "--quiet", f"{sha}^") else "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
        diff_bytes = _git_bytes(repo_root, "diff", "--no-renames", sha, parent, *spec, timeout=left())
    else:
        diff_bytes = _git_bytes(repo_root, "diff-tree", "--no-commit-id", "--root", "-p", sha, *spec, timeout=left())
    if not diff_bytes.strip():
        return ""
    res = subprocess.run(
        ["git", "-C", str(repo_root), "patch-id", "--stable"],
        input=diff_bytes, capture_output=True, timeout=left(),
    )
    if res.returncode != 0:
        return None
    parts = res.stdout.decode("utf-8", errors="replace").strip().split()
    return parts[0] if parts else ""


ALIGN_MAX_CARRY_CHARS = 1_048_576


def _decode_blob_lines_bounded(data: bytes, *, keepends: bool = False) -> list[str]:
    """Decode and split blob bytes into lines in strictly bounded 64 KiB chunks using an incremental UTF-8
    decoder, storing incomplete-line fragments in a list (O(N) with a 1 MiB unfinished-record cap) and
    checking git_deadline on every chunk and before returning."""
    _check_align_deadline()
    if not data:
        return []
    if _GIT_DEADLINE[0] is None and len(data) <= 262_144:
        return data.decode("utf-8", errors="replace").splitlines(keepends=keepends)
    decoder = codecs.getincrementaldecoder("utf-8")("replace")
    out: list[str] = []
    carry_parts: list[str] = []
    carry_chars = 0
    total = len(data)
    chunk_size = 65_536
    for pos in range(0, total, chunk_size):
        _check_align_deadline()
        end = min(pos + chunk_size, total)
        final = end >= total
        chunk = decoder.decode(data[pos:end], final=final)
        if not chunk and not final:
            continue
        # If we have an unfinished carried record, finish THAT single record at its first separator first,
        # so the per-record size cap never charges subsequent lines in the same chunk against it.
        rest = chunk
        if carry_parts:
            # Resolve a carried trailing CR against the start of `rest` before charging subsequent records.
            if carry_parts[-1].endswith("\r"):
                if rest and rest[0] == "\n":
                    if carry_chars + 1 > ALIGN_MAX_CARRY_CHARS:
                        raise AlignBudgetError(
                            f"unterminated line exceeded size limit ({ALIGN_MAX_CARRY_CHARS} chars)",
                        )
                    carry_parts.append("\n")
                    rest = rest[1:]
                out.extend("".join(carry_parts).splitlines(keepends=keepends))
                carry_parts.clear()
                carry_chars = 0
        if carry_parts:
            if rest:
                idx_nl = rest.find("\n")
                idx_cr = rest.find("\r")
                first_sep = -1
                if idx_nl != -1 and (idx_cr == -1 or idx_nl < idx_cr):
                    first_sep = idx_nl + 1
                elif idx_cr != -1:
                    if idx_cr + 1 < len(rest):
                        first_sep = idx_cr + 2 if rest[idx_cr + 1] == "\n" else idx_cr + 1
                    elif final:
                        first_sep = idx_cr + 1
                if first_sep != -1:
                    first_part = rest[:first_sep]
                    if carry_chars + len(first_part) > ALIGN_MAX_CARRY_CHARS:
                        raise AlignBudgetError(
                            f"unterminated line exceeded size limit ({ALIGN_MAX_CARRY_CHARS} chars)",
                        )
                    carry_parts.append(first_part)
                    out.extend("".join(carry_parts).splitlines(keepends=keepends))
                    carry_parts.clear()
                    carry_chars = 0
                    rest = rest[first_sep:]
                else:
                    carry_chars += len(rest)
                    if carry_chars > ALIGN_MAX_CARRY_CHARS:
                        raise AlignBudgetError(
                            f"unterminated line exceeded size limit ({ALIGN_MAX_CARRY_CHARS} chars)",
                        )
                    carry_parts.append(rest)
                    rest = ""
            if final and carry_parts:
                _check_align_deadline()
                out.extend("".join(carry_parts).splitlines(keepends=keepends))
                carry_parts.clear()
                carry_chars = 0
        if not rest:
            if final:
                break
            continue
        if final:
            _check_align_deadline()
            out.extend(rest.splitlines(keepends=keepends))
            break
        # Scan ONLY the remaining newly decoded chunk for its last terminator; hold trailing \r for CRLF.
        last_nl = rest.rfind("\n")
        last_cr = rest.rfind("\r")
        if last_cr == len(rest) - 1:
            split_at = max(last_nl + 1, rest.rfind("\r", 0, last_cr) + 1)
        else:
            split_at = max(last_nl, last_cr) + 1
        if split_at > 0:
            out.extend(rest[:split_at].splitlines(keepends=keepends))
            tail = rest[split_at:]
            if tail:
                carry_parts.append(tail)
                carry_chars = len(tail)
        else:
            carry_parts.append(rest)
            carry_chars = len(rest)
    _check_align_deadline()
    return out


def _git_blob_lines(repo_root: Path, rev: str, path: str, *, keepends: bool = False) -> tuple[bool, list[str]]:
    """(present, lines) of `path` at `rev`; an absent path is (False, []), an unreadable one raises BusError."""
    data = _git_blob(repo_root, rev, path)
    if data is None:
        return False, []
    return True, _decode_blob_lines_bounded(data, keepends=keepends)


# Bounded linear-space Myers diff (Myers 1986 divide-and-conquer) used by both callers (shadow report and bus verification).
# Edit distance is capped at ALIGN_MAX_EDITS and total inner-loop work at ALIGN_MAX_WORK so repetitive or
# adversarial inputs stay bounded in both time and memory; sparse distant edits (e.g. 20,000 lines apart)
# have small edit distance D and finish in O((N + M) * D) time and O(D) space.
ALIGN_MAX_LINES = 2000
ALIGN_MAX_EDITS = 2000
ALIGN_MAX_WORK = 2_000_000
ALIGN_DEADLINE_STRIDE = 4096
ALIGN_START_SECS = 2.0


class AlignBudgetError(ReadError):
    """Raised when line alignment exceeds ALIGN_MAX_EDITS or ALIGN_MAX_WORK."""


def _check_align_deadline() -> None:
    if _GIT_DEADLINE[0] is not None and time.monotonic() >= _GIT_DEADLINE[0]:
        raise subprocess.TimeoutExpired(["align"], 0)


def _myers_middle_snake(
    a: list[str], a0: int, a1: int, b: list[str], b0: int, b1: int,
    max_d: int, work: list[int],
) -> tuple[int, int, int, int, int]:
    """Return (x, y, u, v, ses_len) for an optimal middle snake of a[a0:a1] vs b[b0:b1] in O(D) space."""
    n = a1 - a0
    m = b1 - b0
    delta = n - m
    odd = (delta & 1) != 0
    limit = min(max_d, (n + m + 1) // 2)
    size = 2 * limit + 3
    offset = limit + 1
    vf = [0] * size
    vb = [0] * size
    vf[offset + 1] = 0
    vb[offset + 1] = 0
    for d in range(limit + 1):
        _check_align_deadline()
        # Forward step
        for k in range(-d, d + 1, 2):
            work[0] += 1
            if work[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"alignment exceeded work limit ({ALIGN_MAX_WORK} steps)")
            if k == -d or (k != d and vf[offset + k - 1] < vf[offset + k + 1]):
                x = vf[offset + k + 1]
            else:
                x = vf[offset + k - 1] + 1
            y = x - k
            x0, y0 = x, y
            stride = 0
            while x < n and y < m and a[a0 + x] == b[b0 + y]:
                x += 1
                y += 1
                work[0] += 1
                stride += 1
                if stride >= ALIGN_DEADLINE_STRIDE:
                    stride = 0
                    _check_align_deadline()
                    if work[0] > ALIGN_MAX_WORK:
                        raise AlignBudgetError(f"alignment exceeded work limit ({ALIGN_MAX_WORK} steps)")
            if work[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"alignment exceeded work limit ({ALIGN_MAX_WORK} steps)")
            vf[offset + k] = x
            if odd and (delta - (d - 1)) <= k <= (delta + (d - 1)):
                rev_k = delta - k
                if x + vb[offset + rev_k] >= n:
                    return a0 + x0, b0 + y0, a0 + x, b0 + y, 2 * d - 1
        # Backward step
        for k in range(-d, d + 1, 2):
            work[0] += 1
            if work[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"alignment exceeded work limit ({ALIGN_MAX_WORK} steps)")
            if k == -d or (k != d and vb[offset + k - 1] < vb[offset + k + 1]):
                x = vb[offset + k + 1]
            else:
                x = vb[offset + k - 1] + 1
            y = x - k
            x0, y0 = x, y
            stride = 0
            while x < n and y < m and a[a1 - 1 - x] == b[b1 - 1 - y]:
                x += 1
                y += 1
                work[0] += 1
                stride += 1
                if stride >= ALIGN_DEADLINE_STRIDE:
                    stride = 0
                    _check_align_deadline()
                    if work[0] > ALIGN_MAX_WORK:
                        raise AlignBudgetError(f"alignment exceeded work limit ({ALIGN_MAX_WORK} steps)")
            if work[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"alignment exceeded work limit ({ALIGN_MAX_WORK} steps)")
            vb[offset + k] = x
            if not odd and (delta - d) <= k <= (delta + d):
                fwd_k = delta - k
                if vf[offset + fwd_k] + x >= n:
                    return a1 - x, b1 - y, a1 - x0, b1 - y0, 2 * d
    raise AlignBudgetError(f"diff exceeds alignment edit limit (edits > {ALIGN_MAX_EDITS})")


def _myers_diff(
    a: list[str], a0: int, a1: int, b: list[str], b0: int, b1: int,
    max_edits: int, work: list[int], out: list[tuple[str, int, int, int, int]],
) -> None:
    """Append raw (tag, i1, i2, j1, j2) opcodes for a[a0:a1] vs b[b0:b1] into `out`."""
    _check_align_deadline()
    # Trim shared head and tail with periodic deadline checks.
    head = 0
    max_head = min(a1 - a0, b1 - b0)
    while head < max_head and a[a0 + head] == b[b0 + head]:
        head += 1
        if (head & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
    if head:
        out.append(("equal", a0, a0 + head, b0, b0 + head))
        a0 += head
        b0 += head
    tail = 0
    max_tail = min(a1 - a0, b1 - b0)
    while tail < max_tail and a[a1 - 1 - tail] == b[b1 - 1 - tail]:
        tail += 1
        if (tail & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
    a1_mid = a1 - tail
    b1_mid = b1 - tail
    n = a1_mid - a0
    m = b1_mid - b0
    if n == 0 and m > 0:
        if m > max_edits:
            raise AlignBudgetError(f"diff exceeds alignment edit limit (edits > {ALIGN_MAX_EDITS})")
        out.append(("insert", a0, a0, b0, b1_mid))
    elif m == 0 and n > 0:
        if n > max_edits:
            raise AlignBudgetError(f"diff exceeds alignment edit limit (edits > {ALIGN_MAX_EDITS})")
        out.append(("delete", a0, a1_mid, b0, b0))
    elif n > 0 and m > 0:
        if abs(n - m) > max_edits:
            raise AlignBudgetError(f"diff exceeds alignment edit limit (edits > {ALIGN_MAX_EDITS})")
        x, y, u, v, ses = _myers_middle_snake(a, a0, a1_mid, b, b0, b1_mid, (max_edits + 1) // 2, work)
        if ses > max_edits:
            raise AlignBudgetError(f"diff exceeds alignment edit limit (edits > {ALIGN_MAX_EDITS})")
        if ses <= 1:
            if x > a0:
                out.append(("delete", a0, x, b0, b0))
            elif y > b0:
                out.append(("insert", a0, a0, b0, y))
            if u > x:
                out.append(("equal", x, u, y, v))
            if a1_mid > u:
                out.append(("delete", u, a1_mid, v, v))
            elif b1_mid > v:
                out.append(("insert", u, u, v, b1_mid))
        else:
            _myers_diff(a, a0, x, b, b0, y, (ses + 1) // 2, work, out)
            if u > x:
                out.append(("equal", x, u, y, v))
            _myers_diff(a, u, a1_mid, b, v, b1_mid, ses // 2, work, out)
    if tail:
        out.append(("equal", a1_mid, a1, b1_mid, b1))


def _coalesce_opcodes(
    raw: list[tuple[str, int, int, int, int]],
    work_ctr: list[int] | None = None,
) -> list[tuple[str, int, int, int, int]]:
    """Collapse adjacent equal runs and collapse each maximal uninterrupted non-equal run into one opcode."""
    ops: list[tuple[str, int, int, int, int]] = []
    idx = 0
    n = len(raw)
    while idx < n:
        if work_ctr is not None:
            work_ctr[0] += 1
            if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                _check_align_deadline()
            if work_ctr[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"opcode coalescing exceeded work limit ({ALIGN_MAX_WORK} steps)")
        elif (idx & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
        tag, i1, i2, j1, j2 = raw[idx]
        if i1 == i2 and j1 == j2:
            idx += 1
            continue
        if tag == "equal":
            if ops and ops[-1][0] == "equal":
                _, pi1, _pi2, pj1, _pj2 = ops[-1]
                ops[-1] = ("equal", pi1, i2, pj1, j2)
            else:
                ops.append(("equal", i1, i2, j1, j2))
            idx += 1
            continue
        # Maximal uninterrupted non-equal run: combine its complete source and destination spans.
        r_i1, r_i2, r_j1, r_j2 = i1, i2, j1, j2
        idx += 1
        while idx < n:
            if work_ctr is not None:
                work_ctr[0] += 1
                if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                    _check_align_deadline()
                if work_ctr[0] > ALIGN_MAX_WORK:
                    raise AlignBudgetError(f"opcode coalescing exceeded work limit ({ALIGN_MAX_WORK} steps)")
            elif (idx & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                _check_align_deadline()
            nt, ni1, ni2, nj1, nj2 = raw[idx]
            if ni1 == ni2 and nj1 == nj2:
                idx += 1
                continue
            if nt == "equal":
                break
            r_i2 = ni2
            r_j2 = nj2
            idx += 1
        if r_i1 == r_i2:
            ops.append(("insert", r_i1, r_i2, r_j1, r_j2))
        elif r_j1 == r_j2:
            ops.append(("delete", r_i1, r_i2, r_j1, r_j2))
        else:
            ops.append(("replace", r_i1, r_i2, r_j1, r_j2))
    return ops


def _seq_equal_bounded(
    seq1: list[str], start1: int, seq2: list[str], start2: int, length: int, work_ctr: list[int],
) -> bool:
    """Compare seq1[start1:start1+length] == seq2[start2:start2+length] incrementally with zero slice copies,
    charging every attempted element comparison (including failed shifts) against work_ctr and git_deadline."""
    for off in range(length):
        work_ctr[0] += 1
        if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
        if work_ctr[0] > ALIGN_MAX_WORK:
            return False
        if seq1[start1 + off] != seq2[start2 + off]:
            return False
    return True


def _normalize_equal_runs(
    a: list[str], b: list[str], ops: list[tuple[str, int, int, int, int]],
    work_ctr: list[int] | None = None,
) -> list[tuple[str, int, int, int, int]]:
    """Shift equal runs of repeated lines or multi-line blocks toward zero index displacement (i == j)
    in BOTH legal directions until fixpoint (revisiting neighbors once space opens up), preserving unchanged
    positions with zero slice copies and strict work/deadline accounting."""
    _check_align_deadline()
    if len(ops) < 2:
        return ops
    if work_ctr is None:
        work_ctr = [0]
    work: list[tuple[str, int, int, int, int]] = []
    for off in range(0, len(ops), ALIGN_DEADLINE_STRIDE):
        _check_align_deadline()
        chunk = ops[off:off + ALIGN_DEADLINE_STRIDE]
        work_ctr[0] += len(chunk)
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"equal-run normalization exceeded work limit ({ALIGN_MAX_WORK} steps)")
        work.extend(chunk)
    while work_ctr[0] <= ALIGN_MAX_WORK:
        pass_changed = False
        touched_a: set[int] = set()
        touched_b: set[int] = set()
        idx = 0
        while idx < len(work):
            work_ctr[0] += 1
            if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                _check_align_deadline()
            if work_ctr[0] > ALIGN_MAX_WORK:
                break
            tag, ei1, ei2, ej1, ej2 = work[idx]
            if tag != "equal" or ei1 == ej1 or ei2 <= ei1:
                idx += 1
                continue
            eq_len = ei2 - ei1
            if ei1 > ej1:
                best_shift = 0
                if idx > 0 and work[idx - 1][0] != "equal":
                    lt, li1, li2, lj1, lj2 = work[idx - 1]
                    max_shift = min(ei1 - ej1, li2 - li1)
                    for shift in range(max_shift, 0, -1):
                        if work_ctr[0] > ALIGN_MAX_WORK:
                            break
                        if _seq_equal_bounded(a, ei1 - shift, b, ej1, eq_len, work_ctr):
                            best_shift = shift
                            break
                    if best_shift:
                        pass_changed = True
                        touched_a.update((li1, li2 - best_shift, ei2 - best_shift, ei2))
                        touched_b.update((lj1, lj2, ej1, ej2))
                        work[idx - 1] = (lt, li1, li2 - best_shift, lj1, lj2)
                        work[idx] = ("equal", ei1 - best_shift, ei2 - best_shift, ej1, ej2)
                        if idx + 1 < len(work) and work[idx + 1][0] != "equal":
                            rt, ri1, ri2, rj1, rj2 = work[idx + 1]
                            work[idx + 1] = (rt, ri1 - best_shift, ri2, rj1, rj2)
                        else:
                            work.insert(idx + 1, ("delete", ei2 - best_shift, ei2, ej2, ej2))
                        idx += 1
                        continue
                if idx + 1 < len(work) and work[idx + 1][0] != "equal":
                    rt, ri1, ri2, rj1, rj2 = work[idx + 1]
                    max_shift = min(ei1 - ej1, rj2 - rj1)
                    for shift in range(max_shift, 0, -1):
                        if work_ctr[0] > ALIGN_MAX_WORK:
                            break
                        if _seq_equal_bounded(a, ei1, b, ej1 + shift, eq_len, work_ctr):
                            best_shift = shift
                            break
                    if best_shift:
                        pass_changed = True
                        touched_a.update((ei1, ei2, ri1, ri2))
                        touched_b.update((ej1, ej1 + best_shift, ej2 + best_shift, rj2))
                        work[idx + 1] = (rt, ri1, ri2, rj1 + best_shift, rj2)
                        work[idx] = ("equal", ei1, ei2, ej1 + best_shift, ej2 + best_shift)
                        if idx > 0 and work[idx - 1][0] != "equal":
                            lt, li1, li2, lj1, lj2 = work[idx - 1]
                            work[idx - 1] = (lt, li1, li2, lj1, lj2 + best_shift)
                        else:
                            work.insert(idx, ("insert", ei1, ei1, ej1, ej1 + best_shift))
                            idx += 1
            else:
                best_shift = 0
                if idx > 0 and work[idx - 1][0] != "equal":
                    lt, li1, li2, lj1, lj2 = work[idx - 1]
                    max_shift = min(ej1 - ei1, lj2 - lj1)
                    for shift in range(max_shift, 0, -1):
                        if work_ctr[0] > ALIGN_MAX_WORK:
                            break
                        if _seq_equal_bounded(b, ej1 - shift, a, ei1, eq_len, work_ctr):
                            best_shift = shift
                            break
                    if best_shift:
                        pass_changed = True
                        touched_a.update((li1, li2, ei1, ei2))
                        touched_b.update((lj1, lj2 - best_shift, ej2 - best_shift, ej2))
                        work[idx - 1] = (lt, li1, li2, lj1, lj2 - best_shift)
                        work[idx] = ("equal", ei1, ei2, ej1 - best_shift, ej2 - best_shift)
                        if idx + 1 < len(work) and work[idx + 1][0] != "equal":
                            rt, ri1, ri2, rj1, rj2 = work[idx + 1]
                            work[idx + 1] = (rt, ri1, ri2, rj1 - best_shift, rj2)
                        else:
                            work.insert(idx + 1, ("insert", ei2, ei2, ej2 - best_shift, ej2))
                        idx += 1
                        continue
                if idx + 1 < len(work) and work[idx + 1][0] != "equal":
                    rt, ri1, ri2, rj1, rj2 = work[idx + 1]
                    max_shift = min(ej1 - ei1, ri2 - ri1)
                    for shift in range(max_shift, 0, -1):
                        if work_ctr[0] > ALIGN_MAX_WORK:
                            break
                        if _seq_equal_bounded(a, ei1 + shift, b, ej1, eq_len, work_ctr):
                            best_shift = shift
                            break
                    if best_shift:
                        pass_changed = True
                        touched_a.update((ei1, ei1 + best_shift, ei2 + best_shift, ri2))
                        touched_b.update((ej1, ej2, rj1, rj2))
                        work[idx + 1] = (rt, ri1 + best_shift, ri2, rj1, rj2)
                        work[idx] = ("equal", ei1 + best_shift, ei2 + best_shift, ej1, ej2)
                        if idx > 0 and work[idx - 1][0] != "equal":
                            lt, li1, li2, lj1, lj2 = work[idx - 1]
                            work[idx - 1] = (lt, li1, li2 + best_shift, lj1, lj2)
                        else:
                            work.insert(idx, ("delete", ei1, ei1 + best_shift, ej1, ej1))
                            idx += 1
            idx += 1
        if not pass_changed:
            break
        work = _coalesce_opcodes(work, work_ctr=work_ctr)
        # Equal-run shifts can coalesce neighbors into a replace span that still contains unchanged
        # edge or interior lines; re-diff any newly created/modified replace span with bounded Myers
        # under the same shared work/deadline counter.
        refined: list[tuple[str, int, int, int, int]] = []
        refined_any = False
        for tag, i1, i2, j1, j2 in work:
            work_ctr[0] += 1
            if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                _check_align_deadline()
            if work_ctr[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"equal-run normalization exceeded work limit ({ALIGN_MAX_WORK} steps)")
            if tag == "replace" and (
                i1 in touched_a or i2 in touched_a or j1 in touched_b or j2 in touched_b
            ):
                # First check if a[i1:i2] and b[j1:j2] share any line at all under the shared work budget;
                # disjoint spans (e.g., a 3-line vs 2,008-line trailing replace) cannot contain an equal run.
                a_len, b_len = i2 - i1, j2 - j1
                small_seq, s0, s1, big_seq, b0, b1 = (
                    (a, i1, i2, b, j1, j2) if a_len <= b_len else (b, j1, j2, a, i1, i2)
                )
                small_set: set[str] = set()
                for k in range(s0, s1):
                    work_ctr[0] += 1
                    if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                        _check_align_deadline()
                    if work_ctr[0] > ALIGN_MAX_WORK:
                        raise AlignBudgetError(f"equal-run normalization exceeded work limit ({ALIGN_MAX_WORK} steps)")
                    small_set.add(small_seq[k])
                has_common = False
                for k in range(b0, b1):
                    work_ctr[0] += 1
                    if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                        _check_align_deadline()
                    if work_ctr[0] > ALIGN_MAX_WORK:
                        raise AlignBudgetError(f"equal-run normalization exceeded work limit ({ALIGN_MAX_WORK} steps)")
                    if big_seq[k] in small_set:
                        has_common = True
                        break
                if has_common:
                    before_len = len(refined)
                    _myers_diff(a, i1, i2, b, j1, j2, ALIGN_MAX_EDITS, work_ctr, refined)
                    if len(refined) != before_len + 1 or refined[before_len] != (tag, i1, i2, j1, j2):
                        refined_any = True
                else:
                    refined.append((tag, i1, i2, j1, j2))
            else:
                refined.append((tag, i1, i2, j1, j2))
        if refined_any:
            work = _coalesce_opcodes(refined, work_ctr=work_ctr)
    if work_ctr[0] > ALIGN_MAX_WORK:
        raise AlignBudgetError(f"equal-run normalization exceeded work limit ({ALIGN_MAX_WORK} steps)")
    _check_align_deadline()
    return work


def _intern_line_seqs(a: list[str], b: list[str], work_ctr: list[int]) -> tuple[list[int], list[int]]:
    """Map distinct lines in `a` and `b` to compact integer IDs under byte-sensitive work and deadline
    accounting so Myers comparisons and normalization compare ints instead of multi-KiB strings."""
    ids: dict[str, int] = {}
    next_id = 0
    a_ids: list[int] = []
    b_ids: list[int] = []
    next_dl = work_ctr[0] + ALIGN_DEADLINE_STRIDE
    for seq, dst in ((a, a_ids), (b, b_ids)):
        for ln in seq:
            work_ctr[0] += (len(ln) >> 6) + 1
            if work_ctr[0] >= next_dl:
                _check_align_deadline()
                next_dl = work_ctr[0] + ALIGN_DEADLINE_STRIDE
            if work_ctr[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"line interning exceeded work limit ({ALIGN_MAX_WORK} steps)")
            lid = ids.get(ln)
            if lid is None:
                lid = next_id
                ids[ln] = lid
                next_id += 1
            dst.append(lid)
    _check_align_deadline()
    return a_ids, b_ids


def _line_opcodes(a: list[str], b: list[str]) -> list[tuple[str, int, int, int, int]]:
    """Bounded linear-space Myers opcodes for two line lists, enforcing ALIGN_MAX_EDITS, ALIGN_MAX_WORK,
    and periodic `git_deadline` checks across interning, trimming, and alignment for every caller."""
    _check_align_deadline()
    if a is b:
        return [("equal", 0, len(a), 0, len(b))] if a else []
    work_ctr = [0]
    a_ids, b_ids = _intern_line_seqs(a, b, work_ctr)
    raw: list[tuple[str, int, int, int, int]] = []
    _myers_diff(a_ids, 0, len(a_ids), b_ids, 0, len(b_ids), ALIGN_MAX_EDITS, work_ctr, raw)
    return _normalize_equal_runs(a_ids, b_ids, _coalesce_opcodes(raw, work_ctr=work_ctr), work_ctr=work_ctr)


def _tree_entries(repo_root: Path, rev: str, paths) -> dict[str, tuple[str, str]]:
    """(mode, object) of each of `paths` at `rev` in one ls-tree per 400 paths, ("", "") for an absent one;
    only the trees along those paths are read, and one that cannot be read raises, as in _git_tree_entry."""
    want = sorted(set(paths))
    out = {x: ("", "") for x in want}
    for i in range(0, len(want), 400):
        res = subprocess.run(
            ["git", "-C", str(repo_root), "--literal-pathspecs", "ls-tree", "-z", rev, "--", *want[i:i + 400]],
            capture_output=True, timeout=_git_timeout(),
        )
        if res.returncode != 0:
            raise ReadError(f"cannot read {len(want[i:i + 400])} path(s) at {rev[:12]}: "
                           f"{res.stderr.decode('utf-8', 'replace').strip()[-200:]}")
        for rec in res.stdout.split(b"\0"):
            if b"\t" not in rec:
                continue
            meta, name = rec.split(b"\t", 1)
            key = name.decode("utf-8", errors="surrogateescape")
            fields = meta.decode().split()
            if key in out and len(fields) >= 3:
                out[key] = (fields[0], fields[2])
    return out


def _git_tree_entry(repo_root: Path, rev: str, path: str) -> tuple[str, str]:
    """(mode, object) of `path` at `rev`, ("", "") when the path is absent there; a tree that cannot be read
    raises, since reading it as absent turns damage into a deletion."""
    res = subprocess.run(
        ["git", "-C", str(repo_root), "ls-tree", rev, "--", path],
        capture_output=True, text=True, timeout=_git_timeout(),
    )
    if res.returncode != 0:
        raise ReadError(f"cannot read {path!r} at {rev[:12]}: {res.stderr.strip()[-200:]}")
    if not res.stdout.strip():
        return "", ""
    line = res.stdout.strip().splitlines()[0]
    meta = line.split("\t", 1)[0].split()
    if len(meta) >= 3:
        return meta[0], meta[2]
    return "", ""


def _handoff_worker_commits_and_pids(repo_root: Path, handoff: dict) -> tuple[list[str], set[str]]:
    worker_base = str(handoff.get("base_sha") or "")
    worker_head = str(handoff.get("head_sha") or "")
    range_commits = (
        [c for c in _git_output(repo_root, "rev-list", "--reverse", f"{worker_base}..{worker_head}").splitlines() if c]
        if worker_base and worker_head and _git_ok(repo_root, "merge-base", "--is-ancestor", worker_base, worker_head)
        else []
    )
    worker_commits = range_commits or [str(c) for c in (handoff.get("commits") or []) if c]
    pids = {p for p in (_commit_patch_id(repo_root, c, reverse=False) for c in worker_commits) if p}
    return worker_commits, pids


def _prepare_lines(lines: list[str], *, strip_empty: bool, strip_eol: bool = False) -> list[str]:
    """Byte-sensitive deadline-aware line preparation avoiding unnecessary copies when both flags are False."""
    _check_align_deadline()
    if not strip_empty and not strip_eol:
        return lines
    out: list[str] = []
    scanned = 0
    next_dl = ALIGN_DEADLINE_STRIDE
    for ln in lines:
        scanned += (len(ln) >> 6) + 1
        if scanned >= next_dl:
            _check_align_deadline()
            next_dl = scanned + ALIGN_DEADLINE_STRIDE
        if strip_eol:
            ln = ln.rstrip("\r\n")
        if not strip_empty or ln.strip():
            out.append(ln)
    _check_align_deadline()
    return out


def _line_delta_profile(
    repo_root: Path, rev_a: str, rev_b: str, path: str, *, strip_empty: bool = True,
) -> tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]:
    """Return (mode_a, mode_b, seq_a, del_indices, rep_spans, ins_slots) across rev_a..rev_b."""
    mode_a, oid_a = _git_tree_entry(repo_root, rev_a, path) if rev_a else ("", "")
    mode_b, oid_b = _git_tree_entry(repo_root, rev_b, path) if rev_b else ("", "")
    keepends = not strip_empty
    if oid_a and oid_a == oid_b:
        _, lines_a = _git_blob_lines(repo_root, rev_a, path, keepends=keepends) if rev_a else (False, [])
        seq_a = _prepare_lines(lines_a, strip_empty=strip_empty)
        return mode_a, mode_b, seq_a, set(), [], {}
    _, lines_a = _git_blob_lines(repo_root, rev_a, path, keepends=keepends) if rev_a else (False, [])
    _, lines_b = _git_blob_lines(repo_root, rev_b, path, keepends=keepends) if rev_b else (False, [])
    seq_a = _prepare_lines(lines_a, strip_empty=strip_empty)
    seq_b = _prepare_lines(lines_b, strip_empty=strip_empty)
    del_indices: set[int] = set()
    rep_spans: list[tuple[int, int, set[str]]] = []
    ins_slots: dict[int, set[str]] = {}
    for tag, i1, i2, j1, j2 in _line_opcodes(seq_a, seq_b):
        if tag == "delete":
            del_indices.update(range(i1, i2))
        elif tag == "replace":
            rep_spans.append((i1, i2, set(seq_b[j1:j2])))
        elif tag == "insert":
            ins_slots.setdefault(i1, set()).update(seq_b[j1:j2])
    return mode_a, mode_b, seq_a, del_indices, rep_spans, ins_slots


def _map_s_index(equal_runs: list[tuple[int, int, int]], starts: list[int], s_idx: int) -> int | None:
    """Translate a single s_base_seq index to base_seq via sorted equal-run intervals in O(log K)."""
    if not equal_runs or s_idx < 0:
        return None
    pos = bisect.bisect_right(starts, s_idx) - 1
    if pos < 0:
        return None
    si1, si2, delta = equal_runs[pos]
    if si1 <= s_idx < si2:
        return s_idx + delta
    return None


def _map_s_range(equal_runs: list[tuple[int, int, int]], starts: list[int], si1: int, si2: int) -> set[int]:
    """Translate only the s_base_seq indices in [si1, si2) that fall inside equal_runs, checking deadline."""
    out: set[int] = set()
    if not equal_runs or si1 >= si2:
        return out
    pos = max(0, bisect.bisect_right(starts, si1) - 1)
    steps = 0
    while pos < len(equal_runs):
        r_lo, r_hi, delta = equal_runs[pos]
        if r_lo >= si2:
            break
        if r_hi > si1:
            lo = max(si1, r_lo)
            hi = min(si2, r_hi)
            for s_i in range(lo, hi):
                out.add(s_i + delta)
                steps += 1
                if (steps & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                    _check_align_deadline()
        pos += 1
    return out


_GIT_EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
_GIT_HUNK_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")


def _git_diff_opcodes_for_revs(
    repo_root: Path, rev_a: str, rev_b: str, path: str, len_a: int, len_b: int,
    *, ignore_cr: bool = False,
    work_ctr: list[int] | None = None,
) -> list[tuple[str, int, int, int, int]]:
    """Bounded streaming C-level `git diff -U0` opcodes for two revisions of `path` under git_deadline.
    Streams stdout in 64 KiB chunks (retaining only hunk-header state, never buffering the whole patch),
    charges scanned lines against work_ctr, and kills the process group on timeout/error."""
    ra = rev_a or _GIT_EMPTY_TREE
    rb = rev_b or _GIT_EMPTY_TREE
    cmd = [
        "git", "-C", str(repo_root),
        "-c", "color.ui=never", "-c", "color.diff=never",
        "-c", "diff.mnemonicPrefix=false", "-c", "diff.noprefix=false",
        "-c", "diff.interHunkContext=0", "-c", "core.quotepath=false",
        "--literal-pathspecs", "diff", "--no-color", "-U0", "--inter-hunk-context=0",
        "--no-renames", "--no-textconv", "--no-ext-diff",
    ]
    if ignore_cr:
        cmd.append("--ignore-cr-at-eol")
    cmd.extend([ra, rb, "--", path])
    if work_ctr is None:
        work_ctr = [0]
    ops: list[tuple[str, int, int, int, int]] = []
    pos_a = 0
    pos_b = 0
    saw_hunk = False
    has_non_ws = False
    stderr_tail = bytearray()

    def _kill_proc_group(proc: subprocess.Popen) -> None:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            try:
                proc.kill()
            except OSError:
                pass
        try:
            proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            pass

    def _consume_line(raw_ln: bytes) -> None:
        nonlocal pos_a, pos_b, saw_hunk, has_non_ws
        work_ctr[0] += 1
        if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"git diff parsing exceeded work limit ({ALIGN_MAX_WORK} steps)")
        if raw_ln.startswith((b"Binary files ", b"GIT binary patch")):
            raise AlignBudgetError(f"binary diff output for {path!r} cannot be aligned by lines")
        if raw_ln.startswith(b"@@ "):
            m = _GIT_HUNK_RE.match(raw_ln.decode("ascii", errors="ignore"))
            if not m:
                raise AlignBudgetError(f"unparseable git diff hunk header for {path!r}")
            saw_hunk = True
            a_start = int(m.group(1))
            a_cnt = 1 if m.group(2) is None else int(m.group(2))
            b_start = int(m.group(3))
            b_cnt = 1 if m.group(4) is None else int(m.group(4))
            i1 = a_start if a_cnt == 0 else a_start - 1
            i2 = i1 + a_cnt
            j1 = b_start if b_cnt == 0 else b_start - 1
            j2 = j1 + b_cnt
            if i1 < pos_a or j1 < pos_b or i2 > len_a or j2 > len_b:
                raise AlignBudgetError(f"git diff hunk coordinates out of bounds for {path!r}")
            if (i1 - pos_a) != (j1 - pos_b):
                raise AlignBudgetError(f"git diff equal span mismatch for {path!r}")
            if i1 > pos_a:
                ops.append(("equal", pos_a, i1, pos_b, j1))
            if i1 == i2:
                ops.append(("insert", i1, i2, j1, j2))
            elif j1 == j2:
                ops.append(("delete", i1, i2, j1, j2))
            else:
                ops.append(("replace", i1, i2, j1, j2))
            pos_a, pos_b = i2, j2
        elif not saw_hunk and not has_non_ws and raw_ln.strip():
            has_non_ws = True

    _check_align_deadline()
    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        start_new_session=True,  # LIFECYCLE-WAIVER: process-group isolation for bounded git diff timeout cleanup
    )
    assert proc.stdout is not None and proc.stderr is not None
    out_fd = proc.stdout.fileno()
    err_fd = proc.stderr.fileno()
    open_fds = [out_fd, err_fd]
    # Only keep the prefix of an incomplete line (we only need <= 256 bytes to recognize @@ / Binary headers).
    line_buf = bytearray()
    line_truncated = False
    try:
        while open_fds:
            rem = _git_timeout()
            ready, _, _ = select.select(open_fds, [], [], rem)
            if not ready:
                raise subprocess.TimeoutExpired(cmd, rem)
            for fd in ready:
                chunk = os.read(fd, 65_536)
                if not chunk:
                    open_fds.remove(fd)
                    continue
                if fd == err_fd:
                    stderr_tail.extend(chunk)
                    if len(stderr_tail) > 1024:
                        del stderr_tail[:-1024]
                    continue
                pos = 0
                clen = len(chunk)
                while pos < clen:
                    nl = chunk.find(b"\n", pos)
                    if nl == -1:
                        if not line_truncated:
                            need = 256 - len(line_buf)
                            if need > 0:
                                line_buf.extend(chunk[pos:pos + need])
                            if len(line_buf) >= 256:
                                line_truncated = True
                        break
                    if not line_buf and not line_truncated:
                        raw_ln = chunk[pos:nl]
                    else:
                        if not line_truncated:
                            need = 256 - len(line_buf)
                            if need > 0:
                                line_buf.extend(chunk[pos:min(nl, pos + need)])
                        raw_ln = bytes(line_buf)
                        line_buf.clear()
                        line_truncated = False
                    _consume_line(raw_ln)
                    pos = nl + 1
                _check_align_deadline()
        if line_buf:
            _consume_line(bytes(line_buf))
            line_buf.clear()
        rc = proc.wait(timeout=_git_timeout())
    except BaseException:
        _kill_proc_group(proc)
        raise
    finally:
        for pipe in (proc.stdout, proc.stderr):
            try:
                pipe.close()
            except OSError:
                pass
    if rc != 0:
        raise ReadError(f"git diff failed for {path!r} ({ra[:12]}..{rb[:12]}): "
                        f"{stderr_tail.decode('utf-8', 'replace').strip()[-200:]}")
    _check_align_deadline()
    if (len_a - pos_a) != (len_b - pos_b):
        raise AlignBudgetError(f"git diff trailing span mismatch for {path!r} ({len_a - pos_a} != {len_b - pos_b})")
    if not saw_hunk and has_non_ws:
        raise AlignBudgetError(f"git diff produced non-empty output without usable hunks for {path!r}")
    if pos_a < len_a:
        ops.append(("equal", pos_a, len_a, pos_b, len_b))
    return _coalesce_opcodes(ops, work_ctr=work_ctr)


def _norm_prefix_map(lines: list[str]) -> list[int]:
    """Prefix count of non-empty lines so raw index `i` maps in O(1) to normalized (blank-stripped) index."""
    _check_align_deadline()
    out = [0] * (len(lines) + 1)
    acc = 0
    scanned = 0
    next_dl = ALIGN_DEADLINE_STRIDE
    for idx, ln in enumerate(lines):
        scanned += (len(ln) >> 6) + 1
        if scanned >= next_dl:
            _check_align_deadline()
            next_dl = scanned + ALIGN_DEADLINE_STRIDE
        if ln.strip():
            acc += 1
        out[idx + 1] = acc
    _check_align_deadline()
    return out


def _translate_ops_to_norm(
    ops: list[tuple[str, int, int, int, int]],
    map_a: list[int],
    map_b: list[int],
    a_norm: list[str],
    b_norm: list[str],
    work_ctr: list[int],
) -> list[tuple[str, int, int, int, int]]:
    """Project raw-line opcodes into blank-stripped normalized coordinates and refine any projected
    replace span (trimming common prefix/suffix, and running bounded Myers on spans coalesced across
    blank lines) so blank-line alignment never manufactures false replacement overlap."""
    proj: list[tuple[str, int, int, int, int, bool]] = []
    for idx, (tag, i1, i2, j1, j2) in enumerate(ops):
        work_ctr[0] += 1
        if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"opcode projection exceeded work limit ({ALIGN_MAX_WORK} steps)")
        ni1, ni2 = map_a[i1], map_a[i2]
        nj1, nj2 = map_b[j1], map_b[j2]
        if ni1 == ni2 and nj1 == nj2:
            continue
        if tag == "equal":
            if proj and proj[-1][0] == "equal":
                _, pi1, _pi2, pj1, _pj2, _ = proj[-1]
                proj[-1] = ("equal", pi1, ni2, pj1, nj2, False)
            else:
                proj.append(("equal", ni1, ni2, nj1, nj2, False))
        else:
            if proj and proj[-1][0] != "equal":
                _, pi1, _pi2, pj1, _pj2, _ = proj[-1]
                ntag = "insert" if pi1 == ni2 else ("delete" if pj1 == nj2 else "replace")
                proj[-1] = (ntag, pi1, ni2, pj1, nj2, True)
            else:
                ntag = "insert" if ni1 == ni2 else ("delete" if nj1 == nj2 else "replace")
                proj.append((ntag, ni1, ni2, nj1, nj2, False))

    refined: list[tuple[str, int, int, int, int]] = []
    for tag, i1, i2, j1, j2, coalesced in proj:
        work_ctr[0] += 1
        if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"opcode refinement exceeded work limit ({ALIGN_MAX_WORK} steps)")
        if tag != "replace":
            refined.append((tag, i1, i2, j1, j2))
            continue
        # Strip any common normalized prefix/suffix exposed when blank lines were removed.
        pi1, pi2, pj1, pj2 = i1, i2, j1, j2
        while pi1 < pi2 and pj1 < pj2 and a_norm[pi1] == b_norm[pj1]:
            work_ctr[0] += 1
            if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                _check_align_deadline()
            if work_ctr[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"opcode refinement exceeded work limit ({ALIGN_MAX_WORK} steps)")
            pi1 += 1
            pj1 += 1
        if pi1 > i1:
            refined.append(("equal", i1, pi1, j1, pj1))
        suf_a, suf_b = pi2, pj2
        while suf_a > pi1 and suf_b > pj1 and a_norm[suf_a - 1] == b_norm[suf_b - 1]:
            work_ctr[0] += 1
            if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                _check_align_deadline()
            if work_ctr[0] > ALIGN_MAX_WORK:
                raise AlignBudgetError(f"opcode refinement exceeded work limit ({ALIGN_MAX_WORK} steps)")
            suf_a -= 1
            suf_b -= 1
        if pi1 < suf_a and pj1 < suf_b:
            if coalesced:
                # Check whether a_norm[pi1:suf_a] and b_norm[pj1:suf_b] share any line before invoking Myers,
                # so disjoint replacements coalesced across an unchanged blank line never hit ALIGN_MAX_EDITS.
                a_len, b_len = suf_a - pi1, suf_b - pj1
                small_seq, s0, s1, big_seq, b0, b1 = (
                    (a_norm, pi1, suf_a, b_norm, pj1, suf_b)
                    if a_len <= b_len
                    else (b_norm, pj1, suf_b, a_norm, pi1, suf_a)
                )
                small_set: set[str] = set()
                for k in range(s0, s1):
                    work_ctr[0] += 1
                    if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                        _check_align_deadline()
                    if work_ctr[0] > ALIGN_MAX_WORK:
                        raise AlignBudgetError(f"opcode refinement exceeded work limit ({ALIGN_MAX_WORK} steps)")
                    small_set.add(small_seq[k])
                has_common = False
                for k in range(b0, b1):
                    work_ctr[0] += 1
                    if (work_ctr[0] & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
                        _check_align_deadline()
                    if work_ctr[0] > ALIGN_MAX_WORK:
                        raise AlignBudgetError(f"opcode refinement exceeded work limit ({ALIGN_MAX_WORK} steps)")
                    if big_seq[k] in small_set:
                        has_common = True
                        break
                if has_common:
                    _myers_diff(a_norm, pi1, suf_a, b_norm, pj1, suf_b, ALIGN_MAX_EDITS, work_ctr, refined)
                else:
                    refined.append(("replace", pi1, suf_a, pj1, suf_b))
            else:
                refined.append(("replace", pi1, suf_a, pj1, suf_b))
        elif pi1 < suf_a:
            refined.append(("delete", pi1, suf_a, pj1, suf_b))
        elif pj1 < suf_b:
            refined.append(("insert", pi1, suf_a, pj1, suf_b))
        if suf_a < pi2:
            refined.append(("equal", suf_a, pi2, suf_b, pj2))
    return _coalesce_opcodes(refined, work_ctr=work_ctr)


def _ops_overlap_worker_indexed(
    w_del: set[int],
    w_rep: list[tuple[int, int, set[str]]],
    w_ins: dict[int, set[str]],
    base_len: int,
    s_base_len: int,
    s_head_lines: list[str],
    equal_runs: list[tuple[int, int, int]],
    cand_ops: list[tuple[str, int, int, int, int]],
    *,
    norm_set_fn,
    work_ctr: list[int] | None = None,
) -> bool:
    """Indexed O(R log R) overlap check between candidate opcodes and worker delta with shared work budget."""
    if work_ctr is None:
        work_ctr = [0]
    next_deadline_at = work_ctr[0] + ALIGN_DEADLINE_STRIDE

    def _charge(n: int = 1) -> None:
        nonlocal next_deadline_at
        work_ctr[0] += n
        if work_ctr[0] >= next_deadline_at:
            _check_align_deadline()
            next_deadline_at = work_ctr[0] + ALIGN_DEADLINE_STRIDE
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"overlap matching exceeded work limit ({ALIGN_MAX_WORK} steps)")

    _check_align_deadline()
    run_starts: list[int] = []
    for r in equal_runs:
        _charge(1)
        run_starts.append(r[0])

    rep_ordered = True
    prev_rep = -1
    rep_starts: list[int] = []
    for r in w_rep:
        _charge(1)
        if r[0] < prev_rep:
            rep_ordered = False
        prev_rep = r[0]
        rep_starts.append(r[0])
    if rep_ordered:
        rep_sorted = w_rep
    else:
        _charge(len(w_rep))
        rep_sorted = sorted(w_rep, key=lambda r: r[0])
        rep_starts = []
        for r in rep_sorted:
            _charge(1)
            rep_starts.append(r[0])

    ins_ordered = True
    prev_ins = -1
    ins_keys: list[int] = []
    for k in w_ins:
        _charge(1)
        if k < prev_ins:
            ins_ordered = False
        prev_ins = k
        ins_keys.append(k)
    if not ins_ordered:
        _charge(len(ins_keys))
        ins_keys.sort()

    def _bounded_added_set(start: int, end: int) -> set[str]:
        out: set[str] = set()
        for i in range(start, end):
            _charge(1)
            out.add(s_head_lines[i])
        return out

    def _mapped_intervals(si1: int, si2: int) -> list[tuple[int, int]]:
        """Return sorted base-space [b_lo, b_hi) intervals corresponding to s-space [si1, si2)."""
        out: list[tuple[int, int]] = []
        if not equal_runs or si1 >= si2:
            return out
        pos = max(0, bisect.bisect_right(run_starts, si1) - 1)
        while pos < len(equal_runs):
            _charge(1)
            r_lo, r_hi, delta = equal_runs[pos]
            if r_lo >= si2:
                break
            if r_hi > si1:
                lo = max(si1, r_lo) + delta
                hi = min(si2, r_hi) + delta
                if hi > lo:
                    out.append((lo, hi))
            pos += 1
        return out

    def _sets_intersect_bounded(s_added: set[str], w_added: set[str]) -> bool:
        small, big = (s_added, w_added) if len(s_added) <= len(w_added) else (w_added, s_added)
        for item in small:
            _charge(1)
            if item in big:
                return True
        return False

    def _intervals_hit_rep(b_intervals: list[tuple[int, int]], s_added: set[str], *, inclusive: bool = False) -> bool:
        if not rep_sorted or not s_added:
            return False
        for b_lo, b_hi in b_intervals:
            # Find first rep span that could overlap [b_lo, b_hi] (or [b_lo, b_hi)).
            # Since worker replace spans are disjoint and sorted by wi1, start at bisect_right(rep_starts, b_lo) - 1.
            pos = max(0, bisect.bisect_right(rep_starts, b_lo) - 1)
            while pos < len(rep_sorted):
                _charge(1)
                wi1, wi2, w_added = rep_sorted[pos]
                if (wi1 > b_hi) if inclusive else (wi1 >= b_hi):
                    break
                overlaps = (wi2 >= b_lo) if inclusive else (wi2 > b_lo)
                if overlaps and _sets_intersect_bounded(s_added, w_added):
                    return True
                pos += 1
        return False

    def _intervals_hit_ins(b_intervals: list[tuple[int, int]], s_added: set[str], *, pad_right: int = 0) -> bool:
        if not ins_keys or not s_added:
            return False
        for b_lo, b_hi in b_intervals:
            lo = b_lo
            hi = b_hi + pad_right
            pos = bisect.bisect_left(ins_keys, lo)
            while pos < len(ins_keys):
                _charge(1)
                slot = ins_keys[pos]
                if slot > hi:
                    break
                if _sets_intersect_bounded(s_added, w_ins[slot]):
                    return True
                pos += 1
        return False

    for tag, si1, si2, sj1, sj2 in cand_ops:
        _charge(1)
        if tag == "delete":
            if w_del:
                for b_lo, b_hi in _mapped_intervals(si1, si2):
                    for b_i in range(b_lo, b_hi):
                        _charge(1)
                        if b_i in w_del:
                            _check_align_deadline()
                            return True
        elif tag == "replace":
            b_ivs = _mapped_intervals(si1, si2)
            if not b_ivs:
                continue
            s_added = _bounded_added_set(sj1, sj2)
            if _intervals_hit_rep(b_ivs, s_added, inclusive=False):
                _check_align_deadline()
                return True
            # slot in b_idxs or (slot - 1 in b_idxs) <=> slot in [b_lo, b_hi] for each [b_lo, b_hi)
            if _intervals_hit_ins([(lo, hi) for lo, hi in b_ivs], s_added, pad_right=0):
                _check_align_deadline()
                return True
        elif tag == "insert":
            b_hi = _map_s_index(equal_runs, run_starts, si1)
            if b_hi is None and si1 == s_base_len:
                b_hi = base_len
            b_prev = _map_s_index(equal_runs, run_starts, si1 - 1)
            b_lo = (b_prev + 1) if b_prev is not None else (0 if si1 == 0 else None)
            if b_lo is None and b_hi is None:
                slot_lo = slot_hi = None
            elif b_lo is None:
                slot_lo = slot_hi = b_hi
            elif b_hi is None:
                slot_lo = slot_hi = b_lo
            else:
                slot_lo, slot_hi = min(b_lo, b_hi), max(b_lo, b_hi)
            if slot_lo is not None and slot_hi is not None:
                s_added = _bounded_added_set(sj1, sj2)
                if _intervals_hit_ins([(slot_lo, slot_hi)], s_added, pad_right=0):
                    _check_align_deadline()
                    return True
                if _intervals_hit_rep([(slot_lo, slot_hi)], s_added, inclusive=True):
                    _check_align_deadline()
                    return True
    _check_align_deadline()
    return False


_NON_LF_LINE_BREAKS = ("\r", "\x0b", "\x0c", "\x1c", "\x1d", "\x1e", "\x85", "\u2028", "\u2029")


def _assert_git_compatible_line_endings(lines: list[str], path: str) -> None:
    """Git diff splits records only on LF, while Python splitlines splits on CR, VT, FF, FS/GS/RS,
    NEL, and Unicode LS/PS. Refuse fallback alignment (raising AlignBudgetError) whenever any record
    uses a non-LF Python line separator."""
    last = len(lines) - 1
    for idx, ln in enumerate(lines):
        if (idx & (ALIGN_DEADLINE_STRIDE - 1)) == 0:
            _check_align_deadline()
        if ln.endswith(_NON_LF_LINE_BREAKS) or (idx < last and not ln.endswith("\n")):
            raise AlignBudgetError(f"non-LF record separator in {path!r} is incompatible with git diff coordinates")


def _git_worker_delta_profile(
    repo_root: Path,
    worker_base: str,
    worker_head: str,
    path: str,
    *,
    strip_empty: bool,
    w_m0: str,
    w_m1: str,
    work_ctr: list[int],
) -> tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]:
    """Build and return the cached worker line-delta profile via bounded streaming git diff when
    pure-Python Myers exceeds ALIGN_MAX_EDITS / ALIGN_MAX_WORK."""
    _, w_base_lines = _git_blob_lines(repo_root, worker_base, path, keepends=True) if worker_base else (False, [])
    _, w_head_lines = _git_blob_lines(repo_root, worker_head, path, keepends=True) if worker_head else (False, [])
    _assert_git_compatible_line_endings(w_base_lines, path)
    _assert_git_compatible_line_endings(w_head_lines, path)
    w_ops_raw = _git_diff_opcodes_for_revs(
        repo_root, worker_base, worker_head, path, len(w_base_lines), len(w_head_lines),
        ignore_cr=strip_empty, work_ctr=work_ctr,
    )
    if strip_empty:
        map_wb = _norm_prefix_map(w_base_lines)
        map_wh = _norm_prefix_map(w_head_lines)
        w_base_norm = _prepare_lines(w_base_lines, strip_empty=True, strip_eol=True)
        w_head_norm = _prepare_lines(w_head_lines, strip_empty=True, strip_eol=True)
        w_ops = _translate_ops_to_norm(w_ops_raw, map_wb, map_wh, w_base_norm, w_head_norm, work_ctr)
    else:
        w_ops = w_ops_raw
        w_base_norm, w_head_norm = w_base_lines, w_head_lines
    w_ops = _normalize_equal_runs(w_base_norm, w_head_norm, w_ops, work_ctr=work_ctr)

    next_dl = work_ctr[0] + ALIGN_DEADLINE_STRIDE

    def _prep_charge(n: int = 1) -> None:
        nonlocal next_dl
        work_ctr[0] += n
        if work_ctr[0] >= next_dl:
            _check_align_deadline()
            next_dl = work_ctr[0] + ALIGN_DEADLINE_STRIDE
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"worker profile preparation exceeded work limit ({ALIGN_MAX_WORK} steps)")

    w_del: set[int] = set()
    w_rep: list[tuple[int, int, set[str]]] = []
    w_ins: dict[int, set[str]] = {}
    for tag, i1, i2, j1, j2 in w_ops:
        _prep_charge(1)
        if tag == "delete":
            for idx_d in range(i1, i2):
                _prep_charge(1)
                w_del.add(idx_d)
        elif tag == "replace":
            added: set[str] = set()
            for idx_j in range(j1, j2):
                _prep_charge(1)
                added.add(w_head_norm[idx_j])
            w_rep.append((i1, i2, added))
        elif tag == "insert":
            slot_set = w_ins.setdefault(i1, set())
            for idx_j in range(j1, j2):
                _prep_charge(1)
                slot_set.add(w_head_norm[idx_j])
    return (w_m0, w_m1, w_base_norm, w_del, w_rep, w_ins)


def _single_path_overlaps_delta_git(
    repo_root: Path, sha: str, sha_parent: str, path: str,
    worker_base: str, worker_head: str, *, strip_empty: bool,
    cached_worker_profile: tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]] | None = None,
) -> bool:
    """Bounded streaming C-level git-diff fallback when pure-Python alignment exceeds ALIGN_MAX_EDITS / ALIGN_MAX_WORK.
    Validates LF-compatible record boundaries, refines and normalizes equal runs identically to the Python
    matcher, reuses any cached worker profile, and enforces a single shared work and deadline budget."""
    work_ctr = [0]
    _, w_base_lines = _git_blob_lines(repo_root, worker_base, path, keepends=True) if worker_base else (False, [])
    _, s_base_lines = _git_blob_lines(repo_root, sha_parent, path, keepends=True) if sha_parent else (False, [])
    _, s_head_lines = _git_blob_lines(repo_root, sha, path, keepends=True) if sha else (False, [])
    _assert_git_compatible_line_endings(w_base_lines, path)
    _assert_git_compatible_line_endings(s_base_lines, path)
    _assert_git_compatible_line_endings(s_head_lines, path)

    if cached_worker_profile is None:
        _, w_head_lines = _git_blob_lines(repo_root, worker_head, path, keepends=True) if worker_head else (False, [])
        _assert_git_compatible_line_endings(w_head_lines, path)
        w_ops_raw = _git_diff_opcodes_for_revs(
            repo_root, worker_base, worker_head, path, len(w_base_lines), len(w_head_lines),
            ignore_cr=strip_empty, work_ctr=work_ctr,
        )
    else:
        w_head_lines = []
        w_ops_raw = []

    b_ops_raw = _git_diff_opcodes_for_revs(
        repo_root, worker_base, sha_parent, path, len(w_base_lines), len(s_base_lines),
        ignore_cr=strip_empty, work_ctr=work_ctr,
    )
    c_ops_raw = _git_diff_opcodes_for_revs(
        repo_root, sha_parent, sha, path, len(s_base_lines), len(s_head_lines),
        ignore_cr=strip_empty, work_ctr=work_ctr,
    )

    if strip_empty:
        map_wb = _norm_prefix_map(w_base_lines)
        map_sb = _norm_prefix_map(s_base_lines)
        map_sh = _norm_prefix_map(s_head_lines)
        w_base_norm = (
            cached_worker_profile[2] if cached_worker_profile is not None
            else _prepare_lines(w_base_lines, strip_empty=True, strip_eol=True)
        )
        s_base_norm = _prepare_lines(s_base_lines, strip_empty=True, strip_eol=True)
        s_head_norm = _prepare_lines(s_head_lines, strip_empty=True, strip_eol=True)
        if cached_worker_profile is None:
            map_wh = _norm_prefix_map(w_head_lines)
            w_head_norm = _prepare_lines(w_head_lines, strip_empty=True, strip_eol=True)
            w_ops = _translate_ops_to_norm(w_ops_raw, map_wb, map_wh, w_base_norm, w_head_norm, work_ctr)
        else:
            w_head_norm = []
            w_ops = []
        b_ops = _translate_ops_to_norm(b_ops_raw, map_wb, map_sb, w_base_norm, s_base_norm, work_ctr)
        c_ops = _translate_ops_to_norm(c_ops_raw, map_sb, map_sh, s_base_norm, s_head_norm, work_ctr)
        base_len, s_base_len = map_wb[-1], map_sb[-1]
    else:
        w_ops, b_ops, c_ops = w_ops_raw, b_ops_raw, c_ops_raw
        w_base_norm = cached_worker_profile[2] if cached_worker_profile is not None else w_base_lines
        w_head_norm = w_head_lines
        s_base_norm, s_head_norm = s_base_lines, s_head_lines
        base_len, s_base_len = len(w_base_lines), len(s_base_lines)

    if cached_worker_profile is None:
        w_ops = _normalize_equal_runs(w_base_norm, w_head_norm, w_ops, work_ctr=work_ctr)
    b_ops = _normalize_equal_runs(w_base_norm, s_base_norm, b_ops, work_ctr=work_ctr)
    c_ops = _normalize_equal_runs(s_base_norm, s_head_norm, c_ops, work_ctr=work_ctr)

    next_dl = work_ctr[0] + ALIGN_DEADLINE_STRIDE

    def _prep_charge(n: int = 1) -> None:
        nonlocal next_dl
        work_ctr[0] += n
        if work_ctr[0] >= next_dl:
            _check_align_deadline()
            next_dl = work_ctr[0] + ALIGN_DEADLINE_STRIDE
        if work_ctr[0] > ALIGN_MAX_WORK:
            raise AlignBudgetError(f"worker profile preparation exceeded work limit ({ALIGN_MAX_WORK} steps)")

    if cached_worker_profile is not None:
        _, _, _, w_del, w_rep, w_ins = cached_worker_profile
    else:
        w_del = set()
        w_rep = []
        w_ins = {}
        for tag, i1, i2, j1, j2 in w_ops:
            _prep_charge(1)
            if tag == "delete":
                for idx_d in range(i1, i2):
                    _prep_charge(1)
                    w_del.add(idx_d)
            elif tag == "replace":
                added: set[str] = set()
                for idx_j in range(j1, j2):
                    _prep_charge(1)
                    added.add(w_head_norm[idx_j])
                w_rep.append((i1, i2, added))
            elif tag == "insert":
                slot_set = w_ins.setdefault(i1, set())
                for idx_j in range(j1, j2):
                    _prep_charge(1)
                    slot_set.add(w_head_norm[idx_j])
    if not (w_del or w_rep or w_ins):
        return False
    equal_runs: list[tuple[int, int, int]] = []
    for tag, bi1, bi2, si1, si2 in b_ops:
        _prep_charge(1)
        if tag == "equal" and si2 > si1:
            equal_runs.append((si1, si2, bi1 - si1))
    return _ops_overlap_worker_indexed(
        w_del, w_rep, w_ins, base_len, s_base_len, s_head_norm, equal_runs, c_ops,
        norm_set_fn=set, work_ctr=work_ctr,
    )


def _single_path_overlaps_delta_mode(
    repo_root: Path,
    sha: str,
    sha_parent: str,
    path: str,
    worker_profiles: dict[str, tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]],
    worker_base: str,
    worker_head: str,
    *,
    strip_empty: bool,
) -> bool:
    # Resolve per-path exact/create/delete/mode transitions before reading blobs or aligning lines so a large
    # exact addition/deletion never hits AlignBudgetError.
    s_m0, s_oid0 = _git_tree_entry(repo_root, sha_parent, path) if sha_parent else ("", "")
    s_m1, s_oid1 = _git_tree_entry(repo_root, sha, path) if sha else ("", "")
    if path not in worker_profiles:
        w_m0, w_oid0 = _git_tree_entry(repo_root, worker_base, path) if worker_base else ("", "")
        w_m1, w_oid1 = _git_tree_entry(repo_root, worker_head, path) if worker_head else ("", "")
        if (w_m0, w_oid0) == (s_m0, s_oid0) and (w_m1, w_oid1) == (s_m1, s_oid1) and (w_m0, w_oid0) != (w_m1, w_oid1):
            return True
        if w_m0 == "" and w_m1 != "" and s_m0 == "" and s_m1 != "":
            return True
        if w_m0 != "" and w_m1 == "" and s_m0 != "" and s_m1 == "":
            return True
        if w_m0 != w_m1 and s_m0 != s_m1 and s_m1 == w_m1:
            return True
        if s_oid0 == s_oid1 or w_oid0 == w_oid1:
            return False
        try:
            worker_profiles[path] = _line_delta_profile(repo_root, worker_base, worker_head, path, strip_empty=strip_empty)
        except AlignBudgetError:
            worker_profiles[path] = _git_worker_delta_profile(
                repo_root, worker_base, worker_head, path,
                strip_empty=strip_empty, w_m0=w_m0, w_m1=w_m1, work_ctr=[0],
            )
    w_m0, w_m1, base_seq, w_del_indices, w_rep_spans, w_ins_slots = worker_profiles[path]
    if w_m0 == "" and w_m1 != "" and s_m0 == "" and s_m1 != "":
        return True
    if w_m0 != "" and w_m1 == "" and s_m0 != "" and s_m1 == "":
        return True
    if w_m0 != w_m1 and s_m0 != s_m1 and s_m1 == w_m1:
        return True
    if s_oid0 == s_oid1:
        return False
    if not (w_del_indices or w_rep_spans or w_ins_slots):
        return False
    keepends = not strip_empty
    _, lines_s0 = _git_blob_lines(repo_root, sha_parent, path, keepends=keepends) if sha_parent else (False, [])
    _, lines_s1 = _git_blob_lines(repo_root, sha, path, keepends=keepends) if sha else (False, [])
    s_base_seq = _prepare_lines(lines_s0, strip_empty=strip_empty)
    s_head_seq = _prepare_lines(lines_s1, strip_empty=strip_empty)
    try:
        base_ops = _line_opcodes(base_seq, s_base_seq)
        cand_ops = _line_opcodes(s_base_seq, s_head_seq)
    except AlignBudgetError:
        return _single_path_overlaps_delta_git(
            repo_root, sha, sha_parent, path, worker_base, worker_head,
            strip_empty=strip_empty, cached_worker_profile=worker_profiles[path],
        )
    equal_runs = [(si1, si2, bi1 - si1) for tag, bi1, bi2, si1, si2 in base_ops if tag == "equal" and si2 > si1]
    return _ops_overlap_worker_indexed(
        w_del_indices, w_rep_spans, w_ins_slots,
        len(base_seq), len(s_base_seq), s_head_seq, equal_runs, cand_ops, norm_set_fn=set,
    )


def _single_path_overlaps_delta(
    repo_root: Path,
    sha: str,
    sha_parent: str,
    path: str,
    worker_profiles: dict[str, tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]],
    worker_base: str,
    worker_head: str,
    *,
    strip_empty: bool,
    allow_empty_fallback: bool = False,
) -> bool:
    if not strip_empty:
        return _single_path_overlaps_delta_mode(
            repo_root, sha, sha_parent, path, worker_profiles, worker_base, worker_head, strip_empty=False,
        )
    if _single_path_overlaps_delta_mode(
        repo_root, sha, sha_parent, path, worker_profiles, worker_base, worker_head, strip_empty=True,
    ):
        return True
    p = worker_profiles.get(path)
    if p is None:
        return False
    if p[0] == p[1] and not (p[3] or p[4] or p[5]):
        raw_profiles: dict[str, tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]] = {}
        if _single_path_overlaps_delta_mode(
            repo_root, sha, sha_parent, path, raw_profiles, worker_base, worker_head, strip_empty=False,
        ):
            return True
        if allow_empty_fallback:
            rp = raw_profiles.get(path)
            if rp is None:
                return False
            cand_raw = _line_delta_profile(repo_root, sha_parent, sha, path, strip_empty=False)
            return (
                not (rp[3] or rp[4] or rp[5]) and rp[0] == rp[1]
                and not (cand_raw[3] or cand_raw[4] or cand_raw[5]) and cand_raw[0] == cand_raw[1]
            )
    return False


def _commit_overlaps_worker_delta(
    repo_root: Path,
    sha: str,
    overlap_paths: set[str],
    worker_profiles: dict[str, tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]],
    worker_base: str,
    worker_head: str,
    *,
    strip_empty: bool = True,
    require_all: bool = False,
    allow_empty_fallback: bool = False,
) -> bool:
    if not overlap_paths:
        return False
    sha_parent = f"{sha}^" if _git_ok(repo_root, "rev-parse", "--verify", "--quiet", f"{sha}^") else ""
    results = [
        _single_path_overlaps_delta(
            repo_root, sha, sha_parent, path, worker_profiles, worker_base, worker_head,
            strip_empty=strip_empty, allow_empty_fallback=allow_empty_fallback,
        )
        for path in sorted(overlap_paths)
    ]
    return all(results) if require_all else any(results)


def _touched_paths_for_commit(repo_root: Path, sha: str) -> list[str]:
    """Paths a commit changes, leaving out the lane map's generated ones (see _generated_pathspec):
    every caller compares a worker commit with its copy on main, which carries main's refresh."""
    ct_raw = _git_bytes(repo_root, "diff-tree", "--no-commit-id", "--root", "--no-renames", "-r", "--name-only", "-z", sha,
                        *_generated_pathspec(repo_root))
    return [p.decode("utf-8", errors="surrogateescape") for p in ct_raw.split(b"\0") if p]


def _commit_paths(repo_root: Path, sha: str, cache: dict[str, set[str]]) -> set[str]:
    """`_touched_paths_for_commit` as a set, read once per commit into `cache`."""
    if sha not in cache:
        cache[sha] = set(_touched_paths_for_commit(repo_root, sha))
    return cache[sha]


def _is_commit_pair_aligned(
    repo_root: Path,
    ref_base: str,
    ref_head: str,
    cand_sha: str,
    overlap_paths: set[str],
    *,
    whitespace_sensitive: bool = False,
    require_all: bool = False,
) -> bool:
    if not overlap_paths:
        return True
    # Resolve exact (pre, post) transitions per path so an exact large file addition alongside a drifted small
    # edit only aligns the unresolved paths instead of defeating the shortcut for the whole path set.
    paths = sorted(overlap_paths)
    cand_pre = _tree_entries(repo_root, f"{cand_sha}^", paths)
    cand_post = _tree_entries(repo_root, cand_sha, paths)
    ref_pre = _tree_entries(repo_root, ref_base, paths)
    ref_post = _tree_entries(repo_root, ref_head, paths)
    unresolved = {p for p in paths if not (cand_pre[p] == ref_pre[p] and cand_post[p] == ref_post[p])}
    if not unresolved:
        return True
    if not require_all and len(unresolved) < len(paths):
        return True
    profiles: dict[str, tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]] = {}
    return _commit_overlaps_worker_delta(
        repo_root, cand_sha, unresolved, profiles, ref_base, ref_head,
        strip_empty=not whitespace_sensitive, require_all=require_all, allow_empty_fallback=True,
    )


def _is_true_revert_commit(
    repo_root: Path,
    orig_sha: str,
    cand_sha: str,
    *,
    orig_fwd: str,
    orig_rev: str,
    cand_pid: str,
    path_cache: dict[str, set[str]],
) -> bool:
    if not cand_pid or not orig_rev or cand_pid != orig_rev:
        return False
    orig_paths = _commit_paths(repo_root, orig_sha, path_cache)
    cand_paths = _commit_paths(repo_root, cand_sha, path_cache)
    if not orig_paths or orig_paths != cand_paths:
        return False
    orig_parent = f"{orig_sha}^" if _git_ok(repo_root, "rev-parse", "--verify", "--quiet", f"{orig_sha}^") else ""
    return _is_commit_pair_aligned(
        repo_root, orig_sha, orig_parent, cand_sha, orig_paths,
        whitespace_sensitive=(orig_fwd == orig_rev), require_all=True,
    )


def _is_true_forward_commit(
    repo_root: Path,
    orig_sha: str,
    cand_sha: str,
    *,
    orig_fwd: str,
    orig_rev: str,
    cand_pid: str,
    path_cache: dict[str, set[str]],
) -> bool:
    if cand_sha == orig_sha:
        return True
    if not cand_pid or not orig_fwd or cand_pid != orig_fwd:
        return False
    orig_paths = _commit_paths(repo_root, orig_sha, path_cache)
    cand_paths = _commit_paths(repo_root, cand_sha, path_cache)
    if not orig_paths or orig_paths != cand_paths:
        return False
    orig_parent = f"{orig_sha}^" if _git_ok(repo_root, "rev-parse", "--verify", "--quiet", f"{orig_sha}^") else ""
    return _is_commit_pair_aligned(
        repo_root, orig_parent, orig_sha, cand_sha, orig_paths,
        whitespace_sensitive=(orig_fwd == orig_rev), require_all=True,
    )


def _commit_matches_worker_hunk(
    repo_root: Path,
    handoff: dict,
    lane_map: dict | None,
    sha: str,
    *,
    worker_entries: list[tuple[str, str, str]],
    worker_commits: list[str],
    worker_pids: set[str],
    pid: str,
    path_cache: dict[str, set[str]],
) -> bool:
    if sha in set(worker_commits):
        return True
    if not (worker_pids and pid in worker_pids):
        return False
    leased = list(handoff.get("leased_paths") or [])
    generated = set((lane_map or {}).get("generated") or [])
    cand_paths = _commit_paths(repo_root, sha, path_cache)
    if leased:
        for path in cand_paths:
            if lanes.is_orchestrator_only(path) and not any(lanes._covers(e, path) for e in leased):
                return False
            if path in generated:
                continue
            if not any(lanes._covers(e, path) for e in leased):
                return False
    cand_nongen = {p for p in cand_paths if p not in generated}
    for w_sha, w_fwd, w_rev in worker_entries:
        if pid != w_fwd:
            continue
        w_paths = _commit_paths(repo_root, w_sha, path_cache)
        w_nongen = {p for p in w_paths if p not in generated}
        if cand_nongen != w_nongen:
            continue
        if not w_nongen:
            return True
        if _is_true_forward_commit(
            repo_root, w_sha, sha, orig_fwd=w_fwd, orig_rev=w_rev, cand_pid=pid, path_cache=path_cache,
        ):
            return True
    return False


def _matching_handoff_commits_on_tip(
    repo_root: Path,
    handoff: dict,
    main_tip: str,
    *,
    lane_map: dict | None = None,
    since: str | None = None,
    uncertain_out: list[str] | None = None,
) -> list[str]:
    """`since`, when given, is a commit on the range whose history is already settled (a proven rollback):
    only the commits after it are scanned. When `uncertain_out` is provided, commits whose alignment hits
    AlignBudgetError are recorded there instead of raising or being promoted into verified `matches`."""
    pre_sha = str(handoff.get("pre_integration_main_sha") or "")
    if not pre_sha or not _git_ok(repo_root, "merge-base", "--is-ancestor", pre_sha, main_tip):
        return []
    worker_commits, worker_pids = _handoff_worker_commits_and_pids(repo_root, handoff)
    worker_set = set(worker_commits)
    known_integrated = {str(s) for s in (handoff.get("integrated_shas") or []) if s}
    leased = list(handoff.get("leased_paths") or [])
    generated = set((lane_map or {}).get("generated") or [])
    worker_base = str(handoff.get("base_sha") or "")
    worker_head = str(handoff.get("head_sha") or "")
    worker_paths = _changed_paths_in_range(repo_root, worker_base, worker_head) if (worker_base and worker_head) else set()
    worker_paths_nongen = {p for p in worker_paths if p not in generated}
    worker_profiles: dict[str, tuple[str, str, list[str], set[int], list[tuple[int, int, set[str]]], dict[int, set[str]]]] = {}
    pre_entries: list[tuple[str, str, str]] | None = None
    worker_entries: list[tuple[str, str, str]] = [
        (c, _commit_patch_id(repo_root, c, reverse=False), _commit_patch_id(repo_root, c, reverse=True))
        for c in worker_commits
    ]
    prior_entries: list[tuple[str, str, str]] = []
    window_entries: list[tuple[str, str, str]] = []
    path_cache: dict[str, set[str]] = {}
    matches: list[str] = []

    def _mark_uncertain(cand: str) -> None:
        if uncertain_out is not None and cand not in uncertain_out:
            uncertain_out.append(cand)

    for sha in _git_output(repo_root, "rev-list", "--reverse", f"{since or pre_sha}..{main_tip}").splitlines():
        if not sha:
            continue
        pid = _commit_patch_id(repo_root, sha, reverse=False)
        rpid = _commit_patch_id(repo_root, sha, reverse=True)
        if sha in worker_set or sha in known_integrated:
            matches.append(sha)
            prior_entries.append((sha, pid, rpid))
            window_entries.append((sha, pid, rpid))
            continue
        rev_candidates = [e for e in (*prior_entries, *window_entries) if e[2] and pid == e[2]]
        is_rev = False
        rev_uncertain = False
        for orig_sha, orig_fwd, orig_rev in rev_candidates:
            try:
                if _is_true_revert_commit(
                    repo_root, orig_sha, sha, orig_fwd=orig_fwd, orig_rev=orig_rev, cand_pid=pid, path_cache=path_cache,
                ):
                    is_rev = True
                    break
            except AlignBudgetError:
                if uncertain_out is None:
                    raise
                rev_uncertain = True
        if is_rev:
            continue
        window_entries.append((sha, pid, rpid))
        if rev_uncertain:
            # Only retain reverse-patch uncertainty when the commit actually touches this handoff's paths.
            if worker_paths_nongen and (_commit_paths(repo_root, sha, path_cache) & worker_paths_nongen):
                _mark_uncertain(sha)
            continue
        try:
            hunk_matched = _commit_matches_worker_hunk(
                repo_root, handoff, lane_map, sha,
                worker_entries=worker_entries, worker_commits=worker_commits,
                worker_pids=worker_pids, pid=pid, path_cache=path_cache,
            )
        except AlignBudgetError:
            if uncertain_out is None:
                raise
            _mark_uncertain(sha)
            continue
        if hunk_matched:
            matches.append(sha)
            prior_entries.append((sha, pid, rpid))
            continue
        if leased and worker_base and worker_head:
            touched = _touched_paths_for_commit(repo_root, sha)
            if touched:
                saw_leased = False
                confined = True
                touched_nongen: set[str] = set()
                for path in touched:
                    if lanes.is_orchestrator_only(path) and not any(lanes._covers(e, path) for e in leased):
                        confined = False
                        break
                    if path in generated:
                        continue
                    if any(lanes._covers(e, path) for e in leased):
                        saw_leased = True
                        touched_nongen.add(path)
                        continue
                    confined = False
                    break
                if confined and saw_leased and touched_nongen and touched_nongen <= worker_paths_nongen:
                    if pid:
                        if pre_entries is None:
                            hist = [
                                c for c in _git_output(repo_root, "rev-list", "-n", "50", pre_sha, "--", *sorted(worker_paths_nongen)).splitlines() if c
                            ]
                            pre_entries = [
                                (c, _commit_patch_id(repo_root, c, reverse=False), _commit_patch_id(repo_root, c, reverse=True))
                                for c in hist
                            ]
                        hist_rev = False
                        hist_uncertain = False
                        for h_sha, h_fwd, h_rev in pre_entries:
                            if not (h_rev and pid == h_rev):
                                continue
                            try:
                                if _is_true_revert_commit(
                                    repo_root, h_sha, sha, orig_fwd=h_fwd, orig_rev=h_rev, cand_pid=pid, path_cache=path_cache,
                                ):
                                    hist_rev = True
                                    break
                            except AlignBudgetError:
                                if uncertain_out is None:
                                    raise
                                hist_uncertain = True
                        if hist_rev:
                            continue
                        if hist_uncertain:
                            _mark_uncertain(sha)
                            continue
                    try:
                        overlaps = _commit_overlaps_worker_delta(
                            repo_root, sha, touched_nongen, worker_profiles, worker_base, worker_head,
                        )
                    except AlignBudgetError:
                        if uncertain_out is None:
                            raise
                        _mark_uncertain(sha)
                        continue
                    if not overlaps:
                        continue
                    matches.append(sha)
                    prior_entries.append((sha, pid, rpid))
    return matches


def _batch_paths_changed_since(repo_root: Path, b: str, t: str, since: str, tip: str, generated: set[str],
                               picks: list[str] | tuple[str, ...] = ()) -> bool:
    """After a proven rollback `since`, whether the tip differs from it on any non-generated path the batch `b..t`
    changed (bytes or mode). Any such change may carry the batch back, whole or in part, so it reads as live and
    the claim stays with main: a false refusal costs one manual look, a false release hands live work back."""
    after = _changed_paths_in_range(repo_root, since, tip) - generated
    if not after:
        return False
    if after & _changed_paths_in_range(repo_root, b, t):
        return True
    if not picks:
        return False
    # A path a pick changed and a later batch commit changed back is not in the b..t diff, but the pick is:
    # every pick's paths in one diff-tree read.
    raw = _git_bytes(repo_root, "diff-tree", "--stdin", "--no-commit-id", "--root", "--no-renames", "-r",
                     "--name-only", "-z", *_generated_pathspec(repo_root), input=("\n".join(picks) + "\n").encode())
    touched = {x.decode("utf-8", errors="surrogateescape") for x in raw.split(b"\0") if x}
    return bool(after & touched)


def _unreverted_commits_on_tip(
    repo_root: Path,
    tracked_shas: list[str],
    main_tip: str,
    *,
    range_start: str | None = None,
    reverted_at: str | None = None,
    batch: tuple[str, str] | None = None,
    generated: set[str] | None = None,
    proven: set[str] | None = None,
    batch_live: bool | None = None,
) -> list[str]:
    """Return subset of tracked_shas that remain un-reverted on main_tip. With `reverted_at` (a proven
    rollback of the batch `b..t`), the tracked commits inside that batch start reverted there and only the
    commits after it can make one live again. `proven` are the picks the rollback proof already placed in the
    batch, under R on the tip: they are judged with the batch at once, with no check of their own. A caller
    that has already asked whether the batch is live on this tip passes the answer as `batch_live`."""
    if not tracked_shas:
        return []
    proven = proven if reverted_at and batch else set()
    # after a proven rollback: is any of the batch's change on the tip? (None until asked)

    def batch_is_live() -> bool:
        nonlocal batch_live
        if batch_live is None:
            batch_live = main_tip != reverted_at and _batch_paths_changed_since(
                repo_root, batch[0], batch[1], reverted_at, main_tip, generated or set(), sorted(proven))
        return batch_live

    live: list[str] = [sha for sha in tracked_shas if sha in proven and batch_is_live()]
    tracked_shas = [sha for sha in tracked_shas if sha not in proven]
    if not tracked_shas:
        return live
    start = range_start or tracked_shas[0]
    if _git_ok(repo_root, "merge-base", "--is-ancestor", start, main_tip):
        history = [
            c for c in _git_output(repo_root, "rev-list", "--reverse", f"{start}..{main_tip}").splitlines() if c
        ]
    else:
        history = []
    position = {c: i for i, c in enumerate(history)}
    path_cache: dict[str, set[str]] = {}
    for sha in tracked_shas:
        if not _git_ok(repo_root, "merge-base", "--is-ancestor", sha, main_tip):
            continue
        reverted = False
        walk_from = sha
        if reverted_at and batch and _is_ancestor(repo_root, sha, batch[1]) \
                and not _is_ancestor(repo_root, sha, batch[0]):
            reverted, walk_from = True, reverted_at
        if walk_from in position:           # a view into the one history list, never a kept copy
            after_sha = itertools.islice(history, position[walk_from] + 1, None)
        else:
            after_sha = iter([c for c in _git_output(
                repo_root, "rev-list", "--reverse", f"{walk_from}..{main_tip}").splitlines() if c])
        if reverted_at and walk_from == reverted_at:
            if batch_is_live():             # a commit inside the batch shares the batch's judgement
                live.append(sha)
            continue
        fwd = _commit_patch_id(repo_root, sha, reverse=False)
        rev = _commit_patch_id(repo_root, sha, reverse=True)
        if not fwd or not rev:
            live.append(sha)
            continue
        for m in after_sha:
            mpid = _commit_patch_id(repo_root, m, reverse=False)
            if mpid == rev and _is_true_revert_commit(
                repo_root, sha, m, orig_fwd=fwd, orig_rev=rev, cand_pid=mpid, path_cache=path_cache,
            ):
                reverted = True
            elif _is_true_forward_commit(
                repo_root, sha, m, orig_fwd=fwd, orig_rev=rev, cand_pid=mpid, path_cache=path_cache,
            ):
                reverted = False
        if not reverted:
            live.append(sha)
    return live


def cmd_integrate_record(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    raw_shas = [s.strip() for s in (args.shas or "").split(",") if s.strip()]
    if not raw_shas:
        raise BusError("--shas must list at least one commit SHA")
    main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
    main_ref = f"refs/heads/{main_branch}"
    adapted = bool(getattr(args, "adapted", False))
    attempt = getattr(args, "attempt", None)
    tree = getattr(args, "tree", None)
    wt: Path | None = None
    if tree:
        if not attempt:
            raise BusError("integrate-record --tree needs --attempt")
        wt = _candidate_tree(repo_root, tree)
    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_pending_requeue(handoff, args.handoff_id)
        _refuse_archived(handoff, args.handoff_id, attempt)
        if handoff.get("state") != "integrating":
            raise BusError(f"handoff {args.handoff_id} is {handoff.get('state')!r}, not 'integrating'")
        _bind_attempt(handoff, args.handoff_id, attempt, wt)
        handoff_snapshot = dict(handoff)

    pre_sha = str(handoff_snapshot.get("pre_integration_main_sha") or "")
    leased = list(handoff_snapshot.get("leased_paths") or [])
    generated = set(lane_map["generated"])
    if wt is not None:                         # the integrator's candidate: its own detached HEAD, not main's
        target_binding = _bind_checkout(wt)
        scanned_tip, hold_ref = _resolve_direct_ref(target_binding, lane_map, head_only=True)
        has_main_ref, main_ref = True, f"{wt}'s HEAD"
    else:
        target_binding = _bind_checkout(repo_root)
        scanned_tip, hold_ref = _resolve_direct_ref(target_binding, lane_map)
        has_main_ref = True
        main_ref = hold_ref

    worker_base = str(handoff_snapshot.get("base_sha") or "")
    worker_head = str(handoff_snapshot.get("head_sha") or "")
    worker_commits = (
        [c for c in _git_output(repo_root, "rev-list", "--reverse", f"{worker_base}..{worker_head}").splitlines() if c]
        if worker_base and worker_head else []
    ) or [str(c) for c in (handoff_snapshot.get("commits") or []) if c]
    worker_commit_set = set(worker_commits)
    worker_entries: list[tuple[str, str, str]] | None = None
    worker_pids: set[str] | None = None
    path_cache: dict[str, set[str]] = {}
    validated_shas: list[str] = []

    for raw in raw_shas:
        sha = _git_output(repo_root, "rev-parse", "--verify", f"{raw}^{{commit}}")
        if has_main_ref and not _git_ok(repo_root, "merge-base", "--is-ancestor", sha, scanned_tip):
            raise BusError(f"integrated commit {sha[:12]} is not on {main_ref}")
        if pre_sha and _git_ok(repo_root, "merge-base", "--is-ancestor", sha, pre_sha):
            raise BusError(f"commit {sha[:12]} is an ancestor of pre-integration main {pre_sha[:12]}")
        if sha in worker_commit_set:
            matches_worker = True
        else:
            if worker_entries is None:
                worker_entries = [
                    (c, _commit_patch_id(repo_root, c, reverse=False), _commit_patch_id(repo_root, c, reverse=True))
                    for c in worker_commits
                ]
                worker_pids = {fwd for _c, fwd, _rev in worker_entries if fwd}
            pid = _commit_patch_id(repo_root, sha, reverse=False)
            matches_worker = _commit_matches_worker_hunk(
                repo_root, handoff_snapshot, lane_map, sha,
                worker_entries=worker_entries, worker_commits=worker_commits,
                worker_pids=worker_pids or set(), pid=pid, path_cache=path_cache,
            )
        if not matches_worker:
            if not adapted:
                raise BusError(
                    f"commit {sha[:12]} does not match handoff {args.handoff_id} worker commits or patches "
                    "(pass --adapted only for conflict-resolved commits confined to the handoff's lease)"
                )
            ct_raw = _git_bytes(repo_root, "diff-tree", "--no-commit-id", "--root", "--no-renames", "-r", "--name-only", "-z", sha)
            touched = [p.decode("utf-8", errors="surrogateescape") for p in ct_raw.split(b"\0") if p]
            if not touched:
                raise BusError(f"--adapted refused: commit {sha[:12]} changes no files")
            saw_leased = False
            allowed_protected = {p for p in (handoff_snapshot.get("protected_paths") or [])
                                 if lanes.is_handoff_protected(p)}
            for path in touched:
                if lanes.is_orchestrator_only(path):
                    if path in allowed_protected or any(lanes._covers(e, path) for e in leased):
                        saw_leased = True
                        continue
                    raise BusError(f"--adapted refused: commit {sha[:12]} touches orchestrator-only path {path!r}")
                if path in generated:
                    continue
                if any(lanes._covers(e, path) for e in leased):
                    saw_leased = True
                    continue
                raise BusError(f"--adapted refused: commit {sha[:12]} touches {path!r} outside handoff leased_paths {leased}")
            if not saw_leased:
                raise BusError(
                    f"--adapted refused: commit {sha[:12]} touches only generated paths {touched}, "
                    f"outside handoff leased_paths {leased}"
                )
        if sha not in validated_shas:
            validated_shas.append(sha)

    with lanes.bus_lock(), contextlib.ExitStack() as held:
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_pending_requeue(handoff, args.handoff_id)
        _same_attempt(handoff, handoff_snapshot, args.handoff_id)
        if handoff.get("state") != "integrating":
            raise BusError(f"handoff {args.handoff_id} changed state during integrate-record")
        if handoff.get("head_sha") != handoff_snapshot.get("head_sha"):
            raise BusError(f"handoff {args.handoff_id} head_sha changed during integrate-record")
        if (handoff.get("attempt"), handoff.get("attempt_tree"), handoff.get("pre_integration_main_sha")) != (
                handoff_snapshot.get("attempt"), handoff_snapshot.get("attempt_tree"),
                handoff_snapshot.get("pre_integration_main_sha")):
            raise BusStaleAttempt(f"handoff {args.handoff_id} began another attempt during integrate-record; "
                                  "its picks were not recorded")
        if has_main_ref:
            tip_now, locked_ref = _tip_under_lock(
                target_binding,
                lane_map,
                hold_ref if wt is None else None,
                head_only=(wt is not None),
            )
            if tip_now != scanned_tip:
                raise BusError(f"{main_ref} moved during integrate-record ({scanned_tip[:12]} -> {tip_now[:12]})")
            held.enter_context(_hold_tip(target_binding, locked_ref, scanned_tip))
        recorded = list(handoff.get("integrated_shas") or [])
        for sha in validated_shas:
            if sha not in recorded:
                recorded.append(sha)
        handoff["integrated_shas"] = recorded
        handoff["updated_at"] = _now()
        _atomic_write_json(_handoffs_path(), handoffs_data)
    print(json.dumps({"status": "recorded", "handoff": handoff, "integrated_shas": recorded}))
    return 0


def _section_jobs(manifest: Path, todo: str, section: str, review_pin) -> tuple[list[str], int]:
    """(every job id of a published review of one section in `manifest`: a receipt the dispatcher wrote after
    its pass, less the attempts it refused before their review read anything; the count of unreadable lines
    that may be such a pass). A broker's registration is not a result: its dispatcher has yet to take the
    section lock, and once a handoff is made the dispatcher refuses a worker's pass there (review-admit)."""
    fh = _open_regular_read(manifest, "review manifest", binary=True, buffering=0)
    if fh is None:
        return [], 0
    with fh:
        lines = (
            raw_b.decode("utf-8", errors="replace")
            for raw_b in _iter_bounded_manifest_lines(fh, manifest, oversized_cls=BusError)
        )
        return _section_jobs_in(lines, todo, section, review_pin)


def _section_jobs_in(lines, todo: str, section: str, review_pin) -> tuple[list[str], int]:
    """_section_jobs over manifest lines already read (or a file being streamed)."""
    acc = _SectionJobs(todo, section, review_pin)
    for raw in lines:
        try:
            obj = json.loads(raw)
        except ValueError:
            acc.torn_line(raw)
            continue
        acc.row(obj)
    return acc.result()


class _SectionJobs:
    """The accumulator behind _section_jobs, fed one decoded row (or one unreadable line) at a time, so a
    reader that already decodes the manifest for itself (the handoff) collects them in the same pass."""

    def __init__(self, todo: str, section: str, review_pin):
        self.todo, self.pin = todo, review_pin
        self.key = review_pin.section_key(section)
        self.jobs: dict[str, None] = {}            # insertion-ordered, a set's lookups
        self.refused: set[str] = set()
        self.torn = 0

    def torn_line(self, raw: str) -> None:
        if raw.strip() and self.pin.unreadable_line_may_be(raw, self.todo):
            self.torn += 1

    def ours(self, obj) -> bool:
        return isinstance(obj, dict) and str(obj.get("todo") or "") == self.todo \
            and self.pin.section_key(obj.get("section", "")) == self.key

    def row(self, obj) -> None:
        if not self.ours(obj) or obj.get("kind") not in PASS_KINDS_ALL:
            return
        jid = str(obj.get("jobId") or "")
        if obj.get("refused") is True:
            self.refused.add(jid)
        elif jid and obj.get("route") == "codex-dispatch.sh":
            self.jobs[jid] = None

    def result(self) -> tuple[list[str], int]:
        return [j for j in self.jobs if j not in self.refused], self.torn


class _HeldLocks:
    """The `.hold` twin and the section lock, released together, in the reverse of their order."""

    def __init__(self, *files):
        self._files = files

    def close(self) -> None:
        for fh in reversed(self._files):
            fh.close()


def _section_review_lock(repo_root: Path, todo: str, section: str):
    """The locks a handoff or an import holds over one section, shared with codex-dispatch.sh: under
    git-common-dir/review-locks, named by sha256("<todo>#<section key>")[:24]. First the `.hold` twin,
    EXCLUSIVE, which every pass holds SHARED for its whole life, so no pass is running and none can start;
    then the section lock itself, which a pass holds while it runs. Returns them held, or raises BusError."""
    common = _git_output(repo_root, "rev-parse", "--path-format=absolute", "--git-common-dir")
    lock_dir = Path(common) / "review-locks"
    lock_dir.mkdir(parents=True, exist_ok=True)
    key = re.sub(r"^0+([0-9])", r"\1", section)
    name = hashlib.sha256(f"{todo}#{key}".encode()).hexdigest()[:24] + ".lock"
    hold = open(lock_dir / (name + ".hold"), "a")
    try:
        fcntl.flock(hold.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        hold.close()
        raise BusError(f"a review pass, handoff or import of {todo} section {section} is running; try again "
                       "after it ends") from None
    fh = open(lock_dir / name, "a")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        fh.close()
        hold.close()
        raise BusError(f"a review pass of {todo} section {section} is running; try again after it ends") from None
    return _HeldLocks(hold, fh)


def cmd_integrate_import(args: argparse.Namespace, repo_root: Path) -> int:
    """`_integrate_import`, with bus contention anywhere in it (the orchestrator check takes the bus lock too)
    reported as the retry class."""
    try:
        return _integrate_import(args, repo_root)
    except lanes.BusContention as exc:
        raise BusRetry(str(exc)) from None


def _integrate_import(args: argparse.Namespace, repo_root: Path) -> int:
    """Import a handoff's review chain into main's manifest, so the stamp gate credits it on the candidate.

    Run after every `integrate-record` call for the handoff and before its stamp. The recorded commits still
    on main must be one contiguous first-parent run (an abandoned pick from a rebuilt candidate is ignored)
    that makes exactly the change the handoff made (review_pin.same_transition); otherwise the diff moved (a
    conflict resolution) and the chain runs on main. The chain's rows are copied, with their transcripts and
    published statuses, into a fresh directory under `.claude/overnight/reviews/imported/<handoff>/`, and every
    pass after the plan gains `moved_from`, `moved_to` and `moved_src_base`, which
    section_commit_gate._candidate_head checks again itself.

    It holds the bus lock and the section's review lock (the one codex-dispatch.sh holds for a pass's life),
    so no pass on main publishes between its check and its write. It refuses a handoff whose chain does not
    carry (a section past its pass cap), a plan whose commit is not on main's history, and a section main has
    already reviewed on the integrated code (a pass the dispatcher refused before its review is not one). A
    retry whose every row's newest record already sits at this placement, complete, does nothing; otherwise
    the rows are published again, and review_pin counts each job once, so the newest placement wins.
    """
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    review_pin = _load_review_pin()
    if review_pin is None:
        raise BusError(f"missing {HERE / 'review_pin.py'}; cannot compare the integrated change")
    # The bus lock is held only to read the handoff and, at the end, to publish: the checks and the copies run
    # under the section's review lock alone, so a slow import never keeps another lane off the bus (performance
    # pass of section 91). The publication reads the handoff again and publishes only if it is unchanged.
    attempt = getattr(args, "attempt", None)
    tree = getattr(args, "tree", None)
    wt: Path | None = None
    if tree:
        if not attempt:
            raise BusError("integrate-import --tree needs --attempt")
        wt = _candidate_tree(repo_root, tree)
    try:
        with lanes.bus_lock():
            handoff = _importable(args.handoff_id, attempt, wt, defer_chain_check=True)
    except lanes.BusContention as exc:
        raise BusRetry(str(exc)) from None
    # Off the bus: finding the lock reads git, which must never hold another lane's bus deadline.
    try:
        lock = _section_review_lock(repo_root, str(handoff.get("todo_file") or ""), str(handoff.get("section") or ""))
    except BusError as exc:
        raise BusRetry(str(exc)) from None
    try:
        try:
            chain_refusal = _chain_refusal(handoff, args.handoff_id)
            if chain_refusal:
                raise BusChainRefused(chain_refusal)
            return _import_locked(args.handoff_id, handoff, lane_map, repo_root, review_pin, tree=wt)
        except BusChainRefused:
            # Main finishes the chain, whatever refused it, and a stop is never dropped: without it main runs
            # the rounds the worker's chain had ended, and never asks for the findings the stop left open. Its
            # spend counts too: without it the section starts a second full allowance of passes on main.
            main_manifest = repo_root / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
            main_manifest.parent.mkdir(parents=True, exist_ok=True)
            if handoff.get("stop_lines"):
                _import_stops(review_pin, main_manifest, handoff.get("stop_lines"))
            _carry_spend(review_pin, main_manifest, args.handoff_id, handoff, lane_map, repo_root)
            raise
    except lanes.BusContention as exc:
        raise BusRetry(str(exc)) from None
    finally:
        lock.close()


def _carry_spend(review_pin, manifest: Path, hid: str, handoff: dict, lane_map: dict, repo_root: Path) -> None:
    """Record on main which complete passes the worker spent on this section, once: a count, never evidence.
    Called under the section's review lock. A worker manifest that cannot be read carries nothing, so main then
    allows more passes, never fewer."""
    lane = str(handoff.get("lane") or "")
    todo, section = str(handoff.get("todo_file") or ""), str(handoff.get("section") or "")
    if lane not in lane_map.get("lanes", {}):
        return
    theirs = _worktree_path(repo_root, lane_map, lane) / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    jobs: list[str] = []
    try:
        review_pin.spent_passes(theirs, todo, section, jobs=jobs)
        known: list[str] = []
        review_pin.spent_passes(manifest, todo, section, jobs=known)
    except (review_pin.Refused, OSError):
        return                       # fail-direction: no carried spend asks for more review, not less
    jobs = [j for j in jobs if j in set(handoff.get("worker_jobs") or ()) and j not in set(known)]
    if not jobs:
        return
    row = {"kind": review_pin.CARRIED_SPEND, "todo": todo, "section": section, "jobs": jobs, "imported_from": hid}
    with open(manifest, "a+b") as fh:
        fh.seek(0, os.SEEK_END)
        torn = False
        if fh.tell():
            fh.seek(-1, os.SEEK_END)
            torn = fh.read(1) != b"\n"
        fh.write((b"\n" if torn else b"") + json.dumps(row).encode("utf-8") + b"\n")


def _chain_refusal(handoff: dict, hid: str) -> str:
    if handoff.get("review_carry") is not True:
        return (f"handoff {hid} carries no review chain (handed off past its pass cap, or "
                "recorded before chains carried); review the section on main")
    if handoff.get("protected_edits"):
        return (
            f"handoff {hid} carries protected_edits absent from the worker's reviewed Git range; "
            "run the review chain on main after integrate-apply-protected"
        )
    return ""


def _importable(hid: str, attempt: str | None = None, tree: Path | None = None, data: dict | None = None,
                *, defer_chain_check: bool = False) -> dict:
    """The handoff as integrate-import reads it, under the bus lock, or BusError when it cannot be imported.
    The caller is bound to the handoff's attempt before the chain is classified, so a stale caller is told it
    is stale (67), never that the chain needs a review on main (66)."""
    handoff = dict(((data or _load_handoffs())["handoffs"].get(hid) or {}))
    if not handoff:
        raise BusError(f"unknown handoff {hid!r}")
    _refuse_archived(handoff, hid, attempt)      # who is asking first: a call of an ended attempt is stale (67)
    _bind_attempt(handoff, hid, attempt, tree)
    _refuse_pending_requeue(handoff, hid)
    if handoff.get("state") != "integrating":
        raise BusError(f"handoff {hid} is {handoff.get('state')!r}, not 'integrating'")
    if not defer_chain_check:
        refusal = _chain_refusal(handoff, hid)
        if refusal:
            raise BusChainRefused(refusal)
    return handoff


def _import_locked(hid: str, handoff: dict, lane_map: dict, repo_root: Path, review_pin,
                   tree: Path | None = None) -> int:
    known = handoff.get("worker_jobs")
    if not isinstance(known, list):
        raise BusChainRefused(f"handoff {hid} does not record the worker's passes (recorded before imports checked "
                       "them); review the section on main")
    lane = str(handoff.get("lane") or "")
    wt = _worktree_path(repo_root, lane_map, lane) if lane in lane_map.get("lanes", {}) else repo_root
    w_manifest = (wt if wt.is_dir() else repo_root) / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    now, torn = _section_jobs(w_manifest, str(handoff.get("todo_file") or ""),
                              str(handoff.get("section") or ""), review_pin)
    known_set = set(known)
    since = [j for j in now if j not in known_set]
    if torn > int(handoff.get("worker_torn") or 0):
        since.append("an unreadable line")
    if since:
        raise BusChainRefused(f"handoff {hid}: the worker reviewed the section again after handing off ({since}), so "
                       "its frozen chain may be stale; keep the picks and review the section on main")
    lines = [ln for ln in (handoff.get("receipt_lines") or []) if isinstance(ln, dict)]
    if not lines:
        raise BusChainRefused(f"handoff {hid} carries no receipt lines (it predates them); run the review "
                       "chain on main for its section")
    shas = [str(x) for x in (handoff.get("integrated_shas") or []) if x]
    if not shas:
        raise BusError(f"handoff {hid} has no integrated commits; run integrate-record first")
    main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
    if tree is not None:                       # the integrator's candidate carries the picks, not main yet
        tip = _git_output(tree, "rev-parse", "--verify", "HEAD^{commit}")
        main_branch = f"{tree}'s HEAD"
    else:
        tip = _git_output(repo_root, "rev-parse", "--verify", f"refs/heads/{main_branch}^{{commit}}")
    pre = str(handoff.get("pre_integration_main_sha") or "").strip()
    span = f"{pre}..{tip}" if pre else tip
    order = [c for c in _git_output(repo_root, "rev-list", "--first-parent", "--reverse", span).splitlines() if c]
    # A recorded commit no longer on main is an abandoned attempt (the candidate was rebuilt on a newer base);
    # the commits that are on it must be one run, and that run must make the whole change (below).
    recorded = set(shas)
    where = [i for i, c in enumerate(order) if c in recorded]       # one walk, already in order
    if not where or where != list(range(where[0], where[0] + len(where))):
        raise BusChainRefused(f"handoff {hid}: its integrated commits are not one contiguous run on "
                       f"{main_branch}'s first-parent history, so no single range stands for its change")
    first, moved_to = order[where[0]], order[where[-1]]
    moved_from = _git_output(repo_root, "rev-parse", "--verify", f"{first}^")
    base, head = str(handoff.get("base_sha") or ""), str(handoff.get("head_sha") or "")

    same_memo: dict[tuple[str, str], bool] = {}

    def _same(a: str, b: str) -> bool:
        """review_pin.same_transition against the integrated range, once per (base, head) in this import."""
        if (a, b) not in same_memo:
            try:
                same_memo[(a, b)] = bool(review_pin.same_transition(repo_root, a, b, moved_from, moved_to))
            except Exception as exc:  # fail-direction: an unanswered comparison imports nothing
                raise BusChainRefused(f"handoff {hid}: the integrated change could not be compared ({exc})") from exc
        return same_memo[(a, b)]

    if not _same(base, head):
        raise BusChainRefused(f"handoff {hid}: {moved_from[:12]}..{moved_to[:12]} does not make the change "
                       f"{base[:12]}..{head[:12]} made (a conflict resolution or an intervening edit to a touched "
                       "file): run the review chain on main for its section")
    rows: list[dict] = []
    for line in lines:
        rec = {k: v for k, v in line.items() if k != "carry_base"}
        rh, src_base = str(line.get("head") or ""), str(line.get("carry_base") or "")
        if line.get("kind") == "plan":
            # The gate reads the plan on the candidate's history: the commit it ran on, not a base it inherited.
            if not (rh and _git_ok(repo_root, "merge-base", "--is-ancestor", rh, moved_to)):
                raise BusChainRefused(f"handoff {hid}: its plan ran on {rh[:12]}, which is not on {main_branch}'s history; "
                               "run a plan on main for its section")
        elif src_base:
            if not _same(src_base, rh):
                raise BusChainRefused(f"handoff {hid}: {line.get('kind')} {line.get('jobId')!r} reviewed another change "
                               "than the integrated one; run the review chain on main for its section")
            rec.update(moved_from=moved_from, moved_to=moved_to, moved_src_base=src_base)
        rec["imported_from"] = hid
        rows.append(rec)

    reviews = repo_root / ".claude" / "overnight" / "reviews"
    manifest = reviews / "manifest.jsonl"
    todo, section = str(handoff.get("todo_file") or ""), str(handoff.get("section") or "")
    newest: dict[str, dict] = {}                    # only the carried jobs' and this section's
    carried = {str(r.get("jobId") or "") for r in rows}
    native: list[dict] = []
    queued: list[dict] = []
    refused: set[str] = set()
    key = review_pin.section_key(section)
    with contextlib.ExitStack() as stack:
        fh = _open_regular_read(manifest, f"handoff {hid}:", binary=True, buffering=0)
        stream = (
            (
                raw_b.decode("utf-8", errors="replace")
                for raw_b in _iter_bounded_manifest_lines(
                    stack.enter_context(fh), manifest, oversized_cls=BusManifestDamage,
                )
            )
            if fh is not None
            else ()
        )
        for lineno, raw in enumerate(stream, 1):
            try:
                obj = json.loads(raw)
            except ValueError:
                if raw.strip() and review_pin.unreadable_line_may_be(raw, todo):
                    raise BusManifestDamage(f"handoff {hid}: {manifest} line {lineno} has an unreadable line that may be a pass of this "
                                   "section on main; repair that line in main's manifest before importing "
                                   "(a new pass appends after it and does not clear it)"
                                   ) from None
                continue
            if not isinstance(obj, dict):
                continue
            jid = str(obj.get("jobId") or "")
            ours = str(obj.get("todo") or "") == todo and review_pin.section_key(obj.get("section", "")) == key
            if ours and obj.get("refused") is True:
                refused.add(jid)                       # only this section's rows consult it
            if jid and (ours or jid in carried):
                newest[jid] = obj
            # A review main ran is a receipt its dispatcher wrote; a broker's registration (no route) has read
            # nothing yet, but until its broker publishes a status it is a pass of main queued or running.
            if ours and obj.get("kind") in PASS_KINDS_ALL and not obj.get("imported_from"):
                if obj.get("route") == "codex-dispatch.sh":
                    native.append(obj)          # a plan too: the stamp gate reads main's newest plan
                elif not obj.get("route"):
                    queued.append(obj)
    main_root = review_pin._checkout_of(manifest)
    for obj in queued:
        jid = str(obj.get("jobId") or "")
        # Its dispatcher's own receipt (counted above) or refusal (a pass that never ran) answers for it.
        if jid in refused or (newest.get(jid) or {}).get("route") == "codex-dispatch.sh":
            continue
        log = review_pin.resolve_log(obj.get("logFile"), main_root, prefer=True)
        try:
            status = review_pin.published_status(log + ".done") if log else None
        except review_pin.Refused as exc:
            raise BusError(f"handoff {hid}: {exc}") from None
        if status is None:
            raise BusRetry(f"handoff {hid}: main has a {obj.get('kind')} pass of this section queued or running "
                           f"({jid!r}, no status published yet); import after it ends")
        # Settled with no receipt of its own (a deadline, a crash): the registration is the row the stamp gate
        # reads for that pass, so it counts as main's pass of the code it names.
        native.append(obj)
    reviewed: dict[str, bool] = {}                  # one ancestry read per head
    for obj in native:
        rh = str(obj.get("head") or "")
        if str(obj.get("jobId") or "") in refused or not rh:
            continue
        if rh not in reviewed:
            reviewed[rh] = _is_ancestor(repo_root, first, rh)
        if reviewed[rh]:
            raise BusChainRefused(f"handoff {hid}: main already reviewed the integrated code ({obj.get('kind')} "
                           f"{obj.get('jobId')!r} at {rh[:12]}); finish the section on main's own chain")

    def _in_place(rec: dict) -> bool:
        cur = newest.get(str(rec.get("jobId") or ""))
        if not cur or cur.get("moved_to") != rec.get("moved_to"):
            return False
        located = review_pin._located(dict(cur), main_root)
        log = str(located.get("logFile") or "")
        return bool(log) and Path(log).is_file() and review_pin.receipt_complete(located)

    def _publish(payload: str) -> None:
        """Under the bus lock: publish only for the handoff as it was read (a rollback, a new record or a new
        attempt since stops it), append `payload` when there is one, and clear a deferral's damage note, since
        the chain is now in place."""
        with lanes.bus_lock():
            hdata = _load_handoffs()
            now_handoff = _importable(hid, handoff.get("attempt"),
                                      Path(handoff["attempt_tree"]) if handoff.get("attempt_tree") else None, hdata)
            _same_attempt(now_handoff, handoff, hid)
            if any(now_handoff.get(f) != handoff.get(f) for f in ("integrated_shas", "pre_integration_main_sha")):
                raise BusRetry(f"handoff {hid} changed while it was imported (a new record or a rollback); "
                               "import it again")
            if payload:
                manifest.parent.mkdir(parents=True, exist_ok=True)
                try:
                    afd = os.open(
                        str(manifest),
                        os.O_RDWR | os.O_CREAT | os.O_APPEND | os.O_NOFOLLOW | os.O_NONBLOCK,
                        0o644,
                    )
                except OSError as exc:
                    raise BusError(f"handoff {hid}: {manifest} cannot be opened for append ({exc})") from None
                try:
                    ast = os.fstat(afd)
                    if not stat.S_ISREG(ast.st_mode):
                        raise BusError(f"handoff {hid}: {manifest} is not a regular file")
                    prefix = ""
                    if ast.st_size > 0 and os.pread(afd, 1, ast.st_size - 1) != b"\n":
                        prefix = "\n"                  # a torn last line stays alone; ours start on their own
                    nonlocal appending
                    appending = True                   # from the first write on, a row may name the copies
                    data = (prefix + payload).encode("utf-8")
                    view = memoryview(data)
                    written = 0
                    while written < len(view):
                        n = os.write(afd, view[written:])
                        if n <= 0:
                            raise OSError("short write appending manifest")
                        written += n
                finally:
                    os.close(afd)
            _import_stops(review_pin, manifest, handoff.get("stop_lines"), timeout=0.0)
            live = hdata["handoffs"].get(hid) or {}
            if live.get("defer_reason") or live.get("defer_detail"):
                live.pop("defer_reason", None)
                live.pop("defer_detail", None)
                _atomic_write_json(_handoffs_path(), hdata)

    appending = False
    if all(_in_place(r) for r in rows):
        _publish("")
        placed = [newest[str(r.get("jobId") or "")] for r in rows]
        print(json.dumps({"status": "unchanged", "handoff": hid, "imported": [r.get("jobId") for r in rows],
                          "moved_from": moved_from, "moved_to": moved_to, "rows": placed}))
        return 0
    # A fresh directory per publication: a path a published row names is never written again.
    dest = reviews / "imported" / hid / f"{moved_to[:12]}-{time.time_ns()}"
    dest.mkdir(parents=True, exist_ok=False)

    def _copy(src: str) -> str:
        """Copy a transcript and its published status; return the copy's path ("" when there is no source)."""
        if not src:
            return ""
        source = Path(src)
        if not source.is_file():
            raise BusChainRefused(f"handoff {hid}: transcript {source} is missing; it cannot be imported")
        target = dest / source.name
        shutil.copyfile(source, target)
        done = Path(str(source) + ".done")
        if done.is_file():
            shutil.copyfile(done, Path(str(target) + ".done"))
        return str(target)

    try:
        for line, rec in zip(lines, rows):
            rec.pop("_manifest_root", None)
            # The worker's own checkout, wherever it is now: a recorded path from before it moved resolves there,
            # and its own copy wins over one an old location still holds.
            broker = review_pin.broker_log(line, wt, prefer=True) if line.get("parent") else None
            raw_log = str(line.get("logFile") or "")
            rec["logFile"] = _copy(_worker_path(raw_log, wt, review_pin) if raw_log else "")
            if broker:
                rec["parent_log"] = _copy(broker)
            if not review_pin.receipt_complete(rec):
                raise BusChainRefused(f"handoff {hid}: the copy of {rec.get('jobId')!r} is not a complete receipt (its "
                               "published status or its broker's is not 0); it was not imported")
        _publish("".join(json.dumps(r) + "\n" for r in rows))
    except BaseException:
        # Before the append nothing of this attempt was published: its copies go, so a retried failure does
        # not leave another directory each time. A failed append may have published a row naming them: kept.
        if not appending:
            shutil.rmtree(dest, ignore_errors=True)
        raise
    print(json.dumps({"status": "imported", "handoff": hid, "imported": [r.get("jobId") for r in rows],
                      "moved_from": moved_from, "moved_to": moved_to, "rows": rows}))
    return 0


def _import_stops(review_pin, manifest: Path, stop_lines, *, timeout: float = 1.0) -> None:
    """Append the spiral stops a handoff carried to main's stop ledger, each once: main's stamp gate reads its
    own ledger, so without them it would ask a stopped chain for the round the worker could no longer run, and
    would not ask for the findings the stop left open to be filed. A record already there (a retried import, or
    the same stop carried twice) is not written again."""
    records = [r for r in (stop_lines or []) if isinstance(r, dict)]
    if not records:
        return
    have: set[str] = set()
    stops_file = review_pin.stops_path(manifest)
    text = ""
    if os.path.lexists(stops_file):
        try:
            sfd = os.open(str(stops_file), os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        except OSError as exc:
            raise BusError(f"stop ledger {stops_file} cannot be opened as a regular file ({exc})") from None
        try:
            if not stat.S_ISREG(os.fstat(sfd).st_mode):
                raise BusError(f"stop ledger {stops_file} is not a regular file")
            with os.fdopen(sfd, "r", encoding="utf-8", errors="replace") as sf:
                sfd = -1
                text = sf.read()
        finally:
            if sfd >= 0:
                os.close(sfd)
    for ln in text.splitlines():
        try:
            have.add(json.dumps(json.loads(ln), sort_keys=True))
        except ValueError:
            continue
    for rec in records:
        if json.dumps(rec, sort_keys=True) not in have:
            try:
                review_pin.append_stop_record(manifest, rec, timeout=timeout)
            except BlockingIOError as exc:
                raise BusRetry(f"stop ledger {stops_file} is locked ({exc}); retry import") from None
            except (review_pin.Refused, OSError) as exc:
                raise BusError(f"stop ledger {stops_file} could not be updated ({exc})") from None
            have.add(json.dumps(rec, sort_keys=True))


DEFER_REASONS = ("manifest-damage", "chain")


def _requeue_claim(handoff: dict, claims: dict, hid: str, *, now: float | None = None) -> tuple[str, dict]:
    key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
    claim = claims.get(key)
    if claim is None:
        claim = {
            "claim_id": uuid.uuid4().hex[:10],
            "todo_file": handoff["todo_file"],
            "section": handoff["section"],
            "title": key,
            "branch": handoff.get("branch"),
            "base_sha": handoff.get("base_sha"),
            "claimed_at": _now() if now is None else now,
            "notes": "",
        }
        claims[key] = claim
    return key, claim


def _requeue_archive_reason(intent: dict) -> str:
    return "requeued" if not intent.get("route") else f"deferred: {intent.get('defer_reason')}"


def _requeue_steps(lane_map: dict, hid: str, handoff: dict, claims: dict, write=None) -> None:
    """Finish a requeue whose intent is on the handoff, step by step, each idempotent: archive the attempt,
    give the claim back to the worker as ready, restore the worker's lease, then mark the handoff ready and
    clear the intent. `write(which)` persists "handoffs" or "claims" after each step (the reaper passes none
    and writes once)."""
    intent = handoff["requeue_intent"]
    worker = handoff["lane"]
    req_ts = float(intent["at"]) if isinstance(intent.get("at"), (int, float)) and not isinstance(intent.get("at"), bool) else _now()
    if _archive_attempt(handoff, _requeue_archive_reason(intent)) and write:
        write("handoffs")
    key, claim = _requeue_claim(handoff, claims, hid, now=req_ts)
    intent_lease = intent.get("lease")
    if isinstance(intent_lease, list) and lanes._strings(intent_lease) and intent_lease:
        lease = list(intent_lease)
    else:
        leased_ho, leased_ok = _resolve_handoff_lease(handoff, claim)
        if leased_ok and leased_ho is not None:
            lease = list(leased_ho)
        else:
            rec_lease = _effective_claim_lease(lane_map, worker, claim)
            if rec_lease:
                lease = rec_lease
            elif isinstance(intent_lease, list) and lanes._strings(intent_lease):
                lease = list(intent_lease)
            else:
                lease = []
    if "leased_paths" not in handoff:
        handoff["leased_paths"] = list(lease)
    claim.pop("attempt_tree", None)
    claim.update(owner=worker, state="ready", head_sha=handoff.get("head_sha"), handoff_id=hid,
                 leased_paths=lease, updated_at=req_ts)
    if write:
        write("claims")
    if worker in lane_map.get("lanes", {}) and worker != lanes.MAIN:
        st, _ = lanes.read_lane_record(lane_map, worker)
        if st != lanes.OFF:
            _sync_worker_record(lane_map, worker, leased_paths=lease, section=key,
                                todo_file=handoff["todo_file"], status="waiting-integration")
    handoff["state"] = "ready"
    handoff["solo"] = bool(intent.get("solo"))
    if intent.get("route"):
        handoff["route"] = intent["route"]
        handoff["defer_reason"] = intent.get("defer_reason")
        handoff["defer_detail"] = intent.get("detail") or ""
    handoff["requeue_reason"] = intent.get("reason") or ""
    handoff.pop("requeue_intent", None)
    handoff["updated_at"] = _now()
    if write:
        write("handoffs")


def _requeue(args: argparse.Namespace, repo_root: Path, *, route: str | None) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    defer_reason = getattr(args, "kind", None) if route else None
    expect = getattr(args, "expect_tip", None)
    binding = _bind_checkout(repo_root) if expect else None
    with lanes.bus_lock(), contextlib.ExitStack() as held:
        if expect:
            # The caller classed the member on this tip: main must still be there while the requeue (its intent
            # included) is written, or the caller classes it again (a runner may have revived the change since).
            assert binding is not None
            tip_now, ref = _tip_under_lock(binding, lane_map, getattr(args, "main_ref", None))
            if tip_now != expect:
                raise BusError(f"{ref} moved from the classified tip {expect[:12]} to {tip_now[:12]}: class the "
                               "member again")
            held.enter_context(_hold_tip(binding, ref, expect))
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        claims_data = _load_claims()
        claims = claims_data["claims"]
        key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
        claim = claims.get(key)
        if claim is not None and claim.get("handoff_id") not in (None, args.handoff_id):
            raise BusError(f"handoff {args.handoff_id} is superseded by {claim.get('handoff_id')!r}")
        intent = handoff.get("requeue_intent")
        if (intent.get("attempt") if intent else handoff.get("attempt")) != args.attempt:
            raise BusStaleAttempt(f"handoff {args.handoff_id} is on attempt "
                                  f"{(intent or handoff).get('attempt')!r}, not {args.attempt!r}")
        wanted = {"route": route, "defer_reason": defer_reason, "solo": bool(getattr(args, "solo", False)),
                  "detail": getattr(args, "detail", "") or ""}
        rollback = getattr(args, "rollback", None) or None
        if intent and (intent.get("rollback") or None) != rollback:
            # Compared whatever the call carries: a replay without --rollback must never finish a post-rollback
            # intent the integrator has not rechecked on a fresh tip, nor a rollback call a plain one.
            raise BusError(f"handoff {args.handoff_id} has a requeue pending after rollback "
                           f"{str(intent.get('rollback'))[:12]!r}, not {str(rollback)[:12]!r}")
        if intent and any(intent.get(k) != v for k, v in wanted.items()):
            raise BusError(f"handoff {args.handoff_id} has another requeue pending ({intent.get('route') or 'worker'}, "
                           f"{intent.get('defer_reason')!r}); finish it with reap-stale --apply first")
        if not intent:
            if handoff.get("state") != "integrating":
                raise BusError(f"handoff {args.handoff_id} is {handoff.get('state')!r}; only an integrating "
                               "handoff is requeued")
            # The intent goes first, alone: from here on the reaper finishes the transition, whatever stops it.
            leased_ho, leased_ok = _resolve_handoff_lease(handoff, claim)
            if not leased_ok:
                raise BusError(f"handoff {args.handoff_id} or claim for {key} has damaged leased_paths")
            requeue_lease = (
                list(leased_ho)
                if leased_ho is not None
                else _effective_claim_lease(lane_map, handoff["lane"], claim or {})
            )
            if "leased_paths" not in handoff:
                handoff["leased_paths"] = list(requeue_lease)
            # Validate prospective claims capacity before persisting requeue_intent to handoffs.json.
            req_now = _now()
            prospective_claims = {**claims_data, "claims": dict(claims)}
            _, p_claim = _requeue_claim(handoff, prospective_claims["claims"], args.handoff_id, now=req_now)
            p_claim = dict(p_claim)
            p_claim.update(
                owner=handoff["lane"], state="ready", head_sha=handoff.get("head_sha"),
                handoff_id=args.handoff_id, leased_paths=list(requeue_lease), updated_at=req_now,
            )
            prospective_claims["claims"][key] = p_claim
            _check_claims_capacity(prospective_claims)
            handoff["requeue_intent"] = {
                "route": route,
                "defer_reason": defer_reason,
                "detail": getattr(args, "detail", "") or "",
                "reason": args.reason or "",
                "solo": bool(getattr(args, "solo", False)),
                "lease": list(requeue_lease),
                "attempt": handoff.get("attempt"),
                "at": req_now,
            }
            if rollback:
                # A requeue after a published rollback: only the integrator, which checks on a fresh tip that
                # the member is still undone, finishes it (the reaper leaves it, reap_stale).
                handoff["requeue_intent"]["rollback"] = rollback
            # The archive rides in the same write: the intent keeps the attempt id the replay is checked against.
            _archive_attempt(handoff, _requeue_archive_reason(handoff["requeue_intent"]))
            handoff["updated_at"] = _now()
            _atomic_write_json(_handoffs_path(), handoffs_data)

        def write(which: str) -> None:
            if which == "handoffs":
                _atomic_write_json(_handoffs_path(), handoffs_data)
            else:
                _write_claims_checked(claims_data)
        _requeue_steps(lane_map, args.handoff_id, handoff, claims, write)
    print(json.dumps({"status": "ready", "handoff": handoff}))
    return 0


def cmd_integrate_requeue(args: argparse.Namespace, repo_root: Path) -> int:
    """Return an integrating handoff to its worker as ready (its attempt archived), to be landed again later;
    `--solo` asks that it land alone next. Recoverable: the reaper finishes an interrupted one."""
    return _requeue(args, repo_root, route=None)


def cmd_integrate_defer(args: argparse.Namespace, repo_root: Path) -> int:
    """Requeue a handoff the integrator cannot import for the runner (`route: main`), with why: a damaged
    line in main's manifest (`--detail` names it; the runner repairs it and imports) or a chain that does not
    transfer (the runner reviews the section on main)."""
    if args.kind not in DEFER_REASONS:
        raise BusError(f"integrate-defer --kind must be one of {DEFER_REASONS}")
    if not (args.reason or "").strip():
        raise BusError("integrate-defer needs --reason")
    return _requeue(args, repo_root, route="main")


def cmd_integrate_rollback_begin(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
    main_ref = f"refs/heads/{main_branch}"
    wt = _terminal_tree(repo_root, args)
    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_archived(handoff, args.handoff_id, getattr(args, "attempt", None))
        _refuse_pending_requeue(handoff, args.handoff_id)
        _bind_terminal(handoff, args.handoff_id, getattr(args, "attempt", None), wt)
        if handoff.get("state") not in ("integrating", "rolling-back"):
            raise BusError(f"handoff {args.handoff_id} is {handoff.get('state')!r}, cannot start rollback")
        claims_data = _load_claims()
        claims = claims_data["claims"]
        key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
        claim = claims.get(key)
        if not claim:
            raise BusError(f"missing claim for handoff {args.handoff_id} ({key})")
        if claim.get("handoff_id") != args.handoff_id:
            raise BusError(f"handoff {args.handoff_id} is superseded by {claim.get('handoff_id')!r}")
        handoff_snapshot = dict(handoff)

    discovered_shas: list[str] = []
    uncertain_shas: list[str] = []
    scanned_tip = ""
    canonical_ref = main_ref
    prot_snapshot = _protected_commits_of(handoff_snapshot)
    prot_on_tip: list[str] = []
    with _stale_first(args.handoff_id, getattr(args, "attempt", None), handoff_snapshot):
        binding = _bind_checkout(repo_root)
        scanned_tip, canonical_ref = _resolve_direct_ref(binding, lane_map)
        discovered_shas = _matching_handoff_commits_on_tip(
            repo_root, handoff_snapshot, scanned_tip, lane_map=lane_map, uncertain_out=uncertain_shas,
        )
        prot_on_tip = [c for c in prot_snapshot if _commit_on(repo_root, c, scanned_tip)]
    with lanes.bus_lock(), contextlib.ExitStack() as held:
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_archived(handoff, args.handoff_id, getattr(args, "attempt", None))
        _same_attempt(handoff, handoff_snapshot, args.handoff_id)
        _refuse_pending_requeue(handoff, args.handoff_id)
        if handoff.get("state") not in ("integrating", "rolling-back"):
            raise BusError(f"handoff {args.handoff_id} changed state during rollback scan")
        if handoff.get("head_sha") != handoff_snapshot.get("head_sha"):
            raise BusError(f"handoff {args.handoff_id} head_sha changed during rollback scan")
        if _protected_commits_of(handoff) != prot_snapshot:
            raise BusRetry(f"handoff {args.handoff_id} protected commits changed during rollback scan; retry")
        claims_data = _load_claims()
        claims = claims_data["claims"]
        key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
        claim = claims.get(key)
        if not claim:
            raise BusError(f"missing claim for handoff {args.handoff_id} ({key})")
        if claim.get("handoff_id") != args.handoff_id:
            raise BusError(f"handoff {args.handoff_id} is superseded by {claim.get('handoff_id')!r}")
        tip_now, ref_to_check = _tip_under_lock(binding, lane_map, canonical_ref)
        if tip_now != scanned_tip:
            raise BusError(f"{ref_to_check} moved during rollback scan ({scanned_tip[:12]} -> {tip_now[:12]})")
        held.enter_context(_hold_tip(binding, ref_to_check, scanned_tip))   # until the rollback is written
        _verify_checkout_binding(binding)
        merged_shas = list(dict.fromkeys([
            *(str(s) for s in (handoff.get("integrated_shas") or []) if s),
            *prot_on_tip,
            *discovered_shas,
        ]))
        if merged_shas:
            handoff["integrated_shas"] = merged_shas
        verified_set = set(merged_shas)
        filtered_uncertain = [u for u in dict.fromkeys(uncertain_shas) if u not in verified_set]
        if filtered_uncertain:
            handoff["rollback_uncertain_shas"] = filtered_uncertain
        elif "rollback_uncertain_shas" in handoff:
            handoff["rollback_uncertain_shas"] = []
        worker = handoff["lane"]
        handoff["state"] = "rolling-back"
        handoff["reject_stage"] = args.stage
        handoff["reject_reason"] = args.reason
        handoff["artifact_path"] = args.artifact or handoff.get("artifact_path") or ""
        handoff["updated_at"] = _now()
        claim["owner"] = lanes.MAIN
        claim["state"] = "rolling-back"
        claim["attempt_tree"] = str(handoff.get("attempt_tree") or "")
        claim["updated_at"] = _now()
        claims_raw = _check_claims_capacity(claims_data)
        _atomic_write_json(_handoffs_path(), handoffs_data)
        _write_claims_checked(claims_data, encoded=claims_raw)
        st, _rec = lanes.read_lane_record(lane_map, worker)
        if st != lanes.OFF:
            _sync_worker_record(
                lane_map, worker,
                leased_paths=[], section="", todo_file="", status="integrating",
            )
    print(json.dumps({
        "status": "rolling-back",
        "handoff": handoff,
        "integrated_shas": list(handoff.get("integrated_shas") or []),
    }))
    return 0


def _git_blob(repo_root: Path, rev: str, path: str) -> bytes | None:
    """The exact bytes of `path` at `rev` (`git cat-file blob`), or None when the path is absent there; an
    object that cannot be read raises."""
    if not rev or not _git_tree_entry(repo_root, rev, path)[0]:
        return None
    try:
        return _git_bytes(repo_root, "cat-file", "blob", f"{rev}:{path}")
    except BusError as exc:
        raise ReadError(f"cannot read {path!r} at {rev[:12]}: {exc}") from None


def _entry_kind(mode: str) -> str:
    """The kind of a tree entry: a regular file (executable or not), link, submodule or directory."""
    return {"100644": "file", "100755": "file", "120000": "link", "160000": "submodule", "040000": "tree"}.get(mode, mode)


def _reapply_worker_change(main: bytes, base: bytes, head: bytes) -> bytes | None:
    """Merge the worker's base->head change onto main's bytes with `git merge-file`.

    A change that landed is already in main, so re-applying it leaves main byte-for-byte unchanged;
    a lost change comes back. None when the merge conflicts or cannot run (binary content).
    """
    with tempfile.TemporaryDirectory(prefix="lane-landing-") as td:
        files = []
        for name, data in (("main", main), ("base", base), ("head", head)):
            f = Path(td) / name
            f.write_bytes(data)
            files.append(str(f))
        res = subprocess.run(["git", "merge-file", "-p", *files], capture_output=True, timeout=_git_timeout())
    return res.stdout if res.returncode == 0 else None


def _landing_paths(repo_root: Path, worker_base: str, worker_head: str) -> set[str]:
    """The paths the worker's change touches, the lane map's generated ones (the hook refresh main folds into
    every commit) left out, as every patch identity leaves them out."""
    raw = _git_bytes(repo_root, "diff", "--no-renames", "--name-only", "-z", worker_base, worker_head,
                     *_generated_pathspec(repo_root))
    return {x.decode("utf-8", errors="surrogateescape") for x in raw.split(b"\0") if x}


def _own_paths(repo_root: Path, handoff: dict) -> set[str]:
    """The non-generated paths the handoff's own main-side commits changed (its recorded landing commits, else
    its picks plus any protected commit), in one diff-tree; an unreadable commit raises ReadError."""
    own = [str(c) for c in (handoff.get("landing_commits") or handoff.get("integrated_shas") or []) if c]
    pc = str(handoff.get("protected_commit") or "")
    if pc and pc not in own:
        own.append(pc)
    if not own:
        return set()
    raw = _git_bytes(repo_root, "diff-tree", "--stdin", "--no-commit-id", "--root", "--no-renames", "-r",
                     "--name-only", "-z", *_generated_pathspec(repo_root), input=("\n".join(own) + "\n").encode())
    return {x.decode("utf-8", errors="surrogateescape") for x in raw.split(b"\0") if x}


def _blobs_readable(repo_root: Path, oids: set[str]) -> None:
    """ReadError unless every object in `oids` reads whole, in one cat-file --batch: a tree entry names an
    object and a header says its size, neither proves its bytes can be read."""
    if not oids:
        return
    want = sorted(oids)
    res = subprocess.run(["git", "-C", str(repo_root), "cat-file", "--batch"], capture_output=True,
                         input=("\n".join(want) + "\n").encode(), timeout=_git_timeout(60))
    if res.returncode != 0:
        raise ReadError(f"cannot read {len(want)} object(s): {res.stderr.decode('utf-8', 'replace').strip()[-200:]}")
    out, at = res.stdout, 0
    for oid in want:                             # "<oid> <type> <size>\n<payload>\n", or "<oid> missing\n"
        end = out.find(b"\n", at)
        head = out[at:end].split() if end >= 0 else []
        if len(head) != 3 or not head[2].isdigit() or len(out) < end + 2 + int(head[2]):
            raise ReadError(f"cannot read object {oid[:12]} the landing's tip names")
        at = end + 1 + int(head[2]) + 1


def _commit_on(repo_root: Path, sha: str, main_sha: str) -> bool:
    """Whether the commit `sha` is on `main_sha`'s history: git's yes or no, and BusError for anything else (a
    recorded commit this repository cannot read is not a commit that is absent from main)."""
    try:
        r = subprocess.run(["git", "-C", str(repo_root), "merge-base", "--is-ancestor", sha, main_sha],
                           capture_output=True, timeout=_git_timeout())
    except OSError as exc:
        raise BusError(f"git merge-base could not be run ({exc})") from exc
    if r.returncode in (0, 1):
        return r.returncode == 0
    raise ReadError(f"cannot read recorded commit {sha[:12]}: {r.stderr.decode('utf-8', 'replace').strip()[-200:]}")


def _landing_stands(
    repo_root: Path,
    handoff: dict,
    main_sha: str,
    *,
    adapted: bool,
    mode: str,
    worker_commits: list[str],
    landed_at: str | None = None,
    paths: set[str] | None = None,
    earlier_base: str | None = None,
    earlier_paths: set[str] | None = None,
) -> str:
    """The landing mode when the handoff's change stands on the commit `main_sha` (any commit: no ref is read),
    else BusError naming the first path or commit that says otherwise. A commit of the handoff's is reverted
    when a later commit touching its paths carries its inverse; each path must keep the worker's entry kind,
    a mode the worker set, and its bytes, re-merged onto main's. An adapted landing skips the re-merge, so with
    `landed_at` (the commit it was confirmed on) each path must still hold the entry it had there."""
    worker_base = str(handoff.get("base_sha") or "")
    worker_head = str(handoff.get("head_sha") or "")
    pre_sha = str(handoff.get("pre_integration_main_sha") or worker_base)
    if not (worker_base and worker_head):
        return mode
    pre_is_anc = bool(pre_sha and _git_ok(repo_root, "merge-base", "--is-ancestor", pre_sha, main_sha))
    base_is_anc = _git_ok(repo_root, "merge-base", "--is-ancestor", worker_base, main_sha)
    compare_base = pre_sha if pre_is_anc else (worker_base if base_is_anc else "")
    worker_paths = set(paths) if paths is not None else _landing_paths(repo_root, worker_base, worker_head)
    if compare_base and worker_paths:
        extra_tracked = [str(s) for s in (handoff.get("integrated_shas") or []) if s]
        p_commit = str(handoff.get("protected_commit") or "")
        if p_commit:
            extra_tracked.append(p_commit)
        tracked = list(dict.fromkeys([*worker_commits, *extra_tracked]))
        # Only a commit touching the paths the handoff's commits touched (its picks may carry the integrator's
        # resolution elsewhere) can revert one of them: the rest are never read.
        on_main = [c for c in tracked if _commit_on(repo_root, c, main_sha)]
        scope = set(worker_paths)
        if on_main:
            raw = _git_bytes(repo_root, "diff-tree", "--stdin", "--no-commit-id", "--root", "--no-renames", "-r",
                             "--name-only", "-z", *_generated_pathspec(repo_root),
                             input=("\n".join(on_main) + "\n").encode())
            scope |= {x.decode("utf-8", errors="surrogateescape") for x in raw.split(b"\0") if x}
        range_shas = [c for c in _git_output(
            repo_root, "--literal-pathspecs", "rev-list", "--reverse", "--full-history",
            f"{compare_base}..{main_sha}", "--", *sorted(scope)).splitlines() if c]
        at = {c: i for i, c in enumerate(range_shas)}
        range_pids: dict[str, str] = {}
        path_cache: dict[str, set[str]] = {}
        ours = set(on_main)

        def _paths(c: str) -> set[str]:
            return _commit_paths(repo_root, c, path_cache)
        for sha in on_main:
            # A later commit of the landing itself (a worker's add, delete and re-add) supersedes, never rolls
            # back; and only a commit touching exactly the same paths can carry the inverse, so the rest are
            # never hashed (an unreadable blob on another path then blocks nothing).
            later = [c for c in (range_shas[at[sha] + 1:] if sha in at else range_shas)
                     if c not in ours and _paths(c) == _paths(sha)]
            if not later:
                continue                         # nothing after it can revert it
            fwd = _commit_patch_id(repo_root, sha, reverse=False)
            rev = _commit_patch_id(repo_root, sha, reverse=True)
            if not fwd or not rev:
                continue
            reverted = False
            saw_apply = sha in at
            for r_sha in later:
                if r_sha not in range_pids:
                    range_pids[r_sha] = _commit_patch_id(repo_root, r_sha, reverse=False)
                r_pid = range_pids[r_sha]
                if _is_true_forward_commit(
                    repo_root, sha, r_sha, orig_fwd=fwd, orig_rev=rev, cand_pid=r_pid, path_cache=path_cache,
                ):
                    reverted = False
                    saw_apply = True
                elif saw_apply and _is_true_revert_commit(
                    repo_root, sha, r_sha, orig_fwd=fwd, orig_rev=rev, cand_pid=r_pid, path_cache=path_cache,
                ):
                    reverted = True
            if reverted:
                raise BusError(f"integrated commit {sha[:12]} was reverted on main between {compare_base[:12]}..{main_sha[:12]}")

    if worker_paths:
        prior_paths = set(earlier_paths or ()) if earlier_base else set()
        if compare_base:
            net_main_paths = _changed_paths_in_range(repo_root, compare_base, main_sha)
            net_prior_paths = _changed_paths_in_range(repo_root, earlier_base, main_sha) if prior_paths and earlier_base else set()
            uncovered_net = sorted(
                p for p in worker_paths
                if (p not in net_prior_paths if p in prior_paths else p not in net_main_paths)
            )
            if uncovered_net:
                raise BusError(
                    f"worker path(s) {uncovered_net} have no net change between {compare_base[:12]}..{main_sha[:12]} "
                    "(integration may have been reverted on main)"
                )
        revs = {r for r in (main_sha, compare_base, earlier_base, worker_head, worker_base, landed_at) if r}
        entries = {r: _tree_entries(repo_root, r, worker_paths) for r in revs}

        def _at(rev: str | None, path: str) -> tuple[str, str]:
            return entries[rev][path] if rev else ("", "")
        created_edited: list[str] = []
        for p in sorted(worker_paths):
            main_mode, main_blob = _at(main_sha, p)
            path_base = earlier_base if (p in prior_paths and earlier_base) else compare_base
            if path_base and _at(path_base, p) == (main_mode, main_blob):
                raise BusError(
                    f"worker path {p!r} has identical content and mode at {path_base[:12]} and {main_sha[:12]} "
                    "(integration was reverted on main)"
                )
            w_head_mode, w_head_blob = _at(worker_head, p)
            if w_head_mode and not main_mode:
                raise BusError(
                    f"worker path {p!r} exists at {worker_head[:12]} (mode={w_head_mode}) "
                    f"but was deleted on {main_sha[:12]}"
                )
            if not w_head_mode and main_mode:
                raise BusError(
                    f"worker deletion of {p!r} does not survive on {main_sha[:12]} (mode={main_mode})"
                )
            # A mode the worker changed must survive exactly; otherwise main may change the
            # executable bit independently, but never the kind of entry (file, link, submodule).
            w_base_mode = _at(worker_base, p)[0]
            if w_head_mode and w_base_mode != w_head_mode and main_mode != w_head_mode:
                raise BusError(
                    f"worker mode on {p!r} ({w_head_mode}) does not match {main_sha[:12]} (mode={main_mode})"
                )
            if w_head_mode and _entry_kind(main_mode) != _entry_kind(w_head_mode):
                raise BusError(
                    f"worker mode on {p!r} ({w_head_mode}) does not match {main_sha[:12]} (mode={main_mode}): "
                    "the entry type changed"
                )
            if (not (adapted or mode == "adapted") and not w_base_mode and w_head_mode in ("100644", "100755")
                    and landed_at and landed_at != main_sha and _at(landed_at, p)[0]):
                # A regular file the worker created that main has edited since: no three-way merge from an empty
                # base can confirm the creation, so it stands while nothing since the landing deleted it or
                # changed its kind (a deleted and re-created path is someone else's file; a revert of its commit
                # was caught above). The worker's own edits after creating it are re-merged like any other edit.
                created_edited.append(p)
                continue
            if (adapted or mode == "adapted") and landed_at and landed_at != main_sha:
                # Confirmed by hand, so no re-merge can say it survives: it stands only as it was confirmed.
                if _at(landed_at, p) != (main_mode, main_blob):
                    raise BusError(
                        f"adapted landing's {p!r} changed after {landed_at[:12]}; its survival cannot be read"
                    )
                continue
            # Byte-exact landing check for every worker file, todo/ included (no line splitting,
            # no newline normalisation): the landed blob must equal the worker's change re-merged
            # onto it, so main's own edits elsewhere in the file pass and a lost worker edit does
            # not. --adapted means main resolved the change by hand.
            if adapted or mode == "adapted" or not w_head_mode or w_head_mode == "040000":
                continue                     # a directory's own leaf paths are checked themselves
            if w_head_mode == "160000":      # a submodule: the recorded commit is the content
                if main_blob != w_head_blob:
                    raise BusError(
                        f"worker submodule commit for {p!r} ({w_head_blob[:12]}) does not survive on "
                        f"{main_sha[:12]} ({main_blob[:12]})"
                    )
                continue
            if main_blob and main_blob == w_head_blob:
                continue                     # the same object ID: byte-identical, nothing to read
            main_bytes = _git_blob(repo_root, main_sha, p) or b""
            head_bytes = _git_blob(repo_root, worker_head, p) or b""
            if main_bytes == head_bytes:
                continue
            expected = _reapply_worker_change(main_bytes, _git_blob(repo_root, worker_base, p) or b"", head_bytes)
            if expected is None:
                raise BusError(
                    f"worker changes to {p!r} cannot be re-merged onto {main_sha[:12]} to confirm they landed "
                    "(conflict or binary content); pass --adapted if main resolved them by hand"
                )
            if expected != main_bytes:
                raise BusError(
                    f"worker changes to {p!r} do not survive on {main_sha[:12]} (integration may have been reverted)"
                )
        if created_edited:
            _created_files_stand(repo_root, created_edited, worker_commits, worker_head, main_sha, landed_at,
                                 entries)
        evidence = list(entries[main_sha].values())
        if (adapted or mode == "adapted") and landed_at:
            # A hand resolution may carry part of the change in files the worker never touched: each of those
            # must still hold the entry it was confirmed with too, and its bytes are evidence like the rest.
            extra = sorted(_own_paths(repo_root, handoff) - worker_paths)
            if extra:
                now = _tree_entries(repo_root, main_sha, extra)
                evidence += now.values()
                was = now if landed_at == main_sha else _tree_entries(repo_root, landed_at, extra)
                moved = [x for x in extra if was[x] != now[x]]
                if moved:
                    raise BusError(f"adapted landing's {moved[0]!r} changed after {landed_at[:12]}; "
                                   "its survival cannot be read")
        # The tip's blobs are the evidence the change stands: each must read whole, not only be named.
        _blobs_readable(repo_root, {e[1] for e in evidence if e[0] and e[0] not in ("160000", "040000")})
    # Protected-edit survival check runs independently of worker_paths so even a zero-net worker diff cannot
    # bypass protected-target verification.
    prot_edits = [e for e in (handoff.get("protected_edits") or []) if isinstance(e, dict) and e.get("path")]
    if prot_edits:
        prot_paths = [str(e["path"]) for e in prot_edits]
        prot_now = _tree_entries(repo_root, main_sha, prot_paths)
        for pp in prot_paths:
            p_mode, p_blob = prot_now[pp]
            if p_mode != "100644" or not p_blob:
                raise BusError(
                    f"protected path {pp!r} has mode {p_mode or '<absent>'} on {main_sha[:12]}, expected 100644"
                )
        # Single batched cat-file --batch read validates readability AND yields exact bytes for digest/survival checks.
        prot_blobs = _git_read_blobs_by_oid(repo_root, [prot_now[pp][1] for pp in prot_paths])
        need_base_paths: list[str] = []
        for e in prot_edits:
            pp = str(e["path"])
            cur_bytes = prot_blobs[prot_now[pp][1]]
            cur_sha = hashlib.sha256(cur_bytes).hexdigest()
            target_sha = str(e.get("target_sha256") or "")
            if not target_sha:
                target_sha = hashlib.sha256(_load_protected_edit_payload(e)).hexdigest()
            base_sha256 = str(e.get("base_sha256") or "")
            if target_sha != base_sha256 and cur_sha == base_sha256:
                raise BusError(f"protected path {pp!r} on {main_sha[:12]} was reverted to its pre-handoff content")
            if cur_sha != target_sha and base_sha256 != "<absent>":
                need_base_paths.append(pp)
        base_blobs_map: dict[str, bytes] = {}
        if need_base_paths:
            b_entries = _tree_entries(repo_root, worker_base, need_base_paths)
            b_oids = [b_entries[p][1] for p in need_base_paths if b_entries[p][1]]
            b_raw = _git_read_blobs_by_oid(repo_root, b_oids)
            for p in need_base_paths:
                oid = b_entries[p][1]
                base_blobs_map[p] = b_raw.get(oid, b"") if oid else b""
        for e in prot_edits:
            pp = str(e["path"])
            cur_bytes = prot_blobs[prot_now[pp][1]]
            cur_sha = hashlib.sha256(cur_bytes).hexdigest()
            target_sha = str(e.get("target_sha256") or "")
            if not target_sha:
                target_sha = hashlib.sha256(_load_protected_edit_payload(e)).hexdigest()
            base_sha256 = str(e.get("base_sha256") or "")
            if cur_sha != target_sha:
                base_bytes = b"" if base_sha256 == "<absent>" else base_blobs_map.get(pp, b"")
                req_bytes = _load_protected_edit_payload(e)
                remerged = _reapply_worker_change(cur_bytes, base_bytes, req_bytes)
                if remerged is None or remerged != cur_bytes:
                    raise BusError(f"protected edit to {pp!r} does not survive on {main_sha[:12]}")
    # A landing the orchestrator confirmed by hand says so, in the record and the landed notice.
    return f"{mode}+adapted" if adapted and mode != "adapted" else mode


def _created_files_stand(repo_root: Path, paths: list[str], worker_commits: list[str], worker_head: str,
                         main_sha: str, landed_at: str | None, entries: dict) -> None:
    """For regular files the worker created and main edited since its landing: one history query says none was
    deleted or changed kind since, and one more finds the last commit that created each, whose bytes the
    worker's own later edits are re-merged from. BusError names the first that does not stand."""
    gone = _git_bytes(repo_root, "--literal-pathspecs", "log", "-m", "--format=", "--name-only", "-z",
                      "--diff-filter=DT", "--no-renames", f"{landed_at}..{main_sha}", "--", *paths)
    hit = sorted({x.decode("utf-8", errors="surrogateescape") for x in gone.split(b"\0") if x} & set(paths))
    if hit:
        raise BusError(f"worker-created {hit[0]!r} was deleted or changed kind after {str(landed_at)[:12]}")
    # The continuity scan above covered every path; one whose tip entry is the worker's final entry carries the
    # worker's bytes, so only the rest have their creation history read and their later edits re-merged.
    paths = [p for p in paths if entries[main_sha][p] != entries[worker_head][p]]
    if not paths:
        return
    created: dict[str, str] = {}
    if worker_commits:
        out = _git_bytes(repo_root, "--literal-pathspecs", "log", "--reverse", "--no-renames", "--diff-filter=A",
                         "--format=%x01%H", "--name-only", "-z", f"{worker_commits[0]}^..{worker_commits[-1]}",
                         "--", *paths)
        for chunk in out.split(b"\x01")[1:]:      # "<sha>\0\n" then NUL-ended names, newlines kept
            sha, sep, names = chunk.partition(b"\0\n")
            if not sep:
                raise ReadError(f"cannot parse the creation history of {len(paths)} path(s)")
            for name in names.split(b"\0"):
                key = name.decode("utf-8", errors="surrogateescape")
                if key in paths:
                    created[key] = sha.decode()   # the last creation in the range wins
    by_commit: dict[str, list[str]] = {}
    for p, sha in created.items():
        by_commit.setdefault(sha, []).append(p)
    at_creation = {p: e for sha, ps in by_commit.items() for p, e in _tree_entries(repo_root, sha, ps).items()}
    for p in paths:
        sha = created.get(p)
        if not sha and worker_commits:
            raise ReadError(f"no commit in the worker range creates {p!r}")
        if not sha or at_creation[p][1] == entries[worker_head][p][1]:
            continue                             # never edited by the worker after it was created
        main_bytes = _git_blob(repo_root, main_sha, p) or b""
        head_bytes = _git_blob(repo_root, worker_head, p) or b""
        if _reapply_worker_change(main_bytes, _git_blob(repo_root, sha, p) or b"", head_bytes) != main_bytes:
            raise BusError(f"worker edits to {p!r} after creating it do not survive on {main_sha[:12]}")


def _verify_landing_in_main(
    repo_root: Path,
    lane_map: dict,
    handoff: dict,
    main_sha: str,
    *,
    adapted: bool,
    main_ref: str | None = None,
    landed: list[str] | None = None,
    binding: _CheckoutBinding | None = None,
    tip_ref_out: list[str] | None = None,
) -> str:
    """The landing mode, after checking the handoff's change reached `main_sha` (the tip of `main_ref`, or of
    the local main) and was not reverted. `landed`, when given, receives the landing's main-side commits."""
    main_tip, tip_ref = _main_tip(binding or repo_root, lane_map, main_ref)
    if tip_ref_out is not None:
        tip_ref_out[:] = [tip_ref]
    out = landed if landed is not None else []
    if main_sha != main_tip:
        raise BusError(
            f"--main-sha {main_sha[:12]} must match current {tip_ref} tip {main_tip[:12]}"
        )
    worker_base = str(handoff.get("base_sha") or "")
    worker_head = str(handoff.get("head_sha") or "")
    if main_sha == worker_base:
        raise BusError(f"--main-sha {main_sha[:12]} matches unintegrated worker base_sha; integrate commits onto main first")

    def _assert_not_reverted(
        mode: str,
        worker_commits: list[str],
        *,
        earlier_base: str | None = None,
        earlier_paths: set[str] | None = None,
    ) -> str:
        return _landing_stands(repo_root, handoff, main_sha, adapted=adapted, mode=mode,
                               worker_commits=worker_commits,
                               earlier_base=earlier_base, earlier_paths=earlier_paths)

    range_commits = (
        [c for c in _git_output(repo_root, "rev-list", "--reverse", f"{worker_base}..{worker_head}").splitlines() if c]
        if worker_base and worker_head else []
    )
    worker_commits = range_commits or [str(c) for c in (handoff.get("commits") or []) if c]
    out[:] = _recorded_landing(repo_root, handoff, main_sha)
    if worker_head and _git_ok(repo_root, "merge-base", "--is-ancestor", worker_head, main_sha):
        out[:] = _copies_on_main(repo_root, handoff, worker_commits, main_sha, prefer=list(out))
        return _assert_not_reverted("ancestor", worker_commits)
    if worker_base and worker_head:
        cherry_out = _git_output(repo_root, "cherry", main_sha, worker_head, worker_base)
        applied: set[str] = set()
        for ln in cherry_out.splitlines():
            parts = ln.strip().split(None, 1)
            if len(parts) == 2 and parts[0] == "-":
                applied.add(parts[1])
        # `git cherry` hashes every path, so a copy on main carrying main's generated refresh never
        # reads as applied; match the rest by the patch identity that leaves those paths out.
        missing = [c for c in worker_commits if c not in applied]
        if missing:
            pre_sha = _landing_base(repo_root, handoff, main_sha)
            main_range = [
                c for c in _git_output(repo_root, "rev-list", f"{pre_sha}..{main_sha}").splitlines() if c
            ] if pre_sha else []
            main_pids = {p for p in (_commit_patch_id(repo_root, c) for c in main_range) if p}
            for c in missing:
                pid = _commit_patch_id(repo_root, c)
                if pid and pid in main_pids:
                    applied.add(c)
        if worker_commits and all(
            c in applied or _git_ok(repo_root, "merge-base", "--is-ancestor", c, main_sha)
            for c in worker_commits
        ):
            # One copy per worker commit, the recorded picks first: a partial record leaves none out.
            out[:] = _copies_on_main(repo_root, handoff, worker_commits, main_sha, prefer=list(out))
            return _assert_not_reverted("cherry-pick", worker_commits)
        if adapted:
            recorded = str(handoff.get("pre_integration_main_sha") or worker_base)
            pre_sha = _landing_base(repo_root, handoff, main_sha)
            if not pre_sha or pre_sha == main_sha:
                raise BusError(f"--main-sha {main_sha[:12]} is not strictly ahead of pre-integration main {recorded[:12]}")
            if pre_sha != recorded and not out:
                out[:] = _rebased_picks(repo_root, handoff, pre_sha, main_sha)
            worker_paths = _changed_paths_in_range(repo_root, worker_base, worker_head)
            main_paths = _changed_paths_in_range(repo_root, pre_sha, main_sha)
            uncovered = sorted(worker_paths - main_paths)
            prior_base: str | None = None
            prior_covered: set[str] = set()
            if uncovered and worker_base:
                # When a follow-up/superseding handoff carries earlier worker commits that already landed
                # on main before pre_integration_main_sha (e.g. under a prior handoff), confirm that this
                # integration landed at least one commit/path after pre_sha and that every remaining worker
                # path landed in merge-base(worker_base, main_sha)..pre_sha.
                try:
                    wb_mb = _git_output(repo_root, "merge-base", worker_base, main_sha)
                except ReadError:
                    wb_mb = ""
                if (
                    wb_mb
                    and wb_mb != pre_sha
                    and _is_ancestor(repo_root, wb_mb, pre_sha)
                    and (out or (worker_paths & main_paths))
                ):
                    earlier_paths = _changed_paths_in_range(repo_root, wb_mb, pre_sha)
                    prior_covered = set(uncovered) & earlier_paths
                    if prior_covered:
                        prior_base = wb_mb
                    uncovered = sorted(worker_paths - (main_paths | earlier_paths))
            if worker_paths and not uncovered:
                if not out:
                    out[:] = _resolution_commits(repo_root, pre_sha, main_sha, worker_paths)
                return _assert_not_reverted(
                    "adapted", worker_commits,
                    earlier_base=prior_base, earlier_paths=prior_covered,
                )
            raise BusError(
                f"--adapted refused: worker path(s) {uncovered} missing in {pre_sha[:12]}..{main_sha[:12]}"
            )
    raise BusError(
        f"cannot confirm worker commits {worker_base[:12]}..{worker_head[:12]} reached {main_sha[:12]}; "
        "cherry-pick/merge worker commits first or pass --adapted if conflict-resolved"
    )


def _rebased_picks(repo_root: Path, handoff: dict, base: str, main_sha: str) -> list[str]:
    """Each recorded pick's copy in `base..main_sha`, matched by patch identity, in the picks' order; [] when
    any pick has none (or none was recorded). A pick recorded after the rebase is its own copy, and the pick it
    rewrote is then already counted."""
    picks = [str(x) for x in (handoff.get("integrated_shas") or []) if x]
    if not picks:
        return []
    by_pid: dict[str, list[str]] = {}
    for c in _git_output(repo_root, "rev-list", "--reverse", f"{base}..{main_sha}").splitlines():
        pid = _commit_patch_id(repo_root, c) if c else ""
        if pid:
            by_pid.setdefault(pid, []).append(c)
    out: list[str] = []
    in_range = {m for v in by_pid.values() for m in v}
    on_main = [c for c in picks if c in in_range]
    for c in picks:
        if c in on_main:                               # a pick recorded after the rebase is its own copy
            if c not in out:
                out.append(c)
            continue
        pid = _commit_patch_id(repo_root, c)
        copies = [m for m in by_pid.get(pid, []) if m not in out and m not in on_main]
        if copies:
            out.append(copies[0])
        elif not any(m in on_main for m in by_pid.get(pid, [])):
            return []
        # else the rebase rewrote this pick and its copy is recorded too: one landing, already counted
    return out


def _landing_base(repo_root: Path, handoff: dict, main_sha: str) -> str:
    """Where the integration's own commits on `main_sha` begin: the recorded pre-integration main when it is an
    ancestor. When main was rebased before its push (the recorded tip was local and the rebase rewrote it), the
    divergence point stands in, but only when every recorded pick has its copy after it, which proves the rebase
    carried the landing; else ""."""
    pre = str(handoff.get("pre_integration_main_sha") or handoff.get("base_sha") or "")
    if not pre:
        return ""
    if _git_ok(repo_root, "merge-base", "--is-ancestor", pre, main_sha):
        return pre
    if not _git_ok(repo_root, "cat-file", "-e", f"{pre}^{{commit}}"):
        return ""
    try:
        base = _git_output(repo_root, "merge-base", pre, main_sha)
    except ReadError:  # fail-direction: unrelated histories leave no base, so the landing is refused
        return ""
    return base if base and _rebased_picks(repo_root, handoff, base, main_sha) else ""


def _recorded_landing(repo_root: Path, handoff: dict, main_sha: str) -> list[str]:
    """The current attempt's recorded picks that are on `main_sha`, in landing order: a pick of an abandoned
    rebuild is not on it and is left out."""
    shas = [str(x) for x in (handoff.get("integrated_shas") or []) if x]
    if not shas:
        return []
    pre = str(handoff.get("pre_integration_main_sha") or "")
    if not (pre and _is_ancestor(repo_root, pre, main_sha)):
        # No base to bound the walk: keep the picks on main, and walk only the span between them.
        shas = [c for c in dict.fromkeys(shas) if _is_ancestor(repo_root, c, main_sha)]
        if len(shas) <= 1:
            return shas
        pre = _git_output(repo_root, "merge-base", "--octopus", *shas)
        wanted = set(shas)
        first = [pre] if pre in wanted else []
        return first + [c for c in _git_output(repo_root, "rev-list", "--reverse", "--topo-order", *shas,
                                                f"^{pre}").splitlines() if c in wanted]
    order = _git_output(repo_root, "rev-list", "--reverse", "--topo-order", f"{pre}..{main_sha}").splitlines()
    wanted = set(shas)
    return [c for c in order if c in wanted]


def _copies_on_main(repo_root: Path, handoff: dict, worker_commits: list[str], main_sha: str,
                    prefer: list[str] | None = None) -> list[str]:
    """Each worker commit's own landing on main, in main's order: the commit itself when it is an ancestor,
    else an unused commit after the pre-integration base with its patch identity, whatever order the copies
    landed in. BusError when a worker commit has no copy of its own (the mapping must be one to one)."""
    # The recorded base, or after a rebase of main before its push the point the landing now starts from.
    pre = _landing_base(repo_root, handoff, main_sha)
    main_range = ([c for c in _git_output(repo_root, "rev-list", "--reverse", f"{pre}..{main_sha}").splitlines() if c]
                  if pre else [])
    position = {c: i for i, c in enumerate(main_range)}
    candidates = iter(dict.fromkeys([*(x for x in prefer or [] if x in position), *main_range]))
    by_pid: dict[str, collections.deque[str]] = {}    # candidates read so far, by identity, preference order
    used: set[str] = set()
    out: list[str] = []

    def take(want: str) -> str:
        while by_pid.get(want):
            m = by_pid[want].popleft()
            if m not in used:
                return m
        for m in candidates:                           # read on only as far as the next match
            pid = _commit_patch_id(repo_root, m)
            if m in used:
                continue
            if pid == want:
                return m
            by_pid.setdefault(pid, collections.deque()).append(m)
        return ""

    for c in worker_commits:
        if _is_ancestor(repo_root, c, main_sha):
            out.append(c)
            used.add(c)
            continue
        want = _commit_patch_id(repo_root, c)
        match = take(want) if want else ""
        if not match:
            raise BusError(f"worker commit {c[:12]} has no copy of its own on {main_sha[:12]}; its landing "
                           "commits cannot be recorded")
        out.append(match)
        used.add(match)
    p_commit = str(handoff.get("protected_commit") or "")
    if p_commit and p_commit not in used and p_commit in position and _is_ancestor(repo_root, p_commit, main_sha):
        out.append(p_commit)
        used.add(p_commit)
    return sorted(out, key=lambda c: position.get(c, -1))


def _resolution_commits(repo_root: Path, pre: str, main_sha: str, worker_paths: set[str]) -> list[str]:
    """An adapted landing's main-side commits: those after the pre-integration base that change a path the
    worker changed (the conflict resolution), in order."""
    raw = _git_bytes(repo_root, "log", "--reverse", "--format=%x01%H", "--name-only", "-z", "--no-renames",
                     "--diff-merges=first-parent", f"{pre}..{main_sha}")
    out = []
    for rec in raw.split(b"\x01")[1:]:              # one record per commit: its id, then the paths it changed
        sha, _, rest = rec.partition(b"\0")
        paths = {x.decode("utf-8", errors="surrogateescape").strip("\n") for x in rest.split(b"\0")}
        if paths & worker_paths:
            out.append(sha.decode().strip())
    return out


def cmd_integrate_done(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    wt = _terminal_tree(repo_root, args)
    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_archived(handoff, args.handoff_id, getattr(args, "attempt", None))
        _refuse_pending_requeue(handoff, args.handoff_id)
        _bind_terminal(handoff, args.handoff_id, getattr(args, "attempt", None), wt)
        retry_notify = (handoff.get("state") == "landed" and handoff.get("notified_at") is None)
        if handoff.get("state") != "integrating" and not retry_notify:
            raise BusError(f"handoff {args.handoff_id} must be 'integrating' before integrate-done")
        handoff_snapshot = dict(handoff)

    main_ref = getattr(args, "main_ref", None)
    landed: list[str] = []
    verify_error: BaseException | None = None
    binding: _CheckoutBinding | None = None
    canonical_ref: str | None = main_ref
    if retry_notify:
        main_sha = str(handoff_snapshot.get("main_sha") or args.main_sha)
        landing_mode = str(handoff_snapshot.get("landing_mode") or "verified")
        landed = list(handoff_snapshot.get("landing_commits") or [])
    else:
        main_sha = args.main_sha
        landing_mode = "verified"
        # A failure here is decided at the final lock, not now: the call may be stale, or another caller of
        # the same attempt may have landed it meanwhile, whose receipt is then announced instead.
        try:
            binding = _bind_checkout(repo_root)
            if handoff_snapshot.get("protected_edits") and not handoff_snapshot.get("protected_applied_at"):
                raise BusError(
                    f"handoff {args.handoff_id} carries protected edits that main has not applied yet "
                    "(run integrate-apply-protected first)"
                )
            main_sha = _git_output(repo_root, "rev-parse", "--verify", f"{args.main_sha}^{{commit}}")
            resolved_ref_box: list[str] = []
            landing_mode = _verify_landing_in_main(
                repo_root, lane_map, handoff_snapshot, main_sha, adapted=bool(getattr(args, "adapted", False)),
                main_ref=main_ref, landed=landed, binding=binding, tip_ref_out=resolved_ref_box,
            )
            if resolved_ref_box:
                canonical_ref = resolved_ref_box[0]
        except BusStaleAttempt:
            raise
        except (BusError, subprocess.TimeoutExpired, OSError) as exc:   # every failure a git read can raise
            verify_error = exc

    try:
        with lanes.bus_lock(), contextlib.ExitStack() as held:
            handoffs_data = _load_handoffs()
            handoff = handoffs_data["handoffs"].get(args.handoff_id)
            if not handoff:
                raise BusError(f"unknown handoff {args.handoff_id!r}")
            _refuse_archived(handoff, args.handoff_id, getattr(args, "attempt", None))
            _same_attempt(handoff, handoff_snapshot, args.handoff_id)
            _refuse_pending_requeue(handoff, args.handoff_id)
            # Decided from the locked record first: a landing of this attempt already on record is the answer,
            # whatever this call verified (another caller of the same attempt wrote it). Announced: returned as it is.
            # Pending: its stored receipt is announced. Only with nothing landed does this call's own result count.
            if handoff.get("state") == "landed" and handoff.get("notified_at") is not None:
                raise _Announced(handoff)
            retry_notify_now = (handoff.get("state") == "landed" and handoff.get("notified_at") is None)
            if verify_error is not None and not retry_notify_now:
                raise verify_error
            if handoff.get("state") != "integrating" and not retry_notify_now:
                raise BusError(f"handoff {args.handoff_id} changed state during verification")
            if handoff.get("head_sha") != handoff_snapshot.get("head_sha"):
                raise BusError(f"handoff {args.handoff_id} head_sha changed during verification")
            if retry_notify_now:
                # The landing is already on record (this call or another of the same attempt wrote it): only its
                # notification is owed, and it carries the stored receipt, not what this call verified.
                main_sha = str(handoff.get("main_sha") or main_sha)
                landing_mode = str(handoff.get("landing_mode") or landing_mode)
                landed = list(handoff.get("landing_commits") or landed)
            if not retry_notify_now and any(handoff.get(f) != handoff_snapshot.get(f) for f in
                                            ("integrated_shas", "pre_integration_main_sha")):
                raise BusRetry(f"handoff {args.handoff_id} changed its attempt during verification; retry")
            if not retry_notify_now:
                # Fresh landing: require verified checkout binding and hold the exact canonical ref until written.
                if binding is None:
                    raise BusRetry("checkout verification was skipped before landing; retry")
                tip_sha, tip_ref = _tip_under_lock(binding, lane_map, canonical_ref)
                if tip_sha != main_sha:
                    raise BusError(f"{tip_ref} moved during landing verification ({main_sha[:12]} -> "
                                   f"{tip_sha[:12]})")
                held.enter_context(_hold_tip(binding, tip_ref, main_sha))   # until the landing is written
            claims_data = _load_claims()
            claims = claims_data["claims"]
            key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
            claim = claims.get(key)
            worker = handoff["lane"]
            if claim and claim.get("handoff_id") == args.handoff_id:
                claims.pop(key, None)
            landed_claim_id = str((claim or {}).get("claim_id") or handoff.get("claim_id") or "")
            handoff["state"] = "landed"
            handoff["main_sha"] = main_sha
            handoff["landing_mode"] = landing_mode
            handoff["landing_commits"] = landed
            handoff["landing_verified"] = True
            handoff["landed_note"] = ((handoff.get("landed_note") or "") if retry_notify_now
                                      else (args.note or handoff.get("landed_note") or ""))
            handoff["notified_at"] = None
            handoff["updated_at"] = _now()
            _atomic_write_json(_handoffs_path(), handoffs_data)
            _atomic_write_json(_claims_path(), claims_data)
            clear_wt: Path | None = None
            clear_cid: str | None = None
            if worker in lane_map.get("lanes", {}) and worker != lanes.MAIN:
                clear_wt = _worktree_path(repo_root, lane_map, worker)
                clear_cid = landed_claim_id or None
            has_other_claim = any(c.get("owner") == worker and c.get("state") != "landed" for c in claims.values())
            st, _rec = lanes.read_lane_record(lane_map, worker)
            if st != lanes.OFF and not has_other_claim:
                _sync_worker_record(
                    lane_map, worker,
                    leased_paths=[], section="", todo_file="", status="idle",
                )
            _post_message_once(worker, lanes.MAIN, "landed", {
                "handoff_id": args.handoff_id,
                "todo_file": handoff["todo_file"],
                "section": handoff["section"],
                "main_sha": main_sha,
                "expected_worker_head": handoff["head_sha"],
                "landing_mode": landing_mode,
                "note": handoff["landed_note"],
            }, event_id=f"landed:{args.handoff_id}")
            handoff["notified_at"] = _now()
            _atomic_write_json(_handoffs_path(), handoffs_data)
    except _Announced as already:                 # encoded and printed with the bus lock released
        print(json.dumps({"status": "landed", "handoff": already.args[0]}))
        return 0
    if clear_wt is not None:
        _clear_worker_auto_protected(clear_wt, clear_cid)
    print(json.dumps({"status": "landed", "handoff": handoff}))
    return 0


def _rollback_proof(repo_root: Path, handoff: dict, tip: str, revert: str, b: str,
                    t: str) -> tuple[str, str, str]:
    """The rollback commit R and the batch's B and T as commit IDs when `revert` undoes the whole batch `b..t`
    on `tip`, else BusError: R is on the tip after T, the current attempt's picks are in B..T, and R restores
    every non-generated path (the stamp too) to B's exact bytes and mode when its parent is T, or makes exactly
    the batch's change reversed when it was built on a newer tip. Every later batch
    comparison uses these IDs, never the names given, which may be refs that move."""
    revert = _git_output(repo_root, "rev-parse", "--verify", f"{revert}^{{commit}}")
    b = _git_output(repo_root, "rev-parse", "--verify", f"{b}^{{commit}}")
    t = _git_output(repo_root, "rev-parse", "--verify", f"{t}^{{commit}}")
    if not _is_ancestor(repo_root, revert, tip):
        raise BusError(f"--rolled-back {revert[:12]} is not on the tip {tip[:12]}")
    parent = _git_output(repo_root, "rev-parse", "--verify", f"{revert}^1")
    if parent != t and not _is_ancestor(repo_root, t, parent):
        raise BusError(f"--rolled-back {revert[:12]} does not follow the batch tip {t[:12]} (its parent is "
                       f"{parent[:12]})")
    if not _is_ancestor(repo_root, b, t):
        raise BusError(f"--batch-base {b[:12]} is not an ancestor of --batch-tip {t[:12]}")
    for sha in (str(x) for x in (handoff.get("integrated_shas") or []) if x):
        # B and T are resolved commits here, so one strict merge-base each (a failed read raises)
        if not _commit_on(repo_root, sha, t) or _commit_on(repo_root, sha, b):
            raise BusError(f"recorded pick {sha[:12]} is not in the batch {b[:12]}..{t[:12]}")
    if b == t:
        raise BusError(f"the batch {b[:12]}..{t[:12]} is empty")
    if parent == t:
        # R's parent is T, so R inverts the batch exactly when R and B hold the same bytes and modes on every
        # non-generated path (main's post-commit hook rewrites the generated ones in every commit).
        same = subprocess.run(["git", "-C", str(repo_root), "diff", "--quiet", "--no-renames", b, revert,
                               *_generated_pathspec(repo_root)], capture_output=True, timeout=30)
        if same.returncode != 0:
            raise BusError(f"--rolled-back {revert[:12]} is not the whole batch {b[:12]}..{t[:12]} inverted")
        return revert, b, t
    # A rollback built on a newer tip (a runner pushed after the batch): R inverts the batch when its own change
    # is the batch's change reversed, patch for patch and mode for mode, on the non-generated paths. A runner
    # edit to the same lines would have made the revert conflict, so it never reaches here. An integrator commit
    # between T and R means the batch really ended later, so a T given earlier than that is refused.
    between = _git_output(repo_root, "log", "--format=%s", f"{t}..{parent}").splitlines()
    if any(s.startswith("integrator: ") for s in between):
        raise BusError(f"--rolled-back {revert[:12]} does not directly follow the batch tip {t[:12]}: an "
                       "integrator commit sits between them, so the batch ends later")
    if not _inverse_applies_as(repo_root, b, t, parent, revert):
        raise BusError(f"--rolled-back {revert[:12]} is not the whole batch {b[:12]}..{t[:12]} inverted on "
                       f"{parent[:12]}")
    return revert, b, t


def _track_entries_at(repo_root: Path, rev: str, timeout: float | None = None) -> dict[str, tuple[str, str, str]]:
    """Direct-child plan track entries (`todo/<name>-plan.md`, excluding `todo/implementation-plan.md`) in REV,
    mapped as `rel -> (mode, obj_type, sha)` in one non-recursive NUL-delimited binary `ls-tree -z` call."""
    out = subprocess.run(
        ["git", "-C", str(repo_root), "ls-tree", "-z", rev, "--", "todo/"],
        capture_output=True, timeout=_git_timeout() if timeout is None else timeout, check=True,
    ).stdout.split(b"\0")
    entries: dict[str, tuple[str, str, str]] = {}
    for raw in out:
        if b"\t" not in raw:
            continue
        meta_b, path_b = raw.split(b"\t", 1)
        path = os.fsdecode(path_b)
        if path.count("/") == 1 and path.startswith("todo/") and path.endswith("-plan.md") and path != "todo/implementation-plan.md":
            parts = meta_b.decode("ascii").split()
            if len(parts) >= 3:
                entries[path] = (parts[0], parts[1], parts[2])
    return entries


def _tracks_at(repo_root: Path, rev: str, timeout: float | None = None) -> set[str]:
    """Direct-child plan track files (`todo/<name>-plan.md`, excluding `todo/implementation-plan.md`) in REV."""
    return set(_track_entries_at(repo_root, rev, timeout=timeout))


@functools.lru_cache(maxsize=1)
def _load_format_md_tables():
    """scripts/format-md-tables.py by path: its fence-aware table scanner and escaped-cell parser are the exact ones
    `todo-plan.py --sync` formats track tables with."""
    spec = importlib.util.spec_from_file_location("format_md_tables_bus", HERE / "format-md-tables.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _ls_tree_entry(repo_root: Path, rev: str, rel: str, timeout: float | None = None) -> tuple[str, str] | None:
    """Return (mode, obj_type) for REL in REV, or None if absent."""
    out = subprocess.run(
        ["git", "-C", str(repo_root), "ls-tree", rev, "--", rel],
        capture_output=True, text=True, timeout=_git_timeout() if timeout is None else timeout, check=True,
    ).stdout.strip()
    if not out:
        return None
    parts = out.split(None, 3)
    return (parts[0], parts[1]) if len(parts) >= 2 else None


_ALIGN_CANON = {"center": ":-:", "left": ":-", "right": "-:", "default": "-"}


def _normalize_track_for_proof(text: str) -> str:
    """Normalize only planner-synchronized content in a plan track file using the owning parsers
    (`scripts/todo-plan.py` and `scripts/format-md-tables.py`) with LF-only line boundaries (matching both
    parsers while preserving original CRLF/LF and final-newline bytes):
    - inside real, non-fenced tables containing at least one `todo-plan.ROW_RE` row: strip formatter column-width
      padding on the header/separator (preserving escaped `\\|` pipes, authored header text, and alignment colons)
      and normalize `ROW_RE` cells into valid `todo-plan.py` row syntax;
    - outside tables on unmasked lines: normalize standalone `todo-plan.ROW_RE` rows;
    - on the final non-empty line outside tables: normalize `todo-plan.TRACK_END_RE` to `<!-- track: end -->`.
    Every other line (prose, fences, non-track tables, exact line endings) is preserved byte-for-byte."""
    raw_lines = re.findall(r"[^\n]*\n|[^\n]+", text)
    if not raw_lines:
        return text
    lines: list[str] = []
    eols: list[str] = []
    for raw in raw_lines:
        if raw.endswith("\r\n"):
            lines.append(raw[:-2])
            eols.append("\r\n")
        elif raw.endswith("\n"):
            lines.append(raw[:-1])
            eols.append("\n")
        else:
            lines.append(raw)
            eols.append("")
    tp = _load_todo_plan()
    fmt = _load_format_md_tables()
    try:
        masked = fmt._fence_mask(lines)
        tables = fmt._find_tables(lines)
    except fmt.MaskUnavailable:
        return text
    out = list(raw_lines)
    in_table: set[int] = set()

    def _norm_row(idx: int, m: re.Match[str], three_col: bool) -> str:
        row_indent = re.match(r"[ \t]*", lines[idx]).group(0)
        if three_col:
            return f"{row_indent}| [ ] | `{m.group('ref')}` |  |{eols[idx]}"
        return f"{row_indent}| [ ] | `{m.group('ref')}` |  | none | 0 |{eols[idx]}"

    for start, end in tables:
        if not any(tp.ROW_RE.match(lines[k]) for k in range(start + 2, end)):
            continue
        in_table.update(range(start, end))
        indent = re.match(r"[ \t]*", lines[start]).group(0)
        head_cells = fmt._split_row(lines[start])
        sep_cells = fmt._split_row(lines[start + 1])
        out[start] = f"{indent}| " + " | ".join(fmt._reescape(c) for c in head_cells) + f" |{eols[start]}"
        out[start + 1] = f"{indent}| " + " | ".join(_ALIGN_CANON[fmt._alignment(c)] for c in sep_cells) + f" |{eols[start + 1]}"
        three_col = len(head_cells) == 3
        for k in range(start + 2, end):
            m = tp.ROW_RE.match(lines[k])
            if m:
                out[k] = _norm_row(k, m, three_col)
    for i, line in enumerate(lines):
        if i in in_table:
            continue
        m = tp.ROW_RE.match(line)
        if m:
            out[i] = _norm_row(i, m, m.group("needs") is None)
    # Because fmt._fence_mask(lines) already refused any unclosed fence, the final non-empty line cannot lie inside a
    # fenced code block; only that trailing planner certification mark is normalized.
    for i in range(len(lines) - 1, -1, -1):
        if lines[i].strip():
            if i not in in_table and tp.TRACK_END_RE.match(lines[i]):
                out[i] = f"<!-- track: end -->{eols[i]}"
            break
    return "".join(out)


def _rollback_pathspec(repo_root: Path, b: str, t: str, parent: str, timeout: float | None = None) -> list[str]:
    """Pathspec for inverting batch b..t onto parent: excludes generated paths plus any todo/*-plan.md track
    deleted after t before parent, while preserving all surviving tracks and tracks deleted by the batch."""
    spec = list(_generated_pathspec(repo_root))
    deleted_after = sorted(_tracks_at(repo_root, t, timeout=timeout) - _tracks_at(repo_root, parent, timeout=timeout))
    if deleted_after:
        if not spec:
            spec = ["--", "."]
        spec.extend(f":(exclude,literal){p}" for p in deleted_after)
    return spec


def _apply_inverse_tree(
    repo_root: Path,
    b: str,
    t: str,
    parent: str,
    spec: list[str],
    *,
    timeout: float | None = None,
) -> str | None:
    """Apply the reverse diff `t..b` on SPEC onto PARENT in a temporary index and return the resulting tree SHA,
    or None if it does not apply cleanly. When raw `git apply` fails only on a surviving plan track's sha256 footer
    (e.g. a later commit updated another row in the same track), falls back to non-track apply plus footer-normalized
    3-way `git merge-file` on surviving tracks. Caps every operation against a single monotonic deadline."""
    budget = _git_timeout() if timeout is None else timeout
    deadline = time.monotonic() + max(1.0, float(budget))

    def _rem() -> float:
        left = deadline - time.monotonic()
        if left <= 0:
            raise subprocess.TimeoutExpired(["git", "rollback-inverse"], budget)
        return left

    fd, index = tempfile.mkstemp(prefix="rollback-inverse-index-")
    os.close(fd)
    env = dict(os.environ, GIT_INDEX_FILE=index)
    try:
        diff = subprocess.run(
            ["git", "-C", str(repo_root), "diff", "--binary", "--full-index", "--no-renames", t, b, *spec],
            capture_output=True, timeout=_rem(), check=True,
        ).stdout
        subprocess.run(
            ["git", "-C", str(repo_root), "read-tree", parent],
            env=env, capture_output=True, timeout=_rem(), check=True,
        )
        if not diff:
            return subprocess.run(
                ["git", "-C", str(repo_root), "write-tree"],
                env=env, capture_output=True, timeout=_rem(), check=True,
            ).stdout.decode().strip()
        applied = subprocess.run(
            ["git", "-C", str(repo_root), "apply", "--cached", "--3way"],
            input=diff, env=env, capture_output=True, timeout=_rem(),
        )
        diff = None
        if applied.returncode == 0:
            return subprocess.run(
                ["git", "-C", str(repo_root), "write-tree"],
                env=env, capture_output=True, timeout=_rem(), check=True,
            ).stdout.decode().strip()

        b_entries = _track_entries_at(repo_root, b, timeout=_rem())
        t_entries = _track_entries_at(repo_root, t, timeout=_rem())
        p_entries = _track_entries_at(repo_root, parent, timeout=_rem())
        changed_surviving = sorted(
            rel for rel in (set(b_entries) & set(t_entries) & set(p_entries))
            if t_entries[rel] != b_entries[rel]
        )
        if not changed_surviving:
            return None
        non_track_spec = list(spec) or ["--", "."]
        non_track_spec.extend(f":(exclude,literal){p}" for p in changed_surviving)
        non_track_diff = subprocess.run(
            ["git", "-C", str(repo_root), "diff", "--binary", "--full-index", "--no-renames", t, b, *non_track_spec],
            capture_output=True, timeout=_rem(), check=True,
        ).stdout
        subprocess.run(
            ["git", "-C", str(repo_root), "read-tree", parent],
            env=env, capture_output=True, timeout=_rem(), check=True,
        )
        if non_track_diff:
            nt_applied = subprocess.run(
                ["git", "-C", str(repo_root), "apply", "--cached", "--3way"],
                input=non_track_diff, env=env, capture_output=True, timeout=_rem(),
            )
            non_track_diff = None
            if nt_applied.returncode != 0:
                return None

        with tempfile.TemporaryDirectory(prefix="rollback-track-merge-") as tmp:
            tdir = Path(tmp)
            for rel in changed_surviving:
                e_parent = p_entries[rel]
                e_t = t_entries[rel]
                e_b = b_entries[rel]
                if e_parent[1] != "blob" or e_t[1] != "blob" or e_b[1] != "blob":
                    return None
                if e_t[0] == e_b[0]:
                    mode = e_parent[0]
                elif e_parent[0] == e_t[0] or e_parent[0] == e_b[0]:
                    mode = e_b[0]
                else:
                    return None
                if e_t[2] == e_b[2]:
                    # Mode-only change on this track; keep parent's blob with resolved mode.
                    subprocess.run(
                        ["git", "-C", str(repo_root), "update-index", "--add", "--cacheinfo", f"{mode},{e_parent[2]},{rel}"],
                        env=env, capture_output=True, timeout=_rem(), check=True,
                    )
                    continue
                p_txt = subprocess.run(
                    ["git", "-C", str(repo_root), "cat-file", "blob", e_parent[2]],
                    capture_output=True, timeout=_rem(), check=True,
                ).stdout.decode("utf-8", errors="surrogateescape")
                t_txt = subprocess.run(
                    ["git", "-C", str(repo_root), "cat-file", "blob", e_t[2]],
                    capture_output=True, timeout=_rem(), check=True,
                ).stdout.decode("utf-8", errors="surrogateescape")
                b_txt = subprocess.run(
                    ["git", "-C", str(repo_root), "cat-file", "blob", e_b[2]],
                    capture_output=True, timeout=_rem(), check=True,
                ).stdout.decode("utf-8", errors="surrogateescape")
                f_cur = tdir / "cur"
                f_base = tdir / "base"
                f_oth = tdir / "oth"
                f_cur.write_bytes(_normalize_track_for_proof(p_txt).encode("utf-8", errors="surrogateescape"))
                f_base.write_bytes(_normalize_track_for_proof(t_txt).encode("utf-8", errors="surrogateescape"))
                f_oth.write_bytes(_normalize_track_for_proof(b_txt).encode("utf-8", errors="surrogateescape"))
                merged = subprocess.run(
                    ["git", "merge-file", "-p", str(f_cur), str(f_base), str(f_oth)],
                    capture_output=True, timeout=_rem(),
                )
                if merged.returncode != 0:
                    return None
                blob = subprocess.run(
                    ["git", "-C", str(repo_root), "hash-object", "-w", "--stdin"],
                    input=merged.stdout, capture_output=True, timeout=_rem(), check=True,
                ).stdout.decode().strip()
                subprocess.run(
                    ["git", "-C", str(repo_root), "update-index", "--add", "--cacheinfo", f"{mode},{blob},{rel}"],
                    env=env, capture_output=True, timeout=_rem(), check=True,
                )
        return subprocess.run(
            ["git", "-C", str(repo_root), "write-tree"],
            env=env, capture_output=True, timeout=_rem(), check=True,
        ).stdout.decode().strip()
    finally:
        Path(index).unlink(missing_ok=True)


def _inverse_applies_as(repo_root: Path, b: str, t: str, parent: str, revert: str) -> bool:
    """Whether the batch b..t reversed, applied to R's parent in an index of its own, gives R's tree on every
    non-generated path (with plan tracks verified for mode, authored structure, order, prose, section IDs, and line
    endings while tolerating deterministic planner cell/hash regeneration). BusError when git cannot answer; False when
    the reverse does not apply or the trees differ."""
    spec = _rollback_pathspec(repo_root, b, t, parent)
    try:
        tree = _apply_inverse_tree(repo_root, b, t, parent, spec)
        if tree is None:
            return False
        tree_entries = _track_entries_at(repo_root, tree)
        rev_entries = _track_entries_at(repo_root, revert)
        all_tracks = sorted(set(tree_entries) | set(rev_entries))
        non_track_spec = list(spec)
        if all_tracks:
            if not non_track_spec:
                non_track_spec = ["--", "."]
            non_track_spec.extend(f":(exclude,literal){p}" for p in all_tracks)
        same = subprocess.run(["git", "-C", str(repo_root), "diff", "--quiet", "--no-renames", tree, revert, *non_track_spec],
                              capture_output=True, timeout=_git_timeout())
        if same.returncode not in (0, 1):
            raise BusError(f"cannot compare the rollback {revert[:12]}: {same.stderr.decode()[-200:]}")
        if same.returncode != 0:
            return False
        if set(tree_entries) != set(rev_entries):
            return False
        for rel in all_tracks:
            m1, ty1, sha1 = tree_entries[rel]
            m2, ty2, sha2 = rev_entries[rel]
            if (m1, ty1) != (m2, ty2):
                return False
            if sha1 == sha2:
                continue
            b1 = subprocess.run(["git", "-C", str(repo_root), "cat-file", "blob", sha1],
                                capture_output=True, timeout=_git_timeout(), check=True).stdout.decode("utf-8", errors="surrogateescape")
            b2 = subprocess.run(["git", "-C", str(repo_root), "cat-file", "blob", sha2],
                                capture_output=True, timeout=_git_timeout(), check=True).stdout.decode("utf-8", errors="surrogateescape")
            if _normalize_track_for_proof(b1) != _normalize_track_for_proof(b2):
                return False
        return True
    except (subprocess.SubprocessError, OSError) as exc:
        raise BusError(f"cannot prove the rollback {revert[:12]}: {exc}") from None


def cmd_integrate_reject(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    main_branch = lane_map["lanes"][lanes.MAIN].get("branch", "main")
    pinned = getattr(args, "main_ref", None)
    main_ref = pinned or f"refs/heads/{main_branch}"
    rolled_back = getattr(args, "rolled_back", None)
    if rolled_back and not (getattr(args, "batch_base", None) and getattr(args, "batch_tip", None)
                            and getattr(args, "attempt", None)):
        raise BusError("--rolled-back needs --batch-base, --batch-tip and --attempt")
    wt = _terminal_tree(repo_root, args)
    with lanes.bus_lock():
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_archived(handoff, args.handoff_id, getattr(args, "attempt", None))
        _refuse_pending_requeue(handoff, args.handoff_id)
        _bind_terminal(handoff, args.handoff_id, getattr(args, "attempt", None), wt)
        claims_data = _load_claims()
        claims = claims_data["claims"]
        key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
        claim = claims.get(key)
        interrupted_reject = (
            handoff.get("state") == "rejected"
            and claim is not None
            and claim.get("handoff_id") == args.handoff_id
            and (
                claim.get("owner") != handoff["lane"]
                or claim.get("state") != "fix-requested"
                or handoff.get("notified_at") is None
            )
        )
        if handoff.get("state") not in ("integrating", "ready", "rolling-back") and not interrupted_reject:
            raise BusError(f"handoff {args.handoff_id} is {handoff.get('state')!r}, cannot reject")
        if claim is not None and claim.get("handoff_id") not in (None, args.handoff_id):
            raise BusError(f"handoff {args.handoff_id} is superseded by {claim.get('handoff_id')!r}")
        if rolled_back and not interrupted_reject:
            if handoff.get("state") not in ("integrating", "rolling-back"):
                raise BusError(f"handoff {args.handoff_id} is {handoff.get('state')!r}: a rollback proof belongs "
                               "to the integrating attempt it rolled back")
            if handoff.get("attempt") != args.attempt:
                raise BusStaleAttempt(f"handoff {args.handoff_id} is on attempt {handoff.get('attempt')!r}, not "
                                      f"{args.attempt!r}")
            if not handoff.get("integrated_shas"):
                raise BusError(f"attempt {args.attempt!r} of handoff {args.handoff_id} recorded no picks: there "
                               "is no batch of it to prove rolled back")
        if interrupted_reject:                 # finishing a stored rejection: its own stage and reason
            stage = (handoff.get("reject_stage") or args.stage or "").strip()
            reason = (handoff.get("reject_reason") or args.reason or "").strip()
        else:
            stage = (args.stage or handoff.get("reject_stage") or "").strip()
            reason = (args.reason or handoff.get("reject_reason") or "").strip()
        if not stage or not reason:
            raise BusError("integrate-reject requires non-empty --stage and --reason")
        handoff_snapshot = json.loads(json.dumps(handoff))
        claim_snapshot = json.loads(json.dumps(claim)) if claim is not None else None
        claim_owner_snapshot = claim.get("owner") if claim is not None else None
        need_git_check = (
            not interrupted_reject
            and handoff.get("state") in ("integrating", "rolling-back")
        )

    scanned_tip = ""
    decision_tip = ""
    canonical_ref: str | None = pinned
    binding: _CheckoutBinding | None = None
    with _stale_first(args.handoff_id, getattr(args, "attempt", None), handoff_snapshot):
        if not interrupted_reject:
            binding = _bind_checkout(repo_root)
        if need_git_check:
            int_shas = [str(s) for s in (handoff_snapshot.get("integrated_shas") or []) if s]
            scanned_tip, canonical_ref = _main_tip(binding, lane_map, pinned)
            reverted_at, batch_base, batch_tip = (
                _rollback_proof(repo_root, handoff_snapshot, scanned_tip, rolled_back, args.batch_base, args.batch_tip)
                if rolled_back else (None, "", ""))
            # The attempt began at B and the proof settles B..R: only commits after R are left to discover, and
            # with R at the tip there is nothing to discover or replay.
            pre = str(handoff_snapshot.get("pre_integration_main_sha") or "")
            from_base = bool(reverted_at) and bool(pre) and (
                pre in (batch_base, batch_tip)                # the proof already placed B under T
                or (_is_ancestor(repo_root, batch_base, pre)
                    and _is_ancestor(repo_root, pre, batch_tip)))   # a later member begins inside the batch
            exact = from_base and scanned_tip == reverted_at
            # A batch path changed after R makes every recorded pick live: refuse before any discovery.
            # (checked here once; the per-pick scan below reuses the answer)
            if reverted_at and int_shas and scanned_tip != reverted_at and _batch_paths_changed_since(
                    repo_root, batch_base, batch_tip, reverted_at, scanned_tip,
                    set(lane_map.get("generated") or []), int_shas):
                raise BusError(
                    f"integrated commit(s) {[s[:12] for s in int_shas]} still remain un-reverted on main "
                    f"({scanned_tip[:12]}): a batch path changed after the rollback; run integrate-rollback-begin and "
                    "revert integrated_shas before integrate-reject"
                )
            uncertain_shas: list[str] = []
            discovered = [] if exact else _matching_handoff_commits_on_tip(
                repo_root, handoff_snapshot, scanned_tip, lane_map=lane_map,
                since=reverted_at if from_base else None, uncertain_out=uncertain_shas,
            )
            prot_shas = [c for c in _protected_commits_of(handoff_snapshot) if _commit_on(repo_root, c, scanned_tip)]
            tracked_shas = list(dict.fromkeys([*int_shas, *prot_shas, *discovered]))
            if tracked_shas and not (exact and set(prot_shas) <= set(int_shas)):
                live_shas = _unreverted_commits_on_tip(
                    repo_root, tracked_shas, scanned_tip,
                    range_start=str(handoff_snapshot.get("pre_integration_main_sha") or tracked_shas[0]),
                    reverted_at=reverted_at,
                    batch=(batch_base, batch_tip) if reverted_at else None,
                    generated=set(lane_map.get("generated") or []),
                    proven=set(int_shas) if reverted_at else None,
                    batch_live=False if reverted_at and int_shas else None,
                )
                if live_shas:
                    raise BusError(
                        f"integrated commit(s) {[s[:12] for s in live_shas]} still remain un-reverted on main "
                        f"({scanned_tip[:12]}); "
                        "run integrate-rollback-begin and revert integrated_shas before integrate-reject"
                    )
            if uncertain_shas:
                # Uncertain (over-budget) commits are allowed to pass rejection once every non-generated path
                # they touched is back to its pre-integration entry on scanned_tip (bounded exact-object proof).
                gen_set = set(lane_map.get("generated") or [])
                unresolved_live: list[str] = []
                for u_sha in uncertain_shas:
                    u_paths = sorted(p for p in _touched_paths_for_commit(repo_root, u_sha) if p not in gen_set)
                    if not u_paths:
                        continue
                    if not pre or _tree_entries(repo_root, pre, u_paths) != _tree_entries(repo_root, scanned_tip, u_paths):
                        unresolved_live.append(u_sha)
                if unresolved_live:
                    raise BusError(
                        f"over-budget candidate commit(s) {[s[:12] for s in unresolved_live]} still differ from "
                        f"pre-integration main on {scanned_tip[:12]}; revert or verify before integrate-reject"
                    )

    # A rejection straight from `ready` never ran integrate-begin, so it has no pre_integration_main_sha: record
    # the main it was decided on, which the integrator's shadow record compares its observations against.
    if handoff_snapshot.get("state") == "ready" and not interrupted_reject:
        with _stale_first(args.handoff_id, getattr(args, "attempt", None), handoff_snapshot):
            if binding is None:
                binding = _bind_checkout(repo_root)
            decision_tip, canonical_ref = _main_tip(binding, lane_map, pinned)
    with lanes.bus_lock(), contextlib.ExitStack() as held:
        handoffs_data = _load_handoffs()
        handoff = handoffs_data["handoffs"].get(args.handoff_id)
        if not handoff:
            raise BusError(f"unknown handoff {args.handoff_id!r}")
        _refuse_archived(handoff, args.handoff_id, getattr(args, "attempt", None))
        _same_attempt(handoff, handoff_snapshot, args.handoff_id)
        _refuse_pending_requeue(handoff, args.handoff_id)
        claims_data = _load_claims()
        claims = claims_data["claims"]
        key = f"{handoff['todo_file']} {SEC_SIGN}{handoff['section']}"
        claim = claims.get(key)
        if handoff != handoff_snapshot:
            raise BusError(f"handoff {args.handoff_id} changed during reject check (state {handoff_snapshot.get('state')!r} -> {handoff.get('state')!r}); retry")
        if claim != claim_snapshot:
            raise BusError(f"claim {key} changed during reject check (owner {claim_owner_snapshot!r} -> {claim.get('owner') if claim else None!r}); retry")
        if handoff.get("head_sha") != handoff_snapshot.get("head_sha"):
            raise BusError(f"handoff {args.handoff_id} head_sha changed during reject check")
        if claim is not None and claim.get("handoff_id") not in (None, args.handoff_id):
            raise BusError(f"handoff {args.handoff_id} is superseded by {claim.get('handoff_id')!r}")
        decided = scanned_tip or decision_tip   # the batch verdict's tip, or the one a ready rejection records
        if not interrupted_reject:
            if not decided or binding is None:
                raise BusRetry("checkout verification was skipped before rejection; retry")
            # Read under the lock the rejection is written in, after the cheap checks: the decision above was for
            # this tip only, and it is held until the rejection is written.
            tip_now, ref_to_check = _tip_under_lock(binding, lane_map, canonical_ref)
            if tip_now != decided:
                raise BusError(f"{ref_to_check} moved during reject check ({decided[:12]} -> {tip_now[:12]})")
            held.enter_context(_hold_tip(binding, ref_to_check, decided))   # until the rejection is written
        worker = handoff["lane"]
        _, _, protected_workers = _malformed_claim_info(lane_map, claims, handoffs_data.get("handoffs", {}))
        if worker in protected_workers:
            raise BusError(
                f"cannot reject handoff {args.handoff_id} for {worker} while malformed claims obscure ownership; "
                "inspect or repair bus/claims.json"
            )
        has_other_claim = any(
            isinstance(c, dict) and c.get("owner") == worker and c.get("state") != "landed" and k != key
            for k, c in claims.items()
        )
        leased, lease_ok = _resolve_handoff_lease(handoff, claim)
        if not lease_ok:
            raise BusError(f"handoff {args.handoff_id} has damaged leased_paths")
        if claim is None:
            claim = {
                "claim_id": uuid.uuid4().hex[:10],
                "owner": worker,
                "todo_file": handoff["todo_file"],
                "section": handoff["section"],
                "title": key,
                "branch": handoff["branch"],
                "base_sha": handoff["base_sha"],
                "head_sha": handoff["head_sha"],
                **({"leased_paths": list(leased)} if leased is not None else {}),
                "handoff_id": args.handoff_id,
                "claimed_at": _now(),
                "notes": "",
            }
            claims[key] = claim
        claim["owner"] = worker
        claim["state"] = "fix-requested"
        claim.pop("attempt_tree", None)
        if leased is not None:
            claim["leased_paths"] = leased
        claim["handoff_id"] = args.handoff_id
        claim["updated_at"] = _now()
        if handoff.get("state") != "rejected":
            handoff["reject_seq"] = int(handoff.get("reject_seq") or 0) + 1
        elif not handoff.get("reject_seq"):
            handoff["reject_seq"] = 1
        seq = int(handoff["reject_seq"])
        if decision_tip:
            handoff["reject_main_sha"] = decision_tip
        handoff["state"] = "rejected"
        handoff["reject_stage"] = stage
        handoff["reject_reason"] = reason
        handoff["artifact_path"] = (handoff.get("artifact_path") if interrupted_reject   # the stored rejection's own
                                    else (args.artifact or handoff.get("artifact_path"))) or ""
        if leased is not None and "leased_paths" not in handoff:
            handoff["leased_paths"] = list(leased)
        handoff["notified_at"] = None
        handoff["updated_at"] = _now()
        claims_raw = _check_claims_capacity(claims_data)
        _atomic_write_json(_handoffs_path(), handoffs_data)
        _write_claims_checked(claims_data, encoded=claims_raw)
        st, _rec = lanes.read_lane_record(lane_map, worker)
        if st != lanes.OFF and not has_other_claim and leased is not None:
            _sync_worker_record(
                lane_map, worker,
                leased_paths=leased, section=key, todo_file=handoff["todo_file"], status="working",
            )
        _post_message_once(worker, lanes.MAIN, "fix_request", {
            "handoff_id": args.handoff_id,
            "todo_file": handoff["todo_file"],
            "section": handoff["section"],
            "stage": stage,
            "reason": reason,
            "artifact_path": handoff["artifact_path"],
        }, event_id=f"reject:{args.handoff_id}:{seq}")
        handoff["notified_at"] = _now()
        _atomic_write_json(_handoffs_path(), handoffs_data)
    print(json.dumps({"status": "rejected", "handoff": handoff}))
    return 0


def cmd_poll(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    mech = _canonical_message_lane(repo_root, args.lane)
    target_lane = mech or args.lane
    if mech is None:
        _check_lane(lane_map, target_lane)
    if args.ack:
        if target_lane == lanes.MAIN:
            _assert_orchestrator_caller(repo_root, lane_map)
        elif mech is not None:
            _assert_mechanics_caller(repo_root, lane_map)
        else:
            _assert_worker_caller(repo_root, lane_map, target_lane)
    with lanes.bus_lock():
        msgs = _read_messages(target_lane, ack=False)
        claims_data = _load_claims()
        handoffs_data = _load_handoffs()
    out = {
        "lane": target_lane,
        "unread_count": len(msgs),
        "messages": msgs,
        "ready_handoffs": [h for h in handoffs_data["handoffs"].values() if h.get("state") == "ready"]
        if target_lane == lanes.MAIN else [],
        "active_claims": [c for c in claims_data["claims"].values() if c.get("owner") == target_lane],
    }
    out_text = json.dumps(out) + "\n"
    try:
        sys.stdout.write(out_text)
        sys.stdout.flush()
    except BrokenPipeError:
        return 1
    if args.ack and msgs:
        ids = {str(m["id"]) for m in msgs if m.get("id")}
        if ids:
            with lanes.bus_lock():
                _ack_message_ids(target_lane, ids)
    return 0


def cmd_ack(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    mech = _canonical_message_lane(repo_root, args.lane)
    target_lane = mech or args.lane
    if mech is None:
        _check_lane(lane_map, target_lane)
    if target_lane == lanes.MAIN:
        _assert_orchestrator_caller(repo_root, lane_map)
    elif mech is not None:
        _assert_mechanics_caller(repo_root, lane_map)
    else:
        _assert_worker_caller(repo_root, lane_map, target_lane)
    ids = {tok.strip() for tok in (args.ids or "").split(",") if tok.strip()}
    if not ids:
        raise BusError("--ids must contain at least one message id")
    with lanes.bus_lock():
        acked = _ack_message_ids(target_lane, ids)
    print(json.dumps({"lane": target_lane, "acked": acked}))
    return 0


def cmd_hook_inbox(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    mech = _canonical_message_lane(repo_root, args.lane)
    target_lane = mech or args.lane
    if mech is None and target_lane not in lane_map["lanes"]:
        if getattr(args, "json", False):
            print(json.dumps({"text": "", "msg_ids": [], "handoff_ids": []}))
        return 0
    with lanes.bus_lock():
        msgs = _read_messages(target_lane, ack=False)
        claims_data = _load_claims()
        handoffs_data = _load_handoffs()
        eco_data = _load_ecosystem()
    lines: list[str] = []
    rendered_ready_ids: list[str] = []
    if args.lane == lanes.MAIN:
        ready = [h for h in handoffs_data["handoffs"].values() if h.get("state") == "ready"]
        integrating = [h for h in handoffs_data["handoffs"].values() if h.get("state") == "integrating"]
        rolling_back = [h for h in handoffs_data["handoffs"].values() if h.get("state") == "rolling-back"]
        eco_open = [r for r in eco_data["requests"] if r.get("state") == "open"]
        if rolling_back:
            desc = ", ".join(
                f"{h['handoff_id']} ({h['lane']}: shas={','.join((h.get('integrated_shas') or [])[:3]) or 'none'})"
                for h in rolling_back[:5]
            )
            lines.append(f"[lane-bus] {len(rolling_back)} handoff(s) rolling-back (revert integrated_shas and run integrate-reject): {desc}")
        if integrating:
            desc = ", ".join(f"{h['handoff_id']} ({h['lane']}: {h['todo_file']} {SEC_SIGN}{h['section']})" for h in integrating[:5])
            lines.append(f"[lane-bus] {len(integrating)} handoff(s) currently integrating (resume/verify or reject): {desc}")
        if ready:
            rendered_ready = ready[:5]
            rendered_ready_ids = [str(h["handoff_id"]) for h in rendered_ready if h.get("handoff_id")]
            desc = ", ".join(f"{h['handoff_id']} ({h['lane']}: {h['todo_file']} {SEC_SIGN}{h['section']})" for h in rendered_ready)
            lines.append(f"[lane-bus] {len(ready)} handoff(s) ready for integration: {desc}")
        if eco_open:
            blocking = [r for r in eco_open if r.get("blocking")]
            if blocking:
                bdesc = ", ".join(f"{r['id']} ({r['from_lane']}->{r['target']}: {r['summary'][:60]})" for r in blocking[:3])
                lines.append(f"[lane-bus] BLOCKING ecosystem request(s) for main: {bdesc}")
            else:
                lines.append(f"[lane-bus] {len(eco_open)} open ecosystem request(s) via `python3 scripts/lane_bus.py ecosystem-list`")
        if msgs:
            lines.append(f"[lane-bus] {len(msgs)} unread direct message(s) for main (`python3 scripts/lane_bus.py poll main --ack`)")
    else:
        mine = [c for c in claims_data["claims"].values() if isinstance(c, dict) and c.get("owner") == args.lane and c.get("state") != "landed"]
        if mine:
            c = mine[0]
            eff_lp = _effective_claim_lease(lane_map, args.lane, c)
            lines.append(f"[lane-bus] {args.lane} active lease ({c['state']}): {c['todo_file']} {SEC_SIGN}{c['section']} paths={eff_lp}")
        pending_reset = _pending_worker_reset(repo_root, lane_map, args.lane, handoffs_data)
        if pending_reset:
            lines.append(
                f"[lane-bus] {args.lane} pending reset onto landed main {pending_reset['main_sha'][:12]} "
                f"(verify clean HEAD == {pending_reset['head_sha'][:12]} then git reset --hard {pending_reset['main_sha']})"
            )
        if msgs:
            kinds = ", ".join(f"{m['kind']} from {m['from']}" for m in msgs[:4])
            lines.append(f"[lane-bus] {len(msgs)} unread message(s) for {args.lane} ({kinds}); read with `python3 scripts/lane_bus.py poll {args.lane} --ack`")
    text = "\n".join(lines)
    if getattr(args, "json", False):
        print(json.dumps({
            "text": text,
            "msg_ids": [str(m["id"]) for m in msgs if m.get("id")],
            "handoff_ids": rendered_ready_ids,
        }))
    elif text:
        print(text)
    return 0


def cmd_ecosystem_list(args: argparse.Namespace, _repo_root: Path) -> int:
    with lanes.bus_lock():
        eco = _load_ecosystem()
    open_reqs = [r for r in eco["requests"] if r.get("state") == "open"]
    print(json.dumps({"open": open_reqs, "all": eco["requests"]}))
    return 0


def cmd_ecosystem_request(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _check_lane(lane_map, args.lane)
    if args.lane == lanes.MAIN:
        _assert_orchestrator_caller(repo_root, lane_map)
    else:
        _assert_worker_caller(repo_root, lane_map, args.lane)
    target = args.target.strip().lower()
    if target not in ("sdk", "brand", "apps", "heliograph"):
        raise BusError(f"unsupported ecosystem --target {args.target!r} (expected sdk, brand, apps, or heliograph)")
    kind = args.kind.strip().lower()
    if kind not in ("feature", "propose", "asset", "needs", "pull", "bug", "request"):
        raise BusError(f"unsupported ecosystem --kind {args.kind!r}")
    details: dict = {}
    if args.details:
        try:
            parsed = json.loads(args.details)
        except json.JSONDecodeError:
            raise BusError("--details must be a JSON object, such as '{\"why\": \"...\"}'; plain text goes in --summary")
        if not isinstance(parsed, dict):
            raise BusError("--details must be a JSON object")
        details = parsed
    req_id = (getattr(args, "request_id", None) or "").strip() or None
    with lanes.bus_lock():
        eco = _load_ecosystem()
        entry = None
        details_canon = json.dumps(details, sort_keys=True, separators=(",", ":"))
        for r in eco["requests"]:
            same_payload = (
                r.get("from_lane") == args.lane
                and r.get("target") == target
                and r.get("kind") == kind
                and r.get("summary") == args.summary
                and bool(r.get("blocking")) == bool(args.blocking)
                and json.dumps(r.get("details") or {}, sort_keys=True, separators=(",", ":")) == details_canon
            )
            if req_id and r.get("id") == req_id:
                if not same_payload:
                    raise BusError(f"conflicting ecosystem request id {req_id!r}")
                entry = r
                break
            if not req_id and r.get("state") == "open" and same_payload:
                entry = r
                break
        if entry is None:
            eid = req_id or uuid.uuid4().hex[:10]
            entry = {
                "id": eid,
                "from_lane": args.lane,
                "handoff_id": None,
                "target": target,
                "kind": kind,
                "summary": args.summary,
                "details": details,
                "blocking": bool(args.blocking),
                "state": "open",
                "created_at": _now(),
                "handled_at": None,
                "resolution": None,
            }
            eco["requests"].append(entry)
            _atomic_write_json(_ecosystem_path(), eco)
        eid = entry["id"]
        _post_message_once(lanes.MAIN, args.lane, "ecosystem_request", {
            "id": eid,
            "target": entry.get("target", target),
            "kind": entry.get("kind", kind),
            "blocking": bool(entry.get("blocking", args.blocking)),
            "summary": entry.get("summary", args.summary),
            "details": entry.get("details", details),
        }, event_id=f"eco-request:{eid}")
    print(json.dumps({"status": "requested", "request": entry}))
    return 0


def cmd_ecosystem_resolve(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    _assert_orchestrator_caller(repo_root, lane_map)
    with lanes.bus_lock():
        eco = _load_ecosystem()
        found = None
        for r in eco["requests"]:
            if r.get("id") == args.req_id:
                found = r
                break
        if not found:
            raise BusError(f"unknown ecosystem request {args.req_id!r}")
        if found.get("state") == "handled" and found.get("resolution") != args.resolution:
            raise BusError(f"ecosystem request {args.req_id!r} already resolved with different resolution")
        found["state"] = "handled"
        found["handled_at"] = found.get("handled_at") or _now()
        found["resolution"] = args.resolution
        found["notified_at"] = None
        _atomic_write_json(_ecosystem_path(), eco)
        from_lane = found.get("from_lane")
        if isinstance(from_lane, str) and from_lane in lane_map["lanes"] and from_lane != lanes.MAIN:
            _post_message_once(from_lane, lanes.MAIN, "ecosystem_resolved", {
                "id": args.req_id,
                "target": found.get("target"),
                "kind": found.get("kind"),
                "summary": found.get("summary"),
                "resolution": args.resolution,
            }, event_id=f"eco-resolved:{args.req_id}")
        found["notified_at"] = _now()
        _atomic_write_json(_ecosystem_path(), eco)
    print(json.dumps({"status": "handled", "request": found}))
    return 0


def cmd_message(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    src = lanes.MAIN if args.from_lane == "orchestrator" else args.from_lane
    src_mech = _canonical_message_lane(repo_root, src)
    if src == "operator":
        _assert_orchestrator_caller(repo_root, lane_map)
    elif src == lanes.MAIN:
        _assert_orchestrator_caller(repo_root, lane_map)
    elif src_mech is not None:
        src = src_mech
        _assert_mechanics_caller(repo_root, lane_map)
    else:
        _check_lane(lane_map, src)
        _assert_worker_caller(repo_root, lane_map, src)
    raw_to = lanes.MAIN if args.to == "orchestrator" else args.to
    dst_mech = _canonical_message_lane(repo_root, raw_to)
    kind = args.kind.strip().lower()
    if kind not in ("note", "heal", "improve", "optimize", "steer"):
        raise BusError(f"unsupported message --kind {args.kind!r}")
    if src not in (lanes.MAIN, "operator"):
        if kind == "steer":
            raise BusError("only orchestrator (main) or operator may send 'steer' messages")
        if raw_to != lanes.MAIN:
            raise BusError(f"worker lane {src} may only direct bus messages to orchestrator ('main'), not {raw_to!r}")
    details: dict = {}
    if args.details:
        try:
            parsed = json.loads(args.details)
        except json.JSONDecodeError:
            raise BusError("--details must be a JSON object, such as '{\"why\": \"...\"}'; plain text goes in --summary")
        if not isinstance(parsed, dict):
            raise BusError("--details must be a JSON object")
        details = parsed
    if raw_to == "all":
        targets = [ln for ln in sorted(lane_map["lanes"]) if ln != src or src == "operator"]
    elif dst_mech is not None:
        targets = [dst_mech]
    else:
        _check_lane(lane_map, raw_to)
        targets = [raw_to]
    posted: list[dict] = []
    with lanes.bus_lock():
        for dst in targets:
            posted.append(_post_message(dst, src, kind, {"summary": args.summary, "details": details}))
    print(json.dumps({"status": "sent", "messages": posted}))
    return 0


def cmd_release(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    manual_entry = _manual_registry_entry(repo_root, args.lane)
    claim_id_filter = str(getattr(args, "claim_id", "") or "").strip()
    if manual_entry is not None:
        _assert_manual_caller(repo_root, lane_map, args.lane)
        if not args.force and not claim_id_filter:
            raise BusError(
                f"manual release for {args.lane} requires --claim-id <id> "
                "(pass --force only to recover abandoned claims)"
            )
    elif args.lane != lanes.MAIN:
        _assert_worker_caller(repo_root, lane_map, args.lane)
    else:
        _assert_orchestrator_caller(repo_root, lane_map)
    with lanes.bus_lock():
        claims_data = _load_claims()
        claims = claims_data["claims"]
        handoffs_all = _load_handoffs().get("handoffs", {})
        if args.lane in lane_map["lanes"] and args.lane != lanes.MAIN:
            _, _, protected_workers = _malformed_claim_info(lane_map, claims, handoffs_all)
            if args.lane in protected_workers:
                raise BusError(
                    f"cannot release {args.lane} while malformed claims obscure ownership; "
                    "inspect or repair bus/claims.json"
                )
        # Main's claims an integrator attempt holds are the integrator's while it integrates (owner main, its own
        # worktree): releasing main's reservation never touches them, --force included (the integrator handover).
        handoffs = handoffs_all if args.lane == lanes.MAIN else {}
        removed, kept = [], []
        removed_claim_ids: list[str] = []
        for k, c in list(claims.items()):
            if not isinstance(c, dict):
                continue
            if c.get("owner") == args.lane or k == args.lane:
                if claim_id_filter and str(c.get("claim_id") or "") != claim_id_filter:
                    continue
                if _integrator_holds(c, handoffs):
                    kept.append(k)
                    continue
                if c.get("state") in ("ready", "integrating", "rolling-back") and not args.force:
                    raise BusError(f"claim {k} is {c.get('state')}; pass --force or complete integration first")
                removed.append(k)
                removed_claim_ids.append(str(c.get("claim_id") or ""))
                del claims[k]
        if claim_id_filter and not removed:
            raise BusError(
                f"claim {claim_id_filter!r} is not currently owned by {args.lane} "
                "(it may have been reaped or replaced by a newer reservation)"
            )
        clear_worker_wt: Path | None = None
        if removed:
            _atomic_write_json(_claims_path(), claims_data)
            if args.lane != lanes.MAIN and args.lane in lane_map.get("lanes", {}):
                clear_worker_wt = _worktree_path(repo_root, lane_map, args.lane)
        if args.lane in lane_map["lanes"] and args.lane != lanes.MAIN:
            st, _rec = lanes.read_lane_record(lane_map, args.lane)
            if st != lanes.OFF:
                _sync_worker_record(
                    lane_map, args.lane,
                    leased_paths=[], section="", todo_file="", status="idle",
                )
    if clear_worker_wt is not None:
        for cid in removed_claim_ids:
            _clear_worker_auto_protected(clear_worker_wt, cid or None)
    print(json.dumps({"released": removed, **({"kept_for_integrator": kept} if kept else {})}))
    return 0


def cmd_status(args: argparse.Namespace, repo_root: Path) -> int:
    lane_map = _load_map(repo_root)
    with lanes.bus_lock():
        orch_state, orch_rec = _orchestrator_state(lane_map)
        lane_states = lanes.states(lane_map)
        leases = lanes.dynamic_leases(lane_map, lane_states)
        claims_data = _load_claims()
        handoffs_data = _load_handoffs()
        eco_data = _load_ecosystem()
        workers = {}
        for name in sorted(lane_map["lanes"]):
            if name == lanes.MAIN:
                continue
            st, rec = lanes.read_lane_record(lane_map, name)
            unread = len(_read_messages(name, ack=False))
            workers[name] = {
                "state": st,
                "branch": lane_map["lanes"][name].get("branch", ""),
                "affinity": lane_map["lanes"][name].get("affinity", []),
                "pin": lane_map["lanes"][name].get("pin", []),
                "leased_paths": leases.get(name, []),
                "section": (rec or {}).get("section", ""),
                "status": (rec or {}).get("status", "off"),
                "pid": (rec or {}).get("pid"),
                "unread": unread,
            }
        orch_unread = len(_read_messages(lanes.MAIN, ack=False))
    payload = {
        "orchestrator": {"state": orch_state, "record": orch_rec, "unread": orch_unread},
        "workers": workers,
        "claims": claims_data["claims"],
        "handoffs": handoffs_data["handoffs"],
        "open_ecosystem_requests": [r for r in eco_data["requests"] if r.get("state") == "open"],
    }
    if args.json:
        print(json.dumps(payload, indent=2, sort_keys=True))
    else:
        print(f"orchestrator (main): {orch_state} unread={orch_unread}")
        for name, info in workers.items():
            print(f"{name} ({info['branch']}): {info['state']} status={info['status']} section={info['section'] or '-'} unread={info['unread']}")
        ready = [h for h in handoffs_data["handoffs"].values() if h.get("state") == "ready"]
        print(f"claims={len(claims_data['claims'])} ready_handoffs={len(ready)} open_eco={len(payload['open_ecosystem_requests'])}")
        for hid, h in handoffs_data["handoffs"].items():
            if h.get("defer_reason") and h.get("state") not in ("landed", "superseded"):
                where = f" at {h['defer_detail']}" if h.get("defer_detail") else ""
                print(f"deferred to main: {hid} {h.get('todo_file')} {SEC_SIGN}{h.get('section')} "
                      f"({h['defer_reason']}{where})")
    return 0


def cmd_review_admit(args: argparse.Namespace, repo_root: Path) -> int:
    """Exit 3 when the calling tree is a worker lane that has handed this section off (its claim is ready,
    integrating or rolling back): review ownership moved to main with the handoff, and a worker pass now could
    land a verdict behind the chain main imports and stamps. It comes back to the worker with a fix request.
    codex-dispatch.sh asks this under the section's review lock, so no handoff or import can interleave."""
    if not _todo_file_ok(args.todo):
        raise BusError(f"invalid todo path {args.todo!r}: expected canonical repo-relative todo/<...>.md")
    lane_map = _load_map(repo_root)
    # Strict: a lookup that fails (a stalled git call) is an error the dispatcher refuses on, never "no lane".
    cwd = Path.cwd().resolve()
    # One read answers both for the calling tree; the repository's own is read only when it is another tree.
    out = os.fsdecode(lanes._git(cwd, "rev-parse", "--path-format=absolute", "--git-common-dir", "--show-toplevel"))
    parts = out.removesuffix("\n").split("\n")
    if len(parts) != 2:
        raise BusError(f"the calling tree's git directories could not be read ({out!r})")
    common_cwd, toplevel = Path(parts[0]).resolve(), Path(parts[1])
    if toplevel.resolve() != repo_root.resolve():
        common_repo = lanes._rev_path(repo_root, "--path-format=absolute", "--git-common-dir").resolve()
        if common_cwd != common_repo:
            return 0                                # another repository's tree is no lane of this one
    lane = lanes.committer(lane_map, toplevel, common=Path(parts[0]))
    if lane in (None, lanes.MAIN):
        return 0
    key = f"{args.todo} {SEC_SIGN}{int(args.section)}"
    with lanes.bus_lock():
        claim = _load_claims()["claims"].get(key) or {}
        # Only a handed-off claim main has taken needs its handoff, which names the lane that handed it off
        # (main takes the claim at integrate-begin); every other dispatch is answered from the claim alone.
        handed = claim.get("owner") == lane
        if not handed and claim.get("state") in ("ready", "integrating", "rolling-back") and claim.get("handoff_id"):
            handoff = _load_handoffs()["handoffs"].get(str(claim.get("handoff_id"))) or {}
            handed = handoff.get("lane") == lane
    if handed and claim.get("state") in ("ready", "integrating", "rolling-back"):
        print(f"{lane} handed off {key} ({claim.get('state')}): main reviews it now; a fix request returns it")
        return 3
    return 0


def build_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--repo-root", default=argparse.SUPPRESS)

    p = argparse.ArgumentParser(description="Impossible OS direct 4-lane bus and lease manager")
    p.add_argument("--repo-root", default=str(HERE.parent))
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("status", parents=[common])
    s.add_argument("--json", action="store_true")

    b = sub.add_parser("beat", parents=[common])
    b.add_argument("lane")
    b.add_argument("--pid", required=True, type=int)
    b.add_argument("--task", default="")
    b.add_argument("--status", default=None)
    b.add_argument("--branch", default=None)

    cn = sub.add_parser("claim-next", parents=[common])
    cn.add_argument("lane")
    cn.add_argument("--candidates-json", default=None)
    cn.add_argument("--paths", default=None)

    cs = sub.add_parser("claim-section", parents=[common])
    cs.add_argument("lane")
    cs.add_argument("--todo", required=True)
    cs.add_argument("--section", required=True, type=int)
    cs.add_argument("--paths", default=None)

    a = sub.add_parser("assign", parents=[common])
    a.add_argument("lane")
    a.add_argument("--todo", required=True)
    a.add_argument("--section", required=True, type=int)
    a.add_argument("--paths", required=True)
    a.add_argument("--base-sha", default=None)
    a.add_argument("--notes", default="")

    ex = sub.add_parser("expand-lease", parents=[common])
    ex.add_argument("lane")
    ex.add_argument("--paths", required=True)

    ho = sub.add_parser("handoff", parents=[common])
    ho.add_argument("lane")
    ho.add_argument("--base", required=True)
    ho.add_argument("--head", required=True)
    ho.add_argument("--summary", required=True)
    ho.add_argument("--astra-receipts", default="")
    ho.add_argument("--checks", default="")
    ho.add_argument("--ecosystem-request", default="")
    ho.add_argument("--protected-edits", default="")

    po = sub.add_parser("poll", parents=[common])
    po.add_argument("lane")
    po.add_argument("--ack", action="store_true")
    po.add_argument("--json", action="store_true")

    ak = sub.add_parser("ack", parents=[common])
    ak.add_argument("lane")
    ak.add_argument("--ids", required=True)

    hi = sub.add_parser("hook-inbox", parents=[common])
    hi.add_argument("lane")
    hi.add_argument("--json", action="store_true")

    ib = sub.add_parser("integrate-begin", parents=[common])
    ib.add_argument("handoff_id")
    ib.add_argument("--tree", default=None)
    ib.add_argument("--attempt", default=None)
    ib.add_argument("--base", default=None)

    iim = sub.add_parser("integrate-import", parents=[common])
    iim.add_argument("handoff_id")
    iim.add_argument("--tree", default=None)
    iim.add_argument("--attempt", default=None)

    irc = sub.add_parser("integrate-record", parents=[common])
    irc.add_argument("handoff_id")
    irc.add_argument("--shas", required=True)
    irc.add_argument("--adapted", action="store_true")
    irc.add_argument("--tree", default=None)
    irc.add_argument("--attempt", default=None)

    iap = sub.add_parser("integrate-apply-protected", parents=[common])
    iap.add_argument("handoff_id")
    iap.add_argument("--tree", default=None)
    iap.add_argument("--attempt", default=None)
    iap.add_argument("--message", default="")

    irq = sub.add_parser("integrate-requeue", parents=[common])
    irq.add_argument("handoff_id")
    irq.add_argument("--attempt", required=True, help="the attempt this call was made for")
    irq.add_argument("--solo", action="store_true")
    irq.add_argument("--reason", default="")
    irq.add_argument("--rollback", default=None, help="the published rollback this requeue follows")
    irq.add_argument("--main-ref", dest="main_ref", default=None, help="the main ref the caller classed on")
    irq.add_argument("--expect-tip", dest="expect_tip", default=None,
                     help="the tip the caller classed the member on; refused when main moved")

    idf = sub.add_parser("integrate-defer", parents=[common])
    idf.add_argument("handoff_id")
    idf.add_argument("--attempt", required=True, help="the attempt this call was made for")
    idf.add_argument("--kind", required=True, choices=list(DEFER_REASONS))
    idf.add_argument("--reason", required=True)
    idf.add_argument("--detail", default="")

    irb = sub.add_parser("integrate-rollback-begin", parents=[common])
    irb.add_argument("handoff_id")
    irb.add_argument("--stage", required=True)
    irb.add_argument("--reason", required=True)
    irb.add_argument("--artifact", default="")
    irb.add_argument("--tree", default=None, help="the integrator's checkout (with --attempt)")
    irb.add_argument("--attempt", default=None, help="the attempt the rollback undoes")

    idn = sub.add_parser("integrate-done", parents=[common])
    idn.add_argument("handoff_id")
    idn.add_argument("--main-sha", required=True)
    idn.add_argument("--note", default="")
    idn.add_argument("--adapted", action="store_true")
    idn.add_argument("--main-ref", dest="main_ref", default=None)
    idn.add_argument("--tree", default=None, help="the integrator's checkout (with --attempt)")
    idn.add_argument("--attempt", default=None, help="the attempt that landed")

    ir = sub.add_parser("integrate-reject", parents=[common])
    ir.add_argument("handoff_id")
    ir.add_argument("--stage", default="")
    ir.add_argument("--reason", default="")
    ir.add_argument("--artifact", default="")
    ir.add_argument("--main-ref", dest="main_ref", default=None)
    ir.add_argument("--rolled-back", dest="rolled_back", default=None)
    ir.add_argument("--attempt", default=None, help="the attempt rejected (needed with --rolled-back)")
    ir.add_argument("--tree", default=None, help="the integrator's checkout (with --attempt)")
    ir.add_argument("--batch-base", dest="batch_base", default=None)
    ir.add_argument("--batch-tip", dest="batch_tip", default=None)

    el = sub.add_parser("ecosystem-list", parents=[common])
    el.add_argument("--json", action="store_true")

    ereq = sub.add_parser("ecosystem-request", parents=[common])
    ereq.add_argument("lane")
    ereq.add_argument("--target", required=True)
    ereq.add_argument("--kind", default="feature")
    ereq.add_argument("--summary", required=True)
    ereq.add_argument("--details", default="")
    ereq.add_argument("--blocking", action="store_true")
    ereq.add_argument("--request-id", default="")

    er = sub.add_parser("ecosystem-resolve", parents=[common])
    er.add_argument("req_id")
    er.add_argument("--resolution", required=True)

    msg = sub.add_parser("message", parents=[common])
    msg.add_argument("from_lane")
    msg.add_argument("--to", required=True)
    msg.add_argument("--kind", default="note")
    msg.add_argument("--summary", required=True)
    msg.add_argument("--details", default="")

    rel = sub.add_parser("release", parents=[common])
    rel.add_argument("lane")
    rel.add_argument("--claim-id", default="", help="Expected claim_id (required for ordinary manual lane release)")
    rel.add_argument("--force", action="store_true")

    rs = sub.add_parser("reap-stale", parents=[common])
    rs.add_argument("--apply", action="store_true")
    rs.add_argument("--include-main", action="store_true")
    rst = sub.add_parser("release-stopped", parents=[common])
    rst.add_argument("lane")
    ra = sub.add_parser("review-admit", parents=[common])
    ra.add_argument("todo")
    ra.add_argument("section")
    return p


def main(argv: list[str]) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    repo_root = Path(args.repo_root).resolve()
    dispatch = {
        "status": cmd_status,
        "beat": cmd_beat,
        "claim-next": cmd_claim_next,
        "claim-section": cmd_claim_section,
        "assign": cmd_assign,
        "expand-lease": cmd_expand_lease,
        "handoff": cmd_handoff,
        "poll": cmd_poll,
        "ack": cmd_ack,
        "hook-inbox": cmd_hook_inbox,
        "integrate-begin": cmd_integrate_begin,
        "integrate-apply-protected": cmd_integrate_apply_protected,
        "integrate-record": cmd_integrate_record,
        "integrate-import": cmd_integrate_import,
        "integrate-rollback-begin": cmd_integrate_rollback_begin,
        "integrate-done": cmd_integrate_done,
        "integrate-reject": cmd_integrate_reject,
        "integrate-requeue": cmd_integrate_requeue,
        "integrate-defer": cmd_integrate_defer,
        "ecosystem-list": cmd_ecosystem_list,
        "ecosystem-request": cmd_ecosystem_request,
        "ecosystem-resolve": cmd_ecosystem_resolve,
        "message": cmd_message,
        "release": cmd_release,
        "reap-stale": cmd_reap_stale,
        "release-stopped": cmd_release_stopped,
        "review-admit": cmd_review_admit,
    }
    try:
        return dispatch[args.cmd](args, repo_root)
    except (BusError, lanes.LaneError, lanes.BusContention, OSError, ValueError) as exc:
        print(json.dumps({"error": str(exc), "class": type(exc).__name__}), file=sys.stderr)
        return int(getattr(exc, "code", 2))
    except subprocess.TimeoutExpired as exc:      # a git call past the command's deadline: a refusal, not a crash
        print(json.dumps({"error": f"git timed out ({' '.join(map(str, exc.cmd or []))[:120]}); try again",
                          "class": "TimeoutExpired"}), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
