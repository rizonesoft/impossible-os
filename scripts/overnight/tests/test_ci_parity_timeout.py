#!/usr/bin/env python3
"""The pre-push CI-parity gate gives the unit-test suite the same QEMU budget CI does.

The gate exists to report exactly what CI will report. CI runs the suite under TCG with
TIMEOUT=300 (.github/workflows/build.yml, "Run unit tests"), because the 60 s default is too
tight for TCG. The gate ran with the default, so on 2026-12-14, with the host's load average
at 15 to 20, it refused a push whose suite passed in full (76079 tests, done at 44.9 s of guest
time) only because the boot plus the suite outran 60 s of wall time.
"""
import pathlib
import re
import subprocess

import yaml

REPO = pathlib.Path(__file__).resolve().parents[3]


def ci_timeout():
    wf = yaml.safe_load((REPO / ".github/workflows/build.yml").read_text())
    for job in wf["jobs"].values():
        for step in job.get("steps", []):
            run = step.get("run") or ""
            m = re.search(r"\bTIMEOUT=(\d+)\s+bash scripts/test\.sh\b", run)
            if m:
                return int(m.group(1))
    raise AssertionError("build.yml runs scripts/test.sh with no TIMEOUT")


def gate_timeout():
    text = (REPO / ".githooks/pre-push").read_text()
    m = re.search(r"^\s*CI_PARITY_TIMEOUT=(\d+)\s*$", text, re.M)
    assert m, "the pre-push CI-parity gate names no CI_PARITY_TIMEOUT"
    runs = [line for line in text.splitlines() if "CI_PARITY=1" in line and "heavy.sh" in line]
    assert runs, "the pre-push CI-parity gate no longer runs the suite through heavy.sh"
    for line in runs:
        assert 'TIMEOUT="$CI_PARITY_TIMEOUT"' in line, f"the gate's suite run does not pass its timeout: {line.strip()}"
    return int(m.group(1))


def test_the_gate_gives_the_suite_the_budget_ci_does():
    assert gate_timeout() == ci_timeout()


def _poll(budget, hard, grew):
    """What scripts/test.sh's own poll_deadline() answers."""
    text = (REPO / "scripts/test.sh").read_text()
    body = re.search(r"^POLL_SILENCE=\d+\npoll_deadline\(\) \{.*?^\}\n", text, re.M | re.S)
    assert body, "scripts/test.sh has no poll_deadline()"
    out = subprocess.run(["bash", "-c", f"{body.group(0)}poll_deadline {budget} {hard} {grew}"],
                         capture_output=True, text=True, timeout=20, check=True)
    return int(out.stdout)


def test_a_guest_that_still_writes_outlives_the_budget():
    assert _poll(300, 900, 258) == 318      # its last line came at 258 s: a pushed suite was stopped here
    assert _poll(300, 900, 890) == 900      # never past three times the budget


def test_refusal_a_silent_guest_gets_the_budget_and_no_more():
    assert _poll(300, 900, 10) == 300
