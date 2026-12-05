#!/usr/bin/env python3
"""review_scope: what a convergent review pass is told about its scope, and the level that counts in it.

A section's first round and first performance pass review the whole section and report everything. Every later
round, performance and reconciliation pass reviews its fix range: what changed since the last pass of the same
kind read the section. Code outside it was reviewed and has not changed since: it is settled. The reviewer, who
reads the diff anyway, places each finding in the fix range or in settled code and declares the worst level of the
ones that are not settled on a `SCOPED-HIGHEST:` line. A finding the previous pass reported that this candidate has
not fixed is never settled. Outside the kernel and boot tier that line is the level that counts; a declared P1
always counts. Design: docs/specs/2026-11-29-convergent-review-design.md.

The first version parsed each finding's file:line and matched it against git diff hunks; its first review found
that brittle in a dozen ways (absolute paths, renames, binaries, moved lines, partial parses), so the reviewer,
not a parser, places the finding.

    python3 scripts/review_scope.py --first                                    # the first-pass paragraph
    python3 scripts/review_scope.py --fix-from OID [--previous TRANSCRIPT]     # a later pass's paragraph
    python3 scripts/review_scope.py --highest TRANSCRIPT --declared P2         # the level that counts
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import review_pin  # noqa: E402  (scripts/ is not a package; the repo's tools import their siblings this way)

ORDER = ("P1", "P2", "P3")
SCOPED = "SCOPED-HIGHEST:"

FIRST_PARAGRAPH = ("This is the section's first pass of its kind. Later passes review only the fixes and treat "
                   "everything else as settled, so report every finding you can find now, not the most important few.")


def recheck_paragraph(previous):
    """The whole-section fallback's note when an earlier pass of this kind can still be read."""
    return ("This pass reviews the whole section and every finding counts: the previous pass of this kind cannot "
            "establish a fix range for this candidate and section base. That pass is in %s: verify that each of its "
            "findings is fixed in this candidate, and report any that is not." % previous)


def prompt_paragraph(fix_from, head, previous, deep=False):
    """A later pass's scope. `previous` is the transcript of the pass the range starts from, which the caller has
    checked is readable (without it the pass reviews the whole section instead)."""
    settled = ("This section is on the kernel and boot tier: report every finding you find, settled code included, "
               "at its real level, and count it in HIGHEST; nothing is set aside here."
               if deep else "Report a finding in settled code only if it is a P1.")
    return ("This is a convergent pass. Code reviewed in earlier passes and unchanged since is settled. The fix range "
            "is the committed change git diff %s %s, the index against it (git diff --cached %s), the working files "
            "against the index (git diff) and the untracked entries, each change with the code it sits in. The "
            "previous pass of this kind is in %s: a finding it reported that this candidate has not fixed is in scope "
            "wherever it sits. Verify every earlier finding is fixed and hunt the defects the fixes bring in or "
            "expose. %s Mark each finding `[fix-range]` or `[settled]` after its level, and after the HIGHEST line "
            "add one line, `%s P1`, `%s P2`, `%s P3` or `%s none`: the worst level among the findings not marked "
            "settled." % (fix_from, head, head, previous, settled, SCOPED, SCOPED, SCOPED, SCOPED))


def follow_up_paragraph(todo, section, root="."):
    """The note for every pass of a review follow-up (a section with a `Spawned-by: section M (review)` line): it
    exists to fix the findings it lists, so each pass rechecks them wherever they sit. "" for any other section, or
    when the TODO cannot be read (the pass is then reviewed as an ordinary section)."""
    try:
        import review_spawn
        parent = review_spawn.section_parent(root, todo, section)
    except Exception:  # noqa: BLE001  fail-direction: no note is the ordinary section prompt
        return ""
    if parent is None:
        return ""
    return ("This section is a review follow-up of section %d: it exists to fix the findings listed as its items. "
            "Verify that each listed finding is fixed in this candidate; one that is not is in scope wherever it sits "
            "and counts at its own level." % parent)


def scoped_declaration(text):
    """The level a response declares on its SCOPED-HIGHEST line (review_pin.scoped_highest, the one reader)."""
    return review_pin.scoped_highest(text)


def counted_level(text, declared, deep=False, scoped=None):
    """The level that counts in a scoped pass, or "" when the pass is incomplete. Every scoped pass owes exactly
    one SCOPED-HIGHEST line, whatever it declared; a missing or conflicting one, or one worse than the declared
    level, is incomplete. Then a declared P1
    counts, the kernel and boot tier counts its declared level unfiltered, and elsewhere the scoped level counts
    (better than the declared one when findings sit in settled code)."""
    if declared not in ORDER + ("none",):
        return ""
    scoped = scoped_declaration(text) if scoped is None else scoped
    if not scoped:
        return ""
    # The scoped findings are a subset of all of them, so a scoped level worse than the declared one is a
    # contradiction, never a verdict (review of section 77, round 3: HIGHEST none with SCOPED-HIGHEST P2).
    rank = {"P1": 0, "P2": 1, "P3": 2, "none": 3}
    if rank[scoped] < rank[declared]:
        return ""
    if declared == "P1" or deep:
        return declared
    return scoped


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--first", action="store_true")
    p.add_argument("--follow-up", nargs=2, metavar=("TODO", "SECTION"), help="the review follow-up note, or nothing")
    p.add_argument("--recheck", metavar="TRANSCRIPT", help="the whole-section fallback's note")
    p.add_argument("--fix-from")
    p.add_argument("--previous", default="")
    p.add_argument("--head", default="HEAD")
    p.add_argument("--deep", action="store_true")
    p.add_argument("--highest", metavar="TRANSCRIPT")
    p.add_argument("--declared", default="")
    p.add_argument("--scoped", help="the SCOPED-HIGHEST level already read (review_pin --verdicts --scoped-file); "
                   "then no transcript is read")
    args = p.parse_args(argv)
    if args.first:
        print(FIRST_PARAGRAPH)
        return 0
    if args.follow_up:
        note = follow_up_paragraph(*args.follow_up)
        if note:
            print(note)
        return 0
    if args.recheck:
        print(recheck_paragraph(args.recheck))
        return 0
    if args.highest or args.scoped is not None:
        if args.scoped is not None:
            level = counted_level("", args.declared, args.deep, args.scoped)
        else:
            try:
                text = review_pin.read_final_response(args.highest)
            except (OSError, review_pin.Refused) as exc:
                print("review_scope: the transcript cannot be read: %s" % exc, file=sys.stderr)
                return 2
            level = counted_level(text, args.declared, args.deep)
        if not level:
            print("review_scope: the review gave no `%s` line" % SCOPED, file=sys.stderr)
            return 1
        print(level)
        return 0
    if not args.fix_from:
        print("review_scope: give --first, --fix-from OID or --highest TRANSCRIPT", file=sys.stderr)
        return 2
    if not args.previous:
        print("review_scope: a later pass needs --previous TRANSCRIPT (without it, review the whole section)",
              file=sys.stderr)
        return 2
    print(prompt_paragraph(args.fix_from, args.head, args.previous, args.deep))
    return 0


if __name__ == "__main__":
    sys.exit(main())
