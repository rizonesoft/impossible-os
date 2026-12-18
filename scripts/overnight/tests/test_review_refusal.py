"""review_refusal.py: a review the provider refused is named, with what to do next (2026-12-18)."""
import subprocess
import sys
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1] / "review_refusal.py"
REFUSED = ("[codex] Codex error: This content was flagged for possible cybersecurity risk. If this seems wrong, "
           "try rephrasing your request.\n[codex] Turn failed.\nTurn completed (rc=1)\n")


def run(tmp_path, text):
    log = tmp_path / "pass.out"
    log.write_text(text)
    return subprocess.run([sys.executable, str(TOOL), str(log)], capture_output=True, text=True, timeout=30)


def test_a_refused_turn_is_named_with_the_rewording_guidance(tmp_path):
    r = run(tmp_path, REFUSED)
    assert r.returncode == 0 and r.stdout.startswith("REFUSED") and "does not count toward the cap" in r.stdout


def test_findings_and_other_failures_are_not_a_refusal(tmp_path):
    assert run(tmp_path, "- HIGHEST: P2\nTurn completed (rc=0)\n").returncode == 1
    assert run(tmp_path, "[codex] Codex error: stream disconnected\nTurn completed (rc=1)\n").returncode == 1
    assert subprocess.run([sys.executable, str(TOOL), str(tmp_path / "missing.out")], timeout=30).returncode == 1
