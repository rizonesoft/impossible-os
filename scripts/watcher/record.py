#!/usr/bin/env python3
"""The watcher's recorder: append one snapshot to snapshots.jsonl and print ALERT lines.

Data lives in the primary checkout's .claude/overnight/watcher/ (gitignored). Every external command has
a timeout; one that fails or times out records an empty value and raises no alert from it.
"""
from __future__ import annotations

import calendar
import collections
import concurrent.futures
import json
import os
import random
import re
import stat
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent



HIGH_BASE = 0xFFFFFFFF80000000  # MM_KERNEL_IMAGE_BASE, include/kernel/mm/memmap.h
HIGH_WINDOW = 2 << 30  # the -mcmodel=kernel window


def image_alert(img):
    """The kernel image's headroom: below the 0x800000 user base while the
    image is linked low, and against the 2 GiB window (75%, the build
    budget's warning line) once it is linked in the higher half."""
    try:
        end = int(img, 16) if img else None
    except ValueError:
        return None  # fail-direction: an unrecognised size string is not judged
    if end is None:
        return None
    if end >= HIGH_BASE:
        used = end - HIGH_BASE
        if used >= HIGH_WINDOW * 3 // 4:
            return f"ALERT kernel image end {img} uses {used * 100 // HIGH_WINDOW}% of the 2 GiB kernel window"
        return None
    if end >= 0x7FE000:
        return f"ALERT kernel image end {img} within 8 KiB of 0x800000"
    return None

def sh(*cmd: str, cwd: Path | None = None, timeout: int = 40) -> str:
    try:
        return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout).stdout  # deadline: timeout
    except (OSError, subprocess.SubprocessError):
        return ""  # fail-direction: an unreadable source records empty and alerts on nothing


_ORDINAL = re.compile(r"\b(?:\d+(?:st|nd|rd|th)?|first|second|third|fourth|fifth|sixth|seventh|eighth|ninth|tenth"
                      r"|eleventh|twelfth)\b", re.IGNORECASE)


def loop_alerts(name: str, subjects: list[str]) -> list[str]:
    """ALERT lines for a writer repeating one commit subject. Numbers and ordinals are folded first, so a chain
    titled "round 2 fixes", "round 3 fixes" or "third redesign pass", "fourth redesign pass" reads as one
    repeated subject (2026-12-05: main ran seven "Nth redesign pass fixes" commits and no alert fired)."""
    keys = [re.sub(r"\s+", " ", _ORDINAL.sub("#", s)).strip()[:60] for s in subjects]
    return [f"ALERT loop? {name} repeated subject x{k}: {s}" for s, k in collections.Counter(keys).items() if k >= 3]


ROOT = Path(sh("git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir").strip()).parent
D = ROOT / ".claude/overnight/watcher"
for _p in (str(HERE.parent), str(HERE)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import todo_fence  # noqa: E402  (the one rule for what a `## N.` section is)


def listed() -> tuple[list[dict], str]:
    """The sessions of .conclave/sessions.toml, and why not when it cannot be read."""
    try:
        import sessions                               # noqa: PLC0415  (scripts/watcher/, this file's own directory)
        return sessions.load(ROOT), ""
    except Exception as exc:                          # noqa: BLE001  any failure is reported as an ALERT, never hidden
        return [], f"{type(exc).__name__}: {exc}"


def session_rows(entries: list[dict], root: Path) -> list[dict]:
    """The snapshot's rows, one per listed session, each with its checkout's last commit; a campaign's also says
    whether its run marker exists (read only: the watcher never writes another repository)."""
    out = []
    end = time.monotonic() + 20                       # every checkout probe together: the snapshot must still be saved
    for e in entries:
        repo = (root / e["repository"]).resolve()
        left = int(end - time.monotonic())
        row = {"name": e["name"], "kind": e["kind"],
               "head": (sh("git", "-C", str(repo), "log", "-1", "--format=%h %s", timeout=min(5, left))
                        .strip()[:120] if left > 0 else "")}
        if e["kind"] == "campaign":
            row["run_marker"] = (repo / "build/unattended-run.json").exists()
        out.append(row)
    return out


SESSIONS, SESSIONS_ERROR = listed()


def git(*a: str) -> str:
    return sh("git", "-C", str(ROOT), *a)


def commit_split(since: str) -> dict:
    out = git("log", f"--since={since}", "--name-only", "--format=@@%h%x09%s", "HEAD")
    commits, cur = {}, None
    for line in out.splitlines():
        if line.startswith("@@"):
            cur = line[2:]
            commits[cur] = set()
        elif line and cur:
            top = line.split("/", 1)[0]
            commits[cur].add("product" if top in ("src", "include", "user") else
                             "machinery" if top in ("scripts", ".claude", ".githooks", ".conclave") else "other")
    subj = [c.split("\t", 1)[-1].lower() for c in commits]
    return {"commits": len(commits),
            "product": sum("product" in v for v in commits.values()),
            "machinery": sum("machinery" in v for v in commits.values()),
            "stamps": sum("stamp" in s for s in subj),
            "integrations": sum(("integrat" in s) or s.startswith("merge: ") for s in subj)}


def _manifest_lines(path: Path) -> list[str]:
    """A manifest's lines, opened without blocking (a FIFO never holds the snapshot) and only as a regular file.
    fail-direction: a missing, odd or unreadable manifest has no passes."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
    except OSError:
        return []
    with open(fd, "rb") as f:
        try:
            if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
                return []
            return f.read().decode("utf-8", "replace").splitlines()
        except OSError:
            return []


def review_passes(since: int, manual: bool = True, kind: str = "") -> dict:
    """Review passes per section since SINCE: the run's, and with MANUAL each operator terminal's too. Those are only
    reported: an alert judges the run alone. KIND counts the passes of that kind alone.

    A broker launch and its completion receipt are one pass: they share the prompt digest and kind. A pass whose
    receipt ended non-zero (the reviewer refused the turn, the pass was incomplete or abandoned) is not counted, as
    the cap does not count it (2026-12-18: ten refused rounds on one section raised a false spiral alert)."""
    c: collections.Counter = collections.Counter()
    failed: set = set()
    manifests = [ROOT / ".claude/overnight/reviews/manifest.jsonl"]
    manifests += [(ROOT / e["repository"]).resolve() / ".claude/overnight/reviews/manifest.jsonl"
                  for e in SESSIONS if manual and e["kind"] == "manual"]
    seen = set()
    for m in manifests:
        lines = _manifest_lines(m)
        for line in lines:
            try:
                r = json.loads(line)
            except ValueError:
                continue
            # A row of the wrong shape (another worktree's manifest, damaged) is skipped, never fatal to the snapshot.
            if not isinstance(r, dict) or not isinstance(r.get("todo"), str):
                continue
            ts = r.get("ts", 0)
            if type(ts) not in (int, float):
                continue
            key = tuple(str(r.get(k)) for k in ("todo", "section", "kind")) + (str(r.get("prompt_sha256") or r.get("jobId")),)
            if "rc" in r and r["rc"] != 0:
                failed.add(key)
            if ts >= since and r["todo"] and key not in seen:
                seen.add(key)
    for key in seen - failed:
        if kind in ("", key[2]):
            c[f"{key[0]}#{key[1]}"] += 1
    return dict(c)


SPIRAL_ACTIVE_S = 3 * 3600


def spiral_alerts(day: dict, recent: dict) -> list[str]:
    """ALERT lines for a review chain of 20 or more passes in 24 h that is still running: a section with no pass in
    the last SPIRAL_ACTIVE_S has ended or moved on, and re-alerting it every check all day only buries live signals
    (2026-12-13: two chains, one of them on main, alerted for hours after their last pass)."""
    return [f"ALERT spiral? {sec} has {n} review passes in 24 h" for sec, n in day.items() if n >= 20 and sec in recent]


# A plan pass is followed by the build, so a chain of them is a draft that grows with every answer. 2026-12-24: one
# section had 11 plan passes in 4 h, each with new findings in the locking its draft had added, and only a look at the
# run's screen found it, because the alert above waits for 20.
PLAN_PASSES_N = 6


def plan_alerts(day: dict, recent: dict) -> list[str]:
    """ALERT for a section with PLAN_PASSES_N plan passes or more in 24 h and one in the last SPIRAL_ACTIVE_S."""
    return [f"ALERT plan spiral? {sec} has {n} plan passes in 24 h" for sec, n in day.items()
            if n >= PLAN_PASSES_N and sec in recent]


UNCLOSED_S = 6 * 3600


def unclosed_alerts(root: Path, now: float) -> list[str]:
    """ALERT for each section that is built and reviewed but not closed: every item ticked (its own `Commit:` line aside), no
    stamp, and its first review of the code UNCLOSED_S old. 2026-12-24: the run shipped nothing for 37 h with three such
    sections, and no alert said so, because it was busy and it did commit. A section with a parked item waits for what that names."""
    first: dict = {}
    for line in _manifest_lines(root / ".claude/overnight/reviews/manifest.jsonl"):
        try:
            r = json.loads(line)
            if r.get("kind") in ("round", "adversarial") and r.get("rc", 0) == 0:
                key = (str(r["todo"]), str(r["section"]))
                first[key] = min(first.get(key, r["ts"]), r["ts"])
        except (ValueError, KeyError, TypeError, AttributeError):
            continue                                     # a damaged row, or one from before receipts named their section
    out = []
    for todo in sorted({t for t, _ in first}):
        try:
            text = (root / todo).read_text(encoding="utf-8")
        except (OSError, ValueError):
            continue                                     # fail-direction: a roadmap file that moved has no section to close
        for number, title, lines in todo_fence.section_blocks(text, unmasked=True):
            body = "\n".join(lines)
            hours = (now - first.get((todo, str(number)), now)) / 3600
            items = [i for i in re.findall(r"^\s*- \[([ x/])\] (.*)", body, re.M) if not i[1].startswith("Commit:")]
            stamped = re.search(r"^(> )?\*\*(Verified|Quality reviewed|Deferred|Moved):\*\*", body, re.M)
            if hours * 3600 >= UNCLOSED_S and not stamped and items and all(b == "x" for b, _ in items):
                out.append(f"ALERT not closed {todo}#{number} ({(title or '')[:60]}): all items ticked, no stamp, first reviewed {hours:.0f} h ago")
    return out


def _read_regular_json(path: Path, max_bytes: int = 65536) -> dict | None:
    """Bounded, non-blocking regular-file JSON read (refuses FIFOs, symlinks, and oversized files)."""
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



def pin_alerts(pin_path: Path, config_path: Path) -> list[str]:
    """ALERT when the reviewer pin and ~/.codex/config.toml name different models, or either cannot be read: the
    dispatcher then refuses every review pass. Judged by the dispatcher's own check (review_pin), never a copy of it."""
    sys.path.insert(0, str(HERE.parent))
    import review_pin
    try:
        review_pin.check_codex_model(review_pin.load_pin(pin_path), config_path)
    except review_pin.Refused as exc:
        return [f"ALERT reviewer pin: {exc}"]
    return []


STUCK_INTEGRATING_SECONDS = 4 * 3600


def judge_alerts(spend_path: Path, now: float) -> list[str]:
    """ALERT when the mechanics judge cannot answer: a paid call's pending marker older than 20 minutes, longer than any call takes (the judge then
    refuses every paid call; 2026-12-12 22:06 to 2026-12-14 19:30 it did, unseen, because a judge failure falls back
    quietly), an active switch, or a ledger that cannot be read. No ledger means no judge and no alert. A switch of kind
    "spend" is the monthly limit at work: the judge answers from the subscription and returns to the API by itself."""
    import datetime
    try:
        data = json.loads(spend_path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return []
    except (OSError, ValueError):
        return [f"ALERT mechanics judge ledger {spend_path} unreadable"]
    out = []
    pend = data.get("pending") if isinstance(data, dict) else None
    if isinstance(pend, dict):
        try:
            age = now - datetime.datetime.strptime(str(pend.get("at")), "%Y-%m-%dT%H:%M:%SZ").replace(
                tzinfo=datetime.timezone.utc).timestamp()
        except ValueError:
            age = None
        if age is None or age > 1200:
            out.append(f"ALERT mechanics judge stuck: pending {pend.get('use')} call since {pend.get('at')} "
                       f"({pend.get('reason', 'no reason')}); every paid call is refused until judge.py --reset-pending")
    sw = data.get("switch") if isinstance(data, dict) else None
    if isinstance(sw, dict) and sw.get("kind") != "spend":
        out.append(f"ALERT mechanics judge switch active since {sw.get('at')}: {sw.get('reason')}")
    return out


# A writer that waits for someone else to decide (CLAUDE.md Operating Mandate: decide, record, build). 2026-12-12: a writer
# wrote "I'll check main and Helio for a decision on the accent calculation" and waited; the watcher read only its last
# line ("Waiting for background terminal") and the operator caught it. Steer text is skipped: steers quote these words.
# Codex's hook-trust prompt (its own strings: "Hooks need review", "1 hook is new or changed.", "Trust all and
# continue") holds a restarted writer in a new checkout or after a hook change until someone answers it.
_PARK = re.compile(r"\b(for|on|awaiting|await|wait(ing)? (for|on)) (a|an|the|your|operator|owner)?[ -]?(decision|approval|confirmation|sign-off|go-ahead)"
                   r"|decision (for you|from (main|the operator|helio))|shall i (proceed|continue)|should i (proceed|continue)"
                   r"|waiting (for|on) (the )?(operator|owner|you)\b|holding for (your|the|an?) |run\.sh stop|goal (stalled|blocked)|(can|will) resume once|blocked by shared infrastructure"
                   r"|\bhooks? (need|needs) review\b|\btrust all and continue\b|continue without trusting"
                   r"|hooks? (is|are) new or changed", re.IGNORECASE)


def park_alerts(name: str, screen: str) -> list[str]:
    """ALERT when the last 40 lines of a writer's screen say it waits for someone to decide or approve."""
    lines = [ln.strip() for ln in screen.splitlines() if ln.strip()][-40:]
    hits = [ln for ln in lines if "[Watcher" not in ln and _PARK.search(ln)]
    return [f"ALERT parked? {name} waits for a decision: {hits[-1][:110]}"] if hits else []


# A Codex writer whose turn has ended sits at its composer with no "Working"/"Waiting" line: it does nothing until
# someone types. Codex runners never stop between sections, so that is always a fault (2026-12-13: one stamped a
# section at 10:01 and sat idle until the operator saw it; the recorder only looked for decision phrasing).
_CODEX_BUSY = re.compile(r"(Working|Waiting for background terminal|Compacting context|Running) \(|esc to interrupt")
_CODEX_DONE = re.compile(r"Worked for [^•]*•\s*(\d{1,2}:\d{2})")


def idle_alerts(name: str, screen: str) -> list[str]:
    """ALERT when a Codex writer's screen shows its composer and no turn in progress: its turn ended and it waits."""
    lines = [ln.strip() for ln in screen.splitlines() if ln.strip()]
    if not any("Ask Codex to do anything" in ln for ln in lines[-8:]):
        return []                                   # not a Codex composer at rest (another engine, or a dialog)
    if any(_CODEX_BUSY.search(ln) for ln in lines[-12:]):
        return []
    since = next((m.group(1) for ln in reversed(lines) if (m := _CODEX_DONE.search(ln))), "")
    return [f"ALERT idle? {name}: Codex turn ended{' at ' + since if since else ''} and nothing is running"]


def parked(repo: str, seconds: float = 60) -> bool:
    """Whether a runner at rest in REPO has nothing it could do: its plan has no ready row (the question its own prompt
    asks) and no work is left uncommitted. Three programs waited for the SDK like this on 2026-12-19 and were called
    idle every ten minutes. The plan is asked, not the runner's closing words, which differ every time. It cannot stay
    quiet past its time: a row's Needs are probed afresh at every look (tools/sdk_ready.py reads the SDK's main), so the
    row is ready, and the alert back, once the part it waits for has landed; a new request is typed into its window by
    on_call.py. Any doubt, such as a plan that does not answer within SECONDS, leaves the alert standing. The probes reach
    Windows as they do for the runner (windows_env): without it a Need that looks there reads as never met."""
    import on_call  # here, for the one question that needs it
    if not repo or seconds <= 0 or not (Path(repo) / "scripts/todo-graph.py").is_file():
        return False
    rc, ready = on_call.run(["python3", "scripts/todo-graph.py", "query", "ready", "--have", "auto"], timeout=seconds, cwd=repo,
                            env=on_call.windows_env())
    if rc or ready != "[]":
        return False
    return on_call.run(["git", "status", "--porcelain"], timeout=20, cwd=repo) == (0, "")


# A writer can stall in two ways the alerts above miss (Oliver's daily review, 2026-12-21): busy for hours with
# nothing committed (Fonts ran 27 full quality scans and committed nothing for 11 h), or at rest with rows that are
# ready except for a Need this runner lacks, which parked() rightly counts as nothing to do here (Minesweeper sat 24 h
# on two display-session rows, Calculator 11 h). Both get a steer or an owner the same check.
STALL_S = 6 * 3600


def stall_alerts(name: str, screen: str, quiet_s: int, held: list[str]) -> list[str]:
    """ALERT for a writer with no commit for STALL_S: busy means stalled; at rest with HELD (the Needs of rows ready
    but for them) means its ready work needs another runner."""
    if quiet_s < STALL_S:
        return []
    h = quiet_s // 3600
    lines = [ln.strip() for ln in screen.splitlines() if ln.strip()]
    if any(_CODEX_BUSY.search(ln) for ln in lines[-12:]):
        return [f"ALERT stalled? {name}: busy and no commit for {h} h"]
    if held:
        return [f"ALERT held? {name}: at rest {h} h, its ready rows need {', '.join(held)}, which this runner lacks"]
    return []


def stall_facts(repo: str, seconds: float = 60, since: int = 0) -> tuple[int, list[str]]:
    """(seconds since REPO's newest commit on any branch or SINCE, when its session began, whichever is later: a run
    started an hour ago has not stalled for the eight its checkout last committed (Brand, 2026-12-21); and the Needs
    this runner lacks that hold rows otherwise ready:
    detect's set is taken out, so a row needing a display session and a caption names only the caption).
    The plan is asked only past STALL_S. Any doubt reads as no stall: (0, [])."""
    import on_call
    if not repo or not Path(repo).is_dir():
        return 0, []
    rc, out = on_call.run(["git", "log", "--all", "-1", "--format=%ct"], timeout=20, cwd=repo)
    if rc or not out.strip().isdigit():
        return 0, []  # fail-direction: an unreadable history is not called a stall
    quiet = int(time.time()) - max(int(out.strip()), since)
    if quiet < STALL_S or seconds <= 0 or not (Path(repo) / "scripts/todo-graph.py").is_file():
        return quiet, []
    rc, met = on_call.run(["python3", "scripts/todo-graph.py", "detect"], timeout=seconds, cwd=repo, env=on_call.windows_env())
    met_set = set(met.splitlines()[-1].split(",")) if rc == 0 and met.strip() else set()
    rows = {}
    for have in ([], ["--have", "auto"]):
        rc, out = on_call.run(["python3", "scripts/todo-graph.py", "query", "ready", *have], timeout=seconds, cwd=repo,
                              env=on_call.windows_env())
        try:
            rows[bool(have)] = {r["ref"]: r.get("needs", []) for r in json.loads(out)} if rc == 0 else None
        except (ValueError, TypeError, KeyError):
            rows[bool(have)] = None
    if rows[False] is None or rows[True] is None:
        return quiet, []
    return quiet, sorted({n for ref, needs in rows[False].items() if ref not in rows[True] for n in needs} - met_set)


_NO_PANE = re.compile(r"session (\S+) recorded no writer pane")


def pane_screens(root: Path, repos: dict[str, str] | None = None, born: dict[str, int] | None = None) -> dict[str, str]:
    """name -> the last 60 lines of each live writer's screen. A resolved writer is read from its own pane
    (scripts/watcher/panes.py --status); a session started before its launcher recorded a pane is read from its
    session, since reading moves nothing (steers still go only to a resolved pane). REPOS, when given, gets the folder
    each resolved pane works in, and BORN when its session was made."""
    out = {}
    for row in sh("python3", "scripts/watcher/panes.py", "--status-automated", cwd=root, timeout=20).splitlines():
        f = row.split("\t")
        if len(f) < 5 or f[1] in ("watcher", "manual"):  # watcher quotes alerts; manual sessions are the operator's
            continue
        if f[2] == "live" and f[4]:
            out[f[0]] = sh("tmux", "-S", f[3], "capture-pane", "-p", "-S", "-60", "-t", f[4], timeout=5)
            if repos is not None:
                repos[f[0]] = sh("tmux", "-S", f[3], "display-message", "-p", "-t", f[4], "#{pane_current_path}", timeout=5).strip()
            if born is not None:
                made = sh("tmux", "-S", f[3], "display-message", "-p", "-t", f[4], "#{session_created}", timeout=5).strip()
                born[f[0]] = int(made) if made.isdigit() else 0  # fail-direction: unknown age falls back to the commit
        elif (m := _NO_PANE.search(f[2])):
            out[f[0]] = sh("tmux", "capture-pane", "-p", "-S", "-60", "-t", f"={m.group(1)}:", timeout=5)
    return out


def stash_alerts(listing: str, now: int, max_age: int = 3600) -> list[str]:
    """ALERT for each stash older than MAX_AGE: refs/stash is shared by every worktree, so one listing covers every
    session. 2026-12-12: a writer left its clip and transform work in a stash after two queue cut-offs, and the
    watcher did not see it. LISTING is `git stash list --format=%ct%x09%gs`."""
    out = []
    for line in listing.splitlines():
        t, _, subject = line.partition("\t")
        if t.isdigit() and now - int(t) > max_age:
            out.append(f"ALERT stash left {(now - int(t)) // 60} min: {subject[:100]}")
    return out


# Work that only this machine holds is lost with it, and no CI has seen it (operator, 2026-12-23: "make sure that all
# repos push promptly when it is safe or appropriate"; that night main held 64 commits, 19 h old).
UNPUSHED_S = 4 * 3600
UNPUSHED_N = 15
OFF_MAIN_S = 12 * 3600      # safe on another branch of GitHub, but whoever waits for main still waits


def unpushed_alerts(family: Path, now: int) -> list[str]:
    """ALERT for each checkout in FAMILY whose main holds commits no branch of GitHub has: the oldest written UNPUSHED_S
    ago or more, or UNPUSHED_N of them. Commits that are on another branch there are safe (2026-12-24: Heliograph's 31
    on waiting/s12 were called lost with this machine), so they are named only after OFF_MAIN_S. The author date counts,
    because a rebase makes every committer date new."""
    alerts = []
    for repo in sorted(p.parent for p in family.glob("*/.git") if p.is_dir()):  # a worktree's .git is a file
        def ages(*unless):
            dates = sh("git", "-C", str(repo), "log", "main", "--not", *unless, "--format=%at").split()
            return len(dates), (now - min(map(int, dates))) // 3600 if dates else 0
        (count, hours), said = ages("--remotes=origin"), "only on this machine"
        if hours * 3600 < UNPUSHED_S and count < UNPUSHED_N:
            (count, hours), said = ages("origin/main"), "not on GitHub's main"
            if hours * 3600 < OFF_MAIN_S:
                continue
        behind = sh("git", "-C", str(repo), "rev-list", "--count", "main..origin/main").strip()
        apart = f", and {behind} on GitHub it lacks" if behind not in ("", "0") else ""
        alerts.append(f"ALERT unpushed {repo.name}: {count} commit(s) {said}, the oldest {hours} h old{apart}")
    return alerts


# A main that no build has passed holds up every project that waits for it. 2026-12-23: the SDK's main had no green build
# from 10:42 to 22:02; most builds were cancelled by the next push, and nothing said so until 21:40.
GREEN_S = 3 * 3600
GREEN_RUNS = 60                                      # how far back a passing build is looked for
BUILD_WORKFLOWS = ("build.yml", "tests.yml", "pack.yml")    # the first of these that a repository has proves its main
QUEUE_S = 90 * 60


def epoch(stamp: str) -> int:
    return calendar.timegm(time.strptime(stamp, "%Y-%m-%dT%H:%M:%SZ"))


def green_alerts(name: str, runs: list[dict], now: int) -> list[str]:
    """ALERT when no build of main passed for GREEN_S while there was something to build. RUNS is what gh lists for
    main, newest first. A quiet main is no fault: the clock starts at the first push after the last build that passed,
    and not before that build ended."""
    since, green = [], None
    for r in runs:
        if r.get("conclusion") == "success":
            green = r
            break
        if r.get("conclusion") not in ("skipped", "neutral"):
            since.append(r)
    if not since:
        return []
    start = max(epoch(since[-1]["createdAt"]), epoch(green["updatedAt"]) if green else 0)
    if now - start < GREEN_S:
        return []
    ends = [r.get("conclusion") or "running" for r in since]
    cancelled = ends.count("cancelled")
    running = ends.count("running")
    last = f"the last was {green['headSha'][:8]}" if green else f"none among the last {len(runs)}"
    return [f"ALERT no green main: {name} has had no passing build for {(now - start) // 3600} h ({last}): {len(since)} since, "
            f"{cancelled} cancelled, {len(since) - cancelled - running} failed, {running} running or waiting"]


def queue_alerts(status: dict) -> list[str]:
    """ALERT when a job has waited QUEUE_S for a build slot (2026-12-24: 19 jobs in line, the first for 83 minutes)."""
    line = status.get("waiters") or []
    longest = max(line, key=lambda w: w.get("waited_s") or 0, default={})
    if (longest.get("waited_s") or 0) < QUEUE_S:
        return []
    held = [Path((s["holder"].get("repo") or "?")).name + f" {(s['holder'].get('running_s') or 0) // 60:.0f} min"
            for s in status.get("slots") or [] if s.get("holder")]
    return [f"ALERT build queue: {len(line)} job(s) wait, the longest {longest['waited_s'] // 60:.0f} min "
            f"({Path(longest.get('repo') or '?').name}); slots held by {', '.join(held) or 'nobody'}"]


def ask_json(*cmd: str, cwd: Path | None = None, timeout: int = 40):
    """What CMD printed as JSON, or None when it failed or printed something else."""
    try:
        r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, timeout=timeout)
        return json.loads(r.stdout) if r.returncode == 0 else None
    except (OSError, subprocess.TimeoutExpired, ValueError):
        return None


def repo_alerts(repo: Path, now: int, ask=ask_json) -> list[str]:
    """What GitHub says about the main of one checkout; nothing for a repository that builds nothing."""
    flow = next((w for w in BUILD_WORKFLOWS if (repo / ".github/workflows" / w).is_file()), None)
    if not flow:
        return []
    runs = ask("gh", "run", "list", "--workflow", flow, "--branch", "main", "--limit", str(GREEN_RUNS),
               "--json", "createdAt,updatedAt,conclusion,headSha", cwd=repo)
    if runs is None:
        return [f"ALERT builds of {repo.name} could not be read from GitHub"]
    return green_alerts(repo.name, runs, now)


def family() -> int:
    """Its own step of loop.sh: it asks GitHub about every checkout, so it must not take the recorder's time."""
    now = int(time.time())
    repos = sorted(p.parent for p in ROOT.parent.glob("*/.git") if p.is_dir())
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        for alerts in pool.map(lambda r: repo_alerts(r, now), repos):
            for a in alerts:
                print(a, flush=True)
    for a in queue_alerts(ask_json("bosun", "status", "--json") or {}):
        print(a, flush=True)
    return 0


# Every session's scratch folder is on drive C, inside the WSL disk, which never gives space back by itself. 2026-12-23:
# two live sessions held 51 GB of finished worktrees and builds there, and the operator saw drive C at 92% first.
SCRATCH = Path("/tmp") / f"claude-{os.getuid()}" / "s"
SCRATCH_GB = 10
DRIVE_FREE_GB = 50
SCRATCH_EVERY_S = 3600


def scratch_user(ident: str, proc: Path = Path("/proc")) -> str:
    """Where most live processes that name scratch folder IDENT work, or "" when none does. A hint, no proof of whose it is."""
    seen: dict[str, int] = {}
    for p in proc.glob("[0-9]*"):
        try:
            cwd = os.readlink(p / "cwd")
            if ident in cwd or ident.encode() in (p / "cmdline").read_bytes():
                seen[cwd] = seen.get(cwd, 0) + 1
        except OSError:
            continue  # fail-direction: it ended, or is another user's; an alert without an owner is still an alert
    return max(seen, key=seen.__getitem__, default="")


def scratch_alerts(root: Path, seconds: float = 120, user=scratch_user):
    """An ALERT for each folder in ROOT above SCRATCH_GB, as it is found. Each folder has SECONDS of its own. The order
    differs each time, so that a pass which is cut off again and again still reaches every folder."""
    folders = [p for p in root.glob("*") if p.is_dir() and not p.is_symlink()]
    for d in random.sample(folders, len(folders)):
        try:                                        # du ends with 1 when a file went away under it, and its sum still stands
            out = subprocess.run(["du", "-sk", str(d)], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, timeout=seconds).stdout.split()
        except subprocess.TimeoutExpired:
            yield f"ALERT scratch folder {d} could not be measured in {seconds:.0f} s"
            continue
        gb = int(out[0]) / 1024 ** 2 if out and out[0].isdigit() else 0
        if gb > SCRATCH_GB:
            where = user(d.name)
            yield (f"ALERT scratch folder {d} holds {gb:.0f} GB, " + (f"used from {where}" if where else "no live process names it")
                   + ": its session removes what it no longer needs")


def drive_alerts(free_bytes: int) -> list[str]:
    gb = free_bytes // 1024 ** 3
    return [f"ALERT drive C has {gb} GB free"] if gb < DRIVE_FREE_GB else []


def disk() -> int:
    """Its own step of loop.sh, at most once an hour: reading every folder takes minutes on a busy disk."""
    stamp = D / "disk_epoch"
    if stamp.exists() and time.time() - stamp.stat().st_mtime < SCRATCH_EVERY_S:
        return 0
    if Path("/mnt/c").is_mount():
        for a in drive_alerts(shutil.disk_usage("/mnt/c").free):
            print(a, flush=True)
    for a in scratch_alerts(SCRATCH):
        print(a, flush=True)
    stamp.touch()
    return 0


def infra_share_alerts(passes: dict) -> list[str]:
    """Product first (CLAUDE.md Operating Mandate): machinery waits while it takes over a third of the passes."""
    total = sum(passes.values())
    infra = sum(n for k, n in passes.items() if "/00-infrastructure/" in k)
    if total >= 20 and infra * 3 > total:
        return [f"ALERT product-first? {infra}/{total} review passes in 24 h on 00-infrastructure"]
    return []


def main() -> int:
    try:
        start = int((D / "start_epoch").read_text().strip())
    except (OSError, ValueError):
        D.mkdir(parents=True, exist_ok=True)
        start = int(time.time())
        (D / "start_epoch").write_text(f"{start}\n")
    now = int(time.time())
    run = sh("bash", "scripts/run.sh", "status", cwd=ROOT)
    origin = git("rev-parse", "origin/main").strip()
    main_recent = git("log", "-8", "--no-merges", "--format=%s", "main").splitlines()
    rows = session_rows(SESSIONS, ROOT)
    ci_raw = sh("gh", "run", "list", "--branch", "main", "--limit", "20", "--json",
                "headSha,conclusion,status,workflowName", cwd=ROOT)
    try:
        ci = [r for r in json.loads(ci_raw or "[]") if r.get("headSha") == origin]
    except ValueError:
        ci = []
    img = ""
    try:
        found = re.findall(r"image end `?(0x[0-9a-fA-F]+)", (ROOT / "build/build.log").read_text(errors="replace"))
        img = found[-1] if found else ""
    except OSError:
        pass  # fail-direction: no build log yet means no image size to judge
    snap = {"ts": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "t": now, "elapsed_h": round((now - start) / 3600, 2),
            "run": run,
            "origin_main": origin[:9], "main": commit_split(f"@{start}"),
            "passes_24h": review_passes(now - 86400), "image_end": img, "sessions": rows,
            "ci_head": [f"{r['workflowName']}:{r['status']}/{r.get('conclusion')}" for r in ci]}
    with (D / "snapshots.jsonl").open("a") as f:
        f.write(json.dumps(snap) + "\n")

    if SESSIONS_ERROR:
        print(f"ALERT session list unreadable: {SESSIONS_ERROR[:160]}")
    ours = review_passes(now - 86400, manual=False)
    for a in spiral_alerts(ours, review_passes(now - SPIRAL_ACTIVE_S, manual=False)):
        print(a)
    for a in plan_alerts(review_passes(now - 86400, manual=False, kind="plan"),
                         review_passes(now - SPIRAL_ACTIVE_S, manual=False, kind="plan")):
        print(a)
    for a in unclosed_alerts(ROOT, now):
        print(a)
    for a in infra_share_alerts(ours):
        print(a)
    for a in loop_alerts("main", main_recent):
        print(a)
    if any(r.get("conclusion") == "failure" for r in ci):
        print(f"ALERT CI red on origin/main {origin[:9]}: {snap['ci_head']}")
    for line in run.splitlines():
        if line.startswith(("session:", "heartbeat:")) and "alive" not in line:
            print(f"ALERT main run {line.strip()}")
    for a in pin_alerts(ROOT / ".conclave/reviewers.toml", Path.home() / ".codex/config.toml"):
        print(a)
    for a in judge_alerts(Path.home() / ".conclave" / "mechanics-spend.json", now):
        print(a)
    for a in stash_alerts(git("stash", "list", "--format=%ct%x09%gs"), now):
        print(a)
    repos: dict[str, str] = {}
    born: dict[str, int] = {}
    ask_until = time.monotonic() + 60               # for all of them together: loop.sh ends a pass after 300 s, alerts and all
    for name, screen in pane_screens(ROOT, repos, born).items():
        idle = idle_alerts(name, screen)
        for a in park_alerts(name, screen) + ([] if idle and parked(repos.get(name, ""), ask_until - time.monotonic()) else idle):
            print(a)
        for a in stall_alerts(name, screen, *stall_facts(repos.get(name, ""), ask_until - time.monotonic(),
                                                                born.get(name, 0))):
            print(a)
    for a in unpushed_alerts(ROOT.parent, now):
        print(a)
    a = image_alert(img)
    if a:
        print(a)
    return 0


if __name__ == "__main__":
    sys.exit({"--disk": disk, "--family": family}.get("".join(sys.argv[1:]), main)())
