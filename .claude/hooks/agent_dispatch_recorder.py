#!/usr/bin/env python3
"""PostToolUse: record the last Task/Agent dispatch for the WS1b gate.

State hook (warning-only; never exits 2). Writes
.claude/state/last-agent-dispatch.json atomically. A dispatch it cannot record
(no checkout, failed write) exits 1 with the reason, so the caller knows.
"""
from __future__ import annotations

import json
import os
import secrets
import subprocess
import sys
import time
from pathlib import Path


def _repo_root() -> Path | None:
    # The checkout the caller already resolved: the agy hook bridge and Claude Code both set it.
    env_dir = os.environ.get("CLAUDE_PROJECT_DIR", "").strip()
    if env_dir and (Path(env_dir) / ".claude").is_dir():
        return Path(env_dir)
    try:
        out = subprocess.check_output(
            ["git", "rev-parse", "--show-toplevel"],
            text=True, timeout=2, stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        return None
    return Path(out) if out else None


def _head_sha(root: Path) -> str:
    try:
        return subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=str(root),
            text=True, timeout=2, stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        return ""


def _write_atomic(path: Path, data: dict) -> bool:
    tmp = path.with_suffix(f"{path.suffix}.{os.getpid()}.{secrets.token_hex(4)}.tmp")
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        os.replace(str(tmp), str(path))
        return True
    except Exception as exc:
        try:
            tmp.unlink()
        except Exception:
            pass
        print(f"[agent_dispatch_recorder] write failed for {path}: {exc}", file=sys.stderr)
        return False


def main() -> int:
    try:
        d = json.load(sys.stdin)
    except Exception:
        return 0
    if d.get("tool_name") not in ("Task", "Agent"):
        return 0
    root = _repo_root()
    if root is None:
        print("[agent_dispatch_recorder] no checkout found (CLAUDE_PROJECT_DIR unset and git rev-parse failed); "
              "the dispatch was not recorded", file=sys.stderr)
        return 1
    ti = d.get("tool_input") or {}
    path = root / ".claude" / "state" / "last-agent-dispatch.json"
    # Per-type dispatch map (review_dispatch_gate / xref_dispatch_reminder,
    # 2026-07-03): preserve by_type across writes so gates can ask "was a
    # review-evidence-mapper dispatched in this pass window", not just "was
    # ANYTHING dispatched recently". Top-level fields keep their old shape for
    # the existing consumers (agent_dispatch_required, build_offload_reminder).
    by_type: dict = {}
    try:
        prev = json.loads(path.read_text())
        if isinstance(prev.get("by_type"), dict):
            by_type = prev["by_type"]
    except Exception:
        pass
    raw_types = d.get("subagent_types")
    if isinstance(raw_types, list):
        stypes = [str(x).strip() for x in raw_types if isinstance(x, str) and x.strip()]
    else:
        one = str(ti.get("subagent_type") or "").strip()
        stypes = [one] if one else []
    now = time.time_ns()
    for stype in stypes:
        by_type[stype] = {
            "timestamp_ns": now,
            "session_id": d.get("session_id") or "",
        }
    if len(by_type) > 48:  # bounded; drop oldest entries
        for k, _ in sorted(by_type.items(),
                           key=lambda kv: kv[1].get("timestamp_ns", 0))[: len(by_type) - 48]:
            by_type.pop(k, None)
    last_stype = stypes[-1] if stypes else ""
    state = {
        "timestamp_ns": now,
        "subagent_type": last_stype,
        "head_sha": _head_sha(root),
        "by_type": by_type,
    }
    wrote = _write_atomic(path, state)
    try:
        import _offload_log
        for stype in (stypes or [""]):
            _offload_log.log_event(root, "dispatch", "agent_dispatch_recorder", stype)
    except Exception:
        pass
    return 0 if wrote else 1


if __name__ == "__main__":
    sys.exit(main())
