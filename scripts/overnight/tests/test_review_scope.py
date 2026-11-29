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
    assert rs.counted_level("HIGHEST: none\n", "none") == "none"


def test_a_scoped_pass_with_no_or_a_conflicting_scoped_line_is_incomplete():
    assert rs.counted_level("- [high] P2: x (a.py:1)\nHIGHEST: P2\n", "P2") == ""
    assert rs.counted_level("HIGHEST: P2\nSCOPED-HIGHEST: P2\nSCOPED-HIGHEST: none\n", "P2") == ""
    assert rs.counted_level("SCOPED-HIGHEST: none\n", "") == ""


def test_the_prompt_names_the_range_the_previous_pass_and_the_line_owed():
    text = rs.prompt_paragraph("abc123", "/r/prev.out")
    assert "git diff abc123" in text and "/r/prev.out" in text and "SCOPED-HIGHEST: none" in text
    assert "is in scope wherever it sits" not in rs.prompt_paragraph("abc123", "")
    assert "report every finding" in rs.FIRST_PARAGRAPH
