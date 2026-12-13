#!/usr/bin/env python3
"""Wait for CI's verdict on the commit just pushed.

Operator decision 2026-11-11: a section is pushed once, complete and stamped,
and the run does not move on until that push is green in CI. `ci-check.py`
reads whatever verdict exists and never waits; this is its waiting half.

    python3 scripts/overnight/ci-wait.py [project] [--max 540] [--grace 180]

It watches the workflows `ci_status.py` names, for the commit at HEAD, which
must be on the remote: origin/main itself, or an ancestor of it once another
push landed after it (push first). One call waits at most `--max`
seconds, below the 10-minute tool wall; exit 124 means "still running, issue
the same call again". No model is spent while it waits.

Exit codes
----------
  0    every watched workflow that ran on this commit succeeded
  1    a watched workflow failed: the JSON names the run and its failed jobs
  3    no verdict can be had (gh unreachable, HEAD not pushed, a run
       cancelled, no run started within 45 minutes of the push, or none
       finished within 3 hours): a note, never a reason to stop the run
  124  still queued or running after --max seconds: issue the call again
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ci_status import WORKFLOWS  # noqa: E402

POLL_S = 20
# How long a commit's runs may sit unstarted, and how long the whole wait may last, before the answer is
# "no verdict". On 2026-11-11 GitHub Actions had an outage and every run stayed queued: a wait with no end
# would have held the run for as long as the outage lasted, with nothing of ours at fault.
QUEUED_LIMIT_S = 45 * 60
TOTAL_LIMIT_S = 3 * 60 * 60
GH_TIMEOUT_S = 60
MANDATORY_WORKFLOWS = ("build.yml",)
_FIELDS = "databaseId,status,conclusion,createdAt"


def verdict(runs_by_workflow: dict, elapsed: float, grace: float) -> tuple:
    """(state, detail) from each workflow's runs on the commit.

    state: 'green', 'red', 'running' or 'unknown'. A workflow with no run on
    this commit is waited for until `grace` seconds have passed (GitHub takes a
    moment to create it), then optional path-filtered workflows count as not
    triggered while mandatory workflows (build.yml) stay pending until
    QUEUED_LIMIT_S, then unknown. Completed failures always take precedence
    over timed-out remaining workflows. Only the newest run of a workflow speaks
    for it, so a re-run after a failure replaces the failure.
    """
    newest = {}
    for wf, runs in runs_by_workflow.items():
        if runs:
            newest[wf] = max(runs, key=lambda r: (r.get("createdAt") or "", r.get("databaseId") or 0))
    missing = [wf for wf in runs_by_workflow if wf not in newest]
    missing_mandatory = [wf for wf in missing if wf in MANDATORY_WORKFLOWS]
    missing_optional = [wf for wf in missing if wf not in MANDATORY_WORKFLOWS]
    open_runs = {wf: r for wf, r in newest.items() if r.get("status") != "completed"}
    failed = {
        wf: r for wf, r in newest.items()
        if r.get("status") == "completed" and r.get("conclusion") not in ("success", "skipped", "cancelled")
    }
    never_started = (bool(open_runs) and all(r.get("status") != "in_progress" for r in open_runs.values())) or (
        bool(missing_mandatory) and not open_runs
    )
    timed_out = (
        (never_started and elapsed > QUEUED_LIMIT_S)
        or (bool(open_runs) and elapsed > TOTAL_LIMIT_S)
        or (bool(missing_mandatory) and elapsed > QUEUED_LIMIT_S)
    )
    if timed_out:
        waiting = sorted(open_runs) + sorted(missing_mandatory)
        if failed:
            return "red", {
                "failed": {wf: r.get("databaseId") for wf, r in sorted(failed.items())},
                "waiting_on": waiting,
            }
        return "unknown", {"reason": f"CI has not answered {int(elapsed // 60)} minutes after the push "
                                     f"({'no run has started' if never_started else 'runs are still going'}): "
                                     "GitHub's side, not a verdict on the commit",
                           "waiting_on": waiting}
    if open_runs or (missing_optional and elapsed < grace) or (missing_mandatory and (not failed or elapsed < grace)):
        return "running", {"waiting_on": sorted(open_runs) + sorted(missing_mandatory)
                           + (sorted(missing_optional) if elapsed < grace else [])}
    if failed:
        info = {"failed": {wf: r.get("databaseId") for wf, r in sorted(failed.items())}}
        if missing_mandatory:
            info["waiting_on"] = sorted(missing_mandatory)
        return "red", info
    cancelled = sorted(wf for wf, r in newest.items() if r.get("conclusion") == "cancelled")
    if cancelled or not newest:
        # A cancelled run never finished: the others passing says nothing about it.
        return "unknown", {"reason": "no verdict on this commit", "cancelled": cancelled}
    return "green", {"passed": sorted(newest), "not_triggered": sorted(missing_optional)}


def _run(cmd, cwd, timeout=GH_TIMEOUT_S):
    return subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True, timeout=timeout, check=False)


class Spent(Exception):
    """The call's --max ran out: no answer yet, so the caller issues the call again (exit 124)."""


def _pushed_under(project, head, tip, cap=lambda t: t):
    """Whether HEAD was pushed and origin/main has moved past it since (another pusher, such as the integrator,
    landed on top): its own runs are still the verdict to wait for. True or False only when git answered the
    ancestry question; None when it could not be asked (the tip could not be fetched, git failed). `cap` bounds
    each git call by what is left of the caller's clock."""
    try:
        if _run(["git", "cat-file", "-e", f"{tip}^{{commit}}"], project, cap(10)).returncode != 0:
            fetched = _run(["git", "fetch", "--quiet", "--no-tags", "origin", "main"], project, cap(GH_TIMEOUT_S))
            if fetched.returncode != 0:
                return None
        rc = _run(["git", "merge-base", "--is-ancestor", head, tip], project, cap(10)).returncode
    except (subprocess.SubprocessError, OSError):
        return None    # fail-direction: unknown is reported as unknown (exit 3 or 124), never as "not pushed"
    return {0: True, 1: False}.get(rc)   # merge-base answers 0 or 1; anything else is an error, not an answer


def _first_seen(project, sha, cap=lambda t: t):
    """When this commit was first waited for, kept across calls; None when it cannot be kept.

    The wait for a run to appear is measured from here, not from the commit's
    date (a commit can sit behind the pre-push gates for many minutes) and not
    from this call's start (the call is issued again after exit 124). A start
    that cannot be kept is None, never "now": every call would otherwise start
    the clock again, and no limit measured from it would ever be reached."""
    try:
        path = Path(_run(["git", "rev-parse", "--git-path", "ci-wait-first-seen"], project, cap(10)).stdout.strip())
        if not path.is_absolute():
            path = project / path
        if path.exists():
            seen_sha, _, when = path.read_text(encoding="utf-8").strip().partition(" ")
            if seen_sha == sha:
                return float(when)
        now = time.time()
        path.write_text(f"{sha} {now}\n", encoding="utf-8")
        return now
    except (subprocess.SubprocessError, OSError, ValueError):
        return None


def _published(project, head, cap):
    """Whether `head` is on origin/main: True, False (a completed answer that it is not), or None (the remote
    tip, its fetch or the ancestry check could not be read)."""
    try:
        ls = _run(["git", "ls-remote", "origin", "refs/heads/main"], project, cap(GH_TIMEOUT_S))
    except (subprocess.SubprocessError, OSError):
        return None
    remote = ls.stdout.split()
    if ls.returncode != 0:
        return None
    if not remote:
        return False                       # the remote answered and has no main
    return True if remote[0] == head else _pushed_under(project, head, remote[0], cap)


def _runs(project, sha, cap):
    out = {}
    for wf in WORKFLOWS:
        r = _run(["gh", "run", "list", "--workflow", wf, "--commit", sha, "--limit", "20", "--json", _FIELDS], project,
                 cap(GH_TIMEOUT_S))
        if r.returncode != 0:
            raise RuntimeError(f"gh run list failed for {wf}: {(r.stderr or '').strip()[:200]}")
        out[wf] = json.loads(r.stdout or "[]")
    return out


def _failed_jobs(project, run_id, cap=lambda t: t):
    try:
        r = _run(["gh", "run", "view", str(run_id), "--json", "jobs"], project, cap(GH_TIMEOUT_S))
    except (subprocess.SubprocessError, OSError, Spent):
        return []      # fail-direction: the run is red either way; only the job names are missing
    if r.returncode != 0:
        return []
    return [{"job": j.get("name"), "steps": [s.get("name") for s in j.get("steps") or []
                                             if s.get("conclusion") == "failure"]}
            for j in json.loads(r.stdout or "{}").get("jobs") or [] if j.get("conclusion") == "failure"]


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("project", nargs="?", default=".")
    ap.add_argument("--max", type=int, default=540, help="seconds this call may wait (default 540)")
    ap.add_argument("--grace", type=int, default=180, help="seconds to wait for a run to appear (default 180)")
    args = ap.parse_args(argv)
    project = Path(args.project).resolve()
    out = {"schema": "ci-wait-v1", "state": "unknown"}

    # One clock for the whole call, started before the first git command: the push checks, the polls and the
    # failure details all spend from it, so no call outlives --max (the caller's tool limit sits just above it).
    deadline = time.monotonic() + args.max

    def budget():
        return deadline - time.monotonic()

    def cap(limit):
        """What a git or gh call may take: its own limit or what is left of --max; nothing once that is spent."""
        left = budget()
        if left <= 0:
            raise Spent
        return min(limit, left)

    def done(code):
        print(json.dumps(out, indent=1))
        return code

    def spent():
        out["reason"] = "--max ran out before CI was read: issue the call again"
        return done(124)


    try:
        return _watch(project, args, out, cap, budget, done)
    except Spent:
        return spent()
    except subprocess.TimeoutExpired:
        if budget() <= 0:
            return spent()     # a call took what was left of --max: no answer yet
        raise


def _watch(project, args, out, cap, budget, done):
    try:
        rev = _run(["git", "rev-parse", "HEAD"], project, cap(10))
    except (subprocess.SubprocessError, OSError) as exc:
        if budget() <= 0:
            raise Spent from None
        out["reason"] = f"git unavailable ({str(exc)[:120]})"
        return done(3)
    head = rev.stdout.strip()
    if rev.returncode != 0 or not head:
        out["reason"] = f"HEAD could not be read ({(rev.stderr or '').strip()[:120]})"
        return done(3)
    out["sha"] = head
    first_seen = _first_seen(project, head, cap)
    if first_seen is None:
        if budget() <= 0:
            raise Spent from None
        out["reason"] = "the start of this wait could not be kept (the git directory could not be written)"
        return done(3)
    pushed = _published(project, head, cap)
    while pushed is None:
        # Unknown is not "not pushed": the commit may be published and its verdict still to come. The remote tip,
        # its fetch and the ancestry are asked again while this call has time, then 124 (issue the call again);
        # 3 only once the whole wait has run as long as any verdict may take (TOTAL_LIMIT_S).
        if time.time() - first_seen > TOTAL_LIMIT_S:
            out["reason"] = "whether HEAD is on origin/main could not be read for 3 hours (git or the remote failed)"
            return done(3)
        if budget() < POLL_S + GH_TIMEOUT_S:
            out["reason"] = "whether HEAD is on origin/main could not be read yet (git or the remote failed): " \
                            "issue the call again"
            return done(124)
        time.sleep(POLL_S)
        pushed = _published(project, head, cap)
    if not pushed:
        out["reason"] = "HEAD is not on origin/main: push first (or the remote moved: rebase and push)"
        return done(3)

    while True:
        try:
            state, detail = verdict(_runs(project, head, cap), time.time() - first_seen, args.grace)
        except (subprocess.SubprocessError, OSError, RuntimeError, ValueError) as exc:
            if budget() <= 0:
                raise Spent from None
            out["reason"] = f"CI unavailable ({str(exc)[:200]})"
            return done(3)
        for key in ("waiting_on", "passed", "not_triggered", "failed", "cancelled", "reason"):
            out.pop(key, None)  # what an earlier poll of this call reported
        out.update(state=state, **detail)
        if state == "green":
            return done(0)
        if state == "red":
            out["failed_jobs"] = {wf: _failed_jobs(project, rid, cap) for wf, rid in detail["failed"].items()}
            return done(1)
        if state == "unknown":
            return done(3)
        # Leave room for one more round of queries before the call's own limit.
        if budget() < POLL_S + len(WORKFLOWS) * 5:
            return done(124)
        time.sleep(POLL_S)


if __name__ == "__main__":
    sys.exit(main())
