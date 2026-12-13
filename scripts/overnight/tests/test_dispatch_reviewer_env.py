#!/usr/bin/env python3
"""A review pass runs as a reviewer, never as the writer that started it (lanes section 47).

codex-dispatch.sh drops the writer markers (IMPOSSIBLE_OS_LANE, IMPOSSIBLE_OS_CODEX_WRITER) and sets
IMPOSSIBLE_OS_REVIEWER=1 for the reviewer, so the Codex Stop hook never holds a pass. On 2026-12-13 the first
version put the marker before env's -u options, env read the next -u as a command, and every pass ended rc 127
before the reviewer ran; this drives the real dispatcher with a stub reviewer and reads what it saw.
"""
from __future__ import annotations

import json
import os
import pathlib
import subprocess
import time

REPO = pathlib.Path(__file__).resolve().parents[3]
BROKER = REPO / "scripts/overnight/review-broker-codex-dispatch.sh"
HEAD = "[review-kind: adversarial] todo/00-infrastructure/TODO-10-documentation-site.md section 99\n"
COMPANION = """
const fs = require('fs');
const path = require('path');
const keys = ['IMPOSSIBLE_OS_LANE', 'IMPOSSIBLE_OS_CODEX_WRITER', 'IMPOSSIBLE_OS_REVIEWER'];
fs.writeFileSync(path.join(__dirname, 'env.json'), JSON.stringify(Object.fromEntries(keys.map(k => [k, process.env[k] ?? null]))));
process.stdout.write('# Codex Adversarial Review\\n\\nfine\\n');
"""


def test_the_reviewer_runs_without_the_writer_markers_and_marked_as_a_reviewer(tmp_path):
    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30)
    fake = tmp_path / "companion.js"
    fake.write_text(COMPANION)
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1",
           "IMPOSSIBLE_OS_LANE": "lane-9", "IMPOSSIBLE_OS_CODEX_WRITER": "lane-5"}
    env.pop("IMPOSSIBLE_OS_REVIEWER", None)
    done = subprocess.run(["bash", str(BROKER), HEAD + "Review it."], capture_output=True, text=True,
                          timeout=60, cwd=str(repo), env=env)
    assert done.returncode == 0, (done.returncode, done.stderr)
    log = pathlib.Path(json.loads(done.stdout.strip().splitlines()[-1])["logFile"])
    deadline = time.time() + 60
    while time.time() < deadline and not (log.exists() and "Turn completed (rc=" in log.read_text()):
        time.sleep(0.2)
    assert "Turn completed (rc=0)" in log.read_text(), log.read_text()[-400:]
    seen = json.loads((tmp_path / "env.json").read_text())
    assert seen == {"IMPOSSIBLE_OS_LANE": None, "IMPOSSIBLE_OS_CODEX_WRITER": None, "IMPOSSIBLE_OS_REVIEWER": "1"}, seen
