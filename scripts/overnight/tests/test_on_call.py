#!/usr/bin/env python3
"""The on-call service (scripts/watcher/on_call.py): when a stopped runner may start for a request, and when not."""
import datetime
import json
import pathlib
import subprocess
import sys
import time

import pytest

HERE = pathlib.Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[2] / "watcher"))
import on_call  # noqa: E402

T0 = datetime.datetime(2026, 12, 16, 12, 0, tzinfo=datetime.timezone.utc)


class Fake(on_call.World):
    def __init__(self):
        self.clock, self.reqs, self.calls, self.told = T0, [], [], []
        self.live, self.left, self.start_rc, self.shown = False, "", 0, True
        self.ours = True
        self.woken, self.wakes = [], "busy"

    def wake(self, session, text):
        self.woken.append(text)
        return self.wakes

    def now(self):
        return self.clock

    def ask(self, ident, sender="impossible/main", age=10):
        at = self.clock - datetime.timedelta(minutes=age)
        self.reqs.append({"id": ident, "time": at.isoformat().replace("+00:00", "Z"), "from": sender,
                          "state": "open", "subject": f"do {ident}"})

    def requests(self, lane):
        return self.reqs if lane == "impossible/brand" else []

    def launcher(self, repo, verb, timeout=120):
        self.calls.append(verb)
        if verb == "free":
            return int(self.live), ""
        if verb == "status":
            return 0, ("session: alive (x)" + "\nstarted: on call" * self.ours) if self.live else "session: dead (x)"
        if verb == "start":
            self.live = not self.start_rc
            return self.start_rc, "refused"
        self.live = False
        return 0, ""

    def unfinished(self, repo):
        return self.left

    def window(self, name, repo):
        self.calls.append("window")
        return ""

    def tell(self, title, text, stay=True):
        self.told.append(f"{title}: {text}")
        return self.shown


def project(name="Brand", lane="impossible/brand", enabled=True):
    return {"name": name, "lane": lane, "repository": "x", "enabled": enabled, "path": pathlib.Path("/x")}


@pytest.fixture
def desk(tmp_path):
    world, state = Fake(), on_call.load_state(tmp_path / "state.json")
    projects = [project(), project("OS", "impossible/main", False)]

    def passes(n=1, minutes=3):
        for _ in range(n):
            on_call.tick(world, projects, state)
            world.clock += datetime.timedelta(minutes=minutes)
    return world, state, projects, passes


def test_a_request_starts_the_stopped_runner_and_it_closes_when_the_request_is_done(desk):
    world, state, _projects, passes = desk
    world.ask("r1")
    passes()
    assert world.calls == ["free", "start", "window"] and "Brand" in state["active"]
    assert world.told == ["Brand started on call: main asks: do r1"]
    passes()
    assert "stop" not in world.calls                                   # still at work
    world.reqs[0]["state"] = "done"
    world.left = "unpushed commits"
    passes(3)
    assert "stop" not in world.calls                                   # done, but not pushed
    world.left = ""
    passes(2)
    assert world.calls[-1] == "stop" and not state["active"] and "Finished and closed" in world.told[-1]
    passes(3)
    assert world.calls.count("start") == 1


def test_nothing_starts_beside_a_live_session_and_a_long_wait_is_told_once(desk):
    world, _state, _projects, passes = desk
    world.live = True
    world.ask("r1", age=10)
    passes(60)
    assert "start" not in world.calls
    assert world.told == ["Brand has a request waiting: main asks: do r1"]


def test_unfinished_work_is_reported_and_never_resumed(desk):
    world, _state, _projects, passes = desk
    world.left = "a row in progress"
    world.ask("r1")
    passes(5)
    assert "start" not in world.calls and len(world.told) == 1 and "a row in progress" in world.told[0]


def test_one_start_a_request_when_the_start_fails_or_the_session_dies(desk):
    world, state, _projects, passes = desk
    world.start_rc = 1
    world.ask("r1")
    passes(5)
    assert world.calls.count("start") == 1 and "Brand could not start" in world.told[0]
    world.start_rc = 0
    world.ask("r2")
    passes()
    assert world.calls.count("start") == 2 and state["active"]["Brand"]["ids"] == ["r2"]
    world.live = False                                                 # the window was closed, or it crashed
    passes(5)
    assert world.calls.count("start") == 2 and any("ended with a request open" in t for t in world.told)


def test_a_pass_that_dies_at_the_start_never_starts_it_again(desk, tmp_path):
    world, state, projects, _passes = desk
    world.ask("r1")

    def crash(_repo, verb, _timeout=120):
        if verb == "start":
            raise KeyboardInterrupt
        return 0, ""
    world.launcher = crash
    with pytest.raises(KeyboardInterrupt):
        on_call.tick(world, projects, state)
    assert "r1" in on_call.load_state(tmp_path / "state.json")["tried"]


def test_only_a_settled_request_from_a_listed_project_counts(desk):
    world, _state, projects, passes = desk
    world.ask("new", age=1)
    world.ask("stranger", sender="cadence/someone")
    passes()
    assert world.calls == []
    projects[0]["enabled"] = False                                     # switched off: told, never started
    passes(60)
    assert "start" not in world.calls and world.told == ["Brand has a request waiting: main asks: do new"]


def test_a_request_that_arrives_while_it_works_is_worked_too(desk):
    world, state, _projects, passes = desk
    world.ask("r1")
    passes()
    world.reqs[0]["state"] = "done"
    world.ask("r2", age=0)
    passes(4)
    assert "stop" not in world.calls and state["active"]["Brand"]["ids"] == ["r1", "r2"]
    world.reqs[1]["state"] = "done"
    passes(2)
    assert world.calls.count("start") == 1 and world.calls[-1] == "stop"


def test_a_session_the_operator_started_in_its_place_is_never_stopped(desk):
    world, state, _projects, passes = desk
    world.ask("r1")
    passes()
    world.ours, world.reqs[0]["state"] = False, "done"
    passes(5)
    assert "stop" not in world.calls and not state["active"]


def test_an_earlier_request_it_took_holds_the_session(desk):
    world, _state, _projects, passes = desk
    world.start_rc = 1
    world.ask("a")
    passes()
    world.start_rc = 0
    world.ask("b")
    passes()
    world.reqs[0].update(state="taken", session="x")                   # its own start failed; this session took it
    world.reqs[1]["state"] = "done"
    passes(4)
    assert "stop" not in world.calls
    world.reqs[0]["state"] = "done"
    passes(2)
    assert world.calls[-1] == "stop"


def test_a_taken_earlier_request_is_named_when_the_session_dies_before_a_pass(desk):
    world, _state, _projects, passes = desk
    world.start_rc = 1
    world.ask("a")
    passes()
    world.start_rc = 0
    world.ask("b")
    passes()
    world.reqs[0].update(state="taken", session="x")
    world.reqs[1]["state"], world.live = "done", False
    passes()
    assert "do a" in world.told[-1] and "Start it yourself" in world.told[-1]


def test_one_unread_marker_does_not_give_the_session_up(desk):
    world, state, _projects, passes = desk
    world.ask("r1")
    passes()
    world.ours = False
    passes()
    world.ours = True
    passes()
    assert "Brand" in state["active"]


def test_a_refused_request_is_not_called_done(desk):
    world, _state, _projects, passes = desk
    world.ask("r1")
    passes()
    world.reqs[0]["state"] = "refused"
    passes(2)
    assert world.calls[-1] == "stop" and world.told[-1].startswith("Brand refused a request: main asks: do r1")


def test_only_passes_in_a_row_close_it(desk):
    world, _state, _projects, passes = desk
    world.ask("r1")
    passes()
    world.reqs[0]["state"] = "done"
    passes()                                                           # one clean pass
    world.ask("r2", age=0)
    passes()
    world.reqs[1]["state"] = "done"
    passes()
    assert "stop" not in world.calls
    passes()
    assert world.calls[-1] == "stop"


def test_every_request_is_reported_whatever_was_said_of_another(desk):
    world, _state, _projects, passes = desk
    world.left = "uncommitted changes"
    world.ask("a")
    passes()
    world.ask("b")
    passes(3)
    assert len([t for t in world.told if "do b" in t]) == 1
    world.left = ""
    world.ask("c")
    passes()
    passes(130)                                                        # over six hours on call, then one more arrives
    world.ask("d", age=0)
    passes(60)
    assert len([t for t in world.told if t.startswith("Brand has a request waiting") and "do d" in t]) == 1


def gone(pid):
    """Whether process PID has ended (or is a zombie nobody reaped). It may vanish between any two looks at it."""
    try:
        return pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] == "Z"
    except (FileNotFoundError, ProcessLookupError):
        return True


def test_a_command_that_runs_over_leaves_no_child(tmp_path):
    rc, out = on_call.run(["bash", "-c", f"sleep 30 & echo $! > {tmp_path}/pid; wait"], timeout=1)
    assert rc == 124 and "did not finish" in out
    pid = (tmp_path / "pid").read_text().strip()
    for _ in range(40):
        if gone(pid):
            return
        time.sleep(0.05)
    raise AssertionError("the command's child outlived it")


def test_a_notification_windows_refused_is_tried_again(desk):
    world, _state, _projects, passes = desk
    world.live = world.shown = False
    world.live = True
    world.ask("r1", age=200)
    passes(2)
    world.shown = True
    passes(5)
    assert len(world.told) == 3


def test_a_damaged_state_file_starts_nothing(tmp_path):
    (tmp_path / "state.json").write_text("{")
    with pytest.raises(json.JSONDecodeError):
        on_call.load_state(tmp_path / "state.json")


def test_the_committed_configuration_is_valid_and_never_starts_the_run_on_main():
    projects = {p["name"]: p for p in on_call.load_config()}
    on = {name for name, p in projects.items() if p["enabled"]}
    # A program the operator has not started is listed and switched off: a request to it starts nothing.
    assert on == {"Brand", "Fonts", "SDK", "Calculator", "Minesweeper", "Screensavers", "Sudoku"} and {"OS", "Notepad"} <= set(projects)


def test_unfinished_reads_a_real_checkout(tmp_path):
    def git(*args, at=tmp_path / "repo"):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(at), *args],
                       check=True, capture_output=True, timeout=30)
    (tmp_path / "repo").mkdir()
    git("init", "-q", "-b", "main")
    git("commit", "-q", "--allow-empty", "-m", "one")
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    repo, world = tmp_path / "repo", on_call.World()
    assert world.unfinished(repo) == ""
    (repo / "docs/phase-runs").mkdir(parents=True)
    (repo / "docs/phase-runs/log.md").write_text("a run's logbook")
    assert world.unfinished(repo) == ""
    git("commit", "-q", "--allow-empty", "-m", "two")
    assert world.unfinished(repo) == "unpushed commits"
    (repo / "x").write_text("x")
    assert world.unfinished(repo) == "uncommitted changes"
    (repo / ".git/codex-runner-row").write_text("the row")
    assert world.unfinished(repo) == "a row in progress"
    assert world.unfinished(tmp_path / "absent")


@pytest.mark.parametrize("enabled", [True, False])
def test_an_idle_open_runner_is_woken_once_a_request(desk, enabled):
    """2026-12-17: Calculator's runner sat at an empty prompt, parked on the SDK, and nothing told it the part had shipped."""
    world, state, projects, passes = desk
    projects[0]["enabled"] = enabled                   # waking an open session starts no run
    world.live, world.ours, world.wakes = True, False, "sent"
    world.ask("a")
    passes(3)
    assert len(world.woken) == 1 and "a" in world.woken[0] and "start" not in world.calls
    world.ask("b")
    passes(2)
    assert len(world.woken) == 2 and " b." in world.woken[1]


def test_a_busy_runner_is_woken_when_its_turn_ends(desk):
    world, state, _, passes = desk
    world.live, world.ours = True, False
    world.ask("a")
    passes(2)
    assert not world.told and "a" not in state["tried"]
    world.wakes = "sent"
    passes(2)
    assert len(world.woken) == 3 and "a" in state["tried"]


def test_a_session_that_cannot_be_woken_is_reported_once_and_only_after_a_long_wait(desk):
    """2026-12-17: Fonts was at work, and a notification at 5 minutes read as if its request had failed."""
    world, _, _, passes = desk
    world.live, world.ours, world.wakes = True, False, "no writer pane"
    world.ask("a")
    passes(3)
    assert not world.told
    passes(45)
    assert len(world.told) == 1 and "no writer pane" in world.told[0]


def test_only_an_empty_prompt_after_a_finished_turn_is_idle():
    sign = "\u203a"
    foot = "\n\n  GPT-6.3-Astra medium\n  ? for shortcuts\n"
    assert on_call.idle(f"  Returned to idle.\n\n{sign} Ask Codex to do anything{foot}")
    assert not on_call.idle(f"  Working (3s esc to interrupt)\n\n{sign} Ask Codex to do anything{foot}")
    assert not on_call.idle(f"{sign} Ask Codex to do anything\n\n{sign} half a thought{foot}")     # a draft
    assert not on_call.idle(f"{sign} 1. Trust all and continue{foot}") and not on_call.idle("")
