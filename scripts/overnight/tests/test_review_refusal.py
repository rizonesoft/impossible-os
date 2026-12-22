"""review_refusal.py: a review the provider refused is named, with what to do next (2026-12-18)."""
import datetime
import json
import os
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


HIVES = "todo/02-kernel-core/TODO-35-unblocked-deferral-backfill.md"
# Every finished pass of section 10 of HIVES on 2026-12-21 and 22, in order: T refused, F returned a verdict.
SECTION_10 = "FTFFFFFFTFFFFFFFFTTTTTTT"


class Chain:
    """A section's receipts, written as the dispatcher writes them: judged first, then recorded."""

    def __init__(self, tmp_path, old_receipts=False):
        self.dir, self.old, self.n = tmp_path, old_receipts, 0
        self.manifest = tmp_path / "manifest.jsonl"

    def _run(self, *args, **env):
        return subprocess.run([sys.executable, str(TOOL), *args, "--manifest", str(self.manifest)],
                              capture_output=True, text=True, timeout=30, env={**os.environ, **env})

    def ended(self, refused, section=10, rc=None, text=None):
        self.n += 1
        log = self.dir / f"{self.n}.out"
        log.write_text(text or (REFUSED if refused else "- HIGHEST: P1\n"))
        said = self._run(str(log), "--todo", HIVES, "--section", str(section)).stdout.split(" ")[0]
        row = {"kind": "reconciliation", "todo": HIVES, "section": section, "logFile": str(log),
               "rc": int(refused) if rc is None else rc}
        if not self.old:
            row["provider_refused"] = refused
        with self.manifest.open("a") as f:
            f.write(json.dumps({"kind": "reconciliation", "todo": HIVES, "section": section}) + "\n")   # its launch
            f.write(json.dumps(row) + "\n")
        return said

    def may_start(self, section=10, **env):
        return self._run("--gate", "--todo", HIVES, "--section", str(section), **env).returncode == 0


def test_the_second_refusal_in_a_row_stops_the_section(tmp_path):
    """Section 10 was told to reword seven times in a row; its receipts have no provider_refused field."""
    chain = Chain(tmp_path, old_receipts=True)
    said = []
    for c in SECTION_10:
        if not chain.may_start():
            break
        said.append(chain.ended(c == "T"))
    assert [s for s in said if s] == ["REFUSED", "REFUSED", "REFUSED", "STOP"]
    assert len(said) == len(SECTION_10) - 5                 # five of the seven are never sent


def test_a_returned_verdict_starts_the_count_again(tmp_path):
    chain = Chain(tmp_path)
    assert [chain.ended(True), chain.ended(False), chain.ended(True)] == ["REFUSED", "", "REFUSED"]
    assert chain.may_start()


def test_another_failure_neither_counts_nor_resets(tmp_path):
    chain = Chain(tmp_path)
    chain.ended(True)
    assert chain.ended(False, rc=1, text="[codex] Codex error: stream disconnected\n") == ""
    assert chain.may_start()
    assert chain.ended(True) == "STOP" and not chain.may_start()


def test_two_sections_do_not_share_a_count(tmp_path):
    chain = Chain(tmp_path)
    assert [chain.ended(True, section=10), chain.ended(True, section=1)] == ["REFUSED", "REFUSED"]
    assert chain.ended(True, section=10) == "STOP"
    assert not chain.may_start(10) and chain.may_start(1)


def test_only_todays_date_starts_a_stopped_section_again(tmp_path):
    chain = Chain(tmp_path)
    chain.ended(True)
    chain.ended(True)
    today = datetime.date.today()
    assert chain.may_start(REVIEW_AFTER_REFUSALS=today.isoformat())
    assert not chain.may_start(REVIEW_AFTER_REFUSALS=(today - datetime.timedelta(days=1)).isoformat())
    assert not chain.may_start(REVIEW_AFTER_REFUSALS="1")
