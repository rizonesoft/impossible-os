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


@pytest.mark.parametrize(
    "refs",
    [
        ("refs/heads/origin/main", "refs/remotes/origin/main"),
        ("refs/heads/origin/main", "refs/tags/origin/main"),
        ("refs/remotes/origin/main", "refs/tags/origin/main"),
        ("refs/heads/origin/main", "refs/remotes/origin/main", "refs/tags/origin/main"),
    ],
    ids=["branch+remote", "branch+tag", "remote+tag", "branch+remote+tag"],
)
def test_ambiguous_shorthand_with_equal_object_ids_is_refused(four_repo, monkeypatch, refs):
    """Shorthand matching multiple refs (local, remote, and/or tag) must be refused even when all colliding refs
    point to the exact same commit SHA, while each explicit canonical name remains usable."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    picked = it._pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)

    for r in refs:
        git(primary, "update-ref", r, picked)
    lane_map = bus._load_map(primary)

    with pytest.raises(bus.ReadError, match="ambiguous"):
        bus._tip_under_lock(primary, lane_map, "origin/main")

    # Explicit canonical names remain directly usable.
    for r in refs:
        sha, canonical = bus._tip_under_lock(primary, lane_map, r)
        assert sha == picked and canonical == r

    hos_before, claims_before = it._records(four_repo)
    monkeypatch.chdir(primary)
    rc = bus.main([
        "--repo-root", str(primary), "integrate-done", hid, "--main-sha", picked, "--main-ref", "origin/main",
    ])
    assert rc != 0
    hos_after, claims_after = it._records(four_repo)
    assert hos_after == hos_before
    assert claims_after == claims_before


def test_annotated_tag_is_rejected_for_full_ref_and_shorthand(four_repo):
    """Annotated tags store a tag object ID rather than the peeled commit ID and must be rejected explicitly
    rather than succeeding at resolution and failing during _hold_tip."""
    primary = four_repo["primary"]
    tip = git(primary, "rev-parse", "main").stdout.strip()
    git(primary, "tag", "-a", "ann-tag", "-m", "annotated", tip)
    lane_map = bus._load_map(primary)

    with pytest.raises(bus.ReadError, match="annotated tag"):
        bus._tip_under_lock(primary, lane_map, "refs/tags/ann-tag")
    with pytest.raises(bus.ReadError, match="annotated tag"):
        bus._tip_under_lock(primary, lane_map, "ann-tag")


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
            # 1. integrate-done with non-tip SHA `base` must return BusRetry (75) and never publish.
            rc_done = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", base])
            assert rc_done == 75
        finally:
            if backup_box:
                _restore(backup_box[0], primary / ".git")
        hos_after, claims_after = it._records(four_repo)
        assert hos_after == hos_before and claims_after == claims_before

        # 2. integrate-rollback-begin when .git disappears after admission must return BusRetry (75).
        backup_box.clear()
        lock_calls[0] = 0
        try:
            rc_rb = bus.main([
                "--repo-root", str(primary), "integrate-rollback-begin", hid,
                "--stage", "test", "--reason", "missing git",
            ])
            assert rc_rb == 75
        finally:
            if backup_box:
                _restore(backup_box[0], primary / ".git")
        hos_after, claims_after = it._records(four_repo)
        assert hos_after == hos_before and claims_after == claims_before

        # 3. integrate-reject when .git disappears after admission must return BusRetry (75).
        backup_box.clear()
        lock_calls[0] = 0
        try:
            rc_rej = bus.main([
                "--repo-root", str(primary), "integrate-reject", hid,
                "--stage", "test", "--reason", "missing git",
            ])
            assert rc_rej == 75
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


def test_integrate_record_writes_receipt_while_holding_candidate_head_lock(four_repo, monkeypatch):
    """During integrate-record --tree's receipt write, a competing git update-ref on candidate HEAD must fail
    because _hold_tip holds HEAD's ref lock; once integrate-record finishes, the update succeeds."""
    primary = four_repo["primary"]
    hid, _base, head = it._handoff(four_repo)
    wt = it._integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = it._pick(wt, head)

    real_write = bus._atomic_write_json
    lock_blocked = []

    def _probe_lock_during_write(path, data):
        if Path(path).name == "handoffs.json" and not lock_blocked:
            r = git(wt, "update-ref", "--no-deref", "HEAD", tip, check=False)
            lock_blocked.append(r.returncode)
        return real_write(path, data)

    monkeypatch.setattr(bus, "_atomic_write_json", _probe_lock_during_write)
    monkeypatch.chdir(primary)
    rc = bus.main([
        "--repo-root", str(primary), "integrate-record", hid, "--shas", picked,
        "--tree", str(wt), "--attempt", "a1",
    ])
    assert rc == 0
    assert lock_blocked and lock_blocked[0] != 0, "competing update-ref must fail while _hold_tip holds HEAD"
    # After integrate-record releases the hold, the same update-ref succeeds.
    r_after = git(wt, "update-ref", "--no-deref", "HEAD", tip, check=False)
    assert r_after.returncode == 0


def test_checkout_git_dir_disappearance_after_lstat_raises_bus_retry(four_repo, monkeypatch):
    """If .git disappears AFTER lstat (before os.open on a linked gitfile checkout, or before os.stat on a
    directory checkout), _checkout_git_dir must still raise BusRetry (exit 75), not permanent ReadError."""
    import os

    primary = four_repo["primary"]
    wt = it._integrator_tree(four_repo)

    # 1. Directory checkout: vanishes right after lstat, before os.stat(git_dir).
    real_stat = os.stat
    primary_git = (primary / ".git").resolve()

    def _enoent_on_primary_stat(path, *args, **kwargs):
        if Path(path) == primary_git:
            raise FileNotFoundError(2, "No such file or directory", str(path))
        return real_stat(path, *args, **kwargs)

    monkeypatch.setattr(os, "stat", _enoent_on_primary_stat)
    with pytest.raises(bus.BusRetry):
        bus._checkout_git_dir(primary)
    monkeypatch.setattr(os, "stat", real_stat)

    # 2. Linked gitfile checkout: vanishes right after lstat, before os.open(dot_git).
    real_open = os.open
    wt_git = str(wt / ".git")

    def _enoent_on_wt_open(path, *args, **kwargs):
        if str(path) == wt_git:
            raise FileNotFoundError(2, "No such file or directory", str(path))
        return real_open(path, *args, **kwargs)

    monkeypatch.setattr(os, "open", _enoent_on_wt_open)
    with pytest.raises(bus.BusRetry):
        bus._checkout_git_dir(wt)
    monkeypatch.setattr(os, "open", real_open)

    # 3. Linked checkout revalidation: commondir disappears before os.open(commondir) -> BusRetry (exit 75).
    wt_binding = bus._bind_checkout(wt)
    assert wt_binding.common_dir_id != wt_binding.git_dir_id
    commondir_p = wt_binding.git_dir / "commondir"

    def _enoent_on_commondir_open(path, *args, **kwargs):
        if Path(path) == commondir_p:
            raise FileNotFoundError(2, "No such file or directory", str(path))
        return real_open(path, *args, **kwargs)

    monkeypatch.setattr(os, "open", _enoent_on_commondir_open)
    with pytest.raises(bus.BusRetry):
        bus._verify_checkout_binding(wt_binding)
    monkeypatch.setattr(os, "open", real_open)

    # 4. Malformed or redirected commondir (empty, ".", or non-regular) must raise permanent ReadError, NOT BusRetry.
    orig_cm = commondir_p.read_text(encoding="utf-8")
    lane_map = bus._load_map(primary)
    try:
        for bad_val in ("", ".\n"):
            commondir_p.write_text(bad_val, encoding="utf-8")
            with pytest.raises(bus.ReadError):
                bus._tip_under_lock(wt_binding, lane_map, head_only=True)
        commondir_p.unlink()
        commondir_p.symlink_to(wt_binding.git_dir)
        with pytest.raises(bus.ReadError):
            bus._tip_under_lock(wt_binding, lane_map, head_only=True)
    finally:
        if commondir_p.is_symlink() or commondir_p.exists():
            commondir_p.unlink()
        commondir_p.write_text(orig_cm, encoding="utf-8")


@pytest.mark.parametrize("noop", [True, False], ids=["noop", "real-commit"])
def test_fresh_protected_apply_refuses_stale_receipt_when_main_moves_between_locks(four_repo, monkeypatch, noop):
    """For a fresh direct protected application (both no-op and real commit), if main moves immediately after
    the publication lock exits and before the final receipt lock, integrate-apply-protected must refuse rather
    than recording protected_applied_at against an outdated tip."""
    import contextlib
    import hashlib
    import json

    primary = four_repo["primary"]
    hid, _base, _head = it._handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)

    prot_rel = "todo/imports.json"
    base_payload = b'{"imports": []}\n'
    target_payload = base_payload if noop else b'{"imports": [{"name": "demo"}]}\n'
    (primary / prot_rel).write_bytes(base_payload)
    (primary / "scripts" / "imports.py").write_text("import sys; sys.exit(0)\n", encoding="utf-8")
    git(primary, "add", prot_rel, "scripts/imports.py")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed imports.json")
    tip_before = git(primary, "rev-parse", "main").stdout.strip()
    base_sha = hashlib.sha256(base_payload).hexdigest()
    target_sha = hashlib.sha256(target_payload).hexdigest()

    # Seed the protected-edit blob and attach protected_edits to the integrating handoff record.
    blob_dir = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "protected-blobs"
    blob_dir.mkdir(parents=True, exist_ok=True)
    (blob_dir / f"{target_sha}.blob").write_bytes(target_payload)
    state_p = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    hdata = json.loads(state_p.read_text(encoding="utf-8"))
    hdata["handoffs"][hid]["protected_paths"] = [prot_rel]
    hdata["handoffs"][hid]["protected_edits"] = [{
        "path": prot_rel,
        "base_sha256": base_sha,
        "target_sha256": target_sha,
        "reason": "noop test" if noop else "real commit test",
    }]
    state_p.write_text(json.dumps(hdata), encoding="utf-8")

    # Inject main movement IMMEDIATELY AFTER _primary_ledger_tx_lock exits (i.e. publication completed,
    # right before the final bus_lock() writes protected_applied_at).
    real_tx_lock = bus._primary_ledger_tx_lock
    published_tip: list[str] = []

    @contextlib.contextmanager
    def _move_after_publication_lock(repo_root, git_paths):
        with real_tx_lock(repo_root, git_paths):
            yield
        published_tip.append(git(primary, "rev-parse", "main").stdout.strip())
        (primary / "intervening.txt").write_text("moved\n")
        git(primary, "add", "intervening.txt")
        git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "intervening main move")

    monkeypatch.setattr(bus, "_primary_ledger_tx_lock", _move_after_publication_lock)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-apply-protected", hid])
    assert rc != 0
    assert len(published_tip) == 1
    if noop:
        assert published_tip[0] == tip_before
    else:
        # Real commit genuinely published onto main before our intervening move happened.
        assert published_tip[0] != tip_before
    hos, _claims = it._records(four_repo)
    assert not hos[hid].get("protected_applied_at")


def test_commondir_fifo_and_oversized_file_fail_closed_without_blocking(four_repo):
    """P1 perf regression: replacing commondir with a FIFO or oversized file must fail closed immediately
    without blocking bus_lock()."""
    import os
    import time

    wt = it._integrator_tree(four_repo)
    binding = bus._bind_checkout(wt)
    commondir_p = binding.git_dir / "commondir"
    orig_cm = commondir_p.read_text(encoding="utf-8")
    try:
        # 1. FIFO at commondir must fail closed immediately via O_NONBLOCK + fstat.
        commondir_p.unlink()
        os.mkfifo(commondir_p)
        t0 = time.monotonic()
        with pytest.raises(bus.ReadError, match="not a regular file"):
            bus._verify_checkout_binding(binding)
        assert time.monotonic() - t0 < 1.0

        # 2. Oversized commondir (> 8192 bytes) must be rejected.
        commondir_p.unlink()
        commondir_p.write_bytes(b"a" * 9000)
        with pytest.raises(bus.ReadError, match="exceeds 8192"):
            bus._verify_checkout_binding(binding)
    finally:
        if commondir_p.exists() or commondir_p.is_symlink():
            commondir_p.unlink()
        commondir_p.write_text(orig_cm, encoding="utf-8")


def test_ordinary_branch_resolution_uses_single_git_subprocess(four_repo, monkeypatch):
    """P3 perf regression: resolving an ordinary direct branch under bus_lock() launches only ONE git subprocess."""
    import subprocess

    primary = four_repo["primary"]
    lane_map = bus._load_map(primary)
    binding = bus._bind_checkout(primary)
    real_run = subprocess.run
    calls = []

    def _counting_run(*args, **kwargs):
        calls.append(args[0])
        return real_run(*args, **kwargs)

    monkeypatch.setattr(bus.subprocess, "run", _counting_run)
    sha, ref = bus._tip_under_lock(binding, lane_map)
    assert sha and ref == "refs/heads/main"
    assert len(calls) == 1, f"expected 1 git subprocess, got {len(calls)}: {calls}"


def test_hold_tip_stalled_prepare_kills_promptly_within_budget(four_repo, monkeypatch):
    """P3 perf regression: when update-ref stalls past LOCKED_TIP_SECS, cleanup kills promptly instead of
    waiting an extra 5 seconds."""
    import subprocess
    import time

    primary = four_repo["primary"]
    tip = git(primary, "rev-parse", "main").stdout.strip()
    binding = bus._bind_checkout(primary)
    real_popen = subprocess.Popen

    def _stalling_popen(*args, **kwargs):
        return real_popen(
            [sys.executable, "-c", "import time; time.sleep(30)"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )

    monkeypatch.setattr(bus, "LOCKED_TIP_SECS", 0.25)
    monkeypatch.setattr(bus.subprocess, "Popen", _stalling_popen)
    t0 = time.monotonic()
    with pytest.raises(bus.BusRetry, match="could not lock"):
        with bus._hold_tip(binding, "refs/heads/main", tip):
            pass
    elapsed = time.monotonic() - t0
    assert elapsed < 1.2, f"stalled _hold_tip took {elapsed:.2f}s (expected < 1.2s)"


def test_isolated_protected_apply_refuses_stale_receipt_when_candidate_head_moves(four_repo, monkeypatch):
    """P2 perf regression: integrate-apply-protected --tree binds candidate HEAD and refuses to write
    protected_applied_at if candidate HEAD moves before the final receipt lock."""
    import hashlib
    import json

    primary = four_repo["primary"]
    hid, _base, _head = it._handoff(four_repo)
    wt = it._integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)

    prot_rel = "todo/imports.json"
    payload = b'{"imports": []}\n'
    (wt / prot_rel).write_bytes(payload)
    git(wt, "add", prot_rel)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed wt imports.json")
    h_sha = hashlib.sha256(payload).hexdigest()

    blob_dir = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "protected-blobs"
    blob_dir.mkdir(parents=True, exist_ok=True)
    (blob_dir / f"{h_sha}.blob").write_bytes(payload)
    state_p = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    hdata = json.loads(state_p.read_text(encoding="utf-8"))
    hdata["handoffs"][hid]["protected_paths"] = [prot_rel]
    hdata["handoffs"][hid]["protected_edits"] = [{
        "path": prot_rel,
        "base_sha256": h_sha,
        "target_sha256": h_sha,
        "reason": "wt noop test",
    }]
    state_p.write_text(json.dumps(hdata), encoding="utf-8")

    # Move candidate HEAD right before the final receipt bus_lock() (lock 4 on --tree noop:
    # 1=owner, 2=snapshot, 3=intent, 4=final receipt).
    real_lock = bus.lanes.bus_lock
    lock_n = [0]
    moved = [False]

    def _move_wt_before_final_lock():
        lock_n[0] += 1
        if lock_n[0] == 4 and not moved[0]:
            moved[0] = True
            (wt / "intervening.txt").write_text("moved\n")
            git(wt, "add", "intervening.txt")
            git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "intervening wt move")
        return real_lock()

    monkeypatch.setattr(bus.lanes, "bus_lock", _move_wt_before_final_lock)
    monkeypatch.chdir(primary)
    rc = bus.main([
        "--repo-root", str(primary), "integrate-apply-protected", hid,
        "--tree", str(wt), "--attempt", "a1",
    ])
    assert rc != 0 and moved[0]
    hos, _claims = it._records(four_repo)
    assert not hos[hid].get("protected_applied_at")


def test_prepared_hold_tip_aborts_cleanly_even_when_body_exceeds_prepare_deadline(four_repo, monkeypatch):
    """P2 perf regression: a successfully prepared _hold_tip whose receipt body exceeds LOCKED_TIP_SECS must
    still send abort and release Git's ref lockfile instead of SIGKILLing and stranding the lock."""
    import time

    primary = four_repo["primary"]
    tip = git(primary, "rev-parse", "main").stdout.strip()
    binding = bus._bind_checkout(primary)
    monkeypatch.setattr(bus, "LOCKED_TIP_SECS", 0.15)
    with bus._hold_tip(binding, "refs/heads/main", tip):
        time.sleep(0.25)
    # Subsequent update-ref must succeed immediately (no stranded refs/heads/main.lock).
    r = git(primary, "update-ref", "refs/heads/main", tip, check=False)
    assert r.returncode == 0, r.stderr


def test_hold_tip_stdout_eof_with_open_stderr_returns_within_deadline(four_repo, monkeypatch):
    """P2 perf regression: when the transaction process closes stdout while retaining stderr open, _hold_tip
    must stay within LOCKED_TIP_SECS and kill the process group rather than blocking on stderr.read()."""
    import subprocess
    import time

    primary = four_repo["primary"]
    tip = git(primary, "rev-parse", "main").stdout.strip()
    binding = bus._bind_checkout(primary)
    real_popen = subprocess.Popen

    def _eof_stdout_open_stderr(*args, **kwargs):
        return real_popen(
            [sys.executable, "-c", "import os, time; os.close(1); time.sleep(30)"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True,
        )

    monkeypatch.setattr(bus, "LOCKED_TIP_SECS", 0.25)
    monkeypatch.setattr(bus.subprocess, "Popen", _eof_stdout_open_stderr)
    t0 = time.monotonic()
    with pytest.raises(bus.BusRetry, match="could not lock"):
        with bus._hold_tip(binding, "refs/heads/main", tip):
            pass
    elapsed = time.monotonic() - t0
    assert elapsed < 1.2, f"_hold_tip blocked on open stderr for {elapsed:.2f}s"


def test_fresh_isolated_protected_commit_refuses_intervening_head_advance(four_repo, monkeypatch):
    """P2 perf regression: if another writer advances candidate HEAD immediately after git commit returns
    during integrate-apply-protected --tree, the command must refuse rather than adopting the unrelated commit."""
    import hashlib
    import json

    primary = four_repo["primary"]
    hid, _base, _head = it._handoff(four_repo)
    wt = it._integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)

    prot_rel = "todo/imports.json"
    base_payload = b'{"imports": []}\n'
    target_payload = b'{"imports": [{"name": "wt-demo"}]}\n'
    (wt / prot_rel).write_bytes(base_payload)
    (wt / "scripts" / "imports.py").write_text("import sys; sys.exit(0)\n", encoding="utf-8")
    git(wt, "add", prot_rel, "scripts/imports.py")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed wt imports.json")
    base_sha = hashlib.sha256(base_payload).hexdigest()
    target_sha = hashlib.sha256(target_payload).hexdigest()

    blob_dir = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "protected-blobs"
    blob_dir.mkdir(parents=True, exist_ok=True)
    (blob_dir / f"{target_sha}.blob").write_bytes(target_payload)
    state_p = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    hdata = json.loads(state_p.read_text(encoding="utf-8"))
    hdata["handoffs"][hid]["protected_paths"] = [prot_rel]
    hdata["handoffs"][hid]["protected_edits"] = [{
        "path": prot_rel,
        "base_sha256": base_sha,
        "target_sha256": target_sha,
        "reason": "wt real commit test",
    }]
    state_p.write_text(json.dumps(hdata), encoding="utf-8")

    # Immediately after git commit succeeds on wt, advance wt HEAD with an unrelated commit.
    real_git_out = bus._git_output
    intervened = [False]

    def _advance_after_commit(root, *args):
        out = real_git_out(root, *args)
        if not intervened[0] and Path(root) == wt and "commit" in args:
            intervened[0] = True
            (wt / "intervening_wt.txt").write_text("hi\n")
            git(wt, "add", "intervening_wt.txt")
            git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "intervening wt commit")
        return out

    monkeypatch.setattr(bus, "_git_output", _advance_after_commit)
    monkeypatch.chdir(primary)
    rc = bus.main([
        "--repo-root", str(primary), "integrate-apply-protected", hid,
        "--tree", str(wt), "--attempt", "a1",
    ])
    assert rc != 0 and intervened[0]
    hos, _claims = it._records(four_repo)
    assert not hos[hid].get("protected_applied_at")


def test_hold_tip_preparation_timeout_after_prepare_still_aborts_and_frees_lock(four_repo, monkeypatch):
    """P2 perf regression: if the parent is descheduled after Git prepares the transaction and wakes up past
    LOCKED_TIP_SECS before consuming the acks, _hold_tip must gracefully abort and drain pipes so no .lock file
    is stranded on refs/heads/main."""
    import select
    import subprocess
    import time

    primary = four_repo["primary"]
    tip = git(primary, "rev-parse", "refs/heads/main").stdout.strip()

    real_popen = subprocess.Popen
    real_monotonic = time.monotonic
    captured: list[subprocess.Popen] = []

    def _capture_popen(*args, **kwargs):
        proc = real_popen(*args, **kwargs)
        captured.append(proc)
        return proc

    calls = [0]

    def _delayed_monotonic():
        calls[0] += 1
        if calls[0] == 1:
            return 1000.0
        if calls[0] == 2:
            # Wait until Git has actually prepared and written its acks to stdout (holding the real .lock file),
            # then simulate the parent waking up after LOCKED_TIP_SECS has already elapsed.
            assert captured, "expected update-ref Popen before preparation deadline check"
            ready = select.select([captured[0].stdout.fileno()], [], [], 2.0)[0]
            assert ready, "git update-ref did not become readable within 2s"
            return 1000.0 + bus.LOCKED_TIP_SECS + 1.0
        return real_monotonic()

    monkeypatch.setattr(bus.subprocess, "Popen", _capture_popen)
    monkeypatch.setattr(bus.time, "monotonic", _delayed_monotonic)

    with pytest.raises(bus.BusRetry):
        with bus._hold_tip(primary, "refs/heads/main", tip):
            pytest.fail("_hold_tip should have timed out before yielding")

    # Git must have exited cleanly (not SIGKILLed while holding the lockfile) and unlinked main.lock.
    assert captured and captured[0].returncode == 0
    assert not (primary / ".git" / "refs" / "heads" / "main.lock").exists()

    # A subsequent real commit on main must succeed immediately without lock contention.
    (primary / "after_prep_timeout.txt").write_text("unlocked\n", encoding="utf-8")
    git(primary, "add", "after_prep_timeout.txt")
    res = git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "commit after prep timeout")
    assert res.returncode == 0, res.stderr
