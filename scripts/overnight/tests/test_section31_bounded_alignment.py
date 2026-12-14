#!/usr/bin/env python3
"""Tests for bounded linear-space Myers line alignment, interval mapping, and over-budget rollback recovery."""
from __future__ import annotations

import importlib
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


def test_myers_reconstruction_and_minimality_against_dp_oracle():
    rng = random.Random(20261214)
    alphabet = ["a\n", "b\n", "c\n", "{\n", "}\n"]
    for _ in range(120):
        n = rng.randint(0, 25)
        m = rng.randint(0, 25)
        a = [rng.choice(alphabet) for _ in range(n)]
        b = [rng.choice(alphabet) for _ in range(m)]
        ops = lane_bus._line_opcodes(a, b)
        assert _apply_opcodes(a, b, ops) == b
        assert _edit_distance_from_ops(ops) == _exact_lcs_edit_distance(a, b)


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


def test_trim_checks_deadline_during_large_equal_run():
    class CountingEqual(list):
        def __init__(self, n: int):
            self._n = n
            self.reads = 0

        def __len__(self) -> int:
            return self._n

        def __getitem__(self, i):
            self.reads += 1
            return "same\n"

    a = CountingEqual(1_500_000)
    b = CountingEqual(1_500_000)
    # Give a 1 ms deadline; trimming must abort well before reading all 1.5M elements.
    with lane_bus.git_deadline(time.monotonic() + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._line_opcodes(a, b)
    assert a.reads < 500_000


def test_interval_mapping_checks_deadline_during_large_hunk():
    equal_runs = [(0, 1_000_000, 0)]
    starts = [0]
    with lane_bus.git_deadline(time.monotonic() + 0.001):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._map_s_range(equal_runs, starts, 0, 1_000_000)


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


def test_matching_handoff_commits_positive_and_negative_attribution_and_over_budget_recovery(tmp_path, monkeypatch):
    repo = _init_repo(tmp_path)
    # Repetitive 20,000-line file so sparse distant edits require bounded Myers, not a size cap.
    base_lines = ["{\n" if i % 2 == 0 else "}\n" for i in range(20004)]
    base_sha = _commit(repo, {"src/big.c": "".join(base_lines)}, "base")

    # Worker edits line 0 and line 20003 on a branch.
    _git(repo, "checkout", "-q", "-b", "lane/lane-1", base_sha)
    w_lines = ["/* worker top */\n"] + base_lines[1:-1] + ["/* worker bot */\n"]
    worker_head = _commit(repo, {"src/big.c": "".join(w_lines)}, "worker distant edits")

    # Main advances with an unrelated edit in the middle, then a hand-resolved pick of worker's change,
    # then an unrelated commit on the same file that does NOT carry worker's delta.
    _git(repo, "checkout", "-q", "main")
    m_lines = list(base_lines)
    m_lines[10000] = "/* main middle */\n"
    pre_sha = _commit(repo, {"src/big.c": "".join(m_lines)}, "main middle edit")

    # Negative attribution commit: touches src/big.c at line 5000 only (no overlap with worker's delta).
    neg_lines = list(m_lines)
    neg_lines[5000] = "/* unrelated main edit */\n"
    neg_sha = _commit(repo, {"src/big.c": "".join(neg_lines)}, "unrelated main edit")

    # Positive attribution commit: hand-resolved pick carrying worker's top+bot edits alongside main's edits.
    pos_lines = ["/* worker top */\n"] + neg_lines[1:-1] + ["/* worker bot */\n"]
    pos_sha = _commit(repo, {"src/big.c": "".join(pos_lines)}, "hand-resolved worker pick")

    handoff = {
        "handoff_id": "h-s31",
        "lane": "lane-1",
        "todo_file": "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
        "section": 31,
        "base_sha": base_sha,
        "head_sha": worker_head,
        "pre_integration_main_sha": pre_sha,
        "commits": [worker_head],
        "leased_paths": ["src/big.c"],
    }
    found = lane_bus._matching_handoff_commits_on_tip(repo, handoff, pos_sha)
    assert pos_sha in found
    assert neg_sha not in found

    # Over-budget recovery: when _commit_overlaps_worker_delta raises AlignBudgetError,
    # default mode propagates it while rollback recovery (conservative_on_budget=True) recovers
    # and includes the confined candidate commit instead of aborting.
    def _boom(*a, **kw):
        raise lane_bus.AlignBudgetError("synthetic work limit")

    monkeypatch.setattr(lane_bus, "_commit_overlaps_worker_delta", _boom)
    with pytest.raises(lane_bus.AlignBudgetError):
        lane_bus._matching_handoff_commits_on_tip(repo, handoff, pos_sha)
    recovered = lane_bus._matching_handoff_commits_on_tip(
        repo, handoff, pos_sha, conservative_on_budget=True,
    )
    assert pos_sha in recovered
