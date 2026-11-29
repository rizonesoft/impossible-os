#!/usr/bin/env python3
"""review_scope: the fix range of a convergent review pass, and the level that counts in it.

A section's first round and first performance pass review the whole section. Every later round, performance and
reconciliation pass reviews the fix range: what changed since the last reviewed candidate, each hunk widened by
MARGIN lines, plus untracked files. Code outside it was reviewed and has not changed since, so it is settled: a
finding there counts only when it is a P1, or when it sits where the previous pass of the section found a blocking
finding (an unfixed finding cannot hide in settled code). Kernel and boot sections are scoped in the prompt but
never filtered. Design: docs/specs/2026-11-29-convergent-review-design.md.

    python3 scripts/review_scope.py --first                                            # the first-pass paragraph
    python3 scripts/review_scope.py --fix-from OID                                     # a later pass's paragraph
    python3 scripts/review_scope.py --highest TRANSCRIPT --fix-from OID --declared P2 \\
        [--previous TRANSCRIPT] [--untracked-file F] [--blocking P1,P2]                   # the counted level
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import review_gates  # noqa: E402
import review_pin  # noqa: E402

MARGIN = 40
ORDER = ("P1", "P2", "P3")
HUNK_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+(?P<start>\d+)(?:,(?P<count>\d+))? @@")


def fix_ranges(root, fix_from, untracked=()):
    """{path: [(first, last)]} for the working tree against `fix_from`, each hunk widened by MARGIN lines; an
    untracked file is in range whole (first 1, last 0 meaning every line)."""
    out = subprocess.run(["git", "diff", "-U0", "--no-color", "--no-ext-diff", "--find-renames", fix_from, "--"],
                         cwd=str(root), capture_output=True, text=True, timeout=120)  # deadline: one git diff
    if out.returncode != 0:
        raise review_pin.Refused("the fix range cannot be read: git diff %s: %s" % (fix_from[:10], out.stderr.strip()))
    ranges, path = {}, None
    for line in out.stdout.splitlines():
        if line.startswith("+++ "):
            name = line[4:]
            path = None if name == "/dev/null" else name[2:] if name.startswith("b/") else name
            continue
        m = HUNK_RE.match(line)
        if m and path:
            start, count = int(m["start"]), int(m["count"] if m["count"] is not None else 1)
            last = start + max(count, 1) - 1
            ranges.setdefault(path, []).append((max(1, start - MARGIN), last + MARGIN))
    for name in untracked:
        if name:
            ranges[name] = [(1, 0)]
    return ranges


def _touches(ranges, path, a, b):
    for first, last in ranges.get(path, ()):
        if last == 0 or (a <= last and b >= first):
            return True
    return False


def counted_level(text, ranges, declared, previous_text="", blocking=("P1", "P2")):
    """The worst level that counts in a scoped pass, and the findings set aside as settled.

    A declared `none` stays none. When the response declares a level but no finding line parses, the declared
    level counts: a format the parser does not know is never read as clean."""
    if declared == "none" or declared not in ORDER:
        return declared, []
    findings = review_gates.parse_findings(text)
    if not findings:
        return declared, []
    flagged = {}
    for f in review_gates.parse_findings(previous_text or ""):
        if f["level"] in blocking:
            for p, a, b in f["locs"]:
                flagged.setdefault(p, []).append((a, b))
    counted, settled = [], []
    for f in findings:
        if (f["level"] == "P1" or not f["locs"]
                or any(_touches(ranges, p, a, b) or _touches(flagged, p, a, b) for p, a, b in f["locs"])):
            counted.append(f)
        else:
            settled.append(f)
    if not counted:
        return "none", settled
    return min((f["level"] for f in counted), key=ORDER.index), settled


def prompt_paragraph(fix_from):
    return ("This is a convergent pass. Code reviewed in earlier passes and unchanged since is settled. This pass "
            "reviews the fix range: git diff %s (the working tree against the last reviewed candidate), each hunk "
            "with the code it sits in, and the untracked entries. Verify that every finding of the previous pass is "
            "fixed, and hunt the defects the fixes bring in or expose. In settled code report a finding only if it is "
            "a P1. Give every finding its file:line." % fix_from)


FIRST_PARAGRAPH = ("This is the section's first pass of its kind. Later passes review only the fixes and treat "
                   "everything else as settled, so report every finding you can find now, not the most important few.")


def _read(path):
    if not path:
        return ""
    try:
        return review_pin.read_final_response(path)
    except OSError as exc:
        raise review_pin.Refused("the transcript cannot be read: %s" % exc) from exc


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--fix-from")
    p.add_argument("--first", action="store_true", help="print the first-pass paragraph")
    p.add_argument("--root", default=".")
    p.add_argument("--untracked-file")
    p.add_argument("--highest", metavar="TRANSCRIPT")
    p.add_argument("--previous", metavar="TRANSCRIPT")
    p.add_argument("--declared")
    p.add_argument("--blocking", help="the blocking levels, comma-separated (default: the reviewer pin's)")
    args = p.parse_args(argv)
    try:
        if args.first:
            print(FIRST_PARAGRAPH)
            return 0
        if not args.fix_from:
            raise review_pin.Refused("--fix-from OID is needed")
        blocking = tuple(args.blocking.split(",")) if args.blocking else review_pin.load_pin()["blocking"]
        if not args.highest:
            print(prompt_paragraph(args.fix_from))
            return 0
        untracked = ()
        if args.untracked_file:
            untracked = tuple(Path(args.untracked_file).read_text(encoding="utf-8", errors="surrogateescape").splitlines())
        ranges = fix_ranges(args.root, args.fix_from, untracked)
        level, settled = counted_level(_read(args.highest), ranges, args.declared or "",
                                       _read(args.previous), blocking)
        print(level)
        for f in settled:
            print("settled: %s %s" % (f["level"], f["title"]), file=sys.stderr)
        return 0
    except (review_pin.Refused, OSError, subprocess.SubprocessError) as exc:
        print("review_scope: %s" % exc, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
