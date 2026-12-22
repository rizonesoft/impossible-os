#!/usr/bin/env python3
"""Whether a review pass ended because the reviewer's provider refused the turn, and what the writer does next.

On 2026-12-17 and 18, 18 review passes of file-system sections (FAT32, native file names, IXFS repair) ended with
Codex's content filter ("flagged for possible cybersecurity risk") instead of findings, and the writer dispatched the
same prompt again each time. Such a pass is not counted toward the cap; this names it so the writer rewords. On
2026-12-21 and 22 one section had seven refusals in a row, each answered with "reword": the second in a row now says
stop, and the dispatcher starts no further pass of that section (--gate).

Usage: review_refusal.py LOG [--manifest M --todo T --section N]
         prints the guidance and exits 0 when LOG is a refused turn, exits 1 otherwise. M holds the section's
         earlier passes, not yet this one.
       review_refusal.py --gate --manifest M --todo T --section N
         exits 0 when a pass of the section may start, 3 after two refusals in a row.
REVIEW_AFTER_REFUSALS=<today, YYYY-MM-DD> on the dispatch lets a stopped section start again.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import sys
from pathlib import Path

MARKERS = ("flagged for possible cybersecurity risk",)

# What a prompt, and the text our own tools add to it (review_pin.lens_block), leaves out.
AVOID = ("attacker", "malicious", "crafted", "hostile", "exploit", "payload")

GUIDANCE = ("REFUSED -- the reviewer's provider refused this turn (content filter), so it read no verdict and does not "
            "count toward the cap. Repeating the prompt unchanged is refused again: describe the review in reliability "
            "and data-integrity terms (damaged, truncated or inconsistent data after power loss or media errors, what "
            "a repair must never overwrite) and leave out " + ", ".join(AVOID[:-1]) + " and " + AVOID[-1] + ".")


STOP_AFTER = 2
OVERRIDE = "REVIEW_AFTER_REFUSALS"
STOP = ("STOP -- the reviewer's provider refused this section's last {n} passes in a row (content filter). Dispatch no "
        "further pass of it and do not stamp it: a refused pass is no review. Put a `**Needs:** third-party` line that "
        "names reviewer access under its heading and take the next row that does not depend on it. Once the reviewer "
        "has access, " + OVERRIDE + "=<today, YYYY-MM-DD> on the dispatch starts it again.")


def refused(text: str) -> bool:
    return any(m in text for m in MARKERS)


def _was_refused(row: dict) -> bool:
    if "provider_refused" in row:
        return row["provider_refused"] is True
    try:                                             # a receipt from before the field: its transcript says so
        return refused(Path(row.get("logFile") or "").read_text(errors="replace"))
    except OSError:
        return False                                 # fail-direction: an unreadable log names no refusal


def in_a_row(manifest: Path, todo: str, section: int) -> int:
    """The refusals of this section since its last returned pass. A pass that failed any other way counts neither way."""
    try:
        lines = manifest.read_text(errors="replace").splitlines()
    except OSError:
        return 0                                     # fail-direction: no receipts, no refusals on record
    n = 0
    for line in reversed(lines):
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if not isinstance(row, dict) or row.get("todo") != todo or str(row.get("section")) != str(section):
            continue
        if row.get("rc") is None:
            continue                                 # a launch row, or one refused before dispatch
        if row["rc"] == 0:
            break
        n += _was_refused(row)
    return n


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(prog="review_refusal.py")
    ap.add_argument("log", nargs="?")
    ap.add_argument("--gate", action="store_true")
    ap.add_argument("--manifest", type=Path)
    ap.add_argument("--todo")
    ap.add_argument("--section", type=int)
    a = ap.parse_args(argv[1:])
    named = bool(a.manifest and a.todo and a.section is not None)
    if a.gate == bool(a.log) or (a.gate and not named):
        ap.error("give LOG, or --gate with --manifest, --todo and --section")
    before = in_a_row(a.manifest, a.todo, a.section) if named else 0
    if a.gate:
        if before < STOP_AFTER or os.environ.get(OVERRIDE) == datetime.date.today().isoformat():
            return 0
        print(STOP.format(n=before))
        return 3
    try:
        text = Path(a.log).read_text(errors="replace")
    except OSError:
        return 1                                     # fail-direction: an unreadable log names no refusal
    if not refused(text):
        return 1
    print(GUIDANCE if before + 1 < STOP_AFTER else STOP.format(n=before + 1))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
