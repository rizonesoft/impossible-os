#!/usr/bin/env python3
"""Load scripts/overnight/<name>.py from the tree a hook judges, not from the tree the hook runs from.

A worktree commit or review is judged by its own classifier and receipt rules. Cached per tree. Falls back
to the hook's own tree only when the judged tree has no copy; a copy that is there but fails to load gives
None (the caller's conservative answer), never another tree's older rules."""
from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

_HOOK_TREE = Path(__file__).resolve().parents[2]
_CACHE: dict[tuple[str, str], object] = {}


def load(root: Path | str | None, name: str):
    bases = ([Path(root)] if root else []) + [_HOOK_TREE]
    for base in bases:
        key = (str(base), name)
        if key in _CACHE:
            return _CACHE[key]
        path = base / "scripts" / "overnight" / f"{name}.py"
        if not path.is_file():
            continue
        try:
            spec = importlib.util.spec_from_file_location(f"_tree_{name}_{abs(hash(str(base)))}", path)
            mod = importlib.util.module_from_spec(spec)
            here = str(path.parent)
            if here not in sys.path:
                sys.path.insert(0, here)          # receipts imports verify_tier from beside it
            spec.loader.exec_module(mod)
        except Exception:
            return None                           # fail-direction: the caller's conservative answer
        _CACHE[key] = mod
        return mod
    return None
