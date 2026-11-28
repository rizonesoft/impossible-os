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
import json
import math
import os
import posixpath
import re
import stat
import subprocess
import sys
import time
import tomllib
from pathlib import Path

MAIN = "main"
OUTPUTS = ("commits", "reports")
ROLES = ("orchestrator", "worker")
STATUSES = ("idle", "working", "waiting-integration", "integrating")
LANE_KEYS = {"engine", "model", "worktree", "paths", "output", "limits"}
OPTIONAL_LANE_KEYS = {"role", "branch", "affinity"}
TOP_KEYS = {"stale_secs", "generated", "lane"}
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


class LaneError(Exception):
    """The map or the repository cannot be read, so nothing can be judged."""


class GitStalled(LaneError):
    """git did not run to an answer (it timed out or could not start), so nothing about the repository follows
    from it: never read as "absent"."""


def _need(cond, msg):
    if not cond:
        raise LaneError(f".conclave/lanes.toml: {msg}")


def is_orchestrator_only(path: str) -> bool:
    """True when `path` belongs exclusively to the orchestrator on main."""
    return any(_covers(entry, path) for entry in ORCHESTRATOR_ONLY_PATHS)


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
    lanes = data.get("lane")
    _need(isinstance(lanes, dict) and MAIN in lanes, "needs a [lane.main] table")
    owned: list[tuple[str, str]] = []
    trees: dict[str, str] = {}
    branches: dict[str, str] = {}
    allowed_keys = LANE_KEYS | OPTIONAL_LANE_KEYS
    for name, lane in lanes.items():
        _need(re.fullmatch(r"[a-z][a-z0-9-]*", name) is not None, f"lane name {name!r} is not lower-case-with-dashes")
        _need(len(name) <= NAME_MAX, f"lane name {name[:20]!r}... is longer than {NAME_MAX} characters")
        _need(isinstance(lane, dict) and LANE_KEYS <= set(lane) <= allowed_keys,
              f"[lane.{name}] needs {sorted(LANE_KEYS)} (optional: {sorted(OPTIONAL_LANE_KEYS)})")
        _need(all(isinstance(lane[k], str) and lane[k] for k in ("engine", "model", "worktree")),
              f"[lane.{name}] engine, model and worktree must be non-empty strings")
        _need(not os.path.isabs(lane["worktree"]), f"[lane.{name}] worktree must be relative to the primary tree")
        _need("\0" not in lane["worktree"], f"[lane.{name}] worktree must hold no NUL")
        _need(lane["output"] in OUTPUTS, f"[lane.{name}] output must be one of {OUTPUTS}")
        _need(isinstance(lane["limits"], dict), f"[lane.{name}] limits must be a table")
        _need(_strings(lane["paths"]), f"[lane.{name}] paths must be a list of relative paths")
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


@contextlib.contextmanager
def bus_lock():
    """Exclusive flock over all lane records and direct bus metadata."""
    b = bus_dir()
    b.mkdir(parents=True, exist_ok=True)
    lock_path = b / "bus.lock"
    fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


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


def active_section_claims() -> dict[tuple[str, int], str]:
    """Read active section claims from bus/claims.json -> {(todo_file, section_n): owner}.
    Returns empty dict if absent; returns {("", -1): "unknown"} if unreadable/corrupt while claims exist."""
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
            out[(tf, sec)] = own
    return out


def active_claim_leases() -> tuple[dict[str, list[str]], bool]:
    """Read active non-landed claim leases from bus/claims.json -> ({owner: [paths]}, damaged)."""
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
    out: dict[str, list[str]] = {}
    for entry in claims.values():
        if not isinstance(entry, dict):
            return {}, True
        if entry.get("state") == "landed":
            continue
        own = entry.get("owner")
        lp = entry.get("leased_paths")
        if not isinstance(own, str) or not own:
            return {}, True
        if lp is None:
            continue
        if not _strings(lp):
            return {}, True
        if own != MAIN and any(covers_orchestrator_only(p) for p in lp):
            return {}, True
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
        record = json.dumps(rec).encode()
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


def lane_trees(lane_map: dict, toplevel: Path, deadline: float | None = None) -> dict[Path, str]:
    """Each lane's worktree as the directory it resolves to. Two lanes resolving to one directory (a symlink
    alias, or another spelling of the primary tree) refuse: the committing lane is found by its tree."""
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


def committer(lane_map: dict, toplevel: Path, deadline: float | None = None) -> str | None:
    """The lane whose worktree is this tree, or None for a tree that is no lane's (an attended worktree)."""
    trees = lane_trees(lane_map, toplevel) if deadline is None else lane_trees(lane_map, toplevel, deadline=deadline)
    return trees.get(Path(toplevel).resolve())


def staged_paths(toplevel: Path, *only: str) -> dict[str, bool]:
    """The paths the index changes against HEAD, or which of `only` it changes, and whether it removes each."""
    out = _git(toplevel, "diff", "--cached", "--name-status", "-z", "--no-renames", "--no-ext-diff",
               "--ignore-submodules=none", "--", *only)         # diff.ignoreSubmodules must not hide a staged path
    fields = out.decode("utf-8", errors="surrogateescape").split("\0")
    return {p: status == "D" for status, p in zip(fields[::2], fields[1::2])}


def judge(lane_map: dict, me: str | None, paths, lane_states: dict[str, str], removed=frozenset(),
          leases: dict[str, list[str]] | None = None,
          claim_leases: dict[str, list[str]] | None = None) -> list[str]:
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
        held = reserved_by(lane_map, lane_states, p, leases=leases, claim_leases=claim_leases, exclude=MAIN)
        if not held and p not in removed:
            held = displaced_by(lane_map, lane_states, p, leases=leases, claim_leases=claim_leases, exclude=MAIN)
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
    try:
        raw = path.read_bytes()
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
        raise LaneError(f"{MAP} is not in HEAD")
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
        if k in ("IMPOSSIBLE_OS_LANE_ROLE", "IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_LANE_SESSION", "OVERNIGHT_SEQUENCER_RUN"):
            out[k] = v_b.decode("utf-8", errors="replace").strip()
    return out


def caller_identity() -> dict[str, object]:
    """Resolve effective lane identity from os.environ and /proc parent ancestry (outermost worker wins)."""
    env_role = os.environ.get("IMPOSSIBLE_OS_LANE_ROLE", "").strip()
    env_lane = os.environ.get("IMPOSSIBLE_OS_LANE", "").strip()
    in_lane_session = os.environ.get("IMPOSSIBLE_OS_LANE_SESSION", "").strip() == "1"
    in_overnight_run = os.environ.get("OVERNIGHT_SEQUENCER_RUN", "").strip() == "1"

    anc_worker_roles: list[str] = []
    anc_worker_lanes: list[str] = []
    orch_seen = env_role == "orchestrator" or env_lane == MAIN
    from_ancestry = False

    seen_pids: set[int] = set()
    pid = _proc_parent_pid(os.getpid())
    for _ in range(64):
        if pid <= 1 or pid in seen_pids:
            break
        seen_pids.add(pid)
        penv = _proc_env(pid)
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
            anc_worker_lanes.append(plane)
            from_ancestry = True
        elif plane == MAIN:
            orch_seen = True
            from_ancestry = True
        pid = _proc_parent_pid(pid)

    eff_lane = anc_worker_lanes[-1] if anc_worker_lanes else env_lane
    if anc_worker_roles or anc_worker_lanes or env_role == "worker" or (env_lane and env_lane != MAIN):
        eff_role = "worker"
    elif env_role:
        eff_role = env_role
    elif orch_seen:
        eff_role = "orchestrator"
        eff_lane = eff_lane or MAIN
    else:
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
            with bus_lock():
                lane_states = states(lane_map)
                leases = dynamic_leases(lane_map, lane_states)
                c_leases, claims_bad = active_claim_leases()
        else:
            lane_states = states(lane_map)
            leases = dynamic_leases(lane_map, lane_states)
            c_leases, claims_bad = active_claim_leases()
            if bus_dir().exists():
                with bus_lock():
                    lane_states = states(lane_map)
                    leases = dynamic_leases(lane_map, lane_states)
                    c_leases, claims_bad = active_claim_leases()
        if claims_bad:
            raise LaneError("bus/claims.json cannot be read or is damaged")
        ident = caller_identity()
        env_role = str(ident["role"])
        env_lane = str(ident["lane"])
        is_worker_actor = (
            env_role == "worker"
            or (bool(env_lane) and env_lane != MAIN)
            or (me not in (None, MAIN) and lane_map["lanes"].get(me, {}).get("role") == "worker")
        )
        override_disallowed = (
            is_worker_actor
            or bool(ident["in_lane_session"])
            or bool(ident["in_overnight_run"])
        )
        if (env_role == "worker" or (env_lane and env_lane != MAIN)) and me in (None, MAIN):
            reasons = [f"worker lane environment ({env_lane or env_role}) cannot commit directly to the main checkout"]
        elif env_role == "worker" or (env_lane and env_lane != MAIN):
            if env_lane and env_lane != MAIN and me != env_lane:
                reasons = [f"worker lane environment ({env_lane}) cannot commit in {me}'s checkout"]
        if not reasons and env_role == "orchestrator" and me not in (None, MAIN):
            reasons = [f"orchestrator environment cannot commit in worker lane {me}'s checkout"]
        if not reasons:
            paths = {} if clean else changed
            reasons = judge(lane_map, me, paths, lane_states, {p for p, gone in paths.items() if gone},
                            leases=leases, claim_leases=c_leases)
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


def main(argv: list[str]) -> int:
    if not argv:
        print(__doc__, file=sys.stderr)
        return 2
    cmd, rest = argv[0], argv[1:]
    if cmd == "check-staged" and rest in ([], ["--replay"]):
        return check_staged(Path.cwd(), replay=bool(rest))
    root = Path(__file__).resolve().parent.parent
    try:
        # Needs no map: a record is cleared after its lane left the map, and while the map is broken.
        if cmd == "clear" and len(rest) == 1:
            _assert_lanes_cli_caller(root, "clear", rest[0])
            clear(rest[0])
            return 0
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
