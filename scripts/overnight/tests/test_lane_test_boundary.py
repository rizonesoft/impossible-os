#!/usr/bin/env python3
"""The lane tool's caller check stops at the test harness and nowhere else (section 89)."""

import json
import os
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[3]
PROBE = ("import json, sys; sys.path.insert(0, %r); import lanes; "
         "print(json.dumps(lanes.caller_identity()))" % str(REPO / "scripts"))


def _identity_under_a_run(child_env: dict) -> dict:
    """A parent shell carrying the live run's identity starts the probe with `child_env` on top of it."""
    base = {k: v for k, v in os.environ.items() if k not in ("IMPOSSIBLE_OS_TEST_BOUNDARY", "OVERNIGHT_SEQUENCER_RUN")}
    parent_env = {**base, "OVERNIGHT_SEQUENCER_RUN": "1"}
    cmd = "exec env -u OVERNIGHT_SEQUENCER_RUN %s %s -c %s" % (
        " ".join(f"{k}={v!r}" for k, v in child_env.items()), sys.executable, repr(PROBE))
    # The parent stays alive as the probe's parent: bash runs the probe as a child, not by exec.
    r = subprocess.run(["bash", "-c", cmd.replace("exec ", "") + "; true"], env=parent_env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    return json.loads(r.stdout.strip().splitlines()[-1])


def _boundary(tmp_path, token="a" * 64, held=None):
    marker = tmp_path / "lane-test-boundary"
    marker.write_text((held if held is not None else token) + "\n")
    return f"{marker}:{token}"


def test_a_real_command_inside_the_run_is_still_seen_as_inside_it():
    assert _identity_under_a_run({})["in_overnight_run"] is True


def test_the_harness_boundary_hides_the_run_above_it(tmp_path):
    ident = _identity_under_a_run({"IMPOSSIBLE_OS_TEST_BOUNDARY": _boundary(tmp_path)})
    assert ident["in_overnight_run"] is False


def test_a_boundary_its_file_does_not_hold_is_no_boundary(tmp_path):
    ident = _identity_under_a_run({"IMPOSSIBLE_OS_TEST_BOUNDARY": _boundary(tmp_path, held="b" * 64)})
    assert ident["in_overnight_run"] is True


def test_a_bare_value_with_no_file_is_no_boundary(tmp_path):
    ident = _identity_under_a_run({"IMPOSSIBLE_OS_TEST_BOUNDARY": f"{tmp_path}/absent:{'a' * 64}"})
    assert ident["in_overnight_run"] is True


def _identity_under_harness(harness_value: str) -> dict:
    """The run starts a harness process carrying `harness_value`, which starts a probe whose environment was
    built from nothing (no run identity, no boundary), as some fixtures build theirs."""
    base = {k: v for k, v in os.environ.items() if k not in ("IMPOSSIBLE_OS_TEST_BOUNDARY", "OVERNIGHT_SEQUENCER_RUN")}
    probe = "env -i PATH=%r %s -c %s; true" % (os.environ["PATH"], sys.executable, repr(PROBE))
    r = subprocess.run(["bash", "-c", probe + "; true"],
                       env={**base, "OVERNIGHT_SEQUENCER_RUN": "1", "IMPOSSIBLE_OS_TEST_BOUNDARY": harness_value},
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    return json.loads(r.stdout.strip().splitlines()[-1])


def test_a_fixture_built_environment_stops_at_the_harness(tmp_path):
    assert _identity_under_harness(_boundary(tmp_path))["in_overnight_run"] is False


def test_a_harness_value_its_file_does_not_hold_stops_nothing(tmp_path):
    assert _identity_under_harness(_boundary(tmp_path, held="c" * 64))["in_overnight_run"] is True


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q"]))
