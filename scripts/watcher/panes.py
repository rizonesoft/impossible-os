#!/usr/bin/env python3
"""Where each writer's pane is: the one place the watcher learns it (steer.sh delivers there, check.sh reads it).

Each writer's pane comes from its own record, never from the first pane that looks like a writer:

- main: the run identity (`.claude/state/run-identity`: socket, session) and the pane the run recorded as its
  writer when it started (`IMPOSSIBLE_OS_WRITER_PANE` in that session, `.claude/state/run-pane-id` beside it);
- a lane: its lifecycle record (`lanes.read_life`: writer socket, session and pane).

A pane is returned only when, on that socket, it is still in that session, alive, and running a writer
(claude, node or agy). An operator's split, a writer started on a custom socket beside a same-named default
session, or a dead writer pane can therefore never take a steer or stand in for the writer's output
(Astra review of the bootloader recovery section rounds, 2026-12-02).

    panes.py [TARGET ...]    one `target<TAB>socket<TAB>session<TAB>pane` line per resolved writer
                             (no TARGET: main and every lane in the lane map that has a writer)

Exit 0 when every named TARGET resolved, 1 when one did not (its reason on stderr).
"""
from __future__ import annotations

import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
SCRIPTS = HERE.parent
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))
lanes = __import__("lanes")

WRITERS = ("claude", "node", "agy")


def _root():
    r = subprocess.run(["git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                       capture_output=True, text=True, timeout=30)  # deadline: one local rev-parse
    return pathlib.Path(r.stdout.strip()).parent


def _tmux(sock, *args):
    # deadline: 10 s, a local tmux query
    r = subprocess.run(["tmux", "-S", sock, *args], capture_output=True, text=True, timeout=10)
    return r.stdout if r.returncode == 0 else None


def verify(sock, session, pane):
    """'' when PANE on SOCK is alive in SESSION and runs a writer, else why not."""
    out = _tmux(sock, "list-panes", "-s", "-t", f"={session}", "-F",
                "#{pane_id}\t#{pane_dead}\t#{pane_current_command}")
    if out is None:
        return f"session {session} is not on {sock}"
    for line in out.splitlines():
        pid, dead, cmd = (line.split("\t") + ["", ""])[:3]
        if pid == pane:
            if dead == "1":
                return f"writer pane {pane} in {session} is dead"
            if cmd not in WRITERS:
                return f"writer pane {pane} in {session} runs {cmd or 'nothing'}, not a writer"
            return ""
    return f"writer pane {pane} is not in session {session}"


def resolve_main(root):
    try:
        sock, session = pathlib.Path(root, ".claude/state/run-identity").read_text().splitlines()[:2]
    except (OSError, ValueError):
        return None, "no run identity"
    env = _tmux(sock, "show-environment", "-t", f"={session}", "IMPOSSIBLE_OS_WRITER_PANE") or ""
    pane = env.strip().partition("=")[2]
    if not pane.startswith("%"):
        try:
            pane = pathlib.Path(root, ".claude/state/run-pane-id").read_text().strip()
        except OSError:
            pane = ""
    if not pane.startswith("%"):
        return None, f"run session {session} recorded no writer pane"
    why = verify(sock, session, pane)
    return (None, why) if why else ((sock, session, pane), "")


def resolve_lane(lane):
    life, _malformed = lanes.read_life(lane)
    w = life.get("writer") or {}
    sock, session, pane = w.get("socket"), w.get("session"), w.get("pane")
    if not (sock and session and isinstance(pane, str) and pane.startswith("%")):
        return None, f"{lane} has no recorded writer"
    why = verify(sock, session, pane)
    return (None, why) if why else ((sock, session, pane), "")


def resolve(target, root=None):
    return resolve_main(root or _root()) if target == "main" else resolve_lane(target)


def unsent(screen, marker):
    """True when the writer's input box still holds a line with marker, so the steer was typed but not sent.

    Claude Code draws its input box between the last two rule lines (all U+2500) of the screen; a submitted or
    queued message is drawn above them. On 2026-12-12 a steer stayed in the box for 25 minutes of a busy turn:
    the Enter typed right behind the text was taken as part of the paste, and the delivery was logged anyway.
    """
    lines = screen.splitlines()
    rules = [i for i, line in enumerate(lines) if line.strip() and set(line.strip()) == {"\u2500"}]
    if len(rules) < 2:
        return False
    return any(marker in line for line in lines[rules[-2] + 1:rules[-1]])


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["--unsent"] and len(argv) == 2:
        return 0 if unsent(sys.stdin.read(), argv[1]) else 1
    root = _root()
    named = bool(argv)
    targets = argv or ["main"] + [n for n in lanes.working_map(root)["lanes"] if n != "main"]
    rc = 0
    for t in targets:
        got, why = resolve(t, root)
        if got:
            print("\t".join((t, *got)))
        elif named:
            print(f"panes: {t}: {why}", file=sys.stderr)
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
