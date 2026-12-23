"""The workflows the run waits for are the ones a push to main starts. A file of its own: it lists a folder, so the
suite runs it at every change, and test_ci_wait.py is run only when something it reads changed."""
import sys
from pathlib import Path

import yaml

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import ci_status  # noqa: E402


def test_every_workflow_a_push_to_main_starts_is_watched():
    """One that is not listed can be red on a commit reported as green (GitHub Pages, 2026-12-23)."""
    found = set()
    for wf in sorted((HERE.parents[2] / ".github" / "workflows").glob("*.yml")):
        doc = yaml.safe_load(wf.read_text(encoding="utf-8"))
        push = (doc.get("on") or doc.get(True) or {})       # YAML 1.1 reads the key `on` as true
        push = push.get("push") if isinstance(push, dict) else None
        if push and "main" in (push.get("branches") or []) and not push.get("paths"):
            found.add(wf.name)
    assert "build.yml" in found
    assert found <= set(ci_status.WORKFLOWS), f"not watched: {sorted(found - set(ci_status.WORKFLOWS))}"
