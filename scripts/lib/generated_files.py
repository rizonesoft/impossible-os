"""Shared classification of repository-generated statistics files.

Used by section_commit_gate.py, review_candidate.py, review_pin.py, review_spawn.py,
and lane_bus.py so every layer applies the exact same rule:
  - COUNT.md and docs/test-coverage/* are purely generated.
  - README.md is generated-only strictly when its bytes differ from HEAD only inside
    `<!-- project:<key> -->...<!-- /project -->` and `<!-- COUNT-BADGE:START -->...<!-- COUNT-BADGE:END -->`.
"""

from __future__ import annotations

import re

GENERATED_EXACT = frozenset({"COUNT.md"})
GENERATED_PREFIXES = ("docs/test-coverage/",)

_README_REGION_RE = re.compile(r"<!-- project:([a-z_]+) -->.*?<!-- /project -->", re.S)
_README_COUNT_BADGE_RE = re.compile(
    r"(<!-- COUNT-BADGE:START[^\n]*\n).*?(\n[^\n]*COUNT-BADGE:END)", re.S,
)


def is_pure_generated_path(path: str) -> bool:
    """True for files that are regenerated whole (never hand-edited)."""
    return path in GENERATED_EXACT or any(path.startswith(pref) for pref in GENERATED_PREFIXES)


def is_generated_candidate_path(path: str) -> bool:
    """True for paths that may appear in a generated-only dirty working tree."""
    return is_pure_generated_path(path) or path == "README.md"


def strip_readme_generated_regions(text: str) -> str:
    """Strip regenerated badge and project-metric regions from README text."""
    text = _README_COUNT_BADGE_RE.sub(lambda m: m.group(1) + m.group(2), text)
    return _README_REGION_RE.sub(lambda m: f"<!-- project:{m.group(1)} --><!-- /project -->", text)


def readme_only_regenerated_bytes(base_bytes: bytes, work_bytes: bytes) -> bool:
    """True iff `work_bytes` differs from `base_bytes` only inside generated README regions."""
    try:
        base_text = base_bytes.decode("utf-8")
        work_text = work_bytes.decode("utf-8")
    except UnicodeDecodeError:
        return False
    return strip_readme_generated_regions(base_text) == strip_readme_generated_regions(work_text)
