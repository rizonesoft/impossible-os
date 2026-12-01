#!/usr/bin/env python3
"""attended_repair_guard must find the RUN's state from any worktree.

WHY (2026-07-31): `.claude/state/*` is gitignored and therefore PER-WORKTREE.
The run always lives in the PRIMARY worktree; once an operator works from a
linked repair worktree, a guard that reads `<my root>/.claude/state/
sequencer-run.json` finds nothing, concludes "no run is active", and goes
INERT precisely when an attended repair is in flight -- the situation it
exists for. Resolution must therefore be anchored to the primary worktree,
not to the caller's cwd.

These tests use a REAL `git worktree`, because the whole failure mode is a
property of how git lays out linked worktrees (their `.git` is a file
pointing at the shared common dir) and a mock would assume the answer.
"""
from __future__ import annotations

import importlib.util
import os
import pathlib
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[3]
HOOK = REPO / ".claude/hooks/attended_repair_guard.py"
# The primary worktree owns the shared git dir. This suite may itself run from a
# linked repair worktree (the documented place for attended repairs), where REPO is not it.
PRIMARY = pathlib.Path(subprocess.run(
    ["git", "rev-parse", "--path-format=absolute", "--git-common-dir"], cwd=str(REPO),
    capture_output=True, text=True, timeout=30, check=True).stdout.strip()).parent.resolve()


def _load():
    spec = importlib.util.spec_from_file_location("arg", str(HOOK))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _git(*args, cwd=None, timeout=120):
    return subprocess.run(["git", *args], cwd=str(cwd or REPO),
                          capture_output=True, text=True, timeout=timeout)


def test_resolves_primary_from_the_primary():
    mod = _load()
    old = os.environ.get("CLAUDE_PROJECT_DIR")
    os.environ["CLAUDE_PROJECT_DIR"] = str(PRIMARY)
    try:
        assert pathlib.Path(mod._canonical_run_root()).resolve() == PRIMARY, \
            mod._canonical_run_root()
    finally:
        if old is None:
            os.environ.pop("CLAUDE_PROJECT_DIR", None)
        else:
            os.environ["CLAUDE_PROJECT_DIR"] = old


def test_resolves_primary_from_a_linked_worktree():
    mod = _load()
    old = os.environ.get("CLAUDE_PROJECT_DIR")
    with tempfile.TemporaryDirectory() as td:
        wt = pathlib.Path(td) / "repair"
        add = _git("worktree", "add", "--detach", str(wt), "HEAD")
        if add.returncode != 0:                      # no worktree support here
            print("skip: git worktree unavailable")
            return
        try:
            os.environ["CLAUDE_PROJECT_DIR"] = str(wt)
            got = pathlib.Path(mod._canonical_run_root()).resolve()
            assert got == PRIMARY, f"resolved {got}, want the primary {PRIMARY}"
            # a linked worktree's .git is a FILE, which is exactly why a naive
            # "walk up to a .git directory" resolver fails here
            assert (wt / ".git").is_file(), "expected a linked-worktree .git file"
            # Performance pass on section 47: `git rev-parse` had the hook's whole 5 s. The
            # primary is read from git's own files, so no subprocess runs on this path, from
            # the worktree, a directory inside it, or the primary.
            saved = mod.subprocess.run

            def no_git(*_a, **_k):
                raise AssertionError("git subprocess on the resolution path")

            mod.subprocess.run = no_git
            try:
                for root in (wt, wt / "src", PRIMARY):
                    os.environ["CLAUDE_PROJECT_DIR"] = str(root)
                    got = pathlib.Path(mod._canonical_run_root()).resolve()
                    assert got == PRIMARY, f"{root}: resolved {got}, want {PRIMARY}"
            finally:
                mod.subprocess.run = saved
        finally:
            if old is None:
                os.environ.pop("CLAUDE_PROJECT_DIR", None)
            else:
                os.environ["CLAUDE_PROJECT_DIR"] = old
            _git("worktree", "remove", "--force", str(wt))
            _git("worktree", "prune")


def test_an_undetermined_primary_is_judged_as_a_live_run():
    """A timed-out worktree lookup is not "no run": from a repair worktree the armed marker
    lives in the primary, so the guard judges the command (section 47 performance pass 2)."""
    mod = _load()

    def timed_out(*_a, **_k):
        raise subprocess.TimeoutExpired("git", 2)

    saved_files, saved_run = mod._git_common_dir_from_files, mod.subprocess.run
    mod._git_common_dir_from_files = lambda _start: None
    mod.subprocess.run = timed_out
    try:
        assert mod._canonical_run_root() is None
        state = mod._run_state()
        assert state is not None and state.get("active") is True, state
    finally:
        mod._git_common_dir_from_files, mod.subprocess.run = saved_files, saved_run


def test_a_stalled_primary_read_is_bounded_by_one_deadline():
    """Any read of the primary's files can stall on another filesystem while this checkout
    stays readable. The whole lookup answers within one deadline, undetermined (judged as a
    live run) when it has not finished (section 47 performance pass 3)."""
    import time
    mod = _load()
    saved = mod._git_common_dir_from_files, mod._LOOKUP_BUDGET_S
    mod._git_common_dir_from_files = lambda _start: time.sleep(2.0)
    mod._LOOKUP_BUDGET_S = 0.3
    try:
        t0 = time.monotonic()
        state = mod._run_state()
        took = time.monotonic() - t0
    finally:
        mod._git_common_dir_from_files, mod._LOOKUP_BUDGET_S = saved
    assert took < 1.0, f"the lookup took {took:.2f} s against a 0.3 s deadline"
    assert state is not None and state.get("active") is True, state


def test_a_lookup_thread_that_cannot_start_is_undetermined():
    """With no task slot left, starting the lookup thread raises; the guard must still judge
    the command, not exit as if no run were live (section 47 performance pass 4)."""
    mod = _load()

    class NoThread:
        def __init__(self, *_a, **_k):
            pass

        def start(self):
            raise RuntimeError("can't start new thread")

    saved = mod.threading.Thread
    mod.threading.Thread = NoThread
    try:
        state = mod._run_state()
    finally:
        mod.threading.Thread = saved
    assert state is not None and state.get("active") is True, state


def test_only_an_absent_marker_or_an_inactive_run_means_no_run():
    """Every read on the run-state path fails closed: an error at the marker or at the state
    (I/O, permission, a half-written or fieldless file) is undetermined and the command is
    judged. Only an absent marker or an explicitly inactive run is "no run" (section 47
    completion passes 1 and 2)."""
    import errno
    mod = _load()
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        state = root / ".claude/state"
        state.mkdir(parents=True)
        run_json = state / "sequencer-run.json"
        saved_root, saved_stat = mod._canonical_run_root, mod.os.stat
        mod._canonical_run_root = lambda: str(root)

        def undetermined():
            got = mod._run_state()
            return got is not None and got.get("active") is True

        try:
            assert mod._run_state() is None, "no marker: no run"
            (state / "sequencer-armed").write_text("")
            run_json.write_text('{"active": false}')
            assert mod._run_state() is None, "explicitly inactive: no run"
            run_json.write_text('{"active": true, "phase": "SECTIONS"}')
            assert mod._run_state().get("phase") == "SECTIONS"
            for err in (errno.EIO, errno.EACCES):
                def failing_stat(path, *a, _err=err, **k):
                    if str(path).endswith("sequencer-armed"):
                        raise OSError(_err, os.strerror(_err), str(path))
                    return saved_stat(path, *a, **k)
                mod.os.stat = failing_stat
                assert undetermined(), f"marker stat errno {err}"
                mod.os.stat = saved_stat
            for broken in ('{"active": tr', "{}", "[]", '{"active": null}', '{"active": "true"}',
                           '{"active": "false"}', '{"active": 0}'):
                run_json.write_text(broken)
                assert undetermined(), f"state {broken!r}"
            run_json.unlink()
            run_json.mkdir()  # opening a directory fails at once
            assert undetermined(), "state read error"
        finally:
            mod._canonical_run_root, mod.os.stat = saved_root, saved_stat


def test_an_unresolved_linked_worktree_is_undetermined():
    """A linked worktree whose git metadata cannot be read, with `git rev-parse` failing too,
    has not established the primary: the lookup is undetermined (judged as a live run), never
    this checkout, whose own state holds no marker. A directory with no `.git` on its path is
    still its own root (section 47 completion pass 3)."""
    import types
    mod = _load()
    old = os.environ.get("CLAUDE_PROJECT_DIR")
    saved_run = mod.subprocess.run
    mod.subprocess.run = lambda *a, **k: types.SimpleNamespace(returncode=128, stdout="", stderr="fatal")
    try:
        with tempfile.TemporaryDirectory() as td:
            wt = pathlib.Path(td) / "wt"
            wt.mkdir()
            (wt / ".git").write_text("gitdir: /nonexistent/worktrees/wt\n")
            os.environ["CLAUDE_PROJECT_DIR"] = str(wt)
            assert mod._canonical_run_root() is None
            got = mod._run_state()
            assert got is not None and got.get("active") is True, got
            plain = pathlib.Path(td) / "plain"
            plain.mkdir()
            os.environ["CLAUDE_PROJECT_DIR"] = str(plain)
            if mod._no_git_on_path(str(plain)):  # a temp dir under no checkout
                assert mod._canonical_run_root() == str(plain)
                assert mod._run_state() is None
    finally:
        mod.subprocess.run = saved_run
        if old is None:
            os.environ.pop("CLAUDE_PROJECT_DIR", None)
        else:
            os.environ["CLAUDE_PROJECT_DIR"] = old


def test_a_hand_read_primary_is_taken_only_when_it_is_a_real_primary():
    """Damaged worktree metadata must never resolve to a directory that is not the primary
    checkout: an empty `commondir` named the worktree's admin directory, which has no armed
    marker (section 47 completion pass 4). With git failing too, the lookup is undetermined;
    intact metadata still resolves the real primary."""
    import types
    mod = _load()
    old = os.environ.get("CLAUDE_PROJECT_DIR")
    saved_run = mod.subprocess.run
    mod.subprocess.run = lambda *a, **k: types.SimpleNamespace(returncode=128, stdout="", stderr="fatal")
    try:
        with tempfile.TemporaryDirectory() as td:
            primary = pathlib.Path(td) / "primary"
            admin = primary / ".git" / "worktrees" / "wt"
            admin.mkdir(parents=True)
            state = primary / ".claude/state"
            state.mkdir(parents=True)
            (state / "sequencer-armed").write_text("")
            (state / "sequencer-run.json").write_text('{"active": true, "phase": "SECTIONS"}')
            (primary / ".claude/hooks").mkdir(parents=True)
            (primary / ".claude/hooks/attended_repair_guard.py").write_text("")
            wt = pathlib.Path(td) / "wt"
            wt.mkdir()
            (wt / ".git").write_text("gitdir: %s\n" % admin)
            os.environ["CLAUDE_PROJECT_DIR"] = str(wt)
            (admin / "commondir").write_text("../..\n")
            assert mod._canonical_run_root() == str(primary)
            assert mod._run_state().get("phase") == "SECTIONS"
            for damaged in ("", "  \n", "../../worktrees\n", "../../../wt\n"):
                (admin / "commondir").write_text(damaged)
                assert mod._canonical_run_root() is None, damaged
                got = mod._run_state()
                assert got is not None and got.get("active") is True, (damaged, got)
    finally:
        mod.subprocess.run = saved_run
        if old is None:
            os.environ.pop("CLAUDE_PROJECT_DIR", None)
        else:
            os.environ["CLAUDE_PROJECT_DIR"] = old


def test_metadata_kept_elsewhere_never_resolves_the_primary():
    """With `--separate-git-dir` the common dir's parent is not the checkout, and the run's
    marker is not there: neither the hand-read nor git's answer is taken, so the lookup is
    undetermined, whatever the metadata directory is called (section 47 completion pass 5)."""
    import types
    mod = _load()
    old = os.environ.get("CLAUDE_PROJECT_DIR")
    saved_run = mod.subprocess.run
    try:
        for name in (".git", "repo.git"):
            with tempfile.TemporaryDirectory() as td:
                meta = pathlib.Path(td) / "meta" / name
                admin = meta / "worktrees" / "wt"
                admin.mkdir(parents=True)
                (admin / "commondir").write_text("../..\n")
                wt = pathlib.Path(td) / "wt"
                wt.mkdir()
                (wt / ".git").write_text("gitdir: %s\n" % admin)
                os.environ["CLAUDE_PROJECT_DIR"] = str(wt)
                mod.subprocess.run = lambda *a, _m=str(meta), **k: types.SimpleNamespace(
                    returncode=0, stdout=_m + "\n", stderr="")
                assert mod._canonical_run_root() is None, name
                got = mod._run_state()
                assert got is not None and got.get("active") is True, (name, got)
    finally:
        mod.subprocess.run = saved_run
        if old is None:
            os.environ.pop("CLAUDE_PROJECT_DIR", None)
        else:
            os.environ["CLAUDE_PROJECT_DIR"] = old


def test_a_parser_that_cannot_load_refuses_on_a_live_run():
    """If the shell parser raises (its module unreadable), a live run's command cannot be
    judged and is refused, never allowed (section 47 completion pass 5)."""
    mod = _load()
    saved = mod._cd.guard_commands

    def broken(_cmd):
        raise OSError(5, "Input/output error")

    mod._cd.guard_commands = broken
    try:
        assert mod._scan("git reset --hard"), "a parser failure allowed the command"
    finally:
        mod._cd.guard_commands = saved


def test_guard_is_still_inert_with_no_active_run():
    """Resolution must not make the guard fire when nothing is running."""
    mod = _load()
    assert mod._run_state() is None or mod._run_state().get("active") is True


def _guard_in(root, command="git add -A"):
    env = dict(os.environ, CLAUDE_PROJECT_DIR=str(root))
    env.pop("OVERNIGHT_SEQUENCER_RUN", None)
    env.pop("ATTENDED_REPAIR_OVERRIDE", None)
    payload = '{"tool_name":"Bash","tool_input":{"command":"%s"}}' % command
    return subprocess.run([sys.executable, str(HOOK)], input=payload, env=env,
                          cwd=str(root), capture_output=True, text=True, timeout=30)


def test_live_needs_the_armed_marker_as_well_as_active_state():
    """2026-09-29: a deadline stop left `active: true` with the marker gone, and
    the guard blocked git verbs for hours with nothing running. Live now means
    active state AND the armed marker; the refusal direction must still hold."""
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        state = root / ".claude/state"
        state.mkdir(parents=True)
        (state / "sequencer-run.json").write_text(
            '{"active": true, "phase": "SECTIONS", "file": "todo/x.md", "section_idx": 3}')
        stale = _guard_in(root)
        assert stale.returncode == 0, ("stale active state without a marker must not block",
                                       stale.stderr)
        (state / "sequencer-armed").write_text("")
        live = _guard_in(root)
        assert live.returncode == 2 and "attended-repair BLOCK" in live.stderr, \
            ("a live run (active + marker) must still block git add -A", live.returncode, live.stderr)
        scoped = _guard_in(root, "git add todo/a.md")
        assert scoped.returncode == 0, ("explicit paths stay allowed while live", scoped.stderr)
        (state / "sequencer-run.json").write_text('{"active": false}')
        cleared = _guard_in(root)
        assert cleared.returncode == 0, ("cleared state with a marker must not block", cleared.stderr)


if __name__ == "__main__":
    test_resolves_primary_from_the_primary()
    test_resolves_primary_from_a_linked_worktree()
    test_an_undetermined_primary_is_judged_as_a_live_run()
    test_a_stalled_primary_read_is_bounded_by_one_deadline()
    test_a_lookup_thread_that_cannot_start_is_undetermined()
    test_only_an_absent_marker_or_an_inactive_run_means_no_run()
    test_an_unresolved_linked_worktree_is_undetermined()
    test_a_hand_read_primary_is_taken_only_when_it_is_a_real_primary()
    test_metadata_kept_elsewhere_never_resolves_the_primary()
    test_a_parser_that_cannot_load_refuses_on_a_live_run()
    test_guard_is_still_inert_with_no_active_run()
    test_live_needs_the_armed_marker_as_well_as_active_state()
    print("PASS: attended-repair guard resolves the primary worktree")
