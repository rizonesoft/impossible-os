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


def prompt_paragraph(fix_from, previous=""):
    earlier = (" The previous pass of this kind is in %s: a finding it reported that this candidate has not fixed "
               "is in scope wherever it sits." % previous) if previous else ""
    return ("This is a convergent pass. Code reviewed in earlier passes and unchanged since is settled. The fix range "
            "is git diff %s (the working tree against the candidate the previous pass of this kind read): each change "
            "with the code it sits in, and the untracked entries.%s Verify every earlier finding is fixed and hunt the "
            "defects the fixes bring in or expose. Report a finding in settled code only if it is a P1. Mark each "
            "finding `[fix-range]` or `[settled]` after its level, and after the HIGHEST line add one line, "
            "`%s P1`, `%s P2`, `%s P3` or `%s none`: the worst level among the findings not marked settled."
            % (fix_from, earlier, SCOPED, SCOPED, SCOPED, SCOPED))


def scoped_declaration(text):
    """The level a response declares on its SCOPED-HIGHEST line, or "" when it declares none or two different."""
    found = set()
    for line in text.splitlines():
        parts = line.strip().strip("`").split()
        if len(parts) == 2 and parts[0] == SCOPED and parts[1] in ORDER + ("none",):
            found.add(parts[1])
    return found.pop() if len(found) == 1 else ""


def counted_level(text, declared):
    """The level that counts in a scoped pass: a declared P1, a declared none, else the scoped declaration.
    "" when the response gives no scoped level (the pass is incomplete, as a missing lens verdict makes it). The
    scoped level may be better than the declared one (findings placed in settled code) or, if the reviewer is
    inconsistent, worse; either way it is the reviewer's own count of what is in scope."""
    if declared in ("P1", "none"):
        return declared
    if declared not in ORDER:
        return ""
    return scoped_declaration(text)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--first", action="store_true")
    p.add_argument("--fix-from")
    p.add_argument("--previous", default="")
    p.add_argument("--highest", metavar="TRANSCRIPT")
    p.add_argument("--declared", default="")
    args = p.parse_args(argv)
    if args.first:
        print(FIRST_PARAGRAPH)
        return 0
    if args.highest:
        try:
            text = review_pin.read_final_response(args.highest)
        except (OSError, review_pin.Refused) as exc:
            print("review_scope: the transcript cannot be read: %s" % exc, file=sys.stderr)
            return 2
        level = counted_level(text, args.declared)
        if not level:
            print("review_scope: the review gave no `%s` line" % SCOPED, file=sys.stderr)
            return 1
        print(level)
        return 0
    if not args.fix_from:
        print("review_scope: give --first, --fix-from OID or --highest TRANSCRIPT", file=sys.stderr)
        return 2
    print(prompt_paragraph(args.fix_from, args.previous))
    return 0


if __name__ == "__main__":
    sys.exit(main())
