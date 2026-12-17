#!/usr/bin/env python3
"""How much of each runner's subscription is left, in percent: the lowest of its windows (weekly, five hours).

  usage_left.py        one line an engine: agy 41, codex 65, claude 14, or `unknown (why)`

agy is asked (`agy usage`, no model). Codex writes its limits into every session file, and Claude Code hands them to the
status line, which keeps the last reading (Conclave's claude-code-statusline-json.mjs). A window whose reset has passed is
full again. A reading that cannot be had is unknown, never a guess.
"""
import datetime
import json
import os
import pathlib
import re
import subprocess
import sys

HOME = pathlib.Path.home()
ENGINES = ("agy", "codex", "claude")
TAIL = 4 * 1024 * 1024


def lowest(windows, now):
    """windows: (percent left, when it resets or None). None when there is no window to read."""
    left = [100.0 if reset and reset <= now else float(percent) for percent, reset in windows]
    return min(left) if left else None


def agy(now, run=subprocess.run):
    out = run(["agy", "usage"], capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL).stdout
    return lowest([(int(p), None) for p in re.findall(r"^Gemini Models\t[^\t]+\t(\d+)%", out, re.M)], now)


def codex(now, folder=None):
    folder = folder or pathlib.Path(os.environ.get("CODEX_HOME") or HOME / ".codex") / "sessions"
    best = ("", None)                                  # sessions run side by side: the newest reading, not the newest file
    for path in sorted(folder.glob("*/*/*/*.jsonl"), key=lambda p: p.stat().st_mtime, reverse=True)[:20]:
        with open(path, "rb") as f:
            f.seek(max(0, path.stat().st_size - TAIL))
            lines = f.read().split(b"\n")
        for line in reversed(lines):
            if b'"rate_limits"' not in line:
                continue
            try:
                row = json.loads(line)
                limits = (row.get("payload") or {}).get("rate_limits") or {}
            except (ValueError, AttributeError):
                continue                               # the first line of the tail may be cut
            windows = [w for w in (limits.get("primary"), limits.get("secondary")) if w]
            if limits.get("limit_id") == "codex" and windows:
                best = max(best, (str(row.get("timestamp")), windows), key=lambda b: b[0])
                break
    return lowest([(100 - w["used_percent"], at(w.get("resets_at"))) for w in best[1] or []], now)


def claude(now, path=None):
    limits = json.loads((path or HOME / ".claude/conclave/statusline-latest.json").read_text())["rate_limits"]
    windows = [w for w in (limits.get("seven_day"), limits.get("five_hour")) if w and w.get("used_percentage") is not None]
    return lowest([(100 - w["used_percentage"], at(w.get("resets_at"))) for w in windows], now)


def at(stamp):
    if isinstance(stamp, (int, float)):
        return datetime.datetime.fromtimestamp(stamp, datetime.timezone.utc)
    return datetime.datetime.fromisoformat(stamp.replace("Z", "+00:00")) if stamp else None


def left(now=None):
    """engine -> (percent or None, why it is unknown)."""
    now, out = now or datetime.datetime.now(datetime.timezone.utc), {}
    for name in ENGINES:
        try:
            percent = globals()[name](now)
            out[name] = (percent, "" if percent is not None else "no reading")
        except Exception as exc:  # one engine's fault leaves the others usable
            out[name] = (None, f"{type(exc).__name__}: {exc}"[:120])
    return out


if __name__ == "__main__":
    for engine, (percent, why) in left().items():
        print(engine, f"{percent:.0f}" if percent is not None else f"unknown ({why})")
    sys.exit(0)
