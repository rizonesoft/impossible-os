"""Shared classification of repository-generated statistics files.

Used by section_commit_gate.py, review_candidate.py, review_pin.py, review_spawn.py,
and lane_bus.py so every layer applies the exact same rule:
  - Only the exact generator outputs (`COUNT.md`, `docs/test-coverage/coverage.json`,
    `docs/test-coverage/coverage.md`) are pure generated files.
  - `README.md` is generated-only strictly when its working-tree bytes differ from HEAD
    only inside `<!-- project:<key> -->...<!-- /project -->` and
    `<!-- COUNT-BADGE:START -->...<!-- COUNT-BADGE:END -->`.
"""

from __future__ import annotations

import re

GENERATED_EXACT = frozenset({
    "COUNT.md",
    "docs/test-coverage/coverage.json",
    "docs/test-coverage/coverage.md",
})

_README_REGION_RE = re.compile(r"<!-- project:([a-z_]+) -->.*?<!-- /project -->", re.S)
_README_COUNT_BADGE_RE = re.compile(
    r"(<!-- COUNT-BADGE:START[^\n]*\n).*?(\n[^\n]*COUNT-BADGE:END)", re.S,
)


def is_pure_generated_path(path: str) -> bool:
    """True only for the exact files regenerated whole by post-commit/test stats."""
    return path in GENERATED_EXACT


def is_generated_candidate_path(path: str) -> bool:
    """True for paths that may appear in a verified generated-only dirty working tree."""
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


def worktree_is_clean(receipt, clean_worktree: str) -> bool:
    """Whether `receipt` reviewed a clean committed candidate:
    - `worktree_sha256 == clean_worktree`, OR
    - `dirty_overflow is False` with a non-empty `dirty_paths` list of strings AND:
      * when `generated_only_dirty` is present in `receipt`: it MUST be strictly `True`
        (explicit `False` or malformed values are ALWAYS rejected, never falling back),
        and every path must satisfy `is_generated_candidate_path`.
      * when `generated_only_dirty` is absent (pre-flag legacy receipt): every path must
        satisfy `is_pure_generated_path` (never an unverified historical `README.md`).
    """
    if not isinstance(receipt, dict):
        return False
    if str(receipt.get("worktree_sha256") or "").strip() == clean_worktree:
        return True
    if receipt.get("dirty_overflow") is not False:
        return False
    dirty = receipt.get("dirty_paths")
    if not isinstance(dirty, list) or not dirty or not all(isinstance(p, str) and p for p in dirty):
        return False
    if "generated_only_dirty" in receipt:
        flag = receipt.get("generated_only_dirty")
        if flag is not True:
            return False
        return all(is_generated_candidate_path(p) for p in dirty)
    return all(is_pure_generated_path(p) for p in dirty)
