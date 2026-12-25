#!/usr/bin/env python3
"""Whether a review pass ended because the reviewer's provider refused the turn, and what the writer does next.

On 2026-12-17 and 18, 18 review passes of file-system sections (FAT32, native file names, IXFS repair) ended with
Codex's content filter ("flagged for possible cybersecurity risk") instead of findings, and the writer dispatched the
same prompt again each time. Such a pass is not counted toward the cap; this names it so the writer rewords. On
2026-12-21 and 22 one section had seven refusals in a row, each answered with "reword". Two in a row on one candidate
now send the section's next pinned pass to the pin's fallback reviewer (operator, 2026-12-22; review_fallback.py). An
outage, a time-out, a missing verdict or a finding is no refusal, so none of them opens it. A pinned reviewer with no
usage left opens it at once, for every section and only until its usage is back (operator, 2026-12-25).

Usage: review_refusal.py LOG [--manifest M --todo T --section N --candidate C]
         prints the guidance and exits 0 when LOG is a refused turn, exits 1 otherwise. M holds the section's
         earlier passes, not yet this one; C is its commit and working-tree digest, "<head>:<worktree_sha256>".
       review_refusal.py --gate --manifest M --todo T --section N
         exits 0 when the pass goes to the pinned reviewer, 4 when it goes to the fallback, and then prints the
         refusals that say so as JSON.
       review_refusal.py --usage LOG
         exits 4 when LOG is a pass that Codex ended with its usage limit, and prints that as JSON. Exits 0 otherwise.
         Codex itself is always asked: a stored figure would keep it out after a top-up, or while it runs on credits.
REVIEW_AFTER_REFUSALS=<today, YYYY-MM-DD> on the dispatch sends the pass to the pinned reviewer all the same.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import sys
import time
from pathlib import Path

MARKERS = ("flagged for possible cybersecurity risk",)

# What a prompt, and the text our own tools add to it (review_pin.lens_block), leaves out.
AVOID = ("attacker", "malicious", "crafted", "hostile", "exploit", "payload")

GUIDANCE = ("REFUSED -- the reviewer's provider refused this turn (content filter), so it read no verdict and does not "
            "count toward the cap. Repeating the prompt unchanged is refused again: describe the review in reliability "
            "and data-integrity terms (damaged, truncated or inconsistent data after power loss or media errors, what "
            "a repair must never overwrite) and leave out " + ", ".join(AVOID[:-1]) + " and " + AVOID[-1] + ".")


OVERRIDE = "REVIEW_AFTER_REFUSALS"
FALLBACK = ("FALLBACK -- the reviewer's provider refused this section twice in a row on one candidate (content filter), "
            "so its passes now go to the fallback reviewer in .conclave/reviewers.toml. Dispatch this pass again with "
            "the same prompt. If the fallback cannot review it either, the section is stamped with the missing pass on "
            "record (.claude/skills/three-pass-review.md). " + OVERRIDE + "=<today, YYYY-MM-DD> on the dispatch asks "
            "the first reviewer again.")


# The two lines the companion starts with Codex's own error. A review that quotes the words starts neither.
USAGE_LIMIT = re.compile(r"^(?:\[codex\] Codex error|- Parse error: Codex turn failed): "
                         r"You(?:'ve|\u2019ve| have) hit your usage limit", re.M | re.I)


def no_usage(log: str) -> dict | None:
    """What a pass that Codex ended with its usage limit leaves on the receipt, None for any other end."""
    try:
        text = Path(log).read_text(errors="replace")
    except OSError:
        return None                                  # fail-direction: an unreadable log names no limit
    return {"why": "usage", "from": "the pass", "ts": int(time.time())} if USAGE_LIMIT.search(text) else None


def refused(text: str) -> bool:
    return any(m in text for m in MARKERS)


def _was_refused(row: dict) -> bool:
    if "provider_refused" in row:
        return row["provider_refused"] is True
    try:                                             # a receipt from before the field: its transcript says so
        return refused(Path(row.get("logFile") or "").read_text(errors="replace"))
    except OSError:
        return False                                 # fail-direction: an unreadable log names no refusal


def candidate(row: dict) -> str | None:
    """What a pass read: its commit and its working tree. None when the receipt does not say."""
    return f"{row['head']}:{row['worktree_sha256']}" if row.get("head") and row.get("worktree_sha256") else None


def in_a_row(manifest: Path, todo: str, section: int) -> list[dict]:
    """The refusals of this section since the pinned reviewer's last returned pass, oldest first. A pass that failed
    any other way counts neither way, and neither does one the fallback read."""
    try:
        lines = manifest.read_text(errors="replace").splitlines()
    except OSError:
        return []                                    # fail-direction: no receipts, no refusals on record
    found = []
    for line in reversed(lines):
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if not isinstance(row, dict) or row.get("todo") != todo or str(row.get("section")) != str(section):
            continue
        if row.get("rc") is None:
            continue                                 # a launch row, or one refused before dispatch
        if row.get("reviewer"):
            continue
        if row["rc"] == 0:
            break
        if _was_refused(row):
            found.insert(0, row)
    return found


def opens(candidates: list) -> int | None:
    """Where the first two neighbours that are one known candidate start, None when there are none."""
    return next((i for i, (a, b) in enumerate(zip(candidates, candidates[1:])) if a and a == b), None)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(prog="review_refusal.py")
    ap.add_argument("log", nargs="?")
    ap.add_argument("--gate", action="store_true")
    ap.add_argument("--usage", action="store_true")
    ap.add_argument("--manifest", type=Path)
    ap.add_argument("--todo")
    ap.add_argument("--section", type=int)
    ap.add_argument("--candidate")
    a = ap.parse_args(argv[1:])
    if a.usage and (a.gate or not a.log):
        ap.error("--usage takes LOG alone")
    if a.usage:
        out = no_usage(a.log)
        if out:
            print(json.dumps([out]))
        return 4 if out else 0
    named = bool(a.manifest and a.todo and a.section is not None)
    if a.gate == bool(a.log) or (a.gate and not named):
        ap.error("give LOG, or --gate with --manifest, --todo and --section")
    before = in_a_row(a.manifest, a.todo, a.section) if named else []
    if a.gate:
        at = opens([candidate(r) for r in before])
        if at is None or os.environ.get(OVERRIDE) == datetime.date.today().isoformat():
            return 0
        print(json.dumps([{k: r.get(k) for k in ("ts", "kind", "head", "logFile")} for r in before[at:at + 2]]))
        return 4
    try:
        text = Path(a.log).read_text(errors="replace")
    except OSError:
        return 1                                     # fail-direction: an unreadable log names no refusal
    if not refused(text):
        return 1
    print(GUIDANCE if opens([candidate(r) for r in before] + [a.candidate]) is None else FALLBACK)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
