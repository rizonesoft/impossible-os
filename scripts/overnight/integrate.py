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
import json
import os
import shutil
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
MARKER = "integrator-owned"  # in the worktree's private git dir: this integrator created it
CONCLUSIVE = ("land", "reject", "fail")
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
CREDENTIAL_DIRS = (".ssh", ".config/gh")


class Refused(Exception):
    """The cycle must not touch the worktree (it is not the integrator's own)."""


def scrub_environment(env=os.environ) -> None:
    for name in GIT_ENV + IDENTITY_ENV:
        env.pop(name, None)


def state_dir() -> Path:
    return lanes.bus_dir() / "integrator"


def default_worktree(repo: Path) -> Path:
    return repo.resolve().parent / "impossible-os-integrator"


def git(cwd: Path, *args: str, check: bool = True, timeout: float = GIT_SECS) -> subprocess.CompletedProcess:
    r = subprocess.run(["git", "-C", str(cwd), *args], capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(f"git {' '.join(args[:3])} failed ({r.returncode}): {r.stderr.strip()[:300]}")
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
    """Every lane's worktree (the primary checkout included), read from the lane map."""
    try:
        return list(lanes.lane_trees(lanes.working_map(repo), repo))
    except (lanes.LaneError, OSError, ValueError, KeyError):
        return []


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
    """origin/main as fetched now: the pinned base B for the whole cycle."""
    git(wt if wt.exists() else repo, "fetch", "--quiet", "origin", "main")
    return git(wt if wt.exists() else repo, "rev-parse", "FETCH_HEAD^{commit}").stdout.strip()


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
    git(wt, "cherry-pick", "--abort", check=False)
    git(wt, "reset", "--quiet", "--hard", sha)
    git(wt, "clean", "-fdq")


def pick(wt: Path, handoff: dict, hooks: Path) -> bool:
    """Apply a handoff's commits in order with no repository hook; False (and the pick aborted) on a conflict."""
    commits = [str(c) for c in (handoff.get("commits") or []) if c]
    if not commits:
        commits = git(wt, "rev-list", "--reverse", "--first-parent",
                      f"{handoff['base_sha']}..{handoff['head_sha']}").stdout.split()
    if not commits:
        return True
    r = git(wt, "-c", f"core.hooksPath={hooks}", "cherry-pick", "--keep-redundant-commits", *commits, check=False)
    if r.returncode != 0:
        git(wt, "cherry-pick", "--abort", check=False)
        return False
    return True


# ------------------------------------------------------------------------------------------------------- checks

def sandbox_argv(repo: Path, wt: Path, home: Path | None = None) -> list[str] | None:
    """The bwrap prefix for a candidate check, or None when bwrap is missing (the cycle then runs no check).
    Read-only: the lanes state (bus and records), the primary checkout with its .git, every lane worktree;
    writable again: the integrator worktree and its private git dir; masked: the credential directories."""
    bwrap = shutil.which("bwrap")
    if not bwrap:
        return None
    primary = Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()).parent
    private = Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
    ro = [lanes.state_dir(), primary, *lane_worktrees(repo)]
    argv = [bwrap, "--dev-bind", "/", "/"]
    for p in dict.fromkeys(Path(x).resolve() for x in ro):
        if p.exists() and p != wt.resolve():
            argv += ["--ro-bind", str(p), str(p)]
    argv += ["--bind", str(wt.resolve()), str(wt.resolve()), "--bind", str(private), str(private)]
    home = home or Path.home()
    for d in CREDENTIAL_DIRS:
        if (home / d).is_dir():
            argv += ["--tmpfs", str(home / d)]
    return argv + ["--die-with-parent"]


def check_env(env=os.environ) -> list[str]:
    """`env -i` and the allowlisted variables, with git told it has no credentials and no push target."""
    keep = [f"{k}={v}" for k, v in env.items() if k in CHECK_ENV or k.startswith(CHECK_ENV_PREFIXES)]
    cfg = [("credential.helper", ""), ("remote.origin.pushurl", "/nonexistent/integrator-shadow-never-pushes")]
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
    full = {c["label"] for c in verify_tier.checks(verify_tier.classify(paths), paths, root)}
    base = {c["label"] for c in verify_tier.checks(verify_tier.classify(known), known, root)}
    return full - base


def tree_dirty(wt: Path) -> bool:
    """A check left the candidate different from its commit: a tracked change, or an untracked file that is
    not ignored (a build discovers sources with find, so a stray .c file would be compiled in)."""
    if git(wt, "diff", "--quiet", "HEAD", "--", check=False).returncode != 0:
        return True
    return bool(git(wt, "status", "--porcelain", "--untracked-files=all").stdout.strip())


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
        self._base_green: bool | None = None

    # -- the record
    def observations(self) -> list[dict]:
        return read_observations(self.state)

    def record(self, handoff: dict, verdict: str, reason: str, members: list[dict], **extra) -> None:
        obs = {"at": time.time(), "handoff": handoff["id"], "head_sha": handoff.get("head_sha"),
               "todo": handoff.get("todo_file"), "section": handoff.get("section"), "base": self.base,
               "members": [m["id"] for m in members], "solo": len(members) == 1, "verdict": verdict,
               "reason": reason, **extra}
        self.state.mkdir(parents=True, exist_ok=True)
        with open(self.state / "observations.jsonl", "a", encoding="utf-8") as fh:
            fh.write(json.dumps(obs, sort_keys=True) + "\n")
            fh.flush()
            os.fsync(fh.fileno())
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
            for p in verify_tier.range_paths(f"{h['base_sha']}..{h['head_sha']}", root=self.wt):
                out[p] = None
        return list(out)

    def check(self, members: list[dict]) -> dict:
        """Assemble B plus `members` and run their tier: {status: green|red|inconclusive, label, artifact}."""
        applied, conflicts = self.assemble(members)
        if conflicts:
            return {"status": "inconclusive", "label": None, "why": "a member no longer picks cleanly"}
        if self.sandbox is None:
            return {"status": "inconclusive", "label": None, "why": "no bwrap: checks never run unsandboxed"}
        paths = self.paths(members)
        paths_file = self.state / "changed-paths.txt"
        paths_file.write_text("".join(p + "\n" for p in paths), encoding="utf-8")
        plan = verify_tier.checks(verify_tier.classify(paths), paths, self.wt, paths_file=str(paths_file))
        prefix = check_env() + self.sandbox
        deadline = time.monotonic() + self.budget
        for c in plan:
            wrapped = dict(c, argv=prefix + c["argv"])
            ok, results = verify_tier.run_checks([wrapped], root=self.wt, runner=self.runner,
                                                 budget=max(1.0, deadline - time.monotonic()))
            res = results[-1] if results else {}
            if tree_dirty(self.wt):
                return {"status": "inconclusive", "label": c["label"], "why": "the check changed the candidate"}
            if not ok:
                if res.get("envelope") is None:   # a timeout or an unreadable verdict proves nothing
                    return {"status": "inconclusive", "label": c["label"], "why": res.get("problem")}
                art = (res.get("envelope") or {}).get("artifact") or (res.get("envelope") or {}).get("log")
                return {"status": "red", "label": c["label"], "artifact": art, "paths": paths}
        return {"status": "green", "label": None, "paths": paths}

    def base_green(self) -> bool | None:
        if self._base_green is None:
            r = self.check([])
            self._base_green = {"green": True, "red": False}.get(r["status"])
        return self._base_green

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
            self.sandbox = sandbox_argv(self.repo, self.wt)
            if self.sandbox is None:
                log(self.state, "no bwrap: every check is inconclusive")
        self.hooks.mkdir(parents=True, exist_ok=True)
        batch = self.picks(ready)
        if not batch:
            log(self.state, f"nothing to do on {self.base[:12]}")
            return []
        start = len(self.observations())
        applied, conflicts = self.assemble(batch)
        for h in conflicts:                            # conclusive only if it conflicts on B alone
            if self.assemble([h])[1]:
                self.record(h, "reject", "conflict", [h])
            else:
                self.record(h, "interaction", "conflicts only with an earlier pick", batch)
        remaining = applied
        while remaining:
            r = self.check(remaining)
            if r["status"] == "green":
                for h in remaining:
                    self.record(h, "land", "checks green", remaining, tier=verify_tier.classify(r["paths"]))
                break
            if r["status"] == "inconclusive":
                for h in remaining:
                    self.record(h, "inconclusive", r.get("why") or "", remaining, label=r.get("label"))
                break
            suspect, stop = self._first_failing(remaining)
            if stop:
                for h in remaining:
                    self.record(h, "inconclusive", stop, remaining)
                break
            remaining = [h for h in remaining if h["id"] != suspect["id"]]
        reset(self.repo, self.wt, self.base)
        return self.observations()[start:]

    def _first_failing(self, members: list[dict]) -> tuple[dict | None, str | None]:
        """Find the first failing prefix by binary search, then confirm its last member alone on a green B.
        Records fail (confirmed) or interaction (not), and returns the member to drop; or a reason to stop."""
        lo, hi = 1, len(members)
        last_red = None
        while lo < hi:
            mid = (lo + hi) // 2
            r = self.check(members[:mid])
            if r["status"] == "inconclusive":
                return None, r.get("why") or "inconclusive while isolating"
            if r["status"] == "red":
                hi, last_red = mid, r
            else:
                lo = mid + 1
        suspect = members[lo - 1]
        if self.base_green() is not True:
            return None, "the base itself is not green"
        solo = self.check([suspect])
        if solo["status"] == "inconclusive":
            return None, solo.get("why") or "inconclusive solo check"
        if solo["status"] == "red":
            reason = "unknown-path" if solo["label"] in escalation_labels(solo["paths"], self.wt) else "check"
            self.record(suspect, "fail", reason, [suspect], label=solo["label"], artifact=solo.get("artifact"))
        else:
            self.record(suspect, "interaction", "fails only with earlier picks", members[:lo],
                        label=(last_red or {}).get("label"))
        return suspect, None


# ------------------------------------------------------------------------------------------------------- record

def read_observations(state: Path) -> list[dict]:
    out = []
    try:
        lines = (state / "observations.jsonl").read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        return out
    for line in lines:
        try:
            obs = json.loads(line)
        except ValueError:
            continue  # fail-direction: a torn last line is an observation not made, never a verdict
        if isinstance(obs, dict) and obs.get("handoff"):
            out.append(obs)
    return out


def read_handoffs() -> dict[str, dict]:
    with lanes.bus_lock():
        data = lane_bus._load_handoffs()
    return {hid: dict(h, id=hid) for hid, h in (data.get("handoffs") or {}).items()}


def compare(observations: list[dict], handoffs: dict[str, dict]) -> dict:
    """The shadow record against the runner's outcomes. A handoff counts once, through its observation on the
    base the runner decided on; see the rules in the design's Quality bar and todo/answers.md Q109."""
    rows = []
    for hid, h in handoffs.items():
        state = h.get("state")
        if state not in ("landed", "rejected"):
            continue
        seen = [o for o in observations if o["handoff"] == hid and o.get("head_sha") == h.get("head_sha")
                and o.get("verdict") in CONCLUSIVE]
        if not seen:
            continue
        mode = h.get("landing_mode") or "verified"
        base = h.get("pre_integration_main_sha") or (h.get("reject_main_sha") if state == "rejected" else None)
        on_base = [o for o in seen if base and o.get("base") == base]
        row = {"handoff": hid, "outcome": state, "landing_mode": mode if state == "landed" else None}
        if not on_base:
            land = any(o["verdict"] == "land" for o in seen)
            row["result"] = "unresolved" if (state == "rejected" and land) else "uncounted"
            row["why"] = "no observation on the base the runner decided on"
            rows.append(row)
            continue
        o = on_base[-1]
        row.update(verdict=o["verdict"], reason=o.get("reason"), solo=o.get("solo"))
        if o["verdict"] == "land":
            if state == "rejected":
                row["result"] = "disagree"
            elif o.get("solo") or mode != "adapted":
                row["result"] = "agree"
            else:
                row["result"], row["why"] = "uncounted", "a batch land against an adapted landing"
        elif state == "rejected":
            row["result"] = "agree"
        elif o["verdict"] == "reject" and o.get("reason") == "conflict" and mode == "adapted":
            row["result"] = "stricter"
        elif o["verdict"] == "fail" and o.get("reason") == "unknown-path":
            row["result"] = "stricter"
        else:
            row["result"] = "disagree"
        rows.append(row)
    counted = [r for r in rows if r["result"] in ("agree", "stricter")]
    bad = [r for r in rows if r["result"] in ("disagree", "unresolved")]
    return {"counted": len(counted), "needed": PASS_COUNT, "disagreements": bad, "rows": rows,
            "passes": len(counted) >= PASS_COUNT and not bad}


# --------------------------------------------------------------------------------------------------------- main

def main(argv: list[str] | None = None) -> int:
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
    if args.cmd == "report":
        rec = compare(read_observations(state), read_handoffs())
        if args.json:
            print(json.dumps(rec, indent=1, sort_keys=True))
        else:
            print(f"shadow record: {rec['counted']}/{rec['needed']} counted, "
                  f"{len(rec['disagreements'])} disagreement(s): {'passes' if rec['passes'] else 'does not pass'}")
            for r in rec["disagreements"]:
                print(f"  {r['handoff']}: {r['result']} ({r.get('verdict')} against {r['outcome']})")
        return 0 if rec["passes"] else 1
    if args.live:
        rec = compare(read_observations(state), read_handoffs())
        print(f"integrate: live mode is refused until the shadow record passes "
              f"({rec['counted']}/{rec['needed']} counted, {len(rec['disagreements'])} disagreement(s))",
              file=sys.stderr)
        return EXIT_REFUSED
    wt = (args.worktree or default_worktree(repo)).absolute()
    try:
        with single_instance(state):
            ready = [h for h in read_handoffs().values() if h.get("state") == "ready"]
            cycle = Cycle(repo, wt, state, "auto")
            made = cycle.run(ready)
            print(json.dumps({"base": cycle.base, "observations": made}, sort_keys=True))
            return 0
    except BlockingIOError:
        print("integrate: another integrator holds the lock", file=sys.stderr)
        return EXIT_BUSY
    except Refused as exc:
        print(f"integrate: refused: {exc}", file=sys.stderr)
        log(state, f"refused: {exc}")
        return EXIT_REFUSED


if __name__ == "__main__":
    sys.exit(main())
