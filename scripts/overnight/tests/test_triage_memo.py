#!/usr/bin/env python3
"""A run of triage reads each TODO's stamps once, for its planner too."""
import importlib.util
import json
import shutil
import subprocess
import sys
from pathlib import Path
REPO = Path(__file__).resolve().parents[3]
TRIAGE_PY = REPO / ".claude" / "hooks" / "sequencer_triage.py"


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_a_run_of_triage_scans_each_todo_once_for_its_planner_too(tmp_path):
    (tmp_path / "todo" / "00-x").mkdir(parents=True)
    md = tmp_path / "todo" / "00-x" / "TODO-01-x.md"
    md.write_text("# T\n\n## 1. One\n\n- [ ] x\n")
    cache = tmp_path / "cache.json"
    cache.write_text(json.dumps([{"file_path": "todo/00-x/TODO-01-x.md", "domain": "00-x",
                                  "sections": [{"n": 1, "status": " "}]}]))
    (tmp_path / "scripts").mkdir()
    shutil.copy(REPO / "scripts" / "todo_fence.py", tmp_path / "scripts" / "todo_fence.py")
    (tmp_path / "scripts" / "todo-plan.py").write_text(
        "import os\ndef ready_rows(root, nodes):\n"
        "    import sequencer_triage as st\n"
        "    before = len(st._STAMP_MEMO)\n"
        "    st.section_stamps(os.path.join(root, 'todo/00-x/TODO-01-x.md'))\n"
        "    (root / 'seen').write_text(f'{before} {len(st._STAMP_MEMO)}')\n"
        "    return [('todo/00-x/TODO-01-x.md', 1)]\n")
    r = subprocess.run([sys.executable, str(TRIAGE_PY), "--next", "--repo-root", str(tmp_path), "--cache", str(cache)],
                       cwd=tmp_path, timeout=60, capture_output=True, text=True)
    assert r.returncode == 0 and (tmp_path / "seen").read_text() == "1 1", r
    t = _load("triage_memo", TRIAGE_PY)
    t._STAMP_MEMO = {}
    assert t.section_stamps(str(md)) == {1: set()}
    md.write_text("# T\n\n## 1. One\n\n> **Verified:** 2026-11-24\n")
    assert t.section_stamps(str(md)) == {1: {"V"}}
