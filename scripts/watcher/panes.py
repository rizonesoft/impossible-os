#!/usr/bin/env python3
"""Where each writer's pane is: the one place the watcher learns it (steer.sh delivers there, check.sh reads it).

Each writer's pane comes from its own record, never from the first pane that looks like a writer:

- main: the run identity (`.claude/state/run-identity`: socket, session) and the pane the run recorded as its
  writer when it started (`IMPOSSIBLE_OS_WRITER_PANE` in that session, `.claude/state/run-pane-id` beside it);
- a listed session (.conclave/sessions.toml: the watcher, the Codex runners, the operator's terminals): the pane its
  launcher recorded in the session as IMPOSSIBLE_OS_WRITER_PANE;
- a campaign of another repository: the pane, on the campaign's own tmux server and session, whose process is the pid
  (or in the process group) its run records (build/unattended-launch.json, build/unattended-run.json).

A pane is returned only when, on that socket, it is still in that session, alive, and running a writer
(claude, node, agy or codex). An operator's split, a writer started on a custom socket beside a same-named default
session, or a dead writer pane can therefore never take a steer or stand in for the writer's output
(Astra review of the bootloader recovery section rounds, 2026-12-02).

    panes.py [TARGET ...]    one `target<TAB>socket<TAB>session<TAB>pane` line per resolved writer
                             (no TARGET: main and every listed writer that is live). A TARGET is main or a listed name
    panes.py --resolve TARGET  one `name<TAB>socket<TAB>session<TAB>pane<TAB>kind<TAB>engine` line: the writer's whole
                             identity from one read (steer.sh delivers by it and checks it again before typing)
    panes.py --status        one `name<TAB>kind<TAB>state<TAB>socket<TAB>pane` row for main and every listed session,
                             stopped and unresolved ones included, from one snapshot (check.sh prints the rows and
                             captures the live panes they name)
    panes.py --box MESSAGE   reads a captured screen and prints what Claude Code's input box holds: held (exactly
                             MESSAGE), empty, other or unreadable (box_state)

Exit 0 when every named TARGET resolved, 1 when one did not, 2 when one is not listed (its reason on stderr).
"""
from __future__ import annotations

import json
import os
import pathlib
import re
import subprocess
import sys
import unicodedata

HERE = pathlib.Path(__file__).resolve().parent
SCRIPTS = HERE.parent
for _p in (str(SCRIPTS), str(HERE)):
    if _p not in sys.path:
        sys.path.insert(0, _p)
session_state = __import__("session_state")
sessions = __import__("sessions")

WRITERS = ("claude", "node", "agy", "codex")
RECORD_MAX = 256 * 1024


class Unregistered(Exception):
    pass


def socket_path(server: str) -> str:
    """An entry's tmux server as a socket path (sessions.socket_of: the launchers' own rule)."""
    return sessions.socket_of(server)


def _root():
    if os.environ.get("WATCHER_ROOT"):               # a test's private primary checkout (steer.sh honours it too)
        return pathlib.Path(os.environ["WATCHER_ROOT"])
    r = subprocess.run(["git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                       capture_output=True, text=True, timeout=30)  # deadline: one local rev-parse
    return pathlib.Path(r.stdout.strip()).parent


_STALLED = None          # while status_rows takes a snapshot: sockets whose server did not answer in it
_SNAP = None             # while a snapshot is taken: the session list and each writer's resolution, read once


def _rows(root):
    if _SNAP is None:
        return sessions.load(pathlib.Path(root))
    if "rows" not in _SNAP:
        _SNAP["rows"] = sessions.load(pathlib.Path(root))
    return _SNAP["rows"]


def _query(sock, *args):
    """(stdout, state): state "ok", "absent" (tmux itself said the server or session is not there) or "unknown: why"
    (a permission or transport error, a timeout): only "absent" may read as a stopped writer."""
    if _STALLED is not None and sock in _STALLED:
        return None, f"unknown: tmux on {sock} did not answer earlier in this snapshot"
    try:
        # deadline: 10 s, a local tmux query
        r = subprocess.run(["tmux", "-S", sock, *args], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as exc:
        if _STALLED is not None and isinstance(exc, subprocess.TimeoutExpired):
            _STALLED.add(sock)                        # one stalled server costs one timeout per snapshot, not one a row
        return None, f"unknown: tmux on {sock} did not answer ({type(exc).__name__})"
    if r.returncode == 0:
        return r.stdout, "ok"
    if session_state.tmux_absent(r):
        return None, "absent"
    return None, f"unknown: tmux on {sock} answered {(r.stderr or '').strip()[:100]!r}"


def _tmux(sock, *args):
    return _query(sock, *args)[0]


def _gone(state, session, sock):
    """Why a session is not there: "not running" only for proven absence (status reads that as stopped)."""
    return f"session {session} is not running on {sock}" if state == "absent" else \
        f"cannot tell whether session {session} runs ({state[9:]})"


def verify(sock, session, pane):
    """'' when PANE on SOCK is alive in SESSION and runs a writer, else why not."""
    out, state = _query(sock, "list-panes", "-s", "-t", f"={session}", "-F",
                        "#{pane_id}\t#{pane_dead}\t#{pane_current_command}")
    if out is None:
        return _gone(state, session, sock)
    for line in out.splitlines():
        pid, dead, cmd = (line.split("\t") + ["", ""])[:3]
        if pid == pane:
            if dead == "1":
                return f"writer pane {pane} in {session} is dead"
            if cmd not in WRITERS:
                return f"writer pane {pane} in {session} runs {cmd or 'nothing'}, not a writer"
            return ""
    return f"writer pane {pane} is not in session {session}"


def _small_text(path):
    """A small state file's text, read bounded and without blocking (a FIFO never holds the digest), or None."""
    try:
        text = session_state.read_record(pathlib.Path(path), max_bytes=4096).decode("utf-8")
    except (OSError, UnicodeDecodeError):
        return None
    return None if "\0" in text else text


def resolve_main(root):
    # The runner's own format check (session_state.parse_run_identity, the one run-common.sh applies), read bounded.
    try:
        sock, session, _heartbeat = session_state.parse_run_identity(
            session_state.read_record(pathlib.Path(root, ".claude/state/run-identity"), max_bytes=4096))
    except (OSError, ValueError):
        return None, "no run identity run.sh wrote"
    env = _tmux(sock, "show-environment", "-t", f"={session}", "IMPOSSIBLE_OS_WRITER_PANE") or ""
    pane = env.strip().partition("=")[2]
    if not pane.startswith("%"):
        pane = (_small_text(pathlib.Path(root, ".claude/state/run-pane-id")) or "").strip()
    if not pane.startswith("%"):
        return None, f"run session {session} recorded no writer pane"
    why = verify(sock, session, pane)
    return (None, why) if why else ((sock, session, pane), "")


def resolve_entry(entry, root):
    """A registered session's writer: the pane its launcher recorded in the session; a campaign's: the pane whose
    process is the run's pid or in its process group."""
    sock, session = socket_path(entry.get("server", "")), entry["session"]
    if entry["kind"] == "campaign":
        return resolve_campaign(entry, root, sock, session)
    _out, state = _query(sock, "has-session", "-t", f"={session}")
    if state != "ok":
        return None, _gone(state, session, sock)
    env = _tmux(sock, "show-environment", "-t", f"={session}", "IMPOSSIBLE_OS_WRITER_PANE") or ""
    pane = env.strip().partition("=")[2]
    if not pane.startswith("%"):
        return None, f"session {session} recorded no writer pane (start it with its launcher to record one)"
    why = verify(sock, session, pane)
    return (None, why) if why else ((sock, session, pane), "")


def _read_json(path):
    """(record, error): ({}, "") when the file does not exist, ({}, why) when it cannot be read or is not a JSON
    object. Read bounded and without blocking: a FIFO in its place never holds the watcher."""
    try:
        raw = session_state.read_record(pathlib.Path(path), max_bytes=RECORD_MAX)
    except FileNotFoundError:
        return {}, ""
    except OSError as exc:
        return {}, f"{path} cannot be read ({exc.strerror or exc})"
    try:
        data = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError):
        return {}, f"{path} is not valid JSON"
    return (data, "") if isinstance(data, dict) else ({}, f"{path} is not a JSON object")


def resolve_campaign(entry, root, sock, session):
    repo = (pathlib.Path(root) / entry["repository"]).resolve()
    marker, merr = _read_json(repo / "build/unattended-run.json")
    claim, cerr = _read_json(repo / "build/unattended-launch.json")
    # Ask for the session first: tmux 3.6 answers list-panes on a missing session with "can't find window", which
    # is not one of its absence diagnostics, so a stopped campaign read as unknown (2026-12-13). has-session says "can't find session".
    _out, state = _query(sock, "has-session", "-t", f"={session}")
    live = None
    if state == "ok":
        live, state = _query(sock, "list-panes", "-s", "-t", f"={session}", "-F", "#{pane_id}\t#{pane_pid}")
    if live is None and state != "absent":
        return None, _gone(state, session, sock)
    if merr or cerr:
        return None, f"{entry['name']}'s run record cannot be trusted ({merr or cerr})" + (
            "" if live is None else f"; session {session} is running")
    if not marker and not claim:
        if live is not None:
            return None, f"session {session} is running but {entry['name']} has no run record naming its writer"
        return None, f"{entry['name']} has no run record in {repo / 'build'} (not running)"
    if live is None:
        return None, _gone(state, session, sock)
    # Both records describe one run: the same run session, the same tmux session, the same start (a resume reuses
    # the session names and publishes a new start in each record) and, where the marker names one, this socket. A
    # record left from another start never picks a pane.
    if marker and claim and any(marker.get(k) != claim.get(k) for k in ("session", "tmux_session", "started")):
        return None, f"{entry['name']}'s run records describe different runs; which pane is the writer cannot be told"
    rec_sock = marker.get("tmux_socket")
    if isinstance(rec_sock, str) and rec_sock and os.path.realpath(rec_sock) != os.path.realpath(sock):
        return None, f"{entry['name']}'s run record names socket {rec_sock}, not the registered {sock}"
    # A field that is present must be a positive integer, null included: only an omitted field is "not named".
    for rec, field in ((claim, "pid"), (marker, "pgid")):
        if field in rec and not (type(rec[field]) is int and rec[field] > 0):
            return None, (f"{entry['name']}'s run record has an invalid {field} ({rec[field]!r}); "
                          "which pane is the writer cannot be told")
    pid = claim.get("pid") if claim.get("tmux_session") == session else None
    pgid = marker.get("pgid") if marker.get("tmux_session") == session else None
    # The launchers write the writer's pid as both the claim's pid and the marker's process group: two records that
    # name different processes contradict each other, and neither picks a pane.
    if pid is not None and pgid is not None and pid != pgid:
        return None, f"{entry['name']}'s run records name different processes (pid {pid}, process group {pgid})"
    if pid is None and pgid is None:
        return None, f"{entry['name']}'s run record names no process in session {session}"
    found = []
    for line in live.splitlines():
        pane, _, ppid = line.partition("\t")
        try:
            p = int(ppid)
            group = os.getpgid(p)
        except (ValueError, OSError):
            continue  # fail-direction: a pane whose process cannot be read is never taken for the writer
        if (pid is None or p == pid) and (pgid is None or group == pgid):
            found.append(pane)
    if len(found) != 1:
        return None, (f"no pane in {session} runs the process its run records" if not found else
                      f"{len(found)} panes in {session} match its run record; which is the writer cannot be told")
    why = verify(sock, session, found[0])
    if why:
        return None, why
    # The engine from this same validated snapshot: one agent the records agree on, else unknown (unverified).
    agents = [r.get("agent") for r in (marker, claim) if r]
    agent = agents[0] if agents and all(isinstance(a, str) and a == agents[0] for a in agents) else None
    return (sock, session, found[0], agent if agent in sessions.ENGINES else ""), ""


def main_engine(root):
    """The engine the run on main was started with (.claude/state/run-engine, which run.sh writes at every start), or
    "" when that record is missing, empty or names no known engine: steer.sh then delivers unverified."""
    try:
        raw = session_state.read_record(pathlib.Path(root, ".claude/state/run-engine"), max_bytes=64)
    except OSError:
        return ""
    eng = raw.decode("utf-8", "replace").strip()
    return eng if eng in sessions.ENGINES else ""


def identify(target, root=None):
    """The writer TARGET names, as one record: name, kind, engine, socket, session, pane; or None and why not."""
    root = root or _root()
    if target == "main":
        got, why = resolve_main(root)
        return ({"name": "main", "kind": "run", "engine": main_engine(root), "socket": got[0], "session": got[1],
                 "pane": got[2]}, "") if got else (None, why)
    w = next((e for e in _rows(root) if e["name"] == target), None)
    if w is None:
        raise Unregistered(f"{target} is not main or a listed session (python3 scripts/watcher/sessions.py)")
    got, why = _resolve_one(w, root)
    if not got:
        return None, why
    return {"name": w["name"], "kind": w["kind"], "engine": got[3] if len(got) > 3 else w["engine"], "socket": got[0],
            "session": got[1], "pane": got[2]}, ""


def stopped(why):
    """Whether a resolution failure proves the writer is not running (tmux said so, or no writer was recorded)."""
    return "is not running" in why or "(not running)" in why


def resolve(target, root=None):
    """(socket, session, pane) of TARGET's writer, or None and why not (identify, without kind and engine)."""
    ident, why = identify(target, root)
    return ((ident["socket"], ident["session"], ident["pane"]), "") if ident else (None, why)


def _resolve_one(w, root):
    """One registered writer's pane: (socket, session, pane[, engine]) or None, and why not (once per snapshot)."""
    if _SNAP is not None:
        key = ("w", w["name"])
        if key not in _SNAP:
            _SNAP[key] = resolve_entry(w, root)
        return _SNAP[key]
    return resolve_entry(w, root)


def status_rows(root, *, exclude_kinds=None, deadline_s: float = 12.0):
    global _STALLED, _SNAP
    _STALLED, _SNAP = set(), {}
    try:
        if exclude_kinds is None and deadline_s == 12.0:
            rows = _status_rows(root)
        else:
            rows = _status_rows(root, exclude_kinds=exclude_kinds, deadline_s=deadline_s)
        # A server that stalled after an earlier row on it resolved: that row's pane cannot be read either.
        return [(*r[:2], f"unresolved: tmux on {r[3]} stopped answering during this check", "", "")
                if r[2] == "live" and r[3] in _STALLED else r for r in rows]
    finally:
        _STALLED, _SNAP = None, None


def _status_rows(root, *, exclude_kinds=None, deadline_s: float = 12.0):
    """One row for main and every listed session, from one snapshot: name, kind, state (`live` or why there is none),
    socket, pane."""
    import time
    deadline = time.monotonic() + deadline_s if deadline_s > 0 else None
    out = []
    try:
        got, why = resolve_main(root)
    except Exception as exc:                         # noqa: BLE001  main's fault never hides the other rows
        got, why = None, f"cannot tell whether the run is live ({type(exc).__name__}: {exc})"
    out.append(("main", "run", "live" if got else f"unresolved: {why}", *(got[:1] + got[2:] if got else ("", ""))))
    for w in _rows(root):
        if exclude_kinds and w["kind"] in exclude_kinds:
            continue
        if deadline is not None and time.monotonic() >= deadline:
            out.append((w["name"], w["kind"], "unresolved: status resolution budget exceeded", "", ""))
            continue
        try:
            got, why = _resolve_one(w, root)
        except Exception as exc:                     # noqa: BLE001  one writer's fault never hides the other rows
            got, why = None, f"cannot tell whether it runs ({type(exc).__name__}: {exc})"
        if got:
            out.append((w["name"], w["kind"], "live", got[0], got[2]))
        else:
            out.append((w["name"], w["kind"], ("stopped: " if stopped(why) else "unresolved: ") + why, "", ""))
    return out


def typed_only(screen):
    """A screen captured with its colours (`capture-pane -e`) as plain text, dim text left out. Claude Code draws a
    suggested prompt dim in an empty box, and only that: on 2026-12-19 one was taken for the operator's draft, and a steer
    to an idle session was refused twice."""
    out, dim, at = [], False, 0
    for mark in re.finditer(r"\x1b(?:\[([\d;:]*)([A-Za-z])|\][^\x07\x1b]*(?:\x07|\x1b\\)|[()][A-Z0-9])", screen):
        text = screen[at:mark.start()]
        out.append(re.sub(r"[^\n]", " ", text) if dim else text)
        at = mark.end()
        if mark[2] == "m":
            codes = (mark[1] or "0").split(";")
            while codes:
                code = codes.pop(0)
                if code in ("38", "48"):                   # a colour's own numbers are no styles
                    del codes[:2 if codes[:1] == ["5"] else 4]
                elif code == "2":
                    dim = True
                elif code in ("", "0", "22"):
                    dim = False
    text = screen[at:]
    return "".join(out) + (re.sub(r"[^\n]", " ", text) if dim else text)


HELD, EMPTY, OTHER, UNREADABLE, PASTED = "held", "empty", "other", "unreadable", "pasted"

# Claude Code folds long typed text into one chip such as "[Pasted text #1]" or "[Pasted text #2 +3 lines]"
# (2026-12-18: an 880-character steer to main was left unsubmitted as "other").
PASTE_CHIP = re.compile(r"\[Pasted text #\d+(?: \+\d+ lines?)?\]")


# Claude Code draws this in an empty box while a message typed mid-turn waits (2026-12-16: a delivered steer read as
# unverified, and a second one would have been refused as if a draft were there).
QUEUED_HINT = "Press up to edit queued messages"


def box_state(screen, message):
    """What Claude Code's input box holds. The box lies between the last two rule lines (all U+2500) and its first line
    opens with the prompt mark. HELD: its whole text is MESSAGE (a wrapped steer matches; spaces inside a line count); EMPTY: it holds nothing; OTHER: it holds anything else (an operator's draft, a partly typed or older
    steer, a menu); UNREADABLE: no such box is drawn.

    steer.sh types only into an EMPTY box, presses Enter only once the box is HELD with exactly its steer, and calls
    it delivered only when the box then reads EMPTY. On 2026-12-12 a steer stayed in the box for 25 minutes of a busy
    turn and was logged as delivered; reading "a clear box" from layout, or a marker or a prefix in it, later
    mistook dialogs, menus, older steers and drafts for one, so only the whole text decides.
    """
    lines = screen.splitlines()
    rules = [i for i, line in enumerate(lines) if _rule_width(line)]
    if len(rules) < 2:
        return UNREADABLE
    # The box is as wide as its rule lines: what is drawn to their right (the /buddy pet beside the box, 2026-12-17:
    # every steer to main was refused as "unreadable" once its art sat on the rule rows) is not the box's.
    width = _rule_width(lines[rules[-1]])
    box = [line[:width] for line in lines[rules[-2] + 1:rules[-1]]]
    if not box or not box[0].lstrip().startswith(("\u276f", ">")):
        return UNREADABLE
    raw = list(box)
    raw[0] = raw[0].replace("\u276f", " ", 1) if "\u276f" in raw[0] else raw[0].replace(">", " ", 1)
    # Claude Code draws a no-break space after the prompt mark. It is the box's own, not the steer's: left in, it made
    # the first row non-ASCII, so no wrapped steer ever read as held (2026-12-15, every long steer to main unsubmitted).
    gap = len(raw[0]) - len(raw[0].lstrip())
    raw[0] = " " * gap + raw[0][gap:]
    pairs = [(line.rstrip(), line.strip()) for line in raw if line.strip()]
    if not pairs or [row for _, row in pairs] == [QUEUED_HINT]:
        return EMPTY
    if len(pairs) == 1 and PASTE_CHIP.fullmatch(pairs[0][1]):
        return PASTED                                 # only the steer.sh that typed it may take it for its own text
    return HELD if _wrapped_equal(pairs, message.strip(), width) else OTHER


def codex_holds(screen, message):
    """Whether Codex's input box still holds MESSAGE. Codex draws no rule lines: its box is the last row that opens with
    U+203A, and a submitted message is drawn the same way above it, so only that last row decides. The message's first
    30 characters are compared, which every usable pane shows on one row."""
    rows = [line for line in screen.splitlines() if line.startswith("\u203a")]
    return bool(rows) and bool(message.strip()) and rows[-1][1:].strip().startswith(message.strip()[:30].strip())


def _rule_width(line, least=8):
    """The columns a rule line spans (its indent and its run of U+2500), or 0 when LINE does not open with such a run.
    Anything after the run (another program's art) is not the rule."""
    body = line.lstrip()
    run = len(body) - len(body.lstrip("\u2500"))
    return len(line) - len(body) + run if run >= least else 0


def _cols(text):
    """The terminal columns TEXT takes: wide and full-width characters take two, combining marks none."""
    return sum(0 if unicodedata.combining(ch) else 2 if unicodedata.east_asian_width(ch) in "WF" else 1 for ch in text)


def _wrapped_equal(pairs, want, width):
    """Whether the box rows (each as drawn, and stripped) are WANT wrapped. Spaces inside a row count, repeated ones
    included. A row that ends short of the box's right edge was word-wrapped, so the break took exactly one space of
    WANT ("inspect lane-1" over "2" is "inspect lane-1 2", never "lane-12"). Claude Code wraps between words and cuts
    inside one only when it is too long for a row of its own, so a row that reaches the edge was wrapped at a space when
    the words on both sides of the break, joined, would fit a row. When they would not, the screen cannot say which:
    never a match, so the steer is left unsubmitted rather than risk sending different text (2026-12-16: a steer whose
    row ended 3 columns short of the edge stayed unsubmitted; any long steer could). A wrapped row with any non-ASCII character is never a match
    either: terminals disagree on how wide some characters are, so where its edge lies cannot be told."""
    pos = 0
    for i, (drawn, row) in enumerate(pairs):
        if want[pos:pos + len(row)] != row:
            return False
        pos += len(row)
        if i < len(pairs) - 1:
            if not drawn.isascii():
                return False                         # a wrapped row's width cannot be told for every character: unknown
            joined = row.split(" ")[-1] + pairs[i + 1][1].split(" ")[0]
            if _cols(drawn) >= width - 3 and _cols(joined) >= width - 6:
                return False                         # a word too long for a row may have been cut here: unknown
            if pos >= len(want) or want[pos] != " ":
                return False                         # a shorter row is a word wrap, which takes exactly one space
            pos += 1
    return pos == len(want)


def main(argv=None):
    global _STALLED, _SNAP
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["--box"] and len(argv) == 2:
        print(box_state(typed_only(sys.stdin.read()), argv[1]))   # the state as a word: an error prints none, so it is never a state
        return 0
    if argv[:1] == ["--codex-box"] and len(argv) == 2:
        print(HELD if codex_holds(sys.stdin.read(), argv[1]) else OTHER)
        return 0
    root = _root()
    try:
        if argv[:1] == ["--resolve"] and len(argv) == 2:
            try:
                ident, why = identify(argv[1], root)
            except Unregistered as exc:
                print(f"panes: {exc}", file=sys.stderr)
                return 2
            if not ident:
                print(f"panes: {argv[1]}: {why}", file=sys.stderr)
                return 1
            print("\t".join(ident[k] for k in ("name", "socket", "session", "pane", "kind", "engine")))
            return 0
        if argv == ["--status"]:
            for row in status_rows(root):
                print("\t".join(row))
            return 0
        if argv == ["--status-automated"]:
            for row in status_rows(root, exclude_kinds={"manual", "watcher"}):
                print("\t".join(row))
            return 0
        named = bool(argv)
        if not named:
            _STALLED, _SNAP = set(), {}
        targets = argv or ["main"] + [w["name"] for w in _rows(root)]    # the whole listing is one snapshot: a stalled server, once
        rc = 0
        for t in targets:
            try:
                got, why = resolve(t, root)
            except Unregistered as exc:
                print(f"panes: {exc}", file=sys.stderr)
                return 2
            if got:
                print("\t".join((t, *got)))
            elif named:
                print(f"panes: {t}: {why}", file=sys.stderr)
                rc = 1
        return rc
    except sessions.SessionsError as exc:
        print(f"panes: {exc}", file=sys.stderr)
        return 2
    finally:
        _STALLED, _SNAP = None, None                 # steering probes stay fresh


if __name__ == "__main__":
    sys.exit(main())
