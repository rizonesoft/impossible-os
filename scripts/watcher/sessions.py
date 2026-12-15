#!/usr/bin/env python3
"""The sessions the watcher knows beside the run on main, by name (.conclave/sessions.toml).

    sessions.py          one line per session: name, kind, engine, repository, tmux session

Exit 2 when the list cannot be read or validated.
"""
from __future__ import annotations

import os
import pathlib
import re
import sys
import tomllib

SCRIPTS = pathlib.Path(__file__).resolve().parent.parent
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))
import session_state  # noqa: E402

LIST = ".conclave/sessions.toml"
KINDS = ("watcher", "session", "campaign", "manual")
ENGINES = ("claude", "codex", "agy")
KEYS = {"name", "kind", "engine", "repository", "session"}
LIST_MAX = 64 * 1024
NAME_RE = re.compile(r"[a-z][a-z0-9-]{0,63}")
SESSION_RE = re.compile(r"[A-Za-z0-9_-]{1,64}")


class SessionsError(Exception):
    pass


def _need(cond, why: str) -> None:
    if not cond:
        raise SessionsError(f"{LIST}: {why}")


def parse(text: str) -> list[dict]:
    """The validated entries. Anything unexpected refuses."""
    try:
        data = tomllib.loads(text)
    except tomllib.TOMLDecodeError as exc:
        raise SessionsError(f"{LIST} cannot be read ({exc})") from None
    _need(set(data) <= {"session"}, f"unknown keys {sorted(set(data) - {'session'})}")
    entries = data.get("session", [])
    _need(isinstance(entries, list), "session must be an array of tables ([[session]])")
    names: set[str] = set()
    seen: dict[tuple[str, str], str] = {}
    for e in entries:
        _need(isinstance(e, dict) and KEYS <= set(e) <= KEYS | {"server"},
              f"a session needs {sorted(KEYS)} (optional: server): {e!r}")
        _need(isinstance(e["name"], str) and NAME_RE.fullmatch(e["name"]) is not None and e["name"] != "main",
              f"name {e.get('name')!r} is not lower-case-with-dashes, or is main, which is the run")
        _need(e["name"] not in names, f"two sessions are named {e['name']}")
        names.add(e["name"])
        _need(e["kind"] in KINDS, f"{e['name']}: kind must be one of {KINDS}")
        _need(e["engine"] in ENGINES, f"{e['name']}: engine must be one of {ENGINES}")
        _need(isinstance(e["repository"], str) and e["repository"]
              and not pathlib.PurePosixPath(e["repository"]).is_absolute(), f"{e['name']}: repository must be relative")
        _need(isinstance(e["session"], str) and SESSION_RE.fullmatch(e["session"]) is not None,
              f"{e['name']}: session must be a tmux session name")
        server = e.get("server", "")
        _need(isinstance(server, str) and (server == "" or server.startswith("/")
                                           or re.fullmatch(r"-L [A-Za-z0-9_.-]{1,64}", server) is not None),
              f"{e['name']}: server must be a socket path or '-L <label>'")
        # One tmux session is one writer: two names for it would be two delivery policies for one pane.
        key = (socket_of(server), e["session"])
        _need(key not in seen, f"{e['name']} and {seen.get(key)} name the same tmux session {e['session']}")
        seen[key] = e["name"]
    return entries


def socket_of(server: str) -> str:
    """An entry's tmux server as a socket path: a path as written; "-L <label>" in tmux's own socket directory
    ($TMUX_TMPDIR, else /tmp), where `tmux -L` puts it; "" the per-user default socket the launchers name explicitly
    (/tmp/tmux-UID/default, whatever $TMUX_TMPDIR says)."""
    if server.startswith("/"):
        return server
    if server.startswith("-L "):
        return os.path.join(os.environ.get("TMUX_TMPDIR") or "/tmp", f"tmux-{os.getuid()}", server[3:])
    return f"/tmp/tmux-{os.getuid()}/default"


def load(root: pathlib.Path) -> list[dict]:
    """The list in ROOT, read bounded and without blocking. A missing list is an error: it is a tracked file."""
    try:
        text = session_state.read_record(pathlib.Path(root) / LIST, max_bytes=LIST_MAX).decode("utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        raise SessionsError(f"{LIST} cannot be read ({type(exc).__name__}: {exc})") from None
    return parse(text)


def main() -> int:
    try:
        for e in load(SCRIPTS.parent):
            print("  ".join((e["name"], e["kind"], e["engine"], e["repository"], e["session"])))
    except SessionsError as exc:
        print(f"sessions: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
