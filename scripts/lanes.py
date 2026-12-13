#!/usr/bin/env python3
"""The lane map and the live lane records: the one reader and writer of both (the lane map and the commit check, in the automation-hardening TODO).

The map is .conclave/lanes.toml. A live extra lane keeps a record at
$XDG_STATE_HOME/impossible-os/lanes/<lane>.json (default ~/.local/state); it is live while the record names it,
its pid exists and its heartbeat is within stale_secs. A record that exists but cannot be read is "damaged": it
reserves the lane's paths against everyone else and gives the lane itself no right to commit.

    python3 scripts/lanes.py beat <lane> --pid P --task T   # write the lane's record (temp file plus rename)
    python3 scripts/lanes.py clear <lane>                   # remove it
    python3 scripts/lanes.py live                           # each extra lane's state: live, off or damaged
    python3 scripts/lanes.py check-staged                   # the commit check (.githooks/pre-commit, prepare-commit-msg)
    python3 scripts/lanes.py check-staged --replay          # a rebase's own commit of a pick

check-staged exits 0 to allow, 1 to refuse, 2 when it cannot judge (a commit is refused for both).
SKIP_LANE_CHECK=1 with a SKIP_LANE_CHECK_REASON allows the commit and prints the reason.
"""
from __future__ import annotations

import bisect
import contextlib
import errno
import fcntl
import hashlib
import json
import math
import os
import posixpath
import re
import secrets
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path

MAIN = "main"
OUTPUTS = ("commits", "reports")
ROLES = ("orchestrator", "worker")
STATUSES = ("idle", "working", "waiting-integration", "integrating")
LANE_KEYS = {"engine", "worktree", "paths", "output", "limits"}
OPTIONAL_LANE_KEYS = {"model", "models", "role", "branch", "affinity", "effort", "helper", "pile", "temporary", "pin"}
MODEL_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")
EFFORTS = ("low", "medium", "high", "xhigh", "max")
TOP_KEYS = {"stale_secs", "generated", "lane", "routing", "helpers"}
# A helper lane's pile is a list of rules over claimable sections (docs/specs/2026-12-02-helper-lanes-design.md):
# "spawned-by:<domain>" (a follow-up section in that todo/ domain), "spawned-by:*" (any follow-up section) and
# "file:<todo path>" (every section of that TODO file).
PILE_RULE_RE = re.compile(r"(?:spawned-by:(?:\*|\d\d-[a-z0-9-]+)|file:todo/\d\d-[a-z0-9-]+/[A-Za-z0-9._-]+\.md)")
# A temporary lane's pin: "phase <N>" names a phase of todo/focus-plan.md, whose rows (and the
# review follow-ups the plan sync files under them) the lane may claim; "todo/<NN-domain>/TODO-<NN>" narrows those
# rows to one TODO file. A pin holds at least one phase, so it can never name rows outside the focus plan.
PIN_PHASE_RE = re.compile(r"phase ([1-9]\d?|0)")      # one spelling per phase: never "phase 03"
PIN_FILE_RE = re.compile(r"todo/\d\d-[a-z0-9-]+/TODO-\d\d")
TEMP_LANE_NAMES = ("lane-11", "lane-12", "lane-13", "lane-14")
MANUAL_LANE_NAMES = ("lane-17", "lane-18", "lane-19")
RESERVED_LANE_NAMES = ("lane-9", "lane-10", *MANUAL_LANE_NAMES)  # numbers of sessions/manual lanes outside the lane map
LIVE, OFF, DAMAGED = "live", "off", "damaged"
GIT_SECS = 10
CHECKOUT_DIRS = (".conclave", "scripts")           # the map and this script live in every checkout
BRANCH_RE = re.compile(r"[A-Za-z0-9._-]+(?:/[A-Za-z0-9._-]+)*")
# Shared ecosystem, cross-repo, and lane-control surfaces owned exclusively by the orchestrator on main.
ORCHESTRATOR_ONLY_PATHS = (
    "todo/imports.json",
    "docs/design/brand-contract.json",
    "docs/design/brand-requests.json",
    "helio.conf",
    ".conclave/lanes.toml",
    ".conclave/reviewers.toml",
    "todo/implementation-plan.md",
    "todo/10-platform-services/TODO-13-program-needs.md",
    "todo/11-apps/TODO-15-imported-programs.md",
)
# Subset of ORCHESTRATOR_ONLY_PATHS whose edits may travel with a worker handoff as a request main applies when it
# integrates (product/import/brand ledgers and TODOs). Control-plane config (.conclave/*, helio.conf, plan) is never
# requestable by a worker.
HANDOFF_PROTECTED_PATHS = (
    "todo/imports.json",
    "docs/design/brand-contract.json",
    "docs/design/brand-requests.json",
    "todo/10-platform-services/TODO-13-program-needs.md",
    "todo/11-apps/TODO-15-imported-programs.md",
)


class LaneError(Exception):
    """The map or the repository cannot be read, so nothing can be judged."""


class MapNotInHead(LaneError):
    """HEAD has no lane map at all (git said the blob is absent), as opposed to a map that cannot be read."""


class GitStalled(LaneError):
    """git did not run to an answer (it timed out or could not start), so nothing about the repository follows
    from it: never read as "absent"."""


def _need(cond, msg):
    if not cond:
        raise LaneError(f".conclave/lanes.toml: {msg}")


def is_orchestrator_only(path: str) -> bool:
    """True when `path` belongs exclusively to the orchestrator on main."""
    return any(_covers(entry, path) for entry in ORCHESTRATOR_ONLY_PATHS)


PROTECTED_EDITS_MAX_BYTES = 1_048_576
PROTECTED_EDITS_MAX_COUNT = 5
PROTECTED_LOCK_TIMEOUT_SECS = 10.0


def is_handoff_protected(path: str) -> bool:
    """True when `path` is an orchestrator-only file whose edits may travel with a worker handoff for main to apply."""
    return path in HANDOFF_PROTECTED_PATHS


def acquire_flock(fd: int, timeout_s: float = PROTECTED_LOCK_TIMEOUT_SECS) -> None:
    """Acquire an exclusive flock on `fd` with a bounded deadline (never blocks indefinitely)."""
    deadline = time.monotonic() + max(0.0, float(timeout_s))
    while True:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return
        except BlockingIOError:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"timed out after {timeout_s:.1f}s waiting for file lock")
            time.sleep(0.01)


def _git_dirs(root: Path, timeout_s: float = 5.0) -> tuple[Path, Path] | None:
    """Return resolved `(git_dir, git_common_dir)` in a single bounded git call, or None on error."""
    try:
        r = subprocess.run(
            ["git", "-C", str(root), "rev-parse", "--git-dir", "--git-common-dir"],
            capture_output=True, text=True, timeout=timeout_s,
        )
    except (subprocess.TimeoutExpired, OSError):
        return None
    if r.returncode != 0:
        return None
    lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
    if len(lines) < 2:
        return None
    gd = Path(lines[0])
    cd = Path(lines[1])
    gd = gd.resolve() if gd.is_absolute() else (root / gd).resolve()
    cd = cd.resolve() if cd.is_absolute() else (root / cd).resolve()
    return (gd, cd)


def worker_git_dir(root: Path) -> Path | None:
    """Return the checkout's own git directory (worktree-local for linked worktrees), or None if not a git repo."""
    dirs = _git_dirs(root)
    return dirs[0] if dirs is not None else None


def _is_linked_worktree(root: Path) -> bool | None:
    """True when `root` is a linked worktree (git-dir != git-common-dir), False for primary checkout, None if unknown."""
    dirs = _git_dirs(root)
    if dirs is None:
        return None
    return dirs[0] != dirs[1]


def worker_protected_auth(
    root: Path,
    protected_path: str,
    *,
    git_dirs: tuple[Path, Path] | None = None,
) -> tuple[str, tuple[str, str, str] | None]:
    """Classify `root`'s authority to write `protected_path`.

    Returns:
      - `("main", None)`: positively confirmed primary checkout (not a linked worktree); direct write is allowed.
      - `("authorized", (lane_name, claim_id, base_sha))`: worker checkout with an active claim whose
        `protected_paths` authorizes `protected_path`; must write a protected-edit request instead of the file.
      - `("unauthorized", None)`: worker checkout, linked worktree, or indeterminate/failed Git discovery on a
        repository checkout; MUST refuse direct writes.
    """
    dirs = git_dirs if git_dirs is not None else _git_dirs(root)
    if dirs is None:
        # Fail closed whenever Git discovery fails on a repository checkout or with GIT_DIR set.
        # Only a genuinely non-git directory (no GIT_DIR, no .git anywhere up the tree, no lanes map) is standalone.
        resolved = root.resolve()
        in_repo = bool(os.environ.get("GIT_DIR")) or (resolved / MAP).exists() or any(
            (p / ".git").exists() for p in (resolved, *resolved.parents)
        )
        return ("unauthorized", None) if in_repo else ("main", None)
    gd, common = dirs
    linked = gd != common
    if common.name != ".git":
        return ("unauthorized", None)
    primary = common.parent
    resolved_root = root.resolve()
    if not linked and resolved_root == primary.resolve():
        return ("main", None)
    wt_root = resolved_root
    if linked:
        # Under .githooks/pre-commit -> scripts/lint.sh, --root is the primary repo while GIT_DIR points to
        # the linked worktree's gitdir; resolve the actual worktree root from <gitdir>/gitdir.
        gd_link_path = gd / "gitdir"
        if not gd_link_path.is_file() or gd_link_path.is_symlink():
            return ("unauthorized", None)
        gd_link = gd_link_path.read_text(encoding="utf-8").strip()
        if not gd_link:
            return ("unauthorized", None)
        wt_root = Path(gd_link).resolve().parent
    map_path = primary / MAP
    if not map_path.is_file():
        return ("unauthorized", None)
    try:
        lane_map = parse_map(map_path.read_text(encoding="utf-8"))
    except Exception:
        return ("unauthorized", None)
    cur = None
    for name, cfg in lane_map.get("lanes", {}).items():
        if name == MAIN:
            continue
        wt = cfg.get("worktree")
        if wt and (primary / wt).resolve() == wt_root:
            cur = name
            break
    if cur is None:
        return ("unauthorized", None)
    # `cur` is a configured worker lane: direct writes are NEVER allowed.
    claims_path = state_dir() / "bus" / "claims.json"
    if not claims_path.is_file() or claims_path.is_symlink():
        return ("unauthorized", None)
    try:
        claims = json.loads(claims_path.read_text(encoding="utf-8")).get("claims") or {}
    except Exception:
        return ("unauthorized", None)
    for claim in claims.values():
        if not isinstance(claim, dict) or claim.get("owner") != cur:
            continue
        if (claim.get("state") in ("claimed", "assigned", "fix-requested", "ready")
                and protected_path in (claim.get("protected_paths") or [])):
            return ("authorized", (cur, str(claim.get("claim_id") or ""), str(claim.get("base_sha") or "")))
    return ("unauthorized", None)


@contextlib.contextmanager
def _protected_edits_lock(req_path: Path, timeout_s: float = PROTECTED_LOCK_TIMEOUT_SECS):
    req_path.parent.mkdir(parents=True, exist_ok=True)
    lock_path = req_path.with_name(f"{req_path.name}.lock")
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        acquire_flock(fd, timeout_s=timeout_s)
        yield
    finally:
        with contextlib.suppress(OSError):
            fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


def read_protected_edits(req_path: Path, *, max_bytes: int = PROTECTED_EDITS_MAX_BYTES) -> list[dict]:
    """Strictly read a protected-edits JSON list with O_NOFOLLOW|O_NONBLOCK and byte-size cap."""
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    try:
        fd = os.open(str(req_path), flags)
    except FileNotFoundError:
        return []
    except OSError as exc:
        raise ValueError(f"protected-edits path {req_path} is not a regular file: {exc}") from exc
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ValueError(f"protected-edits path {req_path} is not a regular file")
        if st.st_size > max_bytes:
            raise ValueError(f"protected-edits file {req_path} exceeds {max_bytes} byte limit")
        with os.fdopen(fd, "rb") as fh:
            fd = -1
            raw = fh.read(max_bytes + 1)
    finally:
        if fd >= 0:
            os.close(fd)
    if len(raw) > max_bytes:
        raise ValueError(f"protected-edits file {req_path} exceeds {max_bytes} byte limit")
    loaded = json.loads(raw.decode("utf-8"))
    if not isinstance(loaded, list) or not all(isinstance(e, dict) for e in loaded):
        raise ValueError(f"protected-edits file {req_path} must be a JSON list of objects")
    return loaded


def update_protected_edits(
    req_path: Path,
    entry: dict,
    *,
    timeout_s: float = PROTECTED_LOCK_TIMEOUT_SECS,
) -> dict | None:
    """Atomically upsert `entry` (keyed by `path`) in `req_path` under a bounded exclusive lock.
    Enforces count and byte-size caps before replacing. Returns the previous entry for `entry['path']`."""
    if req_path.exists() and (req_path.is_symlink() or not req_path.is_file()):
        raise ValueError(f"protected-edits destination {req_path} is not a regular file")
    with _protected_edits_lock(req_path, timeout_s=timeout_s):
        existing = read_protected_edits(req_path)
        previous = next((e for e in existing if e.get("path") == entry.get("path")), None)
        kept = [e for e in existing if e.get("path") != entry.get("path")]
        kept.append(entry)
        if len(kept) > PROTECTED_EDITS_MAX_COUNT:
            raise ValueError(f"protected-edits file {req_path} exceeds {PROTECTED_EDITS_MAX_COUNT} entry limit")
        encoded = (json.dumps(kept, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
        if len(encoded) > PROTECTED_EDITS_MAX_BYTES:
            raise ValueError(f"protected-edits file {req_path} would exceed {PROTECTED_EDITS_MAX_BYTES} byte limit")
        tmp = req_path.with_name(f".{req_path.name}.{os.getpid()}.tmp")
        try:
            tmp.write_bytes(encoded)
            os.replace(tmp, req_path)
        except BaseException:
            tmp.unlink(missing_ok=True)
            raise
        return previous


def restore_protected_edit(
    req_path: Path,
    path_key: str,
    written_entry: dict,
    previous_entry: dict | None,
    *,
    timeout_s: float = PROTECTED_LOCK_TIMEOUT_SECS,
) -> None:
    """Under a bounded exclusive lock, roll back ONLY `path_key` if its current entry still matches `written_entry`,
    preserving any concurrent entries written for other protected paths."""
    if not req_path.exists() or req_path.is_symlink() or not req_path.is_file():
        return
    with _protected_edits_lock(req_path, timeout_s=timeout_s):
        if not req_path.exists():
            return
        existing = read_protected_edits(req_path)
        cur = next((e for e in existing if e.get("path") == path_key), None)
        if cur != written_entry:
            return
        kept = [e for e in existing if e.get("path") != path_key]
        if previous_entry is not None:
            kept.append(previous_entry)
        if kept:
            encoded = (json.dumps(kept, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
            if len(encoded) > PROTECTED_EDITS_MAX_BYTES:
                raise ValueError(f"protected-edits file {req_path} would exceed {PROTECTED_EDITS_MAX_BYTES} byte limit")
            tmp = req_path.with_name(f".{req_path.name}.{os.getpid()}.tmp")
            try:
                tmp.write_bytes(encoded)
                os.replace(tmp, req_path)
            except BaseException:
                tmp.unlink(missing_ok=True)
                raise
        else:
            req_path.unlink(missing_ok=True)


def clear_protected_edits(
    req_path: Path,
    claim_id: str | None = None,
    *,
    timeout_s: float = 2.0,
) -> None:
    """Remove pending protected-edit entries for `claim_id` (or all if None) under a bounded exclusive lock."""
    if not req_path.exists() or req_path.is_symlink() or not req_path.is_file():
        return
    with _protected_edits_lock(req_path, timeout_s=timeout_s):
        if not req_path.exists():
            return
        if not claim_id:
            req_path.unlink(missing_ok=True)
            return
        try:
            items = read_protected_edits(req_path)
        except Exception:
            req_path.unlink(missing_ok=True)
            return
        kept = [e for e in items if e.get("claim_id") not in (None, "", claim_id)]
        if kept:
            tmp = req_path.with_name(f".{req_path.name}.{os.getpid()}.tmp")
            try:
                tmp.write_text(json.dumps(kept, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
                os.replace(tmp, req_path)
            except BaseException:
                tmp.unlink(missing_ok=True)
                raise
        else:
            req_path.unlink(missing_ok=True)


def routed_to_claude(lane_map: dict, path: str) -> str | None:
    """The [routing] claude entry a lease of `path` would hold, in either direction (the path is under the
    entry, or a directory path covers it), or None."""
    prefix = path if path.endswith("/") else path + "/"
    for entry in lane_map.get("claude_paths", ()):
        if _covers(entry, path) or _covers(prefix, entry) or entry == path:
            return entry
    return None


def covers_orchestrator_only(path: str) -> bool:
    """True when `path` hits an orchestrator-only path or is a directory prefix covering one."""
    if is_orchestrator_only(path):
        return True
    prefix = path if path.endswith("/") else path + "/"
    return any(_covers(prefix, protected) for protected in ORCHESTRATOR_ONLY_PATHS)


def _canonical(v) -> bool:
    """A repository path in git's own spelling: relative, `/`-separated, no `.`, `..` or empty component. Git
    reports `user/x.c`, so a map entry spelled `./user/` would match nothing and release its reservation."""
    if not isinstance(v, str) or re.fullmatch(r"[\w.-][\w./-]*", v) is None:    # the characters a path token has
        return False
    parts = v[:-1].split("/") if v.endswith("/") else v.split("/")
    return all(p not in ("", ".", "..") for p in parts)


def _strings(value) -> bool:
    return isinstance(value, list) and all(_canonical(v) for v in value)


MAP = ".conclave/lanes.toml"
MAP_MAX, LINE_MAX, ENTRY_MAX, DEPTH_MAX, NAME_MAX = 128 * 1024, 500, 240, 16, 64     # what keeps reading and judging by it quick
AMENDED = ("COUNT.md", "README.md")                  # .githooks/post-commit


def parse_map(text: str) -> dict:
    """The validated map: {'stale_secs', 'generated', 'lanes': {name: table}, 'index': {paths entry: lane},
    'entries': every paths entry, sorted, 'dirs': each directory they name, 'bare': the lanes with an entry that has no slash}.
    Anything unexpected refuses."""
    _need(len(text.encode(errors="replace")) <= MAP_MAX, f"the map is longer than {MAP_MAX} bytes")
    # A key with thousands of dots takes memory by its square, and is all on one line.
    _need(all(len(line) <= LINE_MAX for line in text.split("\n")), f"the map has a line longer than {LINE_MAX} characters")
    try:
        data = tomllib.loads(text)
    except (tomllib.TOMLDecodeError, RecursionError) as exc:
        raise LaneError(f"{MAP} cannot be read ({type(exc).__name__}: {exc})") from exc
    _need(set(data) <= TOP_KEYS, f"unknown keys {sorted(set(data) - TOP_KEYS)}")
    stale = data.get("stale_secs", 180)
    _need(isinstance(stale, int) and not isinstance(stale, bool) and stale > 0, "stale_secs must be a positive integer")
    generated = data.get("generated", [])
    _need(_strings(generated), "generated must be a list of relative paths")
    _need(not any(p.endswith("/") for p in generated), "generated lists files, one by one, never a directory")
    _need(set(AMENDED) <= set(generated), f"generated must hold {' and '.join(AMENDED)}: post-commit amends them "
          "into every lane's commits")
    # [routing] claude: lifecycle code (lock, liveness, signal, deadline) that only the Claude Orchestrator on
    # main takes; no worker grant may hold it (the smart-mechanics work).
    routing = data.get("routing", {})
    _need(isinstance(routing, dict) and set(routing) <= {"claude"}, "[routing] holds only claude = [paths]")
    claude_paths = routing.get("claude", [])
    _need(_strings(claude_paths) and all(len(p) <= ENTRY_MAX and p.count("/") <= DEPTH_MAX for p in claude_paths),
          "[routing] claude must be a list of relative paths within the path bounds")
    helpers = data.get("helpers", {"max_queue": 3, "min_free_gib": 3})
    _need(isinstance(helpers, dict) and set(helpers) == {"max_queue", "min_free_gib"}
          and all(type(helpers[k]) is int and helpers[k] >= 0 for k in helpers),
          "[helpers] holds max_queue and min_free_gib, both non-negative integers")
    lanes = data.get("lane")
    _need(isinstance(lanes, dict) and MAIN in lanes, "needs a [lane.main] table")
    owned: list[tuple[str, str]] = []
    trees: dict[str, str] = {}
    branches: dict[str, str] = {}
    allowed_keys = LANE_KEYS | OPTIONAL_LANE_KEYS
    for name, lane in lanes.items():
        _need(re.fullmatch(r"[a-z][a-z0-9-]*", name) is not None, f"lane name {name!r} is not lower-case-with-dashes")
        _need(name not in RESERVED_LANE_NAMES, f"{name} is reserved (9 is the watcher's number, 10 the mechanics "
                                               "session) and is no lane in the map")
        _need(len(name) <= NAME_MAX, f"lane name {name[:20]!r}... is longer than {NAME_MAX} characters")
        _need(isinstance(lane, dict) and LANE_KEYS <= set(lane) <= allowed_keys,
              f"[lane.{name}] needs {sorted(LANE_KEYS)} (optional: {sorted(OPTIONAL_LANE_KEYS)})")
        _need(all(isinstance(lane[k], str) and lane[k] for k in ("engine", "worktree")),
              f"[lane.{name}] engine and worktree must be non-empty strings")
        _need("model" in lane or "models" in lane,
              f"[lane.{name}] must set model or models = {{ agy = ..., codex = ... }}")
        if "models" in lane:
            models = lane["models"]
            _need(isinstance(models, dict) and bool(models),
                  f"[lane.{name}] models must be a non-empty table of engine = model")
            for eng, mod in models.items():
                _need(eng in LANE_ENGINES,
                      f"[lane.{name}] models key {eng!r} must be one of {LANE_ENGINES}")
                _need(isinstance(mod, str) and MODEL_RE.fullmatch(mod) is not None,
                      f"[lane.{name}] models.{eng} must be a valid model string")
                why = _engine_model_mismatch(eng, mod)
                _need(why is None, f"[lane.{name}] models.{eng}: {why}")
            _need(lane["engine"] in models,
                  f"[lane.{name}] engine {lane['engine']!r} is missing from models")
            if "model" in lane:
                _need(isinstance(lane["model"], str) and lane["model"] == models[lane["engine"]],
                      f"[lane.{name}] model {lane['model']!r} disagrees with models.{lane['engine']} {models[lane['engine']]!r}")
            lane["model"] = models[lane["engine"]]
        else:
            _need(isinstance(lane["model"], str) and lane["model"],
                  f"[lane.{name}] model must be a non-empty string")
            why = _engine_model_mismatch(lane["engine"], lane["model"])
            _need(why is None, f"[lane.{name}] {why}")
        _need(not os.path.isabs(lane["worktree"]), f"[lane.{name}] worktree must be relative to the primary tree")
        _need("\0" not in lane["worktree"], f"[lane.{name}] worktree must hold no NUL")
        _need(lane["output"] in OUTPUTS, f"[lane.{name}] output must be one of {OUTPUTS}")
        _need(isinstance(lane["limits"], dict), f"[lane.{name}] limits must be a table")
        _need(_strings(lane["paths"]), f"[lane.{name}] paths must be a list of relative paths")
        if "effort" in lane:                        # agy --effort; orchestrator models manage their own
            _need(lane["effort"] in EFFORTS and not _orchestrator_model(lane["model"]),
                  f"[lane.{name}] effort must be one of {EFFORTS}, on a model that is not an orchestrator model")
        if "role" in lane:
            _need(lane["role"] in ROLES, f"[lane.{name}] role must be one of {ROLES}")
            if name == MAIN:
                _need(lane["role"] == "orchestrator", "[lane.main] role must be 'orchestrator'")
        if "branch" in lane:
            br = lane["branch"]
            _need(isinstance(br, str) and br and "\0" not in br and BRANCH_RE.fullmatch(br) is not None
                  and ".." not in br.split("/"),
                  f"[lane.{name}] branch {br!r} is invalid")
            _need(br not in branches, f"[lane.{name}] branch {br!r} is also lane {branches.get(br)}'s")
            branches[br] = name
        if "affinity" in lane:
            _need(_strings(lane["affinity"]), f"[lane.{name}] affinity must be a list of relative paths")
            _need(all(len(p) <= ENTRY_MAX and p.count("/") <= DEPTH_MAX for p in lane["affinity"]),
                  f"[lane.{name}] affinity entries must obey path bounds")
        _need(("helper" in lane) == (name in ("lane-4", "lane-5", "lane-6", "lane-7", "lane-8")),
              f"[lane.{name}] helper = true belongs on lanes 4 to 8 and only there (lanes 1 to 3 build the plan)")
        if "helper" in lane:
            _need(lane["helper"] is True and lane.get("role") == "worker",
                  f"[lane.{name}] helper = true only on a worker lane")
            pile = lane.get("pile")
            _need(isinstance(pile, list) and pile and all(isinstance(r, str) and PILE_RULE_RE.fullmatch(r) for r in pile),
                  f"[lane.{name}] a helper needs a pile of rules (spawned-by:<domain>, spawned-by:*, file:<todo path>)")
        else:
            _need("pile" not in lane, f"[lane.{name}] pile is only for a helper lane")
        _need(("temporary" in lane) == (name in TEMP_LANE_NAMES),
              f"[lane.{name}] temporary = true belongs on lanes 11 to 14 and only there")
        if "temporary" in lane:
            _need(lane["temporary"] is True and lane.get("role") == "worker"
                  and not {"helper", "pile", "affinity"} & set(lane) and lane.get("branch") == f"lane/{name}",
                  f"[lane.{name}] a temporary lane is a worker on branch lane/{name} with temporary = true and no "
                  "helper, pile or affinity")
            pin = lane.get("pin")
            _need(isinstance(pin, list) and all(isinstance(r, str) and (PIN_PHASE_RE.fullmatch(r) or PIN_FILE_RE.fullmatch(r))
                                                for r in pin)
                  and any(PIN_PHASE_RE.fullmatch(r) for r in pin),
                  f"[lane.{name}] a temporary lane needs a pin: one or more \"phase <N>\" and optional "
                  "\"todo/<NN-domain>/TODO-<NN>\" entries")
        else:
            _need("pin" not in lane, f"[lane.{name}] pin is only for a temporary lane")
        if name == MAIN:
            _need(not lane["paths"] and lane["worktree"] == ".",
                  "[lane.main] owns the remainder: paths = [] and worktree = \".\"")
        # The committing lane is found by its worktree, so two lanes in one tree would share permissions.
        tree = os.path.normpath(lane["worktree"])
        _need(tree not in trees, f"[lane.{name}] worktree {lane['worktree']!r} is also lane {trees.get(tree)}'s")
        trees[tree] = name
        for p in lane["paths"]:
            _need(len(p) <= ENTRY_MAX, f"[lane.{name}] path {p[:40]!r}... is longer than {ENTRY_MAX} characters")
            _need(p.count("/") <= DEPTH_MAX, f"[lane.{name}] path {p!r} is more than {DEPTH_MAX} directories deep")
            owned.append((p, name))
    # Two temporary lanes may not pin one row: pins overlap when they share a phase and either names no file or
    # both name one file (a row has one owner, decided by the map, not by which lane happens to be live).
    pins = [(n, lane["pin"]) for n, lane in lanes.items() if "pin" in lane]
    for i, (a, pa) in enumerate(pins):
        for b, pb in pins[i + 1:]:
            fa, fb = {r for r in pa if PIN_FILE_RE.fullmatch(r)}, {r for r in pb if PIN_FILE_RE.fullmatch(r)}
            shared = {int(m.group(1)) for r in pa for m in [PIN_PHASE_RE.fullmatch(r)] if m} & \
                {int(m.group(1)) for r in pb for m in [PIN_PHASE_RE.fullmatch(r)] if m}
            _need(not shared or (fa and fb and not fa & fb),
                  f"[lane.{a}] and [lane.{b}] pin the same rows (phase {', '.join(map(str, sorted(shared)))})")
    # Sorted, whatever a directory prefix holds comes straight after it, so neighbours are the only overlaps.
    owned.sort()
    for (p, name), (q, other) in zip(owned, owned[1:]):
        _need(not _covers(p, q), f"{other} path {q!r} overlaps {name} path {p!r}")
    entries = [p for p, _name in owned]
    named = sorted([*entries, *generated])
    for p in named:
        q = None if p.endswith("/") else next(_under(named, p), None)
        _need(q is None, f"path {p!r} is a file where path {q!r} needs a directory")
    return {"stale_secs": stale, "generated": list(generated), "lanes": lanes, "index": dict(owned), "entries": entries,
            "claude_paths": list(claude_paths), "helpers": dict(helpers),
            "dirs": {p[:m.end()] for p in entries for m in re.finditer("/", p)},
            "bare": {name for p, name in owned if "/" not in p}}


def _under(entries: list[str], path: str):
    """The sorted entries that need a directory at `path`: whatever starts with it and a slash is one run of them."""
    prefix = path + "/"
    at = bisect.bisect_left(entries, prefix)
    while at < len(entries) and entries[at].startswith(prefix):
        yield entries[at]
        at += 1


def _covers(entry: str, path: str) -> bool:
    """A paths entry holds a path: a prefix ending in "/" holds everything under it, anything else is one file."""
    return path.startswith(entry) if entry.endswith("/") else path == entry


def owner(lane_map: dict, path: str) -> str:
    """The lane whose paths hold `path`, else main: one lookup for each directory above it that an entry shares."""
    index = lane_map["index"]
    if path in index:
        return index[path]
    at = path.find("/")
    while at >= 0:
        above = path[:at + 1]
        if above in index:
            return index[above]
        if above not in lane_map["dirs"]:
            return MAIN
        at = path.find("/", at + 1)
    return MAIN


def state_dir() -> Path:
    base = os.environ.get("XDG_STATE_HOME", "")
    if not os.path.isabs(base):                    # the XDG rule: relative is ignored (it would differ per worktree)
        base = os.path.join(os.path.expanduser("~"), ".local", "state")
    return Path(base) / "impossible-os" / "lanes"


def bus_dir() -> Path:
    """Subdirectory holding direct bus state (separate from top-level lane liveness records)."""
    return state_dir() / "bus"


INTEGRATOR_LEASE = "live.json"     # in the integrator's state directory, bus_dir() / "integrator"
INTEGRATOR_GRACE = 900.0           # seconds a lease outlives its owner's last write
INTEGRATOR_SKEW = 60.0             # a lease written later than this past now is malformed, not live for longer


def integrator_lease_path() -> Path:
    return bus_dir() / "integrator" / INTEGRATOR_LEASE


def boot_clock() -> tuple[str, float]:
    """(this boot's id, seconds since it began): an elapsed clock no wall-clock step moves, and the boot it counts
    in, so a lease's age is measured on it while the boot matches (the integrator handover)."""
    try:
        boot = Path("/proc/sys/kernel/random/boot_id").read_text(encoding="ascii").strip()
    except OSError:
        boot = ""
    return boot, time.clock_gettime(time.CLOCK_BOOTTIME)


def integrator_live(now: float | None = None) -> bool:
    """Whether the scripted integrator takes new batches (the integrator handover): its lease names an owner that still
    runs with the same start time, or one whose last write is under INTEGRATOR_GRACE seconds old. No lease is not
    live; a lease that cannot be read or does not hold what the integrator writes is refused, never guessed."""
    path = integrator_lease_path()
    try:
        rec = json.loads(_read_record(path).decode("utf-8"))
    except FileNotFoundError:
        return False
    except (OSError, ValueError) as exc:
        raise LaneError(f"the integrator's lease {path} cannot be read ({exc}); "
                        "remove it once no integrator runs") from None
    now = time.time() if now is None else now
    pid, start, at = (rec.get("pid"), rec.get("start"), rec.get("at")) if isinstance(rec, dict) else (None,) * 3
    boot, up = (rec.get("boot"), rec.get("up")) if isinstance(rec, dict) else (None, None)
    if (type(pid) is not int or pid <= 0 or not isinstance(start, str) or not start
            or type(at) not in (int, float) or not math.isfinite(at)
            or (boot is not None and (not isinstance(boot, str) or type(up) not in (int, float)
                                      or not math.isfinite(up)))):
        raise LaneError(f"the integrator's lease {path} is malformed; remove it once no integrator runs")
    this_boot, up_now = boot_clock() if boot else (None, None)
    if boot and boot != this_boot:
        # A lease from an earlier boot names an owner that cannot still run, whatever process now holds its pid:
        # a start time counts from boot, so a later boot can repeat both.
        return False
    if proc_state(pid, start) == ALIVE:
        return True
    if boot:
        # The grace runs on the boot's elapsed clock, so a wall-clock step (backward or forward) never stretches
        # or cuts it.
        if up > up_now + INTEGRATOR_SKEW:
            raise LaneError(f"the integrator's lease {path} is malformed; remove it once no integrator runs")
        return up_now - up < INTEGRATOR_GRACE
    if at > now + INTEGRATOR_SKEW:          # a lease written before the boot clock: wall time, as it was
        raise LaneError(f"the integrator's lease {path} is malformed; remove it once no integrator runs")
    return now - at < INTEGRATOR_GRACE


BUS_LOCK_SECS = 10.0


class BusContention(Exception):
    """The lane bus lock was not free within the command's time: another command holds it (perhaps a
    suspended one). Never read as "the bus belongs to another clone" (the single-transaction lane lifecycle)."""


@contextlib.contextmanager
def bus_lock(timeout: float = BUS_LOCK_SECS, shared: bool = False):
    """Exclusive flock over all lane records and direct bus metadata, taken within TIMEOUT and the command's
    deadline (the single-transaction lane lifecycle: a suspended `lane_bus.py status` holding it hung `stop all` forever).
    `shared`: a reader's lock (LOCK_SH) through a read-only descriptor, for a reader that writes nothing and may run
    where the state directory is mounted read-only (the integrator's sandboxed commit gates); it still excludes
    every writer. With no lock file yet no writer has ever held the bus, and the read goes on without one."""
    b = bus_dir()
    lock_path = b / "bus.lock"
    # Never blocking and never through a link: a FIFO or a link left at the name would otherwise hang the open
    # before the timed loop below starts, or lock a file elsewhere.
    flags = os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC
    try:
        if shared:
            fd = os.open(lock_path, os.O_RDONLY | flags)
        else:
            b.mkdir(parents=True, exist_ok=True)
            fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | flags, 0o600)
    except FileNotFoundError:
        if not shared:
            raise
        fd = -1
    except OSError as exc:
        if exc.errno not in (errno.ELOOP, errno.ENXIO):
            raise
        raise LaneError(f"the lane bus lock ({lock_path}) is not a regular file; repair it") from None
    if fd < 0:
        yield
        return
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise LaneError(f"the lane bus lock ({lock_path}) is not a regular file; repair it")
        end = time.monotonic() + _left(timeout)
        while True:
            try:
                fcntl.flock(fd, (fcntl.LOCK_SH if shared else fcntl.LOCK_EX) | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    raise BusContention(f"the lane bus lock ({lock_path}) is held by another command") from None
                time.sleep(min(0.05, max(end - time.monotonic(), 0.0)))
        yield
    finally:
        os.close(fd)                                # closing the descriptor releases the lock


PID_MAX = 2**31 - 1                                # the largest process id any supported host hands out


def _pid_ok(pid) -> bool:
    return isinstance(pid, int) and not isinstance(pid, bool) and 0 < pid <= PID_MAX


def _pid_exists(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except OSError as exc:
        return exc.errno == errno.EPERM            # it exists, owned by someone else
    return True


RECORD_MAX = 64 * 1024
CLAIMS_MAX = 1024 * 1024


def _read_record(path: Path, max_bytes: int = RECORD_MAX) -> bytes:
    """A record's bytes. Anything but a small regular file is an OSError other than FileNotFoundError: a FIFO in its
    place must not hold the commit that reads it, and a link to nothing is not an absent record."""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    with open(fd, "rb") as f:
        st = os.fstat(f.fileno())
        if not stat.S_ISREG(st.st_mode) or st.st_size > max_bytes:
            raise OSError(errno.EINVAL, "not a small regular file", str(path))
        return f.read(max_bytes)


def _valid_record_optional_fields(rec: dict) -> bool:
    if "leased_paths" in rec:
        lp = rec["leased_paths"]
        if not _strings(lp) or any(len(p) > ENTRY_MAX or p.count("/") > DEPTH_MAX or covers_orchestrator_only(p) for p in lp):
            return False
    if "section" in rec:
        sec = rec["section"]
        if not isinstance(sec, str) or len(sec) > 512 or "\0" in sec:
            return False
    if "todo_file" in rec:
        tf = rec["todo_file"]
        if not isinstance(tf, str) or (tf != "" and (not _canonical(tf) or len(tf) > ENTRY_MAX)):
            return False
    if "status" in rec:
        if rec["status"] not in STATUSES:
            return False
    if "role" in rec:
        if rec["role"] not in ROLES:
            return False
    if "branch" in rec:
        br = rec["branch"]
        if not isinstance(br, str) or not br or "\0" in br:
            return False
    return True


def read_lane_record(lane_map: dict, name: str, now: float | None = None) -> tuple[str, dict | None]:
    """(state, parsed_record_or_None) for an extra lane."""
    path = state_dir() / f"{name}.json"
    try:
        raw = _read_record(path)
    except FileNotFoundError:
        return OFF, None
    except OSError:
        return DAMAGED, None                       # fail-direction: an unreadable record reserves, never frees
    try:
        rec = json.loads(raw)
        pid, beat_ts = rec["pid"], rec["heartbeat"]
        ok = (isinstance(rec, dict) and rec.get("lane") == name and _pid_ok(pid) and isinstance(rec["task"], str)
              and isinstance(beat_ts, (int, float)) and not isinstance(beat_ts, bool) and math.isfinite(beat_ts)
              and _valid_record_optional_fields(rec))
    except (ValueError, KeyError, TypeError, OverflowError, RecursionError):
        ok = False
        rec = None
    if not ok or rec is None:
        return DAMAGED, None
    now = time.time() if now is None else now
    if now - beat_ts > lane_map["stale_secs"] or not _pid_exists(pid):
        return OFF, rec
    return LIVE, rec


def lane_state(lane_map: dict, name: str, now: float | None = None) -> str:
    """live, off (no record, or a stale or dead one) or damaged (a record that cannot be read)."""
    return read_lane_record(lane_map, name, now=now)[0]


def states(lane_map: dict) -> dict[str, str]:
    """Each extra lane's state (main is never recorded: it owns the remainder)."""
    return {name: lane_state(lane_map, name) for name in lane_map["lanes"] if name != MAIN}


def dynamic_leases(lane_map: dict, lane_states: dict[str, str] | None = None) -> dict[str, list[str]]:
    """Active leased path prefixes held by live extra lanes."""
    leases: dict[str, list[str]] = {}
    for name in lane_map["lanes"]:
        if name == MAIN:
            continue
        if lane_states is not None and lane_states.get(name) != LIVE:
            continue
        st, rec = read_lane_record(lane_map, name)
        if st == LIVE and rec is not None:
            lp = rec.get("leased_paths")
            if lp:
                leases[name] = list(lp)
    return leases


_LEGACY_INTEGRATOR = object()


def _claim_integrator_tree(entry: dict):
    """Resolved attempt_tree when CLAIM is held by an active integrator attempt, _LEGACY_INTEGRATOR when a
    pre-upgrade main-owned integrating/rolling-back claim omits attempt_tree (fail-closed), else None."""
    if entry.get("owner") != MAIN or entry.get("state") not in ("integrating", "rolling-back"):
        return None
    if "attempt_tree" not in entry:
        return _LEGACY_INTEGRATOR
    tree = entry.get("attempt_tree")
    if isinstance(tree, str) and tree.strip():
        return Path(tree).resolve()
    return None


def active_section_claims() -> dict[tuple[str, int], str]:
    """Read active section claims from bus/claims.json -> {(todo_file, section_n): owner}.
    Returns empty dict if absent; returns {("", -1): "unknown"} if unreadable/corrupt while claims exist.
    Claims held by an active integrator attempt (owner=main with attempt_tree set on the claim) are
    reported under owner 'integrator' so runner triage treats them as reserved."""
    claims_path = bus_dir() / "claims.json"
    try:
        raw = _read_record(claims_path, max_bytes=CLAIMS_MAX)
    except FileNotFoundError:
        return {}
    except OSError:
        return {("", -1): "unknown"}
    try:
        data = json.loads(raw)
        if not isinstance(data, dict):
            return {("", -1): "unknown"}
        claims = data.get("claims", {})
        if not isinstance(claims, dict):
            return {("", -1): "unknown"}
    except (ValueError, TypeError, RecursionError):
        return {("", -1): "unknown"}
    out: dict[tuple[str, int], str] = {}
    for entry in claims.values():
        if not isinstance(entry, dict):
            continue
        state = entry.get("state")
        if state == "landed":
            continue
        tf = entry.get("todo_file")
        sec = entry.get("section")
        own = entry.get("owner")
        if isinstance(tf, str) and isinstance(sec, int) and not isinstance(sec, bool) and isinstance(own, str) and own:
            if _claim_integrator_tree(entry) is not None:
                own = "integrator"
            out[(tf, sec)] = own
    return out


# The claim states a worker can still act on; every other state (ready, landed, a recovery or notify state) is main's.
ACTIONABLE_CLAIM_STATES = ("claimed", "assigned", "fix-requested")  # fix-requested: main sent the handoff back


def actionable_claims(lane: str) -> list[str] | None:
    """The sections LANE holds and can still work on (claimed, assigned, or fix-requested after main rejected its
    handoff), as `<todo> section <N>`; None when
    there is nothing the worker could clear: no claims file, claims.json unreadable or damaged, or the bus owner
    file (repo.json) missing, unreadable or bound to another repository than this one. Lanes section 47: a lane is held from stopping by these only, and never on
    damaged state, since a hold it cannot clear would trap it (Astra, round 1, 2026-12-13)."""
    try:
        data = json.loads(_read_record(bus_dir() / "claims.json", max_bytes=CLAIMS_MAX))
        # The bus refuses a release or handoff from any repository but the one repo.json binds it to
        # (lane_bus._assert_repo_bus_owner): a hold the worker could not clear is never applied, and an unbound bus
        # holds nothing either (Astra, round 3, 2026-12-13).
        bound = json.loads(_read_record(bus_dir() / "repo.json"))
        mine = str(_rev_path(LIFE_ROOT, "--path-format=absolute", "--git-common-dir").resolve())
        if not (isinstance(bound, dict) and str(bound.get("common_dir") or "").strip() == mine):
            return None
    except FileNotFoundError:
        return None                                  # no claims file, or an unbound bus: nothing this lane must clear
    except (OSError, ValueError, TypeError, RecursionError, LaneError):
        return None
    claims = data.get("claims") if isinstance(data, dict) else None
    if not isinstance(claims, dict):
        return None
    if not all(isinstance(entry, dict) for entry in claims.values()):
        return None                                  # the bus cannot release or hand off past this entry either
    out = []
    for entry in claims.values():
        if (entry.get("owner") == lane and entry.get("state") in ACTIONABLE_CLAIM_STATES
                and isinstance(entry.get("todo_file"), str) and entry["todo_file"]
                and isinstance(entry.get("section"), int) and not isinstance(entry.get("section"), bool)):
            out.append(f"{entry['todo_file']} section {entry['section']}")
    return sorted(out)


def stop_pending(lane: str) -> bool:
    """Whether LANE is being stopped: its record says so, or a stop request in this repository's journal names it
    (published before the stop takes the lane's lock). Unreadable state reads as stopping, so nothing is held."""
    try:
        life, malformed = read_life(lane)
        return bool(malformed or life.get("stopping") or lane in _stop_request())
    except Exception:  # noqa: BLE001  fail-direction: a stop that cannot be ruled out holds nothing
        return True


def active_claim_leases(self_worktree: Path | None = None) -> tuple[dict[str, list[str]], bool]:
    """Read active non-landed claim leases from bus/claims.json -> ({owner: [paths]}, damaged).
    When SELF_WORKTREE matches an active integrator attempt's attempt_tree, that attempt's lease stays
    under MAIN so the integrator's own stamp commit is allowed while runner callers see 'integrator'."""
    claims_path = bus_dir() / "claims.json"
    try:
        raw = _read_record(claims_path, max_bytes=CLAIMS_MAX)
    except FileNotFoundError:
        return {}, False
    except OSError:
        return {}, True
    try:
        data = json.loads(raw)
        if not isinstance(data, dict):
            return {}, True
        claims = data.get("claims", {})
        if not isinstance(claims, dict):
            return {}, True
    except (ValueError, TypeError, RecursionError):
        return {}, True
    self_resolved = self_worktree.resolve() if self_worktree is not None else None
    out: dict[str, list[str]] = {}
    for entry in claims.values():
        if not isinstance(entry, dict):
            return {}, True
        if entry.get("state") == "landed":
            continue
        own = entry.get("owner")
        if not isinstance(own, str) or not own:
            return {}, True
        if "leased_paths" not in entry:
            continue
        lp = entry["leased_paths"]
        if not _strings(lp):
            return {}, True
        if own != MAIN and not (own in MANUAL_LANE_NAMES and entry.get("manual") is True) and any(covers_orchestrator_only(p) for p in lp):
            return {}, True
        int_tree = _claim_integrator_tree(entry)
        if int_tree is _LEGACY_INTEGRATOR or (isinstance(int_tree, Path) and (self_resolved is None or self_resolved != int_tree)):
            own = "integrator"
        out.setdefault(own, []).extend(lp)
    return out, False


def reserved_by(lane_map: dict, lane_states: dict[str, str], path: str,
                leases: dict[str, list[str]] | None = None,
                claim_leases: dict[str, list[str]] | None = None,
                exclude: str | None = None) -> str | None:
    """The lane that holds `path` against everyone else now, or None."""
    name = owner(lane_map, path)
    if name != MAIN and name != exclude and lane_states.get(name) in (LIVE, DAMAGED):
        return name
    if leases:
        for lname in sorted(leases):
            if lname != exclude and lane_states.get(lname) == LIVE and any(_covers(entry, path) for entry in leases[lname]):
                return lname
    if claim_leases:
        for owner_name in sorted(claim_leases):
            if owner_name != exclude and any(_covers(entry, path) for entry in claim_leases[owner_name]):
                return owner_name
    return None


def displaced_by(lane_map: dict, lane_states: dict[str, str], path: str,
                 leases: dict[str, list[str]] | None = None,
                 claim_leases: dict[str, list[str]] | None = None,
                 exclude: str | None = None) -> str | None:
    """The lane whose reserved paths cannot exist beside a file at `path`, or None: the file is a directory one
    of them needs, or it is under one that is a file."""
    index, dirs = lane_map["index"], lane_map["dirs"]
    names = {index[q] for q in _under(lane_map["entries"], path)}
    at = path.find("/")
    while at >= 0:
        names.add(index.get(path[:at], MAIN))
        if path[:at + 1] not in dirs:
            break
        at = path.find("/", at + 1)
    found = next((n for n in sorted(names) if n != MAIN and n != exclude and lane_states.get(n) in (LIVE, DAMAGED)), None)
    if found:
        return found
    if leases:
        for lname in sorted(leases):
            if lname == exclude or lane_states.get(lname) != LIVE:
                continue
            for entry in leases[lname]:
                if entry == path or _covers(path + "/", entry) or (not entry.endswith("/") and _covers(entry + "/", path)):
                    return lname
    if claim_leases:
        for owner_name in sorted(claim_leases):
            if owner_name == exclude:
                continue
            for entry in claim_leases[owner_name]:
                if entry == path or _covers(path + "/", entry) or (not entry.endswith("/") and _covers(entry + "/", path)):
                    return owner_name
    return None


# A run of path characters that is not the rest of an absolute path or a URL; the second holds a slash.
_WORD = re.compile(r"(?<![\w./-])[\w.-][\w./-]*")
_PATH = re.compile(r"(?<![\w./-])[\w.-]+/[\w./-]*")
_BACKSLASH = re.compile(r"(?<=[\w.:])\\(?=[\w.-])")           # PowerShell's separator, never a Markdown escape


def _paths_named(text: str, folder: str, bare: bool):
    """The repository paths `text` names, words with no slash only when `bare`. `./` is the repository root, and a
    path that then starts `../` is relative to `folder`, the text's own directory. A sentence's full stop is
    dropped, `\\` between names is read as `/`, and a run in Markdown emphasis (`_user/x_`) is read both
    with and without its underscores."""
    for m in (_WORD if bare else _PATH).finditer(_BACKSLASH.sub("/", text)):
        word = m.group()
        dots = len(word) - len(word.rstrip("."))
        if dots and dots != 2:                         # a full stop or an ellipsis; two are the parent directory
            word = word[:-dots]
        words = [word]
        if word[:1] == "_" or word[-1:] == "_":
            words.append(word.lstrip("_").rstrip("_."))
        for word in words:
            if "/" not in word:
                yield word
                continue
            word = word[re.match(r"(?:\./+)*", word).end():]
            path = posixpath.normpath(posixpath.join(folder, word) if word.startswith("../") else word)
            yield path + ("/" if word.endswith("/") else "")


def _is_prose(lane_map: dict, path: str) -> bool:
    """Whether a run under a one-word directory is two words (`user/kernel`, `user/pass/host`): a path there ends in a
    slash or a file's name, which has a full stop, an underscore, a digit or a capital."""
    last = path.rpartition("/")[2]
    return path[:path.index("/") + 1] in lane_map["index"] and bool(last) and not re.search(r"[._A-Z0-9]", last)


def names_reserved_path(lane_map: dict, lane_states: dict[str, str], text: str, folder: str = "",
                        leases: dict[str, list[str]] | None = None,
                        claim_leases: dict[str, list[str]] | None = None) -> str | None:
    """The live (or damaged) lane or active claim owner one of whose paths `text` names, or None."""
    has_bare_lease = bool(leases and any(lane_states.get(n) == LIVE and any("/" not in p for p in ps)
                                         for n, ps in leases.items()))
    has_bare_claim = bool(claim_leases and any(any("/" not in p for p in ps) for ps in claim_leases.values()))
    bare = has_bare_lease or has_bare_claim or any(lane_states.get(name) in (LIVE, DAMAGED) for name in lane_map["bare"])
    for path in _paths_named(text, folder, bare):
        if "/" not in path:                            # most words: one lookup, no directory above it
            name = lane_map["index"].get(path, MAIN)
            if name == MAIN and leases:
                for lname in sorted(leases):
                    if lane_states.get(lname) == LIVE and path in leases[lname]:
                        return lname
            if name == MAIN and claim_leases:
                for owner_name in sorted(claim_leases):
                    if path in claim_leases[owner_name]:
                        return owner_name
        elif path.startswith("todo/") or _is_prose(lane_map, path):
            continue
        else:
            name = owner(lane_map, path)
        if name == MAIN and "/" in path:
            name = owner(lane_map, path + "/")         # `src/apps` names the directory `src/apps/`
        if name != MAIN and lane_states.get(name) in (LIVE, DAMAGED):
            return name
        if leases and "/" in path:
            for lname in sorted(leases):
                if lane_states.get(lname) != LIVE:
                    continue
                if any(_covers(entry, path) or _covers(entry, path + "/") for entry in leases[lname]):
                    return lname
        if claim_leases and "/" in path:
            for owner_name in sorted(claim_leases):
                if any(_covers(entry, path) or _covers(entry, path + "/") for entry in claim_leases[owner_name]):
                    return owner_name
    return None


def any_live(lane_states: dict[str, str]) -> bool:
    """Whether any extra lane is live, or has a record that cannot be read."""
    return any(s in (LIVE, DAMAGED) for s in lane_states.values())


def any_reserving(lane_map: dict, lane_states: dict[str, str],
                  leases: dict[str, list[str]] | None = None,
                  claim_leases: dict[str, list[str]] | None = None) -> bool:
    """Whether any lane holds paths now (static, live dynamic lease, or active claim): when none does, nothing can be reserved."""
    if any(name != MAIN and lane["paths"] and lane_states.get(name) in (LIVE, DAMAGED)
           for name, lane in lane_map["lanes"].items()):
        return True
    if any(name != MAIN and lane.get("role") == "worker" and lane_states.get(name) == DAMAGED
           for name, lane in lane_map["lanes"].items()):
        return True
    if leases and any(bool(leases.get(name)) and lane_states.get(name) == LIVE
                      for name in lane_map["lanes"] if name != MAIN):
        return True
    if claim_leases and any(bool(paths) for paths in claim_leases.values()):
        return True
    return False


def has_records() -> bool:
    """Whether any lane has a record. A records directory that cannot be listed raises (OSError): it never reads
    as no record."""
    try:
        return any(n.endswith(".json") and not n.startswith(".") for n in os.listdir(state_dir()))
    except FileNotFoundError:
        return False


def encode_record(rec: dict) -> bytes:
    """Canonical worker/orchestrator record JSON bytes shared by record sizing and beat()."""
    return json.dumps(rec).encode("utf-8")


def beat(name: str, pid: int, task: str, *,
         leased_paths: list[str] | None = None,
         section: str | None = None,
         todo_file: str | None = None,
         status: str | None = None,
         branch: str | None = None,
         role: str | None = None,
         preserve_existing: bool = False) -> Path:
    if not _pid_ok(pid):
        raise LaneError(f"pid {pid} is not a process id (1 to {PID_MAX})")
    d = state_dir()
    d.mkdir(parents=True, exist_ok=True)
    path = d / f"{name}.json"
    with bus_lock():
        rec: dict[str, object] = {}
        if preserve_existing:
            try:
                old = json.loads(_read_record(path))
            except FileNotFoundError:
                old = None
            except (OSError, ValueError) as exc:
                raise LaneError(f"cannot refresh {name}.json: existing record is damaged ({type(exc).__name__})") from exc
            if old is not None:
                if not isinstance(old, dict) or not _valid_record_optional_fields(old):
                    raise LaneError(f"cannot refresh {name}.json: existing record is invalid")
                for k in ("leased_paths", "section", "todo_file", "status", "branch", "role"):
                    if k in old:
                        rec[k] = old[k]
        rec.update({"lane": name, "pid": pid, "heartbeat": time.time(), "task": task})
        if leased_paths is not None:
            if not _strings(leased_paths) or any(len(p) > ENTRY_MAX or p.count("/") > DEPTH_MAX or covers_orchestrator_only(p)
                                                 for p in leased_paths):
                raise LaneError("leased_paths must contain valid non-orchestrator relative paths")
            rec["leased_paths"] = list(leased_paths)
        if section is not None:
            rec["section"] = section
        if todo_file is not None:
            if todo_file and not _canonical(todo_file):
                raise LaneError(f"todo_file {todo_file!r} is not a canonical relative path")
            rec["todo_file"] = todo_file
        if status is not None:
            if status not in STATUSES:
                raise LaneError(f"status must be one of {STATUSES}")
            rec["status"] = status
        if branch is not None:
            rec["branch"] = branch
        if role is not None:
            if role not in ROLES:
                raise LaneError(f"role must be one of {ROLES}")
            rec["role"] = role
        if not _valid_record_optional_fields(rec):
            raise LaneError("lane record optional fields are invalid")
        record = encode_record(rec)
        if len(record) > RECORD_MAX:
            raise LaneError(f"the task is too long for a record ({len(record)} bytes; at most {RECORD_MAX})")
        tmp = d / f".{name}.json.{os.getpid()}.tmp"
        with open(tmp, "wb") as f:
            f.write(record)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    return path


def clear(name: str) -> None:
    if name == MAIN or re.fullmatch(r"[a-z][a-z0-9-]*", name) is None:   # a record name, never a path
        raise LaneError(f"{name!r} is not a lane name")
    try:
        (state_dir() / f"{name}.json").unlink()
    except FileNotFoundError:
        pass


def _git(root: Path, *args: str, deadline: float | None = None, ok: tuple[int, ...] = (0,),
         stdin: bytes | None = None) -> bytes:
    """git's stdout, bounded by GIT_SECS, and by `deadline` (time.monotonic()) when a caller shares a budget.
    An exit status outside `ok` refuses."""
    secs = GIT_SECS if deadline is None else min(GIT_SECS, deadline - time.monotonic())
    if secs <= 0:
        raise GitStalled(f"git {args[0]} has no time left in its caller's budget")
    try:
        # A local replacement ref must not change what the check sees: it judges the objects git stores.
        r = subprocess.run(["git", "--no-replace-objects", "-c", "core.fsmonitor=false", "-C", str(root), *args], capture_output=True,
                           input=stdin, timeout=secs)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise GitStalled(f"git {args[0]} could not run ({type(exc).__name__})") from exc
    if r.returncode not in ok:
        raise LaneError(f"git {' '.join(args[:2])} failed: {r.stderr.decode(errors='replace').strip()[:200]}")
    return r.stdout


def _rev_path(toplevel: Path, *args: str, deadline: float | None = None) -> Path:
    """The path git rev-parse prints, byte for byte (a name may end in a space or not be UTF-8)."""
    return Path(os.fsdecode(_git(toplevel, "rev-parse", *args, deadline=deadline).removesuffix(b"\n")))


def lane_trees(lane_map: dict, toplevel: Path, deadline: float | None = None,
               common: Path | None = None) -> dict[Path, str]:
    """Each lane's worktree as the directory it resolves to. Two lanes resolving to one directory (a symlink
    alias, or another spelling of the primary tree) refuse: the committing lane is found by its tree. `common`
    is the tree's git common directory (absolute) when the caller already read it."""
    if common is None:
        common = _rev_path(toplevel, "--path-format=absolute", "--git-common-dir", deadline=deadline)
    primary = common.resolve().parent
    # A git directory kept elsewhere does not say where the tree is: its parent holds no checkout (known by both
    # directories the check itself needs, so an unstaged deletion of one file changes nothing).
    if common.name != ".git" or not all((primary / d).is_dir() for d in CHECKOUT_DIRS):
        raise LaneError(f"the primary tree cannot be found from its git directory {common}")
    seen: dict[Path, str] = {}
    for name, lane in lane_map["lanes"].items():
        try:
            tree = (primary / lane["worktree"]).resolve()
        except (OSError, RuntimeError, ValueError) as exc:         # RuntimeError: a symlink loop, before 3.13
            raise LaneError(f"lane {name}'s worktree cannot be resolved ({type(exc).__name__})") from exc
        if tree in seen:
            raise LaneError(f"lanes {seen[tree]} and {name} name the same worktree {tree}")
        seen[tree] = name
    return seen


def committer(lane_map: dict, toplevel: Path, deadline: float | None = None,
              common: Path | None = None) -> str | None:
    """The lane whose worktree is this tree, or None for a tree that is no lane's (an attended worktree).
    `common`: the tree's git common directory, when the caller already read it (lane_trees)."""
    extra = {k: v for k, v in (("deadline", deadline), ("common", common)) if v is not None}
    trees = lane_trees(lane_map, toplevel, **extra)
    return trees.get(Path(toplevel).resolve())


def staged_paths(toplevel: Path, *only: str) -> dict[str, bool]:
    """The paths the index changes against HEAD, or which of `only` it changes, and whether it removes each."""
    out = _git(toplevel, "diff", "--cached", "--name-status", "-z", "--no-renames", "--no-ext-diff",
               "--ignore-submodules=none", "--", *only)         # diff.ignoreSubmodules must not hide a staged path
    fields = out.decode("utf-8", errors="surrogateescape").split("\0")
    return {p: status == "D" for status, p in zip(fields[::2], fields[1::2])}


def manual_lane_for_worktree(toplevel: Path) -> str | None:
    """The registered manual lane name (lane-17..lane-19) whose worktree is TOPLEVEL, or None.
    Raises LaneError when the primary registry exists (or TOPLEVEL is a manual-named worktree) and cannot be read or validated."""
    common = _rev_path(toplevel, "--path-format=absolute", "--git-common-dir").resolve()
    primary = common.parent if common.name == ".git" else toplevel.resolve()
    reg_path = primary / ".conclave" / "registry.toml"
    resolved_top = Path(toplevel).resolve()
    manual_named = re.fullmatch(r"impossible-os-lane-1[7-9]", resolved_top.name) is not None
    if not reg_path.exists():
        if manual_named:
            raise LaneError(f"primary lane registry {reg_path} is missing; cannot verify manual worktree {resolved_top}")
        return None
    import lane_registry                              # noqa: PLC0415  (it imports this module)
    try:
        raw = _read_record(reg_path, max_bytes=MAP_MAX + 1)
    except OSError as exc:
        raise LaneError(f"primary lane registry {reg_path} cannot be read ({type(exc).__name__})") from exc
    if len(raw) > MAP_MAX:
        raise LaneError(f"primary lane registry {reg_path} is longer than {MAP_MAX} bytes")
    try:
        entries = lane_registry.parse_registry(raw.decode("utf-8"))
    except (UnicodeDecodeError, lane_registry.RegistryError) as exc:
        raise LaneError(f"primary lane registry {reg_path} is invalid ({exc})") from exc
    matches = [
        str(entry["name"])
        for entry in entries
        if entry.get("kind") == "manual" and entry.get("repository")
        and (primary / entry["repository"]).resolve() == resolved_top
    ]
    if manual_named and len(matches) != 1:
        raise LaneError(f"manual-named worktree {resolved_top} has no unique manual entry in {reg_path}")
    return matches[0] if len(matches) == 1 else None


def push_lock_held() -> bool:
    """True only when this process inherited an open file description holding an exclusive FLOCK on <bus>/push.lock.
    Reads /proc/self/fdinfo/<fd> (read-only, never acquires or upgrades a lock)."""
    if os.environ.get("IMPOSSIBLE_OS_PUSH_LOCK_HELD") != "1":
        return False
    raw_fd = os.environ.get("IMPOSSIBLE_OS_PUSH_LOCK_FD", "").strip()
    if not raw_fd.isdigit():
        return False
    inherited_fd = int(raw_fd)
    if inherited_fd <= 2:
        return False
    lock_path = bus_dir() / "push.lock"
    try:
        lock_st = os.stat(lock_path)
        fd_st = os.fstat(inherited_fd)
    except OSError:
        return False
    if (fd_st.st_dev, fd_st.st_ino) != (lock_st.st_dev, lock_st.st_ino):
        return False
    try:
        fdinfo = Path(f"/proc/self/fdinfo/{inherited_fd}").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    for line in fdinfo.splitlines():
        if line.startswith("lock:"):
            parts = line.split()
            if "FLOCK" in parts and "WRITE" in parts:
                return True
    return False


def judge(lane_map: dict, me: str | None, paths, lane_states: dict[str, str], removed=frozenset(),
          leases: dict[str, list[str]] | None = None,
          claim_leases: dict[str, list[str]] | None = None,
          self_owner_override: str | None = None) -> list[str]:
    """The reasons this commit is refused; empty when it is allowed. `removed`: the paths it deletes, which leave
    nothing in a lane's way."""
    lanes = lane_map["lanes"]
    if me is not None and lanes[me]["output"] == "reports":
        return [f"lane {me} only writes reports and never commits"]
    is_worker = me not in (None, MAIN) and lanes[me].get("role") == "worker"
    generated = set(lane_map["generated"])
    self_owner = me if me not in (None, MAIN) else MAIN
    if is_worker:
        if claim_leases is not None:
            my_leases = list(claim_leases.get(me, []))
        else:
            my_leases = list((leases or {}).get(me, []))
    else:
        my_leases = []
    if me not in (None, MAIN):
        mine = lane_states.get(me)
        if mine != LIVE:
            why = "its record cannot be read" if mine == DAMAGED else "it has no fresh record"
            return [f"lane {me} is not live ({why}); start it with its launcher, or clear the record with "
                    f"`python3 scripts/lanes.py clear {me}`"]
        if is_worker and not lanes[me]["paths"] and leases is not None and not my_leases:
            if any(is_orchestrator_only(p) or p not in generated for p in paths):
                return [f"lane {me} has no active path lease; claim or receive a section via scripts/lane_bus.py first"]
    elif not any_reserving(lane_map, lane_states, leases=leases, claim_leases=claim_leases):
        return []
    reasons = []
    if me in (None, MAIN):
        damaged_workers = [n for n, l in lanes.items()
                           if n != MAIN and l.get("role") == "worker" and lane_states.get(n) == DAMAGED]
        if damaged_workers and any(p not in generated for p in paths):
            return [f"worker lane {w} has a damaged record; clear with `python3 scripts/lanes.py clear {w}`"
                    for w in sorted(damaged_workers)]
    for p in paths:
        if is_worker and is_orchestrator_only(p):
            reasons.append(f"{p} belongs exclusively to the orchestrator (main)")
            continue
        if p in generated:
            continue
        if me not in (None, MAIN):
            static_allowed = owner(lane_map, p) == me
            dynamic_allowed = any(_covers(entry, p) for entry in my_leases)
            if not (static_allowed or dynamic_allowed):
                reasons.append(f"{p} is outside lane {me}'s paths")
                continue
            held = reserved_by(lane_map, lane_states, p, leases=leases, claim_leases=claim_leases, exclude=self_owner)
            if not held and p not in removed:
                held = displaced_by(lane_map, lane_states, p, leases=leases, claim_leases=claim_leases, exclude=self_owner)
            if held:
                reasons.append(f"{p} belongs to live lane {held}")
            continue
        exclude_owner = self_owner_override or MAIN
        held = reserved_by(lane_map, lane_states, p, leases=leases, claim_leases=claim_leases, exclude=exclude_owner)
        if not held and p not in removed:
            held = displaced_by(lane_map, lane_states, p, leases=leases, claim_leases=claim_leases, exclude=exclude_owner)
        if held:
            if lane_states.get(held) == LIVE:
                how = "live"
            elif claim_leases and held in claim_leases:
                how = "reserved by active claim or handoff"
            else:
                how = "reserved (its record cannot be read)"
            reasons.append(f"{p} belongs to lane {held}, which is {how}")
    return reasons


def _blob(toplevel: Path, spec: str, deadline: float | None = None) -> str | None:
    """The blob's text, or None when git answered that it does not exist. A stalled git raises (GitStalled), and
    so does a blob that is there and is not text, or is longer than a map may be, which is not read: a broken map
    never reads as an absent one."""
    said = _git(toplevel, "cat-file", "--batch-check=%(objecttype) %(objectsize) %(objectname)", deadline=deadline,
                stdin=spec.encode() + b"\n").split()
    if said[-1:] == [b"missing"]:
        return None
    if len(said) != 3 or said[0] != b"blob":
        raise LaneError(f"{spec} is not a file")
    if int(said[1]) > MAP_MAX:
        raise LaneError(f"{spec} is longer than {MAP_MAX} bytes")
    data = _git(toplevel, "cat-file", "blob", said[2].decode(), deadline=deadline)
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise LaneError(f"{spec} cannot be read ({exc.reason})") from exc


def working_map(root: Path) -> dict:
    """The lane map currently on disk (for launcher, bus, and setup helpers)."""
    path = Path(root) / MAP
    try:                                             # bounded, nonblocking: a FIFO here never holds a lock
        raw = _read_record(path, max_bytes=MAP_MAX + 1)
    except OSError as exc:
        raise LaneError(f"{MAP} cannot be read ({type(exc).__name__})") from exc
    if len(raw) > MAP_MAX:
        raise LaneError(f"{MAP} is longer than {MAP_MAX} bytes")
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise LaneError(f"{MAP} cannot be read ({exc.reason})") from exc
    return parse_map(text)


def committed_map(toplevel: Path, deadline: float | None = None) -> dict:
    """The map in force before this commit: HEAD's, so an edit in progress (staged or not) never releases a
    reservation. `deadline` bounds the read (triage runs inside the Stop hook's budget)."""
    text = _blob(toplevel, f"HEAD:{MAP}", deadline)
    if text is None:
        raise MapNotInHead(f"{MAP} is not in HEAD")
    lane_map = parse_map(text)
    if deadline is not None and time.monotonic() > deadline:
        raise GitStalled(f"{MAP} was read after its caller's budget was spent")
    return lane_map


def _git_path(toplevel: Path, name: str) -> Path:
    return _rev_path(toplevel, "--path-format=absolute", "--git-path", name)


def merging(toplevel: Path) -> bool:
    """Whether this commit concludes a merge (MERGE_HEAD is there, whatever it holds: it is never read)."""
    return os.path.lexists(_git_path(toplevel, "MERGE_HEAD"))


def replaying(toplevel: Path) -> bool:
    """Whether a rebase is making a clean pick's commit: it replays a commit already judged. A pick the rebase
    stopped on (REBASE_HEAD) was finished by hand, so it is not one."""
    return (_git_path(toplevel, "rebase-merge").is_dir()
            and not _git(toplevel, "rev-parse", "-q", "--verify", "REBASE_HEAD", ok=(0, 1)).strip())


def _proc_parent_pid(pid: int) -> int:
    try:
        stat_txt = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return 0
    rparen = stat_txt.rfind(")")
    if rparen < 0:
        return 0
    rest = stat_txt[rparen + 1 :].strip().split()
    if len(rest) < 2:
        return 0
    try:
        return int(rest[1])
    except ValueError:
        return 0


def _proc_env(pid: int) -> dict[str, str]:
    try:
        raw = Path(f"/proc/{pid}/environ").read_bytes()
    except OSError:
        return {}
    out: dict[str, str] = {}
    for entry in raw.split(b"\0"):
        if b"=" not in entry:
            continue
        k_b, v_b = entry.split(b"=", 1)
        k = k_b.decode("utf-8", errors="replace")
        if k in ("IMPOSSIBLE_OS_LANE_ROLE", "IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_LANE_SESSION", "OVERNIGHT_SEQUENCER_RUN",
                 TEST_BOUNDARY_ENV):
            out[k] = v_b.decode("utf-8", errors="replace").strip()
    return out


TEST_BOUNDARY_ENV = "IMPOSSIBLE_OS_TEST_BOUNDARY"


def _test_boundary() -> str:
    """The boundary value of the test harness this process runs under, or "" outside one.

    The runner suites' harness (scripts/overnight/tests/run_all.py and its conftest) writes a random token to a
    file of its own and passes `<file>:<token>` in the environment; the value counts only while that file holds
    that token, so a bare variable is no boundary. Inside one, the ancestry walk below stops at the first process
    that does not carry the value, so the live run that started the suites (whose identity the harness already
    removed from its own children) is never consulted, while a real lane command started inside the run carries
    no value and is still refused (section 89). A process whose environment was built without the value stops
    at the nearest ancestor that holds a live one instead. The file is not under XDG_STATE_HOME: tests point
    that at their own fixtures."""
    return _valid_boundary(os.environ.get(TEST_BOUNDARY_ENV, ""))


def _valid_boundary(value: str) -> str:
    """`value` when it is a live harness boundary (`<file>:<token>` whose file holds the token), else ""."""
    value = value.strip()
    path, sep, token = value.rpartition(":")
    if not sep or len(token) < 32 or not os.path.isabs(path):
        return ""
    try:
        held = Path(path).read_text(encoding="utf-8").strip()
    except OSError:
        return ""
    return value if held == token else ""


def caller_identity() -> dict[str, object]:
    """Resolve effective lane identity from os.environ and /proc parent ancestry (outermost worker wins)."""
    env_role = os.environ.get("IMPOSSIBLE_OS_LANE_ROLE", "").strip()
    env_lane = os.environ.get("IMPOSSIBLE_OS_LANE", "").strip()
    in_lane_session = os.environ.get("IMPOSSIBLE_OS_LANE_SESSION", "").strip() == "1"
    in_overnight_run = os.environ.get("OVERNIGHT_SEQUENCER_RUN", "").strip() == "1"

    anc_worker_roles: list[str] = []
    anc_worker_lanes: list[str] = []
    anc_manual_lanes: list[str] = []
    orch_seen = env_role == "orchestrator" or env_lane == MAIN
    from_ancestry = False

    boundary = _test_boundary()
    seen_pids: set[int] = set()
    pid = _proc_parent_pid(os.getpid())
    for _ in range(64):
        if pid <= 1 or pid in seen_pids:
            break
        seen_pids.add(pid)
        penv = _proc_env(pid)
        if boundary and penv.get(TEST_BOUNDARY_ENV) != boundary:
            break                                    # the test harness's edge: nothing above it is the caller
        if not boundary and _valid_boundary(penv.get(TEST_BOUNDARY_ENV, "")):
            # A fixture that built its children's environment from nothing still runs under the harness: the
            # process the harness started holds a live boundary, and it and everything above it are the
            # harness and the run, never the caller.
            break
        prole = penv.get("IMPOSSIBLE_OS_LANE_ROLE", "")
        plane = penv.get("IMPOSSIBLE_OS_LANE", "")
        if penv.get("IMPOSSIBLE_OS_LANE_SESSION") == "1":
            in_lane_session = True
            from_ancestry = True
        if penv.get("OVERNIGHT_SEQUENCER_RUN") == "1":
            in_overnight_run = True
            from_ancestry = True
        if prole == "worker":
            anc_worker_roles.append(prole)
            from_ancestry = True
        elif prole == "orchestrator":
            orch_seen = True
            from_ancestry = True
        if plane and plane != MAIN:
            if plane in MANUAL_LANE_NAMES and prole != "worker":
                anc_manual_lanes.append(plane)
            else:
                anc_worker_lanes.append(plane)
            from_ancestry = True
        elif plane == MAIN:
            orch_seen = True
            from_ancestry = True
        pid = _proc_parent_pid(pid)

    env_is_manual = env_lane in MANUAL_LANE_NAMES and env_role in ("", "manual")
    if anc_worker_roles or anc_worker_lanes or env_role == "worker" or (env_lane and env_lane != MAIN and not env_is_manual):
        eff_lane = anc_worker_lanes[-1] if anc_worker_lanes else env_lane
        eff_role = "worker"
    elif anc_manual_lanes or env_is_manual:
        eff_lane = anc_manual_lanes[-1] if anc_manual_lanes else env_lane
        eff_role = "manual"
    elif env_role:
        eff_lane = env_lane
        eff_role = env_role
    elif orch_seen:
        eff_role = "orchestrator"
        eff_lane = env_lane or MAIN
    else:
        eff_lane = env_lane
        eff_role = ""
    return {
        "role": eff_role,
        "lane": eff_lane,
        "in_lane_session": in_lane_session,
        "in_overnight_run": in_overnight_run,
        "from_ancestry": from_ancestry,
    }


def _is_primary_checkout(toplevel: Path | None) -> bool:
    if toplevel is None:
        return False
    try:
        git_dir = _rev_path(toplevel, "--path-format=absolute", "--git-dir").resolve()
        common = _rev_path(toplevel, "--path-format=absolute", "--git-common-dir").resolve()
        dot_git = toplevel / ".git"
    except (LaneError, OSError):
        return False
    return (
        common.name == ".git"
        and git_dir == common
        and toplevel.resolve() == common.parent
        and dot_git.is_dir()
        and not dot_git.is_symlink()
    )


def check_staged(cwd: Path, replay: bool = False) -> int:
    """Judge the staged commit on every path the index changes against HEAD. Two things are not told apart from
    that: a rebase's own commit of a clean pick (`replay`) is judged only on who may commit at all, and a merge is
    refused while any lane holds paths, because the index cannot show a lane's incoming change it lost."""
    me = None
    is_worker_checkout = False
    toplevel: Path | None = None
    try:
        toplevel = _rev_path(cwd, "--show-toplevel")
        # The map the commit leaves behind is validated on every path, a merge or rebase included, and as
        # fully as HEAD's is (worktrees resolved): a map that does not validate never lands, because every
        # later commit is judged by it.
        proposed, reasons, refused = None, [], 1
        clean = replay and replaying(toplevel)
        changed = staged_paths(toplevel, *([MAP] if clean else []))
        _cm, _me, _cm_err = None, None, None
        try:
            _candidate_map = committed_map(toplevel)
            _candidate_me = committer(_candidate_map, toplevel)
            _cm, _me = _candidate_map, _candidate_me
            is_worker_checkout = _me not in (None, MAIN) and _cm["lanes"].get(_me, {}).get("role") == "worker"
        except GitStalled:
            raise
        except LaneError as exc:
            _cm_err = exc
            try:
                _wm = working_map(toplevel)
                _wm_me = committer(_wm, toplevel)
                is_worker_checkout = _wm_me not in (None, MAIN) and _wm["lanes"].get(_wm_me, {}).get("role") == "worker"
            except GitStalled:
                raise
            except LaneError as wexc:
                # Fallback probe only checks whether this is a worker checkout; missing/broken HEAD map still refuses below.
                _ = wexc
        if MAP in changed:
            staged = _blob(toplevel, f":{MAP}")
            if staged is None:
                raise LaneError(f"this commit deletes {MAP}; every later commit needs it")
            proposed = parse_map(staged)
            trees = lane_trees(proposed, toplevel)
        if _cm is not None:
            lane_map, me = _cm, _me
        else:
            if proposed is None:
                assert _cm_err is not None
                raise _cm_err
            # HEAD's map is broken or not there, so the commit that repairs or adds it is judged by its own,
            # unless a lane has a record: nothing then says which paths that lane holds.
            try:
                recorded = has_records()
            except OSError as exc:
                raise LaneError(f"the lane records cannot be listed ({type(exc).__name__})") from exc
            if recorded:
                raise LaneError(f"HEAD's {MAP} is broken or missing and a lane has a record in {state_dir()}; stop the lane "
                                "and clear its record before repairing the map") from None
            lane_map = proposed
            me = trees.get(toplevel.resolve())
            is_worker_checkout = is_worker_checkout or (me not in (None, MAIN) and lane_map["lanes"].get(me, {}).get("role") == "worker")
        if bus_dir().exists():
            with bus_lock(shared=True):            # a read: the gate may run with the state mounted read-only
                lane_states = states(lane_map)
                leases = dynamic_leases(lane_map, lane_states)
                c_leases, claims_bad = active_claim_leases(self_worktree=toplevel)
        else:
            lane_states = states(lane_map)
            leases = dynamic_leases(lane_map, lane_states)
            c_leases, claims_bad = active_claim_leases(self_worktree=toplevel)
            if bus_dir().exists():
                with bus_lock(shared=True):
                    lane_states = states(lane_map)
                    leases = dynamic_leases(lane_map, lane_states)
                    c_leases, claims_bad = active_claim_leases(self_worktree=toplevel)
        if claims_bad:
            raise LaneError("bus/claims.json cannot be read or is damaged")
        ident = caller_identity()
        env_role = str(ident["role"])
        env_lane = str(ident["lane"])
        manual_lane = manual_lane_for_worktree(toplevel) if me in (None, MAIN) else None
        is_worker_actor = (
            env_role == "worker"
            or (bool(env_lane) and env_lane not in (MAIN, manual_lane))
            or (me not in (None, MAIN) and lane_map["lanes"].get(me, {}).get("role") == "worker")
        )
        override_disallowed = (
            is_worker_actor
            or bool(ident["in_lane_session"])
            or bool(ident["in_overnight_run"])
        )
        if (env_role == "worker" or (env_lane and env_lane not in (MAIN, manual_lane))) and me in (None, MAIN):
            reasons = [f"worker lane environment ({env_lane or env_role}) cannot commit directly to the main checkout"]
        elif env_role == "worker" or (env_lane and env_lane not in (MAIN, manual_lane)):
            if env_lane and env_lane != MAIN and me != env_lane:
                reasons = [f"worker lane environment ({env_lane}) cannot commit in {me}'s checkout"]
        if not reasons and env_role == "orchestrator" and me not in (None, MAIN):
            reasons = [f"orchestrator environment cannot commit in worker lane {me}'s checkout"]
        if not reasons:
            paths = {} if clean else changed
            reasons = judge(lane_map, me, paths, lane_states, {p for p, gone in paths.items() if gone},
                            leases=leases, claim_leases=c_leases, self_owner_override=manual_lane)
        if not reasons and me not in (None, MAIN) and not replaying(toplevel):
            expected_branch = str(lane_map["lanes"][me].get("branch") or "").strip()
            if expected_branch:
                try:
                    cur_branch = _git(toplevel, "symbolic-ref", "--quiet", "--short", "HEAD").decode(
                        "utf-8", errors="replace"
                    ).strip()
                except GitStalled:
                    raise
                except LaneError:
                    cur_branch = ""
                if cur_branch != expected_branch:
                    shown = cur_branch or "(detached)"
                    reasons = [f"lane {me} checkout is on branch {shown!r}, expected {expected_branch!r}"]
        if not reasons and (any_live(lane_states) or any(k != MAIN and v for k, v in c_leases.items())):
            if merging(toplevel):
                reasons = ["no merge commits while a lane is live; rebase instead"]
            elif proposed is not None and proposed != lane_map:
                reasons = [f"{MAP} does not change while a lane is live: its worktree still commits by the old one"]
    except LaneError as exc:
        reasons, refused = [f"the lane check cannot judge this commit: {exc}"], 2
        ident = caller_identity()
        unproven_non_primary = not _is_primary_checkout(toplevel)
        override_disallowed = (
            is_worker_checkout
            or unproven_non_primary
            or ident["role"] == "worker"
            or (bool(ident["lane"]) and ident["lane"] != MAIN)
            or bool(ident["in_lane_session"])
            or bool(ident["in_overnight_run"])
        )
    if not reasons:
        return 0
    if os.environ.get("SKIP_LANE_CHECK") == "1":
        reason = os.environ.get("SKIP_LANE_CHECK_REASON", "").strip()
        if reason:
            if override_disallowed:
                print(
                    "[lane-check] SKIP_LANE_CHECK=1 refused inside worker/lane/overnight session",
                    file=sys.stderr,
                )
            else:
                print(f"[lane-check] SKIP_LANE_CHECK=1 ({reason}): allowed despite: {'; '.join(reasons[:5])}",
                      file=sys.stderr)
                return 0
    who = me or "a tree that is no lane's (judged as main)"
    print(f"[lane-check] BLOCK -- commit by {who} refused:", file=sys.stderr)
    for r in reasons[:20]:
        print(f"[lane-check]   {r}", file=sys.stderr)
    if len(reasons) > 20:
        print(f"[lane-check]   (+{len(reasons) - 20} more)", file=sys.stderr)
    print("[lane-check]   Leave a live lane's files to it. Override (stated reason required): "
          "SKIP_LANE_CHECK=1 SKIP_LANE_CHECK_REASON=\"...\"", file=sys.stderr)
    return refused


def _assert_lanes_cli_caller(root: Path, cmd: str, target_lane: str) -> None:
    ident = caller_identity()
    env_role = str(ident["role"])
    env_lane = str(ident["lane"])
    meta_path = bus_dir() / "repo.json"
    if meta_path.exists():
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise LaneError(f"bus owner file {meta_path} is unreadable: {exc}") from exc
        if not isinstance(meta, dict):
            raise LaneError(f"bus owner file {meta_path} must be a JSON object")
        owner_common = str(meta.get("common_dir") or "").strip()
        if not owner_common:
            raise LaneError(f"bus owner file {meta_path} has empty common_dir")
        root_common = str(_rev_path(root, "--path-format=absolute", "--git-common-dir").resolve())
        if root_common != owner_common:
            raise LaneError(
                f"bus state under {bus_dir()} belongs to {owner_common}, refusing '{cmd}' from {root_common}"
            )
    if cmd == "clear":
        if env_role == "worker" or (env_lane and env_lane != MAIN):
            raise LaneError(f"worker lane ({env_lane or env_role}) cannot clear lane records")
        try:
            cwd_top = _rev_path(Path.cwd().resolve(), "--show-toplevel")
            cwd_common = _rev_path(Path.cwd().resolve(), "--path-format=absolute", "--git-common-dir").resolve()
            root_common = _rev_path(root, "--path-format=absolute", "--git-common-dir").resolve()
            if cwd_common == root_common:
                t_map = committed_map(cwd_top)
                who = committer(t_map, cwd_top)
                if who not in (None, MAIN):
                    raise LaneError(f"clear cannot be invoked from worker worktree ({who})")
        except LaneError as exc:
            if "worker worktree" in str(exc):
                raise
    elif cmd == "beat":
        if env_role == "orchestrator":
            raise LaneError("orchestrator environment cannot call lanes.py beat on a worker lane")
        if env_lane and env_lane != target_lane:
            raise LaneError(f"lane {env_lane} cannot call lanes.py beat for {target_lane}")


# -------------------------------------------------------------------------------------------------
# Lane lifecycle: the four Antigravity lanes' writers, heartbeats and tmux sessions.
#
# Reality is read, never remembered. Every process a launch starts (a lane's writer pane, its heartbeat)
# carries LIFE_TAG = "<kind>:<lane>:<token>" and IMPOSSIBLE_OS_PRIMARY_ROOT in its environment, and so
# does the tmux session made for it, under a name made for that launch. reconcile() reads what exists
# (tagged processes confirmed by PID plus /proc start time, tagged sessions on the servers they live
# on), rewrites the lane's one record (sessions/<lane>/life.json, replaced atomically) to match, and
# removes the launcher's sessions nothing of ours runs in any more. Every command takes the lane's lock,
# reconciles first, then acts in steps that are each safe to repeat, so a launcher interrupted at any
# point (SIGINT, SIGTERM, SIGKILL between any two lines) or a writer that crashes is repaired by the next
# command. Only sessions tagged with this repository and lane are ever killed, never a window or pane;
# an operator's session (including one carrying a lane's base name) is never touched. Anything that
# cannot be told (an unreadable /proc entry) counts as running, so no second writer is ever started.
# -------------------------------------------------------------------------------------------------
CORE_LANES = (MAIN, "lane-1", "lane-2", "lane-3")       # what `start all` starts: the runner and the builders
HELPER_LANES = ("lane-4", "lane-5", "lane-6", "lane-7", "lane-8")   # optional, each started by hand
TEMP_LANES = TEMP_LANE_NAMES                                     # temporary focus-plan lanes, started by hand
LIFE_LANES = CORE_LANES + HELPER_LANES + TEMP_LANES


def _mapped_lanes(names: tuple[str, ...]) -> tuple[str, ...]:
    """NAMES in the map's order of LIFE_LANES, without a helper lane the map does not define (a map with no
    helpers is valid, and `all` then means the four lanes it has)."""
    try:
        defined = set(working_map(LIFE_ROOT)["lanes"])
    except LaneError:
        defined = set()   # fail-direction: an unreadable map still reaches every lane that has a life record
    return tuple(n for n in names if n in CORE_LANES or n in defined or (life_dir(n) / "life.json").exists())
LIFE_TAG = "IMPOSSIBLE_OS_LANE_PROC"
LIFE_SESSION_TAG = "IMPOSSIBLE_OS_LANE_SESSION_NAME"
LIFE_ROOT = Path(__file__).resolve().parent.parent
_LIFE_SESSION_RE = re.compile(r"^impossible-os-(?:orchestrator|lane-(?:[1-8]|1[1-4]))(?:-heartbeat)?-\d{14}-[0-9a-f]{4,8}$")
STOPPED = 10                                         # tick: the lane is disarmed, the heartbeat ends
ALIVE, DEAD, UNKNOWN = "alive", "dead", "unknown"


class LifeError(LaneError):
    """A refusal a lane command reports: exit 1, or CODE (2 for usage and single-lane conflicts, 3 for
    "no running writer", which a broadcast skips)."""

    def __init__(self, msg: str, code: int = 1):
        super().__init__(msg)
        self.code = code


def _step(name: str) -> None:
    """A step boundary. LANE_LIFE_TRACE lists the steps a command passes; LANE_LIFE_FAULT=<step>:<SIG>
    interrupts the command there with that signal (the interruption regression drives every step)."""
    trace = os.environ.get("LANE_LIFE_TRACE")
    if trace:
        with open(trace, "a", encoding="utf-8") as fh:
            fh.write(name + "\n")
    fault = os.environ.get("LANE_LIFE_FAULT", "")
    if fault and fault.rsplit(":", 1)[0] == name:
        os.kill(os.getpid(), getattr(signal, fault.rsplit(":", 1)[1]))


def life_dir(lane: str) -> Path:
    return state_dir() / "sessions" / lane


# A stop names its target lanes in one atomic write before any of them is touched, so a stop of several
# lanes interrupted partway is finished lane by lane by whichever command reconciles each next.
def _stop_request_path() -> Path:
    """This repository's own stop request: clones sharing a state directory never read each other's."""
    root = hashlib.sha256(str(LIFE_ROOT).encode()).hexdigest()[:16]
    return state_dir() / "sessions" / f"stop-request-{root}.json"


def _ascii_digits(v: str) -> bool:
    """A non-empty run of ASCII digits: what int() accepts here. str.isdigit() also accepts digits such as
    "\u00b2" that int() refuses, which would turn a refusal into a crash."""
    return re.fullmatch(r"[0-9]+", v) is not None


def _stop_journal() -> dict:
    """The stop journal: {"at": {lane: gen} (pending stops), "last": {lane: gen} (each lane's latest stop,
    kept after it is finished), "gen": N}. A generation is a counter the journal increments under its lock,
    never a clock, so the order a start and a stop are compared in survives a clock change, and the file is
    never deleted, so the counter never restarts (the single-transaction lane lifecycle). A journal in the shape before the
    counter ({"at", "root"} with time_ns stamps) reads as its own pending stops and continues from the
    largest stamp. One that cannot be read, or names anything but known lanes, is an error to fix, never a
    reason to stop lanes nobody named."""
    path = _stop_request_path()
    try:                                             # a FIFO or a huge file in its place never blocks a stop
        data = json.loads(_read_record(path).decode("utf-8"))
    except FileNotFoundError:
        return {"at": {}, "last": {}, "gen": 0, "integrator_gen": 0}
    except (OSError, ValueError) as exc:
        raise LifeError(f"cannot read the stop request {path} ({exc}); fix or remove it, then retry") from None
    def lanes_ok(m) -> bool:
        return isinstance(m, dict) and all(k in LIFE_LANES and type(v) is int and v > 0 for k, v in m.items())
    if not isinstance(data, dict) or data.get("root") != str(LIFE_ROOT) or not lanes_ok(data.get("at")):
        raise LifeError(f"the stop request {path} is not one a lane command writes; fix or remove it, then retry")
    if set(data) == {"at", "root"}:                   # the shape before the counter
        at = data["at"]
        return {"at": dict(at), "last": dict(at), "gen": max(at.values(), default=0), "integrator_gen": 0}
    ig = data.get("integrator_gen", 0)
    if not ({"at", "last", "gen", "root"} <= set(data) <= {"at", "last", "gen", "root", "integrator_gen"}) \
            or not lanes_ok(data.get("last")) \
            or type(data.get("gen")) is not int or data["gen"] < 0 \
            or type(ig) is not int or ig < 0 or ig > data["gen"] \
            or any(v > data["gen"] for v in (*data["at"].values(), *data["last"].values())):
        raise LifeError(f"the stop request {path} is not one a lane command writes; fix or remove it, then retry")
    return {"at": data["at"], "last": data["last"], "gen": data["gen"], "integrator_gen": ig}


def _stop_request_at() -> dict[str, int]:
    """Each lane a pending stop names, with the generation it was last requested at."""
    return _stop_journal()["at"]


def _stop_gen() -> int:
    """The journal's generation now: a start records it on entry, and a stop requested after that has a
    larger one."""
    return _stop_journal()["gen"]


def _stop_last(lane: str) -> int:
    """The generation of LANE's latest stop request, finished or not (0 if it was never stopped)."""
    return _stop_journal()["last"].get(lane, 0)


def _stop_request() -> set[str]:
    """The lanes a pending stop names."""
    return set(_stop_request_at())


def _stop_request_update(add: tuple[str, ...] = (), drop: str = "", upto: int = 0, *, clear_integrator: bool = False) -> int:
    """Name every lane in ADD in the pending stop in ONE write, at one new generation (so a start that
    began earlier can tell this stop came after it), or remove DROP from the pending stops once the stop
    requested at UPTO is finished: one requested later is a newer stop, and stays for whoever finishes it.
    Each lane's latest generation is kept after its stop is finished. Returns the generation written."""
    with _flock(state_dir() / "locks" / "stop-request.lock", 10, "the stop request lock"):
        return _stop_request_write(add, drop, upto, clear_integrator=clear_integrator)


def _stop_request_write(add: tuple[str, ...] = (), drop: str = "", upto: int = 0, *, clear_integrator: bool = False) -> int:
    """_stop_request_update's write, for a caller that already holds the journal lock."""
    j = _stop_journal()
    at, last, gen, ig = dict(j["at"]), dict(j["last"]), j["gen"], j["integrator_gen"]
    if add:
        gen += 1
        at.update({one: gen for one in add})
        last.update({one: gen for one in add})
        ig = gen  # atomic with the stop publication: every stop reconciles integrator state
    if drop and at.get(drop, 0) <= upto:
        at.pop(drop, None)
    if clear_integrator and (upto == 0 or ig <= upto):
        ig = 0
    if (at, last, gen, ig) != (j["at"], j["last"], j["gen"], j["integrator_gen"]):
        payload = {"at": dict(sorted(at.items())), "gen": gen, "last": dict(sorted(last.items())), "root": str(LIFE_ROOT)}
        if ig:
            payload["integrator_gen"] = ig
        _atomic_write(_stop_request_path(), json.dumps(payload, sort_keys=True) + "\n")
    return gen


def _atomic_write(path: Path, text: str) -> None:
    """Write once: a temp file in the same directory, fsync, rename over the old one, fsync the directory."""
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.{secrets.token_hex(4)}.tmp")
    try:
        with open(tmp, "w", encoding="utf-8") as fh:
            fh.write(text)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp, path)
    finally:
        with contextlib.suppress(FileNotFoundError):
            tmp.unlink()
    dfd = os.open(path.parent, os.O_RDONLY)
    try:
        os.fsync(dfd)
    finally:
        os.close(dfd)


# --- one deadline per command (the single-transaction lane lifecycle) -------------------------------------------------
# Every lane command is its own process and sets one absolute deadline at entry (lane_main); every wait it
# makes (locks, tmux calls, process teardown, polling sleeps) takes at most the time left, so no command
# waits past its budget. On expiry the command refuses (exit 2) and leaves what it did not finish in place
# (ownership, claims, the stop request) for the next command.
_DEADLINE: float | None = None


def _set_deadline(secs: float) -> None:
    global _DEADLINE
    _DEADLINE = time.monotonic() + secs


def _left(cap: float | None = None) -> float:
    """Seconds this command may still wait, at most CAP (CAP itself when no deadline is set)."""
    if _DEADLINE is None:
        return cap if cap is not None else float("inf")
    left = max(0.0, _DEADLINE - time.monotonic())
    return left if cap is None else min(cap, left)


def _expired() -> bool:
    return _DEADLINE is not None and time.monotonic() >= _DEADLINE


def _run_bounded(cmd: list[str], cap: float, what: str, **kw) -> subprocess.CompletedProcess:
    """subprocess.run of a lifecycle helper (git, the bus, the phase guard) bounded by CAP and by this
    command's deadline; an expiry is the lifecycle's own timeout refusal (exit 2), so the stop loop keeps
    its recovery owner instead of losing a TimeoutExpired (section 75 round 1)."""
    budget = _left(cap)
    if budget <= 0:
        raise LifeError(f"{what}: this command's deadline passed before it could run; run the command again", 2)
    try:
        return subprocess.run(cmd, timeout=budget, **kw)
    except subprocess.TimeoutExpired:
        raise LifeError(f"{what} did not finish within this command's deadline; run the command again", 2) from None


@contextlib.contextmanager
def _flock(path: Path, timeout: float, what: str):
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        end = time.monotonic() + _left(timeout)
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    raise LifeError(f"timed out waiting for {what} ({path})", 2) from None
                time.sleep(min(0.05, max(end - time.monotonic(), 0.0)))
        yield
    finally:
        os.close(fd)                                # closing the descriptor releases the lock


def lane_lock(lane: str, timeout: float = 10.0):
    """The lane's lock: every lifecycle command and the writer pane's own registration hold it."""
    return _flock(state_dir() / "locks" / f"{lane}.lock", timeout, f"the {lane} lane lock")


def main_runner_lock(timeout: float = 10.0):
    """The single-lane runner's lock (run-common.sh run_acquire_main_lock), shared with run.sh."""
    path = Path(os.environ.get("RUN_MAIN_LOCK") or (state_dir().parent / "main-runner.lock"))
    return _flock(path, timeout, "the main runner lock")


# --- processes ------------------------------------------------------------------------------------
def _proc_root() -> Path:
    return Path(os.environ.get("LANE_WRITER_PROC", "/proc"))


def proc_identity(pid) -> tuple[str, str]:
    """(ALIVE, start time) for a running PID; DEAD when it is gone or has exited (a zombie); UNKNOWN when
    that cannot be told (no /proc, an entry that exists but cannot be read or parsed)."""
    if not _pid_ok(pid):
        return UNKNOWN, ""
    root = _proc_root()
    if not (root / "self").is_dir():
        return UNKNOWN, ""
    if not (root / str(pid)).exists():
        return DEAD, ""
    try:
        line = (root / str(pid) / "stat").read_text(encoding="utf-8", errors="replace")
    except (FileNotFoundError, ProcessLookupError):  # it exited between the check and the read (ESRCH)
        return DEAD, ""
    except OSError:
        # Gone by now is gone; only an entry that is still there and cannot be read is "cannot tell".
        return (UNKNOWN, "") if (root / str(pid)).exists() else (DEAD, "")
    parts = line.rsplit(") ", 1)
    fields = parts[1].split() if len(parts) == 2 else []
    if len(fields) < 20 or not _ascii_digits(fields[19]):
        return UNKNOWN, ""
    if fields[0] in ("Z", "X"):
        return DEAD, ""
    return ALIVE, fields[19]


def proc_state(pid, start: str) -> str:
    """ALIVE while PID runs with START; DEAD when gone or the PID now belongs to another process."""
    state, now = proc_identity(pid)
    if state == ALIVE and now != start:
        return DEAD
    return state


def stop_proc(pid, start: str, wait: float) -> str:
    """TERM, then KILL after WAIT: DEAD once confirmed gone; UNKNOWN if it cannot be told (never
    signalled); ALIVE if it survived both."""
    for sig in (signal.SIGTERM, signal.SIGKILL):
        state = proc_state(pid, start)
        if state != ALIVE:
            return state
        with contextlib.suppress(ProcessLookupError, PermissionError):     # gone between check and signal
            os.kill(pid, sig)
        end = time.monotonic() + wait
        while time.monotonic() < end:
            if proc_state(pid, start) != ALIVE:
                return proc_state(pid, start)
            time.sleep(0.1)
    return proc_state(pid, start)


def _stop_batch(procs: list[dict], wait: float, skip_term: bool = False) -> None:
    """Stop PROCS together under one budget: TERM every one still running (its start time checked), wait
    up to WAIT for all of them at once, then KILL whichever survive and wait briefly for those. A batch of
    N helpers costs one grace period, not N."""
    def alive() -> list[dict]:
        return [p for p in procs if proc_state(p["pid"], p["start"]) == ALIVE]
    # Under the command's deadline the TERM wait takes at most half the time left, so KILL and its check
    # always get the rest (at least 1 s): a process that ignores TERM cannot spend every attempt's budget
    # (the single-transaction lane lifecycle). With SKIP_TERM (an earlier attempt already sent TERM) it goes straight to KILL.
    # The KILL wait is computed after TERM and never past the deadline: a process still visible after KILL
    # (uninterruptible I/O) is left for the caller to report, its ownership kept (section 75 round 1).
    for sig in (signal.SIGTERM, signal.SIGKILL):
        if sig == signal.SIGTERM and skip_term:
            continue
        budget = min(wait, _left() / 2) if sig == signal.SIGTERM else _left(2.0)
        left = alive()
        if not left:
            return
        for p in left:
            with contextlib.suppress(ProcessLookupError, PermissionError):  # gone between check and signal
                os.kill(p["pid"], sig)
        end = time.monotonic() + budget
        while time.monotonic() < end and alive():
            time.sleep(min(0.1, max(end - time.monotonic(), 0.0)))


def _environ(pid_dir: Path) -> dict[str, str] | None:
    try:
        raw = (pid_dir / "environ").read_bytes()
    except OSError:
        return None
    if LIFE_TAG.encode() not in raw:
        return None
    out = {}
    for item in raw.split(b"\0"):
        k, sep, v = item.partition(b"=")
        if sep:
            out[k.decode(errors="replace")] = v.decode(errors="replace")
    return out


def _tag_of(pid: int) -> str | None:
    """PID's lifecycle tag with its repository root ("" when it carries none, or when the process has
    gone), or None when its environment stays unreadable while it runs. A process on its way out (a
    writer pane standing down, say) briefly refuses the read while its stat still shows it: that is
    checked, and waited out, rather than reported as "cannot tell"."""
    raw = None
    for _ in range(20):
        try:
            raw = (_proc_root() / str(pid) / "environ").read_bytes()
            break
        except FileNotFoundError:
            return ""
        except OSError:
            if proc_identity(pid)[0] == DEAD:        # it exited (or is a zombie): not a running process
                return ""
            time.sleep(0.05)
    if raw is None:
        return None                                  # alive, and its environment still cannot be read
    env = dict(item.decode(errors="replace").split("=", 1) for item in raw.split(b"\0") if b"=" in item)
    return f"{env.get('IMPOSSIBLE_OS_PRIMARY_ROOT', '')}|{env.get(LIFE_TAG, '')}"


def tagged_processes(lane: str) -> list[dict]:
    """The running processes of this repository's launches for LANE, top-most of each tag (a writer's or
    heartbeat's children carry the same tag and are left out)."""
    found: dict[int, dict] = {}
    for d in _proc_root().glob("[0-9]*"):
        env = _environ(d)
        if not env or env.get("IMPOSSIBLE_OS_PRIMARY_ROOT") != str(LIFE_ROOT):
            continue
        kind, _, rest = env.get(LIFE_TAG, "").partition(":")
        tag_lane, _, token = rest.partition(":")
        if tag_lane != lane or kind not in ("writer", "heartbeat"):
            continue
        state, start = proc_identity(int(d.name))
        if state != ALIVE:
            continue
        try:
            ppid = int((d / "stat").read_text().rsplit(") ", 1)[1].split()[1])
        except (OSError, ValueError, IndexError):
            ppid = 0
        found[int(d.name)] = {"pid": int(d.name), "start": start, "kind": kind, "token": token, "ppid": ppid,
                              "session": env.get(LIFE_SESSION_TAG, ""), "pane": env.get("TMUX_PANE", ""),
                              "socket": env.get("TMUX", "").split(",")[0], "tag": env.get(LIFE_TAG)}
    return [p for p in found.values() if not (p["ppid"] in found and found[p["ppid"]]["tag"] == p["tag"])]


# --- tmux -----------------------------------------------------------------------------------------
def _tmux(socket: str, *args: str, timeout: float = 10.0) -> subprocess.CompletedProcess:
    cmd = ["tmux", *(["-S", socket] if socket else []), *args]
    budget = _left(timeout)
    if budget <= 0:                                 # the command's deadline has passed: nothing is asked
        return subprocess.CompletedProcess(cmd, 125, "", "the command's deadline has passed")
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=budget)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return subprocess.CompletedProcess(cmd, 125, "", str(exc))


def _absent(r: subprocess.CompletedProcess) -> bool:
    """Whether tmux itself said the server or session is not there. A timeout (125), a permission error or
    any other reply is not absence: the caller cannot tell, and keeps what it owns (section 75 round 1).
    The reply must be one of tmux's own diagnostics as a whole line, its errno last: a phrase inside a
    socket path ("/tmp/no server running/s ... (Permission denied)") is not one (section 75 round 3)."""
    if r.returncode == 0 or r.returncode == 125:
        return False
    lines = (r.stderr or "").strip().splitlines()
    if len(lines) != 1:
        return False
    line = lines[0]
    return line.startswith(("can't find session: ", "no server running on ", "session not found")) \
        or (line.startswith("error connecting to ") and line.endswith(" (No such file or directory)"))


def _session_tags(socket: str, name: str) -> dict[str, str] | None:
    r = _tmux(socket, "show-environment", "-t", f"={name}")
    if r.returncode != 0:
        return None
    return dict(ln.split("=", 1) for ln in r.stdout.splitlines() if "=" in ln and not ln.startswith("-"))


# One command reads each tmux server once (the single-transaction lane lifecycle: `status all` and a heartbeat round made about
# 72 calls, 18 per lane). The inventory lives for the command (each command is its own process) and only
# serves reconcile's read of what exists; a teardown always lists afresh (lane_sessions(..., fresh=True)),
# so a session started after the listing is never missed when a stop decides the lane is down.
_INVENTORY: dict[str, list[str] | None] = {}
_TAGS: dict[tuple[str, str], dict[str, str] | None] = {}


def _listing(socket: str, fresh: bool) -> tuple[subprocess.CompletedProcess | None, list[str]]:
    if not fresh and socket in _INVENTORY:
        names = _INVENTORY[socket]
        return None, names if names is not None else []
    r = _tmux(socket, "list-sessions", "-F", "#{session_name}")
    names = r.stdout.splitlines() if r.returncode == 0 else None
    if fresh:
        _INVENTORY.pop(socket, None)
        for key in [k for k in _TAGS if k[0] == socket]:
            _TAGS.pop(key, None)
    elif r.returncode == 0 or "no server running" in r.stderr:
        _INVENTORY[socket] = names
    return r, names or []


def _tags_of(socket: str, name: str, fresh: bool) -> dict[str, str] | None:
    if not fresh and (socket, name) in _TAGS:
        return _TAGS[(socket, name)]
    tags = _session_tags(socket, name)
    if not fresh and tags is not None:
        _TAGS[(socket, name)] = tags
    return tags


def lane_sessions(lane: str, sockets: set[str], fresh: bool = False) -> list[dict] | None:
    """The tmux sessions launches of this repository made for LANE, on every server named in SOCKETS and
    the caller's own; None when a server that has a socket cannot be asked (then nothing is decided).
    FRESH asks each server again (every teardown does); otherwise this command's inventory serves."""
    out = []
    for socket in sorted(sockets | {""}):
        if socket and not os.path.exists(socket):
            continue                                # that server has ended, and its sessions with it
        r, names = _listing(socket, fresh)
        if r is not None and r.returncode != 0:
            if not _absent(r):                       # the server did not say it is gone: cannot be told
                return None
            continue
        for name in names:                           # a name is the whole line: it may hold spaces
            if not _LIFE_SESSION_RE.match(name):
                continue                            # never a session this launcher did not name
            tags = _tags_of(socket, name, fresh)
            if tags is None:
                if _absent(_tmux(socket, "has-session", "-t", f"={name}")):
                    continue                        # it ended between the listing and the read (its processes,
                                                    # if any live on, are still found by their tag and stopped)
                return None
            kind, _, rest = tags.get(LIFE_TAG, "").partition(":")
            if tags.get("IMPOSSIBLE_OS_PRIMARY_ROOT") == str(LIFE_ROOT) and rest.partition(":")[0] == lane:
                out.append({"name": name, "socket": socket, "kind": kind, "token": rest.partition(":")[2]})
    return out


def kill_session(socket: str, name: str) -> bool:
    """Kill one launcher session by its exact name on its own server; True once tmux says it is gone."""
    r = _tmux(socket, "has-session", "-t", f"={name}")
    if _absent(r):
        return True
    if r.returncode != 0:
        return False                                 # cannot be told: not gone
    _tmux(socket, "kill-session", "-t", f"={name}")
    return _absent(_tmux(socket, "has-session", "-t", f"={name}"))


def pane_pids(socket: str, name: str) -> set[int] | None:
    """The pane processes of session NAME: empty when the session (or its server) is gone, None when
    that cannot be told."""
    r = _tmux(socket, "list-panes", "-s", "-t", f"={name}", "-F", "#{pane_pid}")
    if r.returncode == 0:
        return {int(x) for x in r.stdout.split() if _ascii_digits(x)}
    if socket and not os.path.exists(socket):
        return set()                                 # no server on that socket: no session, no panes
    ls = _tmux(socket, "list-sessions", "-F", "#{session_name}")
    if ls.returncode == 0:
        return set() if name not in ls.stdout.splitlines() else None
    return set() if _absent(ls) else None


# --- the record -----------------------------------------------------------------------------------
def read_life(lane: str) -> tuple[dict, bool]:
    """The lane's record and whether it was malformed (then reconcile rebuilds it from what exists)."""
    path = life_dir(lane) / "life.json"
    try:                                             # bounded, nonblocking: never a FIFO's open
        data = json.loads(_read_record(path).decode("utf-8"))
    except FileNotFoundError:
        return {}, False
    except (OSError, ValueError):
        return {}, True
    return _valid_life(data) if isinstance(data, dict) else ({}, True)


# The record's schema: every field the lifecycle writes, each with the one check a value must pass. A
# field that fails its check, or that the schema does not name, is dropped, and reconcile rebuilds it
# from what exists, so no value a lane tool reads later can be of a shape it cannot handle.
def _is_bool(v) -> bool:
    return isinstance(v, bool)


def _is_str(v) -> bool:
    """A string a lane command can hand to a subprocess: no NUL, and encodable as an OS argument (an
    unpaired surrogate from a JSON escape is not)."""
    if not isinstance(v, str) or "\x00" in v:
        return False
    try:
        os.fsencode(v)
    except UnicodeEncodeError:
        return False
    return True


def _is_int(v, lo: int = 0, hi: int = 1 << 62) -> bool:
    return isinstance(v, int) and not isinstance(v, bool) and lo <= v <= hi


def _is_time(v) -> bool:
    """A wall-clock time in seconds: a finite number no later than the year 9999 (an integer is compared
    as an integer: converting a huge one to a float would raise)."""
    if isinstance(v, bool):
        return False
    if isinstance(v, int):
        return 0 <= v < 253402300800
    return isinstance(v, float) and math.isfinite(v) and 0 <= v < 253402300800


def _is_pid(v) -> bool:
    return _is_int(v, 1, PID_MAX)


def _is_start(v) -> bool:
    return isinstance(v, str) and _ascii_digits(v) and len(v) <= 20


_ENTRY = {"pid": lambda v: v is None or _is_pid(v), "start": _is_start, "token": _is_str, "session": _is_str,
          "socket": _is_str, "pane": lambda v: v is None or _is_str(v), "launcher_pid": _is_pid,
          "launcher_start": _is_start}
# The two shapes an entry can have: a registered process, and a launch that has not registered yet.
_REGISTERED = ("pid", "start", "token", "session", "socket")
_PENDING = ("token", "session", "socket", "launcher_pid", "launcher_start")
_RECOVERY = {"deaths": lambda v: _is_int(v, 0, 1 << 20), "wait_until": _is_time, "last_restart": _is_time,
             "escalated": _is_bool}


def _entry_ok(v) -> bool:
    if v is None:
        return True
    if not isinstance(v, dict) or not all(k in _ENTRY and _ENTRY[k](x) for k, x in v.items()):
        return False
    return all(v.get(f) is not None for f in (_REGISTERED if v.get("pid") is not None else _PENDING))


_LIFE = {"armed": _is_bool, "armed_at": _is_time, "engine": _is_str, "path": _is_str, "root": _is_str,
         "model": _is_str, "tick_secs": lambda v: _is_int(v, 1, TICK_SECS_MAX),
         "sockets": lambda v: isinstance(v, list) and all(_is_str(x) for x in v),
         "phase_clear_owed": _is_bool, "stopping": _is_bool, "writer_uncertain": _is_bool,
         "heartbeat_uncertain": _is_bool, "writer_term_sent": _is_bool, "heartbeat_term_sent": _is_bool,
         "writer": _entry_ok, "heartbeat": _entry_ok,
         "recovery": lambda v: isinstance(v, dict) and all(k in _RECOVERY and _RECOVERY[k](x) for k, x in v.items())}


def _valid_life(data: dict) -> tuple[dict, bool]:
    """DATA with every field that fails the schema dropped, and whether anything was dropped."""
    life = {k: v for k, v in data.items() if k in _LIFE and _LIFE[k](v)}
    return life, len(life) != len(data)


def write_life(lane: str, life: dict) -> None:
    _atomic_write(life_dir(lane) / "life.json", json.dumps(life, indent=2, sort_keys=True) + "\n")


def life_armed(lane: str) -> tuple[bool, float]:
    """Whether LANE is armed and since when (read without reconciling: for the bus's recovery window)."""
    life, _ = read_life(lane)
    return bool(life.get("armed")), float(life.get("armed_at") or 0)


def _proc_entry(p: dict) -> dict:
    return {k: p[k] for k in ("pid", "start", "token", "session", "socket", "pane")}


def reconcile(lane: str, supervise: bool = False, finish_stop: bool = True, began: int | None = None) -> dict:
    """Make the lane's record match what exists, then return it. The caller holds the lane's lock. With
    SUPERVISE (a command that uses the lane), an armed lane whose heartbeat is gone gets a new one, so a
    start interrupted before its heartbeat existed never leaves a writer without supervision."""
    life, malformed = read_life(lane)
    if life.get("root") not in (None, str(LIFE_ROOT)):
        raise LifeError(f"{lane}'s lifecycle record belongs to {life.get('root')}, not {LIFE_ROOT}")
    before = json.dumps(life, sort_keys=True)
    procs = tagged_processes(lane)
    for kind in ("writer", "heartbeat"):
        rec = life.get(kind) if isinstance(life.get(kind), dict) else None
        state = proc_state(rec["pid"], str(rec.get("start", ""))) if rec and rec.get("pid") else DEAD
        if state == ALIVE:
            # A live PID is this lane's only while it carries this lane's tag; where to reach and stop it
            # is read from the process, never from the record, so a stale or copied field cannot direct
            # input or teardown at another lane.
            own = [p for p in procs if p["pid"] == rec["pid"] and p["kind"] == kind]
            tagged = _tag_of(rec["pid"])
            if own:
                life.pop(f"{kind}_uncertain", None)
                life[kind] = {**rec, **_proc_entry(own[0])}
                continue
            if tagged is None:                       # its environment cannot be read: cannot be told
                life[f"{kind}_uncertain"] = True
                _log(lane, f"{kind} {rec['pid']} of {lane} runs but its environment cannot be read")
                continue
            rec, state = None, DEAD                  # another lane's or nobody's: not this entry's process
        if state == ALIVE:
            continue
        if state == UNKNOWN:
            life[f"{kind}_uncertain"] = True       # cannot be told: counts as running, nothing starts
            _log(lane, f"{kind} {rec['pid']} of {lane}: its /proc entry cannot be read")
            continue
        life.pop(f"{kind}_uncertain", None)
        # A candidate is a tagged process that is the pane process of its own tagged session; a tagged
        # helper a crashed writer left behind carries the tag too, and is never adopted.
        cands, unsure = [], []
        for p in (p for p in procs if p["kind"] == kind):
            pids = pane_pids(p["socket"], p["session"])
            if pids is None:
                unsure.append(p)
            elif p["pid"] in pids:
                cands.append(p)
        mine = [p for p in cands if rec and rec.get("token") and p["token"] == rec.get("token")]
        if mine:
            life[kind] = {**(rec or {}), **_proc_entry(mine[0])}
        elif unsure or len(cands) > 1:
            life[f"{kind}_uncertain"] = True       # cannot tell, or more than one: nothing starts or is killed
            _log(lane, f"{kind} for {lane} cannot be told: " + ", ".join(
                f"{p['pid']} in {p['session']!r}{' (session unlistable)' if p in unsure else ''}" for p in unsure + cands))
        elif len(cands) == 1:
            life[kind] = _proc_entry(cands[0])
        elif rec and rec.get("token") and not rec.get("pid"):
            life[kind] = None if proc_state(rec.get("launcher_pid"), str(rec.get("launcher_start", ""))) != ALIVE \
                else rec
        else:
            life[kind] = None
    if "armed" not in life:
        life["armed"] = bool(life.get("writer") or life.get("heartbeat"))
    _remove_orphan_sessions(lane, life, procs)
    life["root"] = str(LIFE_ROOT)
    empty = not before.strip("{}") and not any(life.get(k) for k in ("armed", "writer", "heartbeat", "stopping"))
    if (json.dumps(life, sort_keys=True) != before or malformed) and not empty:
        write_life(lane, life)                      # a lane with nothing gets no record: no root is claimed
    if not finish_stop:                              # a heartbeat tick: a stopping lane is the stop's to finish
        return life
    # The request is read once: the stop this reconcile finishes is exactly the one it read, so a start
    # (BEGAN) decides on that stop, and a newer one published meanwhile stays in the request.
    requested_at = _stop_request_at().get(lane, 0)
    if not life.get("stopping") and requested_at:
        nothing = not any(life.get(k) for k in ("armed", "writer", "heartbeat", "writer_uncertain",
                                                "heartbeat_uncertain", "phase_clear_owed")) \
            and not procs and not _bus_holds(lane)
        if nothing and lane == MAIN and _claude_main_or_unknown() is not False:
            # A claude main's request is the runner stop's to finish (life_stop takes it out only once
            # run.sh stop succeeded); with no four-lane state left there is nothing here to tear down.
            return life
        if nothing:                                  # nothing to stop: no record is written, none can strand
            _stop_request_update(drop=lane, upto=requested_at)
            _yield_to_newer_stop(lane, requested_at, began)
            return life
        _mark_stopping(lane, life)
    if life.get("stopping"):
        _finish_stop(lane, life)                    # an interrupted stop: nothing else acts on a stopping lane
        # A claude main's request stays after its four-lane teardown: only the path that also stopped its
        # runner (life_stop, _finish_pending) settles it, so main is never acknowledged with the runner live
        # (section 75 round 1).
        if not (lane == MAIN and _claude_main_or_unknown() is not False):
            _stop_request_update(drop=lane, upto=requested_at)
        _yield_to_newer_stop(lane, requested_at, began)
    elif supervise and life.get("armed") and not life.get("heartbeat") and not life.get("heartbeat_uncertain"):
        try:
            _ensure_heartbeat(lane, life)
            _log(lane, f"restored the heartbeat of armed lane {lane}")
        except LifeError as exc:
            _log(lane, f"could not restore the heartbeat of armed lane {lane}: {exc}")
    return life


def _yield_to_newer_stop(lane: str, requested_at: int, began: int | None) -> None:
    """A start (one that BEGAN then) that just finished a stop requested after it began refuses: that stop
    came last, so the lane stays stopped."""
    if began is not None and requested_at > began:
        raise LifeError(f"a stop of {lane} was requested after this start began; {lane} stays stopped")


def _remove_orphan_sessions(lane: str, life: dict, procs: list[dict]) -> None:
    keep = {(life[k].get("socket", ""), life[k]["session"]) for k in ("writer", "heartbeat")
            if isinstance(life.get(k), dict) and life[k].get("session")}
    if any(life.get(f"{k}_uncertain") for k in ("writer", "heartbeat")):
        return                                      # nothing is removed while anything is uncertain
    keep |= {(p["socket"], p["session"]) for p in procs}
    sockets = {s for s, _ in keep if s} | {life[k].get("socket", "") for k in ("writer", "heartbeat")
                                           if isinstance(life.get(k), dict)}
    sockets |= set(life.get("sockets") or [])
    found = lane_sessions(lane, {s for s in sockets if s})
    if found is None:
        return
    keep_names = {name for _socket, name in keep}   # a launch's name is unique, whichever socket listed it
    for s in found:
        if s["name"] not in keep_names:
            kill_session(s["socket"], s["name"])
    life["sockets"] = sorted({s["socket"] for s in found if s["socket"]} | {s for s in sockets if s and os.path.exists(s)})


def _running(life: dict, kind: str) -> str:
    if life.get(f"{kind}_uncertain"):
        return UNKNOWN
    return ALIVE if isinstance(life.get(kind), dict) and life[kind].get("pid") else DEAD

# --- launching ------------------------------------------------------------------------------------
def _lane_cfg(lane_map: dict, lane: str) -> dict:
    cfg = lane_map["lanes"].get(lane)
    if not cfg:
        raise LifeError(f"lane {lane!r} is not in {MAP}")
    return cfg


def _worktree(lane_map: dict, lane: str) -> Path:
    return Path(os.path.realpath(LIFE_ROOT / _lane_cfg(lane_map, lane)["worktree"]))


def _branch(lane_map: dict, lane: str) -> str:
    return str(_lane_cfg(lane_map, lane).get("branch") or (MAIN if lane == MAIN else f"lane/{lane}"))


def _session_base(lane: str) -> str:
    return "impossible-os-orchestrator" if lane == MAIN else f"impossible-os-{lane}"


def new_session_name(lane: str, kind: str) -> str:
    base = _session_base(lane) + ("-heartbeat" if kind == "heartbeat" else "")
    return f"{base}-{time.strftime('%Y%m%d%H%M%S')}-{secrets.token_hex(2)}"


def _orchestrator_model(model: str) -> bool:
    return model == "gemini-pro-orchestrator" or model.startswith("gemini-pro-orchestrator-")


def _model_for(lane_map: dict, lane: str, engine: str | None = None) -> str:
    if os.environ.get("LANE_MODEL_OVERRIDE"):
        return os.environ["LANE_MODEL_OVERRIDE"]
    cfg = _lane_cfg(lane_map, lane)
    eng = engine or str(cfg.get("engine", ""))
    models = cfg.get("models")
    if isinstance(models, dict) and eng in models:
        mapped = str(models[eng])
    else:
        mapped = str(cfg.get("model", ""))
    if eng != "agy" or not _orchestrator_model(mapped):  # a plain model (gemini-4-neon-medium) is launched as named
        return mapped

    def orchestrator(val) -> str:
        low = val.strip().lower() if isinstance(val, str) else ""
        if low == "gemini-pro-orchestrator" or low.startswith("gemini-pro-orchestrator-"):
            return val.strip()
        for word, model in (("neon", "gemini-pro-orchestrator-neon"), ("argon", "gemini-pro-orchestrator-argon"),
                            ("carbon", "gemini-pro-orchestrator"), ("orchestrator", "gemini-pro-orchestrator")):
            if word in low and (word != "orchestrator" or low == "orchestrator"):
                return model
        return ""

    settings = Path(os.environ.get("AGY_SETTINGS_PATH") or Path.home() / ".gemini/antigravity-cli/settings.json")
    with contextlib.suppress(OSError, ValueError):     # unreadable settings: the map's model applies
        data = json.loads(settings.read_text(encoding="utf-8"))
        if isinstance(data, dict):
            orch = data.get("orchestrator")
            picked = orchestrator(orch.get("planner")) if isinstance(orch, dict) else ""
            if not picked and isinstance(data.get("model"), str) and "orchestrator" in data["model"].lower():
                picked = orchestrator(data["model"])
            if picked:
                return picked
    return str(_lane_cfg(lane_map, lane).get("model", ""))


def _prompt(lane_map: dict, lane: str, mode: str, engine: str = "") -> str:
    name = "orchestrator.md" if lane == MAIN else "worker.md"
    role_text = (LIFE_ROOT / "docs/infrastructure/lane-prompts" / name).read_text(encoding="utf-8")
    if lane == MAIN:
        extra = ("Session resumed. Check python3 scripts/lane_bus.py status --json, poll main --ack, and continue "
                 "orchestrating integration, dispatch, ecosystem requests, and solo work." if mode == "resume" else
                 "Start the Orchestrator loop now: inspect python3 scripts/lane_bus.py status --json and poll main "
                 "--ack, integrate any ready worker handoffs, keep live workers busy, bridge any Heliograph/SDK/Brand "
                 "work, or run solo work if all workers are offline.")
    elif mode == "resume":
        extra = (f"Session resumed for {lane} in its linked worktree. Run python3 scripts/lane_bus.py poll {lane} "
                 "--ack and continue your worker loop.")
    else:
        extra = (f"Start the worker loop for {lane} now: poll python3 scripts/lane_bus.py poll {lane} --ack, handle "
                 f"landed/fix_request/assign or run claim-next {lane} --repo-root {LIFE_ROOT}, then implement, review "
                 f"with Astra, commit on {_branch(lane_map, lane)}, and hand off.")
    cfg = lane_map["lanes"].get(lane, {})
    if (engine or cfg.get("engine")) == "codex":
        extra += (f" You are a Codex lane. Your sections are reviewed by Astra through scripts/codex-dispatch.sh like "
                  "every lane's, and scripts/plan-advice.sh gives each plan one Gemini look. No hook delivers bus "
                  f"messages to you: run python3 scripts/lane_bus.py poll {lane} --ack before each claim, after each "
                  "commit and whenever you wait.")
    if cfg.get("helper"):
        if lane == "lane-5":
            extra += (f" You are {lane}, a HELPER lane: claim-next gives you your review-debt pile "
                      "(scripts/lane5/pile.py) first, then ready product rows suited to Codex that no other lane owns "
                      "(never kernel, boot, drivers, storage, machinery, pinned rows or hardware/person Needs). "
                      "When it answers waiting-for-admission, main's integration queue or the host's memory is full: "
                      "wait and try again later, do not work around it.")
        else:
            extra += (f" You are {lane}, an optional HELPER lane: claim-next gives you only sections in your pile "
                      f"({', '.join(cfg.get('pile', []))}), then other helpers' piles, never an ordinary plan row. "
                      "When it answers waiting-for-admission, main's integration queue or the host's memory is full: "
                      "wait and try again later, do not work around it.")
    if cfg.get("temporary"):
        extra += (f" You are {lane}, a TEMPORARY focus-plan lane pinned to {', '.join(cfg.get('pin', []))} of "
                  "todo/focus-plan.md: claim-next, claim-section and assign give you only those rows and their review "
                  "follow-ups. When claim-next answers waiting-for-pin, nothing in your pin is ready: wait and poll "
                  "again, never take another row.")
    return f"{role_text}\n\n{extra}"


def _git_ok(cwd: Path, *args: str) -> subprocess.CompletedProcess:
    return _run_bounded(["git", "-C", str(cwd), *args], 30, f"git {args[0] if args else ''}",
                        capture_output=True, text=True, cwd=LIFE_ROOT)


_COMMON: dict[str, str] = {}                          # paths whose common directory git has named, this command


def _common_dir(path: Path) -> str:
    """PATH's git common directory, resolved; "" when git cannot say. Read as bytes and decoded the way the
    OS names files: a directory name need not be UTF-8 (section 75 round 5). A name once given is kept for the
    command, so a caller that resolved it before taking a lock never runs git under it; "" is never kept."""
    if str(path) in _COMMON:
        return _COMMON[str(path)]
    r = _run_bounded(["git", "-C", str(path), "rev-parse", "--path-format=absolute", "--git-common-dir"], 30,
                     "git rev-parse", capture_output=True, cwd=LIFE_ROOT)
    out = r.stdout.removesuffix(b"\n")
    got = os.path.realpath(os.fsdecode(out)) if r.returncode == 0 and out else ""
    if got:
        _COMMON[str(path)] = got
    return got


def _prepare_checkout(lane_map: dict, lane: str, agents: bool = True) -> Path:
    """The lane's checkout, created or switched to its branch when idle, and verified; with AGENTS (a
    start), also that it carries the hook bridge and the hook and skill definitions a writer needs."""
    wt, br = _worktree(lane_map, lane), _branch(lane_map, lane)
    primary = os.path.realpath(LIFE_ROOT / ".git")
    registered = {os.path.realpath(ln[9:].strip()) for ln in _git_ok(LIFE_ROOT, "worktree", "list", "--porcelain")
                  .stdout.splitlines() if ln.startswith("worktree ")}
    if lane != MAIN and not wt.is_dir():
        wt.parent.mkdir(parents=True, exist_ok=True)
        has_br = _git_ok(LIFE_ROOT, "show-ref", "--verify", "--quiet", f"refs/heads/{br}").returncode == 0
        add = ["worktree", "add", "-q", str(wt), br] if has_br else ["worktree", "add", "-q", "-b", br, str(wt), MAIN]
        if _git_ok(LIFE_ROOT, *add).returncode != 0:
            raise LifeError(f"could not create the {lane} worktree at {wt}")
        registered.add(str(wt))
    if not (wt / ".git").exists():
        raise LifeError(f"lane {lane} checkout missing at {wt}" if not wt.is_dir() else f"{wt} exists and is not a git worktree")
    if _common_dir(wt) != primary:
        raise LifeError(f"{wt} is an unrelated git repository (expected common dir {primary}, got {_common_dir(wt)})")
    if lane != MAIN and str(wt) not in registered:
        raise LifeError(f"{wt} is not a registered linked worktree of {LIFE_ROOT}")
    merge_head = _git_ok(wt, "rev-parse", "--git-path", "MERGE_HEAD").stdout.strip()
    if merge_head and (wt / merge_head if not os.path.isabs(merge_head) else Path(merge_head)).exists():
        raise LifeError(f"{wt} has an unfinished MERGE_HEAD; resolve or abort before starting {lane}")
    cur = _git_ok(wt, "symbolic-ref", "--quiet", "--short", "HEAD").stdout.strip()
    if cur != br and lane != MAIN:
        if _git_ok(wt, "diff", "--quiet").returncode or _git_ok(wt, "diff", "--cached", "--quiet").returncode:
            raise LifeError(f"{wt} is on '{cur}' with uncommitted changes instead of '{br}'")
        # A checkout a standalone session left on a detached HEAD may hold commits no ref keeps: switching away
        # would strand them, so they are named and the start refuses until they are landed or branched.
        if not cur:
            loose = _git_ok(wt, "rev-list", "--max-count=5", "HEAD", "--not", "--branches", "--remotes", "--tags")
            if loose.returncode != 0 or loose.stdout.strip():
                raise LifeError(f"{wt} is on a detached HEAD with commits no branch or remote holds "
                                f"({' '.join(c[:9] for c in loose.stdout.split()) or 'cannot tell'}); land or branch "
                                f"them before {lane} switches it to '{br}'")
        if _git_ok(wt, "switch", "-q", br).returncode != 0 and _git_ok(wt, "checkout", "-q", "-b", br, MAIN).returncode != 0:
            raise LifeError(f"could not switch {wt} to {br}")
    elif cur != br:
        raise LifeError(f"lane {lane} checkout at {wt} is on '{cur or 'detached HEAD'}', expected '{br}'")
    if not agents:
        return wt
    try:
        hooks = json.loads((wt / ".agents/hooks.json").read_text(encoding="utf-8")).get("impossible-os-hooks") or {}
        skills = json.loads((wt / ".agents/skills.json").read_text(encoding="utf-8")).get("entries")
    except (OSError, ValueError, AttributeError):
        hooks, skills = {}, None
    if not (wt / "scripts/agy-hook-bridge.py").is_file():
        raise LifeError(f"{wt}/scripts/agy-hook-bridge.py is missing")
    if not all(hooks.get(k) for k in ("SessionStart", "PreToolUse", "Stop")) or not skills:
        raise LifeError(f"{wt}/.agents/hooks.json or {wt}/.agents/skills.json is missing required hook/skill definitions")
    return wt


def _configure_session(socket: str, name: str) -> None:
    for opt, val in (("mouse", "on"), ("focus-events", "on"), ("extended-keys", "on"), ("set-clipboard", "on"),
                     ("history-limit", "50000")):
        if _tmux(socket, "set-option", "-t", f"={name}:", opt, val).returncode != 0:
            print(f"WARN: tmux set-option -t ={name}: {opt} {val} failed", file=sys.stderr)


def _beat(lane: str, pid: int, task: str | None = None) -> bool:
    cmd = [sys.executable, str(LIFE_ROOT / "scripts/lane_bus.py"), "--repo-root", str(LIFE_ROOT), "beat", lane, "--pid", str(pid)]
    if task:
        cmd += ["--task", task, "--branch", MAIN if lane == MAIN else f"lane/{lane}"]
        cmd += ["--status", "working"] if lane == MAIN else []   # a worker's status comes from the bus
    return _run_bounded(cmd, 30, "the bus beat", capture_output=True, text=True, cwd=LIFE_ROOT).returncode == 0


def _await_tag(pid: int, tag: str, timeout: float = 5.0) -> bool:
    """Wait until PID (a pane tmux just reported) runs with TAG in its environment: tmux can answer
    before the pane's child has exec'd, and until then /proc shows the server's environment."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        env = _environ(_proc_root() / str(pid))
        if env is not None and env.get(LIFE_TAG) == tag:
            return True
        if proc_identity(pid)[0] == DEAD:
            return False
        time.sleep(0.02)
    return False


TICK_SECS_MAX = 86400                               # the lifecycle record's bound for tick_secs


def _tick_secs_setting(lane_map: dict) -> int:
    """The heartbeat interval a start asks for (LANE_HEARTBEAT_SECS, default 60), refused unless it is a
    whole number of seconds from 1 to the one bound both admission and the record use: half the map's
    stale_secs (the bus declares a lane offline after stale_secs without a beat, so a live writer beats
    well inside it), and no more than TICK_SECS_MAX. A map whose window leaves no whole second refuses."""
    limit = min(int(lane_map.get("stale_secs", 180)) // 2, TICK_SECS_MAX)
    if limit < 1:
        raise LifeError(f"stale_secs {lane_map.get('stale_secs')} leaves no heartbeat interval inside it "
                        "(it must be at least 2 seconds)", 2)
    raw = os.environ.get("LANE_HEARTBEAT_SECS") or str(min(60, limit))
    if re.fullmatch(r"[0-9]{1,6}", raw) is None or not 1 <= int(raw) <= limit:   # ASCII digits only
        raise LifeError(f"LANE_HEARTBEAT_SECS must be a whole number of seconds from 1 to {limit} "
                        f"(half of stale_secs {lane_map.get('stale_secs', 180)}; got {raw!r})", 2)
    return int(raw)


# The engines a worker lane's writer runs (claude runs only main, through scripts/run.sh). A codex lane is an
# interactive Codex session the operator starts like an agy lane (operator 2026-12-12, todo/answers.md Q141).
LANE_ENGINES = ("agy", "codex")


def _engine_model_mismatch(engine: str, model: str) -> str | None:
    """Return a reason when MODEL belongs to a different worker engine than ENGINE, else None."""
    low = model.lower()
    if engine == "agy":
        if low == "session" or low.startswith(("gpt-", "codex-", "o1", "o3", "o4")):
            return f"model {model!r} is not compatible with engine 'agy'"
    elif engine == "codex":
        if low == "session" or low.startswith(("gemini-", "claude-")):
            return f"model {model!r} is not compatible with engine 'codex'"
    return None


def _engine_of(lane_map: dict, lane: str, life: dict | None = None) -> str:
    """The engine LANE's writer runs: the one its start recorded once it is armed (a recovery never pairs the map's
    current engine with the model the start recorded), else the map's."""
    return str((life or {}).get("engine") or _lane_cfg(lane_map, lane).get("engine"))


def _codex_argv(lane_map: dict, lane: str, model: str, wt: Path, prompt: str) -> list[str]:
    """A Codex writer: the lane's model and effort, no approval prompts, and the workspace-write sandbox over its own
    worktree. A linked worktree commits into the primary checkout's git directory and the lane's bus and receipts
    live in the lane state directory, so both are writable roots; review passes reach the network, so the sandbox
    allows it. A Codex lane always starts fresh (Codex has no lane session to resume). --no-daemon: without it Codex
    runs the lane's commands through a shared app-server started by whichever Codex session came first, in that
    session's environment, so they lose IMPOSSIBLE_OS_LANE, the primary root and TMUX_PANE and carry another session's
    HELIO_AS (measured 2026-12-13, when a Brand runner halted on its own session)."""
    effort = str(_lane_cfg(lane_map, lane).get("effort", "medium"))
    roots = [_common_dir(wt) or str(LIFE_ROOT / ".git"), str(state_dir())]
    return ["codex", "-m", model, "-c", f"model_reasoning_effort={effort}", "-s", "workspace-write",
            "-c", "sandbox_workspace_write.writable_roots=" + json.dumps(roots),
            "-c", "sandbox_workspace_write.network_access=true", "-a", "never", "--no-daemon", "-C", str(wt), prompt]


def _check_launch_settings(lane_map: dict, lane: str, life: dict | None = None) -> str:
    """The launch settings a writer needs (engine, model, no effort override), refused before a start
    binds the bus or records anything; the model to launch with. A lane already armed launches with the
    engine and model its start recorded, whatever the map or environment says now."""
    engine = _engine_of(lane_map, lane, life)
    if engine not in LANE_ENGINES:
        raise LifeError(f"lane {lane} has engine {engine!r}; this launcher runs agy, codex and claude lanes")
    model = (life or {}).get("model") or _model_for(lane_map, lane, engine)
    if not MODEL_RE.fullmatch(model):
        raise LifeError(f"lane '{lane}' has no usable model (got '{model}')")
    why = _engine_model_mismatch(engine, model)
    if why:
        raise LifeError(f"lane '{lane}' {why}")
    if os.environ.get("LANE_EFFORT"):
        raise LifeError(f"lane '{lane}' takes its effort from .conclave/lanes.toml and rejects --effort")
    return model


def _effort_args(lane_map: dict, lane: str, model: str) -> list[str]:
    """`--effort=E` for a plain model (the map's effort, medium by default, as the Resolute-SDK Gemini
    campaign launches); none for an orchestrator model, which rejects it."""
    if _orchestrator_model(model):
        return []
    return [f"--effort={_lane_cfg(lane_map, lane).get('effort', 'medium')}"]


def _launch_writer(lane_map: dict, lane: str, life: dict, mode: str) -> None:
    """Launch LANE's writer in a session of this launch's own. The caller holds the lane's lock."""
    model = _check_launch_settings(lane_map, lane, life)
    sdir, wt = life_dir(lane), _worktree(lane_map, lane)
    sid = ""
    with contextlib.suppress(OSError):
        sid = (sdir / "session-id").read_text().strip()
    engine = _engine_of(lane_map, lane, life)
    brain = Path(os.environ.get("RUN_AGY_BRAIN_DIR") or Path.home() / ".gemini/antigravity-cli/brain")
    argv = ["agy", f"--model={model}", *_effort_args(lane_map, lane, model)]
    if engine == "agy" and mode == "resume" and re.fullmatch(r"[A-Za-z0-9_-]+", sid) \
            and (brain / sid / ".system_generated/logs/transcript.jsonl").is_file():
        argv.append(f"--conversation={sid}")
    else:
        mode = "fresh"
        for f in ("session-id", "transcript-path"):
            with contextlib.suppress(FileNotFoundError):
                (sdir / f).unlink()
    token, name = secrets.token_hex(8), new_session_name(lane, "writer")
    # The prompt travels in a file, never in the tmux command: tmux refuses a command past about 16 KiB, and the
    # worker prompt alone is 12 KB (2026-12-13: lanes 11 to 13 refused to start). The writer's argv carries this
    # launch's marker where the prompt goes, and life_exec puts the file's text there before it execs.
    try:
        for stale in sdir.glob("prompt-*"):               # a failed or stopped launch's file: nothing reads it now
            stale.unlink(missing_ok=True)
        fd = os.open(sdir / f"prompt-{token}", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)   # never readable by others
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(_prompt(lane_map, lane, mode, engine))
    except OSError as exc:                               # a start that cannot write its prompt fails like any start
        raise LifeError(f"could not write {lane}'s prompt file: {exc}") from exc
    mark = _prompt_mark(token)
    if engine == "codex":
        argv = _codex_argv(lane_map, lane, model, wt, mark)
    else:
        argv += ["--dangerously-skip-permissions", f"--prompt-interactive={mark}"]
    _, my_start = proc_identity(os.getpid())
    life["writer"] = {"token": token, "session": name, "socket": "", "pid": None,
                      "launcher_pid": os.getpid(), "launcher_start": my_start}
    write_life(lane, life)
    _step("launch:recorded")
    role = str(_lane_cfg(lane_map, lane).get("role") or ("orchestrator" if lane == MAIN else "worker"))
    env = {"OVERNIGHT_SEQUENCER_RUN": "1", "IMPOSSIBLE_OS_LANE_SESSION": "1", "IMPOSSIBLE_OS_LANE": lane,
           "IMPOSSIBLE_OS_LANE_ROLE": role, "IMPOSSIBLE_OS_LANE_BRANCH": _branch(lane_map, lane),
           "IMPOSSIBLE_OS_LANE_SESSION_DIR": str(sdir), "IMPOSSIBLE_OS_PRIMARY_ROOT": str(LIFE_ROOT),
           "XDG_STATE_HOME": str(state_dir().parent.parent), "CLAUDE_PROJECT_DIR": str(wt), "MCP_NO_AUTO_CHROME": "1",
           "MCP_NO_AUTO_BRIDGE": "1", "RUN_ENGINE": engine, "RUN_MODEL": model, LIFE_TAG: f"writer:{lane}:{token}",
           LIFE_SESSION_TAG: name, "PATH": _lane_path(life),   # the PATH the start checked agy on
           **({"SKIP_COUNT": "1"} if role == "worker" else {})}
    pane = [sys.executable, str(LIFE_ROOT / "scripts/lanes.py"), "lane", "exec", lane, token, "--", *argv]
    r = _tmux("", "set-option", "-g", "history-limit", "50000", ";", "new-session", "-d", "-P", "-F",
              "#{pane_id} #{pane_pid} #{socket_path}", "-s", name, "-x", "200", "-y", "50", "-c", str(wt),
              *[a for k, v in env.items() for a in ("-e", f"{k}={v}")], "--", *pane)
    _step("launch:created")
    try:
        out = r.stdout.split()
        if r.returncode != 0 or len(out) < 2 or not _ascii_digits(out[1]):
            raise LifeError(f"tmux session '{name}' started without an observable pane PID")
        life["writer"]["socket"] = out[2] if len(out) > 2 else ""
        write_life(lane, life)
        _configure_session(life["writer"]["socket"], name)
        _await_tag(int(out[1]), f"writer:{lane}:{token}")
        life.update(reconcile(lane))                   # adopts the pane by its token
        w = life.get("writer") or {}
        if w.get("pid") != int(out[1]):
            raise LifeError(f"could not register writer PID {out[1]} for {lane}")
        _step("launch:registered")
        if not _beat(lane, w["pid"], f"lane-{lane}"):
            raise LifeError(f"failed to record initial heartbeat for {lane}; its writer was stopped")
    except LifeError:
        # Whatever this launch made goes: its session, and the pane in it if it already became the writer.
        life.update(reconcile(lane))
        _stop_kind(lane, life, "writer", 5)
        raise
    _step("launch:beat")


def _lane_path(life: dict) -> str:
    """The PATH the lane's start checked its tools on (recorded when it was armed): every launch and
    recovery uses it, whoever runs the command that launches."""
    return life.get("path") or os.environ.get("PATH", "")


def _integrator_state_dir() -> Path:
    return bus_dir() / "integrator"


def _read_serve_record(path: Path, max_bytes: int = 65536) -> dict | None:
    """Bounded, non-blocking regular-file JSON read for `serve.json` (never blocks on a FIFO or follows symlinks)."""
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags)
    except OSError:
        return None
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size > max_bytes:
            return None
        chunks = []
        left = max_bytes + 1
        while left > 0:
            buf = os.read(fd, min(8192, left))
            if not buf:
                break
            chunks.append(buf)
            left -= len(buf)
        data = b"".join(chunks)
        if len(data) > max_bytes:
            return None
        raw = json.loads(data.decode("utf-8"))
        return raw if isinstance(raw, dict) else None
    except (OSError, ValueError):
        return None
    finally:
        os.close(fd)


def _integrator_stop_pending() -> int:
    """Generation of pending integrator shutdown reconciliation in the stop journal, or 0 when clear."""
    try:
        return int(_stop_journal().get("integrator_gen") or 0)
    except LifeError:
        return 0


def _clear_integrator_stop_pending(upto: int = 0) -> None:
    with contextlib.suppress(LifeError, OSError):
        _stop_request_update(upto=upto, clear_integrator=True)


@contextlib.contextmanager
def _integrator_ctrl_lock(end: float):
    """Serialize integrator start/stop reconciliation across concurrent lane starts, stops, and finishers
    within the caller's single absolute deadline END (already capped by `_left()`)."""
    path = state_dir() / "integrator-ctrl.lock"
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    raise LifeError("timed out waiting for integrator control lock", 2) from None
                time.sleep(min(0.05, max(0.0, end - time.monotonic())))
        yield
    finally:
        with contextlib.suppress(OSError):
            fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


def _integrator_serve_alive(state: Path | None = None) -> tuple[bool, dict | None]:
    """Return (alive, serve_record) for the single integrator daemon (`serve.json` + `serve.lock`)."""
    st = state if state is not None else _integrator_state_dir()
    rec = _read_serve_record(st / "serve.json")
    if rec is not None:
        pid, start = rec.get("pid"), rec.get("start")
        if isinstance(pid, int) and isinstance(start, str) and start and proc_state(pid, start) == ALIVE:
            return True, rec
    lock_path = st / "serve.lock"
    if lock_path.exists():
        try:
            fd = os.open(lock_path, os.O_RDWR | getattr(os, "O_NOFOLLOW", 0))
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                fcntl.flock(fd, fcntl.LOCK_UN)
            except BlockingIOError:
                return True, rec
            finally:
                os.close(fd)
        except OSError:
            pass
    return False, rec


@contextlib.contextmanager
def _bounded_deadline(end: float):
    """Temporarily cap lanes._DEADLINE to END so nested _bus_owner/_runner_live/_stop_request_update calls
    share the caller's single absolute deadline."""
    global _DEADLINE
    prev = _DEADLINE
    _DEADLINE = end if prev is None else min(prev, end)
    try:
        yield
    finally:
        _DEADLINE = prev


def _serve_stopping_matches(st: Path, rec: dict | None) -> bool:
    """True when `serve.stopping` marks the currently recorded daemon `(pid, start)` as already committed to shutdown."""
    if not isinstance(rec, dict):
        return False
    mark = _read_serve_record(st / "serve.stopping")
    return bool(mark and mark.get("pid") == rec.get("pid") and mark.get("start") == rec.get("start"))


def _mark_serve_stopping(st: Path, pid: int, start: str) -> None:
    fd, tmp_name = tempfile.mkstemp(prefix=".serve.stopping.", dir=st)
    tmp = Path(tmp_name)
    try:
        payload = (json.dumps({"pid": pid, "start": start}, sort_keys=True) + "\n").encode("utf-8")
        try:
            os.write(fd, payload)
        finally:
            os.close(fd)
        os.replace(tmp, st / "serve.stopping")
    except Exception:
        with contextlib.suppress(OSError):
            tmp.unlink(missing_ok=True)


def _clear_serve_stopping(st: Path) -> None:
    with contextlib.suppress(OSError):
        (st / "serve.stopping").unlink(missing_ok=True)


def _ensure_integrator(lane: str = "", began: int | None = None) -> bool:
    """Start one `scripts/overnight/integrate.py serve` instance beside a live runner if none is already alive.
    Serialized under `_integrator_ctrl_lock` with one deadline capped by `_left()` (propagated to nested waits
    and cleanup); rejects superseded starts and never reuses a daemon already committed to shutdown."""
    end = time.monotonic() + _left(5.0)
    with _bounded_deadline(end), _integrator_ctrl_lock(end):
        try:
            _bus_owner(bind=False)
        except ForeignBus:
            return False
        if lane and began is not None and _stop_last(lane) > began:
            return False
        if lane and lane != MAIN:
            life, _ = read_life(lane)
            if not life.get("armed"):
                return False
        if not _runner_live():
            return False
        st = _integrator_state_dir()
        st.mkdir(parents=True, exist_ok=True)
        alive, rec = _integrator_serve_alive(st)
        if alive and _serve_stopping_matches(st, rec):
            # Previous daemon is already committed to shutdown: wait within our deadline for it to retire before
            # clearing shutdown intent or launching a replacement.
            while alive and time.monotonic() < end - 0.35:
                time.sleep(min(0.05, max(0.0, (end - 0.35) - time.monotonic())))
                alive, rec = _integrator_serve_alive(st)
            if alive:
                raise LifeError("previous integrator daemon is still stopping; retry start", 2)
            _clear_serve_stopping(st)
        _clear_integrator_stop_pending()
        if alive:
            return False
        if time.monotonic() >= end - 0.35:
            raise LifeError("integrator startup budget exhausted before launch", 2)
        script = LIFE_ROOT / "scripts" / "overnight" / "integrate.py"
        if not script.is_file():
            raise LifeError(f"integrator script missing at {script}")
        env = dict(os.environ)
        env["XDG_STATE_HOME"] = str(state_dir().parent.parent)
        env["IMPOSSIBLE_OS_PRIMARY_ROOT"] = str(LIFE_ROOT)
        err_fd, err_name = tempfile.mkstemp(prefix=".serve-launch-", dir=st)
        err_log = Path(err_name)
        try:
            proc = subprocess.Popen(
                [sys.executable, str(script), "serve"],
                cwd=str(LIFE_ROOT),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=err_fd,
                env=env,
                start_new_session=True,  # LIFECYCLE-WAIVER: persistent integrator daemon stopped cooperatively by _stop_integrator
            )
            # Reserve 0.25s within `end` for cleanup/reap so total startup never exceeds the command deadline.
            pub_end = max(time.monotonic(), end - 0.25)
            while time.monotonic() < pub_end:
                rc = proc.poll()
                if rc is not None:
                    if rc == 75:  # EXIT_BUSY: another instance raced and won
                        alive_race, _ = _integrator_serve_alive(st)
                        if alive_race:
                            return False
                    diag = os.pread(err_fd, 400, 0).decode("utf-8", errors="replace").strip()
                    raise LifeError(f"integrator daemon exited during startup (rc={rc}): {diag or 'no stderr'}")
                alive_now, rec_now = _integrator_serve_alive(st)
                if alive_now and rec_now is not None and rec_now.get("pid") == proc.pid:
                    return True
                time.sleep(min(0.05, max(0.0, pub_end - time.monotonic())))
            # Final check before timing out: if it published right at the deadline, accept it cleanly.
            alive_now, rec_now = _integrator_serve_alive(st)
            if alive_now and rec_now is not None and rec_now.get("pid") == proc.pid:
                return True
            # Cooperative SIGTERM (never SIGKILL on the group, which would bypass step child-session cleanup).
            with contextlib.suppress(ProcessLookupError, OSError):
                os.kill(proc.pid, signal.SIGTERM)
            with contextlib.suppress(OSError, subprocess.TimeoutExpired):
                proc.wait(timeout=max(0.05, end - time.monotonic()))
            diag = os.pread(err_fd, 400, 0).decode("utf-8", errors="replace").strip()
            raise LifeError(f"integrator daemon did not publish serve.json within deadline: {diag or 'no stderr'}", 2)
        finally:
            with contextlib.suppress(OSError):
                os.close(err_fd)
            with contextlib.suppress(OSError):
                err_log.unlink(missing_ok=True)


def _any_other_lane_live(exclude: tuple[str, ...] = ()) -> bool:
    """True when any mapped worker lane outside EXCLUDE still has a live writer or armed lifecycle."""
    try:
        lm = working_map(LIFE_ROOT)
        mapped = lm.get("lanes") or {}
        names = [n for n in LIFE_LANES[1:] if n not in exclude and n in mapped]
    except Exception:  # noqa: BLE001
        names = [n for n in LIFE_LANES[1:] if n not in exclude]
    for one in names:
        life, _ = read_life(one)
        if life.get("armed") or _running(life, "writer") == ALIVE:
            return True
    return False


def _stop_integrator(timeout: float = 15.0, *, force: bool = True, stop_gen: int | None = None) -> bool:
    """Stop the integrator daemon cooperatively via SIGTERM under `_integrator_ctrl_lock`, sharing one absolute
    deadline capped by `_left(timeout)` and propagated into nested waits."""
    end = time.monotonic() + _left(timeout)
    try:
        with _bounded_deadline(end), _integrator_ctrl_lock(end):
            ig = _integrator_stop_pending()
            pending_before = _stop_request_at()
            if force and stop_gen is not None and ig < stop_gen and _runner_live():
                return True
            if not force:
                if _any_other_lane_live():
                    if not pending_before:
                        _clear_integrator_stop_pending(upto=ig)
                    return True
            st = _integrator_state_dir()
            signalled: set[tuple[int, str]] = set()
            while True:
                alive, rec = _integrator_serve_alive(st)
                if not alive:
                    _clear_serve_stopping(st)
                    if not pending_before and not _stop_request_at():
                        _clear_integrator_stop_pending(upto=ig)
                    return True
                pid = rec.get("pid") if isinstance(rec, dict) else None
                start = rec.get("start") if isinstance(rec, dict) else None
                if isinstance(pid, int) and isinstance(start, str) and start and proc_state(pid, start) == ALIVE:
                    key = (pid, start)
                    if key not in signalled:
                        _mark_serve_stopping(st, pid, start)
                        with contextlib.suppress(ProcessLookupError, OSError):
                            os.kill(pid, signal.SIGTERM)
                        signalled.add(key)
                    with contextlib.suppress(ChildProcessError):
                        os.waitpid(pid, os.WNOHANG)
                if time.monotonic() >= end:
                    break
                time.sleep(min(0.05, max(0.0, end - time.monotonic())))
            alive_after, _ = _integrator_serve_alive(st)
            if not alive_after:
                _clear_serve_stopping(st)
                if not pending_before and not _stop_request_at():
                    _clear_integrator_stop_pending(upto=ig)
                return True
            return False
    except LifeError:
        return False


def _ensure_heartbeat(lane: str, life: dict) -> None:
    if _running(life, "heartbeat") != DEAD:
        return
    token, name = secrets.token_hex(8), new_session_name(lane, "heartbeat")
    life["heartbeat"] = {"token": token, "session": name, "socket": "", "pid": None,
                         "launcher_pid": os.getpid(), "launcher_start": proc_identity(os.getpid())[1]}
    write_life(lane, life)
    _step("heartbeat:recorded")
    env = {"XDG_STATE_HOME": str(state_dir().parent.parent), "IMPOSSIBLE_OS_PRIMARY_ROOT": str(LIFE_ROOT),
           LIFE_TAG: f"heartbeat:{lane}:{token}", LIFE_SESSION_TAG: name,
           "PATH": _lane_path(life),                 # a recovery launches agy on the PATH the start checked
           "LANE_HEARTBEAT_SECS": str(life.get("tick_secs") or 60)}
    r = _tmux("", "new-session", "-d", "-P", "-F", "#{pane_pid} #{socket_path}", "-s", name, "-c", str(LIFE_ROOT),
              *[a for k, v in env.items() for a in ("-e", f"{k}={v}")], "--",
              "bash", str(LIFE_ROOT / "scripts/overnight/lane-heartbeat.sh"), lane)
    _step("heartbeat:created")
    out = r.stdout.split()
    if r.returncode == 0 and len(out) > 1:
        life["heartbeat"]["socket"] = out[1]
        write_life(lane, life)
    if r.returncode == 0 and out and _ascii_digits(out[0]):
        _await_tag(int(out[0]), f"heartbeat:{lane}:{token}")
    life.update(reconcile(lane))
    if r.returncode != 0 or _running(life, "heartbeat") != ALIVE:
        raise LifeError(f"could not start heartbeat tmux session '{name}' for {lane}")
    _step("heartbeat:registered")


# Every numeric lane setting: (default, lowest, highest). One parser reads them all.
_SECS_SETTINGS = {"LANE_STOP_WAIT_SECS": (10.0, 0.001, 600.0), "LANE_REAP_SECS": (60.0, 0.001, 3600.0),
                  "LANE_FINISH_SECS": (3600.0, 0.001, 86400.0),
                  "LANE_IDLE_SECS": (900.0, 0.0, 86400.0),   # 0: nudge an idle writer at once
                  "LANE_TYPING_SECS": (120.0, 0.0, 86400.0)}  # key input this recent holds a nudge back


def _env_secs(name: str, strict: bool) -> float:
    """Setting NAME (seconds): a finite number within its _SECS_SETTINGS bounds, or its default when unset.
    A command that is about to record something refuses a bad value first (strict); anything that
    finishes or repairs already recorded state uses the default instead, so a bad setting can never leave
    a recorded stop unfinishable or a lane half-stopped."""
    default, lo, hi = _SECS_SETTINGS[name]
    raw = os.environ.get(name) or ""
    try:
        val = float(raw) if raw else default
    except ValueError:
        val = float("nan")
    if math.isfinite(val) and lo <= val <= hi:
        return val
    if strict:
        raise LifeError(f"{name} must be a number of seconds from {lo:g} to {hi:g} (got {raw!r})", 2)
    return default


def _check_settings() -> None:
    """Refuse a bad numeric lane setting before a command records anything."""
    for name in _SECS_SETTINGS:
        _env_secs(name, strict=True)


def _stop_kind(lane: str, life: dict, kind: str, wait: float) -> None:
    """Stop LANE's KIND, then confirm it is gone. Raises while that cannot be confirmed; safe to repeat.

    Nothing is signalled or killed because a record names it. A session is killed only when tmux itself
    says it is one of this repository's launch sessions for this lane and kind (lane_sessions reads its
    tags); a recorded name only says which server to ask. A process is stopped only when /proc says it
    carries this lane's and kind's tag (the recorded PID, once reconcile verified it, is one of those),
    and the stop is confirmed by rescanning until none remains, so a helper's own child is not left
    behind. An entry reconcile could not classify stops the teardown before anything is killed."""
    entry = life.get(kind) if isinstance(life.get(kind), dict) else {}
    if life.get(f"{kind}_uncertain"):               # before anything is killed: what runs cannot be told
        raise LifeError(f"cannot tell whether {lane}'s {kind} is gone; keeping its lane ownership")
    found = lane_sessions(lane, {entry.get("socket", "")} - {""} | set(life.get("sockets") or []), fresh=True)
    if found is None:
        raise LifeError(f"cannot list {lane}'s {kind} sessions; keeping its lane ownership")
    for sess in (x for x in found if x["kind"] == kind):
        if not kill_session(sess["socket"], sess["name"]):
            raise LifeError(f"could not kill {lane}'s {kind} session '{sess['name']}'")
    _step(f"stop:{kind}-sessions")
    deadline = time.monotonic() + _left(max(wait, 1.0) * 3)
    while True:                                      # each pass stops the top-most of what still carries the tag
        left = [p for p in tagged_processes(lane) if p["kind"] == kind]
        if not left:
            break
        if time.monotonic() >= deadline:
            raise LifeError(f"{kind} processes of lane '{lane}' are still running "
                            f"({', '.join(str(p['pid']) for p in left)}); keeping its lane ownership", 2)
        # TERM is recorded before it is sent, so an attempt that runs out of time hands the next one
        # straight to KILL (the single-transaction lane lifecycle: a process ignoring TERM spent every attempt's budget).
        skip = bool(life.get(f"{kind}_term_sent"))
        if not skip:
            life[f"{kind}_term_sent"] = True
            write_life(lane, life)
        _stop_batch(left, min(wait, max(deadline - time.monotonic(), 0.1)), skip_term=skip)
    life[kind] = None
    life.pop(f"{kind}_term_sent", None)
    write_life(lane, life)
    _step(f"stop:{kind}-gone")


# --- commands -------------------------------------------------------------------------------------
def _claude_main() -> bool:
    """Whether main is the claude runner in this checkout's lane map (False when the map cannot be read)."""
    return _claude_main_or_unknown() is True


def _claude_main_or_unknown() -> bool | None:
    """True or False from the lane map, None when the map cannot be read: a stop request of main is never
    settled on an engine that cannot be told (completion pass of section 75)."""
    try:
        return str(_lane_cfg(working_map(LIFE_ROOT), MAIN).get("engine")) == "claude"
    except (LaneError, OSError, ValueError):
        return None


class ForeignBus(LifeError):
    """The bus owner file was read and names another clone: the one case a claude main's runner-only stop
    may take (an unreadable owner file, or a lock not free in time, never is; the single-transaction lane lifecycle)."""


_RUNNER_MIN_SECS = 0.5                              # the least time a runner call is launched with


def _kill_session(sid: int) -> None:
    """SIGKILL every process of session SID (the watchdog's, which coreutils timeout and run.sh stay in
    after timeout moves to a group of its own)."""
    for d in _proc_root().glob("[0-9]*"):
        try:                                         # bytes: a process name need not be UTF-8
            fields = (d / "stat").read_bytes().rsplit(b") ", 1)[1].split()
        except (OSError, IndexError):
            continue
        if len(fields) > 3 and fields[3] == str(sid).encode():
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.kill(int(d.name), signal.SIGKILL)


# $1 grace, $2 TERM budget, then the command. On expiry (124, or 137 after the KILL) every other member of
# this session is killed (the watchdog leads it; timeout moves itself into a group of its own, so a group
# sweep would miss run.sh's helpers) and the result is 124; any other status is run.sh's own.
_RUNNER_WATCHDOG = r"""grace="$1"; term="$2"; shift 2
timeout -k "$grace" "$term" "$@"; rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
  for p in $(pgrep -s "$$"); do [ "$p" = "$$" ] || kill -KILL "$p" 2>/dev/null; done
  exit 124
fi
exit "$rc"
"""


def _run_runner(verb: str, *extra: str, env_extra: dict[str, str] | None = None) -> int:
    """`scripts/run.sh VERB` for a claude main, bounded by this command's deadline: run in its own process
    group, the whole group killed on expiry, with the deadline (epoch seconds) in RUN_<VERB>_DEADLINE so
    run.sh bounds its own waits by it too (the single-transaction lane lifecycle: an unbounded runner call hung `stop all`).
    The group is led by coreutils `timeout`, which enforces the same budget on its own: a caller killed
    while run.sh holds the runner lock and waits on git no longer leaves an orphan holding it (section 75
    round 1)."""
    budget = _left()
    if budget < _RUNNER_MIN_SECS:                    # no room for TERM and then KILL: never launched
        return 124
    env = {**os.environ, f"RUN_{verb.upper()}_DEADLINE": str(int(time.time() + budget)), **(env_extra or {})}
    cmd = ["bash", str(LIFE_ROOT / "scripts/run.sh"), verb, *extra]
    if not math.isinf(budget):
        # TERM, then KILL, both inside the budget. coreutils timeout sends no KILL once its own child has
        # died, so a descendant that ignored TERM would keep what run.sh held (the runner lock): on expiry
        # the watchdog, which leads the session, ends every member left (section 75 round 2). It outlives a
        # killed caller, being its own session.
        grace = max(0.1, min(5.0, budget / 4))   # never 0: timeout reads a zero kill-after as "no KILL"
        cmd = ["bash", "-c", _RUNNER_WATCHDOG, "runner-watchdog", f"{grace:.2f}", f"{max(budget - grace, 0.1):.2f}", *cmd]
    # LIFECYCLE-WAIVER: run.sh in its own group so the deadline ends it and its children as one; waited on here
    proc = subprocess.Popen(cmd, cwd=LIFE_ROOT,
                            env=env, start_new_session=True)  # LIFECYCLE-WAIVER: ended with its group on expiry
    try:
        rc = proc.wait(timeout=None if math.isinf(budget) else budget + 1)   # deadline: this command's own
        return 124 if rc in (137, -signal.SIGKILL) else rc   # a KILL at the deadline is the same expiry
    except subprocess.TimeoutExpired:
        _kill_session(proc.pid)                       # the watchdog's whole session, not only its group
        with contextlib.suppress(subprocess.TimeoutExpired):
            proc.wait(timeout=5)
        return 124


def _bus_owner(bind: bool) -> None:
    meta = bus_dir() / "repo.json"
    cur = _common_dir(LIFE_ROOT)
    if not meta.exists() and not bind:
        return
    if not cur:
        raise LifeError(f"{LIFE_ROOT} has no valid git checkout for bus {meta}")
    with bus_lock():
        if meta.exists():
            try:
                owner = str(json.loads(_read_record(meta).decode("utf-8")).get("common_dir") or "").strip()
            except (OSError, ValueError, AttributeError) as exc:
                raise LifeError(f"unreadable bus owner file {meta}: {exc}") from None
            if not owner:
                raise LifeError(f"bus owner file {meta} has empty common_dir")
            if owner != cur:
                raise ForeignBus(f"active lanes in {meta} belong to {owner}, not {cur}")
        elif bind:
            _atomic_write(meta, json.dumps({"common_dir": cur, "repo_root": str(LIFE_ROOT), "bound_at": time.time()},
                                           indent=2, sort_keys=True) + "\n")


def _bus_holds(lane: str) -> bool:
    """Whether this repository's bus holds anything for LANE (its worker record, main's bus record, or a
    claim it owns), read under the bus lock. On a bus another clone owns, nothing there is this
    repository's; an unbound bus holds nothing."""
    meta = bus_dir() / "repo.json"
    if not meta.exists():
        return False
    with bus_lock():
        if not _bus_is_ours():
            return False
        if lane == MAIN and (bus_dir() / "main.json").exists():
            return True
        if lane != MAIN and (state_dir() / f"{lane}.json").exists():
            return True
        try:
            data = json.loads(_read_record(bus_dir() / "claims.json", max_bytes=CLAIMS_MAX).decode("utf-8"))
        except FileNotFoundError:
            return False
        except (OSError, ValueError):
            return True                              # cannot be read: treat as holding something, so the stop runs
        claims = data.get("claims") if isinstance(data, dict) else None
        if claims is None:
            return False
        if not isinstance(claims, dict):
            return True                              # not the bus's shape: the stop runs and its release reports it
        return any(isinstance(c, dict) and c.get("owner") == lane for c in claims.values())


def _clear_bus_records(lane: str) -> None:
    """Remove LANE's shared bus record (main's main.json, or a worker's record) under the bus lock, and
    only on this repository's own bus: another clone that bound the bus meanwhile keeps its records."""
    with bus_lock():
        if (bus_dir() / "repo.json").exists() and not _bus_is_ours():
            return
        if lane == MAIN:
            (bus_dir() / "main.json").unlink(missing_ok=True)
        else:
            clear(lane)


def _bus_is_ours() -> bool:
    meta = bus_dir() / "repo.json"
    if not meta.exists():
        return True
    try:
        return str(json.loads(_read_record(meta).decode("utf-8")).get("common_dir") or "") == _common_dir(LIFE_ROOT)
    except (OSError, ValueError, AttributeError):
        return True                                 # unreadable: treat as ours, so nothing starts beside it


_RUN_NAME = re.compile(r"[A-Za-z0-9_-]{1,64}")      # tmux rewrites "." and ":" in session names


def _run_identity() -> tuple[str, str, str]:
    """The single-lane runner's identity as its start recorded it (run-common.sh run_publish_identity):
    its tmux server and session names; with no record, the default server and the default names. The
    format is the one run-common.sh run_load_identity checks: exactly three lines, an absolute socket
    path, two different session names from [A-Za-z0-9_-]. A record that breaks it is an error to fix."""
    path = LIFE_ROOT / ".claude/state/run-identity"
    try:                                             # bounded, nonblocking: a FIFO here never holds admission
        raw = _read_record(path)
    except FileNotFoundError:
        return "", os.environ.get("RUN_SESSION") or "impossible-os-run", os.environ.get("RUN_HEARTBEAT_SESSION") or "impossible-os-heartbeat"
    except OSError as exc:
        raise LifeError(f"cannot read the run identity {path} ({exc}); fix or remove it, then retry") from None
    try:
        return parse_run_identity(raw)
    except ValueError:
        raise LifeError(f"the run identity {path} is not one run.sh writes; fix or remove it, then retry") from None


def parse_run_identity(raw: bytes) -> tuple[str, str, str]:
    """(socket, run session, heartbeat session) from a run-identity record, in the one format run-common.sh
    run_load_identity checks: exactly three terminated lines, an absolute socket path, two different session names
    from [A-Za-z0-9_-]. Anything else is ValueError (the watcher reads main's identity through this too)."""
    try:
        lines = raw.decode("utf-8").split("\n")
    except UnicodeDecodeError:
        lines = []
    if len(lines) != 4 or lines[3] != "" or not lines[0].startswith("/") or not _is_str(lines[0]) \
            or "\r" in lines[0] or not all(_RUN_NAME.fullmatch(x) for x in lines[1:3]) or lines[1] == lines[2]:
        raise ValueError("not a run identity run.sh writes")
    return lines[0], lines[1], lines[2]


def _reconcile_runner() -> None:
    """Settle a single-lane start or stop that was interrupted (`run.sh reconcile`, section 82), so a start
    killed after it armed is never read as an active campaign. Called before this command takes any lock:
    run.sh takes the main-runner lock itself and holds it until it is done, so a reconcile never outlives
    the lock it runs under, and never waits on a lane lock this command holds."""
    if not (LIFE_ROOT / ".claude/state/run-op").exists():
        return
    rc = _run_runner("reconcile")
    if rc != 0:
        raise LifeError("could not settle an interrupted single-lane start or stop (scripts/run.sh reconcile); "
                        "run the command again", 2)


@contextlib.contextmanager
def _runner_lock_settled():
    """The main-runner lock, held with no interrupted single-lane start or stop left behind. One that appears
    while this command waits for the lock is settled (`run.sh reconcile`, which takes the lock itself) and the
    lock taken again, at most three times within this command's deadline (section 82)."""
    for _ in range(3):
        _reconcile_runner()
        with main_runner_lock():
            if not (LIFE_ROOT / ".claude/state/run-op").exists():
                yield
                return
    raise LifeError("an interrupted single-lane start or stop kept reappearing; run the start again", 2)


def _single_lane_conflict(lane: str = MAIN) -> None:
    """Refuse a four-lane start beside the single-lane runner. With main on the claude engine the runner IS
    the Orchestrator (section 79): a worker then needs it live instead, and refuses while it is down."""
    if lane != MAIN and _claude_main():
        if not _runner_live():
            raise LifeError(f"main runs the claude runner and it is not live; start it first ('bash scripts/run.sh start'), then {lane}", 2)
        return
    why = _runner_live()
    if why:
        raise LifeError(f"{why} (stop it via 'bash scripts/run.sh stop' first)", 2)


def _runner_live() -> str:
    """Why the single-lane runner counts as live (it owns a session or is armed), or "" when it is not;
    refuses when that cannot be told."""
    sock, run, heart = _run_identity()
    for name in (run, heart):
        probe = _tmux(sock, "has-session", "-t", f"={name}")
        if _absent(probe):
            continue
        if probe.returncode != 0:                    # tmux did not answer: the runner cannot be ruled out
            raise LifeError(f"cannot tell whether single-lane runner session '{name}' exists; run the start again", 2)
        tags = _session_tags(sock, name)
        if tags is None:
            raise LifeError(f"cannot read single-lane runner session '{name}'; run the start again", 2)
        if _session_owned(name, tags, sock):
            return f"single-lane runner '{name}' is active on main"
    if (LIFE_ROOT / ".claude/state/sequencer-armed").exists():
        return "single-lane campaign is still armed (.claude/state/sequencer-armed)"
    return ""


def _session_owned(name: str, tags: dict, sock: str = "") -> bool:
    """A single-lane session is this repository's by its marker, or (started before the marker existed)
    by the directory tmux started it in. A session a four-lane launch made (it carries the lane
    lifecycle tag) is never the single-lane runner's, whatever its name."""
    if tags.get(LIFE_TAG):
        return False
    root = tags.get("IMPOSSIBLE_OS_PRIMARY_ROOT")
    if root:
        return _common_dir(Path(root)) == _common_dir(LIFE_ROOT)
    r = _tmux(sock, "display-message", "-p", "-t", f"={name}:", "#{session_path}")
    path = r.stdout.strip()
    here = _common_dir(Path(path)) if r.returncode == 0 and path else ""
    ours = _common_dir(LIFE_ROOT)
    if not here or not ours:                         # unknown ownership is never "foreign" (reconciliation)
        raise LifeError(f"cannot tell whether tmux session '{name}' is this repository's runner; run the command again", 2)
    return here == ours


def _admission_toplevel(cwd: Path) -> Path | None:
    """CWD's checkout top level, or None when git says CWD is in no repository at all."""
    env = {**os.environ, "LC_ALL": "C", "LANGUAGE": ""}   # git's own wording, whatever the caller's locale
    r = _run_bounded(["git", "-C", str(cwd), "rev-parse", "--show-toplevel"], GIT_SECS, "git rev-parse",
                     capture_output=True, env=env)
    if r.returncode == 0:
        return Path(os.fsdecode(r.stdout.removesuffix(b"\n")))
    # "(or any of the parent directories)" and, where discovery stopped at a filesystem boundary,
    # "(or any parent up to mount point /...)" (section 75 round 4).
    if r.returncode == 128 and r.stderr.decode(errors="replace").strip().startswith(
            "fatal: not a git repository (or any "):
        return None
    raise LaneError(f"git rev-parse --show-toplevel failed: {r.stderr.decode(errors='replace').strip()[:200]}")


def _caller_refuses(mode: str) -> None:
    ident = caller_identity()
    cwd = Path.cwd().resolve()
    checkout_role, lane = "", str(ident.get("lane") or "")
    # Each git read takes this command's deadline, and git that did not answer is "cannot tell", never "not
    # a worker checkout" (section 75 round 2).
    # Only git's own "not a git repository" means no checkout role; any other failure (an unreadable .git
    # pointer, a map that cannot be resolved) refuses as cannot tell (section 75 round 3).
    try:
        top = _admission_toplevel(cwd)
        if top is not None:
            # A checkout of this repository (it shares the primary's git directory) is classified by the
            # primary's map, the one that names the workers: a worker checked out at a revision before the
            # map existed has none of its own (section 75 round 4).
            here, ours = _common_dir(top), _common_dir(LIFE_ROOT)
            if not here or not ours:
                raise LaneError(f"cannot read the git directory of {top if not here else LIFE_ROOT}")
            # Both of that checkout's maps count: the committed one (a reservation stands while an edit is
            # pending) and the working one, which the launcher and setup-worktrees use, so a worker set up at
            # an uncommitted path is a worker here too (section 75 round 5).
            # A checkout of another repository is classified by its own maps and by those of its own primary
            # checkout (the one that names its workers), found from its git directory (round 6).
            sources = [LIFE_ROOT] if here == ours else [top]
            if here != ours and Path(here).name == ".git" and Path(here).parent.resolve() != top.resolve():
                sources.append(Path(here).parent)
            maps = []
            for source in sources:
                try:
                    maps.append(committed_map(source, deadline=_DEADLINE))
                except GitStalled:
                    raise
                except MapNotInHead:
                    pass                             # no committed map: the working one decides
                if (source / MAP).exists():
                    maps.append(working_map(source))
            if not maps and here == ours:
                raise LaneError(f"the lane map of {LIFE_ROOT} cannot be read")
            whos = {committer(m, top, deadline=_DEADLINE) for m in maps}
            checkout_role = "worker" if whos - {None, MAIN} else ""
    except (LaneError, OSError, subprocess.SubprocessError) as exc:
        raise LifeError(f"cannot tell whether {cwd} is a worker checkout ({exc}); run the command again", 2) from None
    worker = ident.get("role") == "worker" or (lane and lane != MAIN) or checkout_role == "worker"
    if mode == "stop" and (worker or ident.get("in_lane_session") or ident.get("in_overnight_run")
                           or os.environ.get("OVERNIGHT_SEQUENCER_RUN") == "1" or os.environ.get("IMPOSSIBLE_OS_LANE_SESSION") == "1"):
        raise LifeError("a running lane session or worker checkout cannot stop lanes; stop from an external shell.")
    if mode == "send" and worker:
        raise LifeError("worker lanes cannot inject direct terminal commands into lanes; use lane_bus.py")


def life_start(lane: str, mode: str, began: int | None = None) -> int:
    # The journal generation this start was admitted on: a stop requested after it (a larger generation)
    # wins, whether it is still pending or already finished. `start all` reads it once for every lane.
    began = _stop_gen() if began is None else began
    _check_settings()
    lane_map = working_map(LIFE_ROOT)
    if str(_lane_cfg(lane_map, lane).get("engine")) == "claude":
        if lane != MAIN:
            raise LifeError(f"lane {lane} has engine 'claude'; only main can be the single-lane runner")
        # The single-lane runner supervises itself and takes the main-runner lock itself, so nothing of
        # the four-lane lifecycle is held or recorded around it. It runs within this command's deadline,
        # and under that lock run.sh asks `lane stopped-since main BEGAN`: a stop requested after this start
        # was admitted wins, however long the start was suspended (section 75 round 1).
        rc = _run_runner("start", "--engine", "claude", env_extra={"RUN_START_BEGAN": str(began)})
        if rc != 0:
            raise LifeError(f"scripts/run.sh start --engine claude failed or ran out of time for {lane}",
                            2 if rc in (2, 124) else 1)
        _ensure_integrator(lane=lane, began=began)
        return 0
    _bus_owner(bind=False)
    for tool in ("tmux", "git"):
        if not any(os.access(Path(d) / tool, os.X_OK) for d in os.environ.get("PATH", "").split(os.pathsep)):
            raise LifeError(f"{tool} is not installed")
    with _runner_lock_settled(), lane_lock(lane):       # the order run.sh uses: main runner, then lane
        _step("start:locked")
        # Under the lock retire takes too: a lane being retired never starts again, and a
        # map entry retire removed while this start waited is read here, not from before the lock.
        if _retiring(lane):
            raise LifeError(f"{lane} is being retired (lane.sh retire {lane}); it does not start again")
        other = _registered_writer_running(lane)     # one writer per lane number (the lane registry)
        if other:
            raise LifeError(f"{lane}'s other writer {other} is running; stop it before starting {lane}")
        lane_map = working_map(LIFE_ROOT)
        _lane_cfg(lane_map, lane)
        _bus_owner(bind=False)                        # refuse another clone's bus, without binding one yet
        _single_lane_conflict(lane)
        _prepare_checkout(lane_map, lane)
        # The lane's record is this repository's (or there is none) before the bus is bound for it: a
        # record another clone left (an interrupted stop) refuses here, binding nothing.
        prior, _ = read_life(lane)
        if prior.get("root") not in (None, str(LIFE_ROOT)):
            raise LifeError(f"{lane}'s lifecycle record belongs to {prior.get('root')}, not {LIFE_ROOT}")
        active_prior = prior if prior.get("armed") else None
        model = _check_launch_settings(lane_map, lane, active_prior)   # a launch that would be refused binds nothing
        tool = _engine_of(lane_map, lane, active_prior)
        search_path = _lane_path(active_prior) if active_prior else os.environ.get("PATH", "")
        if tool in LANE_ENGINES and not any(
                os.access(Path(d) / tool, os.X_OK) for d in search_path.split(os.pathsep)):
            raise LifeError(f"{tool} is not on PATH ({search_path}). Start from a login shell.")
        tick_secs = _tick_secs_setting(lane_map)
        _bus_owner(bind=True)
        # Reconciled with any pending stop still in place, so a stop interrupted before this start is
        # finished first; a writer or heartbeat that cannot be told refuses the start with the stop intact.
        _step("start:bound")
        life = reconcile(lane, began=began)          # finishes a pending stop; refuses if it came after this start
        # A stop that came after this start began and was already finished before it took the lock left no
        # pending request to yield to; its kept generation still says it came last (the single-transaction lane lifecycle).
        if _stop_last(lane) > began:
            raise LifeError(f"a stop of {lane} was requested after this start began; {lane} stays stopped")
        _step("start:reconciled")
        for kind in ("writer", "heartbeat"):
            if _running(life, kind) == UNKNOWN:
                raise LifeError(f"cannot tell whether {lane}'s {kind} is running; retry, or stop it first")
        # A stop request is cleared only by finishing its stop (reconcile does that); a start never drops
        # one, so a stop published while this start runs is still there for the stop to finish.
        if not life.get("armed"):                     # disarmed to armed: this start's settings become the lane's
            model = _check_launch_settings(lane_map, lane)
            tool = _engine_of(lane_map, lane)
            if tool in LANE_ENGINES and not any(
                    os.access(Path(d) / tool, os.X_OK) for d in os.environ.get("PATH", "").split(os.pathsep)):
                raise LifeError(f"{tool} is not on PATH ({os.environ.get('PATH')}). Start from a login shell.")
            life.update({"armed": True, "armed_at": time.time(), "engine": tool,
                         "path": os.environ.get("PATH", ""), "model": model, "tick_secs": tick_secs})
        else:                                         # already armed: its recorded engine and model pair stands
            model = _check_launch_settings(lane_map, lane, life)
        write_life(lane, life)
        _step("start:armed")
        if _running(life, "writer") == ALIVE:
            print(f"{lane} already running. Attach: bash scripts/lane.sh attach {lane}")
        else:
            try:
                _launch_writer(lane_map, lane, life, mode)
            except LifeError:
                life.update(reconcile(lane))
                life.update(armed=False, stopping=True)
                write_life(lane, life)
                _finish_stop(lane, life)
                raise
            print(f"started {lane} ({_engine_of(lane_map, lane, life)}/{model}). Attach: bash scripts/lane.sh attach {lane}")
        try:
            _ensure_heartbeat(lane, life)
        except LifeError:
            life.update(armed=False, stopping=True)
            write_life(lane, life)
            _finish_stop(lane, life)
            raise
    _ensure_integrator(lane=lane, began=began)
    return 0


def _registered_writer_running(lane: str) -> str:
    """The name of a registered session (.conclave/registry.toml) holding LANE's number whose tmux session runs, or ""
    when none does (lane 5's Codex writer beside the mapped helper). The caller holds the lane lock, which that
    session's start (`lane.sh session-start`) takes too. A registry that cannot be read, or a tmux answer that is
    not tmux's own "not there", refuses the start rather than risk two writers."""
    import lane_registry                              # noqa: PLC0415  (it imports this module)
    m = re.fullmatch(r"lane-(\d{1,2})", lane)
    if not m or int(m.group(1)) not in lane_registry.NUMBERS:
        return ""
    try:
        rows = lane_registry.rows(LIFE_ROOT)
    except (lane_registry.RegistryError, LaneError) as exc:
        raise LifeError(f"the lane registry cannot be read ({exc}); {lane} is not started") from None
    # The registry's sessions under this number, and always the Codex lane's own session (codex-lane.sh's name on
    # the default socket), so a registry emptied or edited while that session runs cannot hide it.
    probes = [(w["name"], lane_registry.socket_of(w.get("server", "")), w["session"])
              for w in rows[int(m.group(1)) - 1]["writers"] if w["kind"] in ("session", "manual")]
    probes.append((f"{lane}-codex", lane_registry.socket_of(""), codex_session_name(int(m.group(1)))))
    # The standalone session a lane ran as before it joined the lane system (lane 14's `impossible-os-lane-14`).
    probes.append((f"standalone {lane}", lane_registry.socket_of(""), f"impossible-os-{lane}"))
    endpoints: dict[tuple[str, str], str] = {}
    for name, sock, session in probes:               # one probe per socket and session (the first name reports it)
        endpoints.setdefault((sock, session), name)
    for (sock, session), name in endpoints.items():
        r = _tmux(sock, "has-session", "-t", f"={session}")
        if r.returncode == 0:
            return name
        if not _absent(r):
            raise LifeError(f"cannot tell whether {name} runs ({(r.stderr or '').strip()[:120]}); {lane} is not started")
    return ""


def codex_session_name(n: int) -> str:
    """The tmux session scripts/codex-lane/codex-lane.sh gives lane N's Codex writer."""
    return f"impossible-os-lane-{n}-codex"


def life_session_start(lane: str, name: str, cwd: str, env: list[str], cmd: str) -> int:
    """Start NAME, a session the lane registry lists under LANE's number (lane 5's Codex writer), under LANE's lock:
    only when the mapped lane can be told to have no writer (a readable record, not armed, not stopping, no writer
    or heartbeat alive or of unknown state). The session is made with its writer pane recorded in it
    (IMPOSSIBLE_OS_WRITER_PANE), which the watcher reads. Prints the pane, or `running` when it already ran."""
    import lane_registry                              # noqa: PLC0415  (it imports this module)
    with lane_lock(lane):
        try:
            rows = lane_registry.rows(LIFE_ROOT)
        except (lane_registry.RegistryError, LaneError) as exc:
            raise LifeError(f"the lane registry cannot be read ({exc}); {name} is not started") from None
        m = re.fullmatch(r"lane-(\d{1,2})", lane)
        entry = next((w for w in (rows[int(m.group(1)) - 1]["writers"]
                                  if m and int(m.group(1)) in lane_registry.NUMBERS else [])
                      if w["name"] == name and w["kind"] in ("session", "manual")), None)
        if entry is None:
            raise LifeError(f"{name} is not a session or manual lane the lane registry lists under {lane}'s number", 2)
        manual_expected_wt: Path | None = None
        manual_root_common: Path | None = None
        if entry["kind"] == "manual":
            manual_expected_wt = (LIFE_ROOT / entry["repository"]).resolve()
            actual_wt = Path(cwd).resolve()
            if actual_wt != manual_expected_wt:
                raise LifeError(f"manual lane {lane} must start in {manual_expected_wt}, not {actual_wt}", 2)
            try:
                wt_top = _rev_path(actual_wt, "--show-toplevel").resolve()
                verified_manual = manual_lane_for_worktree(wt_top)
                wt_common = _rev_path(actual_wt, "--path-format=absolute", "--git-common-dir").resolve()
                manual_root_common = _rev_path(LIFE_ROOT, "--path-format=absolute", "--git-common-dir").resolve()
            except LaneError as exc:
                raise LifeError(f"cannot verify manual worktree {actual_wt} for {lane}: {exc}", 2) from None
            if wt_top != manual_expected_wt or verified_manual != lane or wt_common != manual_root_common:
                raise LifeError(f"{actual_wt} is not a verified manual worktree for {lane} in {LIFE_ROOT}", 2)
        life, malformed = read_life(lane)
        if malformed:
            raise LifeError(f"{lane}'s lifecycle record is damaged; run lane.sh status {lane} first")
        if lane in working_map(LIFE_ROOT)["lanes"]:
            life = reconcile(lane)                    # a missing record is rebuilt from the tagged processes that run
        if life.get("armed") or life.get("stopping"):
            raise LifeError(f"{lane} is {'armed' if life.get('armed') else 'stopping'} in the lane system; "
                            f"stop it (lane.sh stop {lane}) before starting {name}")
        for kind in ("writer", "heartbeat"):
            state = _running(life, kind)
            if state != DEAD:
                raise LifeError(f"{lane}'s {kind} is {'running' if state == ALIVE else 'of unknown state'}; "
                                f"{name} is not started")
        sock = lane_registry.socket_of(entry.get("server", ""))
        stop_it = f"stop it (tmux kill-session -t ={entry['session']}) and start it again"
        r = _tmux(sock, "has-session", "-t", f"={entry['session']}")
        if r.returncode == 0:
            # Already running: only with its writer pane recorded and alive in it, else the watcher cannot reach it.
            rec = _tmux(sock, "show-environment", "-t", f"={entry['session']}", "IMPOSSIBLE_OS_WRITER_PANE").stdout.strip()
            live = _tmux(sock, "list-panes", "-s", "-t", f"={entry['session']}", "-F", "#{pane_id}").stdout.split()
            if not (rec.startswith("IMPOSSIBLE_OS_WRITER_PANE=%") and rec.partition("=")[2] in live):
                raise LifeError(f"{name} runs without a recorded writer pane; {stop_it}")
            if manual_expected_wt is not None and manual_root_common is not None:
                pane_id = rec.partition("=")[2]
                pane_q = _tmux(sock, "display-message", "-p", "-t", pane_id, "#{pane_dead}\t#{pane_current_path}")
                if pane_q.returncode != 0 or "\t" not in pane_q.stdout:
                    raise LifeError(f"cannot verify writer pane {pane_id} for {name}; {stop_it}")
                pane_dead, _, pane_cwd = pane_q.stdout.rstrip("\r\n").partition("\t")
                if pane_dead != "0" or not pane_cwd or not os.path.isabs(pane_cwd):
                    raise LifeError(f"{name} writer pane {pane_id} is dead or has no verified checkout ({pane_cwd!r}); {stop_it}")
                try:
                    pane_top = _rev_path(Path(pane_cwd).resolve(), "--show-toplevel").resolve()
                    pane_common = _rev_path(pane_top, "--path-format=absolute", "--git-common-dir").resolve()
                except (LaneError, OSError):
                    raise LifeError(f"{name} writer pane {pane_id} is not in a verified worktree ({pane_cwd!r}); {stop_it}") from None
                if pane_top != manual_expected_wt or pane_common != manual_root_common:
                    raise LifeError(f"{name} writer pane {pane_id} runs in {pane_top}, not {manual_expected_wt}; {stop_it}")
                print(pane_id)
                return 0
            print("running")
            return 0
        if not _absent(r):
            raise LifeError(f"cannot tell whether {name} runs ({(r.stderr or '').strip()[:120]})")
        extra = [a for kv in env for a in ("-e", kv)]
        # The pane is recorded by the same tmux command that makes the session (set-environment -F expands the new
        # pane's id), so no failure can leave a writer running without its record; the record is read back.
        r = _tmux(sock, "new-session", "-d", "-P", "-F", "#{pane_id}", "-s", entry["session"], "-x", "200",
                  "-y", "50", "-c", cwd, *extra, cmd, ";", "set-environment", "-t", f"={entry['session']}", "-F",
                  "IMPOSSIBLE_OS_WRITER_PANE", "#{pane_id}")
        pane = r.stdout.strip()
        if not re.fullmatch(r"%\d+", pane):
            # No pane id came back. The server may still have made the session (a reply lost to a timeout), so
            # absence is asked, never assumed.
            if _absent(_tmux(sock, "has-session", "-t", f"={entry['session']}")):
                raise LifeError(f"{name}'s session could not be made ({(r.stderr or '').strip()[:120]})")
            raise LifeError(f"{name} may be running without a recorded writer pane; {stop_it}")
        got = _tmux(sock, "show-environment", "-t", f"={entry['session']}", "IMPOSSIBLE_OS_WRITER_PANE")
        if r.returncode != 0 or got.stdout.strip() != f"IMPOSSIBLE_OS_WRITER_PANE={pane}":
            raise LifeError(f"{name} started (pane {pane}) but its writer pane is not recorded; {stop_it}")
        print(pane)
    return 0


def _retiring(lane: str) -> bool:
    return (life_dir(lane) / "retiring").exists()


BUS_STATE_MAX = 64 * 1024 * 1024                     # claims.json / handoffs.json, read without blocking
# Handoff states a retired lane may not leave behind: main still imports their receipts from the lane's checkout.
_RETIRE_OUTSTANDING = ("ready", "integrating", "rolling-back")


def _retire_outstanding(lane: str) -> list[str]:
    """The lane's work main has not settled: handoffs it still imports or rolls back, and claims a stop kept."""
    out: list[str] = []
    with bus_lock(shared=True):
        for name, key in (("handoffs.json", "handoffs"), ("claims.json", "claims")):
            try:
                data = json.loads(_read_record(bus_dir() / name, BUS_STATE_MAX).decode("utf-8"))
            except FileNotFoundError:
                continue
            except (OSError, ValueError) as exc:
                raise LifeError(f"cannot read {bus_dir() / name} ({exc}); nothing was retired") from None
            for rid, rec in (data.get(key) or {}).items():
                if not isinstance(rec, dict):
                    continue
                if key == "handoffs" and rec.get("lane") == lane and rec.get("state") in _RETIRE_OUTSTANDING:
                    out.append(f"handoff {rid} is {rec.get('state')}")
                if key == "claims" and rec.get("owner") == lane and rec.get("state") != "landed":
                    out.append(f"claim {rid} is {rec.get('state')}")
    return out


def _map_without(text: str, lane: str) -> str:
    """The lane map's text without LANE's table: from its `[lane.<name>]` header (a trailing comment allowed) to the next
    table header, less the comment and blank lines just before that header, which describe the next table. The
    caller checks the result parses to the old map less exactly that lane."""
    lines = text.splitlines(keepends=True)
    head = re.compile(r"^\s*\[\s*lane\s*\.\s*" + re.escape(lane) + r"\s*\]\s*(?:#.*)?$")
    table = re.compile(r"^\s*\[\[?\s*[A-Za-z0-9_.\"' -]+\]\]?\s*(?:#.*)?$")
    at = next((i for i, ln in enumerate(lines) if head.match(ln.rstrip("\n"))), None)
    if at is None:
        return text
    end = next((i for i in range(at + 1, len(lines)) if table.match(lines[i].rstrip("\n"))), len(lines))
    while end > at + 1 and (not lines[end - 1].strip() or lines[end - 1].lstrip().startswith("#")) \
            and end < len(lines):
        end -= 1                                     # the next table's own comment block and separating blank
    return "".join(lines[:at] + lines[end:])


# lane-desktop.sh remove-one's exit status when there is no Windows desktop (no PowerShell): nothing to remove.
NO_DESKTOP = 3


def _branch_worktrees(branch: str) -> list[str] | None:
    """The checkouts that have BRANCH checked out (git worktree list), or None when git cannot say."""
    r = _git_ok(LIFE_ROOT, "worktree", "list", "--porcelain")
    if r.returncode != 0:
        return None
    out, cur = [], None
    for line in r.stdout.splitlines():
        if line.startswith("worktree "):
            cur = os.path.realpath(line[len("worktree "):])
        elif line == f"branch refs/heads/{branch}" and cur:
            out.append(cur)
    return out


def _retire_checkout(lane_map: dict, lane: str, cfg: dict) -> list[str]:
    """Remove a stopped temporary lane's checkout and branch, or say what is kept. Nothing is removed unless the
    lane's checkout has its branch checked out (never a detached or other HEAD, nor a checkout elsewhere), and main
    holds that branch's tip; the branch is deleted only at the tip that was checked, and never main's."""
    kept: list[str] = []
    tree = _worktree(lane_map, lane)
    branch = cfg.get("branch") or f"lane/{lane}"
    main_branch = str(lane_map["lanes"][MAIN].get("branch") or "main")
    if branch in ("main", main_branch) or branch != f"lane/{lane}":
        return [f"branch {branch} (not this lane's own lane/{lane})"]
    there = _git_ok(LIFE_ROOT, "show-ref", "--verify", "-q", f"refs/heads/{branch}")
    if there.returncode not in (0, 1):
        return [f"branch {branch} (git cannot say whether it exists)"]
    sym = _git_ok(LIFE_ROOT, "symbolic-ref", "-q", f"refs/heads/{branch}")
    if sym.returncode == 0:                          # a symbolic ref names another branch: never this lane's to delete
        return [f"branch {branch} (a symbolic ref to {sym.stdout.strip()})"]
    if sym.returncode != 1:
        return [f"branch {branch} (git cannot say whether it is a symbolic ref)"]
    sha = ""
    if there.returncode == 0:
        tip = _git_ok(LIFE_ROOT, "rev-parse", "--verify", "-q", f"refs/heads/{branch}^{{commit}}")
        if tip.returncode != 0:
            return [f"branch {branch} (its tip cannot be read)"]
        sha = tip.stdout.strip()
    users = _branch_worktrees(branch)               # never pruned here: another worktree's registration is not ours
    if users is None:
        return [f"branch {branch} (git cannot list the checkouts that use it)"]
    if any(u != str(tree) for u in users):
        kept.append(f"branch {branch} (checked out at {', '.join(u for u in users if u != str(tree))})")
    if str(tree) in users and not tree.exists():
        kept.append(f"worktree {tree} (registered but missing: repair or prune it by hand)")
    if tree.exists():
        head = _git_ok(tree, "symbolic-ref", "-q", "HEAD")
        at = _git_ok(tree, "rev-parse", "--verify", "-q", "HEAD^{commit}")
        if head.returncode != 0 or head.stdout.strip() != f"refs/heads/{branch}":
            kept.append(f"worktree {tree} (its HEAD is not {branch}: "
                        f"{head.stdout.strip() or 'detached at ' + at.stdout.strip()[:12]})")
        elif at.returncode != 0 or at.stdout.strip() != sha:
            kept.append(f"worktree {tree} (its HEAD cannot be matched to {branch})")
    if not kept and sha and _git_ok(LIFE_ROOT, "merge-base", "--is-ancestor", sha, "refs/heads/main").returncode != 0:
        kept.append(f"branch {branch} at {sha[:12]} (main does not hold it)")
    if not kept and tree.exists():
        rm = _git_ok(LIFE_ROOT, "worktree", "remove", str(tree))
        if rm.returncode != 0:
            kept.append(f"worktree {tree} ({(rm.stderr or '').strip() or 'git refused'})")
    if not kept and sha and _git_ok(LIFE_ROOT, "update-ref", "--no-deref", "-d", f"refs/heads/{branch}",
                                    sha).returncode != 0:
        kept.append(f"branch {branch} (it moved while being retired)")
    return kept


def _settled(lane: str) -> bool:
    """LANE is stopped, from what exists (reconcile reads the tagged processes and sessions), not only its record.
    The caller holds the lane lock."""
    life = reconcile(lane)
    return not (life.get("armed") or life.get("stopping") or lane in _stop_request()
                or any(_running(life, k) != DEAD for k in ("writer", "heartbeat")))


def _exchange(a: Path, b: Path) -> None:
    """Swap two paths atomically (Linux renameat2 RENAME_EXCHANGE): neither name is ever missing or overwritten."""
    import ctypes

    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renameat2(-100, os.fsencode(a), -100, os.fsencode(b), 2) != 0:   # AT_FDCWD, RENAME_EXCHANGE
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err), str(a))


def _replace_map(path: Path, old: str, new: str, lane: str) -> None:
    """Install NEW as the map only if the map it displaces is OLD. The swap is one atomic exchange with a file in the
    git directory (same filesystem, outside the tree), so the map path always holds a whole file, and the displaced
    one is never deleted: an editor still writing through a descriptor it opened before the swap writes into that
    kept copy. A displaced map that is not OLD (an edit saved meanwhile) is swapped back; whatever the second swap
    displaces is kept too. Each attempt has its own file, so no version is ever overwritten or lost."""
    common = _common_dir(LIFE_ROOT)
    if not common:
        raise LifeError(f"the git directory of {LIFE_ROOT} cannot be resolved; [lane.{lane}] stays mapped")
    keep = Path(common) / "lane-retire"
    keep.mkdir(exist_ok=True)
    fd, name = tempfile.mkstemp(prefix=f"lanes-{lane}-{time.strftime('%Y%m%d-%H%M%S')}-", suffix=".toml", dir=keep)
    side = Path(name)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(new)
    try:
        _exchange(side, path)
    except OSError as exc:                           # nothing moved: the map is as it was
        side.unlink(missing_ok=True)
        raise LifeError(f"{MAP} could not be swapped ({exc}); [lane.{lane}] is still mapped and {lane} stays "
                        f"retiring: remove the table by hand") from None
    try:
        displaced = _read_record(side, MAP_MAX).decode("utf-8")   # never a FIFO's open: bounded and nonblocking
    except (OSError, UnicodeDecodeError):
        displaced = None
    if displaced == old:
        print(f"the map before the retire is kept at {side}")
        return
    try:
        _exchange(side, path)                        # undo: the displaced map goes back, this one goes aside again
    except OSError as exc:
        raise LifeError(f"{MAP} changed while {lane} was being retired and could not be swapped back ({exc}); "
                        f"the map that was there is {side}: compare and restore it by hand") from None
    raise LifeError(f"{MAP} changed while {lane} was being retired; it is restored, and {side} holds what the "
                    f"restore displaced (the new map, or a save made in between): run lane.sh retire {lane} again")


def life_retire(lane: str) -> int:
    """Retire a temporary lane: stop it, then remove its worktree, branch, shortcut, map entry and records. Refused
    while main has its work unsettled or the bus is another clone's; whatever cannot be removed safely is kept and
    reported, and the lane stays mapped and retiring (no start, recovery, claim or setup) until a later retire."""
    if lane not in TEMP_LANES:
        raise LifeError(f"only a temporary lane (lane-11 to lane-14) is retired; {lane} is not one", 2)
    _caller_refuses("stop")
    if not _common_dir(LIFE_ROOT):                    # resolved here, so no git runs under the runner lock below
        raise LifeError(f"{LIFE_ROOT} has no git directory git can name; nothing was retired")
    _bus_owner(bind=False)                           # another clone's bus: refused before anything is written
    prior, _ = read_life(lane)
    if prior.get("root") not in (None, str(LIFE_ROOT)):
        raise LifeError(f"{lane}'s lifecycle record belongs to {prior.get('root')}, not {LIFE_ROOT}")
    path = LIFE_ROOT / MAP
    try:                                             # the whole map: any edit to it while this runs refuses the retire
        old_map = _read_record(path, MAP_MAX).decode("utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        raise LifeError(f"{MAP} cannot be read ({exc}); nothing was retired") from None
    lane_map = parse_map(old_map)
    cfg = lane_map["lanes"].get(lane)
    new_map = None
    if cfg:                                          # the map edit is proven before anything is removed
        new_map = _map_without(old_map, lane)
        left = parse_map(new_map)["lanes"]
        if set(left) != set(lane_map["lanes"]) - {lane} or any(left[n] != lane_map["lanes"][n] for n in left):
            raise LifeError(f"{MAP}: [lane.{lane}] cannot be removed on its own; edit the map by hand", 2)
    open_work = _retire_outstanding(lane)
    if open_work:
        raise LifeError(f"{lane} has work main has not settled ({'; '.join(open_work)}); land or reject it first")
    with _runner_lock_settled(), lane_lock(lane):
        _bus_owner(bind=True)                        # this repository's bus from here on: no other clone binds it
        prior, _ = read_life(lane)
        if prior.get("root") not in (None, str(LIFE_ROOT)):
            raise LifeError(f"{lane}'s lifecycle record belongs to {prior.get('root')}, not {LIFE_ROOT}")
        life_dir(lane).mkdir(parents=True, exist_ok=True)
        (life_dir(lane) / "retiring").write_text(f"{time.time()}\n", encoding="utf-8")
    life_stop(lane)                                  # always: a missing or damaged record still has its processes found
    # The worker-operation lock too (lane_bus._worker_op_lock): a claim or an assignment prepared before this
    # point either published already, and the bus check below sees it, or publishes after, and its locked
    # attempt refuses a retiring lane.
    # Only this lane's locks: the slow cleanup (git, the desktop helper) never holds the main-runner lock other lanes'
    # starts and recoveries wait on; a start of this lane takes its lane lock and finds the retiring mark.
    with lane_lock(lane), _flock(bus_dir() / f"worker-{lane}.lock", 10.0, f"the {lane} worker-operation lock"):
        _bus_owner(bind=False)
        if not _settled(lane):
            raise LifeError(f"{lane}'s stop is still finishing; run lane.sh retire {lane} again")
        open_work = _retire_outstanding(lane)
        if open_work:                                # handed off while it stopped: it stays stopped, not retired
            (life_dir(lane) / "retiring").unlink(missing_ok=True)
            raise LifeError(f"{lane} handed off work while stopping ({'; '.join(open_work)}); it is stopped, "
                            "not retired: land or reject it, then retire again")
        try:
            now_map = _read_record(path, MAP_MAX).decode("utf-8")
        except (OSError, UnicodeDecodeError):
            now_map = None                           # fail-direction: unreadable counts as changed, so nothing is removed
        if now_map != old_map:
            raise LifeError(f"{MAP} changed while {lane} was being retired; run lane.sh retire {lane} again")
        kept = _retire_checkout(lane_map, lane, cfg) if cfg else []
        if kept:
            for k in kept:
                print(f"kept: {k}")
            raise LifeError(f"{lane} is stopped and stays retiring: land or remove what was kept, then retire again")
        sc = _run_bounded(["bash", str(LIFE_ROOT / "scripts/lane-desktop.sh"), "remove-one", lane], 60,
                          "lane-desktop.sh remove-one", capture_output=True, text=True)
        if sc.returncode == NO_DESKTOP:
            print(f"no Windows desktop here: {lane} has no shortcut to remove")
        elif sc.returncode != 0:                     # retried by the next retire: the lane stays mapped and retiring
            raise LifeError(f"{lane}'s shortcut could not be removed ({(sc.stderr or '').strip() or 'failed'}); "
                            f"it stays retiring: run lane.sh retire {lane} again")
        if new_map is not None:
            _replace_map(path, old_map, new_map, lane)
            print(f"removed [lane.{lane}] from {MAP}: commit it")
        clear(lane)
        shutil.rmtree(life_dir(lane), ignore_errors=True)
    print(f"retired {lane}")
    return 0


def life_stop(lane: str) -> int:
    _caller_refuses("stop")
    lanes_to = (*_mapped_lanes(LIFE_LANES[1:]), MAIN) if lane == "all" else (lane,)
    _check_settings()                                # a bad setting refuses before anything is recorded
    # Held for this command's life, before the request: a finisher started below waits until this command
    # has ended, however it ends (a kill included), before its first attempt.
    _hold_stop_active()
    # Each target's recovery owner is chosen and the request published in ONE journal-lock transaction, the
    # lock a finisher retires under (section 75 rounds 2 and 3): a finisher found alive here sees the
    # request before it can retire, and a new one waits until this command has ended, so a stop killed at
    # any step, publication included, is finished with no other command. A finisher that cannot be started
    # refuses the stop before anything is published.
    with _journal_lock():
        for one in lanes_to:
            try:
                _ensure_finisher_locked(one)
            except OSError as exc:
                raise LifeError(f"could not start the stop finisher for {one} ({exc}); nothing was stopped") from None
        # Every target is recorded in ONE write, before this stop waits for the bus or any lane (the
        # single-transaction lane lifecycle): a stop that runs out of time leaves its request for its finisher.
        gen = _stop_request_write(add=lanes_to)
        # And once more after the write, in the same hold: finishers chosen before it may have expired while
        # this stop was suspended, so the generation it just committed always has one (second performance
        # pass of section 75). A failure here is logged; the request already stands.
        for one in lanes_to:
            try:
                _ensure_finisher_locked(one)
            except OSError as exc:
                _log(one, f"could not start the stop finisher for {one} after publishing: {exc}")
    _step("stop:requested")
    try:
        _bus_owner(bind=False)
    except ForeignBus as exc:
        _foreign_bus_stop(lanes_to, exc)
        return 0
    _step("stop:admitted")
    # With main configured for claude, the four-lane teardown still runs for main (a four-lane writer started
    # before the map changed is stopped too), and the single-lane runner, which owns its own stop, is
    # stopped last, below.
    engine_known = _claude_main_or_unknown()
    claude_main = MAIN in lanes_to and engine_known is True
    failed: list[LifeError] = []
    if MAIN in lanes_to and engine_known is None:   # reconcile keeps main's request then; say so and retry
        failed.append(LifeError("the lane map cannot be read, so whether main is the claude runner cannot be told; "
                                "main's stop stays pending", 2))
    main_gen, main_failed = gen, False
    for one in lanes_to:
        try:
            with (main_runner_lock() if one == MAIN else contextlib.nullcontext()), lane_lock(one):
                life = reconcile(one)                # marks the requested stop, then finishes it (claims too)
                # A start that held the lock when this stop was requested finished the request and armed
                # the lane again: this stop came last, so it stops the lane now, under the same lock.
                if life.get("armed") or _running(life, "writer") != DEAD or _running(life, "heartbeat") != DEAD:
                    again = _stop_request_update(add=(one,))
                    if one == MAIN:
                        main_gen = again
                    life = reconcile(one)
                    if life.get("armed") or _running(life, "writer") != DEAD or _running(life, "heartbeat") != DEAD:
                        raise LifeError(f"{one} is still running after its stop; run 'bash scripts/lane.sh stop {one}' again")
                # This stop is done only once the generation it published is settled (a claude main's is
                # settled by its runner stop, below): a request reconcile kept (the engine could not be told)
                # is a retryable failure, never "stopped" (last closing pass of section 75).
                mine = main_gen if one == MAIN else gen
                if not (one == MAIN and claude_main) and 0 < _stop_request_at().get(one, 0) <= mine:
                    raise LifeError(f"{one}'s stop is still pending; run 'bash scripts/lane.sh stop {one}' again", 2)
            print(f"stopped {one}")
        except (LifeError, LaneError, BusContention) as exc:   # the rest still stop; the runner stop still runs
            failed.append(exc if isinstance(exc, LifeError) else LifeError(str(exc), 2 if isinstance(exc, BusContention) else 1))
            main_failed = main_failed or one == MAIN
            _ensure_finisher(one)                    # its request stays; the finisher retries it
    if claude_main:
        # Once, last, with no lifecycle lock held (run.sh takes the main-runner lock itself), from this
        # shell, for this checkout's runner, within this command's deadline. Main's request (the
        # generation it was last requested at) is taken out only once BOTH its four-lane teardown and the
        # runner stop succeeded: a failure of either leaves it pending for the finisher (section 75 round 1).
        _step("stop:runner")
        if _run_runner("stop") != 0:
            failed.append(LifeError("scripts/run.sh stop failed or ran out of time for main; run "
                                    "'bash scripts/lane.sh stop orchestrator' again", 2))
            _ensure_finisher(MAIN)
        elif not main_failed:
            _stop_request_update(drop=MAIN, upto=main_gen)
    if not _stop_integrator(force=(lane == "all" or MAIN in lanes_to), stop_gen=main_gen if MAIN in lanes_to else gen):
        failed.append(LifeError("integrator daemon did not stop within its grace window; retry stop", 2))
        for one in lanes_to:
            _ensure_finisher(one)
    if failed:
        # A timeout anywhere keeps the timeout status (2), whichever lock or call ran out of time.
        raise LifeError("; ".join(dict.fromkeys(str(e) for e in failed)), 2 if any(e.code == 2 for e in failed) else 1)
    return 0


def _foreign_bus_stop(lanes: tuple[str, ...], exc: ForeignBus) -> None:
    """A stop of LANES on a bus another clone owns (its owner file read and verified): shared by the stop
    and its finisher, so a retry takes the same decision (section 75 round 1). A lane with four-lane state
    in this clone bound the bus first, so with any, or with no claude main named, nothing here is this
    stop's: the requests are retired and the refusal stands. Otherwise every worker target is confirmed
    empty and retired, and this checkout's claude runner is stopped; main stays pending until it is."""
    at = _stop_request_at()
    engine = _claude_main_or_unknown()               # read once: both decisions below use this one answer
    if MAIN in lanes and engine is None:             # the engine cannot be told: main stays pending
        for one in lanes:
            if one != MAIN and read_life(one)[0].get("root") != str(LIFE_ROOT):
                _stop_request_update(drop=one, upto=at.get(one, 0))
        raise LifeError("the lane map cannot be read, so whether main is the claude runner cannot be told; "
                        "main's stop stays pending: fix the map, then run 'bash scripts/lane.sh stop orchestrator' again", 2)
    if any(read_life(one)[0].get("root") == str(LIFE_ROOT) for one in lanes) or not (MAIN in lanes and engine is True):
        for one in lanes:
            _stop_request_update(drop=one, upto=at.get(one, 0))
        _clear_integrator_stop_pending()
        raise exc
    for one in lanes:
        if one != MAIN:
            _stop_request_update(drop=one, upto=at.get(one, 0))
    _step("stop:runner")
    if _run_runner("stop") != 0:
        _ensure_finisher(MAIN)
        raise LifeError("scripts/run.sh stop failed or ran out of time for main; run "
                        "'bash scripts/lane.sh stop orchestrator' again", 2) from None
    _stop_request_update(drop=MAIN, upto=at.get(MAIN, 0), clear_integrator=True)


# --- the finisher (the single-transaction lane lifecycle) -------------------------------------------------------------
# A stop that cannot finish within its deadline (a suspended lock holder, a slow tmux) leaves its request
# in the journal. Its finisher, a detached `lanes.py lane finish-stop <lane>` outside every lane session,
# retries it with backoff until the lane's request is consumed. At most one runs per lane (its flock), and
# it always serves the lane's newest pending stop. It exits only by taking the journal lock, seeing nothing
# pending for its lane and releasing its flock while still holding the journal lock, so a stop published
# meanwhile either finds it alive (and is served) or finds its flock free (and starts a successor).
# A fault or trace (LANE_LIFE_FAULT, LANE_LIFE_TRACE) names the command it was given to: a finisher that
# inherited one would interrupt itself at the same step, every attempt.
_FINISH_STRIP = (LIFE_TAG, LIFE_SESSION_TAG, "IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_LANE_ROLE",
                 "IMPOSSIBLE_OS_LANE_SESSION", "OVERNIGHT_SEQUENCER_RUN", "TMUX", "TMUX_PANE",
                 "LANE_LIFE_FAULT", "LANE_LIFE_TRACE")


def _repo_key() -> str:
    return hashlib.sha256(str(LIFE_ROOT).encode()).hexdigest()[:16]


def _finisher_lock_path(lane: str) -> Path:
    """Keyed by the repository as the journal is: clones sharing a state directory each have their own
    finisher per lane (section 75 round 1)."""
    return state_dir() / "locks" / f"{lane}.finisher-{_repo_key()}.lock"


def _finisher_wait_path(lane: str) -> Path:
    """Held by the one successor waiting for LANE's finisher to leave."""
    return state_dir() / "locks" / f"{lane}.finisher-{_repo_key()}.wait.lock"


def _stop_active_path() -> Path:
    return state_dir() / "locks" / f"stop-active-{_repo_key()}.lock"


_STOP_ACTIVE_FD: list[int] = []


def _hold_stop_active() -> None:
    """A stop holds this lock shared for its whole life (the kernel releases it when the process ends, a
    kill included); a finisher takes it exclusively before each attempt, so it never races the stop that
    started it."""
    path = _stop_active_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    end = time.monotonic() + _left(10)
    while True:
        try:
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
            break
        except BlockingIOError:
            if time.monotonic() >= end:
                os.close(fd)
                raise LifeError(f"timed out waiting for the stop lock ({path})", 2) from None
            time.sleep(0.05)
    _STOP_ACTIVE_FD.append(fd)


def _wait_stop_idle(until: float) -> bool:
    """Wait (until the monotonic time UNTIL) for every running stop to end; True once none runs."""
    path = _stop_active_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return True                          # released when fd closes, below
            except BlockingIOError:
                if time.monotonic() >= until:
                    return False
                time.sleep(0.2)
    finally:
        os.close(fd)


def _journal_lock(timeout: float = 10.0):
    return _flock(state_dir() / "locks" / "stop-request.lock", timeout, "the stop request lock")


def _ensure_finisher(lane: str) -> None:
    """Start LANE's finisher for its pending stop unless one is alive, under the journal lock (see above).
    Best effort: a finisher that cannot be started is logged, and the next stop or tick tries again."""
    try:
        with _journal_lock():
            if lane not in _stop_request_at():
                return
            _ensure_finisher_locked(lane)
    except (LifeError, OSError) as exc:
        _log(lane, f"could not start the stop finisher for {lane}: {exc}")


def _lock_free(path: Path) -> bool:
    """Whether nobody holds the flock at PATH now (probed and released at once)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except BlockingIOError:
        return False
    finally:
        os.close(fd)


def _ensure_finisher_locked(lane: str) -> None:
    """Make sure a finisher will read LANE's journal after this publication; the caller holds the journal
    lock. No owner: start one. An owner alive: it may be about to retire on its bounded clock, so a waiting
    successor is started unless one is already waiting; the successor takes over when the owner leaves and
    reads the journal afresh, so no publication depends on an expiring owner (section 75 performance pass,
    replacing the expiry handoff rounds 4 to 10 kept patching). Raises when it cannot be started."""
    if not _lock_free(_finisher_lock_path(lane)) and not _lock_free(_finisher_wait_path(lane)):
        return                                       # an owner, and a successor already waiting for it
    env = {k: v for k, v in os.environ.items() if k not in _FINISH_STRIP}
    log = life_dir(lane) / "finisher.log"
    log.parent.mkdir(parents=True, exist_ok=True)
    with open(log, "ab") as out:
        # LIFECYCLE-WAIVER: the stop finisher only finishes a recorded stop, never starts or resumes a
        # lane or the run; it outlives this command by design, bounded by LANE_FINISH_SECS.
        subprocess.Popen([sys.executable, str(Path(__file__).resolve()), "lane", "finish-stop", lane],
                         cwd=LIFE_ROOT, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=out,
                         start_new_session=True)   # LIFECYCLE-WAIVER: deadline: bounded by LANE_FINISH_SECS


def _finish_pending(lane: str) -> None:
    """One attempt at LANE's pending stop, under the same locks a stop takes; for a claude main, then the
    runner stop, and main is taken out of the journal only once both succeeded. On a bus another clone
    owns it takes the stop's own decision (_foreign_bus_stop)."""
    if lane not in _stop_request_at() and not _integrator_stop_pending():
        return                                       # already finished: a second finisher acts on nothing
    try:
        _bus_owner(bind=False)
    except ForeignBus as exc:
        if lane in _stop_request_at():
            _foreign_bus_stop((lane,), exc)
        _clear_integrator_stop_pending()
        return
    gen = _stop_request_at().get(lane, 0)
    ig_seen = _integrator_stop_pending()
    err: Exception | None = None
    try:
        with (main_runner_lock() if lane == MAIN else contextlib.nullcontext()), lane_lock(lane):
            reconcile(lane)
    except (LifeError, LaneError, BusContention) as exc:
        err = exc
    if lane == MAIN and gen and _claude_main():
        if _run_runner("stop") != 0:
            raise LifeError("scripts/run.sh stop failed or ran out of time for main", 2)
        if err is None:
            _stop_request_update(drop=MAIN, upto=gen)
    if lane == MAIN or ig_seen or _integrator_stop_pending():
        if not _stop_integrator(force=(lane == MAIN), stop_gen=(gen or ig_seen or None)):
            err = err or LifeError("integrator daemon did not stop within its grace window", 2)
    if err is not None:
        raise err


def life_finish(lane: str) -> int:
    """`lane finish-stop LANE`: the detached finisher (see above). It is LANE's owner, or the one successor
    waiting for the owner to leave (then it reads the journal afresh). Every wait it makes is capped by its
    lifetime (LANE_FINISH_SECS), which is checked before each attempt, outside every lock; it retires on that
    clock, because any stop published while it lived started a successor (_ensure_finisher_locked). Its
    ownership is released before the journal lock, so a publisher never finds an owner already leaving."""
    path = _finisher_lock_path(lane)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        wait = os.open(_finisher_wait_path(lane), os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
        try:
            fcntl.flock(wait, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            os.close(wait)
            os.close(fd)
            return 0                                 # an owner and a waiting successor: nothing to add
        # Its lifetime starts now, before the wait: a suspended owner never holds it past it (a later
        # publication then finds no successor waiting and starts one).
        give_up = time.monotonic() + _env_secs("LANE_FINISH_SECS", strict=False)
        try:
            while True:
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    if time.monotonic() >= give_up:
                        os.close(fd)
                        return 1
                    time.sleep(0.2)
        finally:
            os.close(wait)                           # now the owner (or gone): the next publication starts one
    else:
        give_up = None
    try:
        lifetime = _env_secs("LANE_FINISH_SECS", strict=False)
        give_up = give_up or time.monotonic() + lifetime
        _step("finish:window")
        delay = 5.0
        while True:
            now = time.monotonic()
            if now >= give_up:
                os.close(fd)                         # retire: a later publication has its own successor
                fd = -1
                _log(lane, f"stop finisher gave up after {lifetime:g}s; run 'bash scripts/lane.sh stop {lane}'")
                return 1
            _set_deadline(min(_command_secs("stop"), give_up - now))
            # The stop that started this finisher (or any other) ends first: the finisher only takes over
            # what a stop left, and never races one.
            if _wait_stop_idle(give_up):
                try:
                    _finish_pending(lane)
                except (LifeError, LaneError, BusContention) as exc:
                    _log(lane, f"stop finisher: {exc}; retrying in {delay:g}s")
            try:
                with _journal_lock():
                    if lane not in _stop_request_at() and not _integrator_stop_pending():
                        os.close(fd)                 # released under the journal lock (see above)
                        fd = -1
                        return 0
            except LifeError as exc:
                _log(lane, f"stop finisher could not read the journal: {exc}")
            time.sleep(max(0.0, min(delay, give_up - time.monotonic())))
            delay = min(delay * 2, 60.0)
    finally:
        if fd >= 0:
            os.close(fd)


def _mark_stopping(lane: str, life: dict) -> None:
    """Record LANE's stop (disarmed, stopping) before anything of it is torn down."""
    _step("stop:reconciled")
    active = bool(life.get("armed")) or _running(life, "writer") != DEAD or _running(life, "heartbeat") != DEAD \
        or (lane == MAIN and _bus_holds(MAIN))
    life.update(armed=False, stopping=True)
    if lane == MAIN and active:
        life["phase_clear_owed"] = True
    write_life(lane, life)
    _step("stop:disarmed")


def _finish_stop(lane: str, life: dict) -> None:
    """The rest of a recorded stop, each step safe to repeat: the writer goes first (a disarmed lane is
    never recovered, so its heartbeat cannot restart it), then the heartbeat, then lane ownership."""
    _stop_kind(lane, life, "writer", _env_secs("LANE_STOP_WAIT_SECS", strict=False))
    _stop_kind(lane, life, "heartbeat", 5)
    _clear_bus_records(lane)
    if lane == MAIN:
        _clear_phase(life)
    _release_claims(lane)                            # before the stop is done: whoever finishes it releases them
    life["stopping"] = False
    if any(life.get(k) for k in ("armed", "writer", "heartbeat", "phase_clear_owed")):
        write_life(lane, life)
    else:                                            # a lane with nothing has no record: no root is left claimed
        (life_dir(lane) / "life.json").unlink(missing_ok=True)
    _step("stop:cleared")


def _release_claims(lane: str) -> None:
    """Release the bus claims of lanes that are no longer running (the bus's own stale-claim reaper). A
    release that fails or does not finish keeps the stop unfinished, so the next command retries it. A
    bus another clone owns holds no claim of this repository's, and an unbound one holds none at all
    (a bus is bound by its first lane start): nothing to release there, and the release must not bind it."""
    if not (bus_dir() / "repo.json").exists() or not _bus_is_ours():
        return
    try:
        reap = _run_bounded([sys.executable, str(LIFE_ROOT / "scripts/lane_bus.py"), "--repo-root", str(LIFE_ROOT),
                             "release-stopped", lane], _env_secs("LANE_REAP_SECS", strict=False),
                            "the claim release", capture_output=True, text=True, cwd=LIFE_ROOT)
    except LifeError as exc:                         # it ran out of time: the timeout status stands
        raise LifeError(f"the lanes are stopped but releasing their bus claims failed ({exc})", exc.code) from None
    except OSError as exc:
        raise LifeError(f"the lanes are stopped but releasing their bus claims failed (it did not finish: {exc}); "
                        "run this stop again") from None
    if reap.returncode != 0:
        raise LifeError("the lanes are stopped but releasing their bus claims failed "
                        f"({(reap.stderr or reap.stdout).strip()[-300:]}); run this stop again")


def _clear_phase(life: dict) -> None:
    """Clear the orchestrator's phase state once owed, unless a single-lane run of this repository owns it."""
    if not life.get("phase_clear_owed"):
        return
    owned_elsewhere = (LIFE_ROOT / ".claude/state/sequencer-armed").exists()
    sock, run, _heart = _run_identity()
    if not owned_elsewhere and _tmux(sock, "has-session", "-t", f"={run}").returncode == 0:
        tags = _session_tags(sock, run)
        owned_elsewhere = tags is not None and _session_owned(run, tags, sock)
    guard = LIFE_ROOT / ".claude/hooks/run_phase_guard.py"
    if not owned_elsewhere and (LIFE_ROOT / ".claude/state/sequencer-run.json").exists():
        if not guard.is_file() or _run_bounded([sys.executable, str(guard), "clear", "stopped via lane.sh"], 60,
                                               "clearing the phase state", cwd=LIFE_ROOT,
                                               capture_output=True, text=True).returncode != 0:
            raise LifeError("could not clear the phase state for main; run 'bash scripts/lane.sh stop orchestrator' again")
    life["phase_clear_owed"] = False
    write_life(MAIN, life)


def _prompt_mark(token: str) -> str:
    return f"@@lane-prompt-{token}@@"


def _expand_prompt(lane: str, token: str, argv: list[str]) -> list[str]:
    """ARGV with this launch's prompt marker replaced by the prompt file's text (the file the launch wrote in the
    lane's session directory). An argv without the marker is returned as it is."""
    mark = _prompt_mark(token)
    if not any(mark in a for a in argv):
        return argv
    path = life_dir(lane) / f"prompt-{token}"
    text = path.read_text(encoding="utf-8")
    path.unlink(missing_ok=True)                         # read once: the writer holds it in its argv from here
    return [a.replace(mark, text) for a in argv]


def life_exec(lane: str, token: str, argv: list[str]) -> int:
    """The writer pane's first act: under the lane lock, become the writer this launch admitted (or stop),
    then exec the writer itself, which keeps this PID and start time."""
    try:
        with lane_lock(lane, timeout=120):
            life = reconcile(lane, finish_stop=False)  # a pane finishes no stop: a command does that
            w = life.get("writer") or {}
            if w.get("pid") != os.getpid() or w.get("token") != token:
                _log(lane, f"writer pane {os.getpid()} (launch {token}) stands down: the record names "
                           f"{w.get('pid')} (launch {w.get('token')})")
                return 97                            # another launch, or a stop, replaced this one
            try:
                requested = lane in _stop_request()
            except LifeError:
                requested = False                    # an unreadable request is a command's to report, not this pane's
            if not life.get("armed") or life.get("stopping") or requested:
                _log(lane, f"writer pane {os.getpid()} (launch {token}) stands down: {lane} is being stopped")
                return 97
    except LaneError as exc:
        _log(lane, f"writer pane {os.getpid()} (launch {token}) stands down: {exc}")
        return 97
    try:
        argv = _expand_prompt(lane, token, argv)
    except OSError as exc:
        _log(lane, f"writer pane {os.getpid()} could not read its prompt: {exc}")
        return 127
    try:
        os.execvp(argv[0], argv)
    except OSError as exc:                            # the writer could not start: say why, the next tick recovers
        _log(lane, f"writer pane {os.getpid()} could not exec {argv[0]}: {exc}")
        return 127


def _route(lane: str) -> tuple[str, str]:
    """(socket, pane) for LANE's input: its running writer, in its registered pane, in its own session."""
    return _route_of(lane, reconcile(lane, supervise=True))


def _route_of(lane: str, life: dict) -> tuple[str, str]:
    """_route for a LIFE the caller reconciled under the lane lock it still holds."""
    state = _running(life, "writer")
    if state == DEAD:
        raise LifeError(f"lane '{lane}' has no running writer", 3)
    if state == UNKNOWN:
        raise LifeError(f"cannot tell whether {lane}'s writer is running")
    w = life["writer"]
    r = _tmux(w.get("socket", ""), "list-panes", "-s", "-t", f"={w.get('session')}", "-F", "#{pane_id}")
    if not w.get("pane") or r.returncode != 0 or w["pane"] not in r.stdout.split():
        raise LifeError(f"{lane}'s writer pane {w.get('pane') or '(none)'} is not in session '{w.get('session')}'")
    return w.get("socket", ""), w["pane"]


def life_attach(lane: str, watch: bool) -> int:
    _bus_owner(bind=False)
    with lane_lock(lane):
        socket, pane = _route(lane)
    cmd = ["tmux", *(["-S", socket] if socket else []), "attach", *(["-r"] if watch else []), "-t", pane]
    os.execvp(cmd[0], cmd)


def life_send(lane: str, msg: str, now: bool = False, expect: str = "") -> int:
    _caller_refuses("send")
    _bus_owner(bind=False)
    lanes_to = _mapped_lanes(LIFE_LANES) if lane == "all" else (lane,)
    with contextlib.ExitStack() as stack:
        for one in lanes_to:                         # every lock, in fixed order, until delivery is done
            stack.enter_context(lane_lock(one))
        routes, sessions, engines = [], [], {}
        for one in lanes_to:
            try:
                life = reconcile(one, supervise=True)
                routes.append((one, *_route_of(one, life)))
                sessions.append(str((life.get("writer") or {}).get("session") or ""))
                # The engine the start recorded, settled before anything is sent: nothing fallible runs after a send.
                engines[one] = str(life.get("engine") or _lane_cfg(working_map(LIFE_ROOT), one).get("engine") or "")
            except LifeError as exc:
                if lane == "all" and exc.code == 3:
                    print(f"skipped {one}: no running writer")
                    continue
                raise LifeError(f"nothing sent; {exc}") from None
        if not routes:
            raise LifeError("no running Antigravity lane writers")
        if expect:
            # The caller resolved one writer (socket, session, pane; a session name is new at every launch, so a
            # restarted server that reuses pane numbers still differs). A replacement, or another writer of this
            # number now running beside it, is never sent to.
            if [f"{socket}:{sess}:{pane}" for (_, socket, pane), sess in zip(routes, sessions)] != [expect]:
                raise LifeError(f"nothing sent; {lane}'s writer is no longer {expect}")
            other = _registered_writer_running(lane)
            if other:
                raise LifeError(f"nothing sent; {other} runs beside {lane}, so which writer owns it cannot be told")
        # The text exactly: tmux reads a trailing ";" of an argument as a command separator, so trailing semicolons
        # go as hex keys (send-keys -H 3b), which tmux never parses.
        body = msg.rstrip(";")
        for one, socket, pane in routes:
            # The pane goes only into target positions; the message is never rewritten.
            keys = (["send-keys", "-t", pane, "-l", "--", body, ";"] if body else []) \
                + ["send-keys", "-t", pane, "-H", "3b", ";"] * (len(msg) - len(body)) + ["send-keys", "-t", pane, "Enter"]
            if _tmux(socket, *keys).returncode != 0:
                raise LifeError(f"delivery to {one} ({pane}) failed")
            # `now`: Antigravity queues typed text until its step ends; Alt+M sends it at once, to the same pane
            # on the same route, under the same lock.
            if now and engines.get(one) == "agy" and _tmux(socket, "send-keys", "-t", pane, "M-m").returncode != 0:
                raise LifeError(f"typed into {one} ({pane}), but sending it now failed")
            print(f"sent to {one} ({pane})")
    return 0


def life_status(lane: str) -> int:
    _bus_owner(bind=False)                          # another clone's lanes are not this one's to reconcile
    for one in _mapped_lanes(LIFE_LANES) if lane == "all" else (lane,):
        with lane_lock(one):
            life = reconcile(one, supervise=True)
        w = life.get("writer") or {}
        print(f"{one:<8} writer={_running(life, 'writer')} heartbeat={_running(life, 'heartbeat')} "
              f"armed={'yes' if life.get('armed') else 'no'} (session {w.get('session') or '-'})")
    bus = _run_bounded([sys.executable, str(LIFE_ROOT / "scripts/lane_bus.py"), "--repo-root", str(LIFE_ROOT), "status"],
                       60, "the bus status", cwd=LIFE_ROOT)
    return bus.returncode                            # a bus report that failed is not a successful status


BUSY, IDLE, UNTOLD = 0, 3, 4


def life_busy(lane: str) -> int:
    """For single-lane admission: BUSY (and why) while a lane of this repository is armed, running or
    uncertain; IDLE only when it can be told that none is. Another repository's lanes are not this one's.
    Any other exit (an error, a lock that cannot be had) means busy to the caller."""
    if not _bus_is_ours():
        return IDLE
    untold = ""
    for one in _mapped_lanes(LIFE_LANES) if lane == "all" else (lane,):
        with lane_lock(one):
            life = reconcile(one)
        states = {kind: _running(life, kind) for kind in ("writer", "heartbeat")}
        for kind, state in states.items():
            if state == ALIVE:                       # positive evidence: a process of the lane runs
                print(f"4-lane Gemini lane '{one}' {kind} is running")
                return BUSY
        if life.get("armed") and lane == "all":
            print(f"4-lane Gemini lane '{one}' is still armed")
            return BUSY
        if UNKNOWN in states.values():
            untold = untold or f"cannot tell whether 4-lane Gemini lane '{one}' is running"
    if untold:                                       # uncertainty is the only evidence: not "busy", not "idle"
        print(untold)
        return UNTOLD
    return IDLE


def _log(lane: str, text: str) -> None:
    """Append to the lane's log. Best effort: a log that cannot be written never changes what a lifecycle
    command does (an exiting finisher raised here before releasing its ownership; section 75 round 8)."""
    with contextlib.suppress(OSError):
        life_dir(lane).mkdir(parents=True, exist_ok=True)
        with open(life_dir(lane) / "heartbeat.log", "a", encoding="utf-8") as fh:
            fh.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} [{os.getpid()}] {text}\n")


def life_tick(lane: str) -> int:
    """One heartbeat tick: reconcile, recover a dead writer (with backoff), beat, and nudge an idle one.
    A recovery takes the main-runner lock before the lane lock, the order every admission uses."""
    lane_map = working_map(LIFE_ROOT)
    try:
        ended = pending = False
        with lane_lock(lane, timeout=5):
            life = reconcile(lane, finish_stop=False)
            if not life.get("armed") or life.get("stopping") or lane in _stop_request():
                ended, pending = True, lane in _stop_request()
            else:
                due = _running(life, "writer") == DEAD and time.time() >= float((life.get("recovery") or {}).get("wait_until") or 0)
                if not due:
                    _tick_alive(lane, life)
        if ended:
            if pending:
                _ensure_finisher(lane)              # torn down from outside this heartbeat's own session
            return STOPPED                          # the heartbeat ends; the finisher (or a stop) tears down
        if not due:
            rc = _tick_main(lane)                    # the bus reaper runs with no lane lock held
            return 2 if _expired() else rc
        with main_runner_lock(), lane_lock(lane, timeout=5):
            life = reconcile(lane, finish_stop=False)   # again: the lock was let go to take them in order
            ended = not life.get("armed") or life.get("stopping") or lane in _stop_request()
            pending = lane in _stop_request()
            if not ended and _running(life, "writer") == DEAD and not _retiring(lane) \
                    and time.time() >= float((life.get("recovery") or {}).get("wait_until") or 0):
                _recover(lane_map, lane, life)          # a lane being retired is never relaunched
            if not ended:
                _tick_alive(lane, life)
        if ended:
            if pending:
                _ensure_finisher(lane)
            return STOPPED
    except (LifeError, BusContention) as exc:
        _log(lane, f"tick skipped: {exc}")
        if _expired():                               # the deadline ran out: not a successful tick
            return 2
    rc = _tick_main(lane)
    return 2 if _expired() else rc


def _recover(lane_map: dict, lane: str, life: dict) -> None:
    """Restart LANE's dead writer and escalate repeated deaths of a worker to main. The caller holds the
    main-runner lock and then the lane lock."""
    tick_secs = int(life.get("tick_secs") or 60)
    now, rec = time.time(), dict(life.get("recovery") or {})
    rec["deaths"] = int(rec.get("deaths") or 0) + 1
    rec["wait_until"] = now + min(3600, tick_secs * 2 ** min(rec["deaths"], 5))
    rec["last_restart"] = now
    life["recovery"] = rec
    write_life(lane, life)
    _log(lane, f"writer for {lane} is gone -- recovering (death {rec['deaths']})")
    failed = False
    try:
        _bus_owner(bind=True)
        _single_lane_conflict(lane)
        _prepare_checkout(lane_map, lane)
        _launch_writer(lane_map, lane, life, "resume")
    except LifeError as exc:
        failed = True
        _log(lane, f"restart failed for {lane}: {exc}")
    life["recovery"] = rec                          # the launch re-read the record: this tick's count stands
    if (failed or rec["deaths"] >= 2) and lane != MAIN and not rec.get("escalated"):
        env = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "orchestrator", "IMPOSSIBLE_OS_LANE": MAIN}
        if _run_bounded([sys.executable, str(LIFE_ROOT / "scripts/lane_bus.py"), "--repo-root", str(LIFE_ROOT),
                         "message", MAIN, "--to", MAIN, "--kind", "heal", "--summary",
                         f"Lane {lane} crash/restart failure ({rec['deaths']} death(s))"], 30, "the heal message",
                        env=env, capture_output=True, text=True, cwd=LIFE_ROOT).returncode == 0:
            rec["escalated"] = True
    write_life(lane, life)


def _tick_alive(lane: str, life: dict) -> None:
    """The rest of a tick under the lane lock: beat a running writer, write health, nudge an idle one."""
    now, rec = time.time(), life.get("recovery") or {}
    state = _running(life, "writer")
    if state == ALIVE:
        if _beat(lane, life["writer"]["pid"]) and rec.get("last_restart") and now - float(rec["last_restart"]) >= 3600:
            life["recovery"] = {}
            write_life(lane, life)
    elif state == UNKNOWN:
        _log(lane, f"writer state for {lane} is uncertain; treating it as alive")
    _health(lane, life)
    try:
        nudge = _nudge_due(lane, life, state)
        route = _route_of(lane, life) if nudge and _pending_work(lane) else None
        if route and not _attached(route[0], life["writer"]["session"]):
            _tmux(route[0], "send-keys", "-t", route[1], "-l", "--",
                  f"Check scripts/lane_bus.py poll {lane} --ack and continue the lane loop.", ";",
                  "send-keys", "-t", route[1], "Enter")
    except LifeError as exc:
        _log(lane, f"tick: {exc}")


def _tick_main(lane: str) -> int:
    if lane == MAIN:
        with contextlib.suppress(LifeError):        # the next tick reaps again
            _run_bounded([sys.executable, str(LIFE_ROOT / "scripts/lane_bus.py"), "--repo-root", str(LIFE_ROOT),
                          "reap-stale", "--apply"], 60, "the stale-claim reaper", capture_output=True, text=True,
                         cwd=LIFE_ROOT)
    return 0


def _attached(socket: str, session: str) -> bool:
    """True when a person may be typing in the writer's window: a writable client attached with key input in
    the last LANE_TYPING_SECS, or when that cannot be told (never "nobody is there"). A window left open is not
    someone typing: before 2026-12-01 any writable client held every nudge back, and the operator keeps all
    three lane windows attached, so no lane was ever nudged."""
    r = _tmux(socket, "list-clients", "-t", f"={session}", "-F", "#{client_readonly} #{client_activity}")
    if r.returncode != 0:
        return True
    quiet, now = _env_secs("LANE_TYPING_SECS", strict=False), time.time()
    for line in r.stdout.splitlines():
        readonly, _, activity = line.strip().partition(" ")
        if readonly != "0":
            continue
        try:
            if now - float(activity) < quiet:
                return True
        except ValueError:
            return True
    return False


def _nudge_due(lane: str, life: dict, state: str) -> bool:
    """Whether a live writer has been idle past LANE_IDLE_SECS. An idleness that cannot be told never nudges,
    whatever the threshold (zero included), so no prompt is typed into a pane that may be working."""
    if state != ALIVE:
        return False
    idle = _idle_secs(lane, life)
    return idle is not None and idle >= _env_secs("LANE_IDLE_SECS", strict=False)


def _codex_idle_secs(lane: str, life: dict) -> int | None:
    """How long a Codex writer's own pane has shown the same screen, or None when that cannot be read. Codex writes
    no lane transcript, and tmux's activity time belongs to the whole window (an operator's split refreshes it),
    so each tick hashes the registered writer pane's content and records when it last changed."""
    route = None
    with contextlib.suppress(LifeError, OSError, ValueError, TypeError):
        route = _route_of(lane, life)
    if not route:
        return None
    r = _tmux(route[0], "capture-pane", "-p", "-t", route[1])
    if r.returncode != 0:
        return None
    seen = hashlib.sha256(r.stdout.encode("utf-8", "surrogateescape")).hexdigest()
    path, now = life_dir(lane) / "codex-activity.json", time.time()
    last: dict = {}
    with contextlib.suppress(OSError, ValueError):
        last = json.loads(_read_record(path).decode("utf-8"))
    if not isinstance(last, dict) or last.get("pane") != route[1] or last.get("hash") != seen \
            or not _is_time(last.get("since")) or last["since"] > now:
        last = {"pane": route[1], "hash": seen, "since": now}
        with contextlib.suppress(OSError):
            _atomic_write(path, json.dumps(last))
    return max(0, int(now - float(last["since"])))


def _idle_secs(lane: str, life: dict) -> int | None:
    """Seconds LANE's writer has been idle, or None when that cannot be told (never nudged then)."""
    if life.get("engine") == "codex":
        return _codex_idle_secs(lane, life)
    sdir = life_dir(lane)
    for f in (sdir / "transcript-path",):
        with contextlib.suppress(OSError, ValueError):
            return int(time.time() - Path(f.read_text().strip()).stat().st_mtime)
    with contextlib.suppress(OSError):
        sid = (sdir / "session-id").read_text().strip()
        brain = Path(os.environ.get("RUN_AGY_BRAIN_DIR") or Path.home() / ".gemini/antigravity-cli/brain")
        return int(time.time() - (brain / sid / ".system_generated/logs/transcript.jsonl").stat().st_mtime)
    return int(time.time() - float(life.get("armed_at") or time.time()))


def _pending_work(lane: str) -> bool:
    r = _run_bounded([sys.executable, str(LIFE_ROOT / "scripts/lane_bus.py"), "--repo-root", str(LIFE_ROOT), "poll", lane, "--json"],
                     30, "the bus poll", capture_output=True, text=True, cwd=LIFE_ROOT)
    with contextlib.suppress(ValueError):
        data = json.loads(r.stdout or "{}")
        return r.returncode == 0 and bool(data.get("unread_count", 0) > 0 or data.get("ready_handoffs"))
    return False


def _health(lane: str, life: dict) -> None:
    w = life.get("writer") or {}
    _atomic_write(life_dir(lane) / "health.json", json.dumps({
        "lane": lane, "pid": w.get("pid"), "alive": _running(life, "writer") == ALIVE,
        "deaths": int((life.get("recovery") or {}).get("deaths") or 0), "updated_at": time.time(),
        "recovery_failed": int((life.get("recovery") or {}).get("deaths") or 0) >= 2,
    }, indent=2, sort_keys=True) + "\n")


def _canon_session_lane(raw: str) -> str:
    """Lane name accepted by `session-start`: any LIFE_LANES name, or a registered manual lane (lane-17..lane-19)."""
    import lane_registry                              # noqa: PLC0415  (it imports this module)
    m = re.fullmatch(r"lane-(\d{1,2})", raw)
    if m and int(m.group(1)) in lane_registry.MANUAL_NUMBERS:
        return raw
    return _canon_lane(raw, False)


def _canon_lane(raw: str, allow_all: bool) -> str:
    lane = {"orchestrator": MAIN}.get(raw, raw)
    if lane in LIFE_LANES or (allow_all and lane == "all"):
        return lane
    raise LifeError(f"unknown lane {raw!r} (orchestrator, lane-1 to lane-8, lane-11 to lane-14"
                    f"{', all' if allow_all else ''})", 2)


LANE_USAGE = "usage: lane.sh setup-worktrees|start|attach|watch|send|stop|status|retire ..."


def _primary_only() -> None:
    """Lane records are shared by every checkout of the repository and name the primary checkout as their
    root, so lifecycle commands run from the primary checkout's copy, never a linked worktree's."""
    git = LIFE_ROOT / ".git"
    common = _common_dir(LIFE_ROOT)
    if common and not (git.is_dir() and os.path.realpath(git) == common):
        raise LifeError(f"{LIFE_ROOT} is a linked worktree; run lane.sh from the primary checkout "
                        f"({os.path.dirname(common)})", 2)


def lane_main(argv: list[str]) -> int:
    """`lanes.py lane <command>`: what scripts/lane.sh runs."""
    cmd, rest = (argv[0] if argv else "status"), argv[1:]
    _set_deadline(_command_secs(cmd))
    try:
        _primary_only()
        if cmd == "start" and rest:
            if any(a.startswith("--effort") for a in rest[1:]):
                raise LifeError("lane.sh start rejects --effort: a lane's effort comes from .conclave/lanes.toml", 2)
            if set(rest[1:]) - {"--fresh"}:
                raise LifeError("usage: lane.sh start <orchestrator|lane-1..lane-8|lane-11..lane-14|all> [--fresh]", 2)
            mode = "fresh" if "--fresh" in rest[1:] else "resume"
            lane = _canon_lane(rest[0], True)
            began = _stop_gen()                      # one read for every target (the single-transaction lane lifecycle)
            for one in CORE_LANES if lane == "all" else (lane,):   # a helper or temporary lane starts only by name
                life_start(one, mode, began)
            return 0
        if cmd == "stop" and len(rest) == 1:
            return life_stop(_canon_lane(rest[0], True))
        if cmd in ("attach", "watch") and len(rest) == 1:
            lane = _canon_lane(rest[0], False)
            if lane == MAIN and str(_lane_cfg(working_map(LIFE_ROOT), MAIN).get("engine")) == "claude":
                os.chdir(LIFE_ROOT)                   # main is the single-lane runner's: its own attach
                os.execvp("bash", ["bash", str(LIFE_ROOT / "scripts/run.sh"), cmd])
            return life_attach(lane, cmd == "watch")
        if cmd == "send" and len(rest) >= 2 and rest[1]:
            # lane.sh send LANE MSG [--now] [--expect SOCKET:SESSION:PANE]
            opts, now, expect = rest[2:], False, ""
            while opts:
                if opts[0] == "--now":
                    now, opts = True, opts[1:]
                elif opts[0] == "--expect" and len(opts) > 1 and opts[1]:
                    expect, opts = opts[1], opts[2:]
                else:
                    raise LifeError("usage: lane.sh send LANE MESSAGE [--now] [--expect SOCKET:SESSION:PANE]", 2)
            return life_send(_canon_lane(rest[0], True), rest[1], now=now, expect=expect)
        if cmd == "session-start" and len(rest) >= 5 and rest[3] == "--":
            # lane.sh session-start LANE NAME CWD -- [-e K=V ...] CMD: a registered session under LANE's number
            env, tail = [], rest[4:]
            while len(tail) > 1 and tail[0] == "-e":
                env.append(tail[1])
                tail = tail[2:]
            if len(tail) != 1:
                raise LifeError("usage: lane.sh session-start LANE NAME CWD -- [-e K=V ...] CMD", 2)
            return life_session_start(_canon_session_lane(rest[0]), rest[1], rest[2], env, tail[0])
        if cmd == "status":
            return life_status(_canon_lane(rest[0], True) if rest else "all")
        if cmd == "busy":
            try:
                return life_busy(_canon_lane(rest[0], True) if rest else "all")
            except (LifeError, LaneError, BusContention) as exc:  # cannot be told: never idle (admission reads it as busy)
                print(f"cannot tell whether the 4-lane Gemini lanes are running ({exc})")
                return UNTOLD
        if cmd == "tick" and len(rest) == 1:
            return life_tick(_canon_lane(rest[0], False))
        if cmd == "stopped-since" and len(rest) == 2 and _ascii_digits(rest[1]):
            # run.sh start asks this under the runner lock: 0 when a stop of LANE was requested after the
            # journal generation the start was admitted on (it refuses), 3 when none was.
            return 0 if _stop_last(_canon_lane(rest[0], False)) > int(rest[1]) else 3
        if cmd == "finish-stop" and len(rest) == 1:  # the detached finisher (the single-transaction lane lifecycle)
            return life_finish(_canon_lane(rest[0], True))
        if cmd == "exec" and len(rest) >= 4 and rest[2] == "--":
            return life_exec(_canon_lane(rest[0], False), rest[1], rest[3:])
        if cmd == "retire" and rest:
            targets = list(dict.fromkeys(_canon_lane(r, False) for r in rest))
            # Each target may need a whole stop and its cleanup (git, the shortcut helper): its own budget.
            _set_deadline(len(targets) * (_command_secs("stop") + 120))
            for one in targets:
                life_retire(one)
            return 0
        if cmd == "setup-worktrees":
            for one in _mapped_lanes(LIFE_LANES[1:]):
                with lane_lock(one):                 # retire holds it: a retired lane's checkout is never remade
                    lane_map = working_map(LIFE_ROOT)
                    if one in lane_map["lanes"] and not _retiring(one):
                        other = _registered_writer_running(one)
                        if other:                    # a writer outside the lane system owns that checkout today
                            print(f"skipped {one}: {other} is running in its checkout")
                            continue
                        _prepare_checkout(lane_map, one, agents=False)
            return 0
        print(LANE_USAGE, file=sys.stderr)
        return 2
    except LifeError as exc:
        print(f"REFUSED: {exc}", file=sys.stderr)
        return 2 if exc.code == 2 else 1
    except BusContention as exc:                     # retried by the next command; nothing was given up
        print(f"REFUSED: {exc}; nothing was given up, run it again", file=sys.stderr)
        return 2
    except LaneError as exc:
        print(f"REFUSED: {exc}", file=sys.stderr)
        return 1


def _command_secs(cmd: str) -> float:
    """The deadline one lane command runs under (the single-transaction lane lifecycle). A stop or start may wait for two
    teardowns of LANE_STOP_WAIT_SECS each (its own internal 3x allowance per kind) plus lock and tmux
    time; every other command 30 s. LANE_COMMAND_SECS overrides it (tests, a slow host)."""
    raw = os.environ.get("LANE_COMMAND_SECS") or ""
    try:
        val = float(raw) if raw else 0.0
    except ValueError:
        val = 0.0
    if math.isfinite(val) and 0 < val <= 7200:
        return val
    if cmd in ("start", "stop"):
        return 6 * _env_secs("LANE_STOP_WAIT_SECS", strict=False) + 30
    return 30.0


def main(argv: list[str]) -> int:
    if not argv:
        print(__doc__, file=sys.stderr)
        return 2
    cmd, rest = argv[0], argv[1:]
    if cmd == "lane":
        return lane_main(rest)
    if cmd == "check-staged" and rest in ([], ["--replay"]):
        return check_staged(Path.cwd(), replay=bool(rest))
    root = Path(__file__).resolve().parent.parent
    try:
        # Needs no map: a record is cleared after its lane left the map, and while the map is broken.
        if cmd == "clear" and len(rest) == 1:
            _assert_lanes_cli_caller(root, "clear", rest[0])
            clear(rest[0])
            return 0
        if cmd == "check-push-lock" and not rest:
            return 0 if push_lock_held() else 1
        if cmd == "caller-identity" and len(rest) <= 1:
            target = Path(rest[0]).resolve() if rest else Path.cwd().resolve()
            ident = caller_identity()
            checkout_role = "none"
            checkout_lane = ""
            try:
                toplevel = _rev_path(target, "--show-toplevel")
            except LaneError:
                if (target / ".git").exists() or (target / MAP).exists():
                    raise
            else:
                try:
                    t_map = committed_map(toplevel)
                except LaneError:
                    if (toplevel / MAP).exists():
                        t_map = working_map(toplevel)
                    else:
                        t_map = None
                if t_map is not None:
                    who = committer(t_map, toplevel)
                    if who == MAIN:
                        checkout_role = "orchestrator"
                        checkout_lane = MAIN
                    elif who is not None:
                        checkout_role = str(t_map["lanes"][who].get("role") or "extra")
                        checkout_lane = who
                    else:
                        manual_lane = manual_lane_for_worktree(toplevel)
                        if manual_lane:
                            checkout_role = "manual"
                            checkout_lane = manual_lane
            print(json.dumps({
                **ident,
                "checkout_role": checkout_role,
                "checkout_lane": checkout_lane,
            }))
            return 0
        if cmd == "role-of" and len(rest) <= 1:
            target = Path(rest[0]).resolve() if rest else Path.cwd().resolve()
            try:
                toplevel = _rev_path(target, "--show-toplevel")
            except LaneError as exc:
                if (target / ".git").exists() or (target / MAP).exists():
                    raise
                print("none")
                return 0
            try:
                t_map = committed_map(toplevel)
            except LaneError:
                if not (toplevel / MAP).exists():
                    print("none")
                    return 0
                t_map = working_map(toplevel)
            who = committer(t_map, toplevel)
            if who is None:
                print("none")
            elif who == MAIN:
                print("orchestrator")
            else:
                print(t_map["lanes"][who].get("role") or "extra")
            return 0
        lane_map = committed_map(root)
        if cmd == "beat" and len(rest) >= 5 and rest[1] == "--pid" and rest[3] == "--task":
            name = rest[0]
            _assert_lanes_cli_caller(root, "beat", name)
            if name == MAIN or name not in lane_map["lanes"]:
                raise LaneError(f"{name!r} is not an extra lane in the map")
            pid = int(rest[2])
            task = rest[4]
            extra = rest[5:]
            keep_lease = False
            i = 0
            status = None
            branch = None
            role = None
            while i < len(extra):
                tok = extra[i]
                if tok == "--keep-lease":
                    keep_lease = True
                    i += 1
                elif tok in ("--status", "--branch", "--role") and i + 1 < len(extra):
                    val = extra[i + 1]
                    if tok == "--status":
                        status = val
                    elif tok == "--branch":
                        branch = val
                    elif tok == "--role":
                        role = val
                    i += 2
                else:
                    raise ValueError(f"unexpected argument {tok!r}")
            print(beat(name, pid, task, status=status, branch=branch, role=role, preserve_existing=keep_lease))
            return 0
        if cmd == "live" and not rest:
            print(json.dumps(states(lane_map)))
            return 0
    except (LaneError, ValueError) as exc:
        print(f"[lanes] {exc}", file=sys.stderr)
        return 2
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
