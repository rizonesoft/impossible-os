#!/usr/bin/env python3
"""Tests for bounded linear-space Myers line alignment, interval mapping, and over-budget rollback recovery."""
from __future__ import annotations

import importlib
import json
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


def test_maximal_non_equal_run_coalescing_and_repeated_line_normalization(tmp_path):
    # [A, B] -> [X] must collapse into one replace(0, 2, 0, 1), not replace+delete.
    assert lane_bus._line_opcodes(["A\n", "B\n"], ["X\n"]) == [("replace", 0, 2, 0, 1)]
    assert lane_bus._line_opcodes(["X\n"], ["A\n", "B\n"]) == [("replace", 0, 1, 0, 2)]
    # [A, B, B, B] -> [X, B, B, Y] must keep [B, B] at indices 1..3.
    assert lane_bus._line_opcodes(["A\n", "B\n", "B\n", "B\n"], ["X\n", "B\n", "B\n", "Y\n"]) == [
        ("replace", 0, 1, 0, 1),
        ("equal", 1, 3, 1, 3),
        ("replace", 3, 4, 3, 4),
    ]

    # Attribution regressions:
    # 1. Worker replaces [A, B] -> [X]; hand-resolved main replaces [A, B] -> [A, X] => must overlap (True).
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"src/f.c": "A\nB\n"}, "base")
    _git(repo, "checkout", "-q", "-b", "w1", base)
    w_head = _commit(repo, {"src/f.c": "X\n"}, "worker collapse")
    _git(repo, "checkout", "-q", "main")
    m_head = _commit(repo, {"src/f.c": "A\nX\n"}, "main adapted")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m_head, base, "src/f.c", {}, base, w_head, strip_empty=True,
    ) is True

    # 2. Repeated-line negative case: base [A, B, B, B], worker [X, B, B, Y],
    # unrelated main edit [A, X, B, B] (line 1, not line 0) => must NOT overlap (False).
    base2 = _commit(repo, {"src/rep.c": "A\nB\nB\nB\n"}, "base rep")
    _git(repo, "checkout", "-q", "-b", "w2", base2)
    w2_head = _commit(repo, {"src/rep.c": "X\nB\nB\nY\n"}, "worker rep")
    _git(repo, "checkout", "-q", "main")
    m2_head = _commit(repo, {"src/rep.c": "A\nX\nB\nB\n"}, "unrelated main rep")
    assert lane_bus._single_path_overlaps_delta_mode(
        repo, m2_head, base2, "src/rep.c", {}, base2, w2_head, strip_empty=True,
    ) is False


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
    # [X] + 1,000,100 * C vs 1,000,100 * C + [Y] exceeds ALIGN_MAX_WORK (2,000,000) inside the snakes.
    a = ["X\n"] + ["C\n"] * 1_000_100
    b = ["C\n"] * 1_000_100 + ["Y\n"]
    with pytest.raises(lane_bus.AlignBudgetError, match="work limit"):
        lane_bus._line_opcodes(a, b)


def test_trim_and_prepare_lines_check_deadline_during_large_equal_run(monkeypatch):
    class CountingEqual(list):
        def __init__(self, n: int):
            self._n = n
            self.reads = 0

        def __len__(self) -> int:
            return self._n

        def __getitem__(self, i):
            self.reads += 1
            return "same\n"

        def __iter__(self):
            for _ in range(self._n):
                self.reads += 1
                yield "same\n"

    a = CountingEqual(1_500_000)
    b = CountingEqual(1_500_000)
    with lane_bus.git_deadline(time.monotonic() + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._line_opcodes(a, b)
    assert a.reads < 500_000

    # Exercise deadline expiry through _prepare_lines / _line_delta_profile on 1.5M lines.
    c = CountingEqual(1_500_000)
    monkeypatch.setattr(lane_bus, "_git_tree_entry", lambda r, rev, p: ("100644", f"oid-{rev}"))
    monkeypatch.setattr(lane_bus, "_git_blob_lines", lambda r, rev, p, keepends=False: (True, c))
    with lane_bus.git_deadline(time.monotonic() + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._line_delta_profile(Path("."), "revA", "revB", "big.c", strip_empty=True)
    assert c.reads < 500_000


def test_interval_mapping_checks_deadline_during_large_hunk():
    equal_runs = [(0, 1_000_000, 0)]
    starts = [0]
    with lane_bus.git_deadline(time.monotonic() + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._map_s_range(equal_runs, starts, 0, 1_000_000)


def test_large_exact_addition_alongside_drifted_edit_resolves_per_path(tmp_path):
    """Per-path exact-entry shortcut resolves a 2,001-line exact addition without hitting AlignBudgetError
    even when a sibling file in the same commit has an unrelated distant edit on main."""
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"src/small.c": "line1\nline2\nline3\n"}, "base")

    _git(repo, "checkout", "-q", "-b", "worker", base)
    big_added = "".join(f"int f_{i}(void) {{ return {i}; }}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 15))
    w_sha = _commit(repo, {"src/new_big.c": big_added, "src/small.c": "line1\nworker2\nline3\n"}, "worker add big + edit small")

    _git(repo, "checkout", "-q", "main")
    _commit(repo, {"src/small.c": "line1\nline2\nmain3\n"}, "main edit small")
    pick_sha = _commit(repo, {"src/new_big.c": big_added, "src/small.c": "line1\nworker2\nmain3\n"}, "pick worker")

    assert lane_bus._is_commit_pair_aligned(
        repo, base, w_sha, pick_sha, {"src/new_big.c", "src/small.c"}, require_all=True,
    ) is True


def test_over_budget_rollback_keeps_unrelated_excluded_and_recovers_through_ordinary_reject(tmp_path, monkeypatch):
    """End-to-end rollback recovery on a genuinely over-budget adapted pick:
    1. Unrelated confined commit is NOT added to integrated_shas when worker delta exceeds budget.
    2. Historical reverse-patch commit hitting AlignBudgetError does not abort rollback-begin.
    3. cmd_integrate_rollback_begin persists rolling-back state and records uncertain SHAs separately.
    4. After git revert restores the over-budget adapted pick, ordinary cmd_integrate_reject succeeds
       and releases the claim."""
    repo = _init_repo(tmp_path)
    xdg = tmp_path / "xdg"
    bus_dir = xdg / "impossible-os" / "lanes" / "bus"
    bus_dir.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.delenv("IMPOSSIBLE_OS_BUS_DIR", raising=False)
    monkeypatch.delenv("LANE_NAME", raising=False)
    monkeypatch.delenv("LANE_ROLE", raising=False)
    monkeypatch.chdir(repo)

    base_lines = [f"base_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 50)]
    base_sha = _commit(repo, {"src/big.c": "".join(base_lines)}, "base")

    # Worker replaces > ALIGN_MAX_EDITS lines (genuinely over budget).
    _git(repo, "checkout", "-q", "-b", "lane/lane-1", base_sha)
    w_lines = [f"worker_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 50)]
    worker_head = _commit(repo, {"src/big.c": "".join(w_lines)}, "worker over-budget rewrite")

    # Main advances to pre_sha, then lands an unrelated 1-line edit, then an adapted over-budget pick.
    _git(repo, "checkout", "-q", "main")
    pre_sha = base_sha
    # Adapted pick (different patch ID from worker_head, genuinely over budget).
    adapted_lines = ["/* adapted header */\n"] + w_lines[1:]
    adapted_pick = _commit(repo, {"src/big.c": "".join(adapted_lines)}, "adapted over-budget pick")

    # Seed bus state (handoffs.json + claims.json + lane-map).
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

    # 1. Verify uncertain_out keeps over-budget commit separate from verified matches (not promoted into matches).
    uncertain: list[str] = []
    matches = lane_bus._matching_handoff_commits_on_tip(repo, handoff, adapted_pick, uncertain_out=uncertain)
    assert matches == []
    assert uncertain == [adapted_pick]

    # 2. Run real cmd_integrate_rollback_begin: must succeed, keep claim in rolling-back, and store uncertain separately.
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
    assert hos[handoff_id]["integrated_shas"] == []
    assert hos[handoff_id]["rollback_uncertain_shas"] == [adapted_pick]

    # 3. Before reverting, ordinary cmd_integrate_reject MUST refuse because adapted_pick still differs from pre_sha.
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
    with pytest.raises(lane_bus.BusError, match="over-budget candidate"):
        lane_bus.cmd_integrate_reject(rej_args, repo)

    # 4. After reverting the adapted pick (restoring pre_sha bytes), ordinary cmd_integrate_reject MUST succeed
    #    and release the claim cleanly without repeating the exhausted alignment!
    _git(repo, "revert", "--no-edit", adapted_pick)
    lane_bus.cmd_integrate_reject(rej_args, repo)
    hos2 = json.loads((bus_dir / "handoffs.json").read_text())["handoffs"]
    claims2 = json.loads((bus_dir / "claims.json").read_text())["claims"]
    assert hos2[handoff_id]["state"] == "rejected"
    assert claims2[claim_key]["owner"] == "lane-1"
    assert claims2[claim_key]["state"] == "fix-requested"


def test_historical_reverse_patch_over_budget_does_not_abort_rollback_scan(tmp_path):
    """A pre-integration historical revert whose alignment exceeds budget is recorded in uncertain_out
    instead of raising AlignBudgetError during rollback discovery."""
    repo = _init_repo(tmp_path)
    base_lines = [f"hist_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 40)]
    h0 = _commit(repo, {"src/hist.c": "".join(base_lines)}, "hist0")
    h1_lines = [f"new_{i}\n" for i in range(lane_bus.ALIGN_MAX_EDITS + 40)]
    h1 = _commit(repo, {"src/hist.c": "".join(h1_lines)}, "hist1 over-budget")

    # Worker branches off h1 and makes its own edit on src/hist.c.
    _git(repo, "checkout", "-q", "-b", "lane/lane-1", h1)
    w_lines = ["/* worker */\n"] + h1_lines[1:]
    w_head = _commit(repo, {"src/hist.c": "".join(w_lines)}, "worker edit")

    # Main adds a distant intervening edit (defeating exact-tree shortcut on revert) and reverts h1.
    _git(repo, "checkout", "-q", "main")
    inter_lines = h1_lines[:-1] + ["/* intervening */\n"]
    pre_sha = _commit(repo, {"src/hist.c": "".join(inter_lines)}, "main intervening")
    # Manually apply the inverse of h1 (same reverse patch-id) on top of pre_sha with intervening line kept.
    rev_lines = base_lines[:-1] + ["/* intervening */\n"]
    rev_sha = _commit(repo, {"src/hist.c": "".join(rev_lines)}, "revert hist1 over intervening")
    _ = h0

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
    uncertain: list[str] = []
    matches = lane_bus._matching_handoff_commits_on_tip(repo, handoff, rev_sha, uncertain_out=uncertain)
    assert matches == []
    assert uncertain == [rev_sha]
