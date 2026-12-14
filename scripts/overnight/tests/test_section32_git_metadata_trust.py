#!/usr/bin/env python3
"""Regressions for integrator checkout symbolic targets, ambiguous shorthand,
enclosing-checkout fallback, gitfile replacement, and missing/restored Git metadata trust."""
from __future__ import annotations

import importlib
import shutil
import sys
from pathlib import Path

import pytest

fl = importlib.import_module("test_four_lanes")
it = importlib.import_module("test_lane_bus_integrator")
REPO = fl.REPO
bus_cmd, git = fl.bus_cmd, fl.git
four_repo = fl.four_repo

sys.path.insert(0, str(REPO / "scripts"))
bus = importlib.import_module("lane_bus")


def _move_away(path: Path) -> Path:
    backup = path.parent / (path.name + ".bak_s32")
    path.rename(backup)
    return backup


def _restore(backup: Path, target: Path) -> None:
    if backup.exists() and not target.exists():
        backup.rename(target)


def test_symbolic_target_ending_in_supplied_shorthand_and_full_ref_are_refused(four_repo, monkeypatch):
    """A symbolic ref whose target ends with the supplied shorthand (or a full symbolic ref) must be refused
    before either handoff or claim changes."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    picked = it._pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)

    # Create refs/heads/foo/main at picked, and repoint refs/heads/main -> symbolic refs/heads/foo/main
    # (target ends with "/main", which previously bypassed the suffix check).
    git(primary, "update-ref", "refs/heads/foo/main", picked)
    git(primary, "symbolic-ref", "refs/heads/main", "refs/heads/foo/main")
    git(primary, "symbolic-ref", "refs/heads/alias", "refs/heads/foo/main")

    hos_before, claims_before = it._records(four_repo)
    monkeypatch.chdir(primary)

    # Shorthand "main" -> symbolic refs/heads/main -> refs/heads/foo/main: must refuse.
    rc1 = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", picked, "--main-ref", "main"])
    assert rc1 != 0
    # Full symbolic ref "refs/heads/alias": must also refuse.
    rc2 = bus.main([
        "--repo-root", str(primary), "integrate-done", hid, "--main-sha", picked, "--main-ref", "refs/heads/alias",
    ])
    assert rc2 != 0

    hos_after, claims_after = it._records(four_repo)
    assert hos_after == hos_before
    assert claims_after == claims_before


def test_ambiguous_shorthand_with_equal_object_ids_is_refused(four_repo, monkeypatch):
    """Shorthand matching multiple refs (e.g. local branch and remote-tracking ref) must be refused even when
    both refs point to the exact same commit SHA."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    picked = it._pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)

    git(primary, "update-ref", "refs/heads/origin/main", picked)
    git(primary, "update-ref", "refs/remotes/origin/main", picked)
    lane_map = bus._load_map(primary)

    with pytest.raises(bus.ReadError, match="ambiguous"):
        bus._tip_under_lock(primary, lane_map, "origin/main")

    hos_before, claims_before = it._records(four_repo)
    monkeypatch.chdir(primary)
    rc = bus.main([
        "--repo-root", str(primary), "integrate-done", hid, "--main-sha", picked, "--main-ref", "origin/main",
    ])
    assert rc != 0
    hos_after, claims_after = it._records(four_repo)
    assert hos_after == hos_before
    assert claims_after == claims_before


def test_nested_clone_with_equal_main_tips_fails_closed_when_inner_git_disappears(four_repo, monkeypatch):
    """When an inner checkout sits inside an enclosing repository with an equal main tip, removing the inner
    .git before the final tip read must fail closed rather than silently reading the enclosing repository."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    picked = it._pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)

    # Make primary's parent directory an enclosing Git repo with an EQUAL main tip!
    outer = primary.parent
    git(outer, "init", "-q", "-b", "enclosing")
    git(outer, "config", "user.email", "t@t")
    git(outer, "config", "user.name", "t")
    git(outer, "fetch", "-q", str(primary), "refs/heads/main:refs/heads/main")
    assert git(outer, "rev-parse", "refs/heads/main").stdout.strip() == picked

    hos_before, claims_before = it._records(four_repo)
    real_verify = bus._verify_landing_in_main
    backup_box: list[Path] = []

    def _vanish_after_verify(*args, **kwargs):
        res = real_verify(*args, **kwargs)
        backup_box.append(_move_away(primary / ".git"))
        return res

    monkeypatch.setattr(bus, "_verify_landing_in_main", _vanish_after_verify)
    monkeypatch.chdir(primary)
    try:
        rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", picked])
        assert rc != 0
    finally:
        if backup_box:
            _restore(backup_box[0], primary / ".git")
        shutil.rmtree(outer / ".git", ignore_errors=True)

    hos_after, claims_after = it._records(four_repo)
    assert hos_after == hos_before
    assert claims_after == claims_before


def test_missing_or_restored_git_metadata_never_publishes_unverified_landing(four_repo, monkeypatch):
    """If .git disappears after caller admission (whether it stays absent OR is restored before the final lock
    with a non-tip SHA), integrate-done, integrate-reject, and integrate-rollback-begin must all refuse and leave
    handoff and claim intact."""
    primary = four_repo["primary"]
    hid, base, head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    picked = it._pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    # Advance main past picked so `base` is a non-tip SHA.
    (primary / "extra.txt").write_text("extra\n")
    git(primary, "add", "extra.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "extra")
    hos_before, claims_before = it._records(four_repo)
    monkeypatch.chdir(primary)

    real_assert = bus._assert_orchestrator_caller
    real_lock = bus.lanes.bus_lock
    for restore_before_lock in (False, True):
        backup_box: list[Path] = []
        lock_calls = [0]

        def _vanish_after_admission(repo_root, lane_map):
            res = real_assert(repo_root, lane_map)
            if not backup_box:
                backup_box.append(_move_away(primary / ".git"))
            return res

        def _lock_wrapper():
            lock_calls[0] += 1
            if restore_before_lock and lock_calls[0] >= 3 and backup_box:
                _restore(backup_box[0], primary / ".git")
            return real_lock()

        monkeypatch.setattr(bus, "_assert_orchestrator_caller", _vanish_after_admission)
        monkeypatch.setattr(bus.lanes, "bus_lock", _lock_wrapper)
        try:
            # 1. integrate-done with non-tip SHA `base` must refuse (never publish landing_verified=True).
            rc_done = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", base])
            assert rc_done != 0
        finally:
            if backup_box:
                _restore(backup_box[0], primary / ".git")
        hos_after, claims_after = it._records(four_repo)
        assert hos_after == hos_before and claims_after == claims_before

        # 2. integrate-rollback-begin when .git disappears after admission must refuse.
        backup_box.clear()
        lock_calls[0] = 0
        try:
            rc_rb = bus.main([
                "--repo-root", str(primary), "integrate-rollback-begin", hid,
                "--stage", "test", "--reason", "missing git",
            ])
            assert rc_rb != 0
        finally:
            if backup_box:
                _restore(backup_box[0], primary / ".git")
        hos_after, claims_after = it._records(four_repo)
        assert hos_after == hos_before and claims_after == claims_before

        # 3. integrate-reject when .git disappears after admission must refuse.
        backup_box.clear()
        lock_calls[0] = 0
        try:
            rc_rej = bus.main([
                "--repo-root", str(primary), "integrate-reject", hid,
                "--stage", "test", "--reason", "missing git",
            ])
            assert rc_rej != 0
        finally:
            if backup_box:
                _restore(backup_box[0], primary / ".git")
        hos_after, claims_after = it._records(four_repo)
        assert hos_after == hos_before and claims_after == claims_before


def test_gitfile_replacement_with_equal_tip_fails_closed(four_repo, monkeypatch):
    """Replacing a linked worktree's .git file with another valid gitdir having an equal tip between binding
    and _hold_tip must fail closed."""
    primary = four_repo["primary"]
    wt = it._integrator_tree(four_repo)
    tip = git(wt, "rev-parse", "HEAD").stdout.strip()

    # Create a second clone with the exact same commit at HEAD.
    other = four_repo["tmp"] / "other_clone"
    git(four_repo["tmp"], "clone", "-q", str(primary), str(other))
    git(other, "checkout", "-q", "--detach", tip)
    other_gitdir = Path(git(other, "rev-parse", "--absolute-git-dir").stdout.strip())

    binding = bus._bind_checkout(wt)
    orig_gitfile = (wt / ".git").read_text(encoding="utf-8")
    try:
        (wt / ".git").write_text(f"gitdir: {other_gitdir}\n", encoding="utf-8")
        with pytest.raises(bus.ReadError, match="Git metadata changed"):
            with bus._hold_tip(binding, "HEAD", tip):
                pass
    finally:
        (wt / ".git").write_text(orig_gitfile, encoding="utf-8")


def test_rollback_begin_disappearance_after_prepare_never_publishes(four_repo, monkeypatch):
    """If .git disappears immediately after _hold_tip's prepare succeeds during integrate-rollback-begin,
    publication must be refused so rollback_uncertain_shas/integrated_shas are never silently dropped."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    it._pick(primary, head)

    hos_before, claims_before = it._records(four_repo)
    real_hold = bus._hold_tip
    backup_box: list[Path] = []

    import contextlib

    @contextlib.contextmanager
    def _vanish_inside_hold(repo_or_binding, ref, sha):
        with real_hold(repo_or_binding, ref, sha):
            backup_box.append(_move_away(primary / ".git"))
            yield

    monkeypatch.setattr(bus, "_hold_tip", _vanish_inside_hold)
    monkeypatch.chdir(primary)
    try:
        rc = bus.main([
            "--repo-root", str(primary), "integrate-rollback-begin", hid,
            "--stage", "test", "--reason", "vanished after hold",
        ])
        assert rc != 0
    finally:
        if backup_box:
            _restore(backup_box[0], primary / ".git")

    hos_after, claims_after = it._records(four_repo)
    assert hos_after == hos_before
    assert claims_after == claims_before


def test_integrate_record_holds_bound_candidate_head_and_refuses_movement(four_repo, monkeypatch):
    """integrate-record --tree must verify and hold the candidate checkout's detached HEAD under bus_lock()
    and fail closed if the candidate HEAD moves before publication."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    wt = it._integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = it._pick(wt, head)

    real_out = bus._git_output
    moved = [False]

    def _move_wt_after_validate(root, *args):
        out = real_out(root, *args)
        if not moved[0] and args == ("rev-parse", "--verify", f"{picked}^{{commit}}"):
            moved[0] = True
            (wt / "moved.txt").write_text("moved\n")
            git(wt, "add", "moved.txt")
            git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "move candidate HEAD")
        return out

    monkeypatch.setattr(bus, "_git_output", _move_wt_after_validate)
    monkeypatch.chdir(primary)
    rc = bus.main([
        "--repo-root", str(primary), "integrate-record", hid, "--shas", picked,
        "--tree", str(wt), "--attempt", "a1",
    ])
    assert rc != 0 and moved[0]
    hos, _claims = it._records(four_repo)
    assert (hos[hid].get("integrated_shas") or []) == []
