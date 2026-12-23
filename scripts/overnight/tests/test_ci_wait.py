#!/usr/bin/env python3
"""The verdict rule of scripts/overnight/ci-wait.py: what counts as green, red, still running and unknown."""
import importlib.util
import pathlib
import sys
import time

_REAL_SLEEP = time.sleep          # main() is run with its poll sleep stubbed out

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("ci_wait", HERE.parent / "ci-wait.py")
cw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cw)
_REAL_FIRST_SEEN = cw._first_seen


def test_every_workflow_a_push_to_main_starts_is_watched():
    """One that is not listed can be red on a commit reported as green (GitHub Pages, 2026-12-23)."""
    import yaml
    found = set()
    for wf in sorted((HERE.parents[2] / ".github" / "workflows").glob("*.yml")):
        doc = yaml.safe_load(wf.read_text(encoding="utf-8"))
        push = (doc.get("on") or doc.get(True) or {})       # YAML 1.1 reads the key `on` as true
        push = push.get("push") if isinstance(push, dict) else None
        if push and "main" in (push.get("branches") or []) and not push.get("paths"):
            found.add(wf.name)
    assert "build.yml" in found
    assert found <= set(cw.WORKFLOWS), f"not watched: {sorted(found - set(cw.WORKFLOWS))}"


def run(status, conclusion=None, created="2026-11-11T10:00:00Z", rid=1):
    return {"databaseId": rid, "status": status, "conclusion": conclusion, "createdAt": created}


def test_green_needs_every_run_finished_and_successful():
    both = {"build.yml": [run("completed", "success")], "todo-graph.yml": [run("completed", "success")]}
    assert cw.verdict(both, 10, 180) == ("green", {"passed": ["build.yml", "todo-graph.yml"], "not_triggered": []})


def test_a_queued_or_running_run_is_not_a_verdict():
    for status in ("queued", "in_progress"):
        state, detail = cw.verdict({"build.yml": [run(status)], "todo-graph.yml": [run("completed", "success")]}, 900, 180)
        assert state == "running" and detail["waiting_on"] == ["build.yml"], (status, state, detail)


def test_runs_that_never_start_stop_being_waited_for():
    queued = {"build.yml": [run("queued")], "todo-graph.yml": [run("queued")]}
    assert cw.verdict(queued, cw.QUEUED_LIMIT_S - 1, 180)[0] == "running"
    state, detail = cw.verdict(queued, cw.QUEUED_LIMIT_S + 1, 180)
    assert state == "unknown" and "no run has started" in detail["reason"], detail
    # A run that did start is given the longer limit, and then is no verdict either.
    going = {"build.yml": [run("in_progress")], "todo-graph.yml": [run("queued")]}
    assert cw.verdict(going, cw.QUEUED_LIMIT_S + 1, 180)[0] == "running"
    assert cw.verdict(going, cw.TOTAL_LIMIT_S + 1, 180)[0] == "unknown"
    # A failure that is already in is still reported once nothing is left running.
    assert cw.verdict({"build.yml": [run("completed", "failure", rid=9)]}, cw.TOTAL_LIMIT_S + 1, 180)[0] == "red"


def test_a_missing_run_is_waited_for_then_counts_as_not_triggered():
    runs = {"build.yml": [run("completed", "success")], "todo-graph.yml": []}
    assert cw.verdict(runs, 60, 180)[0] == "running"
    assert cw.verdict(runs, 181, 180) == ("green", {"passed": ["build.yml"], "not_triggered": ["todo-graph.yml"]})
    # Mandatory build.yml absent stays running past grace until QUEUED_LIMIT_S, then unknown (never green).
    assert cw.verdict({"build.yml": [], "todo-graph.yml": []}, 181, 180)[0] == "running"
    assert cw.verdict({"build.yml": [], "todo-graph.yml": []}, cw.QUEUED_LIMIT_S + 1, 180)[0] == "unknown"
    # Optional-only empty listing has no verdict after grace.
    assert cw.verdict({"todo-graph.yml": []}, 181, 180)[0] == "unknown"


def test_a_failure_is_red_and_names_the_run():
    runs = {"build.yml": [run("completed", "failure", rid=77)], "todo-graph.yml": [run("completed", "success")]}
    assert cw.verdict(runs, 10, 180) == ("red", {"failed": {"build.yml": 77}})
    assert cw.verdict({"build.yml": [run("completed", "timed_out", rid=5)]}, 10, 180)[0] == "red"


def test_a_rerun_replaces_the_failure_it_reran():
    runs = {"build.yml": [run("completed", "failure", "2026-11-11T10:00:00Z", 1),
                          run("completed", "success", "2026-11-11T10:30:00Z", 2)]}
    assert cw.verdict(runs, 10, 180)[0] == "green"
    runs["build.yml"].append(run("in_progress", None, "2026-11-11T10:40:00Z", 3))
    assert cw.verdict(runs, 10, 180)[0] == "running"


def test_a_cancelled_run_alone_is_no_verdict():
    assert cw.verdict({"build.yml": [run("completed", "cancelled")]}, 10, 180)[0] == "unknown"
    # A cancelled build is not certified by another workflow passing.
    mixed = {"build.yml": [run("completed", "cancelled")], "todo-graph.yml": [run("completed", "success")]}
    assert cw.verdict(mixed, 10, 180)[0] == "unknown"


def test_the_wait_for_a_run_starts_when_the_commit_is_first_seen():
    import subprocess
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        subprocess.run(["git", "init", "-q", str(root)], check=True)
        first = cw._first_seen(root, "a" * 40)
        assert cw._first_seen(root, "a" * 40) == first       # the same commit keeps its first sighting across calls
        assert cw._first_seen(root, "b" * 40) >= first       # another commit starts its own
        assert cw._first_seen(root, "a" * 40) > first        # and replaces the record


def test_the_report_holds_only_the_last_poll():
    import io
    import json
    from contextlib import redirect_stdout
    polls = iter([{"build.yml": [run("in_progress")]}, {"build.yml": [run("completed", "success")]}])
    saved = (cw._runs, cw._run, cw._first_seen, cw.time.sleep, cw.WORKFLOWS)

    class Done:
        returncode, stderr = 0, ""

        def __init__(self, stdout):
            self.stdout = stdout

    cw._runs = lambda project, sha, budget: next(polls)
    cw._run = lambda cmd, cwd, timeout=60: Done("a" * 40 + "\n" if cmd[1] == "rev-parse" else "a" * 40 + "\trefs/heads/main\n")
    cw._first_seen = lambda project, sha, cap=None: cw.time.time()
    cw.time.sleep = lambda s: None
    cw.WORKFLOWS = ("build.yml",)
    try:
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = cw.main(["."])
    finally:
        cw._runs, cw._run, cw._first_seen, cw.time.sleep, cw.WORKFLOWS = saved
    report = json.loads(buf.getvalue())
    assert rc == 0 and report["state"] == "green" and "waiting_on" not in report, report



def _repo(tmp_path):
    import subprocess

    def g(*a):
        out = subprocess.run(["git", "-C", str(tmp_path), *a], check=True, capture_output=True, text=True)
        return out.stdout.strip()
    g("init", "-q")
    g("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "--allow-empty", "-m", "a")
    first = g("rev-parse", "HEAD")
    g("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "--allow-empty", "-m", "b")
    return first, g("rev-parse", "HEAD")


def test_a_pushed_head_that_main_moved_past_is_still_watched(tmp_path):
    """The integrator handover: the integrator landed on top of the runner's push; the runner's own verdict stands."""
    first, second = _repo(tmp_path)
    assert cw._pushed_under(tmp_path, first, second)
    assert not cw._pushed_under(tmp_path, second, first)      # a HEAD ahead of the remote was never pushed
    assert cw._pushed_under(tmp_path, first, "0" * 40) is None  # an unfetchable tip is unknown, not "not pushed"


def test_the_push_checks_spend_from_the_same_clock_as_the_polls(tmp_path):
    """A HEAD that main moved past, at a tip not yet fetched, over a transport that stalls: the fetch gets only
    what is left of --max, and the call returns 124 (issue it again) inside --max, never 3 (not pushed)."""
    import io
    import json
    import subprocess
    from contextlib import redirect_stdout
    saved = (cw._run, cw._runs)
    timeouts = []

    class Done:
        stderr = ""

        def __init__(self, stdout="", rc=0):
            self.stdout, self.returncode = stdout, rc

    def fake(cmd, cwd, timeout=60):
        timeouts.append((cmd[1], timeout))
        if cmd[1] == "rev-parse" and cmd[2] == "HEAD":
            return Done("a" * 40 + "\n")
        if cmd[1] == "rev-parse" and "--git-path" in cmd:
            return Done(str(tmp_path / "ci-wait-first-seen") + "\n")
        if cmd[1] == "ls-remote":
            return Done("b" * 40 + "\trefs/heads/main\n")
        if cmd[1] == "cat-file":
            return Done(rc=1)                                     # the tip is not here yet: fetch it
        if cmd[1] == "fetch":
            cw.time.sleep(timeout)
            raise subprocess.TimeoutExpired(cmd, timeout)          # the transport stalls past what is left
        return Done(rc=1)

    cw._run, cw._runs = fake, lambda *a: {}
    try:
        buf, start = io.StringIO(), cw.time.monotonic()
        with redirect_stdout(buf):
            rc = cw.main([".", "--max", "1"])
        took = cw.time.monotonic() - start
    finally:
        cw._run, cw._runs = saved
    report = json.loads(buf.getvalue())
    assert rc == 124 and "issue the call again" in report["reason"], report
    assert took < 1.5 and all(t <= 1 for _, t in timeouts), (took, timeouts)


def _main_with(fake_run, runs, argv):
    import io
    import json
    from contextlib import redirect_stdout
    saved = (cw._run, cw._runs, cw._first_seen, cw.time.sleep, cw.WORKFLOWS)
    cw._run, cw._runs = fake_run, runs
    if saved[2] is _REAL_FIRST_SEEN:
        cw._first_seen = lambda project, sha, cap=None: cw.time.time()
    cw.time.sleep = lambda s: None
    cw.WORKFLOWS = ("build.yml", "pages.yml")
    try:
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = cw.main(argv)
    finally:
        cw._run, cw._runs, cw._first_seen, cw.time.sleep, cw.WORKFLOWS = saved
    return rc, json.loads(buf.getvalue())


class _Done:
    def __init__(self, stdout="", rc=0, stderr=""):
        self.stdout, self.returncode, self.stderr = stdout, rc, stderr


def _git_moved_past(fetch_rc):
    """HEAD a, origin/main b (not here yet); the fetch of b exits `fetch_rc`."""
    def fake(cmd, cwd, timeout=60):
        if cmd[1] == "rev-parse":
            return _Done("a" * 40 + "\n")
        if cmd[1] == "ls-remote":
            return _Done("b" * 40 + "\trefs/heads/main\n")
        if cmd[1] == "cat-file":
            return _Done(rc=1)
        if cmd[1] == "fetch":
            return _Done(rc=fetch_rc, stderr="fatal: unable to access")
        return _Done(rc=128)                                        # merge-base on an object that is not here
    return fake


def test_an_ancestry_that_could_not_be_read_is_not_reported_as_not_pushed():
    """A failed fetch of the tip another pusher landed answers nothing about HEAD: the call says to issue it
    again (124), never "push first" (which would send the runner to rebase and push a commit already published)
    nor 3 (which the sequencer reads as no verdict and moves on)."""
    rc, report = _main_with(_git_moved_past(1), lambda *a: {}, [".", "--max", "1"])
    assert rc == 124 and "could not be read" in report["reason"] and "push first" not in report["reason"], report
    rc, report = _main_with(_git_moved_past(0), lambda *a: {}, [".", "--max", "1"])  # merge-base errored (128)
    assert rc == 124 and "could not be read" in report["reason"], report


def test_a_fetch_that_recovers_within_the_call_reaches_the_verdict():
    """The fetch fails once, then succeeds and the ancestry holds: the same call goes on to the commit's red CI."""
    fetches = []

    def fake(cmd, cwd, timeout=60):
        if cmd[1] == "fetch":
            fetches.append(1)
            return _Done(rc=1 if len(fetches) == 1 else 0)
        if cmd[1] == "cat-file":
            return _Done(rc=1)
        if cmd[1] == "merge-base":
            return _Done(rc=0 if len(fetches) > 1 else 128)
        if cmd[0] == "gh":
            return _Done("{}")
        return _git_moved_past(0)(cmd, cwd, timeout)
    red = {"build.yml": [run("completed", "failure")], "pages.yml": [run("completed", "success")]}
    rc, report = _main_with(fake, lambda *a: red, ["."])
    assert rc == 1 and report["state"] == "red" and len(fetches) == 2, report


def test_an_ancestry_unreadable_for_the_whole_wait_is_no_verdict():
    saved = cw._first_seen
    try:
        cw._first_seen = lambda project, sha, cap=None: cw.time.time() - cw.TOTAL_LIMIT_S - 60
        rc, report = _main_with(_git_moved_past(1), lambda *a: {}, [".", "--max", "1"])
    finally:
        cw._first_seen = saved
    assert rc == 3 and "3 hours" in report["reason"], report


def test_one_failed_fetch_after_45_minutes_of_watching_is_asked_again():
    """A commit watched for 46 minutes (its build still running) whose next call meets one failed fetch is asked
    again and goes on to its verdict: the unknown-ancestry bound is the whole wait's, not the queued limit."""
    fetches = []

    def fake(cmd, cwd, timeout=60):
        if cmd[1] == "fetch":
            fetches.append(1)
            return _Done(rc=1 if len(fetches) == 1 else 0)
        if cmd[1] == "merge-base":
            return _Done(rc=0 if len(fetches) > 1 else 128)
        return _git_moved_past(0)(cmd, cwd, timeout)
    saved = cw._first_seen
    red = {"build.yml": [run("completed", "failure")], "pages.yml": [run("completed", "success")]}
    try:
        cw._first_seen = lambda project, sha, cap=None: cw.time.time() - 46 * 60
        rc, report = _main_with(fake, lambda *a: red, ["."])
    finally:
        cw._first_seen = saved
    assert rc == 1 and report["state"] == "red", report


def test_a_wait_whose_start_cannot_be_kept_is_no_verdict(tmp_path):
    """The start of the wait is what bounds it across calls: one that cannot be written is said at once (3), never
    replaced by "now", which would restart the clock on every call and let the wait run forever."""
    git = tmp_path / "gitdir"
    git.mkdir()
    git.chmod(0o500)
    saved = cw._run

    def fake(cmd, cwd, timeout=60):
        if cmd[1] == "rev-parse" and "--git-path" in cmd:
            return _Done(str(git / "ci-wait-first-seen") + "\n")
        return saved(cmd, cwd, timeout) if cmd[0] == "never" else _Done("a" * 40 + "\n")
    try:
        cw._run = fake
        assert cw._first_seen(tmp_path, "a" * 40) is None
    finally:
        cw._run = saved
        git.chmod(0o700)
    restore = cw._first_seen
    try:
        cw._first_seen = lambda project, sha, cap=None: None
        rc, report = _main_with(_git_moved_past(1), lambda *a: {}, [".", "--max", "1"])
    finally:
        cw._first_seen = restore
    assert rc == 3 and "could not be kept" in report["reason"], report


def test_a_failed_ls_remote_is_not_reported_as_not_pushed():
    def fake(cmd, cwd, timeout=60):
        if cmd[1] == "rev-parse":
            return _Done("a" * 40 + "\n")
        return _Done("", rc=128, stderr="fatal: could not read from remote")
    rc, report = _main_with(fake, lambda *a: {}, [".", "--max", "1"])
    assert rc == 124 and "could not be read" in report["reason"], report       # asked again, never abandoned


def test_a_failed_ls_remote_that_recovers_reaches_the_verdict():
    looks = []

    def fake(cmd, cwd, timeout=60):
        if cmd[1] == "rev-parse":
            return _Done("a" * 40 + "\n")
        if cmd[1] == "ls-remote":
            looks.append(1)
            if len(looks) == 1:
                return _Done("", rc=128, stderr="fatal: could not read from remote")
            return _Done("a" * 40 + "\trefs/heads/main\n")
        return _Done(rc=128)
    red = {"build.yml": [run("completed", "failure")], "pages.yml": [run("completed", "success")]}
    rc, report = _main_with(fake, lambda *a: red, ["."])
    assert rc == 1 and report["state"] == "red" and len(looks) == 2, report


def test_a_query_that_spends_the_clock_returns_124_on_either_workflow():
    """No call has a floor above what is left of --max: a gh query that takes the rest of the clock, on the first
    workflow or the second, ends the call with 124 (issue it again), never 3 (no verdict)."""
    import subprocess

    def pushed(cmd, cwd, timeout=60):
        if cmd[0] == "git":
            return _Done("a" * 40 + "\n" if cmd[1] == "rev-parse" else "a" * 40 + "\trefs/heads/main\n")
        assert timeout <= 1, timeout                                 # never more than what is left
        _REAL_SLEEP(timeout)
        raise subprocess.TimeoutExpired(cmd, timeout)
    for stall_on in ("build.yml", "pages.yml"):
        def fake(cmd, cwd, timeout=60, stall_on=stall_on):
            if cmd[0] == "gh" and cmd[4] != stall_on:
                return _Done("[]")
            return pushed(cmd, cwd, timeout)
        rc, report = _main_with(fake, cw._runs, [".", "--max", "1"])
        assert rc == 124 and "issue the call again" in report["reason"], (stall_on, report)


def test_missing_mandatory_build_never_returns_green():
    """build.yml runs on every push to main: its absence stays running past grace and becomes unknown at QUEUED_LIMIT_S."""
    only_graph = {"build.yml": [], "todo-graph.yml": [run("completed", "success", rid=11)]}
    state, detail = cw.verdict(only_graph, elapsed=181, grace=180)
    assert state == "running" and "build.yml" in detail["waiting_on"], (state, detail)
    state2, detail2 = cw.verdict(only_graph, elapsed=cw.QUEUED_LIMIT_S + 1, grace=180)
    assert state2 == "unknown" and "build.yml" in detail2["waiting_on"], (state2, detail2)


def test_confirmed_failure_survives_queued_or_total_timeout():
    """A completed failure is returned as red even when another workflow hits QUEUED_LIMIT_S or TOTAL_LIMIT_S."""
    mixed_q = {"build.yml": [run("completed", "failure", rid=42)], "todo-graph.yml": [run("queued", None, rid=43)]}
    s1, d1 = cw.verdict(mixed_q, elapsed=cw.QUEUED_LIMIT_S + 1, grace=180)
    assert s1 == "red" and d1["failed"] == {"build.yml": 42} and "todo-graph.yml" in d1["waiting_on"], (s1, d1)
    mixed_r = {"build.yml": [run("completed", "failure", rid=42)], "todo-graph.yml": [run("in_progress", None, rid=43)]}
    s2, d2 = cw.verdict(mixed_r, elapsed=cw.TOTAL_LIMIT_S + 1, grace=180)
    assert s2 == "red" and d2["failed"] == {"build.yml": 42} and "todo-graph.yml" in d2["waiting_on"], (s2, d2)


def test_first_seen_timeout_returns_124_while_persistence_failure_returns_3():
    """Exhausting --max during _first_seen returns 124 (Spent), not 3."""
    import io
    import contextlib
    import subprocess

    def stall_git_path(cmd, cwd, timeout=60):
        if cmd[:2] == ["git", "rev-parse"] and "--git-path" in cmd:
            _REAL_SLEEP(min(timeout, 1.1))
            raise subprocess.TimeoutExpired(cmd, timeout)
        return _Done("a" * 40 + "\n")
    saved = cw._run
    cw._run = stall_git_path
    buf = io.StringIO()
    try:
        with contextlib.redirect_stdout(buf):
            rc = cw.main([".", "--max", "1"])
    finally:
        cw._run = saved
    assert rc == 124, (rc, buf.getvalue())


def test_confirmed_optional_failure_returns_red_after_grace_even_when_mandatory_missing():
    """Performance P2 regression: a failed optional workflow returns red right after grace instead of waiting 45m for an absent build.yml."""
    failed_opt = {"build.yml": [], "todo-graph.yml": [run("completed", "failure", rid=99)]}
    s_early, _ = cw.verdict(failed_opt, elapsed=10, grace=180)
    assert s_early == "running"
    s_after, d_after = cw.verdict(failed_opt, elapsed=181, grace=180)
    assert s_after == "red" and d_after["failed"] == {"todo-graph.yml": 99} and d_after["waiting_on"] == ["build.yml"], (s_after, d_after)


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))
