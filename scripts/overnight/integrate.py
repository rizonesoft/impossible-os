#!/usr/bin/env python3
"""The scripted integrator: lands ready lane handoffs in batches, with no model.

Design: docs/specs/2026-12-02-scripted-integrator-design.md. This file holds the shadow cycle and its record
(the shadow cycle section of the lanes roadmap); live landing and the culprit judge and lane wiring come later.

    integrate.py cycle            one shadow cycle: pick, check, record a verdict per handoff; nothing shared moves
    integrate.py cycle --live     refused (exit 3) until the shadow record passes
    integrate.py report [--json]  the shadow record compared with the runner's outcomes, and whether it passes

A shadow cycle reads the lane bus and never writes it, never pushes, and runs candidate checks in a bwrap
boundary that keeps the live bus, the primary checkout, the lane worktrees and push credentials out of their
reach (todo/answers.md Q109: reviewed worker code making a mistake is the threat model, not hostile code).
"""
from __future__ import annotations

import argparse
import contextlib
import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts" / "overnight"))

import lane_bus  # noqa: E402
import lanes  # noqa: E402
import verify_tier  # noqa: E402

BATCH_MAX = 6               # handoffs per cycle (design part 3 step 2)
PASS_COUNT = 10             # counted handoffs the shadow record needs before live mode
GIT_SECS = 300              # any one git call
LANDING_SCAN_SECS = 600     # the report's whole read of the observed landings
PATHS_SECS = 60             # one handoff's range diff
MARKER = "integrator-owned"  # in the worktree's private git dir: this integrator created it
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


class Refused(Exception):
    """The cycle must not run: the worktree is not the integrator's own, or what protects others is unknown."""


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
        yield
    finally:
        _CLOCK[0] = prev


STOP_SIGNALS = {signal.SIGINT, signal.SIGTERM}
STOP_POLL = 0.1             # how soon a held-off stop is acted on while git runs


class _Stopped(Exception):
    """A stop signal is pending: end the git group, then let the signal be delivered."""


def git(cwd: Path, *args: str, check: bool = True, timeout: float = GIT_SECS,
        raw: bool = False) -> subprocess.CompletedProcess:
    if _CLOCK[0] is not None:
        left = _CLOCK[0] - time.monotonic()
        if left <= 0:
            raise subprocess.TimeoutExpired(["git", *args], 0)
        timeout = min(timeout, left)
    argv = ["git", "-C", str(cwd), *args]
    # SIGINT and SIGTERM are held pending for the whole call, from before the fork until the git group is ended
    # and reaped, and delivered only when the mask is restored below: no stop, first or second, can land
    # between the fork and the cleanup or inside the cleanup, so git never outlives the cycle lock.
    mask = signal.pthread_sigmask(signal.SIG_BLOCK, STOP_SIGNALS)
    try:
        return _git_held(argv, args, check, timeout, mask, raw)
    except _Stopped:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)    # its handler runs here and normally raises
        raise RuntimeError(f"git {' '.join(args[:3])} stopped by a signal") from None
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)


def _git_held(argv: list[str], args: tuple, check: bool, timeout: float, mask,
              raw: bool) -> subprocess.CompletedProcess:
    def unmask():                              # git itself starts with the caller's own mask
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
    # Its own process group, ended whole: subprocess.run would end only git itself, and a child it started
    # (cherry-pick --abort runs reset --merge) could keep writing the index the recovery then resets.
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=not raw,
                          start_new_session=True,  # LIFECYCLE-WAIVER: one git call, waited on here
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
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            proc.communicate()
            if isinstance(exc, subprocess.TimeoutExpired):
                raise subprocess.TimeoutExpired(argv, timeout) from None
            raise
    r = subprocess.CompletedProcess(argv, proc.returncode, out, err)
    if check and r.returncode != 0:
        err = r.stderr.decode(errors="replace") if raw else r.stderr
        raise RuntimeError(f"git {' '.join(args[:3])} failed ({r.returncode}): {err.strip()[:300]}")
    return r


def log(state: Path, msg: str) -> None:
    state.mkdir(parents=True, exist_ok=True)
    with open(state / "cycle.log", "a", encoding="utf-8") as fh:
        fh.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S')} {msg}\n")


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
    """Why `wt` is not the integrator's own worktree, or None. Checked before every reset: the resolved path
    is a root git lists for this repository, not its first (primary) entry, with a detached HEAD, and the
    marker this integrator wrote when it created the worktree is in its private git dir."""
    wt = wt.resolve()
    entries = _worktrees(repo)
    match = [e for e in entries if Path(str(e.get("worktree", ""))).resolve() == wt]
    if not match:
        return f"{wt} is not a worktree registered with this repository"
    if entries and Path(str(entries[0].get("worktree", ""))).resolve() == wt:
        return f"{wt} is the primary checkout"
    if "detached" not in match[0]:
        return f"{wt} has a branch checked out, not a detached HEAD"
    if wt in [p.resolve() for p in lane_worktrees(repo)]:
        return f"{wt} is a lane worktree"
    gitdir = Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
    if not (gitdir / MARKER).is_file():
        return f"{wt} was not created by the integrator (no {MARKER} marker)"
    return None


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
    ro = [p for p in dict.fromkeys(Path(x).resolve() for x in [lanes.state_dir(), primary.parent, primary, *trees,
                                                                *local_remotes(repo)]) if p.exists()]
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
    keep += [f"GIT_CONFIG_COUNT={len(cfg)}", "GIT_TERMINAL_PROMPT=0"]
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


def tree_dirty(wt: Path, head: str) -> bool:
    """A check left the candidate different from the commit it was given: another HEAD, a tracked change, or
    an untracked file that is not ignored (a build discovers sources with find, so a stray .c file is built)."""
    def g(*args, check=True):
        return git(wt, *args, check=check)

    if g("rev-parse", "HEAD", check=False).stdout.strip() != head:
        return True
    if g("diff", "--quiet", "HEAD", "--", check=False).returncode != 0:
        return True
    if g("status", "--porcelain", "--untracked-files=all").stdout.strip():
        return True
    ignored = g("status", "--porcelain", "--ignored=matching", "--untracked-files=normal").stdout
    return any(line.startswith("!! ") and not check_output(line[3:]) for line in ignored.splitlines())


def check_output(path: str) -> bool:
    """An ignored path a check is expected to leave: the top-level build directory or a tool cache at the top,
    which no build searches for sources. Anything else ignored (src/kernel/build/x.c by the build/ rule, a
    file in a __pycache__ under src/, which the sandbox stops Python writing) could feed the build."""
    return path.strip('"').rstrip("/").split("/")[0] in ("build", ".pytest_cache", ".ruff_cache")


class Cycle:
    """One shadow cycle over the ready handoffs. `runner` runs one check argv (verify_tier._run_group in
    production); `sandbox` is the bwrap prefix, None to run nothing (every check inconclusive), or "auto" to
    build it once the worktree exists."""

    def __init__(self, repo: Path, wt: Path, state: Path, sandbox: list[str] | str | None, runner=None,
                 budget: float = verify_tier.DEFAULT_BUDGET):
        self.repo, self.wt, self.state = repo.resolve(), wt, state
        self.sandbox, self.budget = sandbox, budget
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

    def record(self, handoff: dict, verdict: str, reason: str, members: list[dict], **extra) -> None:
        obs = {"at": time.time(), "handoff": handoff["id"], "head_sha": handoff.get("head_sha"),
               "todo": handoff.get("todo_file"), "section": handoff.get("section"), "base": self.base,
               "members": [m["id"] for m in members], "solo": len(members) == 1, "verdict": verdict,
               "reason": reason, **extra}
        records = self._ledger()               # a damaged ledger refuses here: an append would reseal it
        write_ledger(self.state, records + [obs])
        records.append(obs)
        log(self.state, f"{handoff['id']} {verdict} ({reason}) on {self.base[:12]} with {obs['members']}")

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
        return verify_tier.checks(verify_tier.classify(paths), paths, self.wt, paths_file=paths_file,
                                  control_plane=lambda ps: verify_tier.manifest_match(ps, text))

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
        for c in plan:
            left = deadline - time.monotonic()
            if left <= 0:
                return dict(expired, label=c["label"])
            wrapped = dict(c, argv=prefix + c["argv"])
            ok, results = verify_tier.run_checks([wrapped], root=self.wt, runner=self.runner, budget=left)
            res = results[-1] if results else {}
            if tree_dirty(self.wt, head):
                return {"status": "inconclusive", "label": c["label"], "why": "the check changed the candidate"}
            if time.monotonic() > deadline:
                return dict(expired, label=c["label"])
            if not ok:
                if res.get("envelope") is None:   # a timeout or an unreadable verdict proves nothing
                    return {"status": "inconclusive", "label": c["label"], "why": res.get("problem")}
                art = (res.get("envelope") or {}).get("artifact") or (res.get("envelope") or {}).get("log")
                return {"status": "red", "label": c["label"], "artifact": art, "paths": paths, "check": c}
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
            r = self.check(remaining, assembled=fresh, deadline=deadline if fresh else None)
            fresh = False
            if r["status"] == "green":
                for h in remaining:
                    self.record(h, "land", "checks green", remaining, tier=verify_tier.classify(r["paths"]))
                break
            if r["status"] == "inconclusive":
                for h in remaining:
                    self.record(h, "inconclusive", r.get("why") or "", remaining, label=r.get("label"))
                break
            suspect, stop = self._first_failing(remaining, r)
            if stop:
                for h in remaining:
                    self.record(h, "inconclusive", stop, remaining)
                break
            remaining = [h for h in remaining if h["id"] != suspect["id"]]
        reset(self.repo, self.wt, self.base)
        return self.observations()[start:]

    def _first_failing(self, members: list[dict], red: dict) -> tuple[dict | None, str | None]:
        """Find the first failing prefix by binary search (`red` is the whole batch's red result), then confirm
        its last member: alone it must fail the same check, and B alone must pass that check as the suspect's
        paths plan it. Records fail (confirmed) or interaction, and returns the member to drop; or a reason to
        stop with nothing recorded."""
        want = red.get("label")
        lo, hi = 1, len(members)
        while lo < hi:
            mid = (lo + hi) // 2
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
        solo = last[1] if last and last[0] == (suspect["id"],) else self.check([suspect])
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
    with lanes.bus_lock():
        try:                                   # a small regular file only: a FIFO must not hold the bus lock
            meta = json.loads(lanes._read_record(lanes.bus_dir() / "repo.json").decode("utf-8"))
        except FileNotFoundError:
            raise Refused(f"the lane bus under {lanes.bus_dir()} is bound to no repository") from None
        except (OSError, ValueError, UnicodeDecodeError) as exc:
            raise Refused(f"the lane bus owner file is unreadable ({exc})") from None
        owner = str((meta or {}).get("common_dir") or "").strip() if isinstance(meta, dict) else ""
        if not owner or Path(owner).resolve() != common:
            raise Refused(f"the lane bus belongs to {owner or 'no repository'}, not {common}")
        data = lane_bus._load_handoffs()
    return {hid: dict(h, id=hid) for hid, h in (data.get("handoffs") or {}).items()}


PUBLISHED_REF = "refs/remotes/origin/main"
_ABSENT = None


class _Undecided(Exception):
    """A landing whose outcome on the fetched main cannot be read; the message says why."""


def _ancestor(repo: Path, a: str, b: str) -> bool:
    """Whether a is an ancestor of b; an error (a missing or damaged object) is undecided, never a no."""
    rc = git(repo, "merge-base", "--is-ancestor", a, b, check=False).returncode
    if rc not in (0, 1):
        raise _Undecided(f"cannot read {a[:12]} against {b[:12]}")
    return rc == 0


def _worker_copies(repo: Path, h: dict, main_sha: str) -> list[str]:
    """For a landing recorded without picks: each worker commit, or the copy of it on the landing found by the
    bus's own patch id (a merged commit is itself, a cherry-picked one is its copy). A worker commit with no
    copy, or a range that cannot be read, leaves the landing undecided."""
    pre, head = str(h.get("pre_integration_main_sha") or ""), str(h.get("head_sha") or "")
    base = str(h.get("base_sha") or "") or pre
    if not pre or not head:
        raise _Undecided("no recorded commits and no worker range")
    worker = git(repo, "rev-list", "--reverse", head, f"^{base}", check=False)
    landing = git(repo, "rev-list", "--reverse", main_sha, f"^{pre}", check=False)
    if worker.returncode != 0 or landing.returncode != 0:
        raise _Undecided("the worker or landing range cannot be read")
    if not worker.stdout.split():
        raise _Undecided("the worker range is empty")
    copies: dict[str, list[str]] | None = None
    out = []
    for w in worker.stdout.split():             # oldest first: each copy on the landing is used once, in order
        if _ancestor(repo, w, main_sha):
            out.append(w)
            continue
        if copies is None:
            copies = {}
            for c in landing.stdout.split():
                if c not in out:
                    copies.setdefault(_patch_id(repo, c), []).append(c)
        mine = copies.get(_patch_id(repo, w)) or []
        if not mine:
            raise _Undecided(f"worker commit {w[:12]} has no copy on the landing")
        out.append(mine.pop(0))
    return out


def _patch_id(repo: Path, sha: str) -> str:
    """The bus's own patch id for a commit; a read failure is undecided, an empty change matches nothing."""
    try:
        pid = lane_bus._commit_patch_id(repo, sha, deadline=_CLOCK[0])
    except subprocess.TimeoutExpired:
        raise                                   # the scan's clock: the caller names it
    except (lane_bus.BusError, subprocess.SubprocessError, OSError) as exc:
        raise _Undecided(f"cannot read the change of {sha[:12]} ({type(exc).__name__})") from None
    return pid or f"empty:{sha}"


def _landing_picks(repo: Path, h: dict, main_sha: str) -> list[str]:
    """The handoff's own commits on its landing, oldest first: its recorded picks, or for a landing recorded
    without them (a direct merge of the worker's commits) the worker's commits the landing brought in. A
    rebuilt candidate's abandoned picks are off the landing and dropped; anything unreadable is undecided."""
    recorded = [str(x) for x in h.get("integrated_shas") or []] or _worker_copies(repo, h, main_sha)
    # One process for every pick: unreadable (or not an object id at all) is undecided; a readable pick that is
    # off the landing is dropped by the walk below.
    if not recorded or not all(re.fullmatch(r"[0-9a-f]{7,64}", c) for c in recorded):
        raise _Undecided("cannot read a recorded commit (not an object id)")
    r = git(repo, "rev-parse", *(f"{c}^{{commit}}" for c in recorded), check=False)
    full = r.stdout.split()
    if r.returncode != 0 or len(full) != len(recorded):
        raise _Undecided("cannot read a recorded commit")
    start = git(repo, "merge-base", "--octopus", *(f"{c}^" for c in full), check=False)
    walk = git(repo, "rev-list", "--reverse", "--topo-order", main_sha, f"^{start.stdout.strip()}", check=False)
    if start.returncode != 0 or not start.stdout.strip() or walk.returncode != 0:
        raise _Undecided("cannot read where its commits sit on the landing")
    keep = set(full)
    return [c for c in walk.stdout.split() if c in keep]     # one walk: landing order, abandoned picks absent


def _net_change(repo: Path, picks: list[str]) -> dict[str, list[tuple]]:
    """Each path the picks changed, with each touching pick's own (entry before, entry after, pick) in landing
    order,
    an entry being (mode, object) or absent. The lane map's generated paths (the COUNT.md and README refresh
    main's hook folds into every commit) are left out, as the bus leaves them out; commits between the picks
    are not part of it."""
    spec = lane_bus._generated_pathspec(repo)
    net: dict[str, list[tuple]] = {}
    for c in picks:
        r = git(repo, "diff-tree", "-r", "-z", "--no-renames", "--no-commit-id", f"{c}^", c, *spec, check=False)
        if r.returncode != 0:
            raise _Undecided(f"cannot read the change of {c[:12]}")
        parts = r.stdout.split("\0")
        for meta, path in zip(parts[0::2], parts[1::2]):
            if not meta.startswith(":"):
                continue
            old_mode, new_mode, old_obj, new_obj = meta[1:].split()[:4]
            old = _ABSENT if set(old_mode) == {"0"} else (old_mode, old_obj)
            new = _ABSENT if set(new_mode) == {"0"} else (new_mode, new_obj)
            net.setdefault(path, []).append((old, new, c))
    return net


def _touched_between(repo: Path, picks: list[str], paths: list[str]) -> dict[str, set[str]]:
    """For each of these paths another commit changed between two picks that touch it, the picks that follow
    such a change of it (where its steps break): one history query for the landing, oldest first, read
    from git's own history rather than inferred from matching entries (main can delete and recreate identical
    bytes). Unreadable history is undecided."""
    if not paths or len(picks) < 2:
        return {}
    r = git(repo, "--literal-pathspecs", "log", "--full-history", "-m", "--no-renames", "--topo-order",
            "--reverse", "--format=%x01%H", "--name-only", "-z", f"{picks[0]}^..{picks[-1]}", "--", *paths,
            check=False)
    if r.returncode != 0:
        raise _Undecided("cannot read the history between its commits")
    mine, picked, pending, breaks = set(picks), set(), set(), {}
    for entry in r.stdout.split("\x01")[1:]:          # \x01<sha>\0\n<path>\0<path>\0...
        sha, _, names = entry.partition("\0")
        for name in (x for x in names.lstrip("\n").split("\0") if x):
            if sha not in mine:
                if name in picked:                     # only a change after a pick of it can sit between two
                    pending.add(name)
            else:
                picked.add(name)
                if name in pending:
                    pending.discard(name)
                    breaks.setdefault(name, set()).add(sha)
    return breaks


def _blob_id(data: bytes, fmt: str) -> str:
    return hashlib.new(fmt, b"blob %d\0" % len(data) + data).hexdigest()


def _segments(steps: list[tuple], breaks: set[str] | frozenset = frozenset()) -> list[tuple]:
    """The picks' changes to one path as steps to judge: consecutive modifications compose into one unless
    another commit changed the path between them (the pick follows a break, `breaks`); a creation is always
    a step of its own, judged by the file's unbroken existence, never composed with later edits."""
    out: list[list] = []
    for before, after, pick in steps:
        if out and pick not in breaks and out[-1][0] is not _ABSENT and before is not _ABSENT:
            out[-1][1] = after
        else:
            out.append([before, after])
    return [(b, a) for b, a in out]


def _path_state(repo: Path, steps: list[tuple], now, fmt: str, added_broken: bool,
                breaks: set[str] | frozenset = frozenset()) -> str:
    """One changed path against the tip: "stands", "undone", "partial" (some steps each) or "unknown". An
    exact entry decides it. Otherwise the tip's mode must be the landed one (a mode put back or a different
    kind of entry is never evidence), and each step (`_segments`) must agree: a creation stands only if
    nothing deleted the path or changed its kind since the landing (`added_broken`, read for all such paths
    at once); a modification stands or is undone when reapplying it or its inverse onto the tip is a clean
    `git merge-file` whose result is the tip's own bytes. An edit main made between two picks is never part
    of a step. Nothing is written to the repository. Anything else is unknown."""
    old, new = steps[0][0], steps[-1][1]
    if now == new:
        return "stands"
    if now == old:
        return "undone"
    if now is _ABSENT or new is _ABSENT or now[0] != new[0]:
        return "unknown"

    def unchanged(base: str, other: str) -> bool:
        r = git(repo, "merge-file", "--stdout", "--object-id", now[1], base, other, check=False, raw=True)
        return r.returncode == 0 and _blob_id(r.stdout, fmt) == now[1]

    each = set()
    for before, after in _segments(steps, breaks):
        if before is _ABSENT:
            each.add("unknown" if added_broken or after is _ABSENT else "stands")
        elif after is _ABSENT:
            return "unknown"                   # a pick deleted it on the way
        else:
            fwd, inv = unchanged(before[1], after[1]), unchanged(after[1], before[1])
            each.add("stands" if fwd and not inv else "undone" if inv and not fwd else "unknown")
    if each == {"undone"}:
        return "undone" if old[0] == new[0] else "unknown"   # content undone, landed mode kept: not one answer
    return "stands" if each == {"stands"} else "partial" if each == {"stands", "undone"} else "unknown"


def _broken_since(repo: Path, main_sha: str, tip: str, paths: list[str]) -> set[str] | None:
    """Which of these paths a commit since the landing deleted or changed the kind of: one history query for
    the landing. None when it cannot be read."""
    if not paths:
        return set()
    r = git(repo, "--literal-pathspecs", "log", "-m", "--format=", "--name-only", "-z", "--diff-filter=DT",
            "--no-renames", f"{main_sha}..{tip}", "--", *paths, check=False)
    if r.returncode != 0:
        return None
    return {x.strip("\n") for x in r.stdout.split("\0")} - {""}


def published_tip(repo: Path) -> str:
    """The fetched main's commit, or "" when there is none."""
    return git(repo, "rev-parse", "--verify", "-q", f"{PUBLISHED_REF}^{{commit}}", check=False).stdout.strip()


def _tip_entries(repo: Path, tip: str) -> dict[str, tuple] | None:
    """Every entry of the tip's tree, or None when the tree cannot be read (a missing or damaged object)."""
    r = git(repo, "ls-tree", "-r", "-z", "--full-tree", tip, check=False)
    if r.returncode != 0:
        return None
    out = {}
    for rec in r.stdout.split("\0"):
        if rec:
            meta, path = rec.split("\t", 1)
            mode, _kind, obj = meta.split()
            out[path] = (mode, obj)
    return out


TIP_TIMED_OUT = "reading the fetched main timed out"


def landing_outcomes(repo: Path, handoffs: dict[str, dict], ids, tip: str | None = None,
                     deadline: float | None = None) -> tuple[set[str], dict[str, str]]:
    """For the landed handoffs in `ids`: those undone on the fetched main, and those that cannot be decided
    (with why). Read per path from the handoff's own net change (`_path_state`): every path undone is a
    rollback, however it was done (a `git revert`, the supervisor's batch rollback, a hand edit); every path
    standing is a landing that stands; anything else is undecided. `deadline` (time.monotonic()) bounds every
    read, the caller's tip read included when it started the clock; TIP_TIMED_OUT as `tip` says that read timed
    out."""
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
            if not tip:
                return set(), {hid: "no fetched main" for hid in landed}
            fmt = git(repo, "rev-parse", "--show-object-format").stdout.strip()
            entries = _tip_entries(repo, tip)
    except subprocess.TimeoutExpired:
        return set(), {hid: TIP_TIMED_OUT for hid in landed}
    if entries is None:
        return set(), {hid: "the fetched main's tree cannot be read" for hid in landed}
    undone, undecided = set(), {}
    for hid, h in landed.items():
        if time.monotonic() >= deadline:
            undecided[hid] = "the report's time for reading landings ran out"
            continue
        try:
            with candidate_clock(deadline):
                main_sha = str(h.get("main_sha") or "")
                if not main_sha or not _ancestor(repo, main_sha, tip):
                    raise _Undecided("the fetched main does not contain its landing")
                picks = _landing_picks(repo, h, main_sha)
                net = _net_change(repo, picks)
                # A path the picks changed more than once is judged pick by pick when anything else changed it
                # between them; a path changed back with nothing between is no change of theirs.
                between = _touched_between(repo, picks, [path for path, st in net.items() if len(st) > 1])
                net = {path: st for path, st in net.items() if path in between or st[0][0] != st[-1][1]}
                if not net:
                    raise _Undecided("no change of its own on the landing")
                now = {path: entries.get(path, _ABSENT) for path in net}
                added = [path for path, st in net.items() if st[0][0] is _ABSENT and st[-1][1] is not _ABSENT
                         and now[path] not in (st[-1][1], _ABSENT) and now[path][0] == st[-1][1][0]]
                broken = _broken_since(repo, main_sha, tip, added)
                states = {_path_state(repo, steps, now[path], fmt, broken is None or path in broken,
                                      between.get(path, frozenset()))
                          for path, steps in net.items()}
            if states == {"undone"}:
                undone.add(hid)
            elif states != {"stands"}:
                raise _Undecided("part of its change is undone" if "partial" in states or "unknown" not in states
                                 else "a path it changed cannot be read against main")
        except _Undecided as why:
            undecided[hid] = str(why)
        except subprocess.TimeoutExpired as late:
            undecided[hid] = ("the report's time for reading landings ran out" if time.monotonic() >= deadline
                              else f"reading its landing timed out (git {' '.join(map(str, late.cmd[1:4]))})")
    return undone, undecided


def compare(observations: list[dict], handoffs: dict[str, dict], unreadable: int = 0,
            reverted: set[str] | frozenset = frozenset(), undecided: dict[str, str] | None = None) -> dict:
    """The shadow record against the runner's outcomes. A handoff counts once, through its observation on the
    base the runner decided on; see the rules in the design's Quality bar and todo/answers.md Q109."""
    rows = []
    by_handoff: dict[str, list[dict]] = {}
    for o in observations:                     # one pass, ledger order kept within each handoff
        if o.get("verdict") in CONCLUSIVE:
            by_handoff.setdefault(o["handoff"], []).append(o)
    for hid, h in handoffs.items():
        state = h.get("state")
        if state not in ("landed", "rejected"):
            continue
        if hid in reverted:                    # landed, then rolled back on main: the runner's last word
            state = "reverted"
        undone = state in ("rejected", "reverted")
        mine = by_handoff.get(hid, [])
        seen = [o for o in mine if o.get("head_sha") == h.get("head_sha")]
        if len(seen) != len(mine):             # a resubmission gets a new id, so another head is damaged evidence
            rows.append({"handoff": hid, "outcome": state, "result": "unresolved",
                         "why": "the recorded head differs from the bus head"})
            continue
        if not seen:
            continue
        if undecided and hid in undecided:     # the runner's last word on it cannot be read from main
            rows.append({"handoff": hid, "outcome": state, "result": "unresolved",
                         "why": f"its landing on main cannot be decided: {undecided[hid]}"})
            continue
        mode = h.get("landing_mode") or "verified"
        # The bus writes `adapted`, or `<how>+adapted` when a hand resolution rode on another mode
        # (lane_bus._verify_landing_in_main): every one is an adapted landing.
        adapted = mode == "adapted" or mode.endswith("+adapted")
        base = h.get("pre_integration_main_sha") or (h.get("reject_main_sha") if state == "rejected" else None)
        on_base = [o for o in seen if base and o.get("base") == base]
        row = {"handoff": hid, "outcome": state, "landing_mode": mode if state == "landed" else None}
        if not on_base:
            land = any(o["verdict"] == "land" for o in seen)
            row["result"] = "unresolved" if (undone and land) else "uncounted"
            row["why"] = "no observation on the base the runner decided on"
            rows.append(row)
            continue
        o = on_base[-1]
        row.update(verdict=o["verdict"], reason=o.get("reason"), solo=o.get("solo"))
        if o["verdict"] == "land":
            if undone:
                row["result"] = "disagree"
            elif o.get("solo") or not adapted:
                row["result"] = "agree"
            else:
                row["result"], row["why"] = "uncounted", "a batch land against an adapted landing"
        elif undone:
            row["result"] = "agree"
        elif o["verdict"] == "reject" and o.get("reason") == "conflict" and adapted:
            row["result"] = "stricter"
        elif o["verdict"] == "fail" and o.get("reason") == "unknown-path":
            row["result"] = "stricter"
        else:
            row["result"] = "disagree"
        rows.append(row)
    counted = [r for r in rows if r["result"] in ("agree", "stricter")]
    bad = [r for r in rows if r["result"] in ("disagree", "unresolved")]
    return {"counted": len(counted), "needed": PASS_COUNT, "disagreements": bad, "rows": rows,
            "unreadable": unreadable, "passes": len(counted) >= PASS_COUNT and not bad and not unreadable}


# --------------------------------------------------------------------------------------------------------- main

def unwind_on_sigterm() -> None:
    """SIGTERM raises SystemExit, so a stopped cycle unwinds like Ctrl-C: the running git group is ended and
    reaped before the cycle lock is released, instead of the process dying with git still writing."""
    def stop(signum, _frame):
        raise SystemExit(128 + signum)
    signal.signal(signal.SIGTERM, stop)


def main(argv: list[str] | None = None) -> int:
    unwind_on_sigterm()
    ap = argparse.ArgumentParser(description="The scripted integrator (shadow cycle and record).")
    sub = ap.add_subparsers(dest="cmd", required=True)
    cy = sub.add_parser("cycle")
    cy.add_argument("--live", action="store_true")
    cy.add_argument("--worktree", type=Path)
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
                  f"{len(rec['disagreements'])} disagreement(s): {'passes' if rec['passes'] else 'does not pass'}")
            if rec["unreadable"]:
                print(f"  {rec['unreadable']} damaged ledger line(s): the record cannot pass")
            for r in rec["disagreements"]:
                why = f": {r['why']}" if r.get("why") else ""
                print(f"  {r['handoff']}: {r['result']} ({r.get('verdict')} against {r['outcome']}){why}")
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


def _compare(state: Path, repo: Path) -> dict:
    """The record from one ledger snapshot, one bus snapshot and the fetched main's commit, taken together
    under the cycle lock so no observation is appended between them; the git reads of the landings run after
    it is released, over those snapshots and immutable objects. BlockingIOError while a cycle runs."""
    fmt = git(repo, "rev-parse", "--show-object-format").stdout.strip()
    with single_instance(state):
        obs, bad = read_ledger(state, {"sha1": 40, "sha256": 64}.get(fmt))
        handoffs = read_handoffs(repo)
        deadline = time.monotonic() + LANDING_SCAN_SECS    # the scan's one clock starts at the tip read
        try:
            with candidate_clock(deadline):
                tip = published_tip(repo)
        except subprocess.TimeoutExpired:
            tip = TIP_TIMED_OUT
    observed = {o["handoff"] for o in obs if o.get("verdict") in CONCLUSIVE}
    reverted, undecided = landing_outcomes(repo, handoffs, observed, tip=tip, deadline=deadline)
    return compare(obs, handoffs, unreadable=bad, reverted=reverted, undecided=undecided)


if __name__ == "__main__":
    sys.exit(main())
