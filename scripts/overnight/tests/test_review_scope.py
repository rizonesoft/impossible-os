#!/usr/bin/env python3
"""Convergent review: a later pass counts the reviewer's own scoped level; a declared P1 always counts."""
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
import review_scope as rs  # noqa: E402  (scripts/ is not a package)


def test_a_declared_p1_always_counts_whatever_the_scoped_line_says():
    """Review of section 77, round 1 (P1): a response mixing a [P1] title with a parseable settled P3 was read
    as none. The reviewer's P1 is never set aside."""
    text = "- [critical] [P1] data loss (a.py:3)\n- [low] P3: [settled] a nit (b.py:1)\nHIGHEST: P1\nSCOPED-HIGHEST: none\n"
    assert rs.counted_level(text, "P1") == "P1"


def test_the_scoped_line_is_what_counts_for_p2_and_p3():
    assert rs.counted_level("- [high] P2: [settled] old (a.py:1)\nHIGHEST: P2\nSCOPED-HIGHEST: none\n", "P2") == "none"
    assert rs.counted_level("- [high] P2: [fix-range] new (a.py:1)\nHIGHEST: P2\nSCOPED-HIGHEST: P2\n", "P2") == "P2"
    assert rs.counted_level("HIGHEST: P2\n`SCOPED-HIGHEST: P3`\n", "P2") == "P3"
    assert rs.counted_level("HIGHEST: none\nSCOPED-HIGHEST: none\n", "none") == "none"


def test_the_scoped_line_is_read_like_highest():
    """Review of section 77, round 2: the companion renders the closing lines as a list, and a fenced example of
    the line is never the verdict."""
    rendered = "Next steps:\n- LENS adversarial: findings\n- HIGHEST: P2\n- SCOPED-HIGHEST: none\n"
    assert rs.counted_level(rendered, "P2") == "none"
    quoted = "The line looks like:\n```\nSCOPED-HIGHEST: none\n```\nHIGHEST: P2\n"
    assert rs.counted_level(quoted, "P2") == ""
    assert rs.counted_level(quoted + "SCOPED-HIGHEST: P2\n", "P2") == "P2"


def test_every_scoped_pass_owes_one_scoped_line_whatever_it_declared():
    """Review of section 77, round 2: a scoped pass ending at HIGHEST none (or P1, or on the deep tier) with no
    scoped line had earned a clean receipt."""
    assert rs.counted_level("- [high] P2: x (a.py:1)\nHIGHEST: P2\n", "P2") == ""
    assert rs.counted_level("HIGHEST: none\n", "none") == ""
    assert rs.counted_level("HIGHEST: P1\n", "P1") == ""
    assert rs.counted_level("HIGHEST: P2\n", "P2", deep=True) == ""
    assert rs.counted_level("HIGHEST: P2\nSCOPED-HIGHEST: P2\nSCOPED-HIGHEST: none\n", "P2") == ""
    assert rs.counted_level("SCOPED-HIGHEST: none\n", "") == ""


def test_the_deep_tier_counts_its_declared_level_and_is_told_to_report_settled_findings():
    assert rs.counted_level("HIGHEST: P2\nSCOPED-HIGHEST: none\n", "P2", deep=True) == "P2"
    deep = rs.prompt_paragraph("abc123", "def456", "/r/prev.out", deep=True)
    assert "settled code included" in deep and "only if it is a P1" not in deep
    assert "only if it is a P1" in rs.prompt_paragraph("abc123", "def456", "/r/prev.out")


def test_the_prompt_names_every_part_of_the_range_and_the_previous_pass():
    """Review of section 77, round 2: git diff <head> alone collapsed a staged edit the working file undoes."""
    text = rs.prompt_paragraph("abc123", "def456", "/r/prev.out")
    assert "git diff abc123 def456" in text and "git diff --cached def456" in text and "(git diff)" in text
    assert "/r/prev.out" in text and "untracked" in text and "SCOPED-HIGHEST: none" in text
    assert "report every finding" in rs.FIRST_PARAGRAPH
    assert rs.main(["--fix-from", "abc123"]) == 2      # a later pass never runs without the previous transcript


def test_a_scoped_level_worse_than_the_declared_one_is_incomplete():
    """Review of section 77, round 3: HIGHEST none with SCOPED-HIGHEST P2 had counted as none on the deep tier."""
    assert rs.counted_level("HIGHEST: none\nSCOPED-HIGHEST: P2\n", "none", deep=True) == ""
    assert rs.counted_level("HIGHEST: P3\nSCOPED-HIGHEST: P2\n", "P3") == ""
    assert rs.counted_level("HIGHEST: P1\nSCOPED-HIGHEST: P3\n", "P1") == "P1"   # a settled P1 still counts
