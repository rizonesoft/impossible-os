#!/usr/bin/env python3
"""Regression tests for integration check scope, shared receipt context,
kept-disk handoff with lock preservation, cached commit signature paths,
and generated-only dirty review receipts."""

from __future__ import annotations

import fcntl
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
SCRIPTS = REPO / "scripts"
OVERNIGHT = SCRIPTS / "overnight"
HOOKS = REPO / ".claude" / "hooks"
for p in (SCRIPTS, SCRIPTS / "lib", OVERNIGHT, HOOKS):
    if str(p) not in sys.path:
        sys.path.insert(0, str(p))

import generated_files
import lane_bus
import receipts
import review_candidate
import review_pin
import review_spawn
import verify_tier


def _git(cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    return subprocess.run(
        ["git", *args], cwd=cwd, env=env, capture_output=True, text=True, check=True,
    )


def _init_git_repo(tmp_path: Path) -> Path:
    repo = tmp_path / "repo"
    repo.mkdir(parents=True)
    _git(repo, "init", "-b", "main")
    _git(repo, "config", "user.email", "t@example.com")
    _git(repo, "config", "user.name", "Test")
    (repo / ".gitignore").write_text("build/\n.claude/\n", encoding="utf-8")
    (repo / "Makefile").write_text("FLAVOR ?= dev\n", encoding="utf-8")
    (repo / "src").mkdir()
    (repo / "src" / "a.c").write_text("int a(void) { return 1; }\n", encoding="utf-8")
    (repo / "COUNT.md").write_text("# Count\nLines: 100\n", encoding="utf-8")
    (repo / "README.md").write_text(
        "# Impossible OS\n"
        "<!-- COUNT-BADGE:START -->\n![Lines](https://example.com/100)\n<!-- COUNT-BADGE:END -->\n"
        "<!-- project:lines -->100<!-- /project -->\n"
        "Real prose line.\n",
        encoding="utf-8",
    )
    (repo / "docs" / "test-coverage").mkdir(parents=True)
    (repo / "docs" / "test-coverage" / "coverage.json").write_text('{"n": 1}\n', encoding="utf-8")
    _git(repo, "add", ".")
    _git(repo, "commit", "-qm", "init")
    return repo


# ---------------------------------------------------------------------------
# Item 1: scope poll caching + fast prefilter
# ---------------------------------------------------------------------------


def test_launcher_announced_file_stops_at_first_match_and_prefilters(tmp_path: Path):
    log = tmp_path / "serial.log"
    lines = ["noise line " + str(i) + "\n" for i in range(5000)]
    lines.insert(5, "\x1b[32mTEST-SCOPE: suite=all kernel=run utest=all\x1b[0m\n")
    log.write_text("".join(lines), encoding="utf-8")
    assert receipts.launcher_announced_file(log) is True
    assert receipts.main(["launcher-announced", str(log)]) == 0

    absent = tmp_path / "absent.log"
    absent.write_text("TEST-SCOPE: suite=all kernel=run utest=skip\n", encoding="utf-8")
    assert receipts.launcher_announced_file(absent) is False
    assert receipts.main(["launcher-announced", str(absent)]) == 1


def test_test_sh_latches_scope_announced_and_uses_key_only_snapshot():
    text = (SCRIPTS / "test.sh").read_text(encoding="utf-8")
    assert "SCOPE_ANNOUNCED=0" in text
    assert 'if [ "$UMODE_NEEDED" -eq 0 ] && [ "$SCOPE_ANNOUNCED" -eq 1 ]; then' in text
    assert "announced) SCOPE_ANNOUNCED=1; UMODE_NEEDED=1 ;;" in text
    assert 'receipts.py" snapshot "$PROJECT" --key-only' in text


# ---------------------------------------------------------------------------
# Item 5 & 6: shared ReceiptContext, lazy rollover, and --key-only snapshot
# ---------------------------------------------------------------------------


def test_snapshot_key_only_skips_image_key(tmp_path: Path, monkeypatch):
    repo = _init_git_repo(tmp_path)
    (repo / "build").mkdir()
    (repo / "build" / "kernel.exe").write_bytes(b"kernel")
    (repo / "build" / "tools").mkdir()
    (repo / "build" / "tools" / "BOOTX64.EFI").write_bytes(b"efi")
    assert receipts.record_build(repo) == 0

    img_calls = []
    orig_img = receipts.image_key

    def _spy_img(p):
        img_calls.append(p)
        return orig_img(p)

    monkeypatch.setattr(receipts, "image_key", _spy_img)
    snap = receipts.snapshot(repo, include_image=False)
    assert snap is not None and snap[0] and snap[1] == ""
    assert img_calls == []

    # Full snapshot still hashes image artifacts.
    full = receipts.snapshot(repo, include_image=True)
    assert full is not None and full[0] == snap[0] and full[1]
    assert len(img_calls) == 1


def test_rollover_computes_build_and_toolchain_keys_once_and_short_circuits(tmp_path: Path, monkeypatch):
    repo = _init_git_repo(tmp_path)
    (repo / "build").mkdir()
    (repo / "build" / "kernel.exe").write_bytes(b"kernel")
    (repo / "build" / "tools").mkdir()
    (repo / "build" / "tools" / "BOOTX64.EFI").write_bytes(b"efi")
    assert receipts.record_build(repo) == 0
    assert receipts.record_suite(repo, "all") == 0
    assert receipts.record_smoke(repo) == 0
    key = receipts.build_input_key(repo)
    vdir = repo / ".claude" / "state" / "artifact-verdicts"
    vdir.mkdir(parents=True, exist_ok=True)
    for idx, label in enumerate(receipts.J1_LABELS, 1):
        (vdir / f"{label}.json").write_text(json.dumps({
            "state": "complete", "exit": 0,
            "build_input_key": key, "start_input_key": key, "epoch": 100 + idx,
        }), encoding="utf-8")

    build_key_calls = []
    tc_calls = []
    orig_bk = receipts.build_input_key
    orig_tc = receipts.toolchain_key

    def _spy_bk(p, *, ctx=None):
        build_key_calls.append(p)
        return orig_bk(p, ctx=ctx)

    def _spy_tc(project=None, *, ctx=None):
        tc_calls.append(True)
        return orig_tc(project, ctx=ctx)

    monkeypatch.setattr(receipts, "build_input_key", _spy_bk)
    monkeypatch.setattr(receipts, "toolchain_key", _spy_tc)
    assert receipts.record_rollover(repo) == 0
    assert len(build_key_calls) == 1
    assert len(tc_calls) == 1

    # Short-circuit on build receipt failure without invoking check_suite or check_smoke.
    (repo / "build" / "build-receipt.json").unlink()
    suite_calls = []
    smoke_calls = []
    monkeypatch.setattr(receipts, "check_suite", lambda *a, **kw: (suite_calls.append(1), (True, "ok"))[1])
    monkeypatch.setattr(receipts, "check_smoke", lambda *a, **kw: (smoke_calls.append(1), (True, "ok"))[1])
    assert receipts.record_rollover(repo) == 1
    assert suite_calls == [] and smoke_calls == []


# ---------------------------------------------------------------------------
# Item 2 & 7: section_commit_gate shared ReceiptContext + cached smoke staged paths
# ---------------------------------------------------------------------------


def test_section_commit_gate_caches_staged_smoke_paths_and_shares_receipt_context(tmp_path: Path, monkeypatch):
    repo = _init_git_repo(tmp_path)
    spec = importlib.util.spec_from_file_location("scg_s23", HOOKS / "section_commit_gate.py")
    scg = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(scg)

    # Stage a rename of src/a.c -> src/b.c; _detect_signature + _smoke_staged_paths must run git diff --cached ONCE.
    _git(repo, "mv", "src/a.c", "src/b.c")
    diff_cached_calls = []
    orig_co = scg._proc.check_output

    def _spy_co(cmd, *args, **kwargs):
        if len(cmd) >= 3 and cmd[0] == "git" and cmd[1] == "diff" and "--cached" in cmd:
            diff_cached_calls.append(cmd)
        return orig_co(cmd, *args, **kwargs)

    monkeypatch.setattr(scg._proc, "check_output", _spy_co)
    scg._ensure_crc()
    with scg._gate_session(repo):
        scg._detect_signature(repo)
        smoke_paths = scg._smoke_staged_paths(repo)
    assert "src/a.c" in smoke_paths and "src/b.c" in smoke_paths
    assert len(diff_cached_calls) == 1

    # Shared ReceiptContext: _build_receipt_check + _unstaged_smoke_inputs + check_smoke share one git ls-files -s
    # and route through scg._proc.run under scg._hook_left.
    monkeypatch.setattr(scg, "_tree_module", lambda r, name: receipts if name == "receipts" else None)
    (repo / "build").mkdir()
    (repo / "build" / "kernel.exe").write_bytes(b"k")
    (repo / "build" / "tools").mkdir()
    (repo / "build" / "tools" / "BOOTX64.EFI").write_bytes(b"e")
    assert receipts.record_build(repo) == 0
    assert receipts.record_smoke(repo) == 0

    proc_run_cmds = []
    orig_run = scg._proc.run

    def _spy_run(cmd, *args, **kwargs):
        proc_run_cmds.append((cmd, kwargs.get("timeout")))
        return orig_run(cmd, *args, **kwargs)

    monkeypatch.setattr(scg._proc, "run", _spy_run)
    with scg._gate_session(repo):
        ok_b, _ = scg._build_receipt_check(repo)
        assert ok_b is True
        ctx = scg._gate_receipt_context(repo, receipts)
        assert scg._unstaged_smoke_inputs(repo, receipts, ctx=ctx) == []
        ok_s, _ = receipts.check_smoke(repo, ctx=ctx)
        assert ok_s is True
    ls_files_calls = [c for c, _t in proc_run_cmds if "ls-files" in c and "-s" in c]
    assert len(ls_files_calls) == 1
    assert all(t is not None and t > 0 for _c, t in proc_run_cmds)


# ---------------------------------------------------------------------------
# Item 3 + Plan Finding 6: post-commit smoke receipt hit + bounded fallback
# ---------------------------------------------------------------------------


def test_post_commit_smoketest_boot_reuses_receipt_and_bounds_stalled_lookup(tmp_path: Path, monkeypatch, capsys):
    repo = _init_git_repo(tmp_path)
    (repo / "build").mkdir()
    (repo / "build" / "kernel.exe").write_bytes(b"k")
    (repo / "build" / "tools").mkdir()
    (repo / "build" / "tools" / "BOOTX64.EFI").write_bytes(b"e")
    assert receipts.record_build(repo) == 0
    assert receipts.record_smoke(repo) == 0

    spec = importlib.util.spec_from_file_location("pcsb_s23", HOOKS / "post_commit_smoketest_boot.py")
    pcsb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pcsb)

    monkeypatch.setattr(pcsb, "_needs_smoke", lambda changed, root: True)
    monkeypatch.setattr(pcsb.scg, "_tree_module", lambda r, name: receipts if name == "receipts" else None)
    import contextlib
    monkeypatch.setattr(pcsb.pclock, "try_acquire", lambda: contextlib.nullcontext((True, None)))

    smoke_runs = []
    real_run_group = pcsb.pclock.run_with_group_timeout

    def _fake_smoke(argv, timeout_sec, env=None):
        if "--check-receipt" in argv:
            return real_run_group(argv, timeout_sec, env=env)
        smoke_runs.append(argv)
        return subprocess.CompletedProcess(argv, 0, "SMOKE TEST PASSED\nKVM acceleration enabled\n", "")

    monkeypatch.setattr(pcsb.pclock, "run_with_group_timeout", _fake_smoke)
    # Use a real subprocess lookup via --check-receipt (needs scripts/overnight/receipts.py in repo).
    (repo / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    shutil.copy2(OVERNIGHT / "receipts.py", repo / "scripts" / "overnight" / "receipts.py")
    shutil.copy2(OVERNIGHT / "verify_tier.py", repo / "scripts" / "overnight" / "verify_tier.py")
    _git(repo, "add", "scripts")
    _git(repo, "commit", "-qm", "add receipt scripts")
    assert receipts.record_build(repo) == 0
    assert receipts.record_smoke(repo) == 0

    # 1) Valid smoke receipt + clean worktree -> reuses receipt without running test-smoke.sh.
    assert pcsb._for_tree(str(repo)) == 0
    out1 = capsys.readouterr().out
    assert "SMOKE RECEIPT HIT" in out1 and smoke_runs == []

    # 2) Unstaged smoke input -> falls through to test-smoke.sh.
    (repo / "src" / "a.c").write_text("int a(void) { return 2; }\n", encoding="utf-8")
    assert pcsb._for_tree(str(repo)) == 0
    out2 = capsys.readouterr().out
    assert "SMOKE TEST PASSED" in out2 and len(smoke_runs) == 1
    (repo / "src" / "a.c").write_text("int a(void) { return 1; }\n", encoding="utf-8")

    # 3) Genuinely delayed lookup (real sleeping subprocess) is killed & reaped within budget,
    #    and fallback test-smoke.sh still runs promptly.
    monkeypatch.setattr(pcsb, "_RECEIPT_LOOKUP_CAP_SECS", 0.25)

    def _slow_lookup_then_smoke(argv, timeout_sec, env=None):
        if "--check-receipt" in argv:
            return real_run_group([sys.executable, "-c", "import time; time.sleep(5)"], timeout_sec, env=env)
        smoke_runs.append(argv)
        return subprocess.CompletedProcess(argv, 0, "SMOKE TEST PASSED\nKVM acceleration enabled\n", "")

    monkeypatch.setattr(pcsb.pclock, "run_with_group_timeout", _slow_lookup_then_smoke)
    t0 = time.monotonic()
    assert pcsb._for_tree(str(repo)) == 0
    elapsed = time.monotonic() - t0
    out3 = capsys.readouterr().out
    assert "SMOKE TEST PASSED" in out3 and len(smoke_runs) == 2 and elapsed < 2.0


# ---------------------------------------------------------------------------
# Item 4 + Plan Findings 1 & 5: kept-disk handoff, isolated retry, cancellation
# ---------------------------------------------------------------------------


def test_verify_tier_kept_disk_handoff_isolated_retry_and_lock_cancellation(tmp_path: Path):
    repo = _init_git_repo(tmp_path)
    plan = verify_tier.checks("product", ["src/a.c"], root=repo)
    labels = [c["label"] for c in plan]
    assert "build" in labels and "ci-parity" in labels
    # Base plan's ci-parity entry must NOT hardcode KEEP_DISK=1 (so isolated base_run rebuilds).
    parity_entry = next(c for c in plan if c["label"] == "ci-parity")
    assert "KEEP_DISK=1" not in parity_entry["argv"]

    # 1) Full build -> ci-parity plan passes KEEP_DISK=1 and holds .boot-conf.lock across both legs.
    seen: list[tuple[list[str], str | None, tuple[int, ...], bool]] = []

    def _fake_runner(argv, cwd, timeout, *, env=None, pass_fds=()):
        # Verify lock is actually held during build and ci-parity by probing nonblocking flock.
        probe_fd = os.open(str(cwd / ".boot-conf.lock"), os.O_CREAT | os.O_RDWR, 0o644)
        try:
            try:
                fcntl.flock(probe_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                lock_held = False
                fcntl.flock(probe_fd, fcntl.LOCK_UN)
            except BlockingIOError:
                lock_held = True
        finally:
            os.close(probe_fd)
        seen.append((list(argv), (env or {}).get("BOOT_CONF_LOCK_HELD"), tuple(pass_fds), lock_held))
        lbl = next(a for a in argv if a.startswith("verify-"))
        return subprocess.CompletedProcess(argv, 0, json.dumps({"label": lbl, "exit": 0, "state": "complete"}), "")

    build_entry = next(c for c in plan if c["label"] == "build")
    ok, _res = verify_tier.run_checks([build_entry, parity_entry], root=repo, runner=_fake_runner)
    assert ok is True and len(seen) == 2
    assert "KEEP_DISK=1" not in seen[0][0] and seen[0][1] == "1" and len(seen[0][2]) == 1 and seen[0][3] is True
    assert "KEEP_DISK=1" in seen[1][0] and seen[1][1] == "1" and len(seen[1][2]) == 1 and seen[1][3] is True

    # 2) Isolated ci-parity retry (like integrate.py base_run) does NOT inject KEEP_DISK=1.
    seen.clear()
    ok2, _res2 = verify_tier.run_checks([parity_entry], root=repo, runner=_fake_runner)
    assert ok2 is True and len(seen) == 1
    assert "KEEP_DISK=1" not in seen[0][0]

    # 3) Cancellation during _run_group with inherited lock fd stops & reaps the child before releasing lock.
    with verify_tier.boot_conf_lock(repo) as lock_fd:
        assert lock_fd is not None
        with pytest.raises(subprocess.TimeoutExpired):
            verify_tier._run_group(
                [sys.executable, "-c", "import time; time.sleep(30)"],
                cwd=repo,
                timeout=0.3,
                env={**os.environ, "BOOT_CONF_LOCK_HELD": "1"},
                pass_fds=(lock_fd,),
            )
    # After exit, child is reaped and lock is completely free.
    check_fd = os.open(str(repo / ".boot-conf.lock"), os.O_RDWR)
    try:
        fcntl.flock(check_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(check_fd, fcntl.LOCK_UN)
    finally:
        os.close(check_fd)


# ---------------------------------------------------------------------------
# Item 9 + Plan Findings 2, 3, 4: generated-only dirty receipts across all readers
# ---------------------------------------------------------------------------


def test_review_candidate_classifies_generated_only_dirt_and_rejects_manual_readme(tmp_path: Path, monkeypatch):
    repo = _init_git_repo(tmp_path)
    monkeypatch.chdir(repo)
    meta = tmp_path / "meta.json"

    # 1) Unstaged regenerated COUNT.md + docs/test-coverage/coverage.json + badge-only README.md -> generated_only_dirty=True.
    (repo / "COUNT.md").write_text("# Count\nLines: 200\n", encoding="utf-8")
    (repo / "docs" / "test-coverage" / "coverage.json").write_text('{"n": 2}\n', encoding="utf-8")
    (repo / "README.md").write_text(
        "# Impossible OS\n"
        "<!-- COUNT-BADGE:START -->\n![Lines](https://example.com/200)\n<!-- COUNT-BADGE:END -->\n"
        "<!-- project:lines -->200<!-- /project -->\n"
        "Real prose line.\n",
        encoding="utf-8",
    )
    _head, _idx, digest = review_candidate.launch(meta_out=str(meta))
    assert digest != review_pin.CLEAN_WORKTREE
    d = json.loads(meta.read_text(encoding="utf-8"))
    assert d["generated_only_dirty"] is True and d["dirty_overflow"] is False
    assert set(d["dirty_paths"]) == {"COUNT.md", "README.md", "docs/test-coverage/coverage.json"}

    # 2) Unstaged MANUAL edit to README.md (index unchanged!) -> generated_only_dirty=False.
    (repo / "README.md").write_text(
        "# Impossible OS\n"
        "<!-- COUNT-BADGE:START -->\n![Lines](https://example.com/200)\n<!-- COUNT-BADGE:END -->\n"
        "<!-- project:lines -->200<!-- /project -->\n"
        "HAND EDITED PROSE.\n",
        encoding="utf-8",
    )
    review_candidate.launch(meta_out=str(meta))
    d2 = json.loads(meta.read_text(encoding="utf-8"))
    assert d2["generated_only_dirty"] is False

    # 3) Staged change to COUNT.md -> generated_only_dirty=False (staged divergence from HEAD).
    _git(repo, "checkout", "--", "README.md")
    _git(repo, "add", "COUNT.md")
    review_candidate.launch(meta_out=str(meta))
    d3 = json.loads(meta.read_text(encoding="utf-8"))
    assert d3["generated_only_dirty"] is False


def test_worktree_is_clean_consistent_across_pin_spawn_gate_and_lane_bus():
    spec = importlib.util.spec_from_file_location("scg_s23_wt", HOOKS / "section_commit_gate.py")
    scg = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(scg)

    verified_gen = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["COUNT.md", "README.md", "docs/test-coverage/coverage.json"],
        "dirty_overflow": False,
        "generated_only_dirty": True,
    }
    pre_flag_pure = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["COUNT.md", "docs/test-coverage/coverage.md"],
        "dirty_overflow": False,
    }
    pre_flag_unverified_readme = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["README.md"],
        "dirty_overflow": False,
    }
    non_generated = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["src/a.c"],
        "dirty_overflow": False,
        "generated_only_dirty": True,
    }
    overflowed = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["COUNT.md"],
        "dirty_overflow": True,
        "generated_only_dirty": True,
    }
    explicit_false = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["COUNT.md"],
        "dirty_overflow": False,
        "generated_only_dirty": False,
    }
    malformed_flag = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["COUNT.md"],
        "dirty_overflow": False,
        "generated_only_dirty": "true",
    }
    arbitrary_cov = {
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["docs/test-coverage/notes.txt"],
        "dirty_overflow": False,
        "generated_only_dirty": True,
    }

    for rec, expected in (
        (verified_gen, True),
        (pre_flag_pure, True),
        (pre_flag_unverified_readme, False),
        (non_generated, False),
        (overflowed, False),
        (explicit_false, False),
        (malformed_flag, False),
        (arbitrary_cov, False),
    ):
        assert review_pin.worktree_is_clean(rec) is expected
        assert review_spawn._clean_candidate(review_pin, rec) is expected
        assert scg._worktree_is_clean(rec) is expected


def test_review_candidate_rejects_deleted_count_and_untracked_coverage_notes(tmp_path: Path, monkeypatch):
    repo = _init_git_repo(tmp_path)
    monkeypatch.chdir(repo)
    meta = tmp_path / "meta.json"

    # Arbitrary untracked file under docs/test-coverage/ must NOT be classified as generated-only.
    (repo / "docs" / "test-coverage" / "notes.txt").write_text("hand note\n", encoding="utf-8")
    review_candidate.launch(meta_out=str(meta))
    assert json.loads(meta.read_text(encoding="utf-8"))["generated_only_dirty"] is False
    (repo / "docs" / "test-coverage" / "notes.txt").unlink()

    # Deleting COUNT.md must NOT be classified as generated-only.
    (repo / "COUNT.md").unlink()
    review_candidate.launch(meta_out=str(meta))
    assert json.loads(meta.read_text(encoding="utf-8"))["generated_only_dirty"] is False


def test_makeflags_cc_override_changes_build_config_and_toolchain_cmds(tmp_path: Path, monkeypatch):
    repo = _init_git_repo(tmp_path)
    (repo / "Makefile").write_text("CC := clang-19\nAS := nasm\nLD := ld.lld-19\nFLAVOR ?= dev\n", encoding="utf-8")
    _git(repo, "add", "Makefile")
    _git(repo, "commit", "-qm", "makefile cc")

    # 1) Exported CC=clang-18 WITHOUT MAKEFLAGS=-e leaves CC := clang-19 in force.
    monkeypatch.delenv("MAKEFLAGS", raising=False)
    monkeypatch.setenv("CC", "clang-18")
    base_cfg = receipts.build_config(repo)
    base_key = receipts.build_input_key(repo)
    assert "effective_CC=clang-19" in (base_cfg or "")
    assert receipts._toolchain_cmds(repo)[0][0] == "clang-19"

    # 2) Exported CC=clang-18 WITH MAKEFLAGS=-e overrides CC := clang-19 -> clang-18.
    monkeypatch.setenv("MAKEFLAGS", "-e")
    e_cfg = receipts.build_config(repo)
    e_key = receipts.build_input_key(repo)
    assert e_cfg != base_cfg and "effective_CC=clang-18" in (e_cfg or "")
    assert e_key != base_key
    assert receipts._toolchain_cmds(repo)[0][0] == "clang-18"

    # 3) Command-line MAKEFLAGS override of CC and AS changes both config and toolchain probes.
    monkeypatch.delenv("CC", raising=False)
    monkeypatch.setenv("MAKEFLAGS", "-- CC=clang-18 AS=yasm")
    alt_cfg = receipts.build_config(repo)
    alt_key = receipts.build_input_key(repo)
    assert alt_cfg != base_cfg and "effective_CC=clang-18" in (alt_cfg or "") and "effective_AS=yasm" in (alt_cfg or "")
    assert alt_key != base_key
    cmds = receipts._toolchain_cmds(repo)
    assert cmds[0][0] == "clang-18" and cmds[1][0] == "yasm"

    # 4) External `$` reference in MAKEFLAGS (`KERNEL_TESTS=$(BUILD_MODE)`) fails closed so no
    #    target- or submake-dependent expansion can ever reuse a stale disk receipt.
    (repo / "Makefile").write_text(
        "CC := clang-19\nAS := nasm\nLD := ld.lld-19\nKERNEL_TESTS ?= on\n",
        encoding="utf-8",
    )
    _git(repo, "add", "Makefile")
    _git(repo, "commit", "-qm", "makefile recursive")
    monkeypatch.setenv("MAKEFLAGS", "-- KERNEL_TESTS=$(BUILD_MODE)")
    monkeypatch.setenv("BUILD_MODE", "on")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False
    monkeypatch.setenv("BUILD_MODE", "off")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False


def test_cancellation_with_descendant_keeps_lock_until_reaped(tmp_path: Path):
    """Production `verify_tier.run_checks` cancellation path: when a `build` check times out and
    cancels a supervisor whose descendant delays exit on SIGTERM, a background thread probing
    `.boot-conf.lock` must NOT acquire the lock until strictly after the descendant exits."""
    import threading
    import integrate

    repo = _init_git_repo(tmp_path)
    ready_file = tmp_path / "desc-ready"
    desc_exit_file = tmp_path / "desc-exit"
    desc_code = (
        "import pathlib, signal, time\n"
        "def _on_term(_sig, _frm):\n"
        "    time.sleep(0.35)\n"
        f"    pathlib.Path({str(desc_exit_file)!r}).write_text(f'{{time.monotonic():.6f}}')\n"
        "    raise SystemExit(0)\n"
        "signal.signal(signal.SIGTERM, _on_term)\n"
        f"pathlib.Path({str(ready_file)!r}).write_text('ready')\n"
        "while True:\n"
        "    time.sleep(0.05)\n"
    )
    supervisor_code = (
        "import os, subprocess, sys\n"
        "assert os.environ.get('BOOT_CONF_LOCK_HELD') == '1'\n"
        f"p = subprocess.Popen([sys.executable, '-c', {desc_code!r}])\n"
        "p.wait()\n"
    )

    acquired_at: list[float] = []
    blocked_seen: list[bool] = []
    stop_probe = threading.Event()

    def _probe_loop():
        # Wait until descendant is up (so run_checks definitely holds the lock).
        t0 = time.monotonic()
        while not ready_file.exists() and time.monotonic() - t0 < 5.0 and not stop_probe.is_set():
            time.sleep(0.005)
        pfd = os.open(str(repo / ".boot-conf.lock"), os.O_RDWR | os.O_CREAT, 0o644)
        try:
            while not stop_probe.is_set():
                try:
                    fcntl.flock(pfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    blocked_seen.append(True)
                    time.sleep(0.005)
                else:
                    acquired_at.append(time.monotonic())
                    fcntl.flock(pfd, fcntl.LOCK_UN)
                    return
        finally:
            os.close(pfd)

    t = threading.Thread(target=_probe_loop, daemon=True)
    t.start()
    try:
        # Cancel via budget expiry inside production verify_tier.run_checks (with a build+ci-parity
        # plan so handoff=True owns boot_conf_lock, passes BOOT_CONF_LOCK_HELD=1 + lock_fd into
        # _run_group, and calls _stop_group on TimeoutExpired before releasing the lock).
        ok, results = verify_tier.run_checks(
            [
                {"label": "build", "argv": [sys.executable, "-c", supervisor_code]},
                {"label": "ci-parity", "argv": [sys.executable, "-c", "pass"]},
            ],
            repo,
            budget=0.45,
        )
    finally:
        t.join(timeout=5.0)
        stop_probe.set()

    assert ok is False
    assert results and results[0]["label"] == "build" and results[0]["exit"] == 124
    assert blocked_seen, "competing probe never observed .boot-conf.lock contention"
    assert desc_exit_file.exists(), "delayed descendant never reached its SIGTERM exit marker"
    assert acquired_at, "competing probe never acquired .boot-conf.lock after teardown"
    desc_exited = float(desc_exit_file.read_text().strip())
    assert acquired_at[0] >= desc_exited, (
        f"lock acquired at {acquired_at[0]:.6f} BEFORE descendant exited at {desc_exited:.6f}"
    )


def test_generated_only_receipt_survives_full_worker_handoff_and_import(tmp_path: Path):
    """End-to-end worker handoff -> integrate-begin -> integrate-record -> integrate-import
    must preserve `generated_only_dirty: true` into main's manifest."""
    primary = _init_git_repo(tmp_path / "p")
    (primary / "scripts").mkdir()
    (primary / ".conclave").mkdir()
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    (primary / ".conclave" / "lanes.toml").write_text(
        'stale_secs = 180\ngenerated = ["COUNT.md", "README.md"]\n\n'
        '[lane.main]\nengine = "agy"\nmodel = "gemini-4-neon-medium"\nworktree = "."\n'
        'output = "commits"\npaths = []\nlimits = {}\nrole = "orchestrator"\n\n'
        '[lane.lane-1]\nengine = "agy"\nmodel = "gemini-4-neon-medium"\nworktree = "../worker"\n'
        'output = "commits"\npaths = []\nlimits = {}\nrole = "worker"\n',
        encoding="utf-8",
    )
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    (primary / "todo" / "02-kernel-core").mkdir(parents=True)
    (primary / todo).write_text("# T\n## 1. S\n- [ ] x\n", encoding="utf-8")
    _git(primary, "add", ".")
    _git(primary, "commit", "-qm", "setup")
    worker = tmp_path / "p" / "worker"
    _git(primary, "worktree", "add", "-b", "lane/lane-1", str(worker), "HEAD")
    state = tmp_path / "state"
    state.mkdir()

    def _bus(*args, cwd=None):
        env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "GIT_"))}
        env["XDG_STATE_HOME"] = str(state)
        env["IMPOSSIBLE_OS_PRIMARY_ROOT"] = str(primary)
        return subprocess.run(
            [sys.executable, str(SCRIPTS / "lane_bus.py"), "--repo-root", str(primary), *args],
            cwd=cwd or primary, env=env, capture_output=True, text=True, timeout=30,
        )

    assert _bus("claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    base = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 3; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "worker change")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()
    idx_tree = lane_bus._clean_index_name(worker, head)

    rev = worker / review_pin.REVIEWS_TAIL
    rev.mkdir(parents=True)

    def _mk(name, kind):
        p = rev / name
        body = "# Codex Adversarial Review\n\nHIGHEST: none\n" + (
            "COMPLETION: complete\n" if kind == "completion" else ""
        ) + "Turn completed (rc=0)\n"
        p.write_text(body, encoding="utf-8")
        (rev / f"{name}.done").write_text("0\n", encoding="utf-8")
        return {
            "ts": 1700000000, "kind": kind, "todo": todo, "section": 1,
            "jobId": f"j-imp-{name}", "head": base if kind == "plan" else head, "base": base,
            "prompt_sha256": "a" * 64, "rc": 0, "pass_checked": True, "highest": "none",
            "route": "codex-dispatch.sh", "done_file": True, "logFile": str(p),
            "index_tree": idx_tree, "worktree_sha256": "1" * 64,
            "dirty_paths": ["COUNT.md", "README.md"], "dirty_overflow": False,
            "generated_only_dirty": True,
        }

    rows = [_mk("p.out", "plan"), _mk("r.out", "round"), _mk("f.out", "performance"), _mk("c.out", "completion")]
    (rev / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")

    ho = _bus(
        "handoff", "lane-1", "--base", base, "--head", head,
        "--astra-receipts", ",".join(r["jobId"] for r in rows), "--summary", "gen-only import",
        cwd=worker,
    )
    assert ho.returncode == 0, ho.stderr + ho.stdout
    hid = next(iter(json.loads((state / "impossible-os" / "lanes" / "bus" / "handoffs.json").read_text())["handoffs"]))
    assert _bus("integrate-begin", hid).returncode == 0
    _git(primary, "cherry-pick", head)
    picked = _git(primary, "rev-parse", "HEAD").stdout.strip()
    assert _bus("integrate-record", hid, "--shas", picked).returncode == 0
    imp = _bus("integrate-import", hid)
    assert imp.returncode == 0, imp.stderr + imp.stdout

    main_rows = [
        json.loads(ln)
        for ln in (primary / review_pin.REVIEWS_TAIL / "manifest.jsonl").read_text(encoding="utf-8").splitlines()
        if ln.strip()
    ]
    imported_round = next(r for r in main_rows if r.get("jobId") == "j-imp-r.out")
    assert imported_round.get("generated_only_dirty") is True
    assert review_pin.worktree_is_clean(imported_round) is True


def test_integrate_check_env_preserves_boot_conf_lock_held_and_contended_lock_spends_budget(tmp_path: Path):
    import integrate as integ
    repo = _init_git_repo(tmp_path)
    # 1) check_env() alone uses `env -i` (strips BOOT_CONF_LOCK_HELD), while injecting
    #    `["env", "BOOT_CONF_LOCK_HELD=1"]` after prefix preserves it inside the child.
    probe = integ.check_env() + ["env", "BOOT_CONF_LOCK_HELD=1", "sh", "-c", 'printf "%s" "$BOOT_CONF_LOCK_HELD"']
    r = subprocess.run(probe, capture_output=True, text=True, check=True)
    assert r.stdout == "1"

    # 2) Contended .boot-conf.lock spending the entire budget refuses to launch build (exit 124).
    plan = verify_tier.checks("product", ["src/a.c"], root=repo)
    build_entry = next(c for c in plan if c["label"] == "build")
    parity_entry = next(c for c in plan if c["label"] == "ci-parity")
    launched = []

    def _never_runner(argv, cwd, timeout, **kw):
        launched.append(argv)
        return subprocess.CompletedProcess(argv, 0, "", "")

    lock_fd = os.open(str(repo / ".boot-conf.lock"), os.O_CREAT | os.O_RDWR, 0o644)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        ok, res = verify_tier.run_checks([build_entry, parity_entry], root=repo, runner=_never_runner, budget=0.2)
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)
    assert ok is False and res[-1]["exit"] == 124 and launched == []

    # 3) Expired discovery deadline fails immediately without waiting 60s.
    with pytest.raises(subprocess.TimeoutExpired):
        verify_tier.range_paths("HEAD~1..HEAD", root=repo, deadline=time.monotonic() - 1.0)


def test_post_commit_reserve_skips_lookup_when_low_and_real_delay_falls_back(tmp_path: Path, monkeypatch, capsys):
    repo = _init_git_repo(tmp_path)
    spec = importlib.util.spec_from_file_location("pcsb_s23_res", HOOKS / "post_commit_smoketest_boot.py")
    pcsb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pcsb)

    # When <= 45s remain (35s fallback reserve + 10s reap allowance), lookup budget is 0.0.
    monkeypatch.setenv("IMPOSSIBLE_POSTCOMMIT_DEADLINE", str(time.time() + 40.0))
    assert pcsb._receipt_lookup_budget() == 0.0

    # When 50s remain, lookup budget is bounded to 5s (leaving 35s reserve + 10s reap allowance).
    monkeypatch.setenv("IMPOSSIBLE_POSTCOMMIT_DEADLINE", str(time.time() + 50.0))
    b = pcsb._receipt_lookup_budget()
    assert 0.0 < b <= 5.5


def test_lane_bus_validate_astra_receipts_accepts_generated_only_and_rejects_unverified_readme(
    tmp_path: Path, monkeypatch,
):
    repo = _init_git_repo(tmp_path)
    (repo / ".conclave").mkdir()
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", repo / ".conclave" / "reviewers.toml")
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    (repo / "todo" / "02-kernel-core").mkdir(parents=True)
    (repo / todo).write_text("# T\n## 1. S\n- [ ] x\n", encoding="utf-8")
    _git(repo, "add", ".")
    _git(repo, "commit", "-qm", "base")
    base = _git(repo, "rev-parse", "HEAD").stdout.strip()
    (repo / "src" / "a.c").write_text("int a(void) { return 2; }\n", encoding="utf-8")
    _git(repo, "add", "src/a.c")
    _git(repo, "commit", "-qm", "work")
    head = _git(repo, "rev-parse", "HEAD").stdout.strip()
    idx_tree = lane_bus._clean_index_name(repo, head)

    rev = repo / review_pin.REVIEWS_TAIL
    rev.mkdir(parents=True)

    def _mk(name, kind, extra=None):
        p = rev / name
        body = "# Codex Adversarial Review\n\nHIGHEST: none\n" + (
            "COMPLETION: complete\n" if kind == "completion" else ""
        ) + "Turn completed (rc=0)\n"
        p.write_text(body, encoding="utf-8")
        (rev / f"{name}.done").write_text("0\n", encoding="utf-8")
        row = {
            "ts": 1700000000, "kind": kind, "todo": todo, "section": 1,
            "jobId": f"j-{name}", "head": base if kind == "plan" else head, "base": base,
            "prompt_sha256": "a" * 64, "rc": 0, "pass_checked": True, "highest": "none",
            "route": "codex-dispatch.sh", "done_file": True, "logFile": str(p),
            "index_tree": idx_tree, "worktree_sha256": "1" * 64,
            "dirty_paths": ["COUNT.md", "README.md"], "dirty_overflow": False,
            "generated_only_dirty": True,
        }
        if extra:
            row.update(extra)
        return row

    rows = [_mk("p.out", "plan"), _mk("r.out", "round"), _mk("f.out", "performance"), _mk("c.out", "completion")]
    (rev / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")
    monkeypatch.setattr(review_pin, "REPO", repo)
    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)

    # 1) Verified generated_only_dirty=True with matching index_tree passes handoff validation.
    ids, carried, ok_carry, _, _ = lane_bus._validate_astra_receipts(
        repo, todo, 1, base, head, [r["jobId"] for r in rows],
    )
    assert ok_carry is True and len(carried) == 4

    # 2) Mismatched index_tree still fails even with generated_only_dirty=True.
    bad_idx = [dict(r, index_tree="staged-" + ("0" * 64)) if r["kind"] == "round" else r for r in rows]
    (rev / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in bad_idx) + "\n", encoding="utf-8")
    with pytest.raises(lane_bus.BusError, match="index_tree"):
        lane_bus._validate_astra_receipts(repo, todo, 1, base, head, [r["jobId"] for r in rows])

    # 3) Pre-flag historical receipt naming unverified README.md (no generated_only_dirty key) is refused.
    unverified = []
    for r in rows:
        nr = dict(r)
        nr.pop("generated_only_dirty", None)
        unverified.append(nr)
    (rev / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in unverified) + "\n", encoding="utf-8")
    with pytest.raises(lane_bus.BusError, match="uncommitted changes"):
        lane_bus._validate_astra_receipts(repo, todo, 1, base, head, [r["jobId"] for r in rows])


def test_makeflags_dash_e_env_override_changes_build_input_key_and_misses_receipt(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Under `MAKEFLAGS=-e`, overriding a `:=`-assigned Makefile variable (like `KERNEL_UBSAN_CHECKS`)
    via the environment changes effective `CFLAGS` and `build_input_key`, so a receipt recorded for
    one sanitizer configuration misses for the other."""
    repo = _init_git_repo(tmp_path)
    (repo / "Makefile").write_text(
        "CC := clang-19\n"
        "AS := nasm\n"
        "LD := ld.lld-19\n"
        "KERNEL_UBSAN ?= on\n"
        "KERNEL_UBSAN_CHECKS := shift\n"
        "CFLAGS := -O2\n"
        "override CFLAGS += -fsanitize=$(KERNEL_UBSAN_CHECKS)\n"
        "all:\n\t@:\n",
        encoding="utf-8",
    )
    (repo / "build").mkdir()
    (repo / "build" / "os.img").write_bytes(b"img")
    _git(repo, "add", "Makefile")
    _git(repo, "commit", "-qm", "makefile with := ubsan checks")

    monkeypatch.setenv("MAKEFLAGS", "-e")
    monkeypatch.setenv("KERNEL_UBSAN_CHECKS", "shift")
    k_shift = receipts.build_input_key(repo)
    assert k_shift is not None
    assert receipts.record_build(repo) == 0
    assert receipts.check_build(repo)[0] is True

    monkeypatch.setenv("KERNEL_UBSAN_CHECKS", "bounds")
    k_bounds = receipts.build_input_key(repo)
    assert k_bounds is not None
    assert k_bounds != k_shift
    assert receipts.check_build(repo)[0] is False


def test_historical_reconciliation_requires_base_and_scopes_to_historical_endpoint(tmp_path: Path):
    """`REVIEW_HISTORICAL_RECONCILE=C..R` refuses to guess `C^1` when no base is supplied or recorded,
    and when `REVIEW_BASE=B` is supplied it scopes covered paths and prompt to `B..R` (excluding
    later commits after `R` up to `HEAD`)."""
    repo = _init_git_repo(tmp_path)
    todo_rel = "todo/00-infrastructure/TODO-11-lanes-and-integration.md"
    (repo / "todo" / "00-infrastructure").mkdir(parents=True)
    (repo / todo_rel).write_text("# TODO\n## 19. Test\n- [ ] item\n", encoding="utf-8")
    (repo / "README.md").write_text("intro\n", encoding="utf-8")
    (repo / "a.txt").write_text("base\n", encoding="utf-8")
    _git(repo, "add", ".")
    _git(repo, "commit", "-qm", "section base")
    base_oid = _git(repo, "rev-parse", "HEAD").stdout.strip()

    (repo / "a.txt").write_text("completion\n", encoding="utf-8")
    _git(repo, "commit", "-qam", "completion commit")
    comp_oid = _git(repo, "rev-parse", "HEAD").stdout.strip()

    (repo / "a.txt").write_text("repaired\n", encoding="utf-8")
    _git(repo, "commit", "-qam", "repair commit")
    repair_oid = _git(repo, "rev-parse", "HEAD").stdout.strip()

    # Later unrelated commit after the historical endpoint (touches src/kernel/ to verify path scoping).
    (repo / "src" / "kernel").mkdir(parents=True)
    (repo / "src" / "kernel" / "unrelated.c").write_text("int x;\n", encoding="utf-8")
    _git(repo, "add", "src/kernel/unrelated.c")
    _git(repo, "commit", "-qm", "later unrelated kernel commit")
    head_oid = _git(repo, "rev-parse", "HEAD").stdout.strip()

    # Copy minimal scripts/ + .conclave/ needed by codex-dispatch.sh into the temp repo.
    shutil.copytree(REPO / "scripts" / "lib", repo / "scripts" / "lib")
    for rel in (
        "scripts/codex-dispatch.sh",
        "scripts/bounded_run.py",
        "scripts/mechanics.py",
        "scripts/todo_fence.py",
        "scripts/review_pin.py",
        "scripts/review_candidate.py",
        "scripts/review_scope.py",
        "scripts/review_gates.py",
        "scripts/review_spawn.py",
        "scripts/overnight/verify_tier.py",
        "scripts/overnight/review_result.py",
        "scripts/overnight/manifest-line.py",
        "scripts/overnight/review_runtime_limit.py",
        "scripts/overnight/review_warden.py",
        ".conclave/reviewers.toml",
    ):
        dst = repo / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / rel, dst)

    # Legacy completion receipt with unverified README.md (no generated_only_dirty key).
    rev = repo / ".claude" / "overnight" / "reviews"
    rev.mkdir(parents=True)
    legacy_log = rev / "legacy-comp.out"
    legacy_log.write_text("# Codex Adversarial Review\n\nHIGHEST: none\nCOMPLETION: gaps\n", encoding="utf-8")
    (rev / "legacy-comp.out.done").write_text("0\n", encoding="utf-8")
    (rev / "manifest.jsonl").write_text(json.dumps({
        "ts": 1700000000, "kind": "completion", "todo": todo_rel, "section": 19,
        "jobId": "legacy-1", "head": comp_oid, "base": base_oid,
        "prompt_sha256": "a" * 64, "rc": 0, "pass_checked": True, "highest": "none",
        "route": "codex-dispatch.sh", "done_file": True, "logFile": str(legacy_log),
        "index_tree": lane_bus._clean_index_name(repo, comp_oid),
        "worktree_sha256": "1" * 64,
        "dirty_paths": ["README.md"], "dirty_overflow": False,
    }) + "\n", encoding="utf-8")

    # Stub companion (.mjs) at the vendored path that captures the assembled prompt and emits a clean review.
    captured_prompt = tmp_path / "captured-prompt.txt"
    stub = repo / "tools" / "vendor" / "codex-companion" / "scripts" / "codex-companion.mjs"
    stub.parent.mkdir(parents=True, exist_ok=True)
    stub.write_text(
        "import fs from 'node:fs';\n"
        f"fs.writeFileSync({str(captured_prompt)!r}, process.argv.slice(2).join('\\n'));\n"
        "process.stdout.write('# Codex Adversarial Review\\n\\n"
        "LENS plan-delivery: clean\\n"
        "LENS record: clean\\n"
        "LENS repair-adversarial: clean\\n"
        "LENS repair-integration: clean\\n"
        "HIGHEST: none\\nCOMPLETION: complete\\n');\n",
        encoding="utf-8",
    )

    prompt = f"[review-kind: reconciliation] {todo_rel} section 19\n\nReconcile historical repair."
    # Ignore Python bytecode in the temp repo (as the real repo's .gitignore does) so
    # running scripts/ inside the temp repo does not dirty its working tree.
    (repo / ".gitignore").write_text("__pycache__/\n*.pyc\n", encoding="utf-8")
    env_base = os.environ.copy()
    env_base.pop("REVIEW_BASE", None)
    env_base["PYTHONDONTWRITEBYTECODE"] = "1"
    env_base["REVIEW_HISTORICAL_RECONCILE"] = f"{comp_oid}..{repair_oid}"

    # 1) Without REVIEW_BASE (and no plan receipt), must BLOCK rather than guessing comp_oid^1.
    r_no_base = subprocess.run(
        ["bash", str(repo / "scripts/codex-dispatch.sh"), prompt],
        cwd=repo, env=env_base, capture_output=True, text=True, timeout=30,
    )
    assert r_no_base.returncode == 2
    assert "requires REVIEW_BASE" in r_no_base.stderr

    # 2) With explicit REVIEW_BASE=base_oid, admits and scopes to base_oid..repair_oid.
    env_ok = dict(env_base, REVIEW_BASE=base_oid)
    r_ok = subprocess.run(
        ["bash", str(repo / "scripts/codex-dispatch.sh"), prompt],
        cwd=repo, env=env_ok, capture_output=True, text=True, timeout=30,
    )
    assert r_ok.returncode == 0, f"stderr={r_ok.stderr}\nstdout={r_ok.stdout}"
    body = captured_prompt.read_text(encoding="utf-8")
    assert f"git diff {base_oid} {repair_oid}" in body
    assert f"git diff {comp_oid} {repair_oid}" in body
    assert f"git diff {base_oid} HEAD" not in body
    assert f"git diff --cached {repair_oid}" not in body
    # Confirm later unrelated src/kernel/ commit did NOT promote section_deep to true
    # AND the receipt + repair_base bind strictly to repair_oid (never the later head_oid).
    manifest_rows = [json.loads(line) for line in (rev / "manifest.jsonl").read_text().splitlines() if line.strip()]
    recon_rows = [r for r in manifest_rows if r.get("kind") == "reconciliation"]
    assert recon_rows
    rec = recon_rows[-1]
    assert rec.get("deep") is False
    assert rec.get("head") == repair_oid
    assert rec.get("head") != head_oid
    assert rec.get("index_tree") == lane_bus._clean_index_name(repo, repair_oid)
    assert rec.get("worktree_sha256") == review_pin.CLEAN_WORKTREE
    assert review_pin.repair_base(str(rev / "manifest.jsonl"), todo_rel, 19) == repair_oid

    # 3) Ordinary completion pass on a dirty tree with inherited HIST_RECON_END in the environment
    # must ignore the inherited variable and record HEAD + dirty worktree (never the earlier commit).
    (repo / "a.txt").write_text("dirty-edit\n", encoding="utf-8")
    env_ordinary = os.environ.copy()
    env_ordinary.pop("REVIEW_HISTORICAL_RECONCILE", None)
    env_ordinary["PYTHONDONTWRITEBYTECODE"] = "1"
    env_ordinary["REVIEW_BASE"] = base_oid
    env_ordinary["HIST_RECON_END"] = comp_oid
    comp_prompt = f"[review-kind: completion] {todo_rel} section 19\n\nOrdinary completion."
    stub.write_text(
        "import fs from 'node:fs';\n"
        f"fs.writeFileSync({str(captured_prompt)!r}, process.argv.slice(2).join('\\n'));\n"
        "process.stdout.write('# Codex Adversarial Review\\n\\n"
        "LENS plan-delivery: clean\\n"
        "LENS record: clean\\n"
        "LENS integration: clean\\n"
        "LENS adversarial: clean\\n"
        "LENS source-defect: clean\\n"
        "LENS consistency: clean\\n"
        "LENS quality: clean\\n"
        "LENS test-coverage: clean\\n"
        "HIGHEST: none\\nCOMPLETION: complete\\n');\n",
        encoding="utf-8",
    )
    r_ord = subprocess.run(
        ["bash", str(repo / "scripts/codex-dispatch.sh"), comp_prompt],
        cwd=repo, env=env_ordinary, capture_output=True, text=True, timeout=30,
    )
    assert r_ord.returncode == 0, f"stderr={r_ord.stderr}\nstdout={r_ord.stdout}"
    manifest_rows2 = [json.loads(line) for line in (rev / "manifest.jsonl").read_text().splitlines() if line.strip()]
    ord_rec = [r for r in manifest_rows2 if r.get("kind") == "completion"][-1]
    assert ord_rec["head"] == head_oid
    assert ord_rec["head"] != comp_oid
    assert ord_rec["worktree_sha256"] != review_pin.CLEAN_WORKTREE
    # Confirm every transcript in rev/ has a published .done file (no stranded completion).
    for out_file in rev.glob("*.out"):
        assert (rev / f"{out_file.name}.done").is_file()


def test_target_dependent_make_flag_and_empty_tool_overrides(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """(1) Target-dependent automatic-variable expressions in external flags (e.g. `USER_CFLAGS`
    with `$(if $(filter %.exe,$@),-O0)` under `MAKEFLAGS=-e`) must change `build_input_key` and
    miss an earlier receipt.
    (2) Explicitly empty `CC=""`, `AS=""`, or `LD=""` under `MAKEFLAGS=-e` must fail closed
    (`build_input_key` and `toolchain_key` return None; `check_build` misses)."""
    repo = _init_git_repo(tmp_path)
    (repo / "Makefile").write_text(
        "CC := clang-19\n"
        "AS := nasm\n"
        "LD := ld.lld-19\n"
        "USER_CFLAGS := -O2\n"
        "build/hello.exe:\n\t@echo $(CC) $(USER_CFLAGS) $@\n",
        encoding="utf-8",
    )
    (repo / "build").mkdir()
    (repo / "build" / "os.img").write_bytes(b"img")
    _git(repo, "add", "Makefile")
    _git(repo, "commit", "-qm", "makefile with USER_CFLAGS and tools")

    monkeypatch.setenv("MAKEFLAGS", "-e")
    monkeypatch.setenv("USER_CFLAGS", "-O2")
    k_plain = receipts.build_input_key(repo)
    assert k_plain is not None
    assert receipts.record_build(repo) == 0
    assert receipts.check_build(repo)[0] is True

    # Target-dependent Make function / automatic-variable expression fails closed (even with indirect EXE_OPT).
    monkeypatch.setenv("USER_CFLAGS", "-O2 $(if $(filter %.exe,$@),$(EXE_OPT))")
    monkeypatch.setenv("EXE_OPT", "-O0")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False
    monkeypatch.setenv("EXE_OPT", "-O3")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False

    # Any external `$` reference (including simple `$(EXE_OPT)`, `$(QUIET)`, `$(MAKELEVEL)`,
    # `$(VERSION_MAJOR)`, or `$(OUTDIR)` overridden by a recursive submake) fails closed.
    monkeypatch.setenv("USER_CFLAGS", "-O2 $(EXE_OPT)")
    monkeypatch.setenv("EXE_OPT", "-O0")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False
    monkeypatch.setenv("EXE_OPT", "-O3")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False

    monkeypatch.setenv("USER_CFLAGS", "-O2 $(QUIET)")
    monkeypatch.setenv("QUIET", "$(if $(filter userland,$(MAKECMDGOALS)),$(EXE_OPT))")
    monkeypatch.setenv("EXE_OPT", "-O0")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False
    monkeypatch.delenv("QUIET", raising=False)

    monkeypatch.setenv("QUIET", "0")
    monkeypatch.setenv("USER_CFLAGS", "-DBOOT_INFO_VERSION=$(MAKELEVEL)$(QUIET)")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False
    monkeypatch.setenv("USER_CFLAGS", "-DBOOT_INFO_VERSION=$(QUIET)$(MAKELEVEL)")
    assert receipts.build_input_key(repo) is None
    assert receipts.check_build(repo)[0] is False
    monkeypatch.delenv("QUIET", raising=False)
    monkeypatch.setenv("USER_CFLAGS", "-O2")

    # Real-Makefile submake collisions: VERSION_MAJOR (Makefile-only), exported OUTDIR=""
    # (overridden to build/tools in the UEFI submake at Makefile:601), MAKEFLAGS `+=` / `?=`
    # assignments with `$$(MAKELEVEL)`, and literal `OBJCOPY=llvm-objcopy-19` (matches parent
    # default while overriding UEFI submake's GNU `objcopy`) all fail closed or change the key.
    monkeypatch.setenv("EXTRA_CFLAGS", "-DBOOT_INFO_VERSION=$(VERSION_MAJOR)126")
    assert receipts.build_input_key(REPO) is None
    monkeypatch.setenv("EXTRA_CFLAGS", "-DBOOT_INFO_VERSION=261$(VERSION_MAJOR)")
    assert receipts.build_config(REPO) is None
    monkeypatch.setenv("OUTDIR", "")
    monkeypatch.setenv("EXTRA_CFLAGS", '-DBOOT_INFO_VERSION=sizeof("$(OUTDIR)") -DOTHER=sizeof("")')
    assert receipts.build_config(REPO) is None
    monkeypatch.setenv("EXTRA_CFLAGS", '-DBOOT_INFO_VERSION=sizeof("") -DOTHER=sizeof("$(OUTDIR)")')
    assert receipts.build_config(REPO) is None
    monkeypatch.delenv("OUTDIR", raising=False)
    monkeypatch.delenv("EXTRA_CFLAGS", raising=False)
    for mf_val in (
        "-- EXTRA_CFLAGS+=-DBOOT_INFO_VERSION=26+$$(MAKELEVEL)*0+0",
        "-- EXTRA_CFLAGS+=-DBOOT_INFO_VERSION=26+0*0+$$(MAKELEVEL)",
        "-- EXTRA_CFLAGS?=-DBOOT_INFO_VERSION=26+$$(MAKELEVEL)*0+0",
        "-- EXTRA_CFLAGS?=-DBOOT_INFO_VERSION=26+0*0+$$(MAKELEVEL)",
    ):
        monkeypatch.setenv("MAKEFLAGS", mf_val)
        assert receipts.build_config(REPO) is None, f"MAKEFLAGS={mf_val!r} did not fail closed"
    # Literal OBJCOPY override matching parent Makefile's default (`llvm-objcopy-19`) still
    # overrides `src/boot/uefi/Makefile` (`OBJCOPY := objcopy`), across space-separated MAKEFLAGS,
    # tab-separated MAKEFLAGS (`--\tOBJCOPY=...`), `-e`, and abbreviated `--env`.
    monkeypatch.delenv("MAKEFLAGS", raising=False)
    monkeypatch.delenv("OBJCOPY", raising=False)
    default_repo_key = receipts.build_input_key(REPO)
    assert default_repo_key is not None
    monkeypatch.setenv("MAKEFLAGS", "--\tOBJCOPY=llvm-objcopy-19")
    tab_repo_key = receipts.build_input_key(REPO)
    assert tab_repo_key is not None and tab_repo_key != default_repo_key
    monkeypatch.setenv("MAKEFLAGS", "--env")
    monkeypatch.setenv("OBJCOPY", "llvm-objcopy-19")
    abbrev_env_key = receipts.build_input_key(REPO)
    assert abbrev_env_key is not None and abbrev_env_key != default_repo_key
    monkeypatch.setenv("MAKEFLAGS", "-e")
    env_override_repo_cfg = receipts.build_config(REPO)
    assert env_override_repo_cfg is not None
    monkeypatch.delenv("MAKEFLAGS", raising=False)
    monkeypatch.delenv("OBJCOPY", raising=False)
    default_repo_cfg = receipts.build_config(REPO)
    assert env_override_repo_cfg != default_repo_cfg
    monkeypatch.setenv("MAKEFLAGS", "-- OBJCOPY=llvm-objcopy-19")
    assert receipts.build_config(REPO) != default_repo_cfg
    # Submake-only assigned variable (`CFLAGS_STAMP` in `src/boot/uefi/Makefile`): exported
    # `CFLAGS_STAMP=Makefile/flags.stamp` must produce a different key with `-e` / `--env` than without.
    monkeypatch.delenv("MAKEFLAGS", raising=False)
    monkeypatch.setenv("CFLAGS_STAMP", "Makefile/flags.stamp")
    no_e_stamp_key = receipts.build_input_key(REPO)
    monkeypatch.setenv("MAKEFLAGS", "-e")
    with_e_stamp_key = receipts.build_input_key(REPO)
    assert no_e_stamp_key is not None and with_e_stamp_key is not None
    assert with_e_stamp_key != no_e_stamp_key
    monkeypatch.setenv("MAKEFLAGS", "--env")
    with_abbrev_cfg = receipts.build_config(REPO)
    monkeypatch.delenv("MAKEFLAGS", raising=False)
    assert with_abbrev_cfg != receipts.build_config(REPO)
    # Attempting to shadow the controlled probe via command-line MAKEFLAGS must fail closed.
    for probe_shadow in ("-- __RECEIPT_ENV_PROBE=1", "-e -- __RECEIPT_ENV_PROBE=1"):
        monkeypatch.setenv("MAKEFLAGS", probe_shadow)
        assert receipts.build_input_key(REPO) is None, f"MAKEFLAGS={probe_shadow!r} did not fail closed"
        assert receipts.toolchain_key(REPO) is None, f"MAKEFLAGS={probe_shadow!r} did not fail closed in toolchain_key"
    monkeypatch.delenv("CFLAGS_STAMP", raising=False)
    monkeypatch.setenv("MAKEFLAGS", "-e")

    # Restore USER_CFLAGS and verify explicitly empty CC, AS, LD each fail closed.
    monkeypatch.setenv("USER_CFLAGS", "-O2")
    for tool in ("CC", "AS", "LD"):
        with monkeypatch.context() as mp:
            mp.setenv(tool, "")
            assert receipts.build_input_key(repo) is None, f"{tool}='' did not fail closed in build_input_key"
            assert receipts.toolchain_key(repo) is None, f"{tool}='' did not fail closed in toolchain_key"
            assert receipts.check_build(repo)[0] is False, f"{tool}='' did not miss check_build"


def test_integrate_cycle_check_cancellation_keeps_lock_until_descendant_reaped(tmp_path: Path):
    """Production `integrate.Cycle._check` cancellation path: Cycle._check owns `lock_stack` /
    `boot_conf_lock` and invokes `verify_tier.run_checks(..., lock_fd=lock_fd)` one leg at a time.
    Expiring its deadline during an active `build` leg with a delayed descendant must keep
    `.boot-conf.lock` unavailable strictly until after the descendant exits."""
    import threading
    import integrate

    repo = _init_git_repo(tmp_path)
    state_dir = tmp_path / "state"
    state_dir.mkdir()
    ready_file = tmp_path / "int-desc-ready"
    desc_exit_file = tmp_path / "int-desc-exit"
    desc_code = (
        "import pathlib, signal, time\n"
        "def _on_term(_sig, _frm):\n"
        "    time.sleep(0.35)\n"
        f"    pathlib.Path({str(desc_exit_file)!r}).write_text(f'{{time.monotonic():.6f}}')\n"
        "    raise SystemExit(0)\n"
        "signal.signal(signal.SIGTERM, _on_term)\n"
        f"pathlib.Path({str(ready_file)!r}).write_text('ready')\n"
        "while True:\n"
        "    time.sleep(0.05)\n"
    )
    supervisor_code = (
        "import os, subprocess, sys\n"
        "assert os.environ.get('BOOT_CONF_LOCK_HELD') == '1'\n"
        f"p = subprocess.Popen([sys.executable, '-c', {desc_code!r}])\n"
        "p.wait()\n"
    )

    acquired_at: list[float] = []
    blocked_seen: list[bool] = []
    stop_probe = threading.Event()

    def _probe_loop():
        t0 = time.monotonic()
        while not ready_file.exists() and time.monotonic() - t0 < 5.0 and not stop_probe.is_set():
            time.sleep(0.005)
        pfd = os.open(str(repo / ".boot-conf.lock"), os.O_RDWR | os.O_CREAT, 0o644)
        try:
            while not stop_probe.is_set():
                try:
                    fcntl.flock(pfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    blocked_seen.append(True)
                    time.sleep(0.005)
                else:
                    acquired_at.append(time.monotonic())
                    fcntl.flock(pfd, fcntl.LOCK_UN)
                    return
        finally:
            os.close(pfd)

    cycle = integrate.Cycle.__new__(integrate.Cycle)
    cycle.wt = repo
    cycle.state = state_dir
    cycle.sandbox = []
    cycle.runner = verify_tier._run_group

    t = threading.Thread(target=_probe_loop, daemon=True)
    t.start()
    try:
        res = cycle._check(
            [],
            plan_paths=[],
            plan=[
                {"label": "build", "argv": [sys.executable, "-c", supervisor_code]},
                {"label": "ci-parity", "argv": [sys.executable, "-c", "pass"]},
            ],
            assembled=True,
            deadline=time.monotonic() + 0.45,
        )
    finally:
        t.join(timeout=5.0)
        stop_probe.set()

    assert res["status"] == "inconclusive"
    assert res["label"] == "build"
    assert blocked_seen, "competing probe never observed Cycle._check .boot-conf.lock contention"
    assert desc_exit_file.exists(), "delayed descendant under Cycle._check never reached SIGTERM exit"
    assert acquired_at, "competing probe never acquired .boot-conf.lock after Cycle._check teardown"
    desc_exited = float(desc_exit_file.read_text().strip())
    assert acquired_at[0] >= desc_exited, (
        f"Cycle._check released lock at {acquired_at[0]:.6f} BEFORE descendant exited at {desc_exited:.6f}"
    )


def test_integrate_cycle_check_allows_lock_files_across_build_to_parity(tmp_path: Path):
    """Real-Git `Cycle._check` handoff: creating `.boot-conf.lock` and `.build.lock` (ignored by
    `.gitignore`) during `build` must NOT trigger `tree_dirty`, so `Cycle._check` reaches `ci-parity`
    with `KEEP_DISK=1` and returns `green`."""
    import integrate

    repo = _init_git_repo(tmp_path)
    (repo / ".gitignore").write_text(
        ".boot-conf.lock\n.build.lock\n.build_number\nbuild/\n"
        ".claude/state/*\n!.claude/state/.keep\n"
        "include/build_info.h\nsrc/boot/uefi/*.o\nsrc/boot/uefi/*.d\nsrc/boot/uefi/.uefi-cflags.stamp\n",
        encoding="utf-8",
    )
    (repo / ".claude" / "state").mkdir(parents=True, exist_ok=True)
    (repo / ".claude" / "state" / ".keep").write_text("", encoding="utf-8")
    _git(repo, "add", ".gitignore", ".claude/state/.keep")
    _git(repo, "commit", "-qm", "add gitignore")

    state_dir = tmp_path / "state"
    state_dir.mkdir()
    parity_seen_file = tmp_path / "parity-seen.txt"

    build_code = (
        "import json, os, pathlib\n"
        "assert os.environ.get('BOOT_CONF_LOCK_HELD') == '1'\n"
        "pathlib.Path('.build.lock').write_text('1')\n"
        "pathlib.Path('.build_number').write_text('42')\n"
        "pathlib.Path('include').mkdir(exist_ok=True)\n"
        "pathlib.Path('include/build_info.h').write_text('#define BUILD_NUM 42\\n')\n"
        "pathlib.Path('src/boot/uefi').mkdir(parents=True, exist_ok=True)\n"
        "pathlib.Path('src/boot/uefi/bootx64.o').write_bytes(b'obj')\n"
        "pathlib.Path('src/boot/uefi/bootx64.d').write_text('bootx64.o: bootx64.c\\n')\n"
        "pathlib.Path('src/boot/uefi/.uefi-cflags.stamp').write_text('flags\\n')\n"
        "print(json.dumps({'exit': 0, 'label': 'verify-build', 'state': 'complete'}))\n"
    )
    parity_code = (
        "import contextlib, io, json, os, pathlib, sys\n"
        f"sys.path.insert(0, {str(REPO / 'scripts' / 'overnight')!r})\n"
        "import receipts\n"
        "assert os.environ.get('BOOT_CONF_LOCK_HELD') == '1'\n"
        "with contextlib.redirect_stdout(io.StringIO()):\n"
        "    assert receipts.record_suite(pathlib.Path('.'), 'ci-parity', 'PASS') == 0\n"
        f"pathlib.Path({str(parity_seen_file)!r}).write_text(os.environ.get('KEEP_DISK', '') + ':' + ' '.join(sys.argv[1:]))\n"
        "print(json.dumps({'exit': 0, 'label': 'verify-ci-parity', 'state': 'complete'}))\n"
    )

    cycle = integrate.Cycle.__new__(integrate.Cycle)
    cycle.wt = repo
    cycle.state = state_dir
    cycle.sandbox = []
    cycle.runner = verify_tier._run_group

    res = cycle._check(
        [],
        plan_paths=[],
        plan=[
            {"label": "build", "argv": [sys.executable, "-c", build_code]},
            {"label": "ci-parity", "argv": [sys.executable, "-c", parity_code, "bash", "scripts/test-ci-parity.sh"]},
        ],
        assembled=True,
        deadline=time.monotonic() + 30.0,
    )
    assert res["status"] == "green", f"expected green handoff, got {res}"
    assert parity_seen_file.exists()
    assert "KEEP_DISK=1" in parity_seen_file.read_text()
    assert (repo / ".claude" / "state" / "suite-receipts.json").is_file()
    assert integrate.check_output(".boot-conf.lock") is True
    assert integrate.check_output(".build.lock") is True
    assert integrate.check_output(".claude/state/suite-receipts.json") is True
    assert integrate.check_output("include/build_info.h") is True
    assert integrate.check_output("src/boot/uefi/bootx64.o") is True
    assert integrate.check_output("src/boot/uefi/.uefi-cflags.stamp") is True
    assert integrate.check_output("src/boot/uefi/stray.c") is False
    assert integrate.check_output("src/.boot-conf.lock") is False


def test_standalone_sigterm_stops_check_group_and_holds_lock_until_reaped(tmp_path: Path):
    """Sending real SIGTERM to a standalone process running `verify_tier.run_checks` must unwind
    through `_run_group`'s group teardown, killing and reaping the delayed descendant before
    `.boot-conf.lock` is released."""
    import signal
    import threading

    repo = _init_git_repo(tmp_path)
    ready_file = tmp_path / "sigterm-desc-ready"
    desc_exit_file = tmp_path / "sigterm-desc-exit"
    desc_code = (
        "import pathlib, signal, time\n"
        "def _on_term(_sig, _frm):\n"
        "    time.sleep(0.35)\n"
        f"    pathlib.Path({str(desc_exit_file)!r}).write_text(f'{{time.monotonic():.6f}}')\n"
        "    raise SystemExit(0)\n"
        "signal.signal(signal.SIGTERM, _on_term)\n"
        f"pathlib.Path({str(ready_file)!r}).write_text('ready')\n"
        "while True:\n"
        "    time.sleep(0.05)\n"
    )
    supervisor_code = (
        "import os, subprocess, sys\n"
        "assert os.environ.get('BOOT_CONF_LOCK_HELD') == '1'\n"
        f"p = subprocess.Popen([sys.executable, '-c', {desc_code!r}])\n"
        "p.wait()\n"
    )
    driver_code = (
        "import pathlib, sys\n"
        f"sys.path.insert(0, {str(REPO / 'scripts' / 'overnight')!r})\n"
        "import verify_tier\n"
        "verify_tier.run_checks([\n"
        f"    {{'label': 'build', 'argv': [sys.executable, '-c', {supervisor_code!r}]}},\n"
        "    {'label': 'ci-parity', 'argv': [sys.executable, '-c', 'pass']},\n"
        f"], root=pathlib.Path({str(repo)!r}), budget=30.0)\n"
    )

    acquired_at: list[float] = []
    blocked_seen: list[bool] = []
    stop_probe = threading.Event()

    def _probe_loop():
        t0 = time.monotonic()
        while not ready_file.exists() and time.monotonic() - t0 < 5.0 and not stop_probe.is_set():
            time.sleep(0.005)
        pfd = os.open(str(repo / ".boot-conf.lock"), os.O_RDWR | os.O_CREAT, 0o644)
        try:
            while not stop_probe.is_set():
                try:
                    fcntl.flock(pfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    blocked_seen.append(True)
                    time.sleep(0.005)
                else:
                    acquired_at.append(time.monotonic())
                    fcntl.flock(pfd, fcntl.LOCK_UN)
                    return
        finally:
            os.close(pfd)

    proc = subprocess.Popen([sys.executable, "-c", driver_code], cwd=repo)
    t = threading.Thread(target=_probe_loop, daemon=True)
    t.start()
    try:
        t0 = time.monotonic()
        while not ready_file.exists() and time.monotonic() - t0 < 5.0:
            time.sleep(0.01)
        assert ready_file.exists(), "descendant never started"
        time.sleep(0.05)
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=10.0)
    finally:
        t.join(timeout=5.0)
        stop_probe.set()
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5.0)

    assert blocked_seen, "competing probe never observed .boot-conf.lock contention"
    assert desc_exit_file.exists(), "descendant did not receive SIGTERM teardown from standalone verifier"
    assert acquired_at, "competing probe never acquired lock after SIGTERM teardown"
    desc_exited = float(desc_exit_file.read_text().strip())
    assert acquired_at[0] >= desc_exited


def test_post_commit_receipt_budget_reserves_reap_allowance(monkeypatch: pytest.MonkeyPatch):
    """`_receipt_lookup_budget` must subtract both `_SMOKE_FALLBACK_RESERVE_SECS` (35s) and
    `_RECEIPT_REAP_ALLOWANCE_SECS` (10s) so a near-reserve deadline (e.g. 40s left) skips lookup."""
    import importlib.util
    hook_path = REPO / ".claude" / "hooks" / "post_commit_smoketest_boot.py"
    spec = importlib.util.spec_from_file_location("post_commit_smoketest_boot_test", hook_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    monkeypatch.setenv("IMPOSSIBLE_POSTCOMMIT_DEADLINE", f"{time.time() + 40.0:.3f}")
    assert mod._receipt_lookup_budget() == 0.0

    monkeypatch.setenv("IMPOSSIBLE_POSTCOMMIT_DEADLINE", f"{time.time() + 60.0:.3f}")
    assert 7.0 <= mod._receipt_lookup_budget() <= 8.0


def test_sigterm_at_popen_spawn_boundary_still_reaps_child(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    """Delivering SIGTERM or SIGINT right at the Popen return boundary must be deferred until `proc`
    is assigned, then unwind through `_stop_group(proc)` so no child survives and `.boot-conf.lock`
    is never released while the child is still alive."""
    import signal

    repo = _init_git_repo(tmp_path)
    orig_popen = verify_tier.subprocess.Popen

    for sig, expected_exc in ((signal.SIGTERM, SystemExit), (signal.SIGINT, KeyboardInterrupt)):
        spawned_pids: list[int] = []

        def _popen_then_sig(*args, _sig=sig, **kwargs):
            p = orig_popen(*args, **kwargs)
            spawned_pids.append(p.pid)
            os.kill(os.getpid(), _sig)
            return p

        monkeypatch.setattr(verify_tier.subprocess, "Popen", _popen_then_sig)
        with pytest.raises(expected_exc) as excinfo:
            with verify_tier.boot_conf_lock(repo) as lfd:
                verify_tier._run_group(
                    [sys.executable, "-c", "import time; time.sleep(30)"],
                    cwd=repo, timeout=10.0, pass_fds=(lfd,),
                )
        if expected_exc is SystemExit:
            assert excinfo.value.code == 143
        assert len(spawned_pids) == 1
        with pytest.raises(ProcessLookupError):
            os.kill(spawned_pids[0], 0)

    # Mixed SIGTERM followed immediately by SIGINT at teardown entry must remain idempotent
    # and still execute `_stop_group` (never bypass cleanup).
    spawned_mixed: list[int] = []
    orig_signal = verify_tier.signal.signal
    injected = False

    def _popen_then_term(*args, **kwargs):
        p = orig_popen(*args, **kwargs)
        spawned_mixed.append(p.pid)
        os.kill(os.getpid(), signal.SIGTERM)
        return p

    def _sig_inject_int(sig, handler):
        nonlocal injected
        res = orig_signal(sig, handler)
        if not injected and sig == signal.SIGTERM and handler == signal.SIG_IGN:
            injected = True
            os.kill(os.getpid(), signal.SIGINT)
        return res

    monkeypatch.setattr(verify_tier.subprocess, "Popen", _popen_then_term)
    monkeypatch.setattr(verify_tier.signal, "signal", _sig_inject_int)
    with pytest.raises(SystemExit) as excinfo:
        with verify_tier.boot_conf_lock(repo) as lfd:
            verify_tier._run_group(
                [sys.executable, "-c", "import time; time.sleep(30)"],
                cwd=repo, timeout=10.0, pass_fds=(lfd,),
            )
    assert excinfo.value.code == 143
    assert injected is True
    assert len(spawned_mixed) == 1
    with pytest.raises(ProcessLookupError):
        os.kill(spawned_mixed[0], 0)

    # First cancellation (SIGTERM) injected AFTER communicate() raises TimeoutExpired at the
    # exact entry of the inner `finally:` must unwind into the outer `finally:` so `_stop_group`
    # still kills and reaps the real sleeping child and restores previous signal handlers.
    spawned_to: list[int] = []
    injected_to = False
    saw_timeout = False
    orig_term_before = signal.getsignal(signal.SIGTERM)
    orig_int_before = signal.getsignal(signal.SIGINT)
    monkeypatch.setattr(verify_tier.signal, "signal", orig_signal)
    monkeypatch.setattr(verify_tier.subprocess, "Popen", orig_popen)

    def _popen_record(*args, **kwargs):
        p = orig_popen(*args, **kwargs)
        spawned_to.append(p.pid)
        return p

    def _trace_inject_after_timeout(frame, event, arg):
        nonlocal saw_timeout, injected_to
        if frame.f_code.co_name == "_run_group":
            if event == "exception" and arg[0] is subprocess.TimeoutExpired:
                saw_timeout = True
            elif saw_timeout and not injected_to and event == "line":
                injected_to = True
                os.kill(os.getpid(), signal.SIGTERM)
        return _trace_inject_after_timeout

    monkeypatch.setattr(verify_tier.subprocess, "Popen", _popen_record)
    sys.settrace(_trace_inject_after_timeout)
    try:
        with pytest.raises(SystemExit) as to_exc:
            with verify_tier.boot_conf_lock(repo) as lfd:
                verify_tier._run_group(
                    [sys.executable, "-c", "import time; time.sleep(30)"],
                    cwd=repo, timeout=0.15, pass_fds=(lfd,),
                )
    finally:
        sys.settrace(None)
    assert to_exc.value.code == 143
    assert saw_timeout is True and injected_to is True
    assert len(spawned_to) == 1
    with pytest.raises(ProcessLookupError):
        os.kill(spawned_to[0], 0)
    assert signal.getsignal(signal.SIGTERM) is orig_term_before
    assert signal.getsignal(signal.SIGINT) is orig_int_before

    # Cancellation (SIGTERM) arriving AFTER successful communicate() and BEFORE previous handlers
    # are restored must NOT be silently discarded: handlers are restored and SystemExit(143) is raised.
    injected_post = False

    def _sig_inject_before_restore(sig, handler):
        nonlocal injected_post
        if not injected_post and sig == signal.SIGTERM and handler is orig_term_before:
            injected_post = True
            os.kill(os.getpid(), signal.SIGTERM)
        return orig_signal(sig, handler)

    monkeypatch.setattr(verify_tier.subprocess, "Popen", orig_popen)
    monkeypatch.setattr(verify_tier.signal, "signal", _sig_inject_before_restore)
    with pytest.raises(SystemExit) as post_exc:
        with verify_tier.boot_conf_lock(repo) as lfd:
            verify_tier._run_group(
                [sys.executable, "-c", "print('ok')"],
                cwd=repo, timeout=10.0, pass_fds=(lfd,),
            )
    assert post_exc.value.code == 143
    assert injected_post is True
    assert signal.getsignal(signal.SIGTERM) is orig_term_before
    assert signal.getsignal(signal.SIGINT) is orig_int_before


def test_pclock_run_with_group_timeout_counts_startup_against_deadline(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Delayed Popen startup consumes the shared absolute deadline in `run_with_group_timeout`:
    if startup already exhausts the budget, the worker is immediately killed and reaped without
    granting another full timeout."""
    import importlib.util
    pclock_path = REPO / ".claude" / "hooks" / "_postcommit_lock.py"
    spec = importlib.util.spec_from_file_location("pclock_s23_startup", pclock_path)
    pclock = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pclock)

    orig_popen = pclock.subprocess.Popen
    spawned_pids: list[int] = []
    communicate_called: list[bool] = []

    def _slow_popen(*args, **kwargs):
        time.sleep(0.25)
        p = orig_popen(*args, **kwargs)
        spawned_pids.append(p.pid)
        orig_comm = p.communicate
        def _spy_comm(*cargs, **ckwargs):
            communicate_called.append(True)
            return orig_comm(*cargs, **ckwargs)
        p.communicate = _spy_comm
        return p

    monkeypatch.setattr(pclock.subprocess, "Popen", _slow_popen)
    t0 = time.monotonic()
    with pytest.raises(subprocess.TimeoutExpired):
        pclock.run_with_group_timeout([sys.executable, "-c", "import time; time.sleep(30)"], 0.15)
    elapsed = time.monotonic() - t0
    assert communicate_called == [], "communicate must not be called when startup exhausted the deadline"
    assert elapsed < 2.0, f"delayed startup granted an extra timeout ({elapsed:.2f}s)"
    assert len(spawned_pids) == 1
    with pytest.raises(ProcessLookupError):
        os.kill(spawned_pids[0], 0)


def test_verify_tier_run_checks_counts_spawn_time_against_budget(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Delayed Popen startup in `verify_tier.run_checks` consumes the wall-clock budget:
    when startup exceeds `budget`, `communicate` is never called, the child is reaped, and
    `run_checks` returns `(False, [{'exit': 124, ...}])`."""
    repo = _init_git_repo(tmp_path)
    orig_popen = verify_tier.subprocess.Popen
    spawned_pids: list[int] = []
    communicate_called: list[bool] = []

    def _slow_popen(*args, **kwargs):
        time.sleep(0.25)
        p = orig_popen(*args, **kwargs)
        spawned_pids.append(p.pid)
        orig_comm = p.communicate
        def _spy_comm(*cargs, **ckwargs):
            # Ignore the teardown communicate(timeout=10) inside except BaseException;
            # only the primary communicate before teardown would have timeout != 10.
            if ckwargs.get("timeout") != 10:
                communicate_called.append(True)
            return orig_comm(*cargs, **ckwargs)
        p.communicate = _spy_comm
        return p

    monkeypatch.setattr(verify_tier.subprocess, "Popen", _slow_popen)
    ok, results = verify_tier.run_checks(
        [{"label": "lint", "argv": [sys.executable, "-c", "print('{\"exit\":0,\"label\":\"verify-lint\",\"state\":\"complete\"}')"]}],
        root=repo,
        budget=0.15,
    )
    assert ok is False
    assert results and results[0]["label"] == "lint" and results[0]["exit"] == 124
    assert communicate_called == [], "primary communicate must not be called after spawn exhausted budget"
    assert len(spawned_pids) == 1
    with pytest.raises(ProcessLookupError):
        os.kill(spawned_pids[0], 0)


def test_generated_only_launch_performs_single_candidate_walk(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    """`review_candidate.launch(..., meta_out=...)` on a generated-only dirty tree must run `_read()`
    exactly once (no second full candidate walk)."""
    repo = _init_git_repo(tmp_path)
    (repo / "COUNT.md").write_text("1\n", encoding="utf-8")
    (repo / "README.md").write_text(
        "intro\n<!-- project:tests -->10 tests<!-- /project -->\nend\n",
        encoding="utf-8",
    )
    _git(repo, "add", "COUNT.md", "README.md")
    _git(repo, "commit", "-qm", "base generated files")

    # Dirty both COUNT.md and the generated block of README.md.
    (repo / "COUNT.md").write_text("2\n", encoding="utf-8")
    (repo / "README.md").write_text(
        "intro\n<!-- project:tests -->11 tests<!-- /project -->\nend\n",
        encoding="utf-8",
    )

    monkeypatch.chdir(repo)
    orig_read = review_candidate._read
    read_calls = 0

    def _counted_read(*args, **kwargs):
        nonlocal read_calls
        read_calls += 1
        return orig_read(*args, **kwargs)

    monkeypatch.setattr(review_candidate, "_read", _counted_read)
    meta_out = tmp_path / "cand-meta.json"
    review_candidate.launch(meta_out=str(meta_out))
    assert read_calls == 1, f"expected single _read() walk, got {read_calls}"
    meta = json.loads(meta_out.read_text(encoding="utf-8"))
    assert meta["generated_only_dirty"] is True


def test_verify_tier_main_refuses_when_head_advances_between_discovery_and_validation(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str],
):
    """Resolving `BASE..HEAD` once to immutable OIDs in `verify_tier.main --run`: if `HEAD`
    advances from a docs-only commit to a kernel commit between discovery and `checkout_problem`,
    `main` must refuse with exit 2 and report the mismatched tip."""
    repo = _init_git_repo(tmp_path)
    (repo / "docs").mkdir(exist_ok=True)
    (repo / "docs" / "a.md").write_text("v1\n", encoding="utf-8")
    _git(repo, "add", "docs/a.md")
    _git(repo, "commit", "-qm", "base")
    base_oid = _git(repo, "rev-parse", "HEAD").stdout.strip()

    (repo / "docs" / "a.md").write_text("v2\n", encoding="utf-8")
    _git(repo, "commit", "-qam", "docs change")

    monkeypatch.setattr(verify_tier, "ROOT", repo)
    orig_checkout = verify_tier.checkout_problem
    callback_ran: list[bool] = []

    def _advance_head_then_check(spec, root=repo, deadline=None):
        callback_ran.append(True)
        # Advance HEAD to a new kernel commit right before checkout validation.
        (repo / "src" / "kernel").mkdir(parents=True, exist_ok=True)
        (repo / "src" / "kernel" / "new.c").write_text("int k = 1;\n", encoding="utf-8")
        _git(repo, "add", "src/kernel/new.c")
        _git(repo, "commit", "-qm", "late kernel commit")
        return orig_checkout(spec, root=root, deadline=deadline)

    monkeypatch.setattr(verify_tier, "checkout_problem", _advance_head_then_check)
    rc = verify_tier.main(["--range", f"{base_oid}..HEAD", "--run"])
    err = capsys.readouterr().err
    assert rc == 2
    assert callback_ran == [True], "checkout_problem callback never ran"
    assert "not the range's tip" in err






