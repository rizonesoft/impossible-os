#!/usr/bin/env python3
"""Loop detection for the heartbeat (the smart-mechanics loop check): is a busy session working, waiting, or looping?

    loop_detect.py check --transcript T [--root R] [--now EPOCH]   prints {"verdict", "loop", "nudge"} or nothing
    loop_detect.py progress [--root R] [--now EPOCH]                exit 0 progress in the window, 3 none, other unknown

The script decides when to ask: the session has been active (its transcript keeps changing) for
NO_PROGRESS_SECS with no commit, no review receipt and no todo/ change, and the last question is more than
ASK_EVERY_SECS old. The judge only names what the last stretch of tool calls is doing. Its evidence is built
from allowlisted fields alone (Shapes): a tool name from a fixed set, a program and subcommand from fixed
vocabularies, opaque ids for files and scripts, ok or error, minute offsets and repeat counts. No argument text and
no output ever reaches the request, so a credential typed into a command cannot be sent.

A "repeating" verdict prints a nudge naming the loop; "working" and "waiting" print nothing. The heartbeat
delivers it (loop_nudge) and never restarts or stops anything on a judge answer. Report-only until the
loop-detect replay is recorded in .conclave/mechanics.json.
"""
from __future__ import annotations

import argparse
import calendar
import json
import os
import subprocess
import sys
import time
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import mechanics  # noqa: E402

NO_PROGRESS_SECS = 2700        # 45 minutes, the heartbeat's idle bound
NO_PROGRESS = 3
ASK_EVERY_SECS = 1800
# The judge call runs on the heartbeat's tick (300 s by default), so it is held well inside one: a slow answer
# is no answer (the session is asked again ASK_EVERY_SECS later), never a recovery check pushed a tick late.
JUDGE_SECS = 150
TAIL_CALLS = 60
STATE = ".claude/state/loop-detect.json"
MANIFEST = ".claude/overnight/reviews/manifest.jsonl"
DELETIONS = ".claude/state/loop-detect-deletions.json"   # {path: first time an uncommitted deletion was seen}

TOOLS = {"Bash", "Read", "Edit", "Write", "Grep", "Glob", "Agent", "Skill", "ToolSearch", "TaskStop", "Monitor",
         "NotebookEdit", "WebSearch", "WebFetch", "AskUserQuestion", "ScheduleWakeup"}
PATH_TOOLS = {"Read", "Edit", "Write", "NotebookEdit"}
PROGRAMS = {"git", "python3", "bash", "sed", "grep", "rg", "cat", "ls", "until", "sleep", "tail", "head", "rm", "cp",
            "mv", "make", "node", "gh", "timeout", "find", "wc", "jq", "helio", "tmux"}
SUBCOMMANDS = {"git": {"status", "log", "diff", "show", "add", "commit", "push", "fetch", "rev-parse", "blame",
                       "worktree", "stash", "rebase", "reset", "checkout", "restore", "cherry-pick"},
               "gh": {"run", "pr", "api", "issue"}, "tmux": {"send-keys", "capture-pane", "list-panes"},
               "helio": {"send", "show", "list"}}
SCRIPT_RUNNERS = {"python3", "bash", "node"}


def _repo_path(word: str, root: Path) -> str | None:
    """`word` as an existing repository-relative file, or None."""
    if not word or len(word) > 400 or word.startswith("-"):
        return None
    p = Path(word)
    try:
        rel = p.resolve().relative_to(root.resolve()) if p.is_absolute() else p
    except (ValueError, OSError):
        return None
    if ".." in rel.parts or not (root / rel).is_file():
        return None
    return rel.as_posix()


class Shapes:
    """Turns tool calls into allowlisted shapes. A path or script is never sent by name: it becomes an id local
    to this evidence window (f1, f2 for files, s1, s2 for scripts, in first-seen order), so a repeat stays visible
    and nothing typed into a name can reach the judge."""

    def __init__(self, root: Path):
        self.root, self.ids = root, {}

    def _id(self, kind: str, key: str) -> str:
        if key not in self.ids:
            self.ids[key] = "%s%d" % (kind, 1 + sum(1 for v in self.ids.values() if v.startswith(kind)))
        return self.ids[key]

    def of(self, tool: str, tool_input: dict) -> str:
        name = tool if tool in TOOLS else "other"
        if name == "Bash":
            words = str((tool_input or {}).get("command", "")).replace(";", " ; ").replace("&&", " && ").split()
            shapes = []
            for i, w in enumerate(words):
                if i and words[i - 1] not in (";", "&&", "||", "|", "do", "then"):
                    continue
                prog = os.path.basename(w)
                if prog not in PROGRAMS:
                    continue
                nxt = words[i + 1] if i + 1 < len(words) else ""
                if prog in SUBCOMMANDS and nxt in SUBCOMMANDS[prog]:
                    shapes.append("%s %s" % (prog, nxt))
                elif prog in SCRIPT_RUNNERS and _repo_path(nxt, self.root):
                    shapes.append("%s %s" % (prog, self._id("s", "s:" + _repo_path(nxt, self.root))))
                else:
                    shapes.append(prog)
            return "Bash: " + (" | ".join(shapes[:4]) if shapes else "other")
        if name in PATH_TOOLS:
            path = _repo_path(str((tool_input or {}).get("file_path", "")), self.root)
            return "%s %s" % (name, self._id("f", "f:" + path) if path else "(other path)")
        return name


TAIL_BYTES = 8 << 20


def tail_lines(transcript: Path, max_bytes: int = TAIL_BYTES, max_lines: int = 4000) -> list:
    """The transcript's last lines, read once from its end and bounded: a session transcript can hold hundreds of
    megabytes, and only its tail is evidence."""
    with open(transcript, "rb") as fh:
        fh.seek(0, os.SEEK_END)
        size = fh.tell()
        fh.seek(max(0, size - max_bytes))
        data = fh.read(max_bytes)
    lines = data.decode("utf-8", "replace").splitlines()
    if size > max_bytes and lines:
        lines = lines[1:]                 # the first line is cut part way
    return lines[-max_lines:]


def tool_calls(lines: list, root: Path, tail: int = TAIL_CALLS) -> list:
    """[(epoch, shape, ok)] of the last `tail` tool calls in a Claude Code transcript's tail lines."""
    calls, results, shapes = [], {}, Shapes(root)
    for line in lines:
        try:
            e = json.loads(line)
        except ValueError:
            continue
        content = (e.get("message") or {}).get("content")
        if not isinstance(content, list):
            continue
        ts = e.get("timestamp")
        try:
            epoch = calendar.timegm(time.strptime(ts[:19], "%Y-%m-%dT%H:%M:%S")) if ts else None
        except (TypeError, ValueError):
            epoch = None
        for item in content:
            if not isinstance(item, dict):
                continue
            if item.get("type") == "tool_use":
                calls.append([epoch, shapes.of(item.get("name", ""), item.get("input") or {}), item.get("id")])
            elif item.get("type") == "tool_result":
                results[item.get("tool_use_id")] = not item.get("is_error")
    # A call whose result has not arrived yet is pending (None), never "ok": a live wait is exactly what the judge
    # must tell apart from a repeat.
    return [(c[0], c[1], results.get(c[2])) for c in calls[-tail:]]


def session_start(transcript: Path, max_lines: int = 200) -> float | None:
    """The epoch of the transcript's first timestamped entry: when this session began."""
    try:
        with open(transcript, encoding="utf-8", errors="replace") as fh:
            for _, line in zip(range(max_lines), fh):
                try:
                    ts = json.loads(line).get("timestamp")
                    if ts:
                        return float(calendar.timegm(time.strptime(ts[:19], "%Y-%m-%dT%H:%M:%S")))
                except (ValueError, TypeError, AttributeError):
                    continue
    except OSError:
        return None
    return None


def manifest_paths(root: Path) -> list:
    """Every reviews manifest a pass of this checkout can land in: the default directory, which the broker always
    writes, and CODEX_REVIEWS_DIR (absolute, or relative to the checkout) when the direct dispatcher is pointed
    elsewhere. Progress is the newest of them."""
    paths = [root / MANIFEST]
    configured = os.environ.get("CODEX_REVIEWS_DIR")
    if configured:
        d = Path(configured)
        paths.append((d if d.is_absolute() else root / d) / "manifest.jsonl")
    return paths


def stop_bounces(lines: list) -> int:
    """How many of the tail lines are Stop-hook refusals (a count, no text)."""
    return sum(1 for line in lines if "Stop hook feedback" in line)


def _deletion_times(root: Path, deleted: set, now: float) -> dict:
    """{path: when this uncommitted deletion was first seen}. A deletion has no mtime of its own, so the first poll
    that sees it stamps it: a fresh deletion is fresh progress, and one left pending ages like any other change."""
    path = root / DELETIONS
    try:
        seen = json.loads(path.read_text(encoding="utf-8"))
        seen = seen if isinstance(seen, dict) else {}
    except (OSError, ValueError):  # fail-direction: no record stamps every deletion now, which reads as progress
        seen = {}
    times = {p: float(seen[p]) if isinstance(seen.get(p), (int, float)) else now for p in deleted}
    if times != seen:
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_suffix(".tmp%d" % os.getpid())
            tmp.write_text(json.dumps(times, sort_keys=True), encoding="utf-8")
            os.replace(tmp, path)
        except OSError:  # fail-direction: an unwritten stamp is re-stamped now next poll, which reads as progress
            pass
    return times


def last_progress(root: Path, now: float | None = None, deadline: float | None = None) -> float:
    """The newest of: HEAD's commit time, the reviews manifest's mtime, the newest change under todo/ (an
    uncommitted deletion counts from the first poll that saw it). A git read that fails raises: an unknown answer
    must never read as "no progress"."""
    now = time.time() if now is None else now

    def budget(cap):                  # each git read gets at most what is left of the caller's deadline
        if deadline is None:
            return cap
        left = deadline - time.monotonic()
        if left <= 0:
            raise RuntimeError("the loop check's budget is spent")
        return min(cap, left)
    out = subprocess.run(["git", "log", "-1", "--format=%ct"], cwd=str(root), capture_output=True, text=True,
                         timeout=budget(30))
    if out.returncode != 0 or not out.stdout.strip().isdigit():
        raise RuntimeError("git log could not be read in %s" % root)
    best = float(out.stdout.strip())
    for manifest in manifest_paths(root):
        try:
            best = max(best, manifest.stat().st_mtime)
        except FileNotFoundError:  # fail-direction: no manifest is no receipt, which the commit time still bounds
            pass
    status = subprocess.run(["git", "status", "--porcelain", "-z", "--", "todo/"], cwd=str(root),
                            capture_output=True, timeout=budget(30))
    if status.returncode != 0:
        raise RuntimeError("git status could not be read in %s" % root)
    deleted = set()
    for rec in status.stdout.split(b"\0"):
        path = rec[3:].decode("utf-8", "replace")
        if path:
            try:
                best = max(best, (root / path).stat().st_mtime)
            except FileNotFoundError:
                deleted.add(path)
    if deleted or (root / DELETIONS).exists():
        times = _deletion_times(root, deleted, now)
        best = max([best] + [times[p] for p in deleted])
    return best


def evidence_for(calls: list, bounces: int, now: float) -> list:
    counts = Counter(shape for _, shape, _ in calls)
    rows = ["%s  %s  %s" % ("%+d min" % int((t - now) / 60) if t else "? min", shape,
                            "pending" if ok is None else "ok" if ok else "error")
            for t, shape, ok in calls]
    summary = ["%dx %s" % (n, s) for s, n in counts.most_common(12)]
    return [mechanics.excerpt("tool-calls", "\n".join(rows)),
            mechanics.excerpt("repeat-counts", "\n".join(summary + ["stop-hook refusals: %d" % bounces]))]


SCHEMA = {"type": "object", "additionalProperties": False, "required": ["verdict", "loop"],
          "properties": {"verdict": {"type": "string", "enum": ["working", "waiting", "repeating"]},
                         "loop": {"type": "string"}}}
QUESTION = ("An unattended coding session has been busy for 45 minutes with no commit, no review receipt and no "
            "roadmap change. Below are the shapes of its last tool calls (no arguments) and repeat counts. Is it "
            "working (varied calls making progress), waiting (on a push, CI, a review or a long job it should be "
            "waiting on, possibly with a repeated wait call), or repeating (the same edit-test-wait cycle, or a "
            "turn that keeps ending and being sent back, without converging)? For repeating, name the repeated "
            "action in a few words in loop; otherwise loop is empty.")


def check(transcript: Path, root: Path, now: float, ask=None, judge_secs: int = None) -> dict | None:
    # One budget from here on, preparation included (the progress probe, the transcript tail), and the judge gets
    # only what is left of it, so the heartbeat's outer timeout, which has a margin beyond this, never fires first.
    deadline = time.monotonic() + (judge_secs or JUDGE_SECS)
    if now - last_progress(root, now, deadline) < NO_PROGRESS_SECS:
        return None
    try:
        if now - transcript.stat().st_mtime > 600:
            return None        # idle, not busy: the ordinary nudge owns that
    except OSError:
        return None
    state_path = root / STATE
    try:
        state = json.loads(state_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        state = {}
    if now - float(state.get("asked_at", 0)) < ASK_EVERY_SECS:
        return None
    # The 45 minutes are this session's: one that began after the last progress (a fresh start on a quiet
    # checkout) has not been busy that long, whatever the repository's clock says.
    started = session_start(transcript)
    if started is None or now - started < NO_PROGRESS_SECS:
        return None
    lines = tail_lines(transcript)
    calls = tool_calls(lines, root)
    if len(calls) < 10:
        return None
    # A preparation that used the whole budget asks nothing and leaves the cooldown as it was, so the next tick can
    # ask; otherwise the question is recorded as asked before the judge runs, so a judge still answering when the
    # next tick comes is never joined by a second one.
    if deadline - time.monotonic() < 1:
        return None
    state_path.parent.mkdir(parents=True, exist_ok=True)
    state_path.write_text(json.dumps({"asked_at": now, "verdict": None}), encoding="utf-8")
    answer = (ask or mechanics.ask)("loop-detect", QUESTION, evidence_for(calls, stop_bounces(lines), now),
                                    SCHEMA, root=root, timeout=judge_secs or JUDGE_SECS, deadline=deadline,
                                    accept=lambda a: a["verdict"] != "repeating" or bool(a["loop"].strip()))
    state_path.write_text(json.dumps({"asked_at": now, "verdict": (answer or {}).get("verdict")}), encoding="utf-8")
    if not answer:
        return None
    # The verdict is recorded when it arrives (acted: false); a nudge counts as acted only when the heartbeat has
    # delivered it (`loop_detect.py delivered`), since an attached operator or a vanished pane can stop it.
    loop = answer["loop"].strip()[:200]
    mechanics.report_only("loop-detect", "verdict: %s%s" % (answer["verdict"], (" -- " + loop) if loop else ""),
                          {"transcript": transcript.name}, root=root)
    if answer["verdict"] != "repeating":
        return {"verdict": answer["verdict"], "loop": "", "nudge": ""}
    nudge = ("The heartbeat's loop check says this session has been repeating for 45 minutes with no commit, "
             "receipt or roadmap change: %s. Stop that cycle, find why it does not converge, and change the "
             "approach (or wait inside the turn if this is a wait)." % loop)
    if not mechanics.may_act("loop-detect", root):
        return {"verdict": "repeating", "loop": loop, "nudge": ""}
    return {"verdict": "repeating", "loop": loop, "nudge": nudge}


def main(argv=None) -> int:
    # SIGTERM stays at its default: mechanics.ask records one taken while the judge runs, reaps the judge's group,
    # and then lets it end this process (a handler of our own that raised could cut that cleanup short).
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check")
    c.add_argument("--transcript", required=True)
    c.add_argument("--judge-secs", type=int, default=JUDGE_SECS)  # the heartbeat passes what is left of its tick
    dl = sub.add_parser("delivered")
    dl.add_argument("--loop", required=True)
    for s in (c, sub.add_parser("progress"), dl):
        s.add_argument("--root", default=str(HERE.parents[1]))
        s.add_argument("--now", type=float, default=None)
    args = p.parse_args(argv)
    root, now = Path(args.root), args.now or time.time()
    if args.cmd == "delivered":
        mechanics._log_decision("loop-detect", "nudge delivered: " + args.loop[:200], True, root=root)
        return 0
    if args.cmd == "progress":
        # 0 progress, NO_PROGRESS (3) none confirmed; anything else (a failed probe) is unknown, and the heartbeat
        # delivers a loop nudge only on a confirmed 3.
        return 0 if now - last_progress(root) < NO_PROGRESS_SECS else NO_PROGRESS
    try:
        result = check(Path(args.transcript), root, now, judge_secs=max(1, min(args.judge_secs, JUDGE_SECS)))
    except (OSError, subprocess.SubprocessError, ValueError, RuntimeError) as exc:
        print("loop_detect: skipped (%s)" % exc, file=sys.stderr)  # fail-direction: no verdict, no nudge
        return 0
    if result:
        print(json.dumps(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())
