#!/usr/bin/env python3
"""Every lane by number, 1 to 19: the one list the watcher and the shortcuts read (the lane registry).

Lane-system lanes (1 to 8, and 11 to 14 while they are temporary lanes) are defined in .conclave/lanes.toml; the
sessions beside them (the watcher, the mechanics session, standalone writers, the campaigns of other repositories)
in .conclave/registry.toml. This module merges both into one row per number. A temporary lane that was retired has
no definition and reads as retired; any other number with nothing defined is a configuration error the rows show
(never a silently missing target).

    lane_registry.py list [--json]      one row per number: number, name, kind, engine, repository, session
    lane_registry.py number <name>      the number a lane or session is registered under (shortcut badges)

Exit 2 when the registry or the lane map cannot be read or validated.
"""
from __future__ import annotations

import json
import os
import pathlib
import re
import sys
import tomllib

HERE = pathlib.Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
lanes = __import__("lanes")

REGISTRY = ".conclave/registry.toml"
KINDS = ("watcher", "session", "campaign", "manual")
ENTRY_KEYS = {"number", "name", "kind", "engine", "repository", "session"}
OPTIONAL_KEYS = {"server", "migrating_to"}
NUMBERS = range(1, 20)
# Fixed engine per manual lane number (17 = Claude, 18 = Codex, 19 = Gemini/agy).
MANUAL_ENGINES = {17: "claude", 18: "codex", 19: "agy"}
MANUAL_NUMBERS = tuple(sorted(MANUAL_ENGINES))
# Numbers that must always have a definition: the three worker lanes in the lane map, the watcher, the two
# campaigns and the three manual operator lanes in the registry. The numbers the three-lane system removed (helpers 4 to
# 8, the mechanics session 10, the temporary lanes 11 to 14) read as retired, never missing.
REQUIRED_IN_MAP = (1, 2, 3)
REQUIRED_IN_REGISTRY = (9, 15, 16, 17, 18, 19)
RETIRED_NUMBERS = (4, 5, 6, 7, 8, 10, 11, 12, 13, 14)
ENGINES = ("claude", "codex", "agy")
REGISTRY_MAX = 64 * 1024
NAME_RE = re.compile(r"[a-z][a-z0-9-]{0,63}")
SESSION_RE = re.compile(r"[A-Za-z0-9_.-]{1,100}")


class RegistryError(Exception):
    pass


def _need(cond, why: str) -> None:
    if not cond:
        raise RegistryError(f"{REGISTRY}: {why}")


def parse_registry(text: str) -> list[dict]:
    """The validated registry entries. Anything unexpected refuses."""
    try:
        data = tomllib.loads(text)
    except tomllib.TOMLDecodeError as exc:
        raise RegistryError(f"{REGISTRY} cannot be read ({exc})") from None
    _need(set(data) <= {"entry"}, f"unknown keys {sorted(set(data) - {'entry'})}")
    entries = data.get("entry", [])
    _need(isinstance(entries, list), "entry must be an array of tables ([[entry]])")
    names: set[str] = set()
    manual_numbers: set[int] = set()
    for e in entries:
        _need(isinstance(e, dict) and ENTRY_KEYS <= set(e) <= ENTRY_KEYS | OPTIONAL_KEYS,
              f"an entry needs {sorted(ENTRY_KEYS)} (optional: {sorted(OPTIONAL_KEYS)}): {e!r}")
        _need(type(e["number"]) is int and e["number"] in NUMBERS, f"{e.get('name')}: number must be 1 to 19")
        _need(isinstance(e["name"], str) and NAME_RE.fullmatch(e["name"]) is not None,
              f"entry name {e.get('name')!r} is not lower-case-with-dashes")
        _need(e["name"] not in names, f"two entries are named {e['name']}")
        names.add(e["name"])
        _need(e["kind"] in KINDS, f"{e['name']}: kind must be one of {KINDS}")
        _need(e["engine"] in ENGINES, f"{e['name']}: engine must be one of {ENGINES}")
        _need(isinstance(e["repository"], str) and e["repository"], f"{e['name']}: repository must be a non-empty string")
        _need(not pathlib.PurePosixPath(e["repository"]).is_absolute(), f"{e['name']}: repository must be relative")
        _need(isinstance(e["session"], str) and SESSION_RE.fullmatch(e["session"]) is not None,
              f"{e['name']}: session must be a tmux session name")
        if e["kind"] == "manual" or e["number"] in MANUAL_ENGINES:
            _need(e["kind"] == "manual" and e["number"] in MANUAL_ENGINES,
                  f"{e['name']}: manual kind is reserved for numbers {list(MANUAL_NUMBERS)} (and vice versa)")
            expected_name = f"lane-{e['number']}"
            _need(e["name"] == expected_name,
                  f"{e['name']}: manual lane {e['number']} must be named {expected_name!r}")
            _need(e["number"] not in manual_numbers, f"two manual entries share number {e['number']}")
            manual_numbers.add(e["number"])
            expected_eng = MANUAL_ENGINES[e["number"]]
            _need(e["engine"] == expected_eng,
                  f"{e['name']}: manual lane {e['number']} engine is fixed to {expected_eng!r}, not {e['engine']!r}")
            expected_repo = f"../impossible-os-lane-{e['number']}"
            _need(e["repository"] == expected_repo,
                  f"{e['name']}: manual lane {e['number']} repository must be {expected_repo!r}")
            _need(not e.get("migrating_to"), f"{e['name']}: manual lane cannot set migrating_to")
        server = e.get("server", "")
        _need(isinstance(server, str) and (server == "" or server.startswith("/")
                                           or re.fullmatch(r"-L [A-Za-z0-9_.-]{1,64}", server) is not None),
              f"{e['name']}: server must be a socket path or '-L <label>'")
    for e in entries:
        to = e.get("migrating_to", "")
        _need(to == "" or (isinstance(to, str) and re.fullmatch(r"lane-\d{1,2}", to) is not None
                           and int(to[5:]) == e["number"]),
              f"{e['name']}: migrating_to must name the lane-system lane of its own number")
    # One tmux session is one writer: two entries naming the same session on the same server would give one live
    # writer two numbers and two delivery policies.
    seen: dict[tuple[str, str], str] = {}
    for e in entries:
        key = (socket_of(e.get("server", "")), e["session"])
        _need(key not in seen, f"{e['name']} and {seen.get(key)} name the same tmux session {e['session']}")
        seen[key] = e["name"]
    return entries


def socket_of(server: str) -> str:
    """A registry entry's tmux server as a socket path, the one rule the launchers, the watcher and the lifecycle
    share: a path as written; "-L <label>" in tmux's own socket directory ($TMUX_TMPDIR, else /tmp), where
    `tmux -L` puts it; "" the per-user default socket the standalone launchers name explicitly
    (/tmp/tmux-UID/default, whatever $TMUX_TMPDIR says)."""
    if server.startswith("/"):
        return server
    if server.startswith("-L "):
        return os.path.join(os.environ.get("TMUX_TMPDIR") or "/tmp", f"tmux-{os.getuid()}", server[3:])
    return f"/tmp/tmux-{os.getuid()}/default"


def _read_registry(root: pathlib.Path) -> str:
    """The registry's text, read bounded and without blocking (a FIFO or a link at its name refuses, never hangs a
    lifecycle command that holds its locks). A missing registry is an error: it is a tracked file."""
    try:
        raw = lanes._read_record(root / REGISTRY, max_bytes=REGISTRY_MAX + 1)
    except OSError as exc:
        raise RegistryError(f"{REGISTRY} cannot be read ({type(exc).__name__}: {exc.strerror or exc})") from None
    _need(len(raw) <= REGISTRY_MAX, f"longer than {REGISTRY_MAX} bytes")
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise RegistryError(f"{REGISTRY} cannot be read ({exc.reason})") from None


def rows(root: pathlib.Path) -> list[dict]:
    """One row per number 1 to 19, merged from the lane map and the registry. A number may hold a lane-map lane
    and registered sessions beside it (for example a migrating standalone session); `writers` lists them all.
    `state` is "defined", "retired" (a temporary lane with no definition) or "missing" (a required number with no
    definition: a configuration error)."""
    lane_map = lanes.working_map(root)
    entries = parse_registry(_read_registry(root))
    mapped = set(lane_map["lanes"])
    for e in entries:
        _need(e["name"] not in mapped, f"{e['name']} is a lane in the lane map; it is listed there, not here")
    out = []
    for n in NUMBERS:
        writers = []
        name = f"lane-{n}"
        if name in mapped:
            cfg = lane_map["lanes"][name]
            writers.append({"name": name, "kind": "lane", "engine": str(cfg.get("engine", "")),
                            "repository": cfg.get("worktree", ""), "session": "", "server": ""})
        for e in entries:
            # A session migrating into a lane-system lane counts only while that lane is in the map: retiring the
            # lane retires the session's number with it.
            if e["number"] == n and (not e.get("migrating_to") or e["migrating_to"] in mapped):
                writers.append({k: e.get(k, "") for k in ("name", "kind", "engine", "repository", "session", "server")})
        has_lane = any(w["kind"] == "lane" for w in writers)
        has_entry = any(w["kind"] != "lane" for w in writers)
        if (n in REQUIRED_IN_MAP and not has_lane) or (n in REQUIRED_IN_REGISTRY and not has_entry):
            state = "missing"                        # a permanent number lost its definition, whatever else it holds
        elif writers:
            state = "defined"
        elif n in RETIRED_NUMBERS:
            state = "retired"                        # a number the three-lane system removed
        else:
            state = "missing"
        out.append({"number": n, "state": state, "writers": writers})
    return out


def number_of(root: pathlib.Path, name: str) -> int | None:
    """The number NAME is registered under, or None: only a defined lane or entry has one."""
    for r in rows(root):
        if any(w["name"] == name for w in r["writers"]):
            return r["number"]
    return None


def with_lifecycle(got: list[dict]) -> list[dict]:
    """ROWS with each mapped lane's tmux session and socket from its lifecycle record ("" while it has no writer):
    a lane-system lane's session is made at start, so the registry learns it from the record, never from the map."""
    for r in got:
        for w in r["writers"]:
            if w["kind"] == "lane":
                life, malformed = lanes.read_life(w["name"])
                rec = (life.get("writer") or {}) if not malformed else {}
                w["session"], w["server"] = str(rec.get("session") or ""), str(rec.get("socket") or "")
                if malformed:
                    w["session"] = "(lifecycle record damaged)"
    return got


def main(argv: list[str]) -> int:
    root = pathlib.Path(lanes.LIFE_ROOT)
    try:
        if argv[:1] == ["list"]:
            got = with_lifecycle(rows(root))
            if "--json" in argv[1:]:
                print(json.dumps(got, indent=2))
            else:
                for r in got:
                    names = ", ".join(f"{w['name']} ({w['kind']}, {w['engine']}, session {w['session'] or '-'})"
                                      for w in r["writers"]) or "-"
                    print(f"{r['number']:>2}  {r['state']:<8} {names}")
            return 0
        if argv[:1] == ["number"] and len(argv) == 2:
            n = number_of(root, argv[1])
            if n is None:
                print(f"lane_registry: {argv[1]} is not registered", file=sys.stderr)
                return 1
            print(n)
            return 0
    except (RegistryError, lanes.LaneError) as exc:
        print(f"lane_registry: {exc}", file=sys.stderr)
        return 2
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
