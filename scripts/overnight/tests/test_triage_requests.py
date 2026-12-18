"""`sequencer_triage.py --next` names the open requests other sessions sent this lane. The run settles them between
sections; until 2026-12-18 it read them from the inbox view, which had filled up with stale notes and showed none."""
import json
import os
import pathlib
import sys

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / ".claude/hooks"))
import sequencer_triage as st  # noqa: E402


def message(ident, kind="request", state="open", to="impossible/main"):
    return {"id": ident, "from": "impossible/fonts", "to": to, "kind": kind, "state": state, "subject": f"s-{ident}"}


@pytest.fixture
def lane(tmp_path, monkeypatch):
    (tmp_path / "helio.conf").write_text("project: impossible\nlane: main\nrepository: impossible-os\n")

    def answers(script):
        helio = tmp_path / "helio"
        helio.write_text("#!/bin/sh\n" + script)
        helio.chmod(0o755)
        monkeypatch.setenv("PATH", f"{tmp_path}:{os.environ['PATH']}")
        return str(tmp_path)
    return answers


def test_open_jobs_for_this_lane_are_listed_behind_any_number_of_notes(lane, tmp_path):
    log = [message(f"n{i}", "headsup", None) for i in range(130)]
    log += [message("a"), message("b", "handoff", "taken"), message("c", state="done"), message("d", to="impossible/apps")]
    (tmp_path / "log.json").write_text(json.dumps({"messages": log}))
    root = lane(f'[ "$*" = "log --as impossible/main --json" ] && cat {tmp_path}/log.json\n')
    assert [r["id"] for r in st.open_requests(root)["requests"]] == ["a", "b"]


def test_a_log_that_cannot_be_read_is_said_and_never_raises(lane):
    assert "impossible/main" in st.open_requests(lane("exit 3\n"))["requests_unread"]
    assert "requests_unread" in st.open_requests(lane("echo not json\n"))
    assert "requests_unread" in st.open_requests(lane("exec sleep 30\n"), timeout=0.3)


def test_no_lane_or_no_request_adds_nothing(lane, tmp_path):
    root = lane("echo '{\"messages\": []}'\n")
    assert st.open_requests(root) == {}
    (tmp_path / "helio.conf").unlink()
    assert st.open_requests(root) == {}


def test_next_prints_the_requests_even_when_the_queue_is_empty(lane, tmp_path, capsys):
    (tmp_path / "log.json").write_text(json.dumps({"messages": [message("a")]}))
    root = lane(f"cat {tmp_path}/log.json\n")
    assert st.cmd_next([], root) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["status"] == "DONE" and out["requests"][0]["id"] == "a"
