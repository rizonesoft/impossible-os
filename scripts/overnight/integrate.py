#!/usr/bin/env python3
"""The scripted integrator: lands ready lane handoffs in batches, with no model.

Design: docs/specs/2026-12-02-scripted-integrator-design.md. This file holds the shadow cycle and its record
(the shadow cycle section of the lanes roadmap); live landing and the culprit judge and lane wiring come later.

    integrate.py cycle            one shadow cycle: pick, check, record a verdict per handoff; nothing shared moves
    integrate.py cycle --live     refused (exit 3) until the shadow record passes
    integrate.py build            once the record passes: one stamped candidate from the ready handoffs (no push)
    integrate.py report [--json]  the shadow record compared with the runner's outcomes, and whether it passes

A shadow cycle reads the lane bus and never writes it, never pushes, and runs candidate checks in a bwrap
boundary that keeps the live bus, the primary checkout, the lane worktrees and push credentials out of their
reach (todo/answers.md Q109: reviewed worker code making a mistake is the threat model, not hostile code).
"""
from __future__ import annotations

import argparse
import contextlib
import fcntl
import fnmatch
import hashlib
import json
import math
import os
import re
import shutil
import selectors
import signal
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts" / "overnight"))

import lane_bus  # noqa: E402
import lanes  # noqa: E402
import mechanics  # noqa: E402
import todo_fence  # noqa: E402
import verify_tier  # noqa: E402

BATCH_MAX = 6               # handoffs per cycle (design part 3 step 2)
PASS_COUNT = 10             # counted handoffs the shadow record needs before live mode
GIT_SECS = 300              # any one git call
LANDING_SCAN_SECS = 600     # the report's whole read of the observed landings
PATHS_SECS = 60             # one handoff's range diff
MARKER = lane_bus.INTEGRATOR_MARKER  # in the worktree's private git dir: this integrator created it
CONCLUSIVE = ("land", "reject", "fail")
VERDICTS = CONCLUSIVE + ("interaction", "inconclusive")
EXIT_BUSY = 75
EXIT_REFUSED = 3

# Cleared once at startup, so no git child of the integrator reads another checkout's repository or index
# (the list .githooks/lib/isolate-git-env.sh clears, plus the namespace).
GIT_ENV = ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_PREFIX", "GIT_OBJECT_DIRECTORY",
           "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_NAMESPACE")
# A shadow commit belongs to no session and no lane: the post-commit receipt and the lane gates must not see it.
IDENTITY_ENV = ("CLAUDE_CODE_SESSION_ID", "ANTIGRAVITY_CONVERSATION_ID", "IMPOSSIBLE_OS_LANE",
                "IMPOSSIBLE_OS_LANE_ROLE", "IMPOSSIBLE_OS_LANE_SESSION", "OVERNIGHT_SEQUENCER_RUN")
# What a candidate check is given; everything else (an inherited SKIP_* switch, a token) is dropped.
CHECK_ENV = ("PATH", "HOME", "LANG", "LC_ALL", "LC_CTYPE", "TERM", "USER", "LOGNAME", "SHELL", "TZ")
CHECK_ENV_PREFIXES = ("XDG_", "BOSUN_", "CCACHE_")
# What a check sees of HOME, which is otherwise empty: tools, the compile cache and bosun's queue. (path, writable)
HOME_KEEP = (("bin", False), (".local/bin", False), (".local/lib", False), (".local/share/bosun", False),
             (".local/share/uv", False), (".config/bosun", False), (".cache/ccache", True))
MANIFEST = "scripts/overnight/control-plane-manifest.txt"
BASE_REF = "refs/integrator/base"


GATE_STARTED = "integrator-gate-started"   # the sandboxed shell's first line, just before it becomes the hook
GATE_START_SECS = 60                       # for the sandbox to start that shell; the hook then has PUSH_SECS
REBUILDS = "rebuilds.json"      # per handoff: the rebuilds its batch spent, until that batch pushes or gives up


class Refused(Exception):
    """The cycle must not run: the worktree is not the integrator's own, or what protects others is unknown."""


class PushRejected(Exception):
    """A push the remote refused as not a fast-forward."""


class PickError(Exception):
    """A cherry-pick failed with no conflicted path: an operational failure, never a verdict on the handoff."""


def scrub_environment(env=os.environ) -> None:
    """Drop another checkout's repository and index, the session identity, and command-scoped git config (an
    inherited url.*.insteadOf would change which origin/main is fetched)."""
    for name in GIT_ENV + IDENTITY_ENV + ("GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT", "GIT_CONFIG_GLOBAL",
                                          "GIT_CONFIG_SYSTEM", "GIT_CONFIG_NOSYSTEM", "GIT_CONFIG"):
        env.pop(name, None)
    for name in [k for k in env if k.startswith(("GIT_CONFIG_KEY_", "GIT_CONFIG_VALUE_"))]:
        env.pop(name, None)


def state_dir() -> Path:
    return lanes.bus_dir() / "integrator"


def default_worktree(repo: Path) -> Path:
    return repo.resolve().parent / "impossible-os-integrator"


_CLOCK: list[float | None] = [None]     # the running candidate's deadline (one cycle runs at a time)


@contextlib.contextmanager
def candidate_clock(deadline: float):
    """Every git call inside gets only the time left before `deadline` (the tighter one when nested), and one
    that would start after it raises subprocess.TimeoutExpired: one clock for assembly, planning and the scan."""
    prev = _CLOCK[0]
    _CLOCK[0] = deadline if prev is None else min(prev, deadline)
    try:
        with lane_bus.git_deadline(deadline):     # the bus's own git calls keep the same clock
            yield
    finally:
        _CLOCK[0] = prev


STOP_SIGNALS = {signal.SIGINT, signal.SIGTERM}
STOP_POLL = 0.1             # how soon a held-off stop is acted on while git runs


class _Stopped(Exception):
    """A stop signal is pending: end the git group, then let the signal be delivered."""


def _clock_left(limit: float, argv: list[str]) -> float:
    """`limit`, or the time the running candidate has left when that is less; TimeoutExpired once it is spent."""
    if _CLOCK[0] is None:
        return limit
    left = _CLOCK[0] - time.monotonic()
    if left <= 0:
        raise subprocess.TimeoutExpired(argv, 0)
    return min(limit, left)


def clock_spent() -> bool:
    """The running candidate's clock has run out (a call's own limit expiring is not that)."""
    return _CLOCK[0] is not None and time.monotonic() >= _CLOCK[0]


@contextlib.contextmanager
def clock_off():
    """Recovery after the candidate's clock ran out: its own calls are bounded by their own limits only."""
    prev, _CLOCK[0] = _CLOCK[0], None
    try:
        yield
    finally:
        _CLOCK[0] = prev


# A stamp tool's output kept for its diagnostic artifact; past it the tool is stopped and nothing is decided.
TOOL_OUTPUT_CAP = 4 << 20


class ToolUnsettled(subprocess.SubprocessError):
    """A candidate tool that cannot be judged: stopped, its outcome inconclusive."""


class ToolFlood(ToolUnsettled):
    """A candidate tool wrote more than TOOL_OUTPUT_CAP."""


class ToolLingered(ToolUnsettled):
    """A candidate tool exited and left a process of its group running."""


GROUP_GRACE = 2.0          # seconds a finished tool's group has to empty (a sandbox's own teardown included)
LOCK_BOUND_SLACK = 5.0     # how much longer a caller waits on a lock-bound command than its bound


_LOCK_SUPERVISOR = (
    "import os, signal, subprocess, sys, time\n"
    "secs = float(sys.argv[1])\n"
    "pgid, me = os.getpgrp(), os.getpid()\n"
    "if pgid != me:\n"
    "    os.setpgrp()\n"
    "    pgid = me\n"
    "def _kill_peers():\n"
    "    end = time.monotonic() + 0.5\n"
    "    while True:\n"
    "        peers = []\n"
    "        for name in os.listdir('/proc'):\n"
    "            if not name.isdigit():\n"
    "                continue\n"
    "            pid = int(name)\n"
    "            if pid == me:\n"
    "                continue\n"
    "            try:\n"
    "                st = open(f'/proc/{pid}/stat', 'rb').read()\n"
    "                rp = st.rfind(b')')\n"
    "                parts = st[rp + 2:].split() if rp > 0 else ()\n"
    "                if len(parts) >= 3 and parts[0] != b'Z' and int(parts[2]) == pgid:\n"
    "                    peers.append(pid)\n"
    "            except (OSError, ValueError, IndexError):\n"
    "                pass\n"
    "        if not peers:\n"
    "            break\n"
    "        for pid in peers:\n"
    "            try:\n"
    "                os.kill(pid, signal.SIGKILL)\n"
    "            except ProcessLookupError:\n"
    "                pass\n"
    "        if time.monotonic() >= end:\n"
    "            break\n"
    "        time.sleep(0.02)\n"
    "def _on_sig(signum, _frame):\n"
    "    raise SystemExit(128 + signum)\n"
    "for _s in (signal.SIGTERM, signal.SIGINT):\n"
    "    signal.signal(_s, _on_sig)\n"
    "p = subprocess.Popen(sys.argv[2:], close_fds=False)\n"
    "rc = 124\n"
    "try:\n"
    "    rc = p.wait(timeout=secs)\n"
    "except subprocess.TimeoutExpired:\n"
    "    os.killpg(0, signal.SIGKILL)\n"
    "    rc = 124\n"
    "except SystemExit as _exc:\n"
    "    rc = int(_exc.code) if isinstance(_exc.code, int) else 143\n"
    "finally:\n"
    "    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM, signal.SIGINT})\n"
    "    _kill_peers()\n"
    "sys.exit(128 - rc if rc < 0 else rc)\n"
)


def lock_bound(argv: list[str], secs: float) -> list[str]:
    """`argv` run under a surviving Python group supervisor in the SAME process group (no separate session),
    for a command that holds the push lock: an outer `os.killpg(proc.pid, SIGKILL)` kills the supervisor,
    the direct child, and every grandchild atomically; if the outer wrapper is killed, the supervisor enforces
    `secs` via `os.killpg(0, SIGKILL)` and kills any lock-holding peer processes in its group when the direct
    child exits early."""
    return [sys.executable, "-c", _LOCK_SUPERVISOR, f"{secs:g}", *argv]


def lock_bound_expired(rc: int) -> bool:
    """Whether a lock-bound command's exit status is its deadline: timeout's own 124, or the SIGKILL it sends
    its group, itself included."""
    return rc in (EXIT_PUSH_TIMEOUT, -signal.SIGKILL, 128 + signal.SIGKILL)


def _group_gone(pgid: int, grace: float, proc: subprocess.Popen | None = None) -> bool:
    """True once no process of group `pgid` is left, waiting up to `grace` seconds for the exiting ones."""
    end = time.monotonic() + grace
    while True:
        if proc is not None:
            proc.poll()
        try:
            os.killpg(pgid, 0)
        except ProcessLookupError:
            return True
        if time.monotonic() >= end:
            return False
        time.sleep(0.02)


def run_capped(argv: list[str], cwd: Path, timeout: float, cap: int = TOOL_OUTPUT_CAP,
               ready: bytes = b"", ready_secs: float = 0.0) -> subprocess.CompletedProcess:
    """Run `argv` in its own process group, its stdout and stderr read as they come and kept to `cap` bytes:
    past `timeout` (TimeoutExpired) or `cap` (ToolFlood) the whole group is stopped. stdout holds both streams.
    With `ready`, the output must begin with it within `ready_secs` (a launcher that stalls is stopped then);
    `timeout` still bounds the whole run."""
    proc = subprocess.Popen(argv, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            start_new_session=True)  # LIFECYCLE-WAIVER: stopped with its group on any exit
    out = bytearray()
    end = time.monotonic() + timeout
    started = end if not ready else min(end, time.monotonic() + ready_secs)
    fd = proc.stdout.fileno()
    os.set_blocking(fd, False)
    try:
        with selectors.DefaultSelector() as sel:
            sel.register(fd, selectors.EVENT_READ)
            while True:
                limit = end if not ready or out.startswith(ready) else started
                left = limit - time.monotonic()
                if left <= 0:
                    raise subprocess.TimeoutExpired(argv, timeout if limit == end else ready_secs)
                if not sel.select(min(left, STOP_POLL * 5)):
                    continue
                chunk = os.read(fd, 1 << 16)
                if not chunk:
                    if ready and not out.startswith(ready):    # closed its output without ever starting
                        raise ToolUnsettled(f"{argv[-1]} closed its output before it started")
                    break
                out += chunk
                if len(out) > cap:
                    raise ToolFlood(f"{argv[-1]} wrote more than {cap} bytes")
        proc.wait(timeout=max(0.0, end - time.monotonic()))
        if not _group_gone(proc.pid, min(GROUP_GRACE, max(0.0, end - time.monotonic()))):
            raise ToolLingered(f"{argv[-1]} left a process running in its group")
    except BaseException as exc:
        verify_tier._stop_group(proc)
        with contextlib.suppress(subprocess.TimeoutExpired):
            proc.wait(timeout=10)
        exc.partial = bytes(out)                   # what the tool wrote before it was stopped
        raise
    finally:
        proc.stdout.close()
    return subprocess.CompletedProcess(argv, proc.returncode, out.decode("utf-8", "replace"), "")


def git(cwd: Path, *args: str, check: bool = True, timeout: float = GIT_SECS,
        raw: bool = False, lock_fd: int | None = None) -> subprocess.CompletedProcess:
    """`lock_fd`: the push lock's descriptor, for a git that writes main: git inherits it and runs lock-bound
    (lock_bound), so the lock lasts while git does and git never outlasts its deadline, whatever happens here."""
    timeout = _clock_left(timeout, ["git", *args])
    argv = ["git", "-C", str(cwd), *args]
    fds: tuple[int, ...] = ()
    if lock_fd is not None:
        argv, fds = lock_bound(argv, timeout), (lock_fd,)
        timeout += GROUP_GRACE + LOCK_BOUND_SLACK  # the bound fires first; this wait only backs it up
    # SIGINT and SIGTERM are held pending for the whole call, from before the fork until the git group is ended
    # and reaped, and delivered only when the mask is restored below: no stop, first or second, can land
    # between the fork and the cleanup or inside the cleanup, so git never outlives the cycle lock.
    mask = signal.pthread_sigmask(signal.SIG_BLOCK, STOP_SIGNALS)
    try:
        return _git_held(argv, args, check, timeout, mask, raw, fds)
    except _Stopped:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)    # its handler runs here and normally raises
        raise RuntimeError(f"git {' '.join(args[:3])} stopped by a signal") from None
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)


def _git_held(argv: list[str], args: tuple, check: bool, timeout: float, mask,
              raw: bool, pass_fds: tuple[int, ...] = ()) -> subprocess.CompletedProcess:
    def unmask():                              # git itself starts with the caller's own mask
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
    # Its own process group, ended whole: subprocess.run would end only git itself, and a child it started
    # (cherry-pick --abort runs reset --merge) could keep writing the index the recovery then resets.
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=not raw,
                          start_new_session=True,  # LIFECYCLE-WAIVER: one git call, waited on here
                          pass_fds=pass_fds,
                          preexec_fn=unmask) as proc:  # LIFECYCLE-WAIVER: restores the mask, detaches nothing
        try:
            deadline = time.monotonic() + timeout
            while True:
                try:
                    out, err = proc.communicate(timeout=min(STOP_POLL, max(0.0, deadline - time.monotonic())))
                    break
                except subprocess.TimeoutExpired:
                    if signal.sigpending() & STOP_SIGNALS:
                        raise _Stopped from None
                    if time.monotonic() >= deadline:
                        raise
        except BaseException as exc:           # a timeout, a stop or an error: the group goes first
            try:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(proc.pid, signal.SIGTERM)
                with contextlib.suppress(subprocess.TimeoutExpired, UnicodeDecodeError, OSError):
                    proc.communicate(timeout=2.0)
            finally:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(proc.pid, signal.SIGKILL)
                with contextlib.suppress(subprocess.TimeoutExpired, UnicodeDecodeError, OSError):
                    proc.communicate(timeout=2.0)
                _group_gone(proc.pid, GROUP_GRACE)
            if isinstance(exc, subprocess.TimeoutExpired):
                raise subprocess.TimeoutExpired(argv, timeout) from None
            raise
    r = subprocess.CompletedProcess(argv, proc.returncode, out, err)
    if check and r.returncode != 0:
        err = r.stderr.decode(errors="replace") if raw else r.stderr
        raise RuntimeError(f"git {' '.join(args[:3])} failed ({r.returncode}): {err.strip()[:300]}")
    return r


def log(state: Path, msg: str) -> None:
    """Append one timestamped line to `cycle.log` without ever blocking on a FIFO or following a symlink."""
    state.mkdir(parents=True, exist_ok=True)
    flags = os.O_WRONLY | os.O_APPEND | os.O_CREAT | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(state / "cycle.log", flags, 0o644)
    except OSError:
        return
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            return
        os.write(fd, f"{time.strftime('%Y-%m-%dT%H:%M:%S')} {msg}\n".encode("utf-8", errors="replace"))
    except OSError:
        return
    finally:
        os.close(fd)


@contextlib.contextmanager
def single_instance(state: Path):
    """The one integrator: a second instance gets BlockingIOError and exits EXIT_BUSY."""
    state.mkdir(parents=True, exist_ok=True)
    fh = open(state / "lock", "a+")
    try:
        fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield
    finally:
        fh.close()


def publish_lease(state: Path) -> None:
    """The lease the runner reads (lanes.integrator_live): this process, its start time and now.
    Serialized under lanes.bus_lock() so live ownership transitions have a strict ordering against
    lane_bus.py's final mutation critical section."""
    _, start = lanes.proc_identity(os.getpid())
    boot, up = lanes.boot_clock()
    with lanes.bus_lock():
        lanes._atomic_write(state / lanes.INTEGRATOR_LEASE,
                            json.dumps({"pid": os.getpid(), "start": start, "at": time.time(), "boot": boot, "up": up},
                                       sort_keys=True))


def clear_lease(state: Path) -> None:
    """Remove the live lease without acquiring lanes.bus_lock(): unlink is atomic and owned by
    single_instance(), so failed-call cleanup always hands back immediately even under bus contention."""
    with contextlib.suppress(FileNotFoundError):
        (state / lanes.INTEGRATOR_LEASE).unlink()


class Lease:
    """The integrator's lease for one call, under the single-instance lock: held while admits_new_batch says the
    integrator takes new batches. As the call ends it is written again (the grace starts then) only when the call
    succeeded and still admits; a refusal, a failure or a hold this call created removes it, so the runner takes
    the ordinary handoffs at once (the integrator handover)."""

    def __init__(self, state: Path):
        self.state, self.admits = state, False

    def set(self, admits: bool) -> None:
        self.admits = admits
        (publish_lease if admits else clear_lease)(self.state)

    def keep(self) -> None:
        """Admission is not judged this call (it only advances a journal): the lease is left exactly as the call
        that last judged admission wrote it, never renewed, so polling a journal (unreadable CI, say) cannot keep
        the runner off ordinary handoffs past the lease's grace."""
        self.admits = None


@contextlib.contextmanager
def lease(state: Path):
    held = Lease(state)
    ok = False
    try:
        yield held
        ok = True
    finally:
        if ok and held.admits is None and not (state / HOLD).exists():
            pass                                   # kept: no admission was judged, so nothing is renewed
        elif ok and held.admits and not (state / HOLD).exists():
            try:
                publish_lease(state)
            except BaseException:
                clear_lease(state)
                raise
        else:
            clear_lease(state)


def admits_new_batch(state: Path, rec: dict, repo: Path | None = None) -> bool:
    """The one admission rule: the shadow record passes, no journal waits for a person, and (when REPO is given
    for the joint switchover) the record uses the current compare schema, integration-read has an approved replay
    pair in .conclave/mechanics.json, zero unresolved integration-read disagreements, at least `needed` landed
    handoffs with fit shadow reads, and (after any corrected disagreement) at least `post_correction_needed`
    subsequent distinct landed handoffs with fit shadow reads."""
    if not rec.get("passes") or (state / HOLD).exists():
        return False
    if repo is not None:
        if rec.get("compare_rev") != COMPARE_CACHE_REV:
            return False
        if "read_disagreements" not in rec or "landed_with_read" not in rec:
            return False
        if not mechanics.may_act("integration-read", repo):
            return False
        if rec["read_disagreements"]:
            return False
        needed = int(rec.get("needed", PASS_COUNT))
        if int(rec["landed_with_read"]) < needed:
            return False
        post_needed = int(rec.get("post_correction_needed") or 0)
        if post_needed > 0 and int(rec.get("post_correction_landed_with_read") or 0) < post_needed:
            return False
    return True


# ---------------------------------------------------------------------------------------------------- worktree

def _worktrees(repo: Path) -> list[dict]:
    out, cur = [], {}
    for line in git(repo, "worktree", "list", "--porcelain").stdout.splitlines() + [""]:
        if not line:
            if cur:
                out.append(cur)
            cur = {}
            continue
        key, _, val = line.partition(" ")
        cur[key] = val or True
    return out


def lane_worktrees(repo: Path) -> list[Path]:
    """Every lane's worktree (the primary checkout included), read from the lane map. A map that cannot be read
    refuses the cycle: an unknown set of checkouts cannot be protected."""
    common = Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir",
                      timeout=lanes.GIT_SECS).stdout.strip())
    try:                                       # the common dir read through git(), so the candidate clock bounds it
        return list(lanes.lane_trees(lanes.working_map(repo), repo, common=common))
    except (lanes.LaneError, OSError, ValueError, KeyError) as exc:
        raise Refused(f"the lane worktrees cannot be read from the lane map ({exc})") from None


def ownership_problem(repo: Path, wt: Path) -> str | None:
    """Why `wt` is not the integrator's own worktree, or None. Checked before every reset, by the one rule the
    bus applies to `--tree` (lane_bus.integrator_tree_problem), with this cycle's clock on every read."""
    return lane_bus.integrator_tree_problem(repo, wt, git_out=lambda r, *a: git(r, *a).stdout.strip(),
                                            lane_trees=lane_worktrees)


def fetch_base(repo: Path, wt: Path) -> str:
    """origin/main as fetched now, into the integrator's own ref (no checkout's FETCH_HEAD is written): the
    pinned base B for the whole cycle. An existing worktree is checked before anything runs in it."""
    if wt.exists():
        problem = ownership_problem(repo, wt)
        if problem:
            raise Refused(problem)
    git(repo, "fetch", "--quiet", "--no-write-fetch-head", "origin", f"+refs/heads/main:{BASE_REF}")
    return git(repo, "rev-parse", f"{BASE_REF}^{{commit}}").stdout.strip()


def ensure_worktree(repo: Path, wt: Path, base: str) -> None:
    if not wt.exists():
        git(repo, "worktree", "add", "--detach", str(wt), base)
        gitdir = Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
        (gitdir / MARKER).write_text(f"created {time.strftime('%Y-%m-%dT%H:%M:%S')}\n", encoding="utf-8")
    problem = ownership_problem(repo, wt)
    if problem:
        raise Refused(problem)


def reset(repo: Path, wt: Path, sha: str) -> None:
    problem = ownership_problem(repo, wt)
    if problem:
        raise Refused(problem)
    gitdir = Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
    for name in ("index.lock", "HEAD.lock"):   # left by a git call killed at its timeout; this cycle holds the
        (gitdir / name).unlink(missing_ok=True)   # single-instance lock and owns the worktree, so none is live
    git(wt, "cherry-pick", "--abort", check=False)
    git(wt, "reset", "--quiet", "--hard", sha)
    git(wt, "clean", "-ffdxq")                 # ignored files too: a build compiles whatever .c it finds


def pick(wt: Path, handoff: dict, hooks: Path) -> bool:
    """Apply a handoff's commits in order with no repository hook; False (and the pick aborted) on a conflict."""
    commits = [str(c) for c in (handoff.get("commits") or []) if c]
    if not commits:
        commits = git(wt, "rev-list", "--reverse", "--first-parent",
                      f"{handoff['base_sha']}..{handoff['head_sha']}").stdout.split()
    if not commits:
        return True
    r = git(wt, "-c", f"core.hooksPath={hooks}", "cherry-pick", "--keep-redundant-commits", *commits, check=False)
    if r.returncode == 0:
        return True
    conflicted = git(wt, "diff", "--name-only", "--diff-filter=U", check=False).stdout.strip()
    git(wt, "cherry-pick", "--abort", check=False)
    if not conflicted:
        raise PickError(f"{handoff['id']}: cherry-pick failed with no conflict: {r.stderr.strip()[:200]}")
    return False


# ------------------------------------------------------------------------------------------------------- checks

def sandbox_argv(repo: Path, wt: Path, home: Path | None = None, state: Path | None = None) -> list[str] | None:
    """The bwrap prefix for a candidate check, or None when bwrap is missing (the cycle then runs no check).
    The check sees an empty HOME and config home with only HOME_KEEP added back, so no credential the operator
    keeps there (git, ssh, gh, cloud, package managers) exists inside, whatever a child does with its
    environment. Git reads no global or system config, and the repository config is an allowlist of keys with
    no remote or transport. Read-only: the lanes state, the directory holding the primary checkout (so a lane
    worktree created later is covered), every mapped lane worktree and local remote; writable: the
    integrator worktree, its private git dir and the HOME_KEEP caches."""
    bwrap = shutil.which("bwrap")
    if not bwrap:
        return None
    home = (home or Path.home()).resolve()
    common = Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()).resolve()
    primary = common.parent
    private = Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
    trees = lane_worktrees(repo)
    for t in trees:
        if not t.exists() and not t.resolve().is_relative_to(primary.parent):
            raise Refused(f"lane worktree {t} does not exist yet and is outside {primary.parent}")
    where = state or state_dir()
    where.mkdir(parents=True, exist_ok=True)
    cfg = where / "candidate-gitconfig"
    cfg.write_text(candidate_config(["--file", str(common / "config")]), encoding="utf-8")
    # Mount order decides what wins: read-only binds of paths that are not under HOME first (one of them may
    # contain HOME), then HOME and the config home emptied, then what is under HOME added back on top.
    ro = [p for p in dict.fromkeys(Path(x).resolve() for x in [lanes.state_dir(), primary.parent, primary, repo,
                                                                *trees, *local_remotes(repo)]) if p.exists()]
    inside = [p for p in ro if p != home and p.is_relative_to(home)]   # HOME itself stays masked below
    argv = [bwrap, "--dev-bind", "/", "/"]
    for p in ro:
        if p not in inside:
            argv += ["--ro-bind", str(p), str(p)]
    argv += ["--tmpfs", str(home)]
    xdg = os.environ.get("XDG_CONFIG_HOME", "")
    if os.path.isabs(xdg) and Path(xdg).is_dir() and not Path(xdg).resolve().is_relative_to(home):
        argv += ["--tmpfs", str(Path(xdg).resolve())]
    for rel, writable in HOME_KEEP:
        p = home / rel
        if p.exists():
            argv += ["--bind" if writable else "--ro-bind", str(p), str(p)]
    for p in inside:
        argv += ["--ro-bind", str(p), str(p)]
    out = where / "check-output"              # run-artifact transcripts and verdicts, outside the candidate tree
    out.mkdir(parents=True, exist_ok=True)
    argv += ["--bind", str(wt.resolve()), str(wt.resolve()), "--bind", str(private), str(private),
             "--bind", str(out.resolve()), str(out.resolve())]
    argv += ["--ro-bind", str(cfg), str(common / "config")]
    if Path("/etc/gitconfig").is_file():
        argv += ["--ro-bind", "/dev/null", "/etc/gitconfig"]
    env = {"HOME": str(home), "XDG_CONFIG_HOME": str(home / ".config"), "PYTHONDONTWRITEBYTECODE": "1",
           "RUN_ARTIFACT_ROOT": str(out.resolve()),
           "GIT_CONFIG_GLOBAL": "/dev/null",
           "GIT_CONFIG_NOSYSTEM": "1", "GIT_SSH_COMMAND": "false", "GIT_SSH": "false", "GIT_ASKPASS": "false",
           "SSH_ASKPASS": "false", "GIT_TERMINAL_PROMPT": "0"}
    for k, v in env.items():
        argv += ["--setenv", k, v]
    return argv + ["--die-with-parent"]


# What a candidate's git may read: settings that shape how a tree is read and committed, never where to push or how
# to authenticate. An allowlist, so a setting nobody thought of (core.sshCommand, a new transport key) stays out.
KEEP_KEYS = {"core.repositoryformatversion", "core.bare", "core.filemode", "core.symlinks", "core.ignorecase",
             "core.precomposeunicode", "core.logallrefupdates", "core.autocrlf", "core.eol", "core.safecrlf",
             "core.quotepath", "core.whitespace", "core.abbrev", "extensions.objectformat",
             "extensions.refstorage", "user.name", "user.email", "init.defaultbranch", "commit.gpgsign",
             "tag.gpgsign", "merge.conflictstyle", "diff.renames", "gc.auto", "safe.directory"}
KEEP_SECTIONS = ("advice", "color")


def candidate_config(source: list[str]) -> str:
    """A config (`source`: git config's ["--file", path] or ["--global"]) with every remote, URL rewrite, HTTP
    and credential section and every include dropped, read with git's own parser so no odd spelling survives by
    accident. A key with no value stays one (git reads a bare boolean as true, an empty one as false)."""
    r = subprocess.run(["git", "config", *source, "--list", "--no-includes", "-z"], capture_output=True,
                       text=True, timeout=GIT_SECS)
    out = []
    for entry in r.stdout.split("\0"):
        if not entry:
            continue
        key, sep, val = entry.partition("\n")
        section = key.split(".", 1)[0].lower()
        if key.lower() not in KEEP_KEYS and section not in KEEP_SECTIONS:
            continue                                   # extensions.worktreeConfig included: no config.worktree is read
        if key.lower() in ("commit.gpgsign", "tag.gpgsign"):
            val, sep = "false", "\n"                   # a signing key is the operator's authority too
        sec, _, rest = key.rpartition(".")
        head, _, sub = sec.partition(".")
        name = f'[{head} "{sub}"]' if sub else f"[{head}]"
        out.append((name, rest, val if sep else None))
    text, last = [], None
    for name, k, v in out:
        if name != last:
            text.append(name)
            last = name
        text.append(f"\t{k}" if v is None else f"\t{k} = {json.dumps(v, ensure_ascii=False)}")
    return "\n".join(text) + "\n"


def local_remotes(repo: Path) -> list[Path]:
    """Every remote URL and push URL of the repository that names a local path (absolute, file://, or
    relative to the primary checkout), resolved: kept read-only as a second line behind the stripped config."""
    common = Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()).resolve()
    out = []
    for line in git(repo, "config", "--get-regexp", r"^remote\..*\.(url|pushurl)$", check=False).stdout.splitlines():
        url = line.partition(" ")[2].strip().removeprefix("file://")
        if not url or ("://" in url) or (":" in url.split("/", 1)[0] and not url.startswith(("/", "."))):
            continue                                   # a network URL or an scp-style host:path
        out.append(Path(url) if os.path.isabs(url) else (common.parent / url))
    return out


def check_env(env=os.environ) -> list[str]:
    """`env -i` and the allowlisted variables, with git told it has no credential helper and no prompt."""
    keep = [f"{k}={v}" for k, v in env.items() if k in CHECK_ENV or k.startswith(CHECK_ENV_PREFIXES)]
    cfg = [("credential.helper", "")]
    keep += [f"GIT_CONFIG_COUNT={len(cfg)}", "GIT_TERMINAL_PROMPT=0", "PYTHONDONTWRITEBYTECODE=1"]
    for i, (k, v) in enumerate(cfg):
        keep += [f"GIT_CONFIG_KEY_{i}={k}", f"GIT_CONFIG_VALUE_{i}={v}"]
    return ["env", "-i", *keep]


def is_known(path: str) -> bool:
    """A path some tier rule names; an unknown one is escalated to boot by verify_tier."""
    p = verify_tier.canonical(path)
    return p is not None and (verify_tier.tier_of(p) != "boot" or verify_tier._under(p, verify_tier.BOOT_PATHS))


def escalation_labels(paths: list[str], root: Path) -> set[str]:
    """The check labels only the unknown-path escalation added: in the plan for all the paths, not in the plan
    for the known ones alone."""
    known = [p for p in paths if is_known(p)]
    if len(known) == len(paths):
        return set()
    try:
        text = (root / MANIFEST).read_text(encoding="utf-8")
    except FileNotFoundError:
        text = None

    def labels(ps):
        return {c["label"] for c in verify_tier.checks(verify_tier.classify(ps), ps, root,
                                                         control_plane=lambda q: verify_tier.manifest_match(q, text))}
    return labels(paths) - labels(known)


_GENERATED_CHECK_OUTPUTS = frozenset({
    "COUNT.md",
    "docs/test-coverage/coverage.json",
    "docs/test-coverage/coverage.md",
})


def _restore_generated_check_outputs(wt: Path, head: str) -> None:
    """Restore pure generated files that passing checks rewrite in-place (e.g. scripts/test.sh invoking
    scripts/test-coverage.sh --save --quiet -> docs/test-coverage/coverage.{md,json}) ONLY when HEAD is
    unchanged, the index is clean, and every modified tracked path is in _GENERATED_CHECK_OUTPUTS."""
    if git(wt, "rev-parse", "HEAD", check=False).stdout.strip() != head:
        return
    if git(wt, "diff", "--cached", "--quiet", check=False).returncode != 0:
        return
    r = git(wt, "diff", "--name-only", "-z", "HEAD", "--", check=False)
    if r.returncode != 0 or not r.stdout:
        return
    changed = [p for p in r.stdout.split("\x00") if p]
    if changed and all(p in _GENERATED_CHECK_OUTPUTS for p in changed):
        git(wt, "checkout", "HEAD", "--", *changed, check=False)


def _restore_and_check_dirty(wt: Path, head: str) -> str:
    """Restore pure generated check outputs when safe, then return tree_dirty_detail without duplicating
    HEAD/diff inspections on the common clean path."""
    cur = git(wt, "rev-parse", "HEAD", check=False).stdout.strip()
    if cur != head:
        return f"HEAD moved ({cur[:12]} != {head[:12]})"
    r = git(wt, "diff", "--name-only", "-z", "HEAD", "--", check=False)
    changed = [p for p in r.stdout.split("\x00") if p] if r.returncode == 0 and r.stdout else []
    if changed:
        if (
            git(wt, "diff", "--cached", "--quiet", check=False).returncode == 0
            and all(p in _GENERATED_CHECK_OUTPUTS for p in changed)
        ):
            git(wt, "checkout", "HEAD", "--", *changed, check=False)
            return tree_dirty_detail(wt, head)
        return "modified: " + ", ".join(changed[:8])
    untracked = [ln for ln in git(wt, "status", "--porcelain", "--untracked-files=all").stdout.splitlines()
                 if ln and ln != "?? .boot-conf.lock"]
    if untracked:
        return "untracked: " + ", ".join(untracked[:8])
    ignored = git(wt, "status", "--porcelain", "--ignored=matching", "--untracked-files=normal").stdout
    bad_ign = [ln for ln in ignored.splitlines() if ln.startswith("!! ") and not check_output(ln[3:])]
    if bad_ign:
        return "ignored: " + ", ".join(bad_ign[:8])
    return ""


def tree_dirty_detail(wt: Path, head: str) -> str:
    """Empty string when the candidate tree is clean; otherwise a compact diagnostic naming what changed."""
    def g(*args, check=True):
        return git(wt, *args, check=check)

    cur = g("rev-parse", "HEAD", check=False).stdout.strip()
    if cur != head:
        return f"HEAD moved ({cur[:12]} != {head[:12]})"
    if g("diff", "--quiet", "HEAD", "--", check=False).returncode != 0:
        mod = [p for p in g("diff", "--name-only", "HEAD", "--", check=False).stdout.splitlines() if p]
        return "modified: " + ", ".join(mod[:8])
    untracked = [ln for ln in g("status", "--porcelain", "--untracked-files=all").stdout.splitlines()
                 if ln and ln != "?? .boot-conf.lock"]
    if untracked:
        return "untracked: " + ", ".join(untracked[:8])
    ignored = g("status", "--porcelain", "--ignored=matching", "--untracked-files=normal").stdout
    bad_ign = [ln for ln in ignored.splitlines() if ln.startswith("!! ") and not check_output(ln[3:])]
    if bad_ign:
        return "ignored: " + ", ".join(bad_ign[:8])
    return ""


def tree_dirty(wt: Path, head: str) -> bool:
    """A check left the candidate different from the commit it was given: another HEAD, a tracked change, or
    an untracked file that is not ignored (a build discovers sources with find, so a stray .c file is built).
    `.boot-conf.lock` (created by `Cycle._check` itself for build-to-parity lock handoff) is allowed even in
    worktrees/fixtures whose `.gitignore` does not list it."""
    return bool(tree_dirty_detail(wt, head))


_EXPECTED_EXACT_OUTPUTS = frozenset({
    ".boot-conf.lock",
    ".build.lock",
    ".build_number",
    ".claude/state/suite-receipts.json",
    "compile_commands.json",
    "include/build_info.h",
    "src/boot/uefi/.uefi-cflags.stamp",
})


def check_output(path: str) -> bool:
    """An ignored path a check is expected to leave: the top-level build directory, a tool cache at
    the top, exact build/lock/receipt/generated files (`.boot-conf.lock`, `.build.lock`,
    `.build_number`, `.claude/state/suite-receipts.json`, `compile_commands.json`, `include/build_info.h`,
    `src/boot/uefi/.uefi-cflags.stamp`), git-ignored harness hook state (`.claude/state/*`,
    `.claude/overnight/*`), Python bytecode caches under `scripts/` or `.claude/`, or direct UEFI loader
    compiled outputs (`src/boot/uefi/*.o`, `*.d`, `*.so`), none of which any build searches for sources.
    Anything else ignored (src/kernel/build/x.c, stray .c/.h/.asm files, or __pycache__ under src/) is
    still rejected."""
    clean = path.strip('"').rstrip("/")
    if clean in _EXPECTED_EXACT_OUTPUTS:
        return True
    if clean in (".claude/state", ".claude/overnight") or clean.startswith((".claude/state/", ".claude/overnight/")):
        return True
    parts = clean.split("/")
    if parts[0] in ("scripts", ".claude") and "__pycache__" in parts:
        return True
    if clean.startswith("src/boot/uefi/") and "/" not in clean[len("src/boot/uefi/"):]:
        if clean.endswith((".o", ".d", ".so")):
            return True
    return parts[0] in ("build", ".pytest_cache", ".ruff_cache")


SHADOW_VERIFIER_REV = 2  # rev 2: unstamped shadow uses todo-plan.py --check --ignore-freshness for todo/ paths
COMPARE_CACHE_REV = 4    # rev 4: preserves counted verdicts when main moves on and excludes re-merge-undecidable landings
CORRECTION_SHADOW_COUNT = 3  # additional distinct shadow landings required after a disagreement is corrected
REPLAY_MAX_ATTEMPTS = 5  # suspend unchanged inconclusive replays after 5 attempts at the current verifier_rev

# -- integration-read judge helpers (batch fit check before landing)
INTEGRATION_READ_REASON_MAX = 300       # compact single-line reason passed to integrate-reject --reason
INTEGRATION_READ_RAW_REASON_MAX = 500   # max raw reason accepted from judge JSON
INTEGRATION_READ_EVIDENCE_MAX = 4000    # max evidence string accepted from judge JSON
INTEGRATION_READ_STANDARD_DIFFS = 1     # bounded diff excerpts per ordinary handoff
INTEGRATION_READ_DEEP_DIFFS = 3         # deeper diff excerpts per DEEP_PATHS handoff
_SPEC_REF_RE = re.compile(r"\b(?:docs/(?:specs|design)/[A-Za-z0-9._/\-]+\.(?:md|json))\b")
_SHARED_CONTRACT_EXACT = frozenset({
    "abi/generated/abi_contract.h",
    "user/include/abi_numbers.h",
    "scripts/gen-user-abi.py",
    "helio.conf",
    "todo/implementation-plan.md",
    "todo/imports.json",
    "docs/design/brand-contract.json",
    "docs/design/brand-requests.json",
    "docs/design/tokens.json",
    "scripts/lane_bus.py",
    "scripts/lanes.py",
    "scripts/mechanics.py",
})
_SHARED_CONTRACT_PREFIXES = (
    ".conclave/",
    "abi/",
    "include/kernel/",
    "include/boot/",
    "include/uapi/",
    "include/desktop/",
    "user/include/",
    "src/boot/boot_info",
)

INTEGRATION_READ_SCHEMA = {
    "type": "object",
    "properties": {
        "verdicts": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "handoff": {"type": "string"},
                    "verdict": {"type": "string", "enum": ["fit", "reject"]},
                    "category": {
                        "type": "string",
                        "enum": ["none", "conflict", "spec-drift", "out-of-scope", "shared-contract"],
                    },
                    "reason": {"type": "string"},
                    "evidence": {"type": "string"},
                },
                "required": ["handoff", "verdict", "category", "reason", "evidence"],
                "additionalProperties": False,
            },
        },
    },
    "required": ["verdicts"],
    "additionalProperties": False,
}


def is_shared_contract_path(path: str) -> bool:
    """True when PATH touches an orchestrator-only file, shared ABI, lane map, or plan track."""
    clean = path.strip()
    while clean.startswith("./"):
        clean = clean[2:]
    if not clean:
        return False
    if lanes.is_orchestrator_only(clean) or clean in _SHARED_CONTRACT_EXACT:
        return True
    if clean.startswith("todo/") and clean.endswith("-plan.md"):
        return True
    return any(clean.startswith(pref) for pref in _SHARED_CONTRACT_PREFIXES)


def _valid_bus_text(value: object, max_len: int) -> bool:
    """True when VALUE is a bounded UTF-8 string safe for JSON journals and subprocess argv (no NUL/surrogates)."""
    if not isinstance(value, str) or "\x00" in value or len(value) > max_len:
        return False
    try:
        value.encode("utf-8", "strict")
    except UnicodeEncodeError:
        return False
    return True


def compact_integration_reason(category: str, reason: str) -> str:
    """Bounded single-line reason safe for integrate-reject --reason (full evidence goes to the artifact)."""
    cleaned = re.sub(r"[\r\n\t\x00-\x1f\x7f]+", " ", reason).strip()
    cleaned = re.sub(r"\s+", " ", cleaned)
    prefix = f"[{category}] " if category and category != "none" else ""
    out = f"{prefix}{cleaned}".strip() or "integration-read rejected handoff"
    return out[:INTEGRATION_READ_REASON_MAX]


def validate_integration_read_answer(obj: dict, member_ids: set[str]) -> bool:
    """Strict accept() check for the integration-read judge: exact 1:1 coverage of MEMBER_IDS, safe UTF-8 strings,
    non-empty evidence on BOTH fit and reject, and compatible categories."""
    if not isinstance(obj, dict):
        return False
    verdicts = obj.get("verdicts")
    if not isinstance(verdicts, list) or len(verdicts) != len(member_ids):
        return False
    seen: set[str] = set()
    for item in verdicts:
        if not isinstance(item, dict):
            return False
        hid = item.get("handoff")
        verdict = item.get("verdict")
        category = item.get("category")
        reason = item.get("reason")
        evidence = item.get("evidence")
        if not isinstance(hid, str) or hid not in member_ids or hid in seen:
            return False
        seen.add(hid)
        if verdict not in ("fit", "reject"):
            return False
        if category not in ("none", "conflict", "spec-drift", "out-of-scope", "shared-contract"):
            return False
        if not _valid_bus_text(reason, INTEGRATION_READ_RAW_REASON_MAX):
            return False
        if not _valid_bus_text(evidence, INTEGRATION_READ_EVIDENCE_MAX):
            return False
        if not evidence.strip():
            return False
        if verdict == "fit":
            if category != "none":
                return False
        else:
            if category == "none" or not reason.strip():
                return False
    return seen == member_ids


def _extract_partial_lines(full_text: str, start: int, end: int, limit_chars: int = mechanics.EXCERPT_CHARS) -> str | None:
    """Return a strict proper subset of FULL_TEXT's lines within LIMIT_CHARS, or None if FULL_TEXT cannot be
    excerpted without transmitting the whole file."""
    full_lines = full_text.splitlines()
    if len(full_lines) < 3:
        return None
    s = max(0, start)
    e = min(len(full_lines), max(s + 1, end))
    if s == 0 and e >= len(full_lines):
        e = len(full_lines) - 1
    chosen = full_lines[s:e]
    while chosen and (chosen == full_lines or len("\n".join(chosen)) > limit_chars):
        chosen = chosen[:-1]
    if not chosen or chosen == full_lines:
        return None
    text = "\n".join(chosen)
    if not text.strip() or text.splitlines() == full_lines:
        return None
    return text


def _unquote_git_path(raw: str) -> str:
    """Unquote a C-quoted Git path (e.g. '"dir/my file.c"' or octal escapes) into its repo-relative path."""
    s = raw.strip()
    if len(s) >= 2 and s[0] == '"' and s[-1] == '"':
        inner = s[1:-1]
        buf = bytearray()
        i = 0
        esc = {"a": 7, "b": 8, "t": 9, "n": 10, "v": 11, "f": 12, "r": 13, '"': 34, "\\": 92}
        while i < len(inner):
            ch = inner[i]
            if ch == "\\" and i + 1 < len(inner):
                nxt = inner[i + 1]
                if nxt in esc:
                    buf.append(esc[nxt])
                    i += 2
                    continue
                if i + 3 < len(inner) and all("0" <= c <= "7" for c in inner[i + 1:i + 4]):
                    buf.append(int(inner[i + 1:i + 4], 8))
                    i += 4
                    continue
            buf.extend(ch.encode("utf-8", errors="surrogateescape"))
            i += 1
        return buf.decode("utf-8", errors="surrogateescape")
    return s


def _parse_diff_git_path(header_line: str) -> str:
    """Extract the b/ path from a `diff --git ...` header, handling C-quoted paths with spaces/escapes."""
    rest = header_line[len("diff --git "):]
    if rest.startswith('"'):
        # Quoted a-path followed by space and b-path
        i = 1
        while i < len(rest):
            if rest[i] == "\\" and i + 1 < len(rest):
                i += 2
                continue
            if rest[i] == '"':
                break
            i += 1
        b_raw = rest[i + 1:].strip()
        b_path = _unquote_git_path(b_raw)
        return b_path[2:] if b_path.startswith("b/") else b_path
    parts = rest.split(" b/", 1)
    if len(parts) == 2:
        b_path = _unquote_git_path(parts[1])
        return b_path[2:] if b_path.startswith("b/") else b_path
    return ""


def _slice_has_change(text: str) -> bool:
    """True when TEXT contains at least one substantive added or removed diff line (not just headers/context)."""
    return any(
        (ln.startswith("+") and not ln.startswith("+++"))
        or (ln.startswith("-") and not ln.startswith("---"))
        for ln in text.split("\n")
    )


def _split_diff_block_into_slices(header_line: str, body_lines: list[str], limit_chars: int) -> list[str]:
    """Split a large single-file diff block into bounded hunk slices (<= LIMIT_CHARS each) so deep reads
    never discard later hunks in a single large kernel/boot file. If long leading context lines would push
    every changed (+/-) line out of slice 0, prioritize hunk headers and changed lines for slice 0."""
    full_block = "\n".join([header_line] + body_lines)
    if len(full_block) <= limit_chars:
        return [full_block]
    slices: list[str] = []
    cur = header_line
    for ln in body_lines:
        piece = ln[:max(1, limit_chars - len(header_line) - 2)]
        if len(cur) + 1 + len(piece) > limit_chars:
            if cur != header_line:
                slices.append(cur)
                cur = f"{header_line}\n{piece}"
            else:
                slices.append(f"{header_line}\n{piece}"[:limit_chars])
                cur = header_line
        else:
            cur = f"{cur}\n{piece}"
    if cur != header_line:
        slices.append(cur)
    if slices and not _slice_has_change(slices[0]):
        compact_lines = [
            ln for ln in body_lines
            if ln.startswith("@@ ")
            or (ln.startswith("+") and not ln.startswith("+++"))
            or (ln.startswith("-") and not ln.startswith("---"))
        ]
        if compact_lines:
            first = header_line
            for ln in compact_lines:
                piece = ln[:max(1, limit_chars - len(header_line) - 2)]
                if len(first) + 1 + len(piece) > limit_chars:
                    break
                first = f"{first}\n{piece}"
            if _slice_has_change(first):
                slices = [first] + slices
    return slices


def _lf_lines(text: str) -> list[str]:
    """Split TEXT strictly on physical LF boundaries (never Python's splitlines(), which splits on \\x0c,
    \\u2028, \\u2029 and would let control/Unicode line separators evade Git patch whole-file checks)."""
    if not text:
        return []
    if text.endswith("\n"):
        text = text[:-1]
    return [ln[:-1] if ln.endswith("\r") else ln for ln in text.split("\n")]


def _bounded_diff_excerpts(
    source_prefix: str,
    diff_text: str,
    old_blobs: dict[str, str | None],
    new_blobs: dict[str, str | None],
    max_excerpts: int,
    limit_chars: int = mechanics.EXCERPT_CHARS,
    omitted_out: list[str] | None = None,
) -> list[dict]:
    """Split a unified diff by file, prioritizing DEEP_PATHS and shared-contract paths. Enforces the whole-file
    restriction against BOTH sides using physical LF line boundaries (including context lines, deletions, quoted
    paths, form feeds / Unicode separators, and unreadable blobs) and allocates multiple bounded slices across
    large files when MAX_EXCERPTS allows."""
    if not diff_text.strip() or max_excerpts <= 0:
        return []
    blocks: list[tuple[int, str, str, list[str]]] = []
    cur_path = ""
    cur_header = ""
    cur_body: list[str] = []

    def _flush() -> None:
        if not cur_header:
            return
        old_shown: list[str] = []
        new_shown: list[str] = []
        in_hunk = False
        is_binary = False
        malformed_hunk = False
        for ln in cur_body:
            if ln.startswith("Binary files ") or ln == "GIT binary patch":
                is_binary = True
                break
            if ln.startswith("@@ "):
                in_hunk = True
                continue
            if not in_hunk:
                continue
            if ln.startswith("+"):
                new_shown.append(ln[1:])
            elif ln.startswith("-"):
                old_shown.append(ln[1:])
            elif ln.startswith(" "):
                old_shown.append(ln[1:])
                new_shown.append(ln[1:])
            elif ln.startswith("\\ "):
                continue
            else:
                malformed_hunk = True
        omit_reason = ""
        if is_binary:
            omit_reason = f"(binary file diff omitted for {cur_path})"
        elif malformed_hunk:
            omit_reason = f"(omitted malformed hunk body for {cur_path})"
        elif old_shown or new_shown:
            old_blob = old_blobs.get(cur_path)
            new_blob = new_blobs.get(cur_path)
            # Fail closed: if a shown side's pinned blob is unavailable, or the hunk covers the whole side
            # (context + removed == old file, or context + added == new file), omit the body!
            if old_shown:
                if old_blob is None:
                    omit_reason = f"(omitted diff for {cur_path}: old blob unavailable for whole-file check)"
                else:
                    old_norm = _lf_lines(old_blob)
                    if not old_norm or len(old_shown) >= len(old_norm) or old_shown == old_norm:
                        omit_reason = f"(omitted complete-file diff for {cur_path}: {len(old_norm)} old lines)"
            if not omit_reason and new_shown:
                if new_blob is None:
                    omit_reason = f"(omitted diff for {cur_path}: new blob unavailable for whole-file check)"
                else:
                    new_norm = _lf_lines(new_blob)
                    if not new_norm or len(new_shown) >= len(new_norm) or new_shown == new_norm:
                        omit_reason = f"(omitted complete-file diff for {cur_path}: {len(new_norm)} new lines)"
        if omit_reason:
            hunks = [ln for ln in cur_body if ln.startswith("@@ ")]
            kept_body = hunks + [omit_reason]
        else:
            kept_body = list(cur_body)
        prio = 0 if verify_tier.is_deep(cur_path) else (1 if is_shared_contract_path(cur_path) else 2)
        blocks.append((prio, cur_path, cur_header, kept_body, bool(omit_reason)))

    for ln in _lf_lines(diff_text):
        if ln.startswith("diff --git "):
            _flush()
            cur_header = ln
            cur_path = _parse_diff_git_path(ln)
            cur_body = []
        elif cur_header:
            cur_body.append(ln)
    _flush()
    blocks.sort(key=lambda item: (item[0], item[1]))

    # Round-robin slice allocation: emit the first slice of EVERY prioritized file before spending remaining
    # excerpt slots on continuation slices of an earlier large file, so a large header never crowds out a
    # later shared contract (e.g. include/kernel/smp.h). Track which files received substantive (non-omitted)
    # first-slice coverage so callers know if any essential contract path lacked substantive evidence.
    per_file_slices = [
        (path, was_omitted, _split_diff_block_into_slices(header, body_lines, limit_chars))
        for _prio, path, header, body_lines, was_omitted in blocks
    ]
    ordered_pieces: list[tuple[str, bool, int, str]] = []
    max_depth = max((len(s) for _, _, s in per_file_slices), default=0)
    for depth in range(max_depth):
        for path, was_omitted, slices in per_file_slices:
            if depth < len(slices):
                ordered_pieces.append((path, was_omitted, depth, slices[depth]))

    out: list[dict] = []
    covered_paths: set[str] = set()
    chunk = ""
    chunk_paths: set[str] = set()
    for path, was_omitted, depth, piece in ordered_pieces:
        has_substantive = (not was_omitted) and _slice_has_change(piece)
        if chunk and len(chunk) + 1 + len(piece) > limit_chars:
            out.append(mechanics.excerpt(f"{source_prefix}:{len(out) + 1}", chunk, limit=limit_chars))
            covered_paths.update(chunk_paths)
            if len(out) >= max_excerpts:
                chunk = ""
                chunk_paths = set()
                break
            chunk = piece
            chunk_paths = {path} if has_substantive else set()
        else:
            chunk = f"{chunk}\n{piece}" if chunk else piece
            if has_substantive:
                chunk_paths.add(path)
    if chunk and len(out) < max_excerpts:
        out.append(mechanics.excerpt(f"{source_prefix}:{len(out) + 1}", chunk, limit=limit_chars))
        covered_paths.update(chunk_paths)
    if omitted_out is not None:
        for _prio, path, _header, _body_lines, was_omitted in blocks:
            if path and (was_omitted or path not in covered_paths) and path not in omitted_out:
                omitted_out.append(path)
    return out


def build_integration_read_question(members: list[dict], deep_ids: set[str]) -> str:
    """Build the single per-batch integration-read prompt (fit vs reject, never a section review)."""
    ids = ", ".join(sorted(str(h["id"]) for h in members))
    deep_note = (
        f" Kernel/boot DEEP_PATHS handoffs requiring deeper ABI, locking, header, and contract inspection: "
        f"{', '.join(sorted(deep_ids))}."
        if deep_ids
        else ""
    )
    return (
        f"Integration read for a batch of {len(members)} handoff(s) ({ids}) that already passed mechanical checks. "
        "This is an integration fit check, not a code review. For each handoff, return verdict 'fit' or 'reject' "
        "with concrete evidence checking only: (1) semantic conflicts with other handoffs in this batch or recent "
        "changes on main, (2) drift from a cited design spec, (3) scope outside the claimed section/lease, and "
        "(4) unauthorized changes to shared contracts (ABI, lane map, plan tracks, orchestrator-only files)."
        f"{deep_note} Return one entry per handoff ID."
    )


class Cycle:
    """One shadow cycle over the ready handoffs. `runner` runs one check argv (verify_tier._run_group in
    production); `sandbox` is the bwrap prefix, None to run nothing (every check inconclusive), or "auto" to
    build it once the worktree exists."""

    def __init__(self, repo: Path, wt: Path, state: Path, sandbox: list[str] | str | None, runner=None,
                 budget: float = verify_tier.DEFAULT_BUDGET):
        self.repo, self.wt, self.state = repo.resolve(), wt, state
        self.sandbox, self.budget = sandbox, budget
        self.pick_classes: dict[str, dict] = {}   # per member: the tip it was last classed on and each pick's outcome
        self.runner = runner or verify_tier._run_group
        self.hooks = state / "hooks"
        self.base = ""
        self._base_runs: dict[tuple, dict] = {}
        self._records: list[dict] | None = None
        self._last: tuple[tuple, dict] | None = None     # the member ids of the last check and its result

    # -- the record
    def _ledger(self) -> list[dict]:
        """The ledger, read and validated once per cycle under the lock (this process is its only writer); a
        damaged one refuses the cycle before any candidate work."""
        if self._records is None:
            records, bad = read_ledger(self.state)
            if bad:
                raise Refused(f"the shadow ledger {self.state / LEDGER} is damaged; it needs a person, not a cycle")
            self._records = records
        return self._records

    def observations(self) -> list[dict]:
        return list(self._ledger())

    def _build_obs(self, handoff: dict, verdict: str, reason: str, members: list[dict], **extra) -> dict:
        sup = getattr(self, "_replay_supersedes", None)
        if sup is not None and "supersedes" not in extra:
            extra["supersedes"] = sup
        if getattr(self, "_in_replay", False) and "replay" not in extra:
            extra["replay"] = True
        return {"at": time.time(), "handoff": handoff["id"], "head_sha": handoff.get("head_sha"),
                "todo": handoff.get("todo_file"), "section": handoff.get("section"), "base": self.base,
                "members": [m["id"] for m in members],
                "member_heads": {m["id"]: m.get("head_sha") for m in members},
                "solo": len(members) == 1, "verdict": verdict,
                "reason": reason, "verifier_rev": SHADOW_VERIFIER_REV, **extra}

    def record(self, handoff: dict, verdict: str, reason: str, members: list[dict], **extra) -> None:
        obs = self._build_obs(handoff, verdict, reason, members, **extra)
        records = self._ledger()               # a damaged ledger refuses here: an append would reseal it
        write_ledger(self.state, records + [obs])
        records.append(obs)
        log(self.state, f"{handoff['id']} {verdict} ({reason}) on {self.base[:12]} with {obs['members']}")

    def record_many(self, items: list[tuple[dict, str, str, list[dict], dict]]) -> None:
        """Persist multiple observations in one atomic write_ledger() call so a multi-member
        correction batch never lands half-written if interrupted."""
        if not items:
            return
        new_obs = [self._build_obs(h, v, r, m, **ex) for h, v, r, m, ex in items]
        records = self._ledger()
        write_ledger(self.state, records + new_obs)
        records.extend(new_obs)
        for obs in new_obs:
            log(self.state, f"{obs['handoff']} {obs['verdict']} ({obs['reason']}) "
                            f"on {self.base[:12]} with {obs['members']}")

    # -- assembling and checking a candidate
    def assemble(self, members: list[dict]) -> tuple[list[dict], list[dict]]:
        reset(self.repo, self.wt, self.base)
        applied, conflicts = [], []
        for h in members:
            (applied if pick(self.wt, h, self.hooks) else conflicts).append(h)
        return applied, conflicts

    def paths(self, members: list[dict]) -> list[str]:
        out: dict[str, None] = {}
        for h in members:
            diff = git(self.wt, "diff", "--no-renames", "--name-only", "-z", h["base_sha"], h["head_sha"],
                       timeout=PATHS_SECS).stdout
            for p in verify_tier._nul_paths(diff):     # through git(), so the candidate clock bounds it
                out[p] = None
        return list(out)

    def manifest(self) -> str | None:
        """The candidate's control-plane manifest, read as data from its commit (no candidate script runs)."""
        r = git(self.wt, "show", f"HEAD:{MANIFEST}", check=False)
        return r.stdout if r.returncode == 0 else None

    def plan(self, paths: list[str], paths_file: str = "<changed-paths file>") -> list[dict]:
        text = self.manifest()
        checks = verify_tier.checks(verify_tier.classify(paths), paths, self.wt, paths_file=paths_file,
                                    control_plane=lambda ps: verify_tier.manifest_match(ps, text))
        # Shadow cycles assemble unstamped worker handoffs without running todo-plan.py --sync
        # (which Live._stamp() runs before Live checks its stamped candidate). Run the host's
        # semantic planner against the candidate root (`--repo-root . --check --ignore-freshness`)
        # so historical pre-fix bases also get full semantic validation without freshness false fails.
        if not isinstance(self, Live) and any((verify_tier.canonical(p) or "").startswith("todo/") for p in paths):
            host_planner = (self.repo / "scripts" / "todo-plan.py").resolve()
            planner_path = str(host_planner) if host_planner.exists() else "scripts/todo-plan.py"
            plan_cmd = ["python3", planner_path, "--repo-root", ".", "--check", "--ignore-freshness"]
            checks = [
                {**c, "cmd": plan_cmd,
                 "argv": ["bash", "scripts/overnight/run-artifact.sh", "verify-plan", "--", *plan_cmd]}
                if c["label"] == "plan" else c
                for c in checks
            ]
        return checks

    def escalation_labels(self, paths: list[str]) -> set[str]:
        """The check labels only the unknown-path escalation added on this candidate (its manifest, as data)."""
        known = [p for p in paths if is_known(p)]
        if len(known) == len(paths):
            return set()
        return {c["label"] for c in self.plan(paths)} - {c["label"] for c in self.plan(known)}

    def check(self, members: list[dict], plan_paths: list[str] | None = None, plan: list[dict] | None = None,
              assembled: bool = False, deadline: float | None = None) -> dict:
        """Assemble B plus `members` and run their tier: {status: green|red|inconclusive, label, artifact, check}.
        `plan_paths` and `plan` replace the members' paths and the checks planned from them (the base run of a
        suspect's own failing check); `assembled` says the worktree already holds exactly B plus `members`, built
        under `deadline`. One budget covers the whole candidate, assembly and the final tree inspection included."""
        if deadline is None:
            deadline = time.monotonic() + self.budget
        try:
            with candidate_clock(deadline):
                r = self._check(members, plan_paths, plan, assembled, deadline)
        except subprocess.TimeoutExpired:
            r = {"status": "inconclusive", "label": None, "why": "the check budget ran out"}
        self._last = (tuple(m["id"] for m in members), r) if plan is None and plan_paths is None else None
        return r

    def _check(self, members, plan_paths, plan, assembled, deadline) -> dict:
        expired = {"status": "inconclusive", "label": None, "why": "the check budget ran out"}
        if not assembled:
            try:
                applied, conflicts = self.assemble(members)
            except PickError as exc:
                return {"status": "inconclusive", "label": None, "why": str(exc)}
            if conflicts:
                return {"status": "inconclusive", "label": None, "why": "a member no longer picks cleanly"}
        if self.sandbox is None:
            return {"status": "inconclusive", "label": None, "why": "no bwrap: checks never run unsandboxed"}
        paths = self.paths(members) if plan_paths is None else list(plan_paths)
        head = git(self.wt, "rev-parse", "HEAD").stdout.strip()
        paths_file = self.state / "changed-paths.txt"
        paths_file.write_text("".join(p + "\n" for p in paths), encoding="utf-8")
        if plan is None:
            plan = self.plan(paths, str(paths_file))
        prefix = check_env() + self.sandbox
        handoff = verify_tier._has_build_to_parity(plan)
        built_under_lock = False
        with contextlib.ExitStack() as lock_stack:
            lock_fd = None
            for c in plan:
                left = deadline - time.monotonic()
                if left <= 0:
                    return dict(expired, label=c["label"])
                label = c["label"]
                if handoff and label == "build" and lock_fd is None:
                    lock_fd = lock_stack.enter_context(
                        verify_tier.boot_conf_lock(self.wt, timeout=min(30.0, left)),
                    )
                    # Recalculate remaining time after waiting for the lock so a contended lock
                    # never grants spent time again to the build leg.
                    left = deadline - time.monotonic()
                    if left <= 0:
                        return dict(expired, label=label)
                base_argv = c["argv"]
                if label == "ci-parity" and built_under_lock and lock_fd is not None:
                    base_argv = verify_tier.with_kept_disk(base_argv)
                # Inject BOOT_CONF_LOCK_HELD=1 inside the sanitized command (after check_env()'s `env -i`)
                # for the two lock-owning legs only, so `env -i` never strips the marker.
                if lock_fd is not None and label in ("build", "ci-parity"):
                    wrapped = dict(c, argv=prefix + ["env", "BOOT_CONF_LOCK_HELD=1"] + base_argv)
                    ok, results = verify_tier.run_checks(
                        [wrapped], root=self.wt, runner=self.runner, budget=left, lock_fd=lock_fd,
                    )
                else:
                    wrapped = dict(c, argv=prefix + base_argv)
                    ok, results = verify_tier.run_checks(
                        [wrapped], root=self.wt, runner=self.runner, budget=left,
                    )
                res = results[-1] if results else {}
                if tree_dirty(self.wt, head):
                    dirty_why = _restore_and_check_dirty(self.wt, head)
                    if dirty_why:
                        log(self.state, f"check {label} changed the candidate: {dirty_why}")
                        return {"status": "inconclusive", "label": label, "why": "the check changed the candidate"}
                if time.monotonic() > deadline:
                    return dict(expired, label=label)
                if not ok:
                    if res.get("envelope") is None:   # a timeout or an unreadable verdict proves nothing
                        return {"status": "inconclusive", "label": label, "why": res.get("problem")}
                    art = (res.get("envelope") or {}).get("artifact") or (res.get("envelope") or {}).get("log")
                    return {"status": "red", "label": label, "artifact": art, "paths": paths, "check": c}
                if label == "build" and lock_fd is not None:
                    built_under_lock = True
                if handoff and label == "ci-parity" and lock_fd is not None:
                    lock_stack.close()
                    lock_fd = None
        return {"status": "green", "label": None, "paths": paths}

    def base_run(self, entry: dict, paths: list[str]) -> dict:
        """B alone through the very check the suspect failed (its entry, not B's own plan), once per base and
        inputs."""
        reads_paths = any(str(self.state / "changed-paths.txt") in str(a) for a in entry["argv"])
        key = (self.base, tuple(entry["argv"]), tuple(paths) if reads_paths else ())
        if key not in self._base_runs:
            self._base_runs[key] = self.check([], plan_paths=paths, plan=[entry])
        return self._base_runs[key]

    # -- the cycle
    def picks(self, ready: list[dict]) -> list[dict]:
        done = {o["handoff"] for o in self.observations() if o.get("base") == self.base
                and o.get("verdict") in CONCLUSIVE}
        fresh = [h for h in ready if h["id"] not in done]
        fresh.sort(key=lambda h: float(h.get("created_at") or 0))
        return fresh[:BATCH_MAX]

    def run(self, ready: list[dict]) -> list[dict]:
        self.base = fetch_base(self.repo, self.wt)
        ensure_worktree(self.repo, self.wt, self.base)
        if self.sandbox == "auto":
            self.sandbox = sandbox_argv(self.repo, self.wt, state=self.state)
            if self.sandbox is None:
                log(self.state, "no bwrap: every check is inconclusive")
        self.hooks.mkdir(parents=True, exist_ok=True)
        batch = self.picks(ready)
        if not batch:
            reset(self.repo, self.wt, self.base)       # an interrupted cycle's candidate never stays checked out
            log(self.state, f"nothing to do on {self.base[:12]}")
            return []
        start = len(self.observations())
        deadline = time.monotonic() + self.budget      # the first candidate's budget includes its assembly
        spent = "the check budget ran out"
        try:
            with candidate_clock(deadline):
                applied, conflicts = self.assemble(batch)
        except (PickError, subprocess.TimeoutExpired) as exc:
            for h in batch:
                self.record(h, "inconclusive", spent if isinstance(exc, subprocess.TimeoutExpired) else str(exc),
                            batch)
            reset(self.repo, self.wt, self.base)       # bounded recovery: each git call has its own limit
            return self.observations()[start:]
        for h in conflicts:                            # conclusive only if it conflicts on B alone
            try:
                with candidate_clock(time.monotonic() + self.budget):
                    alone = self.assemble([h])[1]
            except (PickError, subprocess.TimeoutExpired) as exc:
                why = spent if isinstance(exc, subprocess.TimeoutExpired) else str(exc)
                self.record(h, "inconclusive", why, [h])
                continue
            if alone:
                self.record(h, "reject", "conflict", [h])
            else:
                self.record(h, "interaction", "conflicts only with an earlier pick", batch)
        remaining, fresh = applied, not conflicts       # no conflict probe replaced the assembled batch
        while remaining:
            cand_deadline = deadline if fresh else time.monotonic() + self.budget
            r = self.check(remaining, assembled=fresh, deadline=cand_deadline)
            fresh = False
            if r["status"] == "green":
                read_verdicts: dict[str, dict] = {}
                self._integration_read(
                    remaining,
                    deadline=cand_deadline,
                    report_only=True,
                    verdicts_out=read_verdicts,
                )
                tier = verify_tier.classify(r["paths"])
                batch_items: list[tuple[dict, str, str, list[dict], dict]] = []
                for h in remaining:
                    extra: dict = {"tier": tier}
                    if h["id"] in read_verdicts:
                        extra["integration_read"] = read_verdicts[h["id"]]
                    batch_items.append((h, "land", "checks green", remaining, extra))
                self.record_many(batch_items)
                break
            if r["status"] == "inconclusive":
                self.record_many([(h, "inconclusive", r.get("why") or "", remaining, {"label": r.get("label")})
                                  for h in remaining])
                break
            suspect, stop = self._first_failing(remaining, r)
            if stop:
                self.record_many([(h, "inconclusive", stop, remaining, {}) for h in remaining])
                break
            remaining = [h for h in remaining if h["id"] != suspect["id"]]
        reset(self.repo, self.wt, self.base)
        return self.observations()[start:]

    def replay_on_base(
        self,
        h: dict,
        decision_base: str,
        *,
        force_reeval: bool = False,
        supersedes: float | None = None,
        require_read: bool = False,
        batch_members: list[dict] | None = None,
    ) -> list[dict]:
        """Replay one terminal handoff (or its original ordered batch when `batch_members` is given)
        on the exact immutable base SHA `main` decided on, recovering shadow evidence when
        `origin/main` moved between shadow observation and `main`'s `integrate-begin`, or
        re-evaluating a historical pre-fix `plan` or `integration-read` failure under the updated
        verifier policy (`force_reeval=True`) while preserving the original ledger entry."""
        records = self._ledger()
        start = len(records)
        prev_in_replay = getattr(self, "_in_replay", False)
        prev_sup = getattr(self, "_replay_supersedes", None)
        self._in_replay = True
        self._replay_supersedes = supersedes
        try:
            target_members = list(batch_members) if batch_members else [h]
            if not any(m.get("id") == h["id"] for m in target_members):
                target_members = [h]
            try:
                check_commit = git(self.repo, "rev-parse", "--verify", f"{decision_base}^{{commit}}", check=False)
            except subprocess.TimeoutExpired:
                self.base = str(decision_base)
                self.record(h, "inconclusive", "decision base lookup timed out", target_members)
                return [dict(o) for o in self._ledger()[start:]]
            if check_commit.returncode != 0:
                self.base = str(decision_base)
                self.record(h, "inconclusive", "decision base commit not found", target_members)
                return [dict(o) for o in self._ledger()[start:]]
            base_oid = check_commit.stdout.strip()
            if not force_reeval and any(
                o.get("handoff") == h["id"]
                and o.get("base") == base_oid
                and o.get("verdict") in CONCLUSIVE
                for o in records
            ):
                return []
            self.base = base_oid
            ensure_worktree(self.repo, self.wt, self.base)
            if self.sandbox == "auto":
                self.sandbox = sandbox_argv(self.repo, self.wt, state=self.state)
                if self.sandbox is None:
                    log(self.state, "no bwrap: every check is inconclusive")
            self.hooks.mkdir(parents=True, exist_ok=True)
            deadline = time.monotonic() + self.budget
            spent = "the check budget ran out"
            try:
                with candidate_clock(deadline):
                    applied, conflicts = self.assemble(target_members)
            except (PickError, subprocess.TimeoutExpired) as exc:
                self.record(h, "inconclusive", spent if isinstance(exc, subprocess.TimeoutExpired) else str(exc),
                            target_members)
                reset(self.repo, self.wt, self.base)
                return [dict(o) for o in self._ledger()[start:]]
            if any(c.get("id") == h["id"] for c in conflicts):
                self.record(h, "reject", "conflict", target_members)
                reset(self.repo, self.wt, self.base)
                return [dict(o) for o in self._ledger()[start:]]
            if conflicts or len(applied) != len(target_members):
                self.record(h, "inconclusive", "original batch sibling conflicted during replay", target_members)
                reset(self.repo, self.wt, self.base)
                return [dict(o) for o in self._ledger()[start:]]
            r = self.check(applied, assembled=True, deadline=deadline)
            if r["status"] == "green":
                read_verdicts: dict[str, dict] = {}
                self._integration_read(applied, deadline=deadline, report_only=True, verdicts_out=read_verdicts)
                if require_read and any(m["id"] not in read_verdicts for m in applied):
                    self.record(h, "inconclusive", "correction integration-read unavailable", applied,
                                label="integration-read")
                else:
                    tier = verify_tier.classify(r["paths"])
                    # Persist every member's verdict from a reconstructed batch together in ONE atomic
                    # write_ledger() call so an interruption cannot leave hA=fit without hB=reject.
                    to_record = applied if len(applied) > 1 else [h]
                    batch_items: list[tuple[dict, str, str, list[dict], dict]] = []
                    for m in to_record:
                        extra: dict = {"tier": tier}
                        if m["id"] in read_verdicts:
                            extra["integration_read"] = read_verdicts[m["id"]]
                        batch_items.append((m, "land", "checks green", applied, extra))
                    self.record_many(batch_items)
            elif r["status"] == "inconclusive":
                self.record(h, "inconclusive", r.get("why") or "", applied, label=r.get("label"))
            else:
                _suspect, stop = self._first_failing(applied, r)
                if stop:
                    self.record(h, "inconclusive", stop, applied)
                elif require_read:
                    self.record(
                        h,
                        "inconclusive",
                        "correction batch failed mechanical verification before integration-read",
                        applied,
                        label=r.get("label"),
                    )
            reset(self.repo, self.wt, self.base)
            return [dict(o) for o in self._ledger()[start:]]
        finally:
            self._in_replay = prev_in_replay
            self._replay_supersedes = prev_sup

    def _culprit_evidence(self, members: list[dict], red: dict) -> list[dict]:
        """Bounded excerpts for the culprit judge: failing check tail plus per-handoff diffstats.
        Never sends a whole repo file (mechanics.excerpt enforces per-excerpt size)."""
        want = str(red.get("label") or "check")
        ev: list[dict] = []
        art = red.get("artifact")
        if art:
            p = Path(str(art))
            flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0)
            try:
                fd = os.open(p, flags)
                try:
                    st = os.fstat(fd)
                    if stat.S_ISREG(st.st_mode):
                        want_bytes = mechanics.EXCERPT_CHARS * 4
                        if st.st_size > want_bytes:
                            os.lseek(fd, st.st_size - want_bytes, os.SEEK_SET)
                        chunks = []
                        left = want_bytes
                        while left > 0:
                            buf = os.read(fd, min(8192, left))
                            if not buf:
                                break
                            chunks.append(buf)
                            left -= len(buf)
                        tail = b"".join(chunks).decode("utf-8", errors="replace")[-mechanics.EXCERPT_CHARS:]
                        if tail.strip():
                            ev.append(mechanics.excerpt(f"failing-check:{want}", tail))
                finally:
                    os.close(fd)
            except OSError:
                pass
        for h in members:
            hid = str(h.get("id") or "")
            todo = str(h.get("todo_file") or "")
            sec = h.get("section")
            header = f"handoff {hid} ({todo} section {sec})\n"
            stat_text = ""
            bsha, hsha = h.get("base_sha"), h.get("head_sha")
            if bsha and hsha:
                try:
                    r = git(self.wt, "diff", "--stat", "--no-renames", str(bsha), str(hsha),
                            check=False, timeout=min(30, GIT_SECS))
                    if r.returncode == 0:
                        stat_text = r.stdout
                except (subprocess.SubprocessError, OSError):
                    stat_text = ""
            body = (header + stat_text).strip()
            if body:
                ev.append(mechanics.excerpt(f"handoff:{hid}", body[:mechanics.EXCERPT_CHARS]))
        return ev[:mechanics.MAX_EXCERPTS]

    def _ask_culprit(self, members: list[dict], red: dict) -> dict | None:
        """Ask the judge (culprit use, claude-opus-5-5 at medium effort) which handoff in MEMBERS broke RED.
        Returns the named member dict only when the judge answers, the schema validates, and mechanics.decide()
        approves acting (otherwise None so the caller falls back to halving)."""
        if len(members) < 2:
            return None
        by_id = {str(h["id"]): h for h in members}
        want = str(red.get("label") or "check")
        schema = {
            "type": "object",
            "properties": {
                "culprit": {"type": ["string", "null"]},
                "reason": {"type": "string"},
            },
            "required": ["culprit", "reason"],
            "additionalProperties": False,
        }
        question = (
            f"A batch of {len(members)} handoffs failed the '{want}' check. "
            f"Candidate handoff IDs: {', '.join(sorted(by_id))}. "
            "Name the single handoff ID most likely responsible for the failure, or null if unclear or an interaction."
        )
        evidence = self._culprit_evidence(members, red)
        if not evidence:
            return None
        answer = mechanics.ask(
            "culprit",
            question,
            evidence,
            schema,
            root=self.repo,
            accept=lambda obj: obj.get("culprit") is None or str(obj.get("culprit")) in by_id,
        )
        if answer is None:
            return None
        named = answer.get("culprit")
        action = f"verify:{named}" if named else "halve"
        acted = mechanics.decide(
            "culprit",
            action,
            detail=f"check={want} batch={len(members)} reason={str(answer.get('reason') or '')[:120]}",
            root=self.repo,
            answer=answer,
        )
        if not acted or not named or str(named) not in by_id:
            return None
        return by_id[str(named)]

    def _rem_timeout(self, deadline: float | None, cap: float = 30.0) -> float:
        """Remaining seconds before DEADLINE (capped at CAP); raises TimeoutExpired if already spent."""
        if deadline is None:
            return cap
        left = deadline - time.monotonic()
        if left <= 0:
            raise subprocess.TimeoutExpired(["integration-read"], 0)
        return min(cap, left)

    def _git_show_text(self, rev: str, path: str, deadline: float | None, max_bytes: int = 512 * 1024) -> str | None:
        """Read a bounded textual blob at pinned REV:PATH within DEADLINE using byte-oriented reads; returns
        None for absent, binary (NUL byte or non-UTF-8), or oversized blobs without disabling the batch read."""
        t = self._rem_timeout(deadline, 15.0)
        res = subprocess.run(
            ["git", "-C", str(self.wt), "cat-file", "-s", f"{rev}:{path}"],
            capture_output=True, timeout=t,
        )
        if res.returncode != 0:
            return None
        try:
            size = int(res.stdout.strip())
        except ValueError:
            return None
        if size <= 0 or size > max_bytes:
            return None
        t = self._rem_timeout(deadline, 15.0)
        res = subprocess.run(
            ["git", "-C", str(self.wt), "show", f"{rev}:{path}"],
            capture_output=True, timeout=t,
        )
        if res.returncode != 0 or not res.stdout:
            return None
        raw = res.stdout
        if b"\x00" in raw[:8192]:
            return None
        try:
            return raw.decode("utf-8", errors="strict")
        except UnicodeDecodeError:
            return None

    def _git_read_required(self, *args: str, deadline: float | None, cap: float = 20.0) -> str:
        """Run a required read-only git command in self.wt within DEADLINE; raise ReadError on non-zero exit."""
        t = self._rem_timeout(deadline, cap)
        res = subprocess.run(["git", "-C", str(self.wt), *args], capture_output=True, timeout=t)
        if res.returncode != 0:
            err = res.stderr.decode("utf-8", errors="replace").strip()[-200:]
            raise lane_bus.ReadError(f"git {args[0]} failed (rc={res.returncode}): {err}")
        return res.stdout.decode("utf-8", errors="replace")

    def _git_read_bounded_diff(
        self, *args: str, deadline: float | None, cap: float = 20.0, max_bytes: int = 2 * 1024 * 1024,
    ) -> str | None:
        """Stream a git diff up to MAX_BYTES within DEADLINE using non-blocking selectors draining both stdout
        and stderr concurrently (preventing pipe-full deadlock and stalled-child hangs). Kills and reaps the
        process group immediately on timeout or byte overflow."""
        import selectors

        t = self._rem_timeout(deadline, cap)
        end = time.monotonic() + t
        proc = subprocess.Popen(
            ["git", "-C", str(self.wt), *args],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            start_new_session=True,  # LIFECYCLE-WAIVER: one git diff call, killed whole-group on cap/timeout
        )
        chunks: list[bytes] = []
        err_tail = bytearray()
        total = 0
        sel = selectors.DefaultSelector()
        try:
            assert proc.stdout is not None and proc.stderr is not None
            os.set_blocking(proc.stdout.fileno(), False)
            os.set_blocking(proc.stderr.fileno(), False)
            sel.register(proc.stdout, selectors.EVENT_READ, "out")
            sel.register(proc.stderr, selectors.EVENT_READ, "err")
            while sel.get_map():
                rem = end - time.monotonic()
                if rem <= 0.0:
                    raise subprocess.TimeoutExpired(["git", *args], t)
                events = sel.select(timeout=min(0.25, rem))
                if not events and time.monotonic() >= end:
                    raise subprocess.TimeoutExpired(["git", *args], t)
                for key, _mask in events:
                    try:
                        data = os.read(key.fd, 65536)
                    except BlockingIOError:
                        continue
                    if not data:
                        sel.unregister(key.fileobj)
                        continue
                    if key.data == "out":
                        total += len(data)
                        if total > max_bytes:
                            with contextlib.suppress(ProcessLookupError):
                                os.killpg(proc.pid, signal.SIGKILL)
                            proc.wait(timeout=2.0)
                            return None
                        chunks.append(data)
                    else:
                        if len(err_tail) < 16384:
                            err_tail.extend(data[:16384 - len(err_tail)])
            rem = max(0.05, end - time.monotonic())
            proc.wait(timeout=rem)
        except BaseException:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            with contextlib.suppress(subprocess.SubprocessError, OSError):
                proc.wait(timeout=2.0)
            raise
        finally:
            sel.close()
            if proc.stdout is not None:
                proc.stdout.close()
            if proc.stderr is not None:
                proc.stderr.close()
        if proc.returncode != 0:
            err_s = err_tail.decode("utf-8", errors="replace").strip()[-200:]
            raise lane_bus.ReadError(f"git {args[0]} failed (rc={proc.returncode}): {err_s}")
        return b"".join(chunks).decode("utf-8", errors="replace")

    def _section_partial_excerpt(self, todo_path: str, section: int | None, rev: str,
                                 deadline: float | None) -> tuple[dict | None, list[str]]:
        """Extract a strictly partial excerpt of section N from TODO_PATH at REV using todo_fence.section_blocks
        on the full roadmap file (up to 2 MiB), plus any cited spec paths."""
        if not todo_path or section is None:
            return None, []
        full = self._git_show_text(rev, todo_path, deadline, max_bytes=2 * 1024 * 1024)
        if not full:
            return None, []
        sec_lines: list[str] | None = None
        for n, _title, block_lines in todo_fence.section_blocks(full):
            if n == int(section):
                sec_lines = block_lines
                break
        if not sec_lines:
            return None, []
        sec_text = "\n".join(sec_lines)
        specs = list(dict.fromkeys(_SPEC_REF_RE.findall(sec_text)))
        full_lines = full.splitlines()
        if len(full_lines) < 3:
            return None, specs
        chosen = list(sec_lines[:60])
        while chosen and (chosen == full_lines or len("\n".join(chosen)) > mechanics.EXCERPT_CHARS):
            chosen = chosen[:-1]
        if not chosen or chosen == full_lines:
            return None, specs
        partial = "\n".join(chosen)
        if not partial.strip() or partial.splitlines() == full_lines:
            return None, specs
        return mechanics.excerpt(todo_path, partial), specs

    def _integration_read_evidence(
        self,
        members: list[dict],
        deadline: float | None = None,
        *,
        candidate_rev: str | None = None,
        omitted_essential_out: list[str] | None = None,
    ) -> tuple[list[dict], set[str]]:
        """Build bounded excerpts for the single per-batch integration-read judge call, within DEADLINE.
        Includes recent main changes since each handoff's base_sha (grouped by base across all members, intersected
        with actual main changes and prioritized so shared contracts/deep paths are never truncated away),
        assembled candidate diffs (at explicit CANDIDATE_REV when replaying history, else HEAD), fence-aware
        partial section/spec excerpts, and deeper diff coverage for DEEP_PATHS handoffs. Fails closed on required
        git errors."""
        ev: list[dict] = []
        changed_by_id: dict[str, list[str]] = {}
        deep_ids: set[str] = set()
        contract_by_id: dict[str, list[str]] = {}
        path_owners: dict[str, list[str]] = {}
        cited_specs: list[str] = []
        cand_head = (
            candidate_rev.strip()
            if isinstance(candidate_rev, str) and candidate_rev.strip()
            else self._git_read_required("rev-parse", "HEAD", deadline=deadline, cap=10.0).strip()
        )

        # 1. Per-handoff changed paths, DEEP_PATHS classification, and shared-contract flags
        for h in members:
            hid = str(h.get("id") or "")
            bsha, hsha = str(h.get("base_sha") or ""), str(h.get("head_sha") or "")
            paths: list[str] = []
            if bsha and hsha:
                out = self._git_read_required("diff", "--name-only", "--no-renames", "-z", bsha, hsha,
                                              deadline=deadline, cap=20.0)
                paths = [p for p in out.split("\x00") if p]
            elif h.get("paths"):
                paths = [str(p) for p in (h.get("paths") or []) if str(p).strip()]
            changed_by_id[hid] = paths
            if any(verify_tier.is_deep(p) for p in paths):
                deep_ids.add(hid)
            contract_by_id[hid] = [p for p in paths if is_shared_contract_path(p)]
            for p in paths:
                path_owners.setdefault(p, []).append(hid)

        # 2. Batch summary excerpt
        overlaps = {p: owners for p, owners in sorted(path_owners.items()) if len(owners) > 1}
        summary_lines = [
            f"base: {self.base[:12] if self.base else 'unknown'}  candidate: {cand_head[:12] if cand_head else 'none'}",
            f"members ({len(members)}): " + ", ".join(
                f"{h['id']}({h.get('lane', '?')}:{h.get('todo_file', '?')} s{h.get('section', '?')}"
                f"{' DEEP' if h['id'] in deep_ids else ''})" for h in members
            ),
        ]
        if overlaps:
            summary_lines.append("cross-handoff path overlaps: " + "; ".join(
                f"{p} -> {','.join(owners)}" for p, owners in list(overlaps.items())[:20]
            ))
        contract_hits = [(hid, ps) for hid, ps in contract_by_id.items() if ps]
        if contract_hits:
            summary_lines.append("shared-contract paths touched: " + "; ".join(
                f"{hid}: {', '.join(ps[:10])}" for hid, ps in contract_hits
            ))
        ev.append(mechanics.excerpt("batch:summary", "\n".join(summary_lines)))

        # 3. Recent changes on main since handoff base_sha: grouped by base across ALL members, processed
        #    incrementally (one range in memory at a time) with O(1) omitted-path set and pinned blob cache.
        omitted_essential: list[str] = []
        omitted_essential_set: set[str] = set()
        blob_cache: dict[tuple[str, str], str | None] = {}

        def _cached_blob(rev: str, path: str) -> str | None:
            key = (rev, path)
            if key not in blob_cache:
                blob_cache[key] = self._git_show_text(rev, path, deadline)
            return blob_cache[key]

        def _note_omitted(paths_iter) -> None:
            for i, p in enumerate(paths_iter):
                if (i & 255) == 0 and deadline is not None and time.monotonic() >= deadline:
                    raise subprocess.TimeoutExpired(["integration-read"], 0.0)
                if p not in omitted_essential_set and (is_shared_contract_path(p) or verify_tier.is_deep(p)):
                    omitted_essential_set.add(p)
                    omitted_essential.append(p)

        if self.base:
            by_base: dict[str, list[dict]] = {}
            for h in members:
                bsha = str(h.get("base_sha") or "")
                if bsha and bsha != self.base:
                    by_base.setdefault(bsha, []).append(h)
            main_notes: list[str] = []
            # Reserve 1 slot for main:since-branch (if any) + 1 slot per member for metadata.
            member_reserve = min(len(members), max(0, mechanics.MAX_EXCERPTS - len(ev)))
            main_diff_idx = 0
            for bsha, grp in by_base.items():
                log_out = self._git_read_required("log", "--oneline", "-n", "20", f"{bsha}..{self.base}",
                                                  deadline=deadline, cap=15.0).strip()
                if log_out:
                    main_notes.append(f"main commits since {bsha[:12]}:\n{log_out}")
                main_names_out = self._git_read_required("diff", "--name-only", "--no-renames", "-z", bsha, self.base,
                                                         deadline=deadline, cap=20.0)
                main_changed_set = {p for p in main_names_out.split("\x00") if p}
                main_contracts = {p for p in main_changed_set if is_shared_contract_path(p)}
                grp_paths = {p for h in grp for p in changed_by_id.get(str(h["id"]), [])}
                overlap_main = grp_paths & main_changed_set
                watch_paths = sorted(
                    overlap_main | main_contracts,
                    key=lambda p: (0 if is_shared_contract_path(p) else (1 if verify_tier.is_deep(p) else 2), p),
                )
                if len(watch_paths) > 60:
                    _note_omitted(watch_paths[60:])
                if not watch_paths:
                    continue
                watch_slice = watch_paths[:60]
                avail = max(0, mechanics.MAX_EXCERPTS - len(ev) - member_reserve - (1 if main_notes else 0))
                if avail <= 0:
                    _note_omitted(watch_slice)
                    continue
                md_out = self._git_read_bounded_diff(
                    "diff", "-U2", "--no-renames", bsha, self.base, "--", *watch_slice,
                    deadline=deadline, cap=20.0,
                )
                if md_out is None:
                    _note_omitted(watch_slice)
                    continue
                if md_out.strip():
                    main_diff_idx += 1
                    essential_count = sum(
                        1 for p in watch_slice
                        if is_shared_contract_path(p) or verify_tier.is_deep(p)
                    )
                    old_blobs = {p: _cached_blob(bsha, p) for p in watch_slice}
                    new_blobs = {p: _cached_blob(self.base, p) for p in watch_slice}
                    omitted_here: list[str] = []
                    ev.extend(_bounded_diff_excerpts(
                        f"main:diff:{main_diff_idx}" if len(by_base) > 1 else "main:diff",
                        md_out, old_blobs, new_blobs,
                        max_excerpts=min(max(2, essential_count), avail),
                        omitted_out=omitted_here,
                    ))
                    _note_omitted(omitted_here)
            if main_notes and len(ev) < mechanics.MAX_EXCERPTS:
                ev.insert(1, mechanics.excerpt("main:since-branch", "\n\n".join(main_notes)))

        # 4. Batch-wide fair allocation across ALL members:
        #    Pass A: metadata for every member (never let an earlier member starve a later member of metadata).
        #    Pass B: bounded diff hunks fairly budgeted across every member (recording any omitted essential paths
        #            for ALL members even if MAX_EXCERPTS is reached).
        #    Pass C: partial section excerpts and cited specs with remaining slots.
        member_specs: list[tuple[dict, str, bool, list[str], str, str]] = []
        for h in members:
            hid = str(h.get("id") or "")
            is_deep = hid in deep_ids
            todo = str(h.get("todo_file") or "")
            sec = h.get("section")
            leased = [str(p) for p in (h.get("leased_paths") or []) if str(p).strip()]
            paths = changed_by_id.get(hid, [])
            bsha, hsha = str(h.get("base_sha") or ""), str(h.get("head_sha") or "")
            sorted_paths = sorted(
                paths,
                key=lambda p: (0 if verify_tier.is_deep(p) else (1 if is_shared_contract_path(p) else 2), p),
            )
            if len(sorted_paths) > 40:
                _note_omitted(sorted_paths[40:])
            prio_paths = sorted_paths[:40]
            member_specs.append((h, hid, is_deep, prio_paths, bsha, hsha))
            if len(ev) < mechanics.MAX_EXCERPTS:
                stat_text = ""
                if bsha and hsha:
                    stat_text = self._git_read_required("diff", "--stat", "--no-renames", bsha, hsha,
                                                        deadline=deadline, cap=15.0).strip()
                meta = [
                    f"handoff {hid} lane={h.get('lane', '?')} tier={'deep' if is_deep else 'standard'}",
                    f"section: {todo} section {sec}",
                    f"summary: {str(h.get('summary') or '')[:300]}",
                    f"leased_paths: {', '.join(leased[:25]) if leased else '(none recorded)'}",
                    f"changed_paths ({len(paths)}): {', '.join(paths[:30])}",
                ]
                if contract_by_id.get(hid):
                    meta.append(f"shared_contracts: {', '.join(contract_by_id[hid][:15])}")
                if stat_text:
                    meta.append(stat_text)
                ev.append(mechanics.excerpt(f"handoff:{hid}:meta", "\n".join(meta)))
            else:
                _note_omitted(prio_paths)
                if f"member:{hid}" not in omitted_essential:
                    omitted_essential.append(f"member:{hid}")

        # Pass B: distribute remaining diff budget fairly across all members so member 0 cannot starve member 1.
        for idx_m, (h, hid, is_deep, prio_paths, bsha, hsha) in enumerate(member_specs):
            remaining_members = len(member_specs) - idx_m
            remaining_slots = max(0, mechanics.MAX_EXCERPTS - len(ev))
            # Reserve at least 1 slot for each subsequent member that has changes to inspect.
            later_with_changes = sum(1 for _, _, _, pp, b, hs in member_specs[idx_m + 1:] if pp or (b and hs))
            avail_for_this = max(0, remaining_slots - later_with_changes)
            if avail_for_this == 0 and remaining_slots > 0 and remaining_members == 1:
                avail_for_this = remaining_slots
            essential_member = sum(
                1 for p in prio_paths if is_shared_contract_path(p) or verify_tier.is_deep(p)
            )
            base_budget = INTEGRATION_READ_DEEP_DIFFS if is_deep else INTEGRATION_READ_STANDARD_DIFFS
            diff_budget = min(max(base_budget, essential_member), avail_for_this)
            if diff_budget > 0:
                diff_text: str | None = ""
                old_rev, new_rev = "", ""
                if self.base and cand_head and cand_head != self.base and prio_paths:
                    diff_text = self._git_read_bounded_diff(
                        "diff", "-U2", "--no-renames", self.base, cand_head, "--", *prio_paths,
                        deadline=deadline, cap=20.0,
                    )
                    old_rev, new_rev = self.base, cand_head
                elif bsha and hsha:
                    diff_text = self._git_read_bounded_diff(
                        "diff", "-U2", "--no-renames", bsha, hsha, "--", *prio_paths,
                        deadline=deadline, cap=20.0,
                    ) if prio_paths else self._git_read_bounded_diff(
                        "diff", "-U2", "--no-renames", bsha, hsha,
                        deadline=deadline, cap=20.0,
                    )
                    old_rev, new_rev = bsha, hsha
                if diff_text is None:
                    _note_omitted(prio_paths)
                elif diff_text.strip():
                    old_blobs = {p: _cached_blob(old_rev, p) for p in prio_paths} if old_rev else {}
                    new_blobs = {p: _cached_blob(new_rev, p) for p in prio_paths} if new_rev else {}
                    omitted_here = []
                    ev.extend(_bounded_diff_excerpts(
                        f"handoff:{hid}:diff", diff_text, old_blobs, new_blobs,
                        max_excerpts=diff_budget, omitted_out=omitted_here,
                    ))
                    _note_omitted(omitted_here)
            elif prio_paths:
                _note_omitted(prio_paths)
                if is_deep and f"member:{hid}" not in omitted_essential:
                    omitted_essential.append(f"member:{hid}")

        # Pass C: partial section excerpts (preserves real source path; strictly partial; fence-aware)
        for h, hid, _is_deep, _prio_paths, _bsha, hsha in member_specs:
            if len(ev) >= mechanics.MAX_EXCERPTS:
                break
            todo = str(h.get("todo_file") or "")
            sec = h.get("section")
            if todo and sec is not None:
                ref_for_todo = self.base or hsha or cand_head
                if ref_for_todo:
                    sec_ev, specs = self._section_partial_excerpt(todo, sec, ref_for_todo, deadline)
                    if sec_ev is not None:
                        ev.append(sec_ev)
                    for sp in specs:
                        if sp not in cited_specs:
                            cited_specs.append(sp)

        # 5. Cited design-spec partial excerpts at pinned self.base (strictly partial; short files omitted)
        if self.base and cited_specs:
            for sp in cited_specs[:4]:
                if len(ev) >= mechanics.MAX_EXCERPTS:
                    break
                full_spec = self._git_show_text(self.base, sp, deadline)
                if not full_spec:
                    continue
                partial_spec = _extract_partial_lines(full_spec, 0, 80, limit_chars=mechanics.EXCERPT_CHARS)
                if partial_spec:
                    ev.append(mechanics.excerpt(sp, partial_spec))

        if omitted_essential_out is not None:
            omitted_essential_out.extend(omitted_essential)
        return ev[:mechanics.MAX_EXCERPTS], deep_ids

    def _integration_read(
        self,
        members: list[dict],
        deadline: float | None = None,
        *,
        report_only: bool = False,
        verdicts_out: dict[str, dict] | None = None,
    ) -> dict[str, dict]:
        """Run ONE per-batch integration-read judge call on MEMBERS (after mechanical checks pass).
        Returns {handoff_id: {reason, evidence, category, served_by}} for handoffs the judge rejected AND
        mechanics.decide() approved acting on; returns {} on fit, report-only, or any judge/evidence failure
        so the batch lands on mechanical gates alone. When REPORT_ONLY is True (shadow mode), logs via
        mechanics.report_only (acted=false even when a pair is approved) and populates VERDICTS_OUT."""
        if not members:
            return {}
        by_id = {str(h["id"]): h for h in members}
        member_ids = set(by_id)
        try:
            ctx = candidate_clock(deadline) if deadline is not None else contextlib.nullcontext()
            with ctx:
                omitted_essential: list[str] = []
                evidence, deep_ids = self._integration_read_evidence(
                    members, deadline=deadline, omitted_essential_out=omitted_essential,
                )
                if omitted_essential:
                    log(
                        self.state,
                        "integration-read omitted essential contract coverage "
                        f"({', '.join(omitted_essential[:6])}); failing open to mechanical gates",
                    )
                    return {}
                if not evidence:
                    return {}
                question = build_integration_read_question(members, deep_ids)
                answer = mechanics.ask(
                    "integration-read",
                    question,
                    evidence,
                    INTEGRATION_READ_SCHEMA,
                    root=self.repo,
                    accept=lambda obj: validate_integration_read_answer(obj, member_ids),
                    deadline=deadline,
                )
        except (subprocess.SubprocessError, OSError, lane_bus.BusError, ValueError) as exc:
            log(self.state, f"integration-read failed-open to mechanical gates: {exc}")
            return {}
        if answer is None:
            return {}
        verdicts = {str(v["handoff"]): v for v in answer.get("verdicts") or []}
        served_by = getattr(answer, "served", "") or ""
        if verdicts_out is not None:
            for hid in sorted(by_id):
                v = verdicts[hid]
                cat = str(v.get("category") or "none")
                raw_reason = str(v.get("reason") or "")
                verdicts_out[hid] = {
                    "verdict": str(v.get("verdict") or "fit"),
                    "category": cat,
                    "reason": compact_integration_reason(cat, raw_reason) if v.get("verdict") == "reject" else raw_reason[:INTEGRATION_READ_REASON_MAX],
                    "evidence": str(v.get("evidence") or "")[:500],
                    "served_by": served_by,
                    "deep": hid in deep_ids,
                }
        rejected_ids = sorted(hid for hid, v in verdicts.items() if v.get("verdict") == "reject")
        action = f"reject:{','.join(rejected_ids)}" if rejected_ids else "fit"
        depth = "deep" if deep_ids else "standard"
        detail_str = f"batch={len(members)} depth={depth} deep={len(deep_ids)} rejected={len(rejected_ids)}"
        if report_only:
            detail_obj: dict = {"detail": f"{detail_str} shadow=1"}
            if served_by:
                detail_obj["served_by"] = served_by
            mechanics.report_only("integration-read", action, detail=detail_obj, root=self.repo)
            return {}
        acted = mechanics.decide(
            "integration-read",
            action,
            detail=detail_str,
            root=self.repo,
            answer=answer,
        )
        if not acted or not rejected_ids:
            return {}
        out: dict[str, dict] = {}
        for hid in rejected_ids:
            v = verdicts[hid]
            cat = str(v.get("category") or "conflict")
            raw_reason = str(v.get("reason") or "")
            out[hid] = {
                "category": cat,
                "reason": compact_integration_reason(cat, raw_reason),
                "raw_reason": raw_reason,
                "evidence": str(v.get("evidence") or ""),
                "served_by": served_by,
            }
        return out

    def _first_failing(self, members: list[dict], red: dict) -> tuple[dict | None, str | None]:
        """Isolate a failing member from a red batch: first ask the culprit judge and confirm its suspect with a
        single solo verify run; if the judge is unavailable, capped, report-only, wrong, or the failure is an
        interaction, fall back to binary-search halving. Records fail (confirmed) or interaction, and returns the
        member to drop; or a reason to stop with nothing recorded."""
        want = red.get("label")
        solo_green: dict[str, dict] = {}
        if len(members) >= 2:
            guessed = self._ask_culprit(members, red)
            if guessed is not None:
                solo = self.check([guessed])
                if solo["status"] == "inconclusive":
                    return None, solo.get("why") or "inconclusive solo check"
                if solo["status"] == "red" and solo["label"] == want:
                    reason = "unknown-path" if want in self.escalation_labels(solo["paths"]) else "check"
                    base = self.base_run(solo["check"], solo["paths"])
                    if base["status"] != "green":
                        return None, f"the base alone is not green on {want} ({base['status']})"
                    self.record(guessed, "fail", reason, [guessed], label=want, artifact=solo.get("artifact"))
                    return guessed, None
                if solo["status"] == "green":
                    solo_green[str(guessed["id"])] = solo
                # Judge guessed wrong (solo green or failed a different check): fall back to halving.
        lo, hi = 1, len(members)
        while lo < hi:
            mid = (lo + hi) // 2
            if mid == 1 and str(members[0]["id"]) in solo_green:
                r = solo_green[str(members[0]["id"])]
            else:
                r = self.check(members[:mid])
            if r["status"] == "inconclusive":
                return None, r.get("why") or "inconclusive while isolating"
            if r["status"] == "red" and r.get("label") != want:
                return None, f"a prefix fails {r.get('label')}, not the batch's {want}"
            if r["status"] == "red":
                hi = mid
            else:
                lo = mid + 1
        suspect = members[lo - 1]
        last = self._last                      # the worktree still holds the last check's candidate
        if str(suspect["id"]) in solo_green:
            solo = solo_green[str(suspect["id"])]
        elif last and last[0] == (suspect["id"],):
            solo = last[1]
        else:
            solo = self.check([suspect])
        if solo["status"] == "inconclusive":
            return None, solo.get("why") or "inconclusive solo check"
        if solo["status"] == "green":
            self.record(suspect, "interaction", "fails only with earlier picks", members[:lo], label=want)
            return suspect, None
        if solo["label"] != want:
            return None, f"alone it fails {solo['label']}, not the batch's {want}"
        reason = "unknown-path" if want in self.escalation_labels(solo["paths"]) else "check"   # on the solo tree
        base = self.base_run(solo["check"], solo["paths"])
        if base["status"] != "green":
            return None, f"the base alone is not green on {want} ({base['status']})"
        self.record(suspect, "fail", reason, [suspect], label=want, artifact=solo.get("artifact"))
        return suspect, None


# ------------------------------------------------------------------------------------------------------- record

LEDGER = "observations.json"
STARTED = "ledger-started"            # written before the first record: a ledger that then goes missing is lost
LEGACY = "observations.jsonl"         # the appended-line ledger this document replaced


def ledger_hash(records: list) -> str:
    """SHA-256 over the canonical JSON of the record list, as write_ledger() stores it."""
    canonical = json.dumps(records, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def write_ledger(state: Path, records: list[dict]) -> None:
    """Replace the ledger whole: a temporary file written and synced, renamed over the old one and the directory
    synced, so a crash leaves the old document or the new one and never a part of either. Called under the
    single-instance lock, the only writer."""
    state.mkdir(parents=True, exist_ok=True)
    (state / STARTED).touch()
    doc = {"schema": 1, "count": len(records), "sha256": ledger_hash(records), "records": records}
    tmp = state / (LEDGER + ".tmp")
    with open(tmp, "w", encoding="utf-8") as fh:
        fh.write(json.dumps(doc, sort_keys=True, indent=1) + "\n")
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, state / LEDGER)
    fd = os.open(state, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def read_ledger(state: Path, oid_len: int | None = None) -> tuple[list[dict], int]:
    """The observations, and how many are unreadable. A missing document after the first record (or beside the
    old line ledger) is one unreadable item, not a new history. The document must parse and its count and hash match
    its records, or the whole ledger is one unreadable item and no observation is used: a cut, a lost record
    or an edited byte all fail the record (fail closed, todo/answers.md Q109). A whole document then still
    needs each record to be well formed."""
    try:                                       # never blocks: a FIFO in its place must not hold the cycle lock
        fd = os.open(state / LEDGER, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    except FileNotFoundError:                  # first use, unless a history was started or an old one exists
        return [], int((state / STARTED).exists() or (state / LEGACY).exists())
    except OSError:
        return [], 1
    try:
        with open(fd, "rb") as f:
            if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
                return [], 1
            text = f.read().decode("utf-8")
    except (OSError, UnicodeDecodeError):
        return [], 1
    try:
        doc = json.loads(text)
    except ValueError:
        return [], 1
    records = doc.get("records") if isinstance(doc, dict) else None
    if (not isinstance(records, list) or doc.get("schema") != 1 or doc.get("count") != len(records)
            or doc.get("sha256") != ledger_hash(records)):
        return [], 1
    out = [r for r in records if well_formed(r, oid_len)]
    return out, len(records) - len(out)


def well_formed(obs, oid_len: int | None = None) -> bool:
    """An observation as record() writes it: anything else is damaged evidence."""
    if not (isinstance(obs, dict) and isinstance(obs.get("handoff"), str) and obs["handoff"]
            and obs.get("verdict") in VERDICTS and isinstance(obs.get("base"), str) and obs["base"]
            and isinstance(obs.get("members"), list) and isinstance(obs.get("solo"), bool)
            and isinstance(obs.get("reason"), str)):
        return False
    members = obs["members"]
    return (is_oid(obs.get("head_sha"), oid_len) and is_oid(obs["base"], oid_len) and obs["handoff"] in members
            and obs["solo"] == (len(members) == 1))


def is_oid(value, length: int | None = None) -> bool:
    """A full git object id as record() stores them: `length` hex digits (the repository's object format), or
    either SHA-1 or SHA-256 width when it is not known."""
    return (isinstance(value, str) and (len(value) == length if length else len(value) in (40, 64))
            and all(c in "0123456789abcdef" for c in value))


def read_observations(state: Path) -> list[dict]:
    return read_ledger(state)[0]


def read_handoffs(repo: Path) -> dict[str, dict]:
    """The bus's handoffs, once the bus is shown to belong to this clone (its repo.json names this git common
    directory): two clones sharing a state home must not judge each other's handoffs."""
    common = Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()).resolve()
    wait = ["lane bus lock"]
    try:                                       # the lock wait is on the candidate's clock too
        with lanes.bus_lock(timeout=_clock_left(lanes.BUS_LOCK_SECS, wait)):
            try:                               # a small regular file only: a FIFO must not hold the bus lock
                meta = json.loads(lanes._read_record(lanes.bus_dir() / "repo.json").decode("utf-8"))
            except FileNotFoundError:
                raise Refused(f"the lane bus under {lanes.bus_dir()} is bound to no repository") from None
            except (OSError, ValueError, UnicodeDecodeError) as exc:
                raise Refused(f"the lane bus owner file is unreadable ({exc})") from None
            owner = str((meta or {}).get("common_dir") or "").strip() if isinstance(meta, dict) else ""
            if not owner or Path(owner).resolve() != common:
                raise Refused(f"the lane bus belongs to {owner or 'no repository'}, not {common}")
            data = lane_bus._load_handoffs()
    except lanes.BusContention:
        if clock_spent():                      # the wait ran into the candidate's deadline: the batch expires
            raise subprocess.TimeoutExpired(wait, 0) from None
        raise
    return {hid: dict(h, id=hid) for hid, h in (data.get("handoffs") or {}).items()}


PUBLISHED_REF = "refs/remotes/origin/main"


class ToolStuck(Exception):
    """A sandboxed derived-file tool (the plan sync, the count refresh) that timed out, flooded or lingered:
    main's own code, so it would do the same on every retry. A host git timeout is never one."""


class _Undecided(Exception):
    """A landing whose outcome on the fetched main cannot be read; the message says why."""


def _ancestor(repo: Path, a: str, b: str) -> bool:
    """Whether a is an ancestor of b; an error (a missing or damaged object) is undecided, never a no."""
    rc = git(repo, "merge-base", "--is-ancestor", a, b, check=False).returncode
    if rc not in (0, 1):
        raise _Undecided(f"cannot read {a[:12]} against {b[:12]}")
    return rc == 0


def _blob(repo: Path, rev: str, path: str) -> bytes:
    try:
        return lane_bus._git_blob(repo, rev, path) or b""
    except lane_bus.BusError as exc:
        raise _Undecided(str(exc)) from None


def _path_undone(repo: Path, path: str, before: str, base: str, head: str, tip: str,
                 entries: dict[str, dict[str, tuple[str, str]]]) -> bool:
    """Whether the tip no longer carries the change base..head made to `path`: the entry it had before the
    landing, or for a file the change edited, the tip's bytes unchanged by that change re-merged in reverse,
    with the mode the file had before. `entries` holds each revision's entries, read once by the caller."""
    now = entries[tip][path]
    if now == entries[before][path]:
        return True
    was, became = entries[base][path], entries[head][path]
    if was[0] and became[0] and now[0] and was[1] == became[1] and was[0] != became[0]:
        return now[0] == was[0]                  # the worker changed only the mode: it is undone when that is back
    if not (was[0] and became[0] and now[0]) or now[0] != was[0] or was[1] == became[1]:
        return False
    tip_bytes = _blob(repo, tip, path)
    inverse = lane_bus._reapply_worker_change(tip_bytes, _blob(repo, head, path), _blob(repo, base, path))
    return inverse == tip_bytes


def _judge(repo: Path, h: dict, tip: str) -> str:
    """"stands" or "undone" for one landed handoff on the fetched tip, or _Undecided with why. It stands when the
    bus's survival check (the one `integrate-done` ran when it landed) passes on the tip; it is undone when every
    path of its change is back as it was; anything between is undecided."""
    main_sha = str(h.get("main_sha") or "")
    if not main_sha or not _ancestor(repo, main_sha, tip):
        raise _Undecided("the fetched main does not contain its landing")
    base, head = str(h.get("base_sha") or ""), str(h.get("head_sha") or "")
    if not base or not head:
        raise _Undecided("no worker range recorded")
    mode = str(h.get("landing_mode") or "verified")
    adapted = mode == "adapted" or mode.endswith("+adapted")
    try:
        paths = sorted(lane_bus._landing_paths(repo, base, head))
        worker = [c for c in lane_bus._git_output(repo, "rev-list", "--reverse", f"{base}..{head}").splitlines() if c]
    except lane_bus.BusError as exc:
        raise _Undecided(f"cannot read its worker range ({exc})") from None
    if not paths:
        raise _Undecided("no change of its own")
    try:
        lane_bus._landing_stands(repo, h, tip, adapted=adapted, mode=mode.split("+")[0], worker_commits=worker,
                                 landed_at=main_sha, paths=set(paths))
        return "stands"
    except lane_bus.ReadError as exc:          # no evidence either way: never read as a rollback
        raise _Undecided(f"cannot read its landing ({exc})") from None
    except lane_bus.BusError as exc:
        why = str(exc)
    pre = str(h.get("pre_integration_main_sha") or base)
    before = pre if _ancestor(repo, pre, main_sha) else base
    try:
        landed_at, was = (lane_bus._tree_entries(repo, r, paths) for r in (main_sha, before))
    except lane_bus.BusError as exc:
        raise _Undecided(f"cannot read its landing ({exc})") from None
    if landed_at == was:
        raise _Undecided("its change is not on its recorded landing")
    # An adapted landing's change is the one main confirmed by hand: each path its own recorded commits touched,
    # from the entry before the first of them to the entry after the last, so a batch neighbour's change to the
    # same file is not read as its own.
    span: dict[str, tuple[str, str]] = {}
    try:
        own = [str(c) for c in (h.get("landing_commits") or h.get("integrated_shas") or []) if c] if adapted else []
        cache: dict[str, set[str]] = {}
        for c in own:
            for x in lane_bus._commit_paths(repo, c, cache):
                span[x] = (span[x][0] if x in span else f"{c}^", c)
        if adapted and not own:
            span = {x: (before, main_sha) for x in lane_bus._landing_paths(repo, before, main_sha)}
        if not adapted:
            span = {x: (base, head) for x in paths}
        prot_paths = lane_bus._protected_edit_paths(h)
        if prot_paths:
            pc = str(h.get("protected_commit") or "")
            for pp in prot_paths:
                if pp not in span:
                    span[pp] = (f"{pc}^", pc) if pc else (before, main_sha)
        judged = sorted(span)
        wanted: dict[str, set[str]] = {before: set(judged), tip: set(judged)}
        for x, (src, dst) in span.items():
            wanted.setdefault(src, set()).add(x)
            wanted.setdefault(dst, set()).add(x)
        entries = {r: lane_bus._tree_entries(repo, r, xs) for r, xs in wanted.items()}
    except lane_bus.BusError as exc:
        raise _Undecided(f"cannot read its landing ({exc})") from None
    undone = [x for x in judged if _path_undone(repo, x, before, *span[x], tip, entries)]
    if judged and len(undone) == len(judged):
        return "undone"
    if undone:
        raise _Undecided("part of its change is undone")
    if "cannot be re-merged onto" in why and main_sha != tip:
        # Later commits on main edited the same file so re-merging onto the moved tip conflicts.
        # If the landing stood cleanly at its own recorded main_sha and none of its paths were reverted,
        # main moved forward rather than rolling it back.
        try:
            lane_bus._landing_stands(
                repo, h, main_sha, adapted=adapted, mode=mode.split("+")[0],
                worker_commits=worker, landed_at=main_sha, paths=set(paths),
            )
            return "stands"
        except lane_bus.BusError:
            pass
    raise _Undecided(f"its change does not stand on the fetched main: {why}")


def published_tip(repo: Path) -> str:
    """The fetched main's commit, or "" when there is none."""
    return git(repo, "rev-parse", "--verify", "-q", f"{PUBLISHED_REF}^{{commit}}", check=False).stdout.strip()


TIP_TIMED_OUT = "reading the fetched main timed out"


def landing_outcomes(repo: Path, handoffs: dict[str, dict], ids, tip: str | None = None,
                     deadline: float | None = None) -> tuple[set[str], dict[str, str]]:
    """For the landed handoffs in `ids`: those undone on the fetched main, and those that cannot be decided
    (with why), each judged by `_judge` (the bus's own survival check on the fetched tip): every path back is a
    rollback, however it was done (a `git revert`, the supervisor's batch rollback, a hand edit); a landing the
    check passes stands; anything else is undecided. `deadline` (time.monotonic()) bounds every read, the
    bus's included and the caller's tip read when it started the clock; TIP_TIMED_OUT as `tip` says that read
    timed out."""
    landed = {hid: handoffs[hid] for hid in ids if handoffs.get(hid, {}).get("state") == "landed"}
    if not landed:
        return set(), {}
    if deadline is None:
        deadline = time.monotonic() + LANDING_SCAN_SECS  # one clock for the shared reads and every landing
    if tip == TIP_TIMED_OUT:
        return set(), {hid: TIP_TIMED_OUT for hid in landed}
    try:
        with candidate_clock(deadline):
            if tip is None:
                tip = published_tip(repo)
    except subprocess.TimeoutExpired:
        return set(), {hid: TIP_TIMED_OUT for hid in landed}
    if not tip:
        return set(), {hid: "no fetched main" for hid in landed}
    undone, undecided = set(), {}
    for hid, h in landed.items():
        if time.monotonic() >= deadline:
            undecided[hid] = "the report's time for reading landings ran out"
            continue
        try:
            with candidate_clock(deadline):
                if _judge(repo, h, tip) == "undone":
                    undone.add(hid)
        except _Undecided as why:
            undecided[hid] = str(why)
        except lane_bus.BusError as exc:
            undecided[hid] = f"cannot read its landing ({exc})"
        except OSError as exc:                     # a temporary file or a process the re-merge needs
            undecided[hid] = f"cannot judge its landing ({type(exc).__name__}: {exc})"
        except subprocess.TimeoutExpired as late:
            undecided[hid] = ("the report's time for reading landings ran out" if time.monotonic() >= deadline
                              else f"reading its landing timed out (git {' '.join(map(str, late.cmd[1:4]))})")
    return undone, undecided


_BOOKKEEPING_PATHS = frozenset({
    "COUNT.md",
    "README.md",
    "todo/implementation-plan.md",
    "todo/focus-plan.md",
    "todo/lane-test-plan.md",
    "todo/weekend-plan.md",
    "docs/test-coverage.md",
    "docs/test-coverage-summary.json",
    "build/todo-cache.json",
})


def main_fixed_landings(repo: Path, handoffs: dict[str, dict], ids,
                        deadline: float | None = None) -> set[str]:
    """Landed handoffs in `ids` where main had to commit non-bookkeeping fixes on top of the handoff
    before marking it landed (in `pre_integration_main_sha..main_sha` outside any handoff's own
    cherry-picked commits, or extra commits recorded in `integrated_shas` beyond `commits`)."""
    landed = {hid: handoffs[hid] for hid in ids if handoffs.get(hid, {}).get("state") == "landed"}
    if not landed:
        return set()
    if deadline is None:
        deadline = time.monotonic() + LANDING_SCAN_SECS
    all_handoff_commits: set[str] = set()
    for ho in handoffs.values():
        if not isinstance(ho, dict):
            continue
        for key in ("integrated_shas", "landing_commits"):
            for sha in (ho.get(key) or []):
                if sha:
                    all_handoff_commits.add(str(sha))
        pc = str(ho.get("protected_commit") or "").strip()
        if pc:
            all_handoff_commits.add(pc)
    fixed: set[str] = set()
    path_cache: dict[str, set[str]] = {}
    for hid, h in landed.items():
        if time.monotonic() >= deadline:
            break
        pre = str(h.get("pre_integration_main_sha") or "").strip()
        main_sha = str(h.get("main_sha") or "").strip()
        own = [str(c) for c in (h.get("landing_commits") or h.get("integrated_shas") or []) if c]
        if not (pre and main_sha and own):
            continue
        try:
            with candidate_clock(deadline):
                if not _ancestor(repo, pre, main_sha):
                    continue
                between = [
                    c for c in git(repo, "rev-list", "--first-parent", f"{pre}..{main_sha}").stdout.splitlines()
                    if c
                ]
                extra_commits = [c for c in between if c not in all_handoff_commits]
                worker_commits = [str(c) for c in (h.get("commits") or []) if c]
                if worker_commits and len(own) > len(worker_commits):
                    extra_commits.extend(own[len(worker_commits):])
                for c in extra_commits:
                    changed = lane_bus._commit_paths(repo, c, path_cache)
                    if changed and not changed.issubset(_BOOKKEEPING_PATHS):
                        fixed.add(hid)
                        break
        except (lane_bus.BusError, subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError):
            continue
    return fixed


def _obs_mechanical_result(o: dict, undone: bool, adapted: bool, main_fixed: bool = False) -> str:
    if o["verdict"] == "land":
        if undone:
            return "disagree"
        return "agree" if (o.get("solo") or not adapted) else "uncounted"
    if undone:
        return "agree"
    if o["verdict"] == "reject" and o.get("reason") == "conflict" and adapted:
        return "stricter"
    if o["verdict"] == "fail" and o.get("reason") == "unknown-path":
        return "stricter"
    if o["verdict"] == "fail" and (main_fixed or adapted):
        return "agree"
    return "disagree"


def compare(observations: list[dict], handoffs: dict[str, dict], unreadable: int = 0,
            reverted: set[str] | frozenset = frozenset(), undecided: dict[str, str] | None = None,
            main_fixed: set[str] | frozenset = frozenset()) -> dict:
    """The shadow record against the runner's outcomes. A handoff counts once, through its observation on the
    base the runner decided on; see the rules in the design's Quality bar and todo/answers.md Q109 & Q152."""
    rows = []
    by_handoff: dict[str, list[tuple[int, dict]]] = {}
    for idx, o in enumerate(observations):     # one pass, ledger order and index kept within each handoff
        if o.get("verdict") in CONCLUSIVE:
            by_handoff.setdefault(o["handoff"], []).append((idx, o))
    def _same_batch_context(prev_o: dict, next_o: dict, hid: str) -> bool:
        prev_m = tuple(str(x) for x in (prev_o.get("members") or [hid]))
        next_m = tuple(str(x) for x in (next_o.get("members") or [hid]))
        if prev_m != next_m:
            return False
        prev_heads = prev_o.get("member_heads")
        if isinstance(prev_heads, dict) and prev_heads:
            next_heads = next_o.get("member_heads")
            if not isinstance(next_heads, dict) or next_heads != prev_heads:
                return False
        return True

    row_latest_idx: dict[str, int] = {}
    row_latest_obs: dict[str, dict] = {}
    had_prior_disagreement: set[str] = set()
    corrected_boundary_idx = -1
    corrected_boundary_at = 0.0
    for hid, h in handoffs.items():
        state = h.get("state")
        if state not in ("landed", "rejected"):
            continue
        if hid in reverted:                    # landed, then rolled back on main: the runner's last word
            state = "reverted"
        undone = state in ("rejected", "reverted")
        mine = by_handoff.get(hid, [])
        seen = [(idx, o) for idx, o in mine if o.get("head_sha") == h.get("head_sha")]
        if len(seen) != len(mine):             # a resubmission gets a new id, so another head is damaged evidence
            rows.append({"handoff": hid, "outcome": state, "result": "unresolved",
                         "why": "the recorded head differs from the bus head"})
            continue
        if not seen:
            continue
        if undecided and hid in undecided:     # the runner's last word on it cannot be read from main
            reason_u = str(undecided[hid])
            res_u = "uncounted" if "cannot be re-merged onto" in reason_u else "unresolved"
            rows.append({"handoff": hid, "outcome": state, "result": res_u,
                         "why": f"its landing on main cannot be decided: {reason_u}"})
            continue
        mode = h.get("landing_mode") or "verified"
        # The bus writes `adapted`, or `<how>+adapted` when a hand resolution rode on another mode
        # (lane_bus._verify_landing_in_main): every one is an adapted landing.
        adapted = mode == "adapted" or mode.endswith("+adapted")
        base = h.get("pre_integration_main_sha") or (h.get("reject_main_sha") if state == "rejected" else None)
        on_base = [(idx, o) for idx, o in seen if base and o.get("base") == base]
        row = {"handoff": hid, "outcome": state, "landing_mode": mode if state == "landed" else None}
        if not on_base:
            land = any(o["verdict"] == "land" for _, o in seen)
            row["result"] = "unresolved" if (undone and land) else "uncounted"
            row["why"] = "no observation on the base the runner decided on"
            rows.append(row)
            continue
        latest_idx, o = on_base[-1]
        row_latest_idx[hid] = latest_idx
        row_latest_obs[hid] = o
        row.update(verdict=o["verdict"], reason=o.get("reason"), solo=o.get("solo"))
        # Walk explicit integration_read observations chronologically, tracking unresolved rejections
        # per distinct batch context so neither a solo fit nor a solo reject->fit can mask or replace
        # an unresolved multi-member batch rejection.
        unresolved_read_rejects: list[tuple[dict, dict]] = []
        latest_fit_ir: dict | None = None
        read_corrected_at_idx = -1
        read_corrected_at_ts = 0.0
        for r_idx, r_o in on_base:
            r_ir = r_o.get("integration_read")
            if not isinstance(r_ir, dict):
                continue
            if r_ir.get("verdict") == "reject":
                # Replace any prior reject for the exact same batch context; keep other batch rejects intact.
                unresolved_read_rejects = [
                    (uo, uir) for uo, uir in unresolved_read_rejects if not _same_batch_context(uo, r_o, hid)
                ]
                unresolved_read_rejects.append((r_o, r_ir))
            elif r_ir.get("verdict") == "fit":
                remaining: list[tuple[dict, dict]] = []
                cleared_any = False
                for uo, uir in unresolved_read_rejects:
                    if _same_batch_context(uo, r_o, hid):
                        cleared_any = True
                    else:
                        remaining.append((uo, uir))
                unresolved_read_rejects = remaining
                if cleared_any:
                    read_corrected_at_idx = max(read_corrected_at_idx, r_idx)
                    read_corrected_at_ts = max(read_corrected_at_ts, float(r_o.get("at") or 0.0))
                latest_fit_ir = r_ir
        eff_read: dict | None = None
        if unresolved_read_rejects:
            orig_obs, orig_ir = unresolved_read_rejects[0]
            eff_read = orig_ir
            row["integration_read"] = orig_ir
            row["read_reject_origin"] = {
                "at": orig_obs.get("at"),
                "members": orig_obs.get("members"),
                "member_heads": orig_obs.get("member_heads"),
            }
        elif latest_fit_ir is not None:
            eff_read = latest_fit_ir
            row["integration_read"] = latest_fit_ir
        if (
            o["verdict"] == "fail"
            and o.get("label") == "plan"
            and int(o.get("verifier_rev") or 1) < SHADOW_VERIFIER_REV
        ):
            row["result"] = "unresolved"
            row["why"] = "obsolete plan-freshness observation requires re-evaluation"
            rows.append(row)
            continue
        was_main_fixed = hid in main_fixed
        mech_res = _obs_mechanical_result(o, undone, adapted, main_fixed=was_main_fixed)
        row["mechanical_result"] = mech_res
        res = mech_res
        if not undone and o["verdict"] == "fail" and (was_main_fixed or adapted) and res == "agree":
            row["why"] = "main landed with main-side fixes"
        if (
            undone
            and o["verdict"] == "land"
            and eff_read is not None
            and eff_read.get("verdict") == "reject"
        ):
            # Mechanical checks passed, but integration-read rejected and main also rejected:
            # the combined integration decision matches main while keeping mechanical_result visible.
            res = "agree"
            row["why"] = "integration-read matched main rejection"
        row["result"] = res
        if res == "uncounted":
            row["why"] = "a batch land against an adapted landing"
        # Q152: if an earlier observation on this decision base disagreed (mechanically or on integration-read)
        # and a later observation explicitly corrected it, record the correction boundary so 3 subsequent
        # distinct non-replay shadow landings are required before admission.
        for prev_idx, prev_o in on_base[:-1]:
            prev_res = _obs_mechanical_result(prev_o, undone, adapted, main_fixed=was_main_fixed)
            prev_ir = prev_o.get("integration_read")
            if (
                undone
                and prev_o["verdict"] == "land"
                and isinstance(prev_ir, dict)
                and prev_ir.get("verdict") == "reject"
            ):
                prev_res = "agree"
            if prev_res == "disagree":
                had_prior_disagreement.add(hid)
                corrected_boundary_idx = max(corrected_boundary_idx, latest_idx)
                corrected_boundary_at = max(corrected_boundary_at, float(o.get("at") or 0.0))
                break
        if state == "landed" and read_corrected_at_idx >= 0 and eff_read is not None and eff_read.get("verdict") == "fit":
            had_prior_disagreement.add(hid)
            corrected_boundary_idx = max(corrected_boundary_idx, read_corrected_at_idx)
            corrected_boundary_at = max(corrected_boundary_at, read_corrected_at_ts)
        rows.append(row)
    counted = [r for r in rows if r["result"] in ("agree", "stricter")]
    bad = [r for r in rows if r["result"] in ("disagree", "unresolved")]
    landed_with_read = sum(
        1 for r in counted
        if r.get("outcome") == "landed"
        and isinstance(r.get("integration_read"), dict)
        and r["integration_read"].get("verdict") == "fit"
    )
    read_disagreements = [
        r for r in rows
        if r.get("outcome") == "landed"
        and isinstance(r.get("integration_read"), dict)
        and r["integration_read"].get("verdict") == "reject"
    ]
    post_correction_needed = CORRECTION_SHADOW_COUNT if corrected_boundary_idx >= 0 else 0
    post_correction_counted = 0
    post_correction_landed_with_read = 0
    if corrected_boundary_idx >= 0:
        for r in counted:
            hid = r["handoff"]
            if hid in had_prior_disagreement:
                continue
            obs = row_latest_obs.get(hid) or {}
            # Historical replays (replay=True) NEVER count as new post-correction landings.
            if obs.get("replay") is True:
                continue
            if row_latest_idx.get(hid, -1) <= corrected_boundary_idx:
                continue
            if corrected_boundary_at > 0:
                h_rec = handoffs.get(hid) or {}
                h_ts = h_rec.get("updated_at") or h_rec.get("created_at")
                if isinstance(h_ts, (int, float)) and not isinstance(h_ts, bool) and float(h_ts) <= corrected_boundary_at:
                    continue
            post_correction_counted += 1
            if (
                r.get("outcome") == "landed"
                and isinstance(r.get("integration_read"), dict)
                and r["integration_read"].get("verdict") == "fit"
            ):
                post_correction_landed_with_read += 1
    passes = (
        len(counted) >= PASS_COUNT
        and landed_with_read >= PASS_COUNT
        and not bad
        and not read_disagreements
        and not unreadable
        and (
            post_correction_needed == 0
            or (
                post_correction_counted >= post_correction_needed
                and post_correction_landed_with_read >= post_correction_needed
            )
        )
    )
    return {
        "counted": len(counted),
        "needed": PASS_COUNT,
        "disagreements": bad,
        "rows": rows,
        "landed_with_read": landed_with_read,
        "read_disagreements": read_disagreements,
        "post_correction_needed": post_correction_needed,
        "post_correction_counted": post_correction_counted,
        "post_correction_landed_with_read": post_correction_landed_with_read,
        "compare_rev": COMPARE_CACHE_REV,
        "unreadable": unreadable,
        "passes": passes,
    }


# --------------------------------------------------------------------------------------------------------- main

# --------------------------------------------------------------------------------------------- the live build
JOURNAL = "batch.json"
PLAN = "todo/implementation-plan.md"       # the plan; the sync rewrites it and every track beside it
TRACK_GLOB = "*-plan.md"                   # a track: todo/<name>-plan.md beside the plan (todo-plan.py TRACK_GLOB)
COUNTED = ("COUNT.md", "README.md")        # the files the repository's count refresh writes
REVIEWS = ".claude/overnight/reviews"     # the candidate's ignored review directory: a disposable copy for the hook
BUS_SECS = 600                            # one bus verb (an import copies transcripts under the section lock)
BUS_RETRY, BUS_DAMAGE, BUS_CHAIN, BUS_STALE = 75, 65, 66, 67
STAMP_LINE = re.compile(r"^\s{0,3}>\s*\*\*(Verified|Quality reviewed):\*\*", re.M)
KINDS = ("plan", "round", "performance", "completion", "reconciliation")


class BusRefused(Exception):
    """A bus verb exited non-zero: `code` its exit status, `cls` the error class it printed, `text` its error."""

    def __init__(self, code: int, cls: str, text: str):
        super().__init__(f"{cls or 'error'} ({code}): {text}")
        self.code, self.cls, self.text = code, cls, text


_PRIMARY_ROOT_CACHE: dict[Path, Path] = {}


def _primary_root(repo: Path) -> Path:
    """Resolve and cache the primary checkout root using deadline-aware integrate.git() so cold
    lookups inside candidate_clock() preserve TimeoutExpired semantics."""
    resolved = repo.resolve()
    cached = _PRIMARY_ROOT_CACHE.get(resolved)
    if cached is not None and cached.exists():
        return cached
    r = git(resolved, "rev-parse", "--path-format=absolute", "--git-common-dir", check=False)
    if r.returncode == 0 and r.stdout.strip():
        primary = Path(r.stdout.strip()).resolve().parent
        _PRIMARY_ROOT_CACHE[resolved] = primary
        return primary
    return resolved


def bus(repo: Path, *args: str) -> dict:
    """One lane bus verb, run with `repo`'s `lane_bus.py` against the primary checkout (the bus authorizes
    the orchestrator by its working directory). When `integrate.py` runs from a linked worktree (such as the
    mechanics lane or a tools checkout), resolving the primary checkout for `cwd` and `--repo-root` keeps live
    bus operations authorized without touching the primary working tree. Its JSON on success; BusRefused
    otherwise."""
    # A timeout (the candidate's clock or the verb's own limit) is never a refusal: the verb may have written,
    # so the caller settles the member from its record (Live.assemble, Live._settle), never from the verb.
    primary = _primary_root(repo)
    script = repo / "scripts" / "lane_bus.py"
    if not script.is_file():
        script = primary / "scripts" / "lane_bus.py"
    timeout = _clock_left(BUS_SECS, ["lane_bus.py", *args])
    try:
        r = subprocess.run([sys.executable, str(script), "--repo-root", str(primary), *args],
                           cwd=primary, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise
    except OSError as exc:
        raise BusRefused(2, type(exc).__name__, str(exc)) from exc
    if r.returncode != 0:
        cls, text = "", (r.stderr or r.stdout).strip()
        try:
            err = json.loads(r.stderr.strip().splitlines()[-1])
            cls, text = str(err.get("class") or ""), str(err.get("error") or text)
        except (ValueError, IndexError, AttributeError):
            pass                                # fail-direction: an unreadable error is no BusError, so never a fix request
        raise BusRefused(r.returncode, cls, text[:2000])
    try:
        return json.loads(r.stdout or "{}")
    except ValueError:
        return {}


DISPOSE_VERBS = ("integrate-requeue", "integrate-defer", "integrate-reject")
JOURNAL_MAX = 1 << 20      # a journal names at most BATCH_MAX members; anything larger is damage


def read_journal(state: Path) -> dict | None:
    path = state / JOURNAL
    try:
        data = json.loads(lanes._read_record(path, JOURNAL_MAX).decode("utf-8"))
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as exc:
        raise Refused(f"the batch journal {path} is unreadable ({exc}); it needs a person") from None
    if not isinstance(data, dict) or not data.get("attempt") or not isinstance(data.get("members"), list):
        raise Refused(f"the batch journal {path} is malformed; it needs a person")
    return data


def write_journal(state: Path, data: dict) -> None:
    """Atomic: the journal is either the old one or the new one, never a torn write."""
    state.mkdir(parents=True, exist_ok=True)
    # A fresh name created exclusively: whatever sits at an old staging name (a FIFO included) is never opened.
    fd, tmp = tempfile.mkstemp(prefix=JOURNAL + ".", suffix=".tmp", dir=state)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(data, fh, indent=1, sort_keys=True)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp, state / JOURNAL)
    except BaseException:
        Path(tmp).unlink(missing_ok=True)
        raise


def _todo_readers():
    """The repository's own TODO readers: the fence-aware section slicer the stamp-region lint uses, and the
    todo-graph walker of the Implementation Order table (both layouts, Section or Order)."""
    for d in (ROOT / "scripts" / "overnight", ROOT / "scripts" / "todo-graph"):
        if str(d) not in sys.path:
            sys.path.insert(0, str(d))
    import build as todo_graph_build   # scripts/todo-graph/build.py
    import section_slice
    return section_slice, todo_graph_build


def _span_from_mask(lines: list[str], mask, n: int, slicer) -> tuple[int, int] | None:
    """[start, end) line indices of section `n` using an already-computed fence mask."""
    start = None
    for i, ln in enumerate(lines):
        if mask[i]:
            continue
        if start is None:
            m = slicer.SECTION_RE.match(ln)
            if m and int(m.group(1)) == n:
                start = i
            continue
        if slicer.SECTION_END_RE.match(ln):
            return start, i
    return None if start is None else (start, len(lines))


def _bounds_from_span(text: str, span: tuple[int, int] | None) -> tuple[int, int] | None:
    if span is None:
        return None
    lines = text.splitlines(keepends=True)        # the same line numbering the slicer used
    start = sum(len(x) for x in lines[:span[0]])
    end = start + sum(len(x) for x in lines[span[0]:span[1]])
    sep = re.search(r"\n---[ \t]*\s*$", text[start:end])
    return start, (start + sep.start() + 1) if sep else end


def section_bounds(text: str, section: str) -> tuple[int, int] | None:
    """The [start, end) offsets of section `section` in a TODO, as the section slicer reads it (up to the next
    level-two heading, fences and comments masked), its trailing `---` separator excluded."""
    slicer, _ = _todo_readers()
    return _bounds_from_span(text, slicer.section_span(text, int(section)))


def _order_row_line(text: str, section: str, scan=None) -> tuple[int, int, int]:
    """(line index, status column, row count) of section `section`'s Implementation Order row, read through the
    todo-graph walker in one scan; ValueError unless exactly one row names it and that row is open."""
    _, tg = _todo_readers()
    if scan is not None:
        rows = tg._walk_implementation_order(scan.views, scan.leaf_views, scan.mask, scan.in_blockquote,
                                             include_source=True)
        n_lines = len(scan.views)
    else:
        rows = tg.extract_implementation_order(text, include_source=True)
        n_lines = len(text.splitlines())
    hits = [r for r in rows if r.get("n") == int(section)]
    if len(hits) != 1:
        raise ValueError(f"section {section} has {len(hits)} implementation-order rows, not one")
    chosen = hits[0]
    if chosen.get("status") not in (" ", "/"):
        raise ValueError(f"section {section}'s implementation-order row is not open")
    line, col = chosen.get("line"), chosen.get("status_col")
    if col is None or line is None or line >= n_lines:
        raise ValueError("the implementation-order table has no status column")
    return line, col, len(rows)


# A handoff in one of these states has an outcome no journal has to finish.
SETTLED_STATES = ("ready", "rejected", "landed", "superseded", "fix-requested")
KNOWN_STATES = SETTLED_STATES + ("integrating", "rolling-back")
# An attempt id as the bus accepts one at begin (lane_bus.ATTEMPT_RE, the one contract): anything else in the
# field is damage, never evidence that another attempt took the handoff over.
ATTEMPT_RE = lane_bus.ATTEMPT_RE


def _attempt_id(value) -> str | None:
    return value if isinstance(value, str) and ATTEMPT_RE.fullmatch(value) else None


def _finite_pos(value) -> bool:
    """True for a finite positive number (never a bool, NaN, +/-inf, or an integer too large for float)."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(value) and value > 0
    except OverflowError:
        return False


def _delivered(value) -> bool | None:
    """The bus's notification marker read as evidence: True for the finite positive timestamp it writes after
    posting, False for none yet, None for anything else (damage or numeric overflow proves neither)."""
    if value is None:
        return False
    if _finite_pos(value):
        return True
    return None


def _archived_attempt(h: dict, attempt: str) -> bool:
    """True when `h['attempts']` holds a valid archive entry proving `attempt` was archived/superseded."""
    attempts = h.get("attempts")
    if not isinstance(attempts, list) or not _attempt_id(attempt):
        return False
    for entry in attempts:
        if (isinstance(entry, dict) and entry.get("attempt") == attempt
                and _finite_pos(entry.get("archived_at"))
                and isinstance(entry.get("reason"), str) and bool(entry["reason"].strip())):
            return True
    return False


def journal_step(h: dict | None, attempt: str) -> str:
    """What a handoff's bus record says is left for attempt `attempt`, the one rule the journal's recovery and a
    failed begin both read (each used its own until 2026-12-05, and an ambiguous record read as settled twice):
    `defer` or `requeue` (an intent of this attempt to finish), `return` (still integrating on this attempt),
    `announce` (rejected on this attempt, its fix request not sent), `settled` (positive evidence that nothing is
    left: an archived attempt, a valid different attempt, a completed disposition, or a non-rejected settled state),
    else `unknown`: no record, no state, ambiguous ownership on an unfinished rejection, or this attempt in a state
    with no step. Only `unknown` keeps a journal and refuses the build."""
    if not isinstance(h, dict) or h.get("state") not in KNOWN_STATES:
        return "unknown"                           # no record, no state, or one this rule does not know
    intent = h.get("requeue_intent") or {}
    if intent:
        if isinstance(intent, dict) and intent.get("attempt") == attempt:
            return "defer" if intent.get("route") == "main" else "requeue"
        return "unknown"                           # another attempt's unfinished intent: not this journal's to settle
    st, raw = h["state"], h.get("attempt")
    at = _attempt_id(raw)
    if raw not in (None, "") and at is None:
        return "unknown"                           # a damaged attempt field proves nothing
    if at == attempt:
        if st == "integrating":
            return "return"
        if st == "rejected":
            return {False: "announce", True: "settled"}.get(_delivered(h.get("notified_at")), "unknown")
        return "settled" if st in SETTLED_STATES else "unknown"
    if _archived_attempt(h, attempt):
        return "settled"                           # archived before a legal takeover (pre-upgrade or later)
    if at:
        return "settled"                           # another valid attempt owns it now
    if st == "rejected":
        # Missing/empty attempt on a rejection: settled only when delivery is positively complete.
        return "settled" if _delivered(h.get("notified_at")) is True else "unknown"
    if st in SETTLED_STATES:
        return "settled"                           # never begun on this attempt
    return "unknown"


def _rel_parts(rel: str) -> list[str]:
    """The components of a path relative to a checkout; ValueError for an absolute path, `..`, `.` or an empty
    component, which could name something outside it."""
    parts = rel.split("/")
    if rel.startswith("/") or any(x in ("", ".", "..") for x in parts):
        raise ValueError(f"{rel!r} is not a plain path inside the checkout")
    return parts


def _dir_nofollow(root: Path, parts: list[str], create: bool) -> int:
    """A descriptor for `root/<parts>`, every directory below `root` opened without following a link (a link
    on the path is OSError, never a step elsewhere); `create` makes the missing ones."""
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in parts:
            if create:
                try:
                    os.mkdir(part, 0o755, dir_fd=fd)
                except FileExistsError:
                    pass
            nxt = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            os.close(fd)
            fd = nxt
    except BaseException:
        os.close(fd)
        raise
    return fd


TODO_MAX = 8 << 20          # the largest TODO is under 1 MiB (2026-12-05); a larger one is not stamped


def read_nofollow(root: Path, rel: str, limit: int = TODO_MAX) -> bytes:
    """The bytes of the regular file `root/rel`, reached without following a link and never blocking (a FIFO at
    the name is refused, not waited on): OSError for a link on the path or at the name, for anything but a
    regular file, or for one larger than `limit`; ValueError for a path that leaves the checkout."""
    parts = _rel_parts(rel)
    fd = _dir_nofollow(root, parts[:-1], create=False)
    try:
        f = os.open(parts[-1], os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=fd)
        with os.fdopen(f, "rb") as fh:
            if not stat.S_ISREG(os.fstat(fh.fileno()).st_mode):
                raise OSError(f"{rel} is not a regular file")
            data = fh.read(limit + 1)
            if len(data) > limit:
                raise OSError(f"{rel} is larger than {limit} bytes")
            return data
    finally:
        os.close(fd)


def write_nofollow(root: Path, rel: str, data: bytes) -> None:
    """Write `data` as a new file at `root/rel`, opening every directory below `root` without following a link
    and creating the file exclusively: a link anywhere on the path is OSError, never a write elsewhere."""
    parts = _rel_parts(rel)
    fd = _dir_nofollow(root, parts[:-1], create=True)
    try:
        try:
            os.unlink(parts[-1], dir_fd=fd)
        except FileNotFoundError:
            pass
        out = os.open(parts[-1], os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644,
                      dir_fd=fd)
        with os.fdopen(out, "wb") as f:
            f.write(data)
    finally:
        os.close(fd)


def stamp_text(text: str, section: str, verified: str, quality: str) -> str:
    """The TODO with section `section` stamped: its implementation-order box flipped to [x] and the two stamp
    lines appended to its body. ValueError when the section, its row or an open box is missing, when the
    section already carries a stamp (a handoff stamps a section once), or when the document has an unclosed
    fence or comment, so no boundary in it can be trusted."""
    _, tg = _todo_readers()
    try:
        return _stamp_text(text, section, verified, quality)
    except tg._cs.UnclosedDocument as exc:
        raise ValueError(f"the TODO cannot be read structurally: {exc}") from None


def _stamp_lines(text: str, start: int, end: int, mask=None, lines: list[str] | None = None) -> list[str]:
    """The stamp lines on structural lines of text[start:end] (a section): a fenced or commented example is not
    one."""
    if lines is None:
        lines = text.splitlines()
    if mask is None:
        slicer, _ = _todo_readers()
        mask = slicer._fence().fence_scan(lines).mask
    first = len(text[:start].splitlines())
    span = range(first, min(len(lines), first + len(text[start:end].splitlines())))
    return [lines[i] for i in span if not mask[i] and STAMP_LINE.match(lines[i])]


def _stamped(text: str, start: int, end: int, mask=None, lines: list[str] | None = None) -> bool:
    return bool(_stamp_lines(text, start, end, mask=mask, lines=lines))


def _stamp_text(text: str, section: str, verified: str, quality: str) -> str:
    slicer, tg = _todo_readers()
    lines = text.splitlines(keepends=True)
    plain = [ln.rstrip("\r\n") for ln in lines]
    scan = tg._cs.fence_scan(plain)
    scan.require_closed()
    span = _span_from_mask(plain, scan.mask, int(section), slicer)
    if span is None:
        raise ValueError(f"no section {section} in the TODO")
    s_start, s_end = span
    # Exclude trailing `---` separator (and blank lines after it) from the stamp insertion point.
    ins = s_end
    while ins > s_start and not plain[ins - 1].strip():
        ins -= 1
    if ins > s_start and re.fullmatch(r"---[ \t]*", plain[ins - 1]):
        ins -= 1
    if any(not scan.mask[i] and STAMP_LINE.match(plain[i]) for i in range(s_start, ins)):
        raise ValueError(f"section {section} already carries a stamp")
    line, col, _ = _order_row_line(text, section, scan=scan)
    row = lines[line]
    content = plain[line]
    parts = content.split("|")
    cell = parts[col + 1] if col + 1 < len(parts) else ""
    if not re.search(r"\[[ /]\]", cell):
        raise ValueError(f"section {section}'s status cell {cell.strip()!r} holds no open box")
    parts[col + 1] = re.sub(r"\[[ /]\]", "[x]", cell, count=1)
    lines[line] = "|".join(parts) + row[len(content):]
    body_end = ins
    while body_end > s_start and lines[body_end - 1] == "\n":
        body_end -= 1
    if body_end > s_start:
        lines[body_end - 1] = lines[body_end - 1].rstrip("\n")
    lines[body_end:ins] = [f"\n\n> **Verified:** {verified}\n> **Quality reviewed:** {quality}\n\n"]
    return "".join(lines)


def _write_artifact_atomic(path: Path, text: str) -> None:
    """Write an artifact via temp-file + write-all loop + os.replace so a short os.write or interruption never
    publishes a truncated file."""
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    tmp = Path(tmp_name)
    try:
        try:
            view = memoryview(text.encode("utf-8"))
            while view:
                written = os.write(fd, view)
                if written <= 0:
                    raise OSError(f"short write while materializing artifact {path.name}")
                view = view[written:]
        finally:
            os.close(fd)
        os.replace(tmp, path)
    except Exception:
        with contextlib.suppress(OSError):
            tmp.unlink(missing_ok=True)
        raise


def _ensure_artifact_intact(path: Path, expected_text: str) -> None:
    """Materialize PATH atomically if missing OR if its contents are truncated/incomplete compared to EXPECTED_TEXT."""
    try:
        if path.is_file() and path.read_text(encoding="utf-8", errors="replace") == expected_text:
            return
    except OSError:
        pass
    _write_artifact_atomic(path, expected_text)


class Live(Cycle):
    """The live build (section 28 of the lanes roadmap): one stamped candidate from the ready handoffs, built in
    the integrator's own worktree through the bus verbs. It never pushes; the journal marked `built` hands the
    candidate to Lander (section 24), and a `build` run alone returns every journaled member at its next start."""

    def __init__(self, repo: Path, wt: Path, state: Path, sandbox, runner=None,
                 budget: float = verify_tier.DEFAULT_BUDGET, commit_hooks: Path | None = None,
                 plan_sync: list[str] | None = None, today: str | None = None):
        super().__init__(repo, wt, state, sandbox, runner=runner, budget=budget)
        self.commit_hooks = commit_hooks           # None: the candidate's own .githooks
        self.plan_sync = plan_sync or [sys.executable, "scripts/todo-plan.py", "--sync", "--quiet"]
        self.today = today or time.strftime("%Y-%m-%d")
        self.attempt = ""
        self.settled: dict[str, str] = {}          # member id -> the disposition the bus took
        self.pending: dict[str, dict] = {}         # member id -> a disposition sent but not yet seen written
        self.conflicted: list[dict] = []           # begun members whose pick conflicted, not yet settled
        self.outcomes: list[dict] = []

    # -- the record: live outcomes go to the run log, never the shadow ledger
    def record(self, handoff: dict, verdict: str, reason: str, members: list[dict], **extra) -> None:
        obs = {"handoff": handoff["id"], "verdict": verdict, "reason": reason,
               "members": [m["id"] for m in members], **extra}
        self.outcomes.append(obs)
        log(self.state, f"live {handoff['id']} {verdict} ({reason}) on {self.base[:12]} with {obs['members']}")

    # -- bus dispositions
    def _dispose(self, h: dict, args: list[str], disposition: str) -> None:
        """Every member disposition goes through here. A verb past its own limit may still have written (an
        intent, a rejection whose fix request was not sent), so the member is settled from its record by the
        journal's own routine; only a spent candidate clock propagates, for the batch's expiry recovery."""
        mid, why = h["id"], f"the bus did not answer {args[0]} in time"
        self._pend(mid, {"args": list(args), "head_sha": h.get("head_sha")})
        try:
            bus(self.repo, *args)
        except subprocess.TimeoutExpired:
            if clock_spent():
                raise                              # the batch's expiry recovery replays it from the journal
            problem = self._settle(mid, read_handoffs(self.repo).get(mid), why)   # sent again while unwritten
            if problem:                            # the journal keeps the disposition for the next start
                raise Refused(f"{why}, and {problem}") from None
            self.settled[mid] = f"settled: {why}"
            return
        self._pend(mid, None)
        self.settled[mid] = disposition

    def _pend(self, mid: str, entry: dict | None) -> None:
        """Record (or clear) a member's disposition in the batch journal before (after) the bus is asked, so a
        verb that never answers is finished by recovery with its own arguments, never turned into a requeue."""
        if entry is None:
            self.pending.pop(mid, None)
        else:
            self.pending[mid] = entry
        j = read_journal(self.state)
        if not j or j.get("attempt") != self.attempt:
            return                                 # no batch in flight: nothing for a restart to replay
        rows = [m for m in j["members"] if isinstance(m, dict) and m.get("id") == mid]
        if not rows:
            rows = [{"id": mid}]
            j["members"].append(rows[0])
        for m in rows:
            if entry is None:
                m.pop("dispose", None)
            else:
                m["dispose"] = entry
        write_journal(self.state, j)

    def _pend_all(self, entries: dict[str, dict]) -> None:
        """Atomically persist multiple member dispositions in the batch journal before invoking any bus verb,
        so a crash between two acted rejections still replays every remaining rejection on recovery."""
        if not entries:
            return
        for mid, entry in entries.items():
            self.pending[mid] = entry
        j = read_journal(self.state)
        if not j or j.get("attempt") != self.attempt:
            return
        by_id = {m.get("id"): m for m in j["members"] if isinstance(m, dict) and m.get("id")}
        for mid, entry in entries.items():
            row = by_id.get(mid)
            if row is None:
                row = {"id": mid}
                j["members"].append(row)
                by_id[mid] = row
            row["dispose"] = entry
        write_journal(self.state, j)

    def _unwritten(self, rec: dict | None, args: list[str]) -> bool:
        """The record shows a disposition verb wrote nothing: still integrating on this attempt with no intent, or,
        for a member never begun, still ready."""
        if "--attempt" in args:
            return journal_step(rec, self.attempt) == "return"
        return isinstance(rec, dict) and rec.get("state") == "ready" and not rec.get("requeue_intent")

    def _requeue(self, h: dict, reason: str) -> None:
        args = ["integrate-requeue", h["id"], "--attempt", self.attempt, "--reason", reason]
        if h.get("solo"):
            args.append("--solo")
        self._dispose(h, args, "requeued")

    def _defer(self, h: dict, kind: str, exc: BusRefused) -> None:
        self._dispose(h, ["integrate-defer", h["id"], "--attempt", self.attempt, "--kind", kind, "--reason",
                          f"integrate-import refused ({exc.code}): main reviews the section", "--detail", exc.text],
                      f"deferred:{kind}")

    def _reject(self, h: dict, stage: str, reason: str, artifact: str | None = None, begun: bool = True) -> None:
        args = ["integrate-reject", h["id"], "--stage", stage, "--reason", reason]
        if artifact:
            args += ["--artifact", artifact]
        if begun:
            args += ["--attempt", self.attempt, "--tree", str(self.wt)]
        self._dispose(h, args, f"rejected:{stage}")

    def _artifact(self, h: dict, stage: str, text: str) -> str:
        d = self.state / "artifacts"
        d.mkdir(parents=True, exist_ok=True)
        path = d / f"{h['id']}-{stage}-{time.strftime('%Y%m%dT%H%M%S')}.log"
        path.write_text(text, encoding="utf-8")
        return str(path)

    # -- reconciling a journal a killed build left
    def reconcile(self) -> None:
        j = read_journal(self.state)
        if j is None:
            return
        if j.get("phase") in OWNED_PHASES:
            # A push may have published the candidate: only the landing step (`land`) settles it, with CI.
            raise Refused(f"the journal of attempt {j.get('attempt')} is at {j.get('phase')!r}: the landing step "
                          "owns it, so `integrate.py land` advances it")
        attempt, hos, unsettled = str(j["attempt"]), read_handoffs(self.repo), []
        self.attempt = attempt
        self.pending = {str(m.get("id")): m["dispose"] for m in j["members"]
                        if isinstance(m, dict) and "dispose" in m}
        for m in j["members"]:
            mid = str(m.get("id") or "") if isinstance(m, dict) else ""
            problem = self._settle(mid, hos.get(mid), "the integrator restarted before the batch was pushed")
            if problem:
                unsettled.append(problem)
        if unsettled:
            raise Refused(f"the journal of attempt {attempt} could not be settled: {'; '.join(unsettled)}")
        (self.state / JOURNAL).unlink()
        log(self.state, f"reconciled attempt {attempt}: {len(j['members'])} member(s) returned")

    def _rebuilds(self) -> dict[str, int]:
        """The per-handoff rebuild record, {} when there is none. Unreadable, it is refused like a damaged journal:
        no handoff's count can be known, and guessing would reset or cap the wrong ones."""
        path = self.state / REBUILDS
        try:                                       # nonblocking and bounded, like the journal: a FIFO never waits
            d = json.loads(lanes._read_record(path, JOURNAL_MAX).decode("utf-8"))
        except FileNotFoundError:
            return {}
        except (OSError, ValueError) as exc:
            raise Refused(f"the rebuild record {path} is unreadable ({exc}); it needs a person") from None
        # Only what the writer emits: a count of 1 to PUSH_TRIES per handoff (never a bool, a float or text).
        if not isinstance(d, dict) or not all(isinstance(k, str) and type(v) is int and 1 <= v <= PUSH_TRIES
                                              for k, v in d.items()):
            raise Refused(f"the rebuild record {path} is malformed; it needs a person")
        return d

    def _spent(self, ids) -> int:
        """The most rebuilds any of these handoffs' batches spent."""
        d = self._rebuilds()
        return max((d.get(str(i), 0) for i in ids), default=0)

    def _set_rebuilds(self, ids, tries: int | None) -> None:
        """Record `tries` for these handoffs (None clears them), durably and before anything that could stop."""
        d = self._rebuilds()
        keys = {str(i) for i in ids}
        if not tries and not keys & d.keys():
            return                                 # nothing of theirs to clear: no bus read, no lock
        # Only handoffs still ready or integrating keep a count: a landed or rejected one never rebuilds again, so
        # the record stays as small as the live queue and can never outgrow its own read bound.
        live = {i for i, h in read_handoffs(self.repo).items() if h.get("state") in ("ready", "integrating")}
        new = {k: v for k, v in d.items() if k not in keys and k in live} | ({k: tries for k in keys} if tries else {})
        if new == d and (self.state / REBUILDS).exists() == bool(new):
            return
        if not new:
            (self.state / REBUILDS).unlink(missing_ok=True)
            return
        tmp = self.state / f".{REBUILDS}.{os.getpid()}"
        tmp.write_text(json.dumps(new, sort_keys=True) + "\n")
        os.replace(tmp, self.state / REBUILDS)

    def _settle(self, mid: str, h: dict | None, why: str) -> str | None:
        """Finish what a member's record says is left for this attempt (journal_step): a pending deferral or
        requeue with its own parameters, a member still integrating returned (`why`), an unannounced rejection
        replayed. None once it is settled; otherwise why it is not, and the journal stays."""
        if not h:                                  # no record to settle it against: keep the journal for a person
            return f"{mid or '?'}: no such handoff on the bus"
        attempt = self.attempt
        pend = self.pending.get(mid)
        if pend is not None:
            args = pend.get("args") if isinstance(pend, dict) else None
            if not (isinstance(args, list) and len(args) > 1 and all(isinstance(a, str) for a in args)
                    and args[0] in DISPOSE_VERBS and args[1] == mid):
                return f"{mid}: its recorded disposition is damaged"
            if pend.get("head_sha") == h.get("head_sha") and self._unwritten(h, args):
                art_path_s = pend.get("artifact_path")
                art_text = pend.get("artifact_text")
                if isinstance(art_path_s, str) and art_path_s and isinstance(art_text, str):
                    _ensure_artifact_intact(Path(art_path_s), art_text)
                try:                               # the disposition never wrote: send it, never a requeue
                    bus(self.repo, *args)
                except BusRefused as exc:
                    if exc.code != BUS_STALE:
                        return f"{mid}: {exc}"
                    # BUS_STALE can also come from a damaged attempt_tree on the same attempt: re-read to verify.
                    h = read_handoffs(self.repo).get(mid)
                    if journal_step(h, attempt) != "settled":
                        return f"{mid}: {exc}"
                except subprocess.TimeoutExpired:
                    if clock_spent():
                        raise
                    h = read_handoffs(self.repo).get(mid)   # it may have written before its answer was lost
                    if not h or self._unwritten(h, args):
                        return f"{mid}: the bus did not answer the recorded {args[0]} in time"
                    pend = None                    # it wrote: what is left is read from the record below
                if pend is not None:
                    self._pend(mid, None)
                    return None
            # Only clear the pending disposition once the record positively shows it wrote or moved on:
            # an ambiguous ("unknown") record keeps the pending action intact until repaired.
            if journal_step(h, attempt) != "unknown":
                self._pend(mid, None)
        intent = h.get("requeue_intent") or {}
        step = journal_step(h, attempt)
        try:
            if step == "defer":
                bus(self.repo, "integrate-defer", h["id"], "--attempt", attempt, "--kind",
                    str(intent.get("defer_reason")), "--reason", str(intent.get("reason") or "deferred"),
                    "--detail", str(intent.get("detail") or ""))
            elif step == "requeue":
                bus(self.repo, "integrate-requeue", h["id"], "--attempt", attempt, "--reason",
                    str(intent.get("reason") or ""), *(["--solo"] if intent.get("solo") else []))
            elif step == "return":
                bus(self.repo, "integrate-requeue", h["id"], "--attempt", attempt, "--reason", why,
                    *(["--solo"] if h.get("solo") else []))
            elif step == "announce":
                bus(self.repo, "integrate-reject", h["id"], "--stage", str(h.get("reject_stage") or "stamp"),
                    "--reason", str(h.get("reject_reason") or "rejected"), "--attempt", attempt,
                    "--tree", str(h.get("attempt_tree") or self.wt))   # the tree the attempt is bound to
            elif step == "unknown":
                return f"{h['id']}: its record shows neither an outcome nor a step to finish"
        except BusRefused as exc:
            if exc.code != BUS_STALE:
                return f"{h['id']}: {exc}"
            # Only treat BUS_STALE as settled when the re-read record positively proves completion or takeover.
            if journal_step(read_handoffs(self.repo).get(mid), attempt) != "settled":
                return f"{h['id']}: {exc}"
        except subprocess.TimeoutExpired:
            if clock_spent():
                raise                              # the batch's expiry recovery settles every member
            # The verb may have finished before its answer was lost: the record, read once more, decides.
            if journal_step(read_handoffs(self.repo).get(mid), attempt) != "settled":
                return f"{h['id']}: the bus did not answer the {step} in time"
        return None

    def _settle_or_refuse(self, h: dict, why: str) -> None:
        problem = self._settle(h["id"], read_handoffs(self.repo).get(h["id"]), why)
        if problem:                                # the journal stays for the next start
            raise Refused(f"{why}, and {problem}")
        self.settled[h["id"]] = f"settled: {why}"

    # -- one member through the stamped chain
    def _head(self) -> str:
        return git(self.wt, "rev-parse", "HEAD").stdout.strip()

    def _undo(self, sha: str) -> None:
        """Back to `sha` through reset(): ownership checked, a killed git's index or HEAD lock removed, any pick
        aborted, the tree reset and cleaned."""
        reset(self.repo, self.wt, sha)

    def member(self, h: dict) -> bool:
        """Begin, pick, record, import, copy the rows, stamp, sync the plan and commit one handoff on the
        candidate's tip. True when its stamp commit is on HEAD; otherwise the candidate is back where it was and
        the bus holds the member's disposition."""
        hid, prev = h["id"], self._head()
        try:
            bus(self.repo, "integrate-begin", hid, "--tree", str(self.wt), "--attempt", self.attempt,
                "--base", self.base)
        except BusRefused as exc:
            step = journal_step(read_handoffs(self.repo).get(hid), self.attempt)   # the journal's own rule
            if step == "return":
                self._requeue(h, f"integrate-begin failed part way: {exc}")   # it began: return it whole
            elif step == "settled":
                self.settled[hid] = f"not begun: {exc}"
                log(self.state, f"live {hid} not begun: {exc}")
            else:                                  # anything else: the journal stays for the next start
                raise Refused(f"integrate-begin of {hid} failed ({exc}) and its record shows neither outcome")
            return False
        try:
            if not pick(self.wt, h, self.hooks):
                self.conflicted.append(h)          # judged alone on the base once the candidate is built
                return False
        except PickError as exc:
            self._undo(prev)
            self._requeue(h, str(exc))
            return False
        shas = git(self.wt, "rev-list", "--reverse", f"{prev}..HEAD").stdout.split()
        try:
            if not shas:
                raise BusRefused(2, "BusError", "the pick made no commit")
            bus(self.repo, "integrate-record", hid, "--shas", ",".join(shas), "--tree", str(self.wt),
                "--attempt", self.attempt)
        except BusRefused as exc:
            self._undo(prev)
            if exc.cls == "BusError":                  # the bus's own decision: these picks are not the change
                self._reject(h, "record", f"the picks on {self.base[:12]} are not the reviewed change ({exc.text}); "
                             f"rebase onto {self.base} and hand off again")
            else:                                      # a read failed: nothing was decided against the worker
                self._requeue(h, f"integrate-record failed on a read: {exc}")
            return False
        manifest = self.repo / REVIEWS / "manifest.jsonl"
        try:
            pre_size = manifest.stat().st_size
        except OSError:
            pre_size = 0
        try:
            imp = bus(self.repo, "integrate-import", hid, "--tree", str(self.wt), "--attempt", self.attempt)
        except BusRefused as exc:
            self._undo(prev)
            if exc.code == BUS_RETRY:
                self._requeue(h, f"integrate-import must wait: {exc.text}")
            else:
                self._defer(h, "manifest-damage" if exc.code == BUS_DAMAGE else "chain", exc)
            return False
        try:
            rows = self._imported_rows(hid, [str(j) for j in imp.get("imported") or []],
                                       imp_rows=imp.get("rows"), status=str(imp.get("status") or ""),
                                       offset=pre_size)
        except OSError as exc:                     # the evidence could not be read: nothing against the worker
            self._undo(prev)
            self._requeue(h, f"main's manifest could not be read for the stamp: {exc}")
            return False
        return self._stamp(h, prev, str(imp.get("moved_to") or shas[-1]), rows)

    def _stamp(self, h: dict, prev: str, moved_to: str, rows: list[dict]) -> bool:
        hid, todo, section = h["id"], str(h.get("todo_file") or ""), str(h.get("section") or "")
        counts = {k: len({r.get("jobId") for r in rows if r.get("kind") == k}) for k in KINDS}
        quality = (f"{self.today} | Codex manifest rows imported from handoff `{hid}`: "
                   + ", ".join(f"{k} {counts[k]}" for k in KINDS if counts[k]))
        verified = (f"{self.today} | commit `{moved_to[:9]}` | integrated by the scripted integrator from handoff "
                    f"`{hid}` ({h.get('lane') or 'a worker lane'}), the reviewed range "
                    f"`{str(h.get('base_sha'))[:9]}..{str(h.get('head_sha'))[:9]}` carried by integrate-import")
        try:
            # Only the candidate's own regular file: a TODO that is a link, or sits under one, could name main's.
            text = read_nofollow(self.wt, todo).decode("utf-8")
            stamped = stamp_text(text, section, verified, quality).encode("utf-8")
            write_nofollow(self.wt, todo, stamped)
            picked = self._head()                  # pinned: every later check is against what the host made
            git(self.wt, "add", "--", todo)        # staged by the host, under the checkout's own conversion rules
            entry = self._entry(todo)
        except (OSError, ValueError) as exc:
            self._undo(prev)
            self._reject(h, "stamp", f"{todo} section {section} cannot be stamped: {exc}")
            return False
        msg = f"integrator: stamp {todo} section {section} (handoff {hid})\n"
        snap_bytes = "".join(json.dumps(r, sort_keys=True) + "\n" for r in rows).encode("utf-8")
        snap_fd, snap_name = tempfile.mkstemp(prefix="stamp-manifest-", dir=self.state)
        snap_path = Path(snap_name)
        try:
            with os.fdopen(snap_fd, "wb") as f:
                f.write(snap_bytes)
            receipt_box: list[str] = []
            if self.sandbox:
                # Host-owned receipt snapshot bound read-only at the hook's expected path, so neither plan_sync
                # nor any commit hook can alter or unlink the receipts consumed by the stamp gate.
                write_nofollow(self.wt, f"{REVIEWS}/manifest.jsonl", b"")
                receipt_box = ["--ro-bind", str(snap_path), str(self.wt.resolve() / REVIEWS / "manifest.jsonl")]
            else:
                write_nofollow(self.wt, f"{REVIEWS}/manifest.jsonl", snap_bytes)
            sync = self._sandboxed(self.plan_sync, extra_box=receipt_box)
            refused = None
            if sync.returncode == 0:
                refused = self._check_policy_files()
                if refused is None:
                    git(self.wt, "add", "-u")
                    if not self.sandbox:
                        write_nofollow(self.wt, f"{REVIEWS}/manifest.jsonl", snap_bytes)
                    refused = self._commit_hooks(msg, extra_box=receipt_box)
                if refused is None:
                    # Host-controlled affirmative receipt judgment against the host-owned snapshot path and
                    # pinned picked commit: immune to any candidate ancestor rename or skipped gate script.
                    refused = self._judge_receipts(snap_path, picked, todo, section)
        except (subprocess.TimeoutExpired, ToolUnsettled, OSError) as exc:   # not finished: nothing decided
            if isinstance(exc, subprocess.TimeoutExpired) and clock_spent():
                raise                              # the candidate's clock: the build settles every member
            self._undo(prev)
            self._requeue(h, f"a stamp tool did not finish ({type(exc).__name__}: {exc})")
            return False
        finally:
            snap_path.unlink(missing_ok=True)
        if sync.returncode != 0:
            self._undo(prev)
            art = self._artifact(h, "plan", sync.stdout + sync.stderr)
            self._reject(h, "stamp", f"the plan check refuses the stamp of {todo} section {section}", art)
            return False
        if refused is None:
            refused = self._stamp_bound(picked, todo, entry)
        if refused is not None:
            self._undo(prev)
            art = self._artifact(h, "commit", refused)
            self._reject(h, "stamp", f"the commit gates refuse the stamp of {todo} section {section}", art)
            return False
        # The gates ran above, sandboxed; the commit itself runs no hook (the empty hooks path).
        git(self.wt, "-c", f"core.hooksPath={self.hooks}", "commit", "-q", "--no-verify", "-m", msg.strip())
        try:
            counted = self._count_refresh(picked, self._head(), msg.strip())
        except (subprocess.TimeoutExpired, ToolUnsettled, OSError) as exc:
            if isinstance(exc, subprocess.TimeoutExpired) and clock_spent():
                raise
            self._undo(prev)
            self._requeue(h, f"the count refresh did not finish ({type(exc).__name__}: {exc})")
            return False
        if counted is not None:
            self._undo(prev)
            art = self._artifact(h, "commit", counted)
            self._reject(h, "stamp", f"the count refresh refuses the stamp of {todo} section {section}", art)
            return False
        self._scrub()                              # what this member's tools left is not the next member's tree
        return True

    def _entry(self, rel: str) -> tuple[str, str] | None:
        """(mode, object id) of `rel`'s stage-zero index entry, or None: ids only, never the blob."""
        f = git(self.wt, "ls-files", "--stage", "-z", "--", rel).stdout.split("\0")[0].split()
        return (f[0], f[1]) if len(f) >= 4 and f[2] == "0" else None

    def _plan_files(self, treeish: str) -> list[str]:
        """What `todo-plan.py --sync` rewrites in `treeish`: the plan and every track beside it that the tree
        already tracks (a file the sandboxed sync creates is never one of them)."""
        raw = git(self.repo, "ls-tree", "-z", "--name-only", treeish, "--", "todo/", raw=True).stdout
        names = [os.fsdecode(b) for b in raw.split(b"\0") if b]
        tracks = sorted(n for n in names if n != PLAN and n.count("/") == 1
                        and fnmatch.fnmatchcase(n.rsplit("/", 1)[1], TRACK_GLOB))
        return [PLAN, *tracks]

    def _stamp_bound(self, picked: str, todo: str, entry: tuple[str, str] | None) -> str | None:
        """What the stamp commit would carry, checked against the host's pins after every candidate tool ran:
        HEAD still the picked commit, and the index differing from it only in the TODO (exactly the entry the
        host staged), the plan and the tracks the picked commit holds. A reason when it does not, else None."""
        if self._head() != picked:
            return "the stamp tools moved HEAD"
        names = [os.fsdecode(b) for b in git(self.wt, "diff", "--cached", "--no-renames", "--name-only", "-z", picked, raw=True).stdout.split(b"\0") if b]
        allowed = {todo, *self._plan_files(picked)}
        extra = sorted(n for n in names if n and n not in allowed)
        if extra:
            safe = ", ".join(n.encode("utf-8", "surrogateescape").decode("utf-8", "backslashreplace") for n in extra)
            return "the stamp tools changed paths beyond the section and the plan: " + safe
        if entry is None or self._entry(todo) != entry:
            return f"the stamp tools changed {todo} beyond the stamp the integrator wrote"
        return None

    def _plumb(self, args: list[str], index: Path | None = None, data: bytes | None = None) -> str:
        """One git plumbing call on the candidate, bounded by the clock; its stdout, stripped. Raises
        CalledProcessError on failure."""
        env = dict(os.environ, GIT_INDEX_FILE=str(index)) if index else None
        r = subprocess.run(["git", "-C", str(self.wt), *args], input=data, capture_output=True, env=env,
                           timeout=_clock_left(GIT_SECS, ["git", *args]), check=True)
        return r.stdout.decode("utf-8", "replace").strip()

    def _stuck_is_held(self, name: str, argv: list[str], tip: str) -> subprocess.CompletedProcess:
        """A rollback's sandboxed tool: one that never settles is ToolStuck (held), the worktree back at `tip`."""
        try:
            return self._sandboxed(argv)
        except (subprocess.TimeoutExpired, ToolUnsettled) as exc:
            reset(self.repo, self.wt, tip)
            raise ToolStuck(f"{name} did not settle ({exc})") from None

    def _count_refresh(self, picked: str, stamp: str, msg: str, stuck_at: str | None = None) -> str | None:
        """The repository's count refresh on the stamp commit: its post-commit in strict mode, run sandboxed,
        writes COUNT.md and README.md to files the host names, and the host builds the amend itself from the
        stamp's tree with those two entries replaced, parented on the picked commit. A reason when the refresh
        fails, moves HEAD or the amend would change anything else, else None."""
        hooks = self.commit_hooks or (self.wt / ".githooks")
        post = hooks / "post-commit"
        tracked = {n for n in COUNTED if git(self.wt, "ls-tree", "--name-only", stamp, "--", n).stdout.strip()}
        if not (post.is_file() and os.access(post, os.X_OK)):
            return f"the candidate tracks {', '.join(sorted(tracked))} but has no count refresh" if tracked else None
        out = f".integrator-count-{os.urandom(6).hex()}"
        write_nofollow(self.wt, f"{out}/.keep", b"")
        names = {"COUNT.md": f"{out}/COUNT.md", "README.md": f"{out}/README.md"}
        argv = ["env", "-u", "GIT_INDEX_FILE", "COUNT_STRICT=1", f"COUNT_OUT={self.wt / names['COUNT.md']}",
                f"README_OUT={self.wt / names['README.md']}", str(post)]
        # `stuck_at`: a rollback's refresh, held when it never settles; a build's stays the build's to judge
        r = self._sandboxed(argv) if stuck_at is None else self._stuck_is_held("the count refresh", argv, stuck_at)
        if r.returncode != 0:
            return f"post-commit exited {r.returncode}\n{r.stdout}{r.stderr}"
        if self._head() != stamp:
            return "the count refresh moved HEAD"
        index = Path(self._plumb(["rev-parse", "--absolute-git-dir"])) / f"integrator-count-{os.urandom(6).hex()}"
        try:
            self._plumb(["read-tree", stamp], index)
            for name, rel in names.items():
                try:
                    data = read_nofollow(self.wt, rel)
                except FileNotFoundError:
                    if name == "COUNT.md" or name in tracked:
                        return f"the count refresh wrote no {name}"
                    continue
                blob = self._plumb(["hash-object", "-w", "--stdin"], data=data)
                mode = (git(self.wt, "ls-tree", stamp, "--", name).stdout.split() or ["100644"])[0]
                if mode not in ("100644", "100755"):
                    return f"{name} is not a regular file in the stamp"
                self._plumb(["update-index", "--add", "--cacheinfo", f"{mode},{blob},{name}"], index)
            tree = self._plumb(["write-tree"], index)
        finally:
            index.unlink(missing_ok=True)
        if tree == self._plumb(["rev-parse", f"{stamp}^{{tree}}"]):
            return None                            # the counts did not change
        new = self._plumb(["commit-tree", tree, "-p", picked, "-m", msg])
        changed = self._plumb(["diff-tree", "-r", "--no-renames", "--name-only", stamp, new]).split()
        if sorted(set(changed) - set(COUNTED)):
            return "the count amend would change paths beyond COUNT.md and README.md"
        git(self.wt, "update-ref", "HEAD", new, stamp)
        git(self.wt, "reset", "--quiet", "--hard", new)
        return None

    def _scrub(self) -> None:
        """The candidate exactly at HEAD: tracked paths restored (a link a tool put in place of a directory
        included) and every untracked or ignored file removed, the receipt copy with it."""
        git(self.wt, "reset", "--quiet", "--hard", "HEAD")
        git(self.wt, "clean", "-ffdxq")

    def _sandboxed(self, argv: list[str], extra_box: list[str] = ()) -> subprocess.CompletedProcess:
        """Candidate code (the plan sync, a commit hook) in the check sandbox, its whole process group bounded in
        time (the candidate's clock) and in output: it can write the candidate and its private git dir, never
        main's receipts, the bus or a credential."""
        box = list(self.sandbox)
        if box:                                    # its own PID namespace: every descendant ends with it
            box.insert(1, "--unshare-pid")
            if extra_box:
                box.extend(extra_box)
        full = check_env() + box + argv
        return run_capped(full, self.wt, _clock_left(GIT_SECS, full))

    def _commit_hooks(self, msg: str, extra_box: list[str] = ()) -> str | None:
        """The candidate's commit gates (`pre-commit`, then `commit-msg` on the message), run sandboxed: their
        output when one refuses, else None."""
        hooks = self.commit_hooks or (self.wt / ".githooks")
        pre = hooks / "pre-commit"
        if pre.is_file() and os.access(pre, os.X_OK):
            r = self._sandboxed([str(pre)], extra_box=extra_box)
            if r.returncode != 0:
                return f"pre-commit exited {r.returncode}\n{r.stdout}{r.stderr}"
        cm = hooks / "commit-msg"
        if cm.is_file() and os.access(cm, os.X_OK):
            # A file the host creates exclusively under a name no candidate tool could know beforehand, outside
            # every path the sandbox writes: nothing a tool left behind can redirect this write.
            fd, name = tempfile.mkstemp(prefix="stamp-commit-msg-", dir=self.state)
            try:
                with os.fdopen(fd, "w", encoding="utf-8") as f:
                    f.write(msg)
                r = self._sandboxed([str(cm), name], extra_box=extra_box)
            finally:
                Path(name).unlink(missing_ok=True)
            if r.returncode != 0:
                return f"commit-msg exited {r.returncode}\n{r.stdout}{r.stderr}"
        return None

    def _check_policy_files(self) -> str | None:
        """Nonblocking regular-file check on candidate policy files read by the stamp gate and host judge, so a
        FIFO, link or oversized file left by candidate tools is refused promptly without spending the batch clock."""
        for rel in (".conclave/reviewers.toml", ".claude/state/review-owed.json"):
            try:
                read_nofollow(self.wt, rel, limit=1 << 20)
            except FileNotFoundError:
                continue
            except (OSError, ValueError) as exc:
                return f"candidate policy file {rel} is unreadable or not a regular file: {exc}"
        return None

    def _judge_receipts(self, snap_path: Path, picked: str, todo: str, section: str) -> str | None:
        """Affirmative host-side receipt judgment over the host-owned snapshot file and pinned `picked` commit.
        Validates candidate policy files nonblocking before launch, runs host code in isolated Python mode (`-I`)
        from `self.state` with a fixed trusted `sys.path` and PR_SET_PDEATHSIG on child processes so no Git read
        can outlive the judge if the candidate clock expires. Returns None on an affirmative pass, a refusal
        string on a completed negative judgment, and raises ToolUnsettled on any abnormal/indeterminate outcome."""
        policy_err = self._check_policy_files()
        if policy_err is not None:
            return policy_err
        code = (
            "import json, os, subprocess, sys\n"
            "from pathlib import Path\n"
            "hooks_dir, scripts_dir, wt, snap, todo, section, picked = sys.argv[1:8]\n"
            "sys.path.insert(0, hooks_dir)\n"
            "sys.path.insert(0, scripts_dir)\n"
            "import review_pin, section_commit_gate as gate\n"
            "gate._review_pin_path = lambda _root: None\n"
            "_indeterminate = []\n"
            "_proc_calls = [0]\n"
            "_orig_proc_run = gate._proc.run\n"
            "def _tracked_proc_run(cmd, *a, **kw):\n"
            "    _proc_calls[0] += 1\n"
            "    is_anc = (isinstance(cmd, (list, tuple)) and len(cmd) >= 3 and cmd[0] == 'git'\n"
            "              and 'merge-base' in cmd and '--is-ancestor' in cmd)\n"
            "    def _bad(rc):\n"
            "        return (rc not in (0, 1)) if is_anc else (rc in (126, 127) or rc < 0)\n"
            "    try:\n"
            "        res = _orig_proc_run(cmd, *a, **kw)\n"
            "    except (subprocess.TimeoutExpired, OSError) as exc:\n"
            "        _indeterminate.append(f'{cmd[0] if cmd else \"proc\"} read failed: {type(exc).__name__}')\n"
            "        raise\n"
            "    except subprocess.CalledProcessError as exc:\n"
            "        if _bad(exc.returncode):\n"
            "            _indeterminate.append(f'{cmd[0] if cmd else \"proc\"} launch failed: rc {exc.returncode}')\n"
            "        raise\n"
            "    if _bad(res.returncode):\n"
            "        _indeterminate.append(f'{cmd[0] if cmd else \"proc\"} launch failed: rc {res.returncode}')\n"
            "    return res\n"
            "gate._proc.run = _tracked_proc_run\n"
            "_orig_sub_run = subprocess.run\n"
            "def _tracked_sub_run(cmd, *a, **kw):\n"
            "    try:\n"
            "        res = _orig_sub_run(cmd, *a, **kw)\n"
            "    except (subprocess.TimeoutExpired, OSError) as exc:\n"
            "        _indeterminate.append(f'{cmd[0] if cmd else \"proc\"} read failed: {type(exc).__name__}')\n"
            "        raise\n"
            "    except subprocess.CalledProcessError as exc:\n"
            "        if exc.returncode in (126, 127) or exc.returncode < 0:\n"
            "            _indeterminate.append(f'{cmd[0] if cmd else \"proc\"} launch failed: rc {exc.returncode}')\n"
            "        raise\n"
            "    if res.returncode in (126, 127) or res.returncode < 0:\n"
            "        _indeterminate.append(f'{cmd[0] if cmd else \"proc\"} launch failed: rc {res.returncode}')\n"
            "    return res\n"
            "subprocess.run = _tracked_sub_run\n"
            "_orig_transition = review_pin.transition\n"
            "def _tracked_transition(root, base, head):\n"
            "    try:\n"
            "        return _orig_transition(root, base, head)\n"
            "    except review_pin.Refused as exc:\n"
            "        _indeterminate.append(f'transition read failed: {exc}')\n"
            "        raise\n"
            "review_pin.transition = _tracked_transition\n"
            "_orig_hook_left = gate._hook_left\n"
            "def _tracked_hook_left(timeout=10):\n"
            "    left = _orig_hook_left(timeout)\n"
            "    if left <= 0:\n"
            "        _indeterminate.append('gate deadline exhausted')\n"
            "    return left\n"
            "gate._hook_left = _tracked_hook_left\n"
            "_orig_commit_diff = gate._commit_diff\n"
            "def _tracked_commit_diff(root, mode, old, new, *paths):\n"
            "    key = (str(root), mode, old, new, paths)\n"
            "    if key in gate._commit_diffs:\n"
            "        return gate._commit_diffs[key]\n"
            "    before = _proc_calls[0]\n"
            "    out = _orig_commit_diff(root, mode, old, new, *paths)\n"
            "    if _proc_calls[0] == before:\n"
            "        _indeterminate.append('commit-diff budget exhausted')\n"
            "    return out\n"
            "gate._commit_diff = _tracked_commit_diff\n"
            "_orig_is_anc = gate._git_is_ancestor\n"
            "def _tracked_is_anc(root, sha, descendant_sha):\n"
            "    if not sha or not descendant_sha or sha == descendant_sha:\n"
            "        return _orig_is_anc(root, sha, descendant_sha)\n"
            "    key = (str(root), sha, descendant_sha)\n"
            "    if key in gate._ancestry:\n"
            "        return gate._ancestry[key]\n"
            "    before = _proc_calls[0]\n"
            "    out = _orig_is_anc(root, sha, descendant_sha)\n"
            "    if _proc_calls[0] == before:\n"
            "        _indeterminate.append('commit-diff budget exhausted')\n"
            "    return out\n"
            "gate._git_is_ancestor = _tracked_is_anc\n"
            "os.chdir(wt)\n"
            "receipts, readable = review_pin.newest_receipts(Path(snap), todo, section, tuple(gate._PASS_KINDS))\n"
            "issues = gate._three_pass_issues(Path(wt), section, receipts, readable, picked, todo=todo)\n"
            "wt_res = Path(wt).resolve()\n"
            "if any(p and (Path(p).resolve() == wt_res or wt_res in Path(p).resolve().parents) for p in sys.path):\n"
            "    print(json.dumps({'verdict': 'indeterminate', 'detail': 'candidate path leaked onto judge sys.path'}))\n"
            "    sys.exit(3)\n"
            "if _indeterminate:\n"
            "    print(json.dumps({'verdict': 'indeterminate', 'detail': '; '.join(_indeterminate)}))\n"
            "    sys.exit(3)\n"
            "if not readable or issues:\n"
            "    detail = '; '.join(issues) if issues else 'host receipt snapshot could not be read'\n"
            "    print(json.dumps({'verdict': 'refused', 'detail': f'host receipt judgment refused {todo} section {section}: {detail}'}))\n"
            "    sys.exit(2)\n"
            "print(json.dumps({'verdict': 'ok'}))\n"
        )
        argv = [sys.executable, "-I", "-c", code, str(ROOT / ".claude" / "hooks"), str(ROOT / "scripts"),
                str(self.wt), str(snap_path), todo, section, picked]
        bwrap = shutil.which("bwrap")
        if bwrap:
            # Own PID namespace: killing the judge on deadline expiry reaps every start_new_session Git child.
            argv = [bwrap, "--dev-bind", "/", "/", "--unshare-pid", "--die-with-parent", *argv]
        r = run_capped(argv, self.state, _clock_left(GIT_SECS, argv))
        try:
            payload = json.loads(r.stdout.strip()) if r.stdout.strip() else None
        except ValueError:
            payload = None
        if r.returncode == 0 and isinstance(payload, dict) and payload.get("verdict") == "ok":
            return None
        if (r.returncode == 2 and isinstance(payload, dict) and payload.get("verdict") == "refused"
                and isinstance(payload.get("detail"), str) and payload["detail"].strip()):
            return payload["detail"].strip()
        err = (r.stderr or r.stdout).strip()
        raise ToolUnsettled(f"host receipt judgment did not settle (exit {r.returncode}): {err}")

    MANIFEST_TAIL_CHUNK = 65536

    def _imported_rows(self, hid: str, jobs: list[str], imp_rows=None, status: str = "",
                       offset: int | None = None) -> list[dict]:
        """The rows main's manifest holds for the import's own jobs (`jobs`, as the import reported them: the
        plan, a completion its reconciliation answers, the passes at the integrated tip), the newest row of each
        job, in manifest order. Uses `imp_rows` directly when the bus supplies them; otherwise reads only the
        newly appended tail on `imported` or scans backward in bounded chunks from EOF, avoiding a full-manifest
        reparse on every stamp. OSError when the manifest cannot be read or a job's row is not in it."""
        if not jobs:
            raise OSError(f"main's manifest holds no imported row for any job of handoff {hid}")
        want = set(jobs)
        if isinstance(imp_rows, list):
            direct: dict[str, tuple[int, dict]] = {}
            for n, row in enumerate(imp_rows):
                if isinstance(row, dict) and row.get("imported_from") == hid:
                    jid = row.get("jobId")
                    if isinstance(jid, str) and jid in want:
                        direct[jid] = (n, row)
            if len(direct) == len(want):
                return [row for _n, row in sorted(direct.values(), key=lambda t: t[0])]
        newest: dict[str, tuple[int, dict]] = {}
        manifest = self.repo / REVIEWS / "manifest.jsonl"
        with open(manifest, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            # On `imported`, integrate-import just appended the rows after `offset`: read only the tail first.
            if status == "imported" and offset is not None and 0 < offset < size:
                f.seek(offset)
                cur = offset
                for raw in f.read().splitlines(keepends=True):
                    try:
                        row = json.loads(raw.decode("utf-8", "replace"))
                    except ValueError:
                        cur += len(raw)
                        continue
                    if isinstance(row, dict) and row.get("imported_from") == hid:
                        jid = row.get("jobId")
                        if isinstance(jid, str) and jid in want:
                            newest[jid] = (cur, row)
                    cur += len(raw)
                if len(newest) == len(want):
                    return [row for _p, row in sorted(newest.values(), key=lambda t: t[0])]
                newest.clear()
            # On `unchanged` (or when the tail missed a job), scan backward from EOF in bounded chunks until
            # every job's newest row is found; accumulate multi-chunk fragments and join once per record.
            pos = size
            carry_parts: list[bytes] = []
            while pos > 0 and len(newest) < len(want):
                _clock_left(GIT_SECS, ["_imported_rows", hid])
                start = max(0, pos - self.MANIFEST_TAIL_CHUNK)
                f.seek(start)
                chunk = f.read(pos - start)
                pos = start
                if pos > 0:
                    nl = chunk.find(b"\n")
                    if nl < 0:
                        carry_parts.append(chunk)
                        continue
                    next_carry = chunk[:nl]
                    tail = chunk[nl + 1:]
                    base = pos + nl + 1
                else:
                    next_carry = b""
                    tail = chunk
                    base = 0
                if carry_parts:
                    complete = tail + b"".join(reversed(carry_parts))
                    carry_parts.clear()
                else:
                    complete = tail
                if pos > 0 and next_carry:
                    carry_parts.append(next_carry)
                items: list[tuple[int, bytes]] = []
                cur = base
                for raw in complete.splitlines(keepends=True):
                    items.append((cur, raw))
                    cur += len(raw)
                for line_pos, raw in reversed(items):
                    try:
                        row = json.loads(raw.decode("utf-8", "replace"))
                    except ValueError:
                        continue
                    if isinstance(row, dict) and row.get("imported_from") == hid:
                        jid = row.get("jobId")
                        if isinstance(jid, str) and jid in want and jid not in newest:
                            newest[jid] = (line_pos, row)
                            if len(newest) == len(want):
                                break
        missing = [j for j in jobs if j not in newest]
        if missing:
            raise OSError(f"main's manifest holds no imported row for {missing} of handoff {hid}")
        return [row for _p, row in sorted(newest.values(), key=lambda t: t[0])]

    # -- assembling: the full stamped chain, for the first candidate and every isolated subset
    def assemble(self, members: list[dict]) -> tuple[list[dict], list[dict]]:
        reset(self.repo, self.wt, self.base)
        # Every member leaves the tree exactly at HEAD (scrubbed after its stamp, undone otherwise): no clean here.
        kept = []
        for h in members:
            if h["id"] in self.settled:
                continue
            prev = self._head()
            try:
                ok = self.member(h)
            except subprocess.TimeoutExpired:
                if clock_spent():
                    raise                          # the candidate's clock: _assemble_by settles the batch
                self._undo(prev)                   # one call's own limit: this member alone goes back
                self._settle_or_refuse(h, "a git or bus call for it passed its own limit")
                self.record(h, "inconclusive", "a call passed its own limit", members)
                ok = False
            if ok:
                kept.append(h)
        return kept, [h for h in members if h not in kept]

    def _assemble_by(self, members: list[dict], deadline: float) -> list[dict] | None:
        """The stamped chain of `members`, built on the candidate's clock; None when the clock ran out, every
        member then settled (one begun is returned, one never begun stays ready) outside the clock."""
        try:
            with candidate_clock(deadline):
                return self.assemble(members)[0]
        except subprocess.TimeoutExpired:
            with clock_off():
                reset(self.repo, self.wt, self.base)
                self._expire(members)
            return None

    def _expire(self, members: list[dict]) -> None:
        """Every member of an expired candidate settled as the journal's recovery would (one routine): problems
        are gathered, so one member's failure does not leave the rest for the next build."""
        why = "the candidate budget ran out while it was assembled"
        now = read_handoffs(self.repo)
        self.conflicted = [h for h in self.conflicted if h not in members]
        problems = []
        for h in members:
            if h["id"] in self.settled:
                continue
            problem = self._settle(h["id"], now.get(h["id"]), why)
            if problem:
                problems.append(problem)
            else:
                self.settled[h["id"]] = f"settled: {why}"
                self.record(h, "inconclusive", why, members)
        if problems:                               # the journal stays for the next start
            raise Refused(f"{why}, and {'; '.join(problems)}")

    def _judge_conflicts(self, batch: list[dict]) -> None:
        """Each begun member whose pick conflicted, picked alone on the base: a conflict there is with main (a
        fix request to rebase), else only with an earlier pick (returned to ready)."""
        for h in self.conflicted:
            if h["id"] in self.settled:
                continue
            alone = self._plain([h])
            if alone[1]:
                self._reject(h, "conflict", f"conflicts with main at {self.base}: rebase onto {self.base} and "
                             "hand off again")
            else:
                if alone[0]:
                    self.record(h, "interaction", "conflicts only with an earlier pick", batch)
                self._requeue(h, "conflicts with an earlier pick in the batch")
        self.conflicted = []

    def paths(self, members: list[dict]) -> list[str]:
        """The candidate's whole change from the base: the picks and their stamps."""
        diff = git(self.wt, "diff", "--no-renames", "--name-only", "-z", self.base, "HEAD", timeout=PATHS_SECS).stdout
        return list(dict.fromkeys(verify_tier._nul_paths(diff)))

    def _plain(self, members: list[dict]) -> tuple[list[dict], list[dict]]:
        """Pick `members` on the base with no bus verb: (picked, conflicting). A pick that fails for another
        reason (no conflicted path, a git call past its limit) is undone and that member left ready."""
        reset(self.repo, self.wt, self.base)
        applied, conflicts = [], []
        for h in members:
            prev = self._head()
            try:
                (applied if pick(self.wt, h, self.hooks) else conflicts).append(h)
            except (PickError, subprocess.TimeoutExpired) as exc:
                self._undo(prev)
                self.record(h, "inconclusive", f"the pick could not be made: {exc}", members)
        return applied, conflicts

    # -- the build
    def select(self, ready: list[dict]) -> list[dict]:
        fresh = sorted((h for h in ready if h.get("route") != "main"), key=lambda h: float(h.get("created_at") or 0))
        if fresh and fresh[0].get("solo"):
            return fresh[:1]                   # a solo handoff is built alone
        return [h for h in fresh if not h.get("solo")][:BATCH_MAX]

    def build(self, ready: list[dict], pushes: int = 0) -> dict:
        """`pushes`: the rebuilds this batch already spent, journaled with every record the build writes, so a
        stop inside a rebuild never grants it a fresh budget."""
        self.reconcile()
        # A new attempt starts with nothing settled: a rebuild after a rejected push reuses this object.
        self.settled, self.pending, self.conflicted, self.outcomes = {}, {}, [], []
        batch = self.select(ready)
        if not batch:                              # nothing to build: no fetch, no worktree, no sandbox
            return {"base": None, "candidate": None, "members": [], "outcomes": []}
        given, pushes = pushes, max(pushes, self._spent(h["id"] for h in batch))
        self.base = fetch_base(self.repo, self.wt)
        ensure_worktree(self.repo, self.wt, self.base)
        if self.sandbox == "auto":
            self.sandbox = sandbox_argv(self.repo, self.wt, state=self.state)
        if self.sandbox is None:
            raise Refused("no bwrap: a stamp runs candidate code, which never runs unsandboxed")
        self.hooks.mkdir(parents=True, exist_ok=True)
        applied = batch                            # the stamped assembly is the first pick; a conflict is judged after
        self.attempt = f"{time.strftime('%Y%m%dT%H%M%S')}-{os.urandom(4).hex()}"
        self.pending = {}
        write_journal(self.state, {**({"pushes": pushes} if pushes else {}), "attempt": self.attempt,
                                   "base": self.base, "phase": "building",
                                   "members": [{"id": h["id"], "head_sha": h.get("head_sha"),
                                                "solo": bool(h.get("solo"))} for h in applied]})
        deadline = time.monotonic() + self.budget   # one clock per candidate: its assembly and its check
        remaining = self._assemble_by(applied, deadline) or []
        integration_read_done = False               # at most one integration-read judge call per candidate build
        while remaining:
            r = self.check(remaining, assembled=True, deadline=deadline)
            if r["status"] == "green":
                if not integration_read_done:
                    integration_read_done = True
                    rejected = self._integration_read(remaining, deadline=deadline)
                    if rejected:
                        # Persist ALL acted rejection dispositions (including deterministic artifact paths and
                        # recoverable artifact text) into the journal BEFORE writing any artifact file or
                        # invoking the bus, so a crash during artifact I/O or between rejections still replays
                        # every rejection cleanly on recovery.
                        art_dir = self.state / "artifacts"
                        pend_map: dict[str, dict] = {}
                        reject_plan: list[tuple[dict, str, Path, str]] = []
                        for h in remaining:
                            hid = h["id"]
                            if hid not in rejected:
                                continue
                            info = rejected[hid]
                            art_text = (
                                f"stage: integration-read\n"
                                f"handoff: {hid}\n"
                                f"base: {self.base}\n"
                                f"served_by: {info.get('served_by') or 'unknown'}\n"
                                f"category: {info.get('category') or 'conflict'}\n"
                                f"reason: {info.get('raw_reason') or info.get('reason')}\n\n"
                                f"evidence:\n{info.get('evidence') or ''}\n"
                            )
                            art_path = art_dir / f"{hid}-integration-read-{self.attempt}.log"
                            reason = info["reason"]
                            args = ["integrate-reject", hid, "--stage", "integration-read",
                                    "--reason", reason, "--artifact", str(art_path),
                                    "--attempt", self.attempt, "--tree", str(self.wt)]
                            pend_map[hid] = {
                                "args": args,
                                "head_sha": h.get("head_sha"),
                                "artifact_path": str(art_path),
                                "artifact_text": art_text,
                            }
                            reject_plan.append((h, reason, art_path, art_text))
                        self._pend_all(pend_map)
                        for h, reason, art_path, art_text in reject_plan:
                            _write_artifact_atomic(art_path, art_text)
                            self.record(h, "reject", reason, remaining, label="integration-read", artifact=str(art_path))
                            self._reject(h, "integration-read", reason, str(art_path))
                        remaining = [h for h in remaining if h["id"] not in rejected]
                        if remaining:
                            # Fresh candidate budget for the kept subset, matching failure isolation below.
                            deadline = time.monotonic() + self.budget
                            remaining = self._assemble_by(remaining, deadline) or []
                            continue
                        break
                for h in remaining:
                    self.record(h, "land", "checks green", remaining)
                break
            if r["status"] == "inconclusive":
                for h in remaining:
                    self.record(h, "inconclusive", r.get("why") or "", remaining)
                remaining = []
                break
            suspect, stop = self._first_failing(remaining, r)
            if stop:
                for h in remaining:
                    self.record(h, "inconclusive", stop, remaining)
                remaining = []
                break
            remaining = [h for h in remaining if h["id"] != suspect["id"]]
            if remaining:                         # the next round checks exactly the kept stamped chain
                deadline = time.monotonic() + self.budget
                remaining = self._assemble_by(remaining, deadline) or []
        candidate = self._head() if remaining else None
        if self.conflicted:
            self._judge_conflicts(batch)
            reset(self.repo, self.wt, candidate or self.base)   # the probes used the worktree
        verdicts = {o["handoff"]: o for o in self.outcomes}
        for h in applied:
            if h["id"] in self.settled or (remaining and h in remaining):
                continue
            o = verdicts.get(h["id"]) or {}
            if o.get("verdict") == "fail":
                self._reject(h, "verify", f"fails {o.get('label')} on {self.base[:12]}", o.get("artifact"))
            elif o.get("verdict") == "reject":
                stage = str(o.get("label") or "integration-read")
                reason = str(o.get("reason") or f"rejected by {stage} on {self.base[:12]}")
                self._reject(h, stage, reason, o.get("artifact"))
            else:
                self._requeue(h, f"left out of the candidate: {o.get('reason') or 'not built'}")
        if not remaining:
            reset(self.repo, self.wt, self.base)
            (self.state / JOURNAL).unlink(missing_ok=True)
            return {"base": self.base, "candidate": None, "members": [], "outcomes": self.outcomes}
        # The candidate's budget is its own handoffs': one left out of it took its spent rebuilds with it.
        pushes = max(given, self._spent(h["id"] for h in remaining))
        write_journal(self.state, {**({"pushes": pushes} if pushes else {}), "attempt": self.attempt,
                                   "base": self.base, "phase": "built",
                                   "candidate": candidate,
                                   "members": [{"id": h["id"], "head_sha": h.get("head_sha"),
                                                "solo": bool(h.get("solo"))} for h in applied],
                                   "landing": [h["id"] for h in remaining]})
        return {"base": self.base, "candidate": candidate, "members": [h["id"] for h in remaining],
                "outcomes": self.outcomes}


# -- landing a built batch (section 24 of the lanes roadmap): push, CI, completion or rollback
PUSH_LOCK = "push.lock"     # in the bus directory: one push to main at a time
PUSH_SECS = 3600            # the candidate's pre-push gates (the CI-parity suite among them) run before the push
PUSH_TRIES = 3              # rebuilds of one batch after a non-fast-forward rejection
RERUN_MAX = 3               # re-runs of a cancelled CI run on one commit
ROLLBACK_TRIES = 3          # rollback pushes rebuilt on a newer tip
CI_GRACE = 180              # seconds a workflow may take to show a run on the pushed commit (ci-wait's default)
HELD = "held"               # held/<handoff>.json: a member whose outcome on main is not decided yet
GATE_TAIL = 4000                             # the bytes of a gate refusal the journal keeps
GATE_LOGS_KEPT = 20                          # full gate transcripts kept beside the journal
HOLD = "hold.json"          # a journal held for a person: no new batch starts until it is decided
LOCK_POLL = 1.0
LANDED_PHASES = ("pushing", "pushed", "rolling-back", "rolled-back")
# Phases the landing step owns: a build's reconcile refuses them (a pushed candidate is settled with CI, a batch
# being returned finishes its own disposition, never a blanket return).
OWNED_PHASES = ("returning",) + LANDED_PHASES
NON_FF = ("(non-fast-forward)", "(fetch first)", "(stale info)")


@contextlib.contextmanager
def push_lock(timeout: float | None = None):
    """The bus directory's push lock, waited for up to `timeout` seconds (PUSH_SECS): one push to main at a
    time. Never taken twice by one process: a second open file would wait on the first."""
    timeout = PUSH_SECS if timeout is None else timeout
    path = lanes.bus_dir() / PUSH_LOCK
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        end = time.monotonic() + timeout
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    raise Refused("another push held the push lock past its limit") from None
                time.sleep(LOCK_POLL)
        yield fd
    finally:
        os.close(fd)


def fetch_published(repo: Path) -> str:
    """origin/main fetched now into the published ref: the pinned tip every landing decision reads."""
    git(repo, "fetch", "--quiet", "--no-write-fetch-head", "origin", f"+refs/heads/main:{PUBLISHED_REF}")
    tip = published_tip(repo)
    if not tip:
        raise Refused("origin has no main")
    return tip


def order_rows(text: str) -> list | None:
    """The TODO's implementation-order rows, None when the document cannot be read structurally."""
    _, tg = _todo_readers()
    try:
        return tg.extract_implementation_order(text)
    except (tg._cs.UnclosedDocument, ValueError):
        return None


def stamp_marks(text: str, section: str, rows: list | None | bool = False) -> tuple | None:
    """What the stamp of section `section` changes, read from a TODO: its implementation-order box and its
    `Verified:` and `Quality reviewed:` lines. None when the document cannot be read structurally. `rows`:
    the document's order_rows when the caller already has them (False: read them here)."""
    _, tg = _todo_readers()
    if rows is False:
        rows = order_rows(text)
    if rows is None:
        return None
    try:
        rows = [r for r in rows if r.get("n") == int(section)]
        bounds = section_bounds(text, section)
        if len(rows) != 1 or bounds is None:
            return None
        return rows[0].get("status"), tuple(ln.strip() for ln in _stamp_lines(text, bounds[0], bounds[1]))
    except (tg._cs.UnclosedDocument, ValueError):
        return None


def _landing_ids(j: dict) -> list[str]:
    """The handoffs the journaled candidate carries (`landing`); every member when an older journal has none."""
    ids = j.get("landing")
    if not isinstance(ids, list):
        ids = [m.get("id") for m in j.get("members") or [] if isinstance(m, dict)]
    return [str(i) for i in ids if i]


def class_picks(repo: Path, picks: list[str], tip: str, detail: dict | None = None) -> str:
    """"live", "reverted" or "mixed": what the fetched tip holds of a member's recorded picks, each pick's own
    change judged path by path (a path is undone when the tip holds what it held before the pick, or the pick's
    edit re-merged in reverse). _Undecided when a pick is not on the tip or cannot be read."""
    seen: set[str] = set()
    for c in picks:
        if not _ancestor(repo, c, tip):
            raise _Undecided(f"pick {c[:12]} is not on the fetched main")
    if _member_undone(repo, picks, tip):           # the whole member inverted at once (A to B to C back to A)
        if detail is not None:
            detail.update({c: "reverted" for c in picks})
        return "reverted"
    for c in picks:
        parent = git(repo, "rev-parse", f"{c}^").stdout.strip()
        try:
            paths = sorted(lane_bus._landing_paths(repo, parent, c))
            if not paths:
                continue
            entries = {r: lane_bus._tree_entries(repo, r, paths) for r in (parent, c, tip)}
        except lane_bus.BusError as exc:
            raise _Undecided(f"cannot read pick {c[:12]} ({exc})") from None
        undone = [x for x in paths if _path_undone(repo, x, parent, parent, c, tip, entries)]
        one = "reverted" if len(undone) == len(paths) else "live" if not undone else "mixed"
        seen.add(one)
        if detail is not None:                     # each pick's own outcome, for a held member's record
            detail[c] = one
    if not seen:
        raise _Undecided("no recorded pick carries a change")
    return seen.pop() if len(seen) == 1 else "mixed"


def _member_undone(repo: Path, picks: list[str], tip: str) -> bool:
    """Whether the tip holds, on every path any of the member's picks changed, exactly what it held before the
    first pick: a proven inverse of the whole member, which the per-pick test cannot see when one pick edits
    what an earlier pick made."""
    try:
        before = git(repo, "rev-parse", f"{picks[0]}^").stdout.strip()
        paths: set[str] = set()
        for c in picks:
            paths |= set(lane_bus._landing_paths(repo, git(repo, "rev-parse", f"{c}^").stdout.strip(), c))
        if not paths:
            return False
        ordered = sorted(paths)
        return lane_bus._tree_entries(repo, before, ordered) == lane_bus._tree_entries(repo, tip, ordered)
    except (lane_bus.BusError, subprocess.CalledProcessError):
        return False


_UNREAD = object()         # GitHubCI.rerun's `before` when the caller did not read the attempt


class GitHubCI:
    """CI on a commit, read with ci-wait's own verdict, and a cancelled run's re-run."""

    def __init__(self, repo: Path):
        import importlib.util
        spec = importlib.util.spec_from_file_location("ci_wait", Path(__file__).with_name("ci-wait.py"))
        self.mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.mod)
        self.repo = repo

    def status(self, sha: str, since: float) -> tuple[str, dict, dict]:
        """(state, detail, runs by workflow): state is ci-wait's green, red, running or unknown."""
        runs = self.mod._runs(self.repo, sha, lambda limit=self.mod.GH_TIMEOUT_S: min(limit, self.mod.GH_TIMEOUT_S))
        state, detail = self.mod.verdict(runs, time.time() - since, CI_GRACE)
        return state, detail, runs

    def attempt(self, run_id: int) -> int | None:
        """The run's current attempt number, None when GitHub cannot be read."""
        return self._attempt(run_id)

    def _attempt(self, run_id: int) -> int | None:
        r = self.mod._run(["gh", "run", "view", str(run_id), "--json", "attempt"], self.repo)
        try:
            return int(json.loads(r.stdout or "{}").get("attempt")) if r.returncode == 0 else None
        except (ValueError, TypeError):
            return None

    def rerun(self, run_id: int, before: int | None | object = _UNREAD) -> bool:
        """Whether GitHub took a re-run of `run_id`; an answer that was lost is read from the run's attempt,
        compared with `before`, the attempt the caller read before the request (read here only when not given:
        a given None is an attempt that could not be read, and asking again would only wait again)."""
        if before is _UNREAD:
            before = self._attempt(run_id)
        r = self.mod._run(["gh", "run", "rerun", str(run_id)], self.repo)
        if r.returncode == 0:
            return True
        after = self._attempt(run_id)
        return before is not None and after is not None and after > before


class Lander(Live):
    admit = None          # () -> bool: whether a rebuild may reselect (admits_new_batch); None admits
    """The live landing of a built batch: one push under the push lock, CI on the pushed commit, then every
    member landed, rejected or held on a freshly fetched tip; red CI rolls the batch back in one commit."""

    def __init__(self, *args, ci=None, **kwargs):
        super().__init__(*args, **kwargs)
        self.ci = ci or GitHubCI(self.repo)
        self.push_fd: int | None = None    # the push lock's descriptor while this lander holds it

    @contextlib.contextmanager
    def _locked(self):
        """The push lock, its descriptor kept for _push: the push it guards inherits it (lock_bound)."""
        with push_lock() as fd:
            self.push_fd = fd
            try:
                yield
            finally:
                self.push_fd = None

    # -- held records and the hold
    def _held_dir(self) -> Path:
        return self.state / HELD

    def _hold(self, why: str, j: dict) -> dict:
        """The journal held for a person: written beside it, no new batch until it is decided."""
        write_journal(self.state, dict(j, held=why))
        self._write_hold(why, j)
        log(self.state, f"held attempt {j.get('attempt')}: {why}")
        return {"held": why, "attempt": j.get("attempt")}

    def _write_hold(self, why: str, j: dict) -> None:
        """The watcher's alert for a held journal (hold.json), written whole: `land` writes it again when a stop
        came between the journal and it."""
        tmp = self.state / f".{HOLD}.{os.getpid()}"
        tmp.write_text(json.dumps({"attempt": j.get("attempt"), "why": why,
                                   "at": time.strftime("%Y-%m-%dT%H:%M:%S")}) + "\n")
        os.replace(tmp, self.state / HOLD)

    def _hold_member(self, h: dict, j: dict, owed: str, why: str, **extra) -> None:
        d = self._held_dir()
        d.mkdir(parents=True, exist_ok=True)
        rec = {"handoff": h["id"], "attempt": j.get("attempt"), "owed": owed, "why": why,
               "base": j.get("base"), "candidate": j.get("candidate"), "rollback": j.get("rollback"),
               "solo": bool(j.get("solo_batch")), "picks": self._picks(h, j.get("attempt")),
               "ci": j.get("ci"), "at": time.strftime("%Y-%m-%dT%H:%M:%S"),
               # what each pick's change came to on the tip it was classed on, so the watcher need not redo it
               "pick_classes": self.pick_classes.get(str(h["id"])), **extra}
        self._store_held(rec)
        log(self.state, f"held {h['id']} ({owed}): {why}")

    def _still_held(self, rec: dict, hid: str, why: str) -> str:
        """A classified member stays held: its record carries the reason and the evidence of this classing
        together, which is what the watcher renders."""
        fresh = dict(rec, why=why, pick_classes=self.pick_classes.get(hid) or rec.get("pick_classes"))
        if fresh != rec:
            self._store_held(fresh)
        return f"held: {why}"

    def _store_held(self, rec: dict) -> None:
        tmp = self._held_dir() / f".{rec['handoff']}.{os.getpid()}"
        tmp.write_text(json.dumps(rec, sort_keys=True) + "\n")
        os.replace(tmp, self._held_dir() / f"{rec['handoff']}.json")

    def held(self) -> list[dict]:
        d = self._held_dir()
        out = []
        for p in sorted(d.glob("*.json")) if d.is_dir() else []:
            try:
                out.append(json.loads(p.read_text()))
            except (OSError, ValueError):
                out.append({"handoff": p.stem, "damaged": True})
        return out

    # -- one member's outcome on a fetched tip
    def _marks(self, rev: str, todo: str, section: str) -> tuple | None:
        """stamp_marks of `section` in `todo` at the commit `rev`, read once per commit and TODO for this
        cycle's members (a commit's bytes never change)."""
        cache = self.__dict__.setdefault("_marks_cache", {})
        if (rev, todo) not in cache:
            text = _blob(self.repo, rev, todo).decode("utf-8", "replace")
            cache[(rev, todo)] = (text, order_rows(text), {})      # the order table parsed once per revision
        text, rows, by_section = cache[(rev, todo)]
        if section not in by_section:
            by_section[section] = stamp_marks(text, section, rows)
        return by_section[section]

    def outcome(self, h: dict, j: dict, tip: str) -> tuple[str, str]:
        """(picks, stamp) of a member on `tip`: picks "live", "reverted" or "mixed"; stamp "intact" (the tip holds
        the candidate's stamp), "gone" (the base's marks) or "changed". _Undecided when it cannot be read."""
        picks = self._picks(h, j.get("attempt"))
        if not picks:
            raise _Undecided("no recorded picks")
        detail: dict[str, str] = {}
        cls = class_picks(self.repo, picks, tip, detail)
        self.pick_classes[str(h.get("id"))] = {"tip": tip, "picks": detail}
        todo, section = str(h.get("todo_file") or ""), str(h.get("section") or "")
        cand, base = j.get("candidate"), j.get("base")
        if not base:
            raise _Undecided("no recorded batch base")
        marks = {r: self._marks(r, todo, section) for r in {str(base), tip, *([str(cand)] if cand else [])}}
        if marks[tip] is None or (cand and marks[str(cand)] is None):
            raise _Undecided(f"{todo} cannot be read structurally")
        # Without a candidate (a post-rollback intent the bus archived) only "gone" or "changed" can be told.
        stamp = ("intact" if cand and marks[tip] == marks[str(cand)] else
                 "gone" if marks[tip] == marks[str(base)] else "changed")
        return cls, stamp

    @staticmethod
    def _attempt_record(h: dict, attempt) -> dict:
        """What the bus recorded of `attempt` for a member: its current attempt, or the archived one a requeue
        intent moved into `attempts` in the same write (picks and base are cleared from the record then)."""
        if attempt is not None and h.get("attempt") == attempt and h.get("integrated_shas"):
            return {"integrated_shas": h.get("integrated_shas"), "base": h.get("pre_integration_main_sha")}
        for a in reversed(h.get("attempts") or []):
            if isinstance(a, dict) and a.get("attempt") == attempt:
                return a
        return {"integrated_shas": h.get("integrated_shas"), "base": h.get("pre_integration_main_sha")}

    def _picks(self, h: dict, attempt) -> list[str]:
        return [str(x) for x in (self._attempt_record(h, attempt).get("integrated_shas") or []) if x]

    # -- the step a journal is at
    def land(self, ready=None, *, rechecked: list | None = None) -> dict:
        """Advance the journal one step, or build and push a new batch when there is none: `ready` is the ready
        handoffs, or a callable that returns them (asked only then; it raises Refused to start none)."""
        out: dict = {"rechecked": self.recheck() if rechecked is None else rechecked}
        j = read_journal(self.state)
        if j is not None and j.get("held"):
            if not (self.state / HOLD).exists():   # a stop between the journal and the alert: the alert again
                self._write_hold(str(j["held"]), j)
            return dict(out, held=j["held"], attempt=j.get("attempt"))
        if j is not None and j.get("phase") not in ("built",) + OWNED_PHASES:
            self.reconcile()                       # a build that never finished: its members go back
            j = None
        if j is None:
            if (self.state / HOLD).exists():
                return dict(out, held="a held journal waits for a person")
            if callable(ready):
                ready = ready()
            if ready is None:
                return out
            built = self.build(ready)
            if not built["candidate"]:
                return dict(out, built=built)
            j = read_journal(self.state)
        return dict(out, **self.advance(j))

    def advance(self, j: dict) -> dict:
        self.attempt, self.base = str(j["attempt"]), str(j["base"])
        self.pending = {str(m.get("id")): m["dispose"] for m in j["members"]
                        if isinstance(m, dict) and "dispose" in m}
        phase = j.get("phase")
        if phase in ("built", "pushing"):
            return self.push(j)
        if phase == "returning":
            return self._return(j)
        if phase == "pushed":
            self._clear_pushed(j)                  # a stop between the pushed journal and the clear
            return self.wait_ci(j)
        if phase in ("rolling-back",):
            return self.rollback(j)
        if phase == "rolled-back":
            return self.after_rollback(j)
        raise Refused(f"the journal of attempt {j.get('attempt')} is at an unknown phase {phase!r}")

    def _members(self, j: dict) -> list[dict]:
        hos = read_handoffs(self.repo)
        return [dict(hos[i], id=i) for i in j.get("landing") or [] if i in hos]

    def _retire(self, j: dict, what: str) -> None:
        (self.state / JOURNAL).unlink(missing_ok=True)
        log(self.state, f"attempt {j.get('attempt')} {what}")

    # -- push
    def _pre_push(self, sha: str, remote: str) -> str | None:
        """The candidate's pre-push gates on the push of `sha` over `remote`, run sandboxed like its commit
        gates: their output when one refuses, else None."""
        self._one_destination()
        hooks = self.commit_hooks or (self.wt / ".githooks")
        pre = hooks / "pre-push"
        if not (pre.is_file() and os.access(pre, os.X_OK)):
            return None
        zero = "0" * len(sha)
        fd, name = tempfile.mkstemp(prefix="pre-push-", dir=self.state)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                f.write(f"{sha} {sha} refs/heads/main {remote or zero}\n")
            box = list(self.sandbox)
            if box:
                box.insert(1, "--unshare-pid")
            # No destination URL reaches candidate code (a URL can carry a credential), and none is needed: with
            # an empty destination the dash check scans exactly remote..sha, the commits this push publishes.
            # The marker is printed by the shell that then becomes the hook: output without it means the sandbox
            # never started the hook, a host failure that says nothing about the candidate.
            argv = check_env() + box + ["sh", "-c", f'echo {GATE_STARTED}; exec "$1" origin "" < "$2"', "sh",
                                        str(pre), name]
            try:
                r = run_capped(argv, self.wt, PUSH_SECS, ready=f"{GATE_STARTED}\n".encode(),
                               ready_secs=GATE_START_SECS)
            except (subprocess.TimeoutExpired, ToolUnsettled) as exc:
                # A gate that never settles is the candidate's refusal, not a crash: run again it would hold
                # every later batch for the same hour, every cycle. Only once the hook started (the marker): a
                # launcher that stalls, like a host git timeout before it, leaves the batch built.
                if not getattr(exc, "partial", b"").startswith(f"{GATE_STARTED}\n".encode()):
                    raise Refused(f"the pre-push gate did not start: {exc}") from None
                return f"pre-push did not settle: {exc}"
        finally:
            Path(name).unlink(missing_ok=True)
        head, _, rest = (r.stdout or "").partition("\n")
        if head != GATE_STARTED:
            raise Refused(f"the pre-push gate did not start (exit {r.returncode}): {(r.stdout or '')[-400:]}")
        return None if r.returncode == 0 else f"pre-push exited {r.returncode}\n{rest}{r.stderr}"

    def _one_destination(self) -> None:
        """Refused unless origin pushes to exactly the one URL it fetches from. Every landing decision reads the
        tip fetched from that URL (the gates' old main, a rollback's base), and git pushes to every push URL a
        remote names, so anything else could publish where nothing was judged. Fetch and push both run in the
        primary checkout, so one spelling (a relative path included) names one repository; the listings are
        compared as bytes."""
        fetch = git(self.repo, "remote", "get-url", "origin", raw=True).stdout
        pushes = git(self.repo, "remote", "get-url", "--push", "--all", "origin", raw=True).stdout
        if fetch.count(b"\n") != 1 or pushes != fetch:
            raise Refused("origin pushes to another URL than, or more URLs than, the one it fetches from; the "
                          "integrator lands only where its published tip is read")

    def _push(self, sha: str) -> None:
        """`sha` to origin's main, without hooks (the gates ran first): PushRejected when it is not a fast-forward,
        Refused for any other failure."""
        self._one_destination()                    # a candidate and a rollback alike
        # The candidate's pre-push gates ran sandboxed in _pre_push, as its commit gates do for a stamp: run by
        # git here they would execute candidate code on the host.
        # From the primary checkout, as fetch_published reads: the worktree shares its objects.
        if self.push_fd is None:
            raise Refused("a push to main outside the push lock")
        # Lock-bound: if this process dies mid-transport, git keeps the lock until it ends, and its deadline still
        # holds, so the runner can never rebase and push while this push may still move main.
        r = git(self.repo, "push", "--porcelain", "--no-verify", "origin", f"{sha}:refs/heads/main", check=False,
                timeout=PUSH_SECS, lock_fd=self.push_fd)
        if r.returncode == 0:
            return
        text = r.stdout + r.stderr
        if any(x in text for x in NON_FF):
            raise PushRejected(text.strip())
        raise Refused(f"the push of {sha[:12]} failed: {text.strip()[-400:]}")

    def push(self, j: dict) -> dict:
        cand = str(j["candidate"])
        if self.sandbox == "auto":
            self.sandbox = sandbox_argv(self.repo, self.wt, state=self.state)
        if self.sandbox is None:
            raise Refused("no bwrap: the pre-push gates run candidate code, which never runs unsandboxed")
        moved = refused = left = None
        with self._locked():
            tip = fetch_published(self.repo)
            if _ancestor(self.repo, cand, tip):    # pushed before a restart lost the answer
                return self._pushed(j, tip)
            members = self._members(j)
            gone = [h["id"] for h in members if h.get("state") != "integrating" or h.get("attempt") != self.attempt]
            if gone or len(members) != len(j.get("landing") or []):
                # A member already went back (a stop inside a disposition): this candidate is never pushed.
                left = f"member(s) {gone or 'missing'} left the batch before the push"
            elif tip != self.base:
                moved = f"main moved to {tip[:12]} before the push"
            else:
                # The worktree is shared with the shadow cycle: the gates read exactly the journaled candidate.
                reset(self.repo, self.wt, cand)
                if self._head() != cand:
                    raise Refused(f"the integrator worktree is not at the candidate {cand[:12]}")
                refused = self._pre_push(cand, tip)
            if moved is None and refused is None and left is None:
                write_journal(self.state, dict(j, phase="pushing"))
                try:
                    self._push(cand)
                except PushRejected as exc:
                    moved = f"the push was not a fast-forward ({exc})"
        # Outside the lock: a rebuild pushes again and takes it itself. The phase is written before the first
        # bus call, so a stop inside the dispositions resumes them and never pushes this candidate.
        if left is not None:
            return self._return(dict(j, phase="returning", returning={"kind": "back", "why": left}))
        if refused is not None:
            return self._return(dict(j, phase="returning", returning={"kind": "gate", "why": self._gate_log(refused)}))
        if moved is not None:
            return self._return(dict(j, phase="returning", returning={"kind": "rebuild", "why": moved}))
        return self._pushed(j, cand)

    def _gate_log(self, out: str) -> str:
        """A gate's refusal for the journal: the full transcript goes to a file beside it, the journal keeps a
        bounded tail and that file's name (a transcript may exceed the journal's own size limit)."""
        if len(out) <= GATE_TAIL:
            return out                             # fits the journal: no file
        path = self.state / f"pre-push-refused-{self.attempt}.log"
        path.write_text(out)
        old = sorted(self.state.glob("pre-push-refused-*.log"), key=lambda p: p.stat().st_mtime, reverse=True)
        for stale in old[GATE_LOGS_KEPT:]:         # the newest are kept; a rejection names its own file
            stale.unlink(missing_ok=True)
        return f"{out[-GATE_TAIL:]} (full output: {path.name})"

    def _return(self, j: dict) -> dict:
        """The batch goes back without being published: the gates refused it, or main moved under it. Journaled
        first; every disposition is idempotent against the member's record, so a resume finishes them."""
        write_journal(self.state, j)
        ret = j["returning"]
        why = str(ret.get("why") or "")
        if ret.get("kind") == "gate":
            return self._gate_refused(j, why)
        if ret.get("kind") == "back":                 # the batch broke apart: every member goes back as it was
            for h in self._members(j):
                if h.get("state") == "integrating" and h.get("attempt") == self.attempt:
                    self._requeue(h, f"{why}: built again next cycle")
            self._retire(j, f"returned ({why})")
            return {"returned": why, "attempt": j["attempt"]}
        return self._rebuild(j, why)

    def _pushed(self, j: dict, tip: str) -> dict:
        j = dict(j, phase="pushed", pushed_at=j.get("pushed_at") or time.time())
        write_journal(self.state, j)
        self._clear_pushed(j)
        log(self.state, f"attempt {j['attempt']} pushed {str(j['candidate'])[:12]}")
        return {"pushed": j["candidate"], "attempt": j["attempt"]}

    def _clear_pushed(self, j: dict) -> None:
        """A pushed batch's rebuild budget is spent or not: either way it no longer applies to its handoffs."""
        if (self.state / REBUILDS).exists():
            self._set_rebuilds(_landing_ids(j), None)

    def _gate_refused(self, j: dict, text: str) -> dict:
        """The pre-push gates refused the batch: nothing was published. A batch goes back to be built one at a
        time; a solo member is rejected with the gates' output."""
        members = self._members(j)
        solo = len(j.get("landing") or []) == 1
        for h in members:
            if h.get("state") != "integrating" or h.get("attempt") != self.attempt:
                continue                           # already returned before a stop
            if solo and h.get("solo"):
                self._reject(h, "push", "the pre-push gates refuse the candidate",
                             self._artifact(h, "push", text), begun=True)
            else:
                self._requeue(dict(h, solo=True), "the pre-push gates refused the batch: built alone next")
        reset(self.repo, self.wt, self.base)
        self._retire(j, "refused by the pre-push gates")
        return {"refused": "pre-push", "attempt": j["attempt"]}

    def _rebuild(self, j: dict, why: str) -> dict:
        """Main moved under the batch: its members go back and the same handoffs are built on the new tip, at most
        PUSH_TRIES times."""
        members = self._members(j)
        ids = _landing_ids(j)                      # the candidate's handoffs; one left out never spent a push
        tries = j.get("rebuild_to")
        if not isinstance(tries, int):
            # Decided once and journaled first: a replay of this returning journal makes the same decision.
            tries = max(int(j.get("pushes") or 0), self._spent(ids)) + 1
            j = dict(j, rebuild_to=tries)
            write_journal(self.state, j)
        # Recorded per handoff before the journal goes: a stop anywhere until the next build journals it, or a
        # different batch built first, leaves the count where the next build of these handoffs reads it.
        self._set_rebuilds(ids, tries if tries <= PUSH_TRIES else None)
        for h in members:
            if h.get("state") != "integrating" or h.get("attempt") != self.attempt:
                continue                           # already returned before a stop
            self._requeue(h, f"{why}: rebuilt on the new main")
        self._retire(j, f"returned for a rebuild ({why})")
        if tries > PUSH_TRIES:
            return {"gave_up": why, "attempt": j["attempt"]}
        if self.admit is not None and not self.admit():
            return {"rebuilt": None, "refused": "the integrator takes no new batch now; the runner may take them"}
        ids = {h["id"] for h in members}
        again = [dict(h, id=i) for i, h in read_handoffs(self.repo).items()
                 if i in ids and h.get("state") == "ready"]
        built = self.build(again, pushes=tries)
        if not built["candidate"]:
            return {"rebuilt": None, "built": built}
        return self.push(read_journal(self.state))

    # -- CI
    def wait_ci(self, j: dict) -> dict:
        cand = str(j["candidate"])
        try:
            state, detail, runs = self.ci.status(cand, float(j.get("pushed_at") or time.time()))
        except (RuntimeError, OSError, subprocess.SubprocessError, ValueError) as exc:
            return {"ci": "unreadable", "why": str(exc)}      # the journal stays for the next cycle
        if state == "running":
            return {"ci": "running", "detail": detail}
        if state == "unknown" and detail.get("cancelled"):
            return self._rerun(j, detail, runs)
        if state == "unknown":
            return {"ci": "unknown", "detail": detail}
        if state == "green":
            return self.complete(dict(j, ci=detail))     # held members keep what CI said
        return self.rollback(dict(j, phase="rolling-back", ci=detail))

    def _rerun(self, j: dict, detail: dict, runs: dict) -> dict:
        count = int(j.get("reruns") or 0)
        # The last round's requests, each with the run's attempt read before it was sent: one GitHub shows a
        # later attempt of was taken; one it does not was lost to a stop, and is sent again without a new count.
        asked = {int(k): v for k, v in (j.get("rerun_asked") or {}).items()}
        # An attempt that cannot be read either side proves nothing, so it is never re-sent on that ground: only
        # a run GitHub still shows at the attempt read before the request was lost.
        lost = []
        for rid, before in asked.items():
            now = self.ci.attempt(rid) if before is not None else None
            if now is not None and now <= before:
                lost.append(rid)
        if lost:
            return self._send_reruns(j, {rid: asked[rid] for rid in lost}, count)
        if count >= RERUN_MAX:
            return self._hold(f"CI on {str(j['candidate'])[:12]} was cancelled {count + 1} times", j)
        want: dict[int, int | None] = {}
        for wf in detail["cancelled"]:
            newest = max(runs.get(wf) or [{}], key=lambda r: (r.get("createdAt") or "", r.get("databaseId") or 0))
            if newest.get("databaseId"):
                rid = int(newest["databaseId"])
                want[rid] = self.ci.attempt(rid)
        # Counted, with each run and its attempt, before any request: a lost answer never runs a fourth.
        j = dict(j, reruns=count + 1, rerun_asked={str(k): v for k, v in want.items() if v is not None})
        write_journal(self.state, j)
        return self._send_reruns(j, want, count + 1)

    def _send_reruns(self, j: dict, want: dict, count: int) -> dict:
        for rid, before in want.items():
            if not self.ci.rerun(rid, before):
                return self._hold(f"GitHub refused the re-run of cancelled run {rid}", j)
        return {"ci": "rerun", "runs": sorted(want), "reruns": count}

    # -- green
    def complete(self, j: dict) -> dict:
        """Green: every member classed on a freshly fetched tip. All live with its stamp intact lands; all
        reverted with its stamp gone is rejected; anything else is held for the watcher."""
        tip = fetch_published(self.repo)
        done: dict[str, str] = {}
        for h in self._members(j):
            done[h["id"]] = self._complete_one(h, j, tip)
        self._retire(j, f"landed on CI green: {done}")
        return {"landed": done, "attempt": j["attempt"], "tip": tip}

    def _complete_one(self, h: dict, j: dict, tip: str) -> str:
        if h.get("state") == "landed":
            if h.get("notified_at") is None:   # landed, its notification not sent: the same call announces it
                try:
                    self._done(h, tip)
                except BusRefused as exc:
                    self._hold_member(h, j, "complete", f"the landing's notification was refused: {exc}")
                    return "held"
            return "landed"
        if h.get("state") != "integrating" or h.get("attempt") != self.attempt:
            return f"settled:{h.get('state')}"
        try:
            cls, stamp = self.outcome(h, j, tip)
        except _Undecided as exc:
            self._hold_member(h, j, "complete", str(exc))
            return "held"
        if cls == "live" and stamp == "intact":
            try:
                self._done(h, tip)
                return "landed"
            except BusRefused as exc:
                self._hold_member(h, j, "complete", f"integrate-done refused: {exc}")
                return "held"
        if cls == "reverted" and stamp == "gone":
            self._reject_reverted(h, j, tip)
            return "rejected"
        self._hold_member(h, j, "complete", f"picks {cls}, stamp {stamp} on {tip[:12]}")
        return "held"

    def _reject_reverted(self, h: dict, j: dict, tip: str) -> None:
        """A member CI passed and main then reverted: rejected against the published main it was classed on."""
        self._dispose(h, ["integrate-reject", h["id"], "--stage", "reverted", "--reason",
                          f"reverted on main ({tip[:12]}) after CI passed on {str(j['candidate'])[:12]}",
                          "--main-ref", PUBLISHED_REF, "--attempt", self.attempt, "--tree", str(self.wt)],
                      "rejected:reverted")

    def _done(self, h: dict, tip: str) -> None:
        bus(self.repo, "integrate-done", h["id"], "--main-sha", tip, "--main-ref", PUBLISHED_REF,
            "--attempt", self.attempt, "--tree", str(self.wt))

    # -- red
    def _inverse(self, j: dict, tip: str) -> str | None:
        """One commit on `tip` that reverses the batch base..candidate on the non-generated paths, or None when the
        reverse does not apply cleanly (a runner changed the same lines)."""
        base, cand = str(j["base"]), str(j["candidate"])
        # Exclude generated paths plus any plan track removed on `tip` after `cand` (shared with lane_bus._rollback_proof),
        # so surviving tracks reverse their batch-introduced rows and authored edits cleanly while a deleted track never breaks apply.
        pathspec = lane_bus._rollback_pathspec(self.repo, base, cand, tip, timeout=GIT_SECS)
        reset(self.repo, self.wt, tip)
        pinned = lane_bus._apply_inverse_tree(self.repo, base, cand, tip, pathspec, timeout=GIT_SECS)
        if pinned is None:
            reset(self.repo, self.wt, tip)
            return None
        tip_tree = git(self.repo, "rev-parse", f"{tip}^{{tree}}").stdout.strip()
        if pinned == tip_tree:
            reset(self.repo, self.wt, tip)
            return ""                              # main already holds none of the batch: nothing to commit
        # Materialize the pinned inverse tree into self.wt so the sandboxed plan sync sees the exact restored sources.
        # The commit is still built from `pinned` plus only the plan/track files read back below, in a host-owned index.
        git(self.wt, "read-tree", "--reset", "-u", pinned)
        git(self.wt, "clean", "-fdq")
        msg = (f"integrator: roll back attempt {self.attempt} ({base[:9]}..{cand[:9]}), CI red on {cand[:9]}\n\n"
               f"Red: {json.dumps(j.get('ci') or {}, sort_keys=True)}\n")
        # The derived files follow the restored sources, as on every commit to main: the plan from the TODOs
        # (its sync, sandboxed like a stamp's), then COUNT.md and README.md by the count refresh's amend.
        sync = self._stuck_is_held("the plan sync", self.plan_sync, tip)
        if sync.returncode != 0:
            reset(self.repo, self.wt, tip)
            raise Refused(f"the plan sync refuses the rollback tree: {(sync.stdout + sync.stderr)[-400:]}")
        # Read through checked directory descriptors, never blocking and bounded: the sync may leave a link, a
        # FIFO or a huge file anywhere on the path, and this read runs on the host under the push lock. The plan
        # and every track the pinned tree holds are what the sync rewrites; nothing else it wrote is read.
        derived: dict[str, bytes] = {}
        for rel in self._plan_files(pinned):
            try:
                derived[rel] = read_nofollow(self.wt, rel)
            except FileNotFoundError:
                if self._plumb(["ls-tree", "--name-only", pinned, "--", rel]):
                    reset(self.repo, self.wt, tip)
                    raise Refused(f"the plan sync removed {rel}, which the rollback tree tracks") from None
                # a tree with no plan: the pinned tree stands as it is
            except (OSError, ValueError) as exc:
                reset(self.repo, self.wt, tip)
                raise Refused(f"the plan sync left {rel} unreadable as a regular file ({exc})") from None
        fd, index = tempfile.mkstemp(prefix="rollback-index-", dir=self.state)
        os.close(fd)
        try:
            self._plumb(["read-tree", pinned], Path(index))
            for rel, data in derived.items():
                entry = lane_bus._ls_tree_entry(self.repo, pinned, rel, timeout=GIT_SECS)
                mode = entry[0] if entry and entry[1] == "blob" else "100644"
                blob = self._plumb(["hash-object", "-w", "--stdin"], data=data)
                self._plumb(["update-index", "--add", "--cacheinfo", f"{mode},{blob},{rel}"], Path(index))
            tree = self._plumb(["write-tree"], Path(index))
        finally:
            Path(index).unlink(missing_ok=True)
        # The rollback restores bytes main already reviewed and published; holding main red behind the commit and
        # push gates is the larger harm (todo/answers.md Q116).
        commit = self._plumb(["commit-tree", tree, "-p", tip], data=msg.strip().encode())
        reset(self.repo, self.wt, commit)
        counted = self._count_refresh(tip, self._head(), msg.strip(), stuck_at=tip)
        if counted is not None:
            reset(self.repo, self.wt, tip)
            raise Refused(f"the count refresh refuses the rollback: {counted[-400:]}")
        return self._head()

    def rollback(self, j: dict) -> dict:
        """Red: one revert of the batch on the freshly fetched tip, journaled, pushed under the push lock; a
        non-fast-forward rebuilds it on the newer tip, at most ROLLBACK_TRIES times."""
        self.hooks.mkdir(parents=True, exist_ok=True)
        if self.sandbox == "auto":                 # the rollback's plan sync and count refresh run sandboxed
            self.sandbox = sandbox_argv(self.repo, self.wt, state=self.state)
        if self.sandbox is None:
            raise Refused("no bwrap: the rollback's derived-file tools run main's code, never unsandboxed")
        write_journal(self.state, j)
        with self._locked():
            while True:
                tip = fetch_published(self.repo)
                if j.get("rollback") and _ancestor(self.repo, str(j["rollback"]), tip):
                    break                          # the journaled revert was accepted before a restart
                tries = int(j.get("rollback_tries") or 0)
                if tries >= ROLLBACK_TRIES:
                    return self._hold(f"the rollback was rejected {tries} times as main kept moving", j)
                try:
                    revert = self._inverse(j, tip)
                except Refused as exc:             # a refusal would recur every cycle: a person decides
                    return self._hold(f"the rollback of {str(j['candidate'])[:12]} cannot be built: {exc}", j)
                except ToolStuck as exc:           # main's own tool would do the same every cycle: a person
                    return self._hold(f"the rollback of {str(j['candidate'])[:12]} cannot be built: {exc}", j)
                if revert is None:
                    return self._hold(f"the rollback of {str(j['candidate'])[:12]} conflicts on {tip[:12]}", j)
                if not revert:
                    return self._hold(f"the rollback of {str(j['candidate'])[:12]} changes nothing on "
                                      f"{tip[:12]}: main already undid the batch, so a person decides", j)
                # The revert is journaled before transport (a restart finds it accepted); only a push main
                # rejected as moved spends the budget, never a refusal before anything was sent.
                j = dict(j, rollback=revert)
                write_journal(self.state, j)
                try:
                    self._push(revert)
                    break
                except PushRejected:
                    j = dict(j, rollback_tries=tries + 1)
                    write_journal(self.state, j)
                    continue
        j = dict(j, phase="rolled-back")
        write_journal(self.state, j)
        log(self.state, f"attempt {j['attempt']} rolled back by {str(j['rollback'])[:12]}")
        return self.after_rollback(j)

    def after_rollback(self, j: dict) -> dict:
        """Every member classed on a freshly fetched tip: fully undone, a batch member is requeued to be built
        alone and a solo one is rejected with the CI result; a revived or mixed member is held."""
        tip = fetch_published(self.repo)
        members = self._members(j)
        solo = len(j.get("landing") or []) == 1
        done: dict[str, str] = {}
        for h in members:
            done[h["id"]] = self._after_rollback_one(h, dict(j, solo_batch=solo), tip, solo)
        self._retire(j, f"rolled back: {done}")
        return {"rolled_back": j["rollback"], "members": done, "attempt": j["attempt"]}

    def _after_rollback_one(self, h: dict, j: dict, tip: str, solo: bool) -> str:
        owed = "reject" if solo else "requeue"
        if h.get("state") != "integrating" or (h.get("attempt") != self.attempt and not h.get("requeue_intent")):
            return f"settled:{h.get('state')}"
        try:
            cls, stamp = self.outcome(h, j, tip)
        except _Undecided as exc:
            self._hold_member(h, j, owed, str(exc))
            return "held"
        if cls != "reverted" or stamp != "gone":
            self._hold_member(h, j, owed, f"picks {cls}, stamp {stamp} on {tip[:12]} after the rollback")
            return "held"
        self._owed(h, j, owed, tip)
        return {"reject": "rejected", "requeue": "requeued"}[owed]

    def _owed(self, h: dict, j: dict, owed: str, tip: str) -> None:
        red = json.dumps(j.get("ci") or {}, sort_keys=True)
        if owed == "reject":
            self._dispose(h, ["integrate-reject", h["id"], "--stage", "ci", "--reason",
                              f"CI red on {str(j['candidate'])[:12]}: {red}", "--main-ref", PUBLISHED_REF,
                              "--rolled-back", str(j["rollback"]), "--batch-base", str(j["base"]),
                              "--batch-tip", str(j["candidate"]), "--attempt", self.attempt,
                              "--tree", str(self.wt)], "rejected:ci")
        else:
            self._dispose(h, ["integrate-requeue", h["id"], "--attempt", self.attempt, "--solo", "--rollback",
                              str(j["rollback"]), "--reason",
                              f"CI red on the batch {str(j['candidate'])[:12]}: built alone next",
                              "--main-ref", PUBLISHED_REF, "--expect-tip", tip], "requeued")

    # -- every cycle: held members and post-rollback requeues rechecked on a fresh tip
    def recheck(self) -> dict:
        held = self.held()
        hos = read_handoffs(self.repo)
        pending = [(i, h) for i, h in hos.items() if isinstance(h.get("requeue_intent"), dict)
                   and h["requeue_intent"].get("rollback")]
        if not held and not pending:
            return {}
        tip = fetch_published(self.repo)
        out: dict[str, str] = {}
        for hid, h in pending:
            out[hid] = self._finish_intent(dict(h, id=hid), tip)
        for rec in held:
            hid = str(rec.get("handoff"))
            if hid not in out:
                out[hid] = self._recheck_held(rec, hos, tip)
        return out

    def _recheck_held(self, rec: dict, hos: dict, tip: str) -> str:
        hid = str(rec.get("handoff"))
        path = self._held_dir() / f"{hid}.json"
        h = hos.get(hid)
        if rec.get("damaged") or not h:
            return "damaged" if rec.get("damaged") else "no such handoff"
        if rec.get("kind") == "intent":           # the bus's post-rollback intent: the intent scan owns it
            if not (h.get("requeue_intent") or {}).get("rollback"):
                path.unlink(missing_ok=True)
                return f"settled:{h.get('state')}"
            return "held: post-rollback requeue"
        if h.get("state") == "landed" and h.get("notified_at") is None and rec.get("owed") == "complete":
            try:                                  # landed, its notification not sent: the record stays until it is
                self.attempt = str(rec["attempt"])
                self._done(dict(h, id=hid), str(h.get("main_sha") or tip))
            except BusRefused as exc:
                return f"held: the landing's notification was refused: {exc}"
            path.unlink(missing_ok=True)
            return "settled:landed"
        if h.get("state") != "integrating" or h.get("attempt") != rec.get("attempt"):
            path.unlink(missing_ok=True)          # someone settled it (the runner, a person)
            return f"settled:{h.get('state')}"
        j = {"attempt": rec["attempt"], "base": rec["base"], "candidate": rec["candidate"],
             "rollback": rec.get("rollback"), "ci": rec.get("ci")}
        self.attempt, self.base = str(rec["attempt"]), str(rec["base"])
        try:
            cls, stamp = self.outcome(dict(h, id=hid), j, tip)
        except _Undecided as exc:
            return self._still_held(rec, hid, f"undecided on {tip[:12]}: {exc}")
        owed = rec.get("owed")
        held = f"picks {cls}, stamp {stamp} on {tip[:12]}"
        try:
            if owed == "complete" and cls == "live" and stamp == "intact":
                self._done(dict(h, id=hid), tip)
            elif owed in ("requeue", "reject") and cls == "reverted" and stamp == "gone":
                self._owed(dict(h, id=hid), j, owed, tip)
            elif owed == "complete" and cls == "reverted" and stamp == "gone":
                self._reject_reverted(dict(h, id=hid), j, tip)
            else:
                return self._still_held(rec, hid, held)
        except (BusRefused, Refused) as exc:
            return self._still_held(rec, hid, f"{held}, its settlement refused: {exc}")
        path.unlink(missing_ok=True)
        return f"settled:{owed}"

    def _finish_intent(self, h: dict, tip: str) -> str:
        """A post-rollback requeue a stop left unfinished: finished only when the member is still undone on the
        fresh tip; a revived member is held instead."""
        intent = h["requeue_intent"]
        rec = self._attempt_record(h, intent.get("attempt"))
        rec_j = {"attempt": intent.get("attempt"), "rollback": intent.get("rollback"), "base": rec.get("base")}
        try:
            cls, stamp = self.outcome(h, rec_j, tip)
        except _Undecided as exc:
            return f"waiting: {exc}"
        if cls != "reverted" or stamp != "gone":
            self._hold_member(h, rec_j, "requeue", f"picks {cls}, stamp {stamp} on {tip[:12]} after the rollback",
                              kind="intent")
            return "held"
        try:
            bus(self.repo, "integrate-requeue", h["id"], "--attempt", str(intent.get("attempt")), "--solo",
                "--rollback", str(intent.get("rollback")), "--reason", str(intent.get("reason") or ""),
                "--main-ref", PUBLISHED_REF, "--expect-tip", tip)
        except BusRefused as exc:
            return f"waiting: {exc}"
        (self._held_dir() / f"{h['id']}.json").unlink(missing_ok=True)
        return "requeued"


def unwind_on_sigterm() -> None:
    """SIGTERM raises SystemExit, so a stopped cycle unwinds like Ctrl-C: the running git group is ended and
    reaped before the cycle lock is released, instead of the process dying with git still writing."""
    def stop(signum, _frame):
        raise SystemExit(128 + signum)
    signal.signal(signal.SIGTERM, stop)


def push_locked(argv: list[str]) -> int:
    """Run `argv` holding the bus push lock (the integrator handover: the runner's ship step, its final rebase and its
    push). The command inherits the locked descriptor, so the lock lasts while any of it runs, even if this
    wrapper is killed; it keeps the caller's environment, so the pre-push hook still sees the run."""
    if not argv:
        print("integrate: push-lock needs a command after --", file=sys.stderr)
        return 2
    path = lanes.bus_dir() / PUSH_LOCK
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)    # inheritable: the command holds it too
    try:
        end = time.monotonic() + PUSH_SECS
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    print("integrate: another push held the push lock past its limit", file=sys.stderr)
                    return EXIT_REFUSED
                time.sleep(LOCK_POLL)
        return _run_locked(argv, fd, time.monotonic() + PUSH_SECS)
    finally:
        os.close(fd)


EXIT_PUSH_TIMEOUT = 124      # the locked command ran past PUSH_SECS and its group was stopped (timeout's own code)


def _run_locked(argv: list[str], fd: int, end: float) -> int:
    """Run `argv` lock-bound with the locked descriptor `fd` until `end` (monotonic): a pull or push that stalls
    (transport, a credential helper) is stopped with its whole group then, so it never keeps the lock, even when
    this wrapper is killed outright. The group is also stopped when this wrapper exits early (an interrupt, a
    SIGTERM) and when the command exits leaving a member of its group running, since any member holds the lock."""
    try:
        bound = lock_bound(argv, max(0.0, end - time.monotonic()))
    except Refused as exc:
        print(f"integrate: {exc}", file=sys.stderr)
        return EXIT_REFUSED
    old = signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))
    # The bound leads the group and holds the lock descriptor with it: if this wrapper is killed outright, the
    # bound still stops the command at `end` and the lock is freed then.
    env = {**os.environ, "IMPOSSIBLE_OS_PUSH_LOCK_HELD": "1", "IMPOSSIBLE_OS_PUSH_LOCK_FD": str(fd)}
    proc = subprocess.Popen(bound, pass_fds=(fd,), process_group=0, env=env)  # LIFECYCLE-WAIVER: stopped with its group below
    try:
        try:
            rc = proc.wait(timeout=max(0.0, end - time.monotonic()) + GROUP_GRACE + LOCK_BOUND_SLACK)
        except subprocess.TimeoutExpired:
            rc = EXIT_PUSH_TIMEOUT
        if lock_bound_expired(rc):
            print(f"integrate: the locked command ran past {PUSH_SECS}s; its process group is stopped",
                  file=sys.stderr)
            return EXIT_PUSH_TIMEOUT
        return rc
    finally:
        _stop_group(proc)
        signal.signal(signal.SIGTERM, old)


def _stop_group(proc: subprocess.Popen) -> None:
    """Stop what is left of `proc`'s process group: SIGTERM, then SIGKILL after GROUP_GRACE, and reap `proc`.
    Blocks termination signals across the entire teardown so a second SIGTERM/SIGINT during GROUP_GRACE
    cannot abort escalation and leave a TERM-ignoring descendant holding the lock."""
    old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, STOP_SIGNALS)
    try:
        for sig in (signal.SIGTERM, signal.SIGKILL):
            if _group_gone(proc.pid, 0.0 if sig == signal.SIGTERM else GROUP_GRACE, proc=proc):
                break
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, sig)
        _group_gone(proc.pid, GROUP_GRACE, proc=proc)
        proc.wait()
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


def main(argv: list[str] | None = None) -> int:
    args_in = sys.argv[1:] if argv is None else list(argv)
    if args_in[:1] == ["push-lock"]:
        # Before the integrator's own environment scrub and signal handling: the command is the caller's.
        rest = args_in[1:]
        return push_locked(rest[1:] if rest[:1] == ["--"] else rest)
    unwind_on_sigterm()
    ap = argparse.ArgumentParser(description="The scripted integrator (shadow cycle and record).")
    sub = ap.add_subparsers(dest="cmd", required=True)
    cy = sub.add_parser("cycle")
    cy.add_argument("--live", action="store_true")
    cy.add_argument("--worktree", type=Path)
    bd = sub.add_parser("build")
    bd.add_argument("--worktree", type=Path)
    ld = sub.add_parser("land")
    ld.add_argument("--worktree", type=Path)
    st = sub.add_parser("step")
    st.add_argument("--worktree", type=Path)
    sv = sub.add_parser("serve")
    sv.add_argument("--worktree", type=Path)
    sv.add_argument("--poll-secs", type=float, default=SERVE_POLL_SECS)
    sv.add_argument("--once", action="store_true")
    rp = sub.add_parser("report")
    rp.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    scrub_environment()
    state = state_dir()
    repo = Path(git(Path.cwd(), "rev-parse", "--show-toplevel").stdout.strip())
    try:
        return _main(args, state, repo)
    except Refused as exc:
        print(f"integrate: refused: {exc}", file=sys.stderr)
        log(state, f"refused: {exc}")
        return EXIT_REFUSED


def _main(args, state: Path, repo: Path) -> int:
    if args.cmd == "build":
        return _build(args, state, repo)
    if args.cmd == "land":
        return _land(args, state, repo)
    if args.cmd == "step":
        return _step(args, state, repo)
    if args.cmd == "serve":
        return _serve(args, state, repo)
    if args.cmd == "report" or getattr(args, "live", False):
        try:
            rec = _compare(state, repo)
        except BlockingIOError:
            print("integrate: a cycle holds the lock; the record is read when it ends", file=sys.stderr)
            return EXIT_BUSY
    if args.cmd == "report":
        if args.json:
            print(json.dumps(rec, indent=1, sort_keys=True))
        else:
            print(f"shadow record: {rec['counted']}/{rec['needed']} counted, "
                  f"{rec.get('landed_with_read', 0)}/{rec['needed']} landed with fit read, "
                  f"{len(rec['disagreements'])} disagreement(s), "
                  f"{len(rec.get('read_disagreements') or [])} read disagreement(s): "
                  f"{'passes' if rec['passes'] else 'does not pass'}")
            if rec.get("post_correction_needed"):
                print(f"  post-correction landings with fit read: "
                      f"{rec.get('post_correction_landed_with_read', 0)}/{rec['post_correction_needed']}")
            if rec["unreadable"]:
                print(f"  {rec['unreadable']} damaged ledger line(s): the record cannot pass")
            for r in rec["disagreements"]:
                why = f": {r['why']}" if r.get("why") else ""
                print(f"  {r['handoff']}: {r['result']} ({r.get('verdict')} against {r['outcome']}){why}")
            for r in (rec.get("read_disagreements") or []):
                ir = r.get("integration_read") or {}
                why = f": {ir.get('reason')}" if ir.get("reason") else ""
                print(f"  {r['handoff']}: read-disagree ({ir.get('verdict')} against {r['outcome']}){why}")
        return 0 if rec["passes"] else 1
    if args.live:
        print(f"integrate: live mode is refused until the shadow record passes "
              f"({rec['counted']}/{rec['needed']} counted, {len(rec['disagreements'])} disagreement(s))",
              file=sys.stderr)
        return EXIT_REFUSED
    wt = (args.worktree or default_worktree(repo)).absolute()
    try:
        with single_instance(state):
            ready = [h for h in read_handoffs(repo).values() if h.get("state") == "ready"]
            cycle = Cycle(repo, wt, state, "auto")
            made = cycle.run(ready)
            print(json.dumps({"base": cycle.base, "observations": made}, sort_keys=True))
            return 0
    except BlockingIOError:
        print("integrate: another integrator holds the lock", file=sys.stderr)
        return EXIT_BUSY


def _build(args, state: Path, repo: Path) -> int:
    wt = (args.worktree or default_worktree(repo)).absolute()
    try:
        with single_instance(state), lease(state) as held:
            live = Live(repo, wt, state, "auto")
            live.reconcile()                       # an earlier attempt is settled whatever the record says
            handoffs = read_handoffs(repo)         # after recovery: the record and the selection read it
            rec = _compare(state, repo, locked=True, handoffs=handoffs)
            admits = admits_new_batch(state, rec, repo)      # one answer for the lease and for the build
            held.set(admits)
            if not admits:
                why = ("while a held journal waits for a person" if rec["passes"] and (state / HOLD).exists() else
                       "until integration-read replay is approved in .conclave/mechanics.json" if rec["passes"] else
                       f"until the shadow record passes ({rec['counted']}/{rec['needed']} counted, "
                       f"{len(rec['disagreements'])} disagreement(s))")
                print(f"integrate: a new build is refused {why}", file=sys.stderr)
                return EXIT_REFUSED
            ready = [h for h in handoffs.values() if h.get("state") == "ready"]   # integrate-begin revalidates
            print(json.dumps(live.build(ready), sort_keys=True))
            return 0
    except BlockingIOError:
        print("integrate: another integrator holds the lock", file=sys.stderr)
        return EXIT_BUSY


SERVE_LOCK = "serve.lock"
SERVE_FILE = "serve.json"
SERVE_POLL_SECS = 15.0


def _land_locked(
    state: Path,
    repo: Path,
    wt: Path,
    held,
    *,
    j: dict | None = None,
    pre_rec: dict | None = None,
    rechecked: list | None = None,
) -> dict:
    """Shared live-landing transaction (caller holds single_instance(state) and lease(state)):
    keeps lease unchanged while advancing an owned/held journal with no shadow scan, and judges admission
    afresh on every new selection and moved-main reselection."""
    if j is not None and (j.get("held") or j.get("phase") in ("built",) + OWNED_PHASES):
        held.keep()
    cached_rec = [pre_rec]

    def admission() -> dict:
        if cached_rec[0] is not None:
            rec = cached_rec[0]
            cached_rec[0] = None
        else:
            rec = _compare(state, repo, locked=True)
        held.set(admits_new_batch(state, rec, repo))
        return rec

    def ready() -> list[dict]:
        rec = admission()
        if not rec["passes"]:
            raise Refused(f"a new batch is refused until the shadow record passes ({rec['counted']}/"
                          f"{rec['needed']} counted, {len(rec['disagreements'])} disagreement(s))")
        if not (state / HOLD).exists() and not admits_new_batch(state, rec, repo):
            raise Refused("a new batch is refused until integration-read replay is approved in .conclave/mechanics.json")
        return [h for h in read_handoffs(repo).values() if h.get("state") == "ready"]

    lander = Lander(repo, wt, state, "auto")
    lander.admit = lambda: admits_new_batch(state, admission(), repo)   # a reselection always judges afresh
    return lander.land(ready) if rechecked is None else lander.land(ready, rechecked=rechecked)


def _land(args, state: Path, repo: Path) -> int:
    """One landing step: a journal is advanced (push, CI, completion, rollback) whatever the record says; a new
    batch starts only when no journal is held and the shadow record passes."""
    wt = (args.worktree or default_worktree(repo)).absolute()
    try:
        with single_instance(state), lease(state) as held:
            j = read_journal(state)
            out = _land_locked(state, repo, wt, held, j=j)
            print(json.dumps(out, sort_keys=True, default=str))
            return 0
    except BlockingIOError:
        print("integrate: another integrator holds the lock", file=sys.stderr)
        return EXIT_BUSY


def _clear_lease(state: Path) -> None:
    with contextlib.suppress(OSError):
        (state / lanes.INTEGRATOR_LEASE).unlink(missing_ok=True)


def _step(args, state: Path, repo: Path) -> int:
    """One automatic daemon step under single_instance(state):
    - If an interrupted `building` journal exists, reconcile it and end this iteration (no shadow scan).
    - If any other journal exists (`built`, OWNED_PHASES, or held), advance it via _land_locked (no shadow scan).
    - Otherwise settle any outstanding held members / rollback intents via Lander.recheck(), then evaluate the
      shadow record under the cycle lock: run live once it passes (with no operator step), or clear any stale
      live lease and run a shadow cycle while it does not."""
    wt = (args.worktree or default_worktree(repo)).absolute()
    try:
        with single_instance(state):
            j = read_journal(state)
            if j is not None:
                if j.get("phase") == "building":
                    Live(repo, wt, state, "auto").reconcile()
                    print(json.dumps({"mode": "live", "reconciled": True}, sort_keys=True))
                    return 0
                with lease(state) as held:
                    out = _land_locked(state, repo, wt, held, j=j)
                print(json.dumps({"mode": "live", "result": out}, sort_keys=True, default=str))
                return 0
            # Settle any outstanding held members or rollback intents and evaluate admission under one
            # failure-cleanup guard so a refused bus/fetch read never leaves a previous live lease active.
            try:
                ledger_snap: dict = {}
                rechecked = Lander(repo, wt, state, "auto").recheck()
                handoffs = read_handoffs(repo)
                ready = [h for h in handoffs.values() if h.get("state") == "ready"]
                if _compare is _ORIG_COMPARE:
                    rec = _compare(state, repo, locked=True, handoffs=handoffs, ledger_out=ledger_snap)
                else:
                    rec = _compare(state, repo, locked=True, handoffs=handoffs)
            except Exception:
                _clear_lease(state)
                raise
            if admits_new_batch(state, rec, repo):
                with lease(state) as held:
                    out = _land_locked(state, repo, wt, held, j=None, pre_rec=rec, rechecked=rechecked)
                print(json.dumps({"mode": "live", "result": out}, sort_keys=True, default=str))
                return 0
            # Falling back to shadow clears any previous live lease so the runner can take ordinary handoffs immediately.
            _clear_lease(state)
            if "obs" in ledger_snap:
                ledger_obs, unreadable = ledger_snap["obs"], ledger_snap["bad"]
            else:
                ledger_obs, unreadable = read_ledger(state)
            retry_marker = state / "replay-retry"
            try:
                retry_after_mtime = retry_marker.stat().st_mtime if retry_marker.exists() else 0.0
            except OSError:
                retry_after_mtime = 0.0
            # Single O(N) index over the ledger by (handoff, head_sha, base): avoids O(handoffs * obs) scans.
            latest_conclusive: dict[tuple[str, object, str], dict] = {}
            inconc_stats: dict[tuple[str, object, str], list] = {}  # [count_since_reset, last_at, last_reason]
            for o in ledger_obs:
                key = (str(o.get("handoff") or ""), o.get("head_sha"), str(o.get("base") or ""))
                v = o.get("verdict")
                if v in CONCLUSIVE:
                    latest_conclusive[key] = o
                elif (
                    v == "inconclusive"
                    and o.get("replay") is True
                    and int(o.get("verifier_rev") or 1) >= SHADOW_VERIFIER_REV
                ):
                    oat = float(o.get("at") or 0.0)
                    if retry_after_mtime and oat < retry_after_mtime:
                        continue
                    reason = str(o.get("reason") or "")
                    st = inconc_stats.get(key)
                    if st is None:
                        inconc_stats[key] = [1, oat, reason]
                    else:
                        st[0] += 1
                        if oat >= st[1]:
                            st[1] = oat
                            st[2] = reason
            candidates: list[tuple[dict, str, bool, float | None, bool, list[dict] | None]] = []
            seen_read_retry_batches: set[tuple[str, tuple[str, ...], tuple[tuple[str, str], ...]]] = set()

            def _queue_read_retry(uh: dict, ubase_s: str, origin: dict | None) -> None:
                if origin is None or not retry_after_mtime or retry_after_mtime <= float(origin.get("at") or 0.0):
                    return
                orig_mids = [str(x) for x in (origin.get("members") or [uh["id"]])]
                orig_heads = origin.get("member_heads") if isinstance(origin.get("member_heads"), dict) else {}
                batch_ok = True
                resolved_batch: list[dict] = []
                for mid in orig_mids:
                    mh = uh if mid == str(uh["id"]) else handoffs.get(mid)
                    if not isinstance(mh, dict):
                        batch_ok = False
                        break
                    if mid in orig_heads and orig_heads[mid] and mh.get("head_sha") != orig_heads[mid]:
                        batch_ok = False
                        break
                    resolved_batch.append(mh)
                if batch_ok and resolved_batch:
                    bkey = (
                        ubase_s,
                        tuple(orig_mids),
                        tuple((str(m["id"]), str(m.get("head_sha") or "")) for m in resolved_batch),
                    )
                    if bkey not in seen_read_retry_batches:
                        seen_read_retry_batches.add(bkey)
                        candidates.append((uh, ubase_s, True, origin.get("at"), True, resolved_batch))
                else:
                    log(state, f"skipping correction replay for {uh['id']}: original batch {orig_mids} unavailable")

            for row in (rec.get("rows") or []):
                uh = handoffs.get(row.get("handoff", ""))
                if not uh:
                    continue
                ubase = uh.get("pre_integration_main_sha") or (
                    uh.get("reject_main_sha") if uh.get("state") == "rejected" else None
                )
                if not ubase:
                    continue
                ubase_s = str(ubase)
                if (
                    row.get("result") in ("unresolved", "uncounted")
                    and row.get("why") == "no observation on the base the runner decided on"
                ):
                    candidates.append((uh, ubase_s, False, None, False, None))
                elif (
                    row.get("result") in ("disagree", "unresolved")
                    and (
                        row.get("result") == "disagree"
                        or row.get("why") == "obsolete plan-freshness observation requires re-evaluation"
                    )
                ):
                    latest = latest_conclusive.get((str(uh["id"]), uh.get("head_sha"), ubase_s))
                    if (
                        latest is not None
                        and latest.get("verdict") == "fail"
                        and latest.get("label") == "plan"
                        and int(latest.get("verifier_rev") or 1) < SHADOW_VERIFIER_REV
                    ):
                        candidates.append((uh, ubase_s, True, latest.get("at"), False, None))
                    elif (
                        row.get("result") == "disagree"
                        and row.get("outcome") in ("rejected", "reverted")
                        and row.get("verdict") == "land"
                    ):
                        _queue_read_retry(uh, ubase_s, latest)
                elif (
                    row.get("outcome") == "landed"
                    and isinstance(row.get("integration_read"), dict)
                    and row["integration_read"].get("verdict") == "reject"
                ):
                    origin = row.get("read_reject_origin")
                    if not isinstance(origin, dict):
                        origin = latest_conclusive.get((str(uh["id"]), uh.get("head_sha"), ubase_s))
                    _queue_read_retry(uh, ubase_s, origin)
            now = time.time()
            probe_cache_path = state / "replay-probe-cache.json"
            probe_cache: dict[str, dict] = {}
            try:
                raw_pc = json.loads(read_nofollow(state, "replay-probe-cache.json", limit=128 * 1024).decode("utf-8"))
                if isinstance(raw_pc, dict):
                    for k, v in raw_pc.items():
                        if isinstance(v, dict) and isinstance(v.get("at"), (int, float)):
                            probe_cache[str(k)] = {"at": float(v["at"]), "found": bool(v.get("found"))}
                        elif isinstance(v, (int, float)):
                            probe_cache[str(k)] = {"at": float(v), "found": False}
            except (OSError, ValueError):
                probe_cache = {}
            probe_cooldown = 300.0
            exhausted_missing: dict[
                str, list[tuple[dict, str, bool, float | None, bool, list[dict] | None, int, float]]
            ] = {}
            eligible: list[
                tuple[tuple[int, float, str], dict, str, bool, float | None, bool, list[dict] | None]
            ] = []
            replay_backoff: dict[str, dict] = {}
            for uh, ubase_s, force_reeval, sup_at, req_read, batch_members in candidates:
                st = inconc_stats.get((str(uh["id"]), uh.get("head_sha"), ubase_s))
                attempts, last_at, last_reason = (st[0], st[1], st[2]) if st is not None else (0, 0.0, "")
                if attempts >= REPLAY_MAX_ATTEMPTS:
                    if last_reason in ("decision base commit not found", "decision base lookup timed out"):
                        exhausted_missing.setdefault(ubase_s, []).append(
                            (uh, ubase_s, force_reeval, sup_at, req_read, batch_members, attempts, last_at)
                        )
                    else:
                        replay_backoff[str(uh["id"])] = {"attempts": attempts, "status": "exhausted"}
                    continue
                cooldown = 0.0 if attempts == 0 else (3600.0 if attempts >= 7 else 60.0 * (2 ** (attempts - 1)))
                if attempts > 0 and (now - last_at) < cooldown:
                    replay_backoff[str(uh["id"])] = {
                        "attempts": attempts,
                        "retry_after": round(cooldown - (now - last_at), 1),
                    }
                    continue
                eligible.append(
                    ((attempts, last_at, str(uh["id"])), uh, ubase_s, force_reeval, sup_at, req_read, batch_members)
                )
            # Deduplicated, cooldown-gated, budget-bounded recovery probes for exhausted missing/timed-out bases.
            # Successful probes are cached with found=True so they never re-probe or monopolize rotation while
            # waiting for replay capacity.
            probe_dirty = False
            for stale_b in [b for b in probe_cache if b not in exhausted_missing]:
                probe_cache.pop(stale_b, None)
                probe_dirty = True
            recovered_bases: set[str] = set()
            for b, group in exhausted_missing.items():
                entry = probe_cache.get(b)
                if entry and entry.get("found") is True:
                    newest_fail = max((g[7] for g in group), default=0.0)
                    if newest_fail > float(entry.get("at") or 0.0):
                        probe_cache[b] = {"at": newest_fail, "found": False}
                        probe_dirty = True
                    else:
                        recovered_bases.add(b)
            due_bases = sorted(
                (
                    b for b in exhausted_missing
                    if b not in recovered_bases
                    and (now - float((probe_cache.get(b) or {}).get("at") or 0.0)) >= probe_cooldown
                ),
                key=lambda b: (float((probe_cache.get(b) or {}).get("at") or 0.0), b),
            )
            probe_deadline = time.monotonic() + 5.0
            for ubase_s in due_bases[:BATCH_MAX]:
                left = probe_deadline - time.monotonic()
                if left <= 0.05:
                    break
                found = False
                try:
                    chk = git(repo, "cat-file", "-e", f"{ubase_s}^{{commit}}", check=False, timeout=left)
                    found = chk.returncode == 0
                except subprocess.TimeoutExpired:
                    log(state, f"recovery probe timed out for base {ubase_s[:12]}")
                probe_cache[ubase_s] = {"at": now, "found": found}
                probe_dirty = True
                if found:
                    recovered_bases.add(ubase_s)
            if probe_dirty:
                try:
                    lanes._atomic_write(probe_cache_path, json.dumps(probe_cache, sort_keys=True))
                except OSError as exc:
                    log(state, f"recovery probe cache write skipped ({exc})")
            for ubase_s, group in exhausted_missing.items():
                if ubase_s in recovered_bases:
                    for uh, _b, force_reeval, sup_at, req_read, batch_members, attempts, last_at in group:
                        eligible.append(
                            ((attempts, last_at, str(uh["id"])), uh, ubase_s, force_reeval, sup_at, req_read, batch_members)
                        )
                else:
                    for uh, _b, _fr, _sa, _rr, _bm, attempts, _la in group:
                        replay_backoff[str(uh["id"])] = {"attempts": attempts, "status": "exhausted"}
            eligible.sort(key=lambda item: item[0])
            if not ready and not eligible:
                payload: dict = {"mode": "shadow", "observations": []}
                if replay_backoff:
                    payload["replay_backoff"] = replay_backoff
                print(json.dumps(payload, sort_keys=True))
                return 0
            cycle = Cycle(repo, wt, state, "auto")
            if not unreadable and hasattr(cycle, "_records"):
                cycle._records = list(ledger_obs)
            made: list[dict] = []
            if ready:
                made.extend(cycle.run(ready))
            failed_bases: set[str] = set()
            replayed_count = 0
            for _key, uh, ubase_s, force_reeval, sup_at, req_read, batch_members in eligible:
                if ubase_s in failed_bases:
                    continue
                if replayed_count >= BATCH_MAX:
                    break
                replayed_count += 1
                if req_read:
                    replayed = cycle.replay_on_base(
                        uh, ubase_s, force_reeval=force_reeval, supersedes=sup_at,
                        require_read=True, batch_members=batch_members,
                    )
                else:
                    replayed = cycle.replay_on_base(uh, ubase_s, force_reeval=force_reeval, supersedes=sup_at)
                made.extend(replayed)
                if any(
                    o.get("verdict") == "inconclusive"
                    and o.get("reason") in ("decision base commit not found", "decision base lookup timed out")
                    for o in replayed
                ):
                    failed_bases.add(ubase_s)
                    probe_cache[ubase_s] = {"at": time.time(), "found": False}
                    try:
                        lanes._atomic_write(probe_cache_path, json.dumps(probe_cache, sort_keys=True))
                    except OSError as exc:
                        log(state, f"recovery probe cache write skipped ({exc})")
            payload = {"mode": "shadow", "base": cycle.base, "observations": made}
            if replay_backoff:
                payload["replay_backoff"] = replay_backoff
            print(json.dumps(payload, sort_keys=True))
            return 0
    except BlockingIOError:
        print("integrate: another integrator holds the lock", file=sys.stderr)
        return EXIT_BUSY


def _write_serve_record(state: Path, data: dict) -> None:
    """Atomically write `serve.json` through an exclusively created regular temp file (never blocks on a FIFO)."""
    fd, tmp_name = tempfile.mkstemp(prefix=f".{SERVE_FILE}.", dir=state)
    tmp = Path(tmp_name)
    try:
        payload = (json.dumps(data, sort_keys=True) + "\n").encode("utf-8")
        try:
            view = memoryview(payload)
            while view:
                n = os.write(fd, view)
                view = view[n:]
        finally:
            os.close(fd)
        os.replace(tmp, state / SERVE_FILE)
    except Exception:
        with contextlib.suppress(OSError):
            tmp.unlink(missing_ok=True)
        raise


def _serve(args, state: Path, repo: Path) -> int:
    """Persistent integrator supervisor started with the lanes: holds serve.lock (one instance), spawns one
    short-lived `integrate.py step` child per iteration so `live.json` leases belong to the active step (never
    pinned permanently by the daemon), transitions shadow -> live automatically when the shadow record passes,
    and unwinds cooperatively on SIGTERM/SIGINT."""
    state.mkdir(parents=True, exist_ok=True)
    lock_fd = os.open(state / SERVE_LOCK, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(lock_fd)
        print("integrate: another integrator daemon holds serve.lock", file=sys.stderr)
        return EXIT_BUSY

    stop_flag = [False]
    active_child: list[subprocess.Popen | None] = [None]

    def _on_stop(_sig, _frame):
        stop_flag[0] = True
        child = active_child[0]
        if child is not None and child.poll() is None:
            with contextlib.suppress(ProcessLookupError, OSError):
                child.send_signal(signal.SIGTERM)

    old_term = signal.signal(signal.SIGTERM, _on_stop)
    old_int = signal.signal(signal.SIGINT, _on_stop)
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    rec = {
        "pid": pid,
        "start": start,
        "repo": str(repo),
        "mode": "starting",
        "started_at": time.time(),
        "updated_at": time.time(),
    }
    _write_serve_record(state, rec)
    log(state, f"serve: started pid={pid} repo={repo}")
    last_mode = ""
    poll_secs = max(0.05, float(args.poll_secs))
    step_cmd = [sys.executable, str(Path(__file__).resolve()), "step"]
    if args.worktree:
        step_cmd.extend(["--worktree", str(args.worktree)])
    last_rc = 0
    try:
        while not stop_flag[0]:
            if not args.once:
                try:
                    runner_up = lanes._runner_live()
                except lanes.LifeError as exc:
                    log(state, f"serve: runner probe indeterminate ({exc}); retrying")
                    end = time.monotonic() + poll_secs
                    while not stop_flag[0] and time.monotonic() < end:
                        time.sleep(min(0.1, max(0.0, end - time.monotonic())))
                    continue
                if not runner_up:
                    log(state, "serve: runner no longer live; stopping")
                    break
            if stop_flag[0]:
                break
            proc = subprocess.Popen(
                step_cmd,
                cwd=str(repo),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            active_child[0] = proc
            if stop_flag[0] and proc.poll() is None:
                with contextlib.suppress(ProcessLookupError, OSError):
                    proc.send_signal(signal.SIGTERM)
            try:
                out, err = proc.communicate()
            finally:
                active_child[0] = None
            last_rc = proc.returncode
            if proc.returncode == 0:
                mode = last_mode
                if out.strip():
                    try:
                        payload = json.loads(out.strip().splitlines()[-1])
                        parsed = str(payload.get("mode") or "")
                        if parsed in ("shadow", "live"):
                            mode = parsed
                    except ValueError:
                        pass
                if mode and mode != last_mode:
                    if last_mode == "shadow" and mode == "live":
                        log(state, "serve: transition shadow -> live (shadow record passed)")
                    else:
                        log(state, f"serve: mode={mode}")
                    last_mode = mode
                if mode:
                    rec["mode"] = mode
                rec["updated_at"] = time.time()
                _write_serve_record(state, rec)
            elif proc.returncode == EXIT_BUSY:
                log(state, "serve: cycle lock busy; retrying next poll")
            elif not stop_flag[0]:
                tail = (err or out or "").strip().splitlines()
                msg = tail[-1][:200] if tail else f"rc={proc.returncode}"
                log(state, f"serve: step failed (rc={proc.returncode}): {msg}")
            if args.once or stop_flag[0]:
                break
            end = time.monotonic() + poll_secs
            while not stop_flag[0] and time.monotonic() < end:
                time.sleep(min(0.1, max(0.0, end - time.monotonic())))
        return last_rc if args.once else 0
    finally:
        signal.signal(signal.SIGTERM, old_term)
        signal.signal(signal.SIGINT, old_int)
        with contextlib.suppress(OSError):
            (state / SERVE_FILE).unlink(missing_ok=True)
        log(state, f"serve: stopped pid={pid}")
        os.close(lock_fd)


def _compare(state: Path, repo: Path, locked: bool = False, handoffs: dict | None = None,
             ledger_out: dict | None = None) -> dict:
    """The record from one ledger snapshot, one bus snapshot and the fetched main's commit, taken together
    under the cycle lock so no observation is appended between them; the git reads of the landings run after
    it is released, over those snapshots and immutable objects. BlockingIOError while a cycle runs."""
    fmt = git(repo, "rev-parse", "--show-object-format").stdout.strip()
    with (contextlib.nullcontext() if locked else single_instance(state)):   # `locked`: the caller holds it
        obs, bad = read_ledger(state, {"sha1": 40, "sha256": 64}.get(fmt))
        if ledger_out is not None:
            ledger_out["obs"] = obs
            ledger_out["bad"] = bad
        if handoffs is None:
            handoffs = read_handoffs(repo)
        deadline = time.monotonic() + LANDING_SCAN_SECS    # the scan's one clock starts at the tip read
        try:
            with candidate_clock(deadline):
                tip = published_tip(repo)
        except subprocess.TimeoutExpired:
            tip = TIP_TIMED_OUT
    conclusive_obs = [o for o in obs if o.get("verdict") in CONCLUSIVE]
    observed = {o["handoff"] for o in conclusive_obs}
    cache_path = state / "compare-cache.json"
    cache_key = None
    if tip != TIP_TIMED_OUT:
        cache_key = hashlib.sha256(
            json.dumps({"obs": conclusive_obs, "bad": bad, "handoffs": handoffs, "tip": tip,
                        "verifier_rev": SHADOW_VERIFIER_REV, "compare_rev": COMPARE_CACHE_REV},
                       sort_keys=True, default=str).encode("utf-8")
        ).hexdigest()
        try:
            cached = json.loads(read_nofollow(state, "compare-cache.json", limit=512 * 1024).decode("utf-8"))
            if (
                isinstance(cached, dict)
                and cached.get("key") == cache_key
                and isinstance(cached.get("rec"), dict)
                and cached["rec"].get("compare_rev") == COMPARE_CACHE_REV
            ):
                return cached["rec"]
        except (OSError, ValueError):
            pass
    sticky_path = state / "counted-verdicts.json"
    sticky: dict[str, dict] = {}
    try:
        raw_sticky = json.loads(read_nofollow(state, "counted-verdicts.json", limit=512 * 1024).decode("utf-8"))
        if isinstance(raw_sticky, dict):
            sticky = raw_sticky
    except (OSError, ValueError):
        sticky = {}

    reverted, undecided = landing_outcomes(repo, handoffs, observed, tip=tip, deadline=deadline)
    # Preserve earlier counted verdicts when main later moves on and makes a standing landing undecidable
    # (never override an actual rollback in `reverted`).
    if undecided and sticky:
        for hid in list(undecided):
            if hid in reverted:
                continue
            prev = sticky.get(hid)
            h = handoffs.get(hid) or {}
            if not (isinstance(prev, dict) and h.get("state") == "landed"):
                continue
            if (
                prev.get("compare_rev") == COMPARE_CACHE_REV
                and prev.get("head_sha") == h.get("head_sha")
                and prev.get("base") == (h.get("pre_integration_main_sha") or "")
            ):
                undecided.pop(hid, None)

    main_fixed = main_fixed_landings(repo, handoffs, observed, deadline=deadline)
    rec = compare(obs, handoffs, unreadable=bad, reverted=reverted, undecided=undecided, main_fixed=main_fixed)

    # Persist counted landed verdicts so future main moves cannot erase them; drop any reverted handoff.
    sticky_changed = False
    for hid in reverted:
        if hid in sticky:
            sticky.pop(hid, None)
            sticky_changed = True
    for row in rec.get("rows") or []:
        hid = row.get("handoff")
        if not hid or row.get("outcome") != "landed" or row.get("result") not in ("agree", "stricter"):
            continue
        h = handoffs.get(hid) or {}
        entry = {
            "compare_rev": COMPARE_CACHE_REV,
            "head_sha": h.get("head_sha"),
            "base": h.get("pre_integration_main_sha") or "",
            "verdict": row.get("verdict"),
            "result": row.get("result"),
        }
        if sticky.get(hid) != entry:
            sticky[hid] = entry
            sticky_changed = True
    if sticky_changed:
        try:
            fd, tmp_name = tempfile.mkstemp(prefix=".counted-verdicts.", dir=state)
            tmp = Path(tmp_name)
            try:
                payload = json.dumps(sticky, sort_keys=True, default=str).encode("utf-8")
                try:
                    view = memoryview(payload)
                    while view:
                        n = os.write(fd, view)
                        view = view[n:]
                finally:
                    os.close(fd)
                os.replace(tmp, sticky_path)
            except Exception:
                with contextlib.suppress(OSError):
                    tmp.unlink(missing_ok=True)
        except OSError:
            pass
    if cache_key is not None and not undecided:
        try:
            fd, tmp_name = tempfile.mkstemp(prefix=".compare-cache.", dir=state)
            tmp = Path(tmp_name)
            try:
                payload = json.dumps({"key": cache_key, "rec": rec}, sort_keys=True, default=str).encode("utf-8")
                try:
                    view = memoryview(payload)
                    while view:
                        n = os.write(fd, view)
                        view = view[n:]
                finally:
                    os.close(fd)
                os.replace(tmp, cache_path)
            except Exception:
                with contextlib.suppress(OSError):
                    tmp.unlink(missing_ok=True)
        except OSError:
            pass
    return rec


_ORIG_COMPARE = _compare


if __name__ == "__main__":
    sys.exit(main())
