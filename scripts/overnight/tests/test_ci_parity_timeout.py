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
