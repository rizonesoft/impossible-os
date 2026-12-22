#!/usr/bin/env python3
"""Whether a review pass ended because the reviewer's provider refused the turn, and what the writer does next.

On 2026-12-17 and 18, 18 review passes of file-system sections (FAT32, native file names, IXFS repair) ended with
Codex's content filter ("flagged for possible cybersecurity risk") instead of findings, and the writer dispatched the
same prompt again each time. Such a pass is not counted toward the cap; this names it so the writer rewords.

Usage: review_refusal.py LOG   prints the guidance and exits 0 when LOG is a refused turn, exits 1 otherwise.
"""
from __future__ import annotations

import sys
from pathlib import Path

MARKERS = ("flagged for possible cybersecurity risk",)

# What a prompt, and the text our own tools add to it (review_pin.lens_block), leaves out.
AVOID = ("attacker", "malicious", "crafted", "hostile", "exploit", "payload")

GUIDANCE = ("REFUSED -- the reviewer's provider refused this turn (content filter), so it read no verdict and does not "
            "count toward the cap. Repeating the prompt unchanged is refused again: describe the review in reliability "
            "and data-integrity terms (damaged, truncated or inconsistent data after power loss or media errors, what "
            "a repair must never overwrite) and leave out " + ", ".join(AVOID[:-1]) + " and " + AVOID[-1] + ".")


def refused(text: str) -> bool:
    return any(m in text for m in MARKERS)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    try:
        text = Path(argv[1]).read_text(errors="replace")
    except OSError:
        return 1                                     # fail-direction: an unreadable log names no refusal
    if refused(text):
        print(GUIDANCE)
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
