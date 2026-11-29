#!/usr/bin/env python3
"""Convergent review: a later pass's level counts only what is in its fix range, a P1, or an unfixed finding."""
import os
import pathlib
import subprocess
import sys

import pytest

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
import review_scope as rs  # noqa: E402


@pytest.fixture(autouse=True)
def _own_git_config(monkeypatch):
    for key in [k for k in os.environ if k.startswith("GIT_")]:
        monkeypatch.delenv(key)
    monkeypatch.setenv("GIT_CONFIG_GLOBAL", os.devnull)
    monkeypatch.setenv("GIT_CONFIG_NOSYSTEM", "1")


def _git(root, *args):
    return subprocess.run(["git", *args], cwd=root, check=True, capture_output=True, text=True, timeout=30).stdout.strip()


@pytest.fixture
def repo(tmp_path):
    _git(tmp_path, "init", "-q")
    _git(tmp_path, "config", "user.email", "t@example.invalid")
    _git(tmp_path, "config", "user.name", "t")
    (tmp_path / "a.py").write_text("".join("line %d\n" % i for i in range(1, 301)))
    (tmp_path / "b.py").write_text("x\n")
    _git(tmp_path, "add", "-A")
    _git(tmp_path, "commit", "-qm", "base")
    reviewed = _git(tmp_path, "rev-parse", "HEAD")
    lines = (tmp_path / "a.py").read_text().splitlines(keepends=True)
    lines[199] = "fixed 200\n"                                       # the fix: line 200 only
    (tmp_path / "a.py").write_text("".join(lines))
    return tmp_path, reviewed


def _review(*findings, highest):
    return "\n".join(["Findings:"] + ["- [high] %s: %s (%s)" % f for f in findings] + ["HIGHEST: %s" % highest])


def test_the_fix_range_is_each_changed_hunk_widened_by_the_margin(repo):
    root, reviewed = repo
    ranges = rs.fix_ranges(root, reviewed, ["new.py"])
    assert ranges["a.py"] == [(200 - rs.MARGIN, 200 + rs.MARGIN)]
    assert ranges["new.py"] == [(1, 0)] and "b.py" not in ranges


def test_a_p2_in_settled_code_does_not_count(repo):
    root, reviewed = repo
    ranges = rs.fix_ranges(root, reviewed)
    text = _review(("P2", "an old edge case", "a.py:10"), ("P3", "a nit", "b.py:1"), highest="P2")
    level, settled = rs.counted_level(text, ranges, "P2")
    assert level == "none" and [f["title"] for f in settled] == ["an old edge case", "a nit"]


def test_a_finding_in_the_fix_range_or_a_p1_anywhere_counts(repo):
    root, reviewed = repo
    ranges = rs.fix_ranges(root, reviewed)
    assert rs.counted_level(_review(("P2", "the fix breaks", "a.py:205"), highest="P2"), ranges, "P2")[0] == "P2"
    assert rs.counted_level(_review(("P1", "data loss", "a.py:10"), highest="P1"), ranges, "P1")[0] == "P1"
    # A finding with no location cannot be placed, so it counts.
    assert rs.counted_level("- [high] P2: somewhere\nHIGHEST: P2", ranges, "P2")[0] == "P2"


def test_an_unfixed_finding_cannot_hide_in_settled_code(repo):
    """The writer left the previous pass's P2 at a.py:10 unfixed; the reviewer reports it again."""
    root, reviewed = repo
    ranges = rs.fix_ranges(root, reviewed)
    previous = _review(("P2", "the old edge case", "a.py:8-12"), highest="P2")
    again = _review(("P2", "the old edge case, still there", "a.py:10"), highest="P2")
    assert rs.counted_level(again, ranges, "P2", previous)[0] == "P2"
    # A P3 the previous pass found does not hold the stamp, so a repeat of it does not count.
    previous_p3 = _review(("P3", "a nit", "a.py:10"), highest="P3")
    assert rs.counted_level(again, ranges, "P2", previous_p3)[0] == "none"


def test_a_response_the_parser_cannot_read_keeps_its_declared_level(repo):
    root, reviewed = repo
    ranges = rs.fix_ranges(root, reviewed)
    assert rs.counted_level("Something is wrong.\nHIGHEST: P2", ranges, "P2") == ("P2", [])
    assert rs.counted_level("All clean.\nHIGHEST: none", ranges, "none") == ("none", [])


def test_an_unreadable_base_is_refused(repo):
    root, _reviewed = repo
    with pytest.raises(rs.review_pin.Refused):
        rs.fix_ranges(root, "0" * 40)
