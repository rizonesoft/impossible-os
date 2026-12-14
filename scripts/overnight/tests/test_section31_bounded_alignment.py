#!/usr/bin/env python3
"""Tests for bounded linear-space Myers line alignment, interval mapping, and over-budget rollback recovery."""
from __future__ import annotations

import importlib
import json
import os
import random
import subprocess
import sys
import time
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).resolve().parents[2]
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))
lane_bus = importlib.import_module("lane_bus")


def _apply_opcodes(a: list[str], b: list[str], ops: list[tuple[str, int, int, int, int]]) -> list[str]:
    out: list[str] = []
    pos_a = 0
    pos_b = 0
    for tag, i1, i2, j1, j2 in ops:
        assert i1 == pos_a and j1 == pos_b
        assert i1 <= i2 and j1 <= j2
        if tag == "equal":
            assert a[i1:i2] == b[j1:j2]
            out.extend(a[i1:i2])
        elif tag == "delete":
            assert j1 == j2
        elif tag == "insert":
            assert i1 == i2
            out.extend(b[j1:j2])
        elif tag == "replace":
            assert i1 < i2 and j1 < j2
            out.extend(b[j1:j2])
        else:
            raise AssertionError(f"unexpected tag {tag!r}")
        pos_a, pos_b = i2, j2
    assert pos_a == len(a) and pos_b == len(b)
    return out


def _edit_distance_from_ops(ops: list[tuple[str, int, int, int, int]]) -> int:
    total = 0
    for tag, i1, i2, j1, j2 in ops:
        if tag == "delete":
            total += i2 - i1
        elif tag == "insert":
            total += j2 - j1
        elif tag == "replace":
            total += (i2 - i1) + (j2 - j1)
    return total


def _exact_lcs_edit_distance(a: list[str], b: list[str]) -> int:
    """Independent dynamic-programming oracle for minimal insert+delete edit distance."""
    n, m = len(a), len(b)
    dp = list(range(m + 1))
    for i in range(1, n + 1):
        prev = dp[0]
        dp[0] = i
        ai = a[i - 1]
        for j in range(1, m + 1):
            cur = dp[j]
            if ai == b[j - 1]:
                dp[j] = prev
            else:
                dp[j] = 1 + min(dp[j], dp[j - 1])
            prev = cur
    return dp[m]


def _git(repo: Path, *args: str) -> str:
    r = subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True, text=True)
    return r.stdout.strip()


def _commit(repo: Path, files: dict[str, str], msg: str) -> str:
    for rel, body in files.items():
        p = repo / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(body)
        _git(repo, "add", rel)
    _git(repo, "commit", "-q", "-m", msg)
    return _git(repo, "rev-parse", "HEAD")


def _init_repo(tmp_path: Path) -> Path:
    repo = tmp_path / "repo"
    repo.mkdir()
    _git(repo, "init", "-q", "-b", "main")
    _git(repo, "config", "user.name", "Test")
    _git(repo, "config", "user.email", "test@example.com")
    return repo


def test_myers_reconstruction_and_minimality_against_dp_oracle():
    rng = random.Random(20261214)
    alphabet = ["a\n", "b\n", "c\n", "{\n", "}\n"]
    for _ in range(150):
        n = rng.randint(0, 25)
        m = rng.randint(0, 25)
        a = [rng.choice(alphabet) for _ in range(n)]
        b = [rng.choice(alphabet) for _ in range(m)]
        ops = lane_bus._line_opcodes(a, b)
        assert _apply_opcodes(a, b, ops) == b
        assert _edit_distance_from_ops(ops) == _exact_lcs_edit_distance(a, b)


def test_maximal_coalescing_and_repeated_single_and_multiline_normalization(tmp_path):
    # [A, B] -> [X] collapses into one replace(0, 2, 0, 1).
    assert lane_bus._line_opcodes(["A\n", "B\n"], ["X\n"]) == [("replace", 0, 2, 0, 1)]
    assert lane_bus._line_opcodes(["X\n"], ["A\n", "B\n"]) == [("replace", 0, 1, 0, 2)]
    # Single-line repeated run: [A, B, B, B] -> [X, B, B, Y] keeps [B, B] at 1..3.
    assert lane_bus._line_opcodes(["A\n", "B\n", "B\n", "B\n"], ["X\n", "B\n", "B\n", "Y\n"]) == [
        ("replace", 0, 1, 0, 1),
        ("equal", 1, 3, 1, 3),
        ("replace", 3, 4, 3, 4),
    ]
    # Multi-line repeated block: [A, A, B, A, B] -> [X, A, B, Y, Y] keeps [A, B] at 1..3.
    assert lane_bus._line_opcodes(["A\n", "A\n", "B\n", "A\n", "B\n"], ["X\n", "A\n", "B\n", "Y\n", "Y\n"]) == [
        ("replace", 0, 1, 0, 1),
        ("equal", 1, 3, 1, 3),
        ("replace", 3, 5, 3, 5),
    ]

    repo = _init_repo(tmp_path)
    # Positive attribution: [A, B] -> [X] vs hand-resolved [A, B] -> [A, X].
    base = _commit(repo, {"src/f.c": "A\nB\n"}, "base")
    _git(repo, "checkout", "-q", "-b", "w1", base)
    w_head = _commit(repo, {"src/f.c": "X\n"}, "worker collapse")
    _git(repo, "checkout", "-q", "main")
    m_head = _commit(repo, {"src/f.c": "A\nX\n"}, "main adapted")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_head, base, "src/f.c", {}, base, w_head, strip_empty=True,
    ) is True

    # Negative attribution (single-line repeated): [A, B, B, B] -> [X, B, B, Y] vs unrelated [A, X, B, B].
    base2 = _commit(repo, {"src/rep.c": "A\nB\nB\nB\n"}, "base rep")
    _git(repo, "checkout", "-q", "-b", "w2", base2)
    w2_head = _commit(repo, {"src/rep.c": "X\nB\nB\nY\n"}, "worker rep")
    _git(repo, "checkout", "-q", "main")
    m2_head = _commit(repo, {"src/rep.c": "A\nX\nB\nB\n"}, "unrelated main rep")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m2_head, base2, "src/rep.c", {}, base2, w2_head, strip_empty=True,
    ) is False

    # Negative attribution (multi-line repeated): [A, A, B, A, B] -> [X, A, B, Y, Y] vs unrelated [A, X, B, A, B].
    base3 = _commit(repo, {"src/mrep.c": "A\nA\nB\nA\nB\n"}, "base mrep")
    _git(repo, "checkout", "-q", "-b", "w3", base3)
    w3_head = _commit(repo, {"src/mrep.c": "X\nA\nB\nY\nY\n"}, "worker mrep")
    _git(repo, "checkout", "-q", "main")
    m3_head = _commit(repo, {"src/mrep.c": "A\nX\nB\nA\nB\n"}, "unrelated main mrep")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m3_head, base3, "src/mrep.c", {}, base3, w3_head, strip_empty=True,
    ) is False


def test_mode_only_changes_do_not_crash_rollback_discovery(tmp_path):
    """Both candidate-only mode changes (chmod +x on main while worker edited bytes) and worker-only mode changes
    return False cleanly without raising KeyError on worker_profiles."""
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"src/tool.sh": "#!/bin/sh\necho a\n"}, "base")

    # Worker edits bytes only.
    _git(repo, "checkout", "-q", "-b", "w-bytes", base)
    w_bytes = _commit(repo, {"src/tool.sh": "#!/bin/sh\necho b\n"}, "worker bytes")

    # Main changes executable bit only (no byte change).
    _git(repo, "checkout", "-q", "main")
    os.chmod(repo / "src/tool.sh", 0o755)
    _git(repo, "add", "src/tool.sh")
    _git(repo, "commit", "-q", "-m", "main chmod +x")
    m_mode = _git(repo, "rev-parse", "HEAD")

    handoff = {
        "handoff_id": "h-mode1",
        "lane": "lane-1",
        "todo_file": "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
        "section": 31,
        "base_sha": base,
        "head_sha": w_bytes,
        "pre_integration_main_sha": base,
        "commits": [w_bytes],
        "leased_paths": ["src/tool.sh"],
    }
    assert lane_bus._matching_handoff_commits_on_tip(repo, handoff, m_mode) == []

    # Reverse: worker changes mode only, main edits bytes only.
    _git(repo, "checkout", "-q", "-b", "w-mode", base)
    os.chmod(repo / "src/tool.sh", 0o755)
    _git(repo, "add", "src/tool.sh")
    _git(repo, "commit", "-q", "-m", "worker chmod +x")
    w_mode = _git(repo, "rev-parse", "HEAD")

    _git(repo, "checkout", "-q", "-b", "main-bytes", base)
    m_bytes = _commit(repo, {"src/tool.sh": "#!/bin/sh\necho c\n"}, "main bytes")
    handoff2 = dict(handoff, handoff_id="h-mode2", head_sha=w_mode, commits=[w_mode])
    assert lane_bus._matching_handoff_commits_on_tip(repo, handoff2, m_bytes) == []


def test_two_edits_20000_lines_apart_with_repetitive_middle_is_fast_and_exact():
    base = ["{\n" if i % 2 == 0 else "}\n" for i in range(20004)]
    edited = ["top_edit\n"] + base[1:-1] + ["bot_edit\n"]
    t0 = time.monotonic()
    with lane_bus.git_deadline(t0 + 10.0):
        ops = lane_bus._line_opcodes(base, edited)
    elapsed = time.monotonic() - t0
    assert elapsed < 2.0
    assert ops == [
        ("replace", 0, 1, 0, 1),
        ("equal", 1, 20003, 1, 20003),
        ("replace", 20003, 20004, 20003, 20004),
    ]
    assert _apply_opcodes(base, edited, ops) == edited


def test_hard_work_limit_enforced_before_final_snake_returns():
    a = ["X\n"] + ["C\n"] * 1_000_100
    b = ["C\n"] * 1_000_100 + ["Y\n"]
    with pytest.raises(lane_bus.AlignBudgetError, match="work limit"):
        lane_bus._line_opcodes(a, b)


def test_raw_blob_decode_and_trim_check_deadline_promptly(monkeypatch):
    # Test from raw 1.5M-line blob bytes through the production _line_delta_profile helper.
    raw_blob = b"same line\n" * 1_500_000
    monkeypatch.setattr(lane_bus, "_git_tree_entry", lambda r, rev, p: ("100644", f"oid-{rev}"))
    monkeypatch.setattr(lane_bus, "_git_blob", lambda r, rev, p: raw_blob)
    t0 = time.monotonic()
    with lane_bus.git_deadline(t0 + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._line_delta_profile(Path("."), "revA", "revB", "big.c", strip_empty=True)
    assert (time.monotonic() - t0) < 0.05


def test_interval_mapping_checks_deadline_during_large_hunk():
    equal_runs = [(0, 1_000_000, 0)]
    starts = [0]
    with lane_bus.git_deadline(time.monotonic() + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._map_s_range(equal_runs, starts, 0, 1_000_000)


def test_large_exact_addition_and_large_same_file_cherry_pick_with_drift(tmp_path):
    """Both a 2,015-line exact addition alongside a drifted sibling edit AND a 2,010-line same-file
    replacement with a distant independent edit on main resolve cleanly via per-path shortcuts and git diff."""
    repo = _init_repo(tmp_path)
    base_same = [f"orig_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 30)]
    base = _commit(repo, {"src/small.c": "line1\nline2\nline3\n", "src/same.c": "".join(base_same)}, "base")

    _git(repo, "checkout", "-q", "-b", "worker", base)
    big_added = "".join(f"int f_{i}(void) {{ return {i}; }}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 15))
    w_same = [f"w_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 10)] + base_same[lane_bus.ALIGN_MAX_EDITS + 10 :]
    w_sha = _commit(
        repo,
        {"src/new_big.c": big_added, "src/small.c": "line1\nworker2\nline3\n", "src/same.c": "".join(w_same)},
        "worker big add + big replace + small edit",
    )

    _git(repo, "checkout", "-q", "main")
    m_same = list(base_same)
    m_same[-1] = "/* distant main tail edit */\n"
    _commit(repo, {"src/small.c": "line1\nline2\nmain3\n", "src/same.c": "".join(m_same)}, "main drift")

    p_same = list(w_same)
    p_same[-1] = "/* distant main tail edit */\n"
    pick_sha = _commit(
        repo,
        {"src/new_big.c": big_added, "src/small.c": "line1\nworker2\nmain3\n", "src/same.c": "".join(p_same)},
        "pick worker with drift",
    )

    assert lane_bus._is_commit_pair_aligned(
        repo, base, w_sha, pick_sha, {"src/new_big.c", "src/small.c", "src/same.c"}, require_all=True,
    ) is True


def test_over_budget_adapted_pick_preserves_intervening_edit_through_documented_rollback(tmp_path, monkeypatch):
    """End-to-end documented rollback recovery (rollback-begin -> revert integrated_shas -> integrate-reject)
    on a genuinely over-budget adapted pick with an unrelated intervening edit on the same file:
    1. Unrelated intervening edit is excluded from integrated_shas (and not marked uncertain).
    2. Adapted over-budget pick is verified and placed in integrated_shas via bounded git diff fallback.
    3. Reverting integrated_shas[0] preserves the intervening edit on main.
    4. Ordinary cmd_integrate_reject succeeds and returns the claim to lane-1 (fix-requested)."""
    repo = _init_repo(tmp_path)
    xdg = tmp_path / "xdg"
    bus_dir = xdg / "impossible-os" / "lanes" / "bus"
    bus_dir.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.delenv("IMPOSSIBLE_OS_BUS_DIR", raising=False)
    monkeypatch.delenv("LANE_NAME", raising=False)
    monkeypatch.delenv("LANE_ROLE", raising=False)
    monkeypatch.chdir(repo)

    tail = [f"tail_{i}\n" for i in range(30)]
    base_lines = [f"base_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 50)] + tail
    base_sha = _commit(repo, {"src/big.c": "".join(base_lines)}, "base")

    # Worker replaces > ALIGN_MAX_EDITS lines (genuinely over pure-Python budget), leaving tail unchanged.
    _git(repo, "checkout", "-q", "-b", "lane/lane-1", base_sha)
    w_lines = [f"worker_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 50)] + tail
    worker_head = _commit(repo, {"src/big.c": "".join(w_lines)}, "worker over-budget rewrite")

    # Main adds an unrelated intervening edit in the tail, then lands an adapted over-budget pick.
    _git(repo, "checkout", "-q", "main")
    pre_sha = base_sha
    inter_lines = list(base_lines)
    inter_lines[-1] = "/* intervening independent main edit */\n"
    inter_sha = _commit(repo, {"src/big.c": "".join(inter_lines)}, "intervening main edit")

    adapted_lines = ["/* adapted header */\n"] + w_lines[1:-1] + ["/* intervening independent main edit */\n"]
    adapted_pick = _commit(repo, {"src/big.c": "".join(adapted_lines)}, "adapted over-budget pick")

    handoff_id = "h-overbudget"
    todo_file = "todo/00-infrastructure/TODO-11-lanes-and-integration.md"
    claim_key = f"{todo_file} \u00a731"
    handoff = {
        "handoff_id": handoff_id,
        "lane": "lane-1",
        "todo_file": todo_file,
        "section": 31,
        "state": "integrating",
        "attempt": "att-1",
        "attempt_tree": "",
        "base_sha": base_sha,
        "head_sha": worker_head,
        "pre_integration_main_sha": pre_sha,
        "commits": [worker_head],
        "integrated_shas": [],
        "leased_paths": ["src/big.c"],
        "protected_edits": [],
        "protected_paths": [],
        "created_at": 1.0,
        "updated_at": 1.0,
    }
    claims = {
        "version": 1,
        "claims": {
            claim_key: {
                "owner": "main",
                "state": "integrating",
                "handoff_id": handoff_id,
                "attempt_tree": "",
                "leased_paths": ["src/big.c"],
                "updated_at": 1.0,
            },
        },
    }
    (bus_dir / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {handoff_id: handoff}}))
    (bus_dir / "claims.json").write_text(json.dumps(claims))
    (repo / ".conclave").mkdir(exist_ok=True)
    (repo / ".conclave" / "lanes.toml").write_text((SCRIPTS.parent / ".conclave" / "lanes.toml").read_text())
    (repo / "todo").mkdir(exist_ok=True)
    (repo / "scripts").mkdir(exist_ok=True)

    # 1. Discovery finds ONLY adapted_pick (inter_sha excluded, zero uncertainty).
    uncertain: list[str] = []
    matches = lane_bus._matching_handoff_commits_on_tip(repo, handoff, adapted_pick, uncertain_out=uncertain)
    assert matches == [adapted_pick]
    assert inter_sha not in matches
    assert uncertain == []

    # 2. cmd_integrate_rollback_begin records ONLY [adapted_pick] in integrated_shas.
    rb_args = type("A", (), {
        "repo_root": str(repo),
        "handoff_id": handoff_id,
        "stage": "test",
        "reason": "over-budget adapted pick failed",
        "artifact": "",
        "attempt": "att-1",
    })()
    lane_bus.cmd_integrate_rollback_begin(rb_args, repo)
    hos = json.loads((bus_dir / "handoffs.json").read_text())["handoffs"]
    assert hos[handoff_id]["state"] == "rolling-back"
    assert hos[handoff_id]["integrated_shas"] == [adapted_pick]

    # 3. Documented recovery: revert ONLY integrated_shas[0] (preserving inter_sha!).
    _git(repo, "revert", "--no-edit", hos[handoff_id]["integrated_shas"][0])
    assert "/* intervening independent main edit */" in (repo / "src/big.c").read_text()

    # 4. Ordinary cmd_integrate_reject succeeds cleanly and returns claim to lane-1 while inter_sha survives.
    rej_args = type("A", (), {
        "repo_root": str(repo),
        "handoff_id": handoff_id,
        "stage": "test",
        "reason": "over-budget adapted pick failed",
        "artifact": "",
        "attempt": "att-1",
        "rolled_back_by": "",
        "batch_base": "",
        "batch_tip": "",
    })()
    lane_bus.cmd_integrate_reject(rej_args, repo)
    hos2 = json.loads((bus_dir / "handoffs.json").read_text())["handoffs"]
    claims2 = json.loads((bus_dir / "claims.json").read_text())["claims"]
    assert hos2[handoff_id]["state"] == "rejected"
    assert claims2[claim_key]["owner"] == "lane-1"
    assert claims2[claim_key]["state"] == "fix-requested"


def test_historical_reverse_patch_with_distant_tail_edit_resolves_cleanly(tmp_path, monkeypatch):
    """A pre-integration historical revert retaining exact reverse patch-id over an intervening distant edit
    in the tail resolves cleanly as a true revert (not attributed to the worker)."""
    repo = _init_repo(tmp_path)
    tail = [f"tail_{i}\n" for i in range(25)]
    base_lines = [f"hist_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 40)] + tail
    _commit(repo, {"src/hist.c": "".join(base_lines)}, "hist0")
    h1_lines = [f"new_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 40)] + tail
    h1 = _commit(repo, {"src/hist.c": "".join(h1_lines)}, "hist1 over-budget")

    _git(repo, "checkout", "-q", "-b", "lane/lane-1", h1)
    w_lines = ["/* worker */\n"] + h1_lines[1:]
    w_head = _commit(repo, {"src/hist.c": "".join(w_lines)}, "worker edit")

    _git(repo, "checkout", "-q", "main")
    inter_lines = h1_lines[:-1] + ["/* intervening tail edit */\n"]
    pre_sha = _commit(repo, {"src/hist.c": "".join(inter_lines)}, "main intervening")
    rev_lines = base_lines[:-1] + ["/* intervening tail edit */\n"]
    rev_sha = _commit(repo, {"src/hist.c": "".join(rev_lines)}, "revert hist1 over intervening")

    # Confirm exact reverse patch-id equality before running discovery.
    assert lane_bus._commit_patch_id(repo, rev_sha, reverse=False) == lane_bus._commit_patch_id(repo, h1, reverse=True)

    handoff = {
        "handoff_id": "h-histrev",
        "lane": "lane-1",
        "todo_file": "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
        "section": 31,
        "base_sha": h1,
        "head_sha": w_head,
        "pre_integration_main_sha": pre_sha,
        "commits": [w_head],
        "leased_paths": ["src/hist.c"],
    }
    # Assert that _is_true_revert_commit succeeds directly and actually invokes the Git fallback.
    fallback_calls: list[str] = []
    real_git_fb = lane_bus._single_path_overlaps_delta_git

    def _spy_git_fb(*a, **kw):
        fallback_calls.append(a[3])
        return real_git_fb(*a, **kw)

    monkeypatch.setattr(lane_bus, "_single_path_overlaps_delta_git", _spy_git_fb)
    h1_fwd = lane_bus._commit_patch_id(repo, h1, reverse=False)
    h1_rev = lane_bus._commit_patch_id(repo, h1, reverse=True)
    rev_fwd = lane_bus._commit_patch_id(repo, rev_sha, reverse=False)
    assert lane_bus._is_true_revert_commit(
        repo, h1, rev_sha, orig_fwd=h1_fwd, orig_rev=h1_rev, cand_pid=rev_fwd, path_cache={},
    ) is True
    assert "src/hist.c" in fallback_calls

    uncertain: list[str] = []
    matches = lane_bus._matching_handoff_commits_on_tip(repo, handoff, rev_sha, uncertain_out=uncertain)
    assert matches == []
    assert uncertain == []


def test_bidirectional_block_normalization_and_bounded_failed_shifts(tmp_path):
    # Base [A, B, A, B, A, A, A] -> worker [X, X, A, B, Y, Y, Y] must keep [A, B] at 2..4.
    base = ["A\n", "B\n", "A\n", "B\n", "A\n", "A\n", "A\n"]
    worker = ["X\n", "X\n", "A\n", "B\n", "Y\n", "Y\n", "Y\n"]
    assert lane_bus._line_opcodes(base, worker) == [
        ("replace", 0, 2, 0, 2),
        ("equal", 2, 4, 2, 4),
        ("replace", 4, 7, 4, 7),
    ]
    repo = _init_repo(tmp_path)
    b_sha = _commit(repo, {"src/blk.c": "".join(base)}, "base")
    _git(repo, "checkout", "-q", "-b", "w-blk", b_sha)
    w_sha = _commit(repo, {"src/blk.c": "".join(worker)}, "worker")
    _git(repo, "checkout", "-q", "main")
    unrel_sha = _commit(repo, {"src/blk.c": "A\nB\nY\nB\nA\nA\nA\n"}, "unrelated main edit")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, unrel_sha, b_sha, "src/blk.c", {}, b_sha, w_sha, strip_empty=True,
    ) is False

    # Failed normalization shifts must respect the deadline/work budget (500*A + 200k*A + C fails at block end).
    suf = ["A\n"] * 200_000 + ["C\n"]
    a_seq = ["Z\n"] + ["A\n"] * 500 + suf
    b_seq = ["Q\n"] + suf
    t0 = time.monotonic()
    with lane_bus.git_deadline(t0 + 0.03):
        with pytest.raises((subprocess.TimeoutExpired, lane_bus.AlignBudgetError)):
            lane_bus._line_opcodes(a_seq, b_seq)
    assert (time.monotonic() - t0) < 0.25


def test_cr_only_and_unterminated_blobs_respect_deadline(monkeypatch):
    # CR-only 1.5M lines aborts on deadline; 15 MB single unterminated line aborts on size cap or deadline.
    for raw_blob, exc_types in (
        (b"x\r" * 1_500_000, subprocess.TimeoutExpired),
        (b"a" * 15_000_000, (subprocess.TimeoutExpired, lane_bus.AlignBudgetError)),
    ):
        monkeypatch.setattr(lane_bus, "_git_tree_entry", lambda r, rev, p: ("100644", f"oid-{rev}"))
        monkeypatch.setattr(lane_bus, "_git_blob", lambda r, rev, p, b=raw_blob: b)
        t0 = time.monotonic()
        with lane_bus.git_deadline(t0 + 0.001):
            with pytest.raises(exc_types):
                lane_bus._line_delta_profile(Path("."), "revA", "revB", "big.c", strip_empty=True)
        assert (time.monotonic() - t0) < 0.05


def test_git_fallback_matches_insertions_across_blank_lines_and_handles_color_and_binary(tmp_path):
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"src/bl.c": "A\n\nB\n"}, "base")
    payload = "".join(f"line_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 10))
    _git(repo, "checkout", "-q", "-b", "w-bl", base)
    w_sha = _commit(repo, {"src/bl.c": "A\n" + payload + "\nB\n"}, "worker insert before blank")
    _git(repo, "checkout", "-q", "main")
    m_sha = _commit(repo, {"src/bl.c": "A\n\n" + payload + "B\n"}, "adapted insert after blank")
    # Even with color.ui=always set in repo config, git diff fallback parses cleanly and matches across blank line.
    _git(repo, "config", "color.ui", "always")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_sha, base, "src/bl.c", {}, base, w_sha, strip_empty=True,
    ) is True

    # Binary diff output must raise AlignBudgetError (indeterminate), never return an equal tail.
    b1 = _commit(repo, {"src/bin.dat": "a\x00b\n"}, "bin1")
    b2 = _commit(repo, {"src/bin.dat": "c\x00d\n"}, "bin2")
    with pytest.raises(lane_bus.AlignBudgetError, match="binary"):
        lane_bus._git_diff_opcodes_for_revs(repo, b1, b2, "src/bin.dat", 1, 1)


def test_indexed_overlap_is_fast_on_4000_disjoint_replacement_hunks():
    # 4,000 disjoint worker replace spans vs 4,000 disjoint candidate replace hunks must complete in O(R log R) (< 0.2s).
    n_hunks = 4000
    w_rep = [(i * 4, i * 4 + 1, {f"w{i}\n"}) for i in range(n_hunks)]
    cand_ops = [("replace", i * 4 + 2, i * 4 + 3, i, i + 1) for i in range(n_hunks)]
    s_head = [f"c{i}\n" for i in range(n_hunks)]
    equal_runs = [(0, n_hunks * 4, 0)]
    t0 = time.monotonic()
    res = lane_bus._ops_overlap_worker_indexed(
        set(), w_rep, {}, n_hunks * 4, n_hunks * 4, s_head, equal_runs, cand_ops, norm_set_fn=set,
    )
    elapsed = time.monotonic() - t0
    assert res is False
    assert elapsed < 0.25


def test_neighboring_repeated_runs_fixpoint_and_unrelated_main_excluded(tmp_path):
    base = [f"{c}\n" for c in "AABABBB"]
    worker = [f"{c}\n" for c in "XAXAXXX"]
    ops = lane_bus._line_opcodes(base, worker)
    # Both unchanged A's at indices 1 and 3 must remain at zero displacement.
    assert ("equal", 1, 2, 1, 2) in ops and ("equal", 3, 4, 3, 4) in ops
    repo = _init_repo(tmp_path)
    b_sha = _commit(repo, {"src/n.c": "".join(base)}, "base")
    _git(repo, "checkout", "-q", "-b", "w-n", b_sha)
    w_sha = _commit(repo, {"src/n.c": "".join(worker)}, "worker")
    _git(repo, "checkout", "-q", "main")
    m_sha = _commit(repo, {"src/n.c": "".join(f"{c}\n" for c in "AXBABBB")}, "unrelated main")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_sha, b_sha, "src/n.c", {}, b_sha, w_sha, strip_empty=True,
    ) is False


def test_git_fallback_crlf_conversion_and_interhunk_context_override(tmp_path):
    repo = _init_repo(tmp_path)
    # 1. LF -> CRLF conversion on main parent + 2,010-line insertion still matches via --ignore-cr-at-eol.
    base = _commit(repo, {"src/e.c": "A\nB\n"}, "base lf")
    payload = "".join(f"ins_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 10))
    _git(repo, "checkout", "-q", "-b", "w-e", base)
    w_sha = _commit(repo, {"src/e.c": "A\n" + payload + "B\n"}, "worker insert")
    _git(repo, "checkout", "-q", "main")
    (repo / "src/e.c").write_bytes(b"A\r\nB\r\n")
    _git(repo, "add", "src/e.c")
    _git(repo, "commit", "-q", "-m", "main crlf")
    m_parent = _git(repo, "rev-parse", "HEAD")
    (repo / "src/e.c").write_bytes(b"A\r\n" + payload.replace("\n", "\r\n").encode() + b"B\r\n")
    _git(repo, "add", "src/e.c")
    _git(repo, "commit", "-q", "-m", "main insert crlf")
    m_head = _git(repo, "rev-parse", "HEAD")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_head, m_parent, "src/e.c", {}, base, w_sha, strip_empty=True,
    ) is True

    # 2. Nonzero diff.interHunkContext=100 must NOT merge disjoint hunks around an untouched middle line.
    _git(repo, "config", "diff.interHunkContext", "100")
    half = lane_bus.ALIGN_MAX_EDITS // 2 + 10
    top = [f"top_{i}\n" for i in range(half)]
    bot = [f"bot_{i}\n" for i in range(half)]
    b2 = _commit(repo, {"src/ih.c": "".join(top + ["KEEP\n"] + bot)}, "ih base")
    _git(repo, "checkout", "-q", "-b", "w-ih", b2)
    w_top = [f"wtop_{i}\n" for i in range(half)]
    w_bot = [f"wbot_{i}\n" for i in range(half)]
    w2 = _commit(repo, {"src/ih.c": "".join(w_top + ["KEEP\n"] + w_bot)}, "worker two disjoint big hunks")
    _git(repo, "checkout", "-q", "main")
    m2 = _commit(repo, {"src/ih.c": "".join(top + [w_top[0]] + bot)}, "main edits only untouched KEEP line")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m2, b2, "src/ih.c", {}, b2, w2, strip_empty=True,
    ) is False


def test_unterminated_16mib_decode_is_linear_and_large_indexed_hunk_respects_deadline():
    # A 1 MiB single unterminated line decodes in linear time (< 0.2s), while 16 MiB fails closed
    # with AlignBudgetError promptly instead of materializing an unbounded line past a deadline.
    at_cap = b"a" * lane_bus.ALIGN_MAX_CARRY_CHARS
    t0 = time.monotonic()
    lines = lane_bus._decode_blob_lines_bounded(at_cap, keepends=False)
    assert len(lines) == 1 and len(lines[0]) == len(at_cap)
    assert (time.monotonic() - t0) < 0.2

    big = b"a" * (16 * 1024 * 1024)
    t_big = time.monotonic()
    with pytest.raises(lane_bus.AlignBudgetError, match="unterminated line"):
        lane_bus._decode_blob_lines_bounded(big, keepends=False)
    assert (time.monotonic() - t_big) < 0.05

    # One 1,000,000-line candidate replacement hunk must abort promptly under a 1 ms deadline.
    n = 1_000_000
    s_head = [f"cand_{i}\n" for i in range(n)]
    w_rep = [(0, 1, {s_head[-1]})]
    cand_ops = [("replace", 0, 1, 0, n)]
    equal_runs = [(0, 1, 0)]
    t1 = time.monotonic()
    with lane_bus.git_deadline(t1 + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._ops_overlap_worker_indexed(
                set(), w_rep, {}, 1, 1, s_head, equal_runs, cand_ops, norm_set_fn=set,
            )
    assert (time.monotonic() - t1) < 0.05


def test_git_fallback_normalizes_repeated_runs_and_refuses_cr_only_and_bounds_worker_prep(tmp_path, monkeypatch):
    # 1. Base AABABBB, worker XAXAXXX + 2,005 Z lines (triggers Git fallback), unrelated main AABXBBB -> False.
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"src/gn.c": "".join(f"{c}\n" for c in "AABABBB")}, "base")
    _git(repo, "checkout", "-q", "-b", "w-gn", base)
    w_sha = _commit(
        repo,
        {"src/gn.c": "".join(f"{c}\n" for c in "XAXAXXX") + "Z\n" * (lane_bus.ALIGN_MAX_EDITS + 5)},
        "worker over-budget",
    )
    _git(repo, "checkout", "-q", "main")
    m_sha = _commit(repo, {"src/gn.c": "".join(f"{c}\n" for c in "AABXBBB")}, "unrelated main")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_sha, base, "src/gn.c", {}, base, w_sha, strip_empty=True,
    ) is False

    # 2. CR-only over-budget blob must raise AlignBudgetError (indeterminate), never silently lose edits.
    cr_base = b"".join(f"r{i}\r".encode() for i in range(lane_bus.ALIGN_MAX_EDITS + 15))
    cr_work = b"".join(f"w{i}\r".encode() for i in range(lane_bus.ALIGN_MAX_EDITS + 15))
    (repo / "src/cr.c").write_bytes(cr_base)
    _git(repo, "add", "src/cr.c")
    _git(repo, "commit", "-q", "-m", "cr base")
    cr_b = _git(repo, "rev-parse", "HEAD")
    (repo / "src/cr.c").write_bytes(cr_work)
    _git(repo, "add", "src/cr.c")
    _git(repo, "commit", "-q", "-m", "cr work")
    cr_w = _git(repo, "rev-parse", "HEAD")
    with pytest.raises(lane_bus.AlignBudgetError, match="non-LF"):
        lane_bus._single_path_overlaps_delta_git(repo, cr_w, cr_b, "src/cr.c", cr_b, cr_w, strip_empty=True)

    # 3. Worker-side million-line replacement hunk in Git fallback must abort INSIDE worker profile prep
    #    (after all 3 diff calls and all 3 normalizations, before _ops_overlap_worker_indexed is entered).
    n = 1_000_000
    state = {"diff_calls": 0, "prep_accesses": 0, "matcher_called": False}

    class _TrackedLines(list):
        def __getitem__(self, idx):
            state["prep_accesses"] += 1
            return super().__getitem__(idx)

    w_head = _TrackedLines(f"w_{i}\n" for i in range(n))

    def _fake_diff(r, ra, rb, p, la, lb, ignore_cr=False, work_ctr=None):
        state["diff_calls"] += 1
        if ra == "wb" and rb == "sb":
            return [("equal", 0, la, 0, lb)]
        return [("replace", 0, la, 0, lb)]

    real_monotonic = time.monotonic

    def _clock():
        # Stay before deadline through line-ending validation, all 3 diffs, and all 3 normalizations;
        # expire only once worker-head lines are actually read during worker profile prep.
        if state["prep_accesses"] > 0:
            return 100.0
        return 10.0

    def _forbid_matcher(*args, **kwargs):
        state["matcher_called"] = True
        raise AssertionError("matcher should never be reached when worker prep expires")

    monkeypatch.setattr(
        lane_bus, "_git_blob_lines",
        lambda r, rev, p, keepends=True: (True, w_head if rev == "wh" else ["x\n"]),
    )
    monkeypatch.setattr(lane_bus, "_git_diff_opcodes_for_revs", _fake_diff)
    monkeypatch.setattr(lane_bus, "_ops_overlap_worker_indexed", _forbid_matcher)
    monkeypatch.setattr(lane_bus.time, "monotonic", _clock)
    with lane_bus.git_deadline(50.0):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._single_path_overlaps_delta_git(Path("."), "sh", "sb", "big.c", "wb", "wh", strip_empty=False)
    monkeypatch.setattr(lane_bus.time, "monotonic", real_monotonic)
    assert state["diff_calls"] == 3 and state["prep_accesses"] > 0 and state["matcher_called"] is False


def test_git_fallback_refuses_non_cr_record_separators(tmp_path):
    """Form feed, vertical tab, and Unicode line/paragraph separators must raise AlignBudgetError
    rather than corrupting Git LF coordinates into false overlap."""
    for name, sep in (("ff", "\f"), ("vt", "\v"), ("ls", "\u2028")):
        sub = tmp_path / name
        sub.mkdir()
        repo = _init_repo(sub)
        base = _commit(repo, {"src/s.c": f"a{sep}b\nc\n"}, "base")
        _git(repo, "checkout", "-q", "-b", f"w-{name}", base)
        w_sha = _commit(
            repo,
            {"src/s.c": f"a{sep}b\ny\n" + "Z\n" * (lane_bus.ALIGN_MAX_EDITS + 5)},
            "worker",
        )
        _git(repo, "checkout", "-q", "main")
        m_sha = _commit(repo, {"src/s.c": f"a{sep}b\nq\n"}, "unrelated main")
        with pytest.raises(lane_bus.AlignBudgetError, match="non-LF"):
            lane_bus._single_path_overlaps_delta_mode(
                repo, m_sha, base, "src/s.c", {}, base, w_sha, strip_empty=True,
            )


def test_blank_line_projection_refines_coalesced_replace_both_sides_of_limit(tmp_path):
    """Base A\\n\\n\\nC\\nB\\n, worker \\n\\nA\\nX\\nB\\n, unrelated main X\\n\\n\\nC\\nB\\n must return False
    both below and above ALIGN_MAX_EDITS (Git fallback must not coalesce [A, C] -> [A, X])."""
    for over_limit in (False, True):
        sub = tmp_path / ("over" if over_limit else "under")
        sub.mkdir()
        repo = _init_repo(sub)
        base = _commit(repo, {"src/bl.c": "A\n\n\nC\nB\n"}, "base")
        _git(repo, "checkout", "-q", "-b", "w", base)
        extra = "Z\n" * (lane_bus.ALIGN_MAX_EDITS + 5) if over_limit else ""
        w_sha = _commit(repo, {"src/bl.c": "\n\nA\nX\nB\n" + extra}, "worker")
        _git(repo, "checkout", "-q", "main")
        m_sha = _commit(repo, {"src/bl.c": "X\n\n\nC\nB\n"}, "unrelated main")
        assert lane_bus._single_path_overlaps_delta_mode(
            repo, m_sha, base, "src/bl.c", {}, base, w_sha, strip_empty=True,
        ) is False


def test_normalize_equal_runs_aborts_on_zero_displacement_deadline():
    """Fragmented zero-displacement alternating opcodes must still check the deadline and abort promptly."""
    n = 100_000
    a = ["a"] * (2 * n)
    b = ["a"] * (2 * n)
    ops = []
    for i in range(0, 2 * n, 2):
        ops.append(("replace", i, i + 1, i, i + 1))
        ops.append(("equal", i + 1, i + 2, i + 1, i + 2))
    t0 = time.monotonic()
    with lane_bus.git_deadline(t0 + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._normalize_equal_runs(a, b, ops)
    assert (time.monotonic() - t0) < 0.05


def test_git_fallback_shares_work_budget_between_prep_and_matching(monkeypatch):
    """Two disjoint 1,000,001-line replacements (worker prep + candidate matching) exceed the single
    2,000,000-step shared budget and must raise AlignBudgetError instead of returning False."""
    half = (lane_bus.ALIGN_MAX_WORK // 2) + 1
    w_head = [f"w_{i}\n" for i in range(half)]
    s_head = [f"s_{i}\n" for i in range(half)]
    base_lines = ["b\n"] * 4

    def _fake_blob(r, rev, p, keepends=True):
        if rev == "wh":
            return (True, w_head)
        if rev == "sh":
            return (True, s_head)
        return (True, base_lines)

    def _fake_diff(r, ra, rb, p, la, lb, ignore_cr=False, work_ctr=None):
        if ra == "wb" and rb == "wh":
            return [("replace", 0, 1, 0, lb), ("equal", 1, la, lb, lb)]
        if ra == "wb" and rb == "sb":
            return [("equal", 0, la, 0, lb)]
        # Candidate replaces a disjoint base line with half new lines.
        return [("equal", 0, 2, 0, 2), ("replace", 2, 3, 2, lb)]

    monkeypatch.setattr(lane_bus, "_git_blob_lines", _fake_blob)
    monkeypatch.setattr(lane_bus, "_git_diff_opcodes_for_revs", _fake_diff)
    with pytest.raises(lane_bus.AlignBudgetError, match="work limit"):
        lane_bus._single_path_overlaps_delta_git(Path("."), "sh", "sb", "shared.c", "wb", "wh", strip_empty=False)


def test_post_normalization_replace_refinement_both_sides_of_limit(tmp_path):
    """Base [A,B,blank,blank,B,C,D], worker [A,blank,blank,B,B,X,D], main [A,B,blank,blank,X,C,D]
    must return False both below and above ALIGN_MAX_EDITS even after equal-run normalization shifts B."""
    for over_limit in (False, True):
        sub = tmp_path / ("over" if over_limit else "under")
        sub.mkdir()
        repo = _init_repo(sub)
        base = _commit(repo, {"src/nr.c": "A\nB\n\n\nB\nC\nD\n"}, "base")
        _git(repo, "checkout", "-q", "-b", "w", base)
        extra = "Z\n" * (lane_bus.ALIGN_MAX_EDITS + 5) if over_limit else ""
        w_sha = _commit(repo, {"src/nr.c": "A\n\n\nB\nB\nX\nD\n" + extra}, "worker")
        _git(repo, "checkout", "-q", "main")
        m_sha = _commit(repo, {"src/nr.c": "A\nB\n\n\nX\nC\nD\n"}, "unrelated main")
        assert lane_bus._single_path_overlaps_delta_mode(
            repo, m_sha, base, "src/nr.c", {}, base, w_sha, strip_empty=True,
        ) is False


def test_decode_blob_bounds_unterminated_line_and_finalization_deadline(monkeypatch):
    """A huge unterminated blob (> ALIGN_MAX_CARRY_CHARS) fails closed with AlignBudgetError promptly,
    and a deadline expiring during finalization raises TimeoutExpired instead of returning."""
    huge = b"a" * (lane_bus.ALIGN_MAX_CARRY_CHARS + 100_000)
    t0 = time.monotonic()
    with pytest.raises(lane_bus.AlignBudgetError, match="unterminated line"):
        lane_bus._decode_blob_lines_bounded(huge, keepends=True)
    assert (time.monotonic() - t0) < 0.05

    # Under a deadline that expires right as finalization completes, _decode_blob_lines_bounded must raise.
    ticks = {"n": 0}
    real_monotonic = time.monotonic

    def _clock():
        ticks["n"] += 1
        # Allow entry + 1 chunk check, expire at finalization check.
        return 10.0 if ticks["n"] <= 2 else 100.0

    monkeypatch.setattr(lane_bus.time, "monotonic", _clock)
    with lane_bus.git_deadline(50.0):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._decode_blob_lines_bounded(b"hello world", keepends=True)
    monkeypatch.setattr(lane_bus.time, "monotonic", real_monotonic)


def test_indexed_matcher_checks_deadline_during_index_construction(monkeypatch):
    """Constructing run_starts / rep_starts / ins_keys must check the deadline incrementally and stop
    partway through traversal instead of consuming all entries before checking."""
    n = 60_000
    seen = {"runs": 0}

    class _TrackedRuns:
        def __iter__(self):
            for i in range(n):
                seen["runs"] += 1
                yield (i * 2, i * 2 + 1, 0)

    real_monotonic = time.monotonic

    def _clock():
        return 100.0 if seen["runs"] >= lane_bus.ALIGN_DEADLINE_STRIDE else 10.0

    monkeypatch.setattr(lane_bus.time, "monotonic", _clock)
    with lane_bus.git_deadline(50.0):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._ops_overlap_worker_indexed(
                set(), [], {}, n * 2, n * 2, ["x"], _TrackedRuns(), [], norm_set_fn=set,
            )
    monkeypatch.setattr(lane_bus.time, "monotonic", real_monotonic)
    assert lane_bus.ALIGN_DEADLINE_STRIDE <= seen["runs"] < n


def test_post_shift_interior_equal_refinement_both_sides_of_limit(tmp_path):
    """Base [A,B,C,blank,blank,blank,B,C,D,E], worker [A,blank,blank,blank,B,C,X,C,Y,E],
    main [A,B,C,blank,blank,blank,B,X,D,E] must return False both below and above ALIGN_MAX_EDITS
    because post-shift Myers refinement recovers the interior unchanged C."""
    for over_limit in (False, True):
        sub = tmp_path / ("over" if over_limit else "under")
        sub.mkdir()
        repo = _init_repo(sub)
        base = _commit(repo, {"src/in.c": "A\nB\nC\n\n\n\nB\nC\nD\nE\n"}, "base")
        _git(repo, "checkout", "-q", "-b", "w", base)
        extra = "Z\n" * (lane_bus.ALIGN_MAX_EDITS + 5) if over_limit else ""
        w_sha = _commit(repo, {"src/in.c": "A\n\n\n\nB\nC\nX\nC\nY\nE\n" + extra}, "worker")
        _git(repo, "checkout", "-q", "main")
        m_sha = _commit(repo, {"src/in.c": "A\nB\nC\n\n\n\nB\nX\nD\nE\n"}, "unrelated main")
        assert lane_bus._single_path_overlaps_delta_mode(
            repo, m_sha, base, "src/in.c", {}, base, w_sha, strip_empty=True,
        ) is False


def test_decode_blob_carry_limit_applies_per_record_not_per_chunk():
    """A 1,040,000-char record below ALIGN_MAX_CARRY_CHARS must decode identically regardless of
    leading chunk offset or 20,000 trailing blank lines."""
    long_rec = b"x" * 1_040_000 + b"\n"
    for prefix_n, suffix_n in ((0, 0), (10_000, 0), (10_000, 20_000), (65_500, 20_000)):
        blob = (b"\n" * prefix_n) + long_rec + (b"\n" * suffix_n)
        lines = lane_bus._decode_blob_lines_bounded(blob, keepends=True)
        assert len(lines) == prefix_n + 1 + suffix_n
        assert len(lines[prefix_n]) == len(long_rec)


def test_git_diff_parser_aborts_incrementally_under_deadline(tmp_path):
    """Streaming git diff on a real large patch aborts promptly under a tight deadline and reaps its child."""
    repo = _init_repo(tmp_path)
    n = 250_000
    a_sha = _commit(repo, {"src/huge.c": "a\n" * n}, "a")
    b_sha = _commit(repo, {"src/huge.c": "b\n" * n}, "b")
    t0 = time.monotonic()
    with lane_bus.git_deadline(t0 + 0.002):
        with pytest.raises((subprocess.TimeoutExpired, lane_bus.AlignBudgetError)):
            lane_bus._git_diff_opcodes_for_revs(repo, a_sha, b_sha, "src/huge.c", n, n)
    assert (time.monotonic() - t0) < 0.25


def test_long_common_prefix_lines_intern_fast_and_bound_work():
    """1,001 lines with identical 32 KiB prefixes must intern and align quickly (<< 4.4s)."""
    prefix = "x" * 32_768
    a = [f"{prefix}_{i}" for i in range(1_001)]
    b = [f"{prefix}_{i}" for i in range(1_001)]
    b[500] = f"{prefix}_DIFF"
    t0 = time.monotonic()
    ops = lane_bus._line_opcodes(a, b)
    elapsed = time.monotonic() - t0
    assert ("replace", 500, 501, 500, 501) in ops
    assert elapsed < 0.5


def test_short_circuit_set_intersection_and_cached_git_worker_profile(tmp_path, monkeypatch):
    """1) Large intersecting sets return immediately on first hit; disjoint sets poll deadline.
    2) Over-budget worker profile is computed and cached ONCE across multiple candidate commits."""
    n = 200_000
    shared = "common_line"
    s_head = [shared] + [f"s_{i}" for i in range(n - 1)]
    w_rep = [(0, 1, {shared} | {f"w_{i}" for i in range(n - 1)})]
    cand_ops = [("replace", 0, 1, 0, n)]
    equal_runs = [(0, 1, 0)]
    t0 = time.monotonic()
    assert lane_bus._ops_overlap_worker_indexed(
        set(), w_rep, {}, 1, 1, s_head, equal_runs, cand_ops, norm_set_fn=set,
    ) is True
    assert (time.monotonic() - t0) < 0.5

    # Disjoint large sets must abort promptly on a 1 ms deadline during membership scan.
    s_head_disj = [f"s_{i}" for i in range(n)]
    w_rep_disj = [(0, 1, {f"w_{i}" for i in range(n)})]
    t1 = time.monotonic()
    with lane_bus.git_deadline(t1 + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._ops_overlap_worker_indexed(
                set(), w_rep_disj, {}, 1, 1, s_head_disj, equal_runs, cand_ops, norm_set_fn=set,
            )
    assert (time.monotonic() - t1) < 0.1

    # Multi-commit scan over an over-budget worker file must run _git_worker_delta_profile ONCE.
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"src/big.c": "top\nmid\nbot\n"}, "base")
    _git(repo, "checkout", "-q", "-b", "w-cache", base)
    w_sha = _commit(
        repo,
        {"src/big.c": "top\nmid\nbot\n" + "".join(f"w_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 10))},
        "worker big",
    )
    _git(repo, "checkout", "-q", "main")
    m1 = _commit(repo, {"src/big.c": "top_1\nmid\nbot\n"}, "m1")
    m2 = _commit(repo, {"src/big.c": "top_2\nmid\nbot\n"}, "m2")
    m3 = _commit(repo, {"src/big.c": "top_3\nmid\nbot\n"}, "m3")

    calls = {"worker_git": 0}
    orig_git_worker = lane_bus._git_worker_delta_profile

    def _counting_git_worker(*args, **kwargs):
        calls["worker_git"] += 1
        return orig_git_worker(*args, **kwargs)

    monkeypatch.setattr(lane_bus, "_git_worker_delta_profile", _counting_git_worker)
    profiles: dict = {}
    for sha, parent in ((m1, base), (m2, m1), (m3, m2)):
        assert lane_bus._single_path_overlaps_delta_mode(
            repo, sha, parent, "src/big.c", profiles, base, w_sha, strip_empty=True,
        ) is False
    assert calls["worker_git"] == 1 and "src/big.c" in profiles


def test_prepare_lines_and_prefix_map_poll_deadline_by_bytes():
    """3,500 whitespace-only 32 KiB lines must abort promptly on a 1 ms deadline in both
    _prepare_lines and _norm_prefix_map instead of polling only by line count."""
    lines = [" " * 32_768 + "\n"] * 3_500
    t0 = time.monotonic()
    with lane_bus.git_deadline(t0 + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._prepare_lines(lines, strip_empty=True, strip_eol=True)
    assert (time.monotonic() - t0) < 0.05

    t1 = time.monotonic()
    with lane_bus.git_deadline(t1 + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._norm_prefix_map(lines)
    assert (time.monotonic() - t1) < 0.05


def test_git_fallback_preserves_disjoint_replacements_across_blank_line(tmp_path):
    """Two disjoint 600-line replacements separated by one unchanged blank line (2,400 total edits)
    must not fail with AlignBudgetError when coalesced in _translate_ops_to_norm."""
    repo = _init_repo(tmp_path)
    base_txt = (
        "".join(f"old_a_{i}\n" for i in range(600))
        + "\n"
        + "".join(f"old_b_{i}\n" for i in range(600))
        + "anchor_end\n"
    )
    work_txt = (
        "".join(f"new_a_{i}\n" for i in range(600))
        + "\n"
        + "".join(f"new_b_{i}\n" for i in range(600))
        + "anchor_end\n"
    )
    main_txt = (
        "".join(f"old_a_{i}\n" for i in range(600))
        + "\n"
        + "".join(f"old_b_{i}\n" for i in range(600))
        + "anchor_end_main\n"
    )
    base = _commit(repo, {"src/disj.c": base_txt}, "base")
    _git(repo, "checkout", "-q", "-b", "w-disj", base)
    w_sha = _commit(repo, {"src/disj.c": work_txt}, "worker")
    _git(repo, "checkout", "-q", "main")
    m_sha = _commit(repo, {"src/disj.c": main_txt}, "unrelated main")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_sha, base, "src/disj.c", {}, base, w_sha, strip_empty=True,
    ) is False


def test_decode_blob_resolves_cr_and_crlf_at_chunk_boundaries():
    """A 1,040,000-char record terminated by CR or CRLF followed by a 10,000-char record must decode
    identically at chunk-boundary offsets (8,574, 8,575, 8,576 leading newlines)."""
    for term in (b"\r", b"\r\n"):
        rec1 = b"x" * 1_040_000 + term
        rec2 = b"y" * 10_000 + b"\n"
        for lead in (8_574, 8_575, 8_576):
            blob = (b"\n" * lead) + rec1 + rec2
            lines = lane_bus._decode_blob_lines_bounded(blob, keepends=True)
            assert len(lines) == lead + 2
            assert len(lines[lead]) == len(rec1)
            assert len(lines[lead + 1]) == len(rec2)
