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


def _pin_module():
    sys.path.insert(0, str(TOOL.parents[1]))
    import review_pin
    return review_pin


def test_the_text_we_add_to_a_pass_follows_our_own_guidance():
    """Six passes in a row were refused on 2026-12-21 and 22 while our lens and severity text said what GUIDANCE
    tells the writer to leave out."""
    sys.path.insert(0, str(TOOL.parent))
    import review_refusal
    pin_tool = _pin_module()
    pin = pin_tool.load_pin()
    assert all(w in review_refusal.GUIDANCE for w in review_refusal.AVOID)
    for kind in pin_tool.kinds(pin):
        text = pin_tool.lens_block(pin, kind, ["src/kernel/registry_hive_files.c", "src/desktop/desktop.c"]).lower()
        assert [w for w in review_refusal.AVOID if w in text] == [], kind


def test_the_reviewer_is_still_asked_about_untrusted_input_and_grades_it():
    pin_tool = _pin_module()
    pin = pin_tool.load_pin()
    text = pin_tool.lens_block(pin, "reconciliation", ["src/kernel/registry_hive_files.c"])
    assert "how does the newest repair fail on malformed, damaged or untrusted input, races, aborts" in text
    for kind in pin_tool.kinds(pin):
        text = pin_tool.lens_block(pin, kind, ["src/kernel/registry_hive_files.c"])
        assert "malformed, damaged or untrusted input at a trust boundary all count, however rare" in text, kind
        assert "opens a security hole" in text, kind
