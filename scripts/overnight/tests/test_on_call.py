#!/usr/bin/env python3
"""The on-call service (scripts/watcher/on_call.py): when a stopped runner may start for a request, and when not."""
import datetime
import json
import os
import pathlib
import subprocess
import sys
import time

import pytest

HERE = pathlib.Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[2] / "watcher"))
import on_call  # noqa: E402
import usage_left  # noqa: E402

T0 = datetime.datetime(2026, 12, 16, 12, 0, tzinfo=datetime.timezone.utc)


DATED = dict(on_call.NO_FLOOR)
CLAUDE_WEEK = on_call.DATED_ORDER


class Fake(on_call.World):
    def __init__(self):
        self.clock, self.reqs, self.calls, self.told = T0, [], [], []
        self.gone, self.tags, self.forgot = [], [], []
        self.live, self.left, self.start_rc, self.shown = False, "", 0, True
        self.apart, self.asked = False, 0
        self.ours, self.started = True, True
        self.opened, self.sdk, self.switched, self.stuck = False, True, [], False
        self.woken, self.wakes = [], "busy"
        self.percent = {"agy": 41, "codex": 65, "claude": 13}
        self.shows, self.sent, self.goes, self.engine, self.open_engine = True, [], True, "", "codex"
        self.early, self.coming, self.said = "", True, ""
        self.plan = set()

    def usage(self):
        return {e: (p, "") for e, p in self.percent.items()}

    def open_runner(self, repo):
        return ("x", self.open_engine, "brand", "sock", "%1")

    def idle(self, runner):
        return "idle" if self.wakes == "sent" else self.wakes

    def type(self, runner, text):
        self.woken.append(text)
        return ""

    def status(self, repo, engine):
        return self.launcher(repo, "status")

    def stop(self, repo, engine):
        return self.launcher(repo, "stop")

    def forget(self, repo):
        self.forgot.append(self.calls[-1] if self.calls else "")

    def starting(self, repo, engine):
        return self.coming

    def start_said(self, repo):
        return self.said

    def interrupted(self, repo):
        return self.early

    def seen(self, session):
        return self.shows

    def oliver(self, subject, text):
        self.sent.append((subject, text))
        return self.goes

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
        self.live = False
        return 0, ""

    def begun(self, repo):
        return self.started

    def own_session(self, repo):
        return self.opened

    def ask_sdk(self, p):
        self.calls.append("sdk")
        return self.sdk

    def switch_on(self, name, dry=False):
        if self.stuck:
            raise ValueError("no block")
        if not dry:
            self.switched.append(name)

    def unfinished(self, repo):
        return self.left

    def planned(self, repo, ident):
        return ident in self.plan

    def diverged(self, repo):
        self.asked += 1
        return self.apart

    def note(self, repo, ids):
        self.noted = ids

    def window(self, name, repo, engine, start=False):
        self.calls.append("start" if start else "window")
        if start:
            self.live, self.engine = not self.start_rc, engine
            return "refused" if self.start_rc else ""
        return ""

    def clear(self, ids):
        self.gone.append(ids)
        return self.goes

    def tell(self, title, text, stay=True, tag=""):
        self.tags.append(tag)
        self.told.append(f"{title}: {text}")
        return self.shown


def project(name="Brand", lane="impossible/brand", enabled=True):
    return {"name": name, "lane": lane, "repository": "x", "enabled": enabled, "path": pathlib.Path("/x")}


@pytest.fixture
def desk(tmp_path, monkeypatch):
    monkeypatch.setattr(on_call, "NO_FLOOR", {})            # the rules as they always are: each dated exception has its own test
    monkeypatch.setattr(on_call, "DATED_ORDER", (T0, on_call.ORDER))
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
    assert world.calls == ["free", "start"] and world.engine == "agy" and "Brand" in state["active"]
    assert world.told == ["Brand started on call with Gemini: main asks: do r1"]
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


def test_a_closed_window_takes_its_start_marker_away_whatever_its_engine(desk):
    world, state, _projects, passes = desk
    world.percent = {"agy": 5, "codex": 65, "claude": 5}               # a Codex start: its stop never forgot the marker
    world.ask("r1")
    passes()
    assert world.engine == "codex" and not world.forgot
    world.reqs[0]["state"] = "done"
    passes(3)
    assert world.calls[-1] == "stop" and world.forgot == ["stop"] and not state["active"]


def test_nothing_starts_beside_a_live_session_and_a_long_wait_is_told_once(desk):
    world, _state, _projects, passes = desk
    world.live = True
    world.ask("r1", age=10)
    passes(60)
    assert not world.told                              # three hours: the watcher's to settle, not the operator's
    passes(80)
    assert "start" not in world.calls
    assert world.told == ["Brand has a request waiting: main asks: do r1"]


def test_unfinished_work_is_reported_and_never_resumed(desk):
    world, _state, _projects, passes = desk
    world.left = "a row in progress"
    world.ask("r1")
    passes(5)
    assert not world.told
    passes(130)
    assert "start" not in world.calls and len(world.told) == 1 and "a row in progress" in world.told[0]


@pytest.mark.parametrize("left", ["unpushed commits", "uncommitted changes", "a row in progress"])
def test_a_diverged_checkout_is_told_to_merge_not_to_start(desk, left):
    """2026-12-23: Screensavers' main was 11 ahead and 7 behind, and the message said to start the runner, whose push GitHub
    would have refused."""
    world, _state, _projects, passes = desk
    world.left, world.apart = left, True
    world.ask("r1")
    passes(135)
    assert len(world.told) == 1 and left in world.told[0] and "merge them and push before a runner starts" in world.told[0]
    assert world.asked == 1                            # GitHub is asked for the message, not at every pass after it
    assert "Start the runner yourself" not in world.told[0] and "start" not in world.calls


def test_unpushed_commits_alone_still_ask_for_a_start(desk):
    world, _state, _projects, passes = desk
    world.left = "unpushed commits"
    world.ask("r1")
    passes(135)
    assert len(world.told) == 1 and "unpushed commits. Start the runner yourself" in world.told[0]


def test_diverged_asks_github_and_reads_a_real_checkout(tmp_path):
    def git(at, *args):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(at), *args],
                       check=True, capture_output=True, timeout=30)
    hub, repo, other, world = tmp_path / "hub", tmp_path / "repo", tmp_path / "other", on_call.World()
    hub.mkdir()
    git(hub, "init", "-q", "--bare", "-b", "main")
    repo.mkdir()
    git(repo, "init", "-q", "-b", "main")
    git(repo, "remote", "add", "origin", str(hub))
    git(repo, "commit", "-q", "--allow-empty", "-m", "one")
    git(repo, "push", "-q", "origin", "main")
    git(tmp_path, "clone", "-q", str(hub), str(other))
    git(repo, "commit", "-q", "--allow-empty", "-m", "here")
    assert not world.diverged(repo)
    git(other, "commit", "-q", "--allow-empty", "-m", "there")
    git(other, "push", "-q", "origin", "main")
    assert world.diverged(repo)                        # the copy of origin/main in repo is older than this push
    git(repo, "remote", "set-url", "origin", str(tmp_path / "gone"))
    assert world.diverged(repo)                        # GitHub out of reach: what was last fetched answers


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
    assert not any("with a request open" in t for t in world.told)     # its window may still be checking the build
    world.coming = False                                               # it failed, and its window says why
    passes()
    assert world.calls.count("start") == 2 and any("did not start" in t and "with a request open" in t for t in world.told)


def test_a_pass_that_dies_at_the_start_never_starts_it_again(desk, tmp_path):
    world, state, projects, _passes = desk
    world.ask("r1")

    def crash(*_args):
        raise KeyboardInterrupt
    world.window = crash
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
    passes(130)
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
    passes()                                                           # seen at work once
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


def test_a_session_opened_beside_a_start_still_in_its_checks_is_no_failed_start(desk):
    """2026-12-22, Minesweeper: another start was live 3 minutes into the service's own checks, and the operator was told
    that it did not start and to start it himself."""
    world, state, _projects, passes = desk
    world.ask("a")
    passes()
    assert world.calls.count("start") == 1
    world.live, world.ours, world.reqs[0]["state"] = True, False, "taken"
    world.shown_before = len(world.told)
    passes(3)
    said = world.told[world.shown_before:]
    assert state["active"] == {} and said == []
    assert world.calls.count("start") == 1 and "stop" not in world.calls


# What a program's brief (docs/unattended-prompt.md, "On call") has a run ask when .git/on-call is there at its start.
OWN_START = """for i in $(seq 30); do m=$(cat .git/on-call-session 2>/dev/null); if [ -n "$m" ] || [ ! -e .git/on-call ]; then break; fi; sleep 2; done; [ -n "$m" ] && [ "$m" = "$(tmux display-message -p -t "$TMUX_PANE" '#{session_id} #{session_created}')" ] && echo 'on call' || echo 'not on call'"""


@pytest.mark.parametrize("marked, said", [("$7 100", "on call"), ("$8 100", "not on call"), (None, "not on call")])
def test_only_the_run_the_service_started_is_on_call(tmp_path, marked, said):
    """2026-12-22: Minesweeper's own campaign found the note of a start beside it and took the on-call brief for its own."""
    (tmp_path / ".git").mkdir()
    (tmp_path / ".git/on-call").write_text("a\n")
    if marked:
        (tmp_path / ".git/on-call-session").write_text(marked)
    for name, body in (("tmux", "echo '$7 100'"), ("sleep", ":")):
        (tmp_path / name).write_text(f"#!/bin/sh\n{body}\n")
        (tmp_path / name).chmod(0o755)
    env = {**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}", "TMUX_PANE": "%1"}
    out = subprocess.run(["bash", "-c", OWN_START], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=30)
    assert out.stdout.strip() == said


def test_every_request_is_reported_whatever_was_said_of_another(desk):
    world, _state, _projects, passes = desk
    world.left = "uncommitted changes"
    world.ask("a")
    passes()
    world.ask("b")
    passes(130)
    assert len([t for t in world.told if "do b" in t]) == 1
    world.left = ""
    world.ask("c")
    passes()
    passes(130)                                                        # over six hours on call, then one more arrives
    world.ask("d", age=0)
    passes(130)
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
    world.ask("r1", age=400)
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
    # A program is listed and switched off until its first run, which switches it on (switch_on_begun).
    assert on >= {"Brand", "Fonts", "Iodine", "Heliograph", "SDK", "Calculator", "Minesweeper", "Screensavers",
                  "Sudoku"} and {"OS", "Notepad"} <= set(projects) and "OS" not in on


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


@pytest.mark.parametrize("engine", ["codex", "agy", "claude"])
@pytest.mark.parametrize("enabled", [True, False])
def test_an_idle_open_runner_is_woken_where_it_is(desk, engine, enabled):
    """2026-12-17: Calculator's runner sat at an empty prompt, parked on the SDK, and nothing told it the part had shipped.
    The operator keeps the window that is open, whatever its engine: "this way I do have control"."""
    world, _state, projects, passes = desk
    projects[0]["enabled"] = enabled                   # waking an open session starts no run
    world.live, world.ours, world.wakes, world.open_engine, world.percent["claude"] = True, False, "sent", engine, 50
    world.ask("a")
    passes(3)
    assert len(world.woken) == 1 and "a" in world.woken[0] and "start" not in world.calls and "stop" not in world.calls
    world.ask("b")
    passes(2)
    assert len(world.woken) == 2 and " b." in world.woken[1]


def test_a_request_of_the_watcher_wakes_an_open_runner_and_never_starts_one(desk):
    """2026-12-20: Heliograph's runner sat idle for an hour and a half under the watcher's request, which the timer left out
    as no project's, until the operator saw it. Who may start a stopped runner is the operator's list, and stays so."""
    world, _state, _projects, passes = desk
    world.ask("w", sender="impossible/watcher", age=500)
    passes(3)
    assert "start" not in world.calls and not world.told
    world.live, world.ours, world.wakes = True, False, "sent"
    passes(3)
    assert len(world.woken) == 1 and "w" in world.woken[0] and "start" not in world.calls


def test_an_open_runner_without_usage_is_left_and_oliver_writes(desk):
    world, _state, _projects, passes = desk
    world.live, world.ours, world.wakes = True, False, "sent"
    world.percent["codex"] = 12
    world.ask("a")
    passes(5)
    assert not world.woken and "stop" not in world.calls and "start" not in world.calls
    assert len(world.sent) == 1 and "open Codex window" in world.sent[0][0]


@pytest.mark.parametrize("agy,codex,claude,want", [(20, 99, 99, "agy"), (19, 99, 20, "claude"), (None, 99, 50, "claude"),
                                                   (19, 20, 19, "codex"), (0, 55, None, "codex")])
def test_the_operators_order_decides_who_starts(desk, agy, codex, claude, want):
    world, _state, _projects, passes = desk
    world.percent = {"agy": agy, "codex": codex, "claude": claude}
    world.ask("a")
    passes()
    assert world.engine == want and not world.sent


def test_without_usage_nothing_starts_oliver_writes_once_and_it_starts_after_the_reset(desk):
    world, _state, _projects, passes = desk
    world.percent = {"agy": 3, "codex": 19, "claude": None}
    world.ask("a")
    passes(20)
    assert "start" not in world.calls and len(world.sent) == 1
    assert "Gemini 3% left, Claude could not be read, Codex 19% left" in world.sent[0][1] and "do a" in world.sent[0][1]
    world.percent["agy"] = 100
    passes()
    assert world.calls.count("start") == 1


def test_claude_goes_first_until_the_end_of_the_operators_week(desk, monkeypatch):
    """Operator, 2026-12-22: Impossible projects start in Claude for a week; the floors and the fallbacks stay."""
    world, _state, _projects, passes = desk
    monkeypatch.setattr(on_call, "DATED_ORDER", CLAUDE_WEEK)
    first = datetime.datetime(2026, 12, 22, 1, 20, tzinfo=datetime.timezone.utc)
    last = datetime.datetime(2026, 12, 28, 21, 59, tzinfo=datetime.timezone.utc)              # 23:59 where the operator is
    after = last + datetime.timedelta(minutes=1)
    full = {"agy": (96, ""), "claude": (58, ""), "codex": (50, "")}
    assert [on_call.choose(full, at) for at in (first, last, after)] == ["claude", "claude", "agy"]
    low = {**full, "claude": (19, "")}
    assert on_call.choose(low, last) == "agy" and on_call.choose({**low, "agy": (19, "")}, last) == "codex"
    world.clock = last
    world.percent.update(agy=96, claude=58, codex=50)
    world.ask("a")
    passes()
    assert world.engine == "claude"


def test_codex_has_no_floor_until_the_end_of_the_operators_week(desk, monkeypatch):
    """Operator, 2026-12-19: ignore the 20% limit for Codex for a week; only that one."""
    world, _state, _projects, passes = desk
    monkeypatch.setattr(on_call, "NO_FLOOR", {"codex": DATED["codex"]})
    last = datetime.datetime(2026, 12, 26, 21, 59, tzinfo=datetime.timezone.utc)              # 23:59 where the operator is
    after = last + datetime.timedelta(minutes=1)
    assert not on_call.low({"codex": (0, "")}, "codex", last) and on_call.low({"codex": (19, "")}, "codex", after)
    for engine in ("agy", "claude"):
        assert on_call.low({engine: (19, "")}, engine, last)
    few = {"agy": (3, ""), "claude": (1, ""), "codex": (0, "")}
    assert on_call.choose(few, last) == "codex" and on_call.choose(few, after) is None
    assert on_call.choose({**few, "agy": (40, "")}, last) == "agy"                            # the order stays
    world.live, world.ours, world.wakes = True, False, "sent"
    world.percent["codex"], world.clock = 12, last - datetime.timedelta(hours=1)
    world.ask("a")
    passes(2)
    assert len(world.woken) == 1 and not world.sent


def test_a_notification_goes_once_its_request_is_taken(desk):
    world, state, _projects, passes = desk
    world.live, world.ours = True, False
    world.ask("a", age=400)
    world.ask("b", age=400)
    passes(2)
    assert sorted(world.tags) == ["a", "b"] and not world.gone
    world.reqs[0]["state"], world.goes = "taken", False
    passes()
    world.goes = True                                  # Windows did not take it: again at the next pass, then never again
    passes(3)
    assert world.gone == [["a"], ["a"]] and state["cleared"] == ["wait a"]


@pytest.mark.parametrize("way", ["waits", "open session", "unfinished work"])
def test_a_planned_request_is_shown_to_nobody(desk, way):
    """2026-12-23: "OS has a request waiting" stood on the operator's screen for seven hours. The run had planned it."""
    world, _state, _projects, passes = desk
    world.live, world.ours = way != "unfinished work", False
    world.wakes = "no writer pane" if way == "open session" else "busy"
    world.left = "a row in progress" if way == "unfinished work" else ""
    world.ask("a", age=400)
    world.ask("b", age=400)
    world.plan = {"a"}
    passes(3)
    assert world.tags == ["b"] and len(world.told) == 1 and "do b" in world.told[0]


def test_a_notification_goes_once_its_request_is_planned(desk):
    world, _state, _projects, passes = desk
    world.live, world.ours = True, False
    world.ask("a", age=400)
    passes(2)
    assert world.tags == ["a"] and not world.gone
    world.plan = {"a"}
    passes(3)
    assert world.gone == [["a"]] and len(world.told) == 1 and world.reqs[0]["state"] == "open"


def test_a_notice_shown_again_while_the_roadmap_could_not_be_read_goes_too(desk):
    world, _state, _projects, passes = desk
    world.live, world.ours = True, False
    world.ask("a", age=400)
    passes()
    world.plan = {"a"}
    passes()
    world.plan, world.wakes = set(), "no writer pane"
    passes()
    world.plan = {"a"}
    passes(3)
    assert world.tags == ["a", "a"] and world.gone == [["a"], ["a"]]


def test_a_planned_request_still_starts_and_wakes_a_runner(desk):
    world, _state, _projects, passes = desk
    world.plan = {"a", "b"}
    world.ask("a")
    passes()
    assert "start" in world.calls
    world.reqs[0]["state"], world.live, world.ours, world.wakes = "done", True, False, "sent"
    world.ask("b")
    passes(3)
    assert any("b" in text for text in world.woken)


def test_planned_reads_the_roadmap_on_main_and_nothing_else(tmp_path):
    def git(*args):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(tmp_path), *args],
                       check=True, capture_output=True, timeout=30)
    world = on_call.World()
    assert not world.planned(tmp_path / "gone", "17-ab") and not world.planned(tmp_path, "17-ab")      # git cannot read it
    git("init", "-q", "-b", "main")
    assert not world.planned(tmp_path, "17-ab")        # no main yet
    (tmp_path / "todo").mkdir()
    (tmp_path / "todo/TODO-01.md").write_text("  - **Requested-by:** impossible/apps 17-ab\n", encoding="utf-8")
    (tmp_path / "log.md").write_text("17-cd\n", encoding="utf-8")
    git("add", ".")
    assert not world.planned(tmp_path, "17-ab")        # written, and not committed
    git("commit", "-q", "-m", "plan")
    assert world.planned(tmp_path, "17-ab")
    assert not world.planned(tmp_path, "17-a") and not world.planned(tmp_path, "17-cd")
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    git("checkout", "-q", "--orphan", "bare")
    git("tag", "main", "refs/remotes/origin/main")
    git("branch", "-D", "main")
    assert world.planned(tmp_path, "17-ab")            # only GitHub's main has it
    git("update-ref", "-d", "refs/remotes/origin/main")
    assert not world.planned(tmp_path, "17-ab")        # a tag named main is no main


def test_a_later_request_gets_its_own_message(desk):
    world, _state, _projects, passes = desk
    world.percent = {"agy": 3, "codex": 1, "claude": 1}
    world.ask("a")
    passes(2)
    world.ask("b")
    passes(3)
    mails = [text for _, text in world.sent]
    assert len(mails) == 2 and "do a" in mails[0] and "do b" in mails[1] and "do a" not in mails[1]


def test_a_run_that_ended_early_is_never_taken_up(desk):
    world, _state, _projects, passes = desk
    world.early = "a run that ended early"
    world.ask("a")
    passes(130)
    assert "start" not in world.calls and "a run that ended early" in world.told[0]


def test_an_open_runner_nobody_sees_gets_a_window_before_it_is_woken(desk):
    world, _state, _projects, passes = desk
    world.live, world.ours, world.wakes, world.shows = True, False, "sent", False
    world.ask("a")
    passes(4)
    assert world.calls.count("window") == 1 and not world.woken        # one window, and nothing typed before it shows
    world.shows = True
    passes()
    assert len(world.woken) == 1


def test_a_request_that_comes_when_the_on_call_runner_is_done_is_told_to_it(desk):
    world, _state, _projects, passes = desk
    world.ask("a")
    passes(2)
    world.reqs[0]["state"] = "done"
    world.ask("b", age=0)
    passes(2)
    assert not world.woken                                             # still finishing its turn
    world.wakes = "sent"
    passes(3)
    assert len(world.woken) == 1 and "b" in world.woken[0] and "stop" not in world.calls


def test_nothing_is_typed_when_a_draft_appears_meanwhile(monkeypatch):
    world, ran = on_call.World(), []
    monkeypatch.setattr(on_call.World, "idle", lambda self, runner: "busy")
    monkeypatch.setattr(on_call, "run", lambda *a, **k: ran.append(a) or (0, ""))
    assert world.type(("x", "codex", "brand", "sock", "%1"), "hello") == "busy" and not ran


def test_a_message_that_does_not_go_is_tried_three_times(desk):
    world, _state, _projects, passes = desk
    world.percent, world.goes = {"agy": 3, "codex": 1, "claude": 1}, False
    world.ask("a")
    passes(10)
    assert len(world.sent) == 3


def test_a_runner_at_work_is_never_left_without_a_window(desk):
    world, _state, _projects, passes = desk
    world.ask("a")
    passes(3)
    assert "window" not in world.calls
    world.shows = False                                                # its window was closed
    passes()
    assert world.calls.count("window") == 1 and world.calls.count("start") == 1
    passes(9)
    assert world.calls.count("window") == 3                            # one that never shows is not opened for ever


def test_a_busy_runner_is_woken_when_its_turn_ends(desk):
    world, state, _, passes = desk
    world.live, world.ours = True, False
    world.ask("a")
    passes(2)
    assert not world.told and "a" not in state["tried"]
    world.wakes = "sent"
    passes()
    assert len(world.woken) == 1 and "a" in state["tried"]


def test_a_session_that_cannot_be_woken_is_reported_once_and_only_after_a_long_wait(desk):
    """2026-12-17: Fonts was at work, and a notification at 5 minutes read as if its request had failed."""
    world, _, _, passes = desk
    world.live, world.ours, world.wakes = True, False, "no writer pane"
    world.ask("a")
    passes(3)
    assert not world.told
    passes(130)
    assert len(world.told) == 1 and "no writer pane" in world.told[0]


def test_a_window_starts_one_run_and_never_again(tmp_path):
    """2026-12-17: an old window was run again after its start had failed, and started Brand a second time."""
    script = HERE.parents[2] / "watcher/on_call_window.sh"
    (tmp_path / ".git").mkdir()
    (tmp_path / "scripts").mkdir()
    (tmp_path / "scripts/unattended-run.py").write_text(
        "import sys\nopen('ran', 'a').write(sys.argv[1] + ' ')\nprint('refused: no disk')\nsys.exit(1)\n")

    def window():
        return subprocess.run(["bash", str(script), "agy"], cwd=tmp_path, stdin=subprocess.DEVNULL, capture_output=True,
                              text=True, timeout=60).stdout
    assert "This start is over" in window() and not (tmp_path / "ran").exists()
    on_call.World().note(tmp_path, ["r1"])
    assert "It did not start" in window() and (tmp_path / "ran").read_text() == "start "
    assert "refused: no disk" in (tmp_path / ".git/on-call-start.log").read_text()
    assert not on_call.World().starting(tmp_path, "agy")
    assert "This start is over" in window() and (tmp_path / "ran").read_text() == "start "


def test_usage_is_the_lowest_window_and_a_passed_reset_is_full(tmp_path):
    now = datetime.datetime(2026, 12, 17, tzinfo=datetime.timezone.utc)
    before, after = now.timestamp() - 60, now.timestamp() + 60

    class Out:
        stdout = "Gemini Models\tWeekly Limit Remaining\t41%\tx\nGemini Models\tFive Hour Limit Remaining\t9%\tx\nClaude and GPT models\tWeekly Limit Remaining\t2%\tx\n"
    assert usage_left.agy(now, lambda *a, **k: Out) == 9
    day = tmp_path / "2026/12/17"
    day.mkdir(parents=True)
    log = day / "a.jsonl"

    def limits(used, reset):
        row = {"payload": {"rate_limits": {"limit_id": "codex", "primary": {"used_percent": used, "resets_at": reset}, "secondary": None}}}
        log.write_text('cut "rate_limits"\n' + json.dumps(row) + "\n{}\n")
    limits(81, after)
    assert usage_left.codex(now, tmp_path) == 19
    limits(81, before)
    assert usage_left.codex(now, tmp_path) == 100 and usage_left.codex(now, tmp_path / "none") is None
    other = day / "b.jsonl"                            # written later, with an older reading
    limits(81, after)
    log.write_text(log.read_text().replace('{"payload"', '{"timestamp": "2026-12-17T02:00Z", "payload"'))
    other.write_text('{"timestamp": "2026-12-17T01:00Z", "payload": {"rate_limits": {"limit_id": "codex", "primary": {"used_percent": 5}}}}\n')
    assert usage_left.codex(now, tmp_path) == 19
    card = tmp_path / "c.json"
    card.write_text(json.dumps({"rate_limits": {"five_hour": None, "seven_day": {"used_percentage": 87, "resets_at": "2026-12-19T00:00:00.000Z"}}}))
    assert usage_left.claude(now, card) == 13


def test_only_an_empty_prompt_after_a_finished_turn_is_idle():
    codex, claude = "\u203a", "\u276f"
    foot = "\n\n  GPT-6.3-Astra medium\n  ? for shortcuts\n"
    assert on_call.idle(f"  Returned to idle.\n\n{codex} Ask Codex to do anything{foot}", "codex")
    assert not on_call.idle(f"  Working (3s esc to interrupt)\n\n{codex} Ask Codex to do anything{foot}", "codex")
    assert not on_call.idle(f"{codex} Ask Codex to do anything\n\n{codex} half a thought{foot}", "codex")     # a draft
    assert not on_call.idle(f"{codex} 1. Trust all and continue{foot}", "codex") and not on_call.idle("", "codex")
    cron = "  \u25cf [02:16:37] cron (every 5 minutes) running\n"
    task = "  \u25cf [02:16:05] python3 -m unittest running\n"
    assert on_call.idle(f"done\n----\n>\n----\n{cron}? for shortcuts   Gemini 4 Neon\n", "agy")
    assert on_call.idle(f"----\n> Auto mode: edits & safe commands auto-approved (shift+tab to cycle)\n----\n{cron}? for shortcuts\n", "agy")
    assert not on_call.idle(f"done\n----\n>\n----\n{task}{cron}? for shortcuts   Gemini 4 Neon\n", "agy")     # waits for its own job
    assert not on_call.idle(f"----\n>\n----\n{cron}esc to cancel   Gemini 4 Neon\n", "agy")
    assert not on_call.idle("----\n> half\n----\n? for shortcuts\n", "agy")
    assert on_call.idle(f"Done.\n----\n{claude}\u00a0\n----\n  auto mode on\n", "claude")
    assert not on_call.idle(f"Done. 1 shell still running\n----\n{claude}\u00a0\n----\n", "claude")
    assert not on_call.idle(f"Thinking (esc to interrupt)\n----\n{claude}\n----\n", "claude")


@pytest.mark.parametrize("was_up", [False, True])
def test_a_live_session_of_someone_else_keeps_the_request_and_nobody_is_told(desk, was_up):
    """2026-12-22, Minesweeper: a session was working on the request, and the notice said "It did not start"."""
    world, state, _projects, passes = desk
    world.ask("r1")
    passes()
    if was_up:
        passes()                                                       # seen with its marker, then replaced
    world.ours = False
    passes(3)
    assert world.live and "Brand" not in state["active"]
    assert not [t for t in world.told if "with a request open" in t or "Finished" in t]
    assert world.calls.count("start") == 1 and "stop" not in world.calls


def test_a_failed_start_names_its_reason_because_the_window_is_gone(desk):
    world, _state, _projects, passes = desk
    world.said = "FAIL check build: exit 1 start: the preflight refused the run"
    world.ask("a")
    passes()
    world.live, world.coming = False, False                            # the preflight refused; the window took its note
    passes(3)
    assert "It did not start (FAIL check build: exit 1" in world.told[-1] and "Start it yourself" in world.told[-1]


def test_start_said_reads_the_fail_lines_the_window_kept(tmp_path):
    (tmp_path / ".git").mkdir()
    assert on_call.World().start_said(tmp_path) == ""
    (tmp_path / ".git/on-call-start.log").write_text("PASS disk: ok\nFAIL check build: exit 1: x\n"
                                                     "start: the preflight refused the run\n")
    assert on_call.World().start_said(tmp_path) == "FAIL check build: exit 1: x start: the preflight refused the run"


def test_a_notice_also_goes_to_telegram_from_oliver_and_counts_when_only_telegram_takes_it(monkeypatch):
    calls = []

    def run(cmd, timeout=60, cwd=None, env=None, text_in=None):
        calls.append(cmd)
        return (1, "no desktop") if cmd[0] == on_call.POWERSHELL else (0, "")
    monkeypatch.setattr(on_call, "run", run)
    assert on_call.World().tell("Screensavers on call", "It did not start (FAIL check build)")
    said = [c for c in calls if "telegram" in c]
    assert said and said[0][1:5] == ["telegram", "say", "--from", "oliver-grant"] and "FAIL check build" in said[0][5]


def test_start_said_keeps_the_head_of_a_long_fail_line(tmp_path):
    (tmp_path / ".git").mkdir()
    (tmp_path / ".git/on-call-start.log").write_text("FAIL check build: exit 1: " + "x" * 500 + "\n"
                                                     "start: the preflight refused the run\n")
    said = on_call.World().start_said(tmp_path)
    assert said.startswith("FAIL check build: exit 1") and said.endswith("start: the preflight refused the run")


def test_a_failed_window_waiting_for_enter_does_not_hold_the_start_lock(tmp_path):
    """2026-12-17: a window left open after a failed start held the lock; every later start was refused."""
    script = HERE.parents[2] / "watcher/on_call_window.sh"
    (tmp_path / ".git").mkdir()
    (tmp_path / "scripts").mkdir()
    (tmp_path / "scripts/unattended-run.py").write_text("import sys\nprint('refused')\nsys.exit(1)\n")
    on_call.World().note(tmp_path, ["r1"])
    win = subprocess.Popen(["bash", str(script), "agy"], cwd=tmp_path, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                           text=True, start_new_session=True)
    try:
        seen = ""
        while "Press Enter" not in seen:
            line = win.stdout.readline()
            assert line, seen
            seen += line
        free = subprocess.run(["flock", "-n", str(tmp_path / ".git/on-call.lock"), "true"], timeout=10)
        assert free.returncode == 0, "the waiting window still holds the start lock"
    finally:
        win.communicate("\n", timeout=30)


def test_what_needs_nobody_shows_no_notification(monkeypatch):
    """2026-12-20: 28 of 45 messages in two days told the operator that something goes on."""
    shown = []
    monkeypatch.setattr(on_call, "run", lambda cmd, *a, **k: (shown.append(cmd), (0, ""))[1])
    assert on_call.World().tell("Brand goes on", "r1", stay=False) and not shown
    assert on_call.World().tell("Brand has a request waiting", "r1") and len(shown) == 2          # on the screen and to Oliver


def test_a_window_gets_the_full_windows_path_whoever_owns_the_socket(monkeypatch):
    """2026-12-23: the Iodine and Heliograph windows had one Windows folder on PATH, taken from the window before them."""
    seen = []
    monkeypatch.setattr(on_call, "run", lambda args, *_a, **_k: seen.append(args) or (0, ""))
    assert on_call.World().window("Iodine", "/repo", "claude", start=True) == ""
    script = seen[0][-1]
    path, start = script.index("$env:Path = "), script.index("Start-Process")
    assert path < start and '("Path", "Machine")' in script[path:start] and '("Path", "User")' in script[path:start]


@pytest.mark.skipif(not os.path.exists(on_call.POWERSHELL), reason="needs Windows")
def test_the_full_path_finds_windows_programs_from_a_short_one():
    script = '$env:Path = "C:\\none"; ' + on_call.FULL_PATH + "(Get-Command cmd.exe, powershell.exe).Name"
    rc, out = on_call.run([on_call.POWERSHELL, "-NoProfile", "-NonInteractive", "-Command", script], env=on_call.windows_env())
    assert rc == 0 and out.split() == ["cmd.exe", "powershell.exe"], out


@pytest.mark.parametrize("enabled, started, told", [(False, False, 0), (False, True, 1), (True, False, 1)])
def test_a_project_that_is_only_a_plan_gets_no_waiting_notification(desk, enabled, started, told):
    """2026-12-23: "Notepad has a request waiting" stood on the operator's screen, and nobody works on Notepad yet."""
    world, _state, projects, passes = desk
    projects[0]["enabled"], world.started, world.left = enabled, started, "a row in progress"
    world.ask("r1")
    passes(140)
    assert len(world.told) == told and "start" not in world.calls


def test_a_notification_about_a_plan_is_taken_off_the_screen(desk):
    world, _state, projects, passes = desk
    projects[0]["enabled"] = False
    world.ask("r1")
    passes(140)
    assert len(world.told) == 1 and not world.gone
    world.started = False
    passes(2)
    assert world.gone == [["r1"]]


def test_a_ticked_row_of_its_plan_says_a_project_has_begun(tmp_path):
    world, plan = on_call.World(), tmp_path / "todo/implementation-plan.md"
    assert world.begun(tmp_path)                                       # no plan to read: its requests are still told
    plan.parent.mkdir()
    plan.write_text("A shipped row reads [x].\n\n| [ ] | Window |\n")
    assert not world.begun(tmp_path)
    plan.write_text("| [x] | Window |\n")
    assert world.begun(tmp_path)
    plan.write_bytes(b"\xff\xfe")
    assert world.begun(tmp_path)                                       # not readable is not "only a plan"


@pytest.mark.parametrize("wakes, usage", [("no writer pane", 65), ("sent", 13), ("idle", 13)])
def test_a_plan_says_nothing_beside_an_open_session_either(desk, wakes, usage):
    world, _state, projects, passes = desk
    projects[0]["enabled"], world.started = False, False
    world.live, world.ours, world.wakes = True, False, wakes
    world.open_engine, world.percent = "claude", dict.fromkeys(world.percent, usage)
    world.ask("a")
    passes(140)
    assert not world.told and not world.sent and not world.woken


def test_the_first_run_of_a_planned_project_switches_it_on_once(desk):
    """Operator, 2026-12-16: on call is off for a program until its runner is first started, then it is on."""
    world, _state, projects, passes = desk
    del projects[1:]
    projects[0]["enabled"], world.started = False, False
    passes(3)
    assert not world.switched and "sdk" not in world.calls             # nobody works there yet
    world.opened, world.stuck = True, True
    passes(2)
    assert "sdk" not in world.calls                                    # a switch that cannot be written asks nobody
    world.stuck, world.sdk = False, False
    passes(2)
    assert not world.switched and not projects[0]["enabled"]           # the SDK could not be asked: tried again
    world.sdk = True
    passes(3)
    assert world.switched == ["Brand"] and projects[0]["enabled"] and world.calls.count("sdk") == 3
    world.opened = False                                               # its run ends; a request now starts it like any other
    world.started = True                                               # said for OS, whose lane asks
    projects.append(project("OS", "impossible/main", False))
    world.ask("r1")
    passes(1)
    assert "start" in world.calls


def test_a_project_switched_off_on_purpose_stays_off(desk):
    world, _state, projects, passes = desk
    projects[0]["enabled"], world.opened = False, True                 # it has shipped, and its session is open
    passes(3)
    assert not world.switched and "sdk" not in world.calls


def test_switching_on_changes_one_line_of_the_real_list(tmp_path):
    path = tmp_path / "on-call.toml"
    path.write_text(on_call.CONFIG.read_text(encoding="utf-8").replace("enabled = false\n", "enabled = false  # planned\n"),
                    encoding="utf-8")
    before = path.read_text(encoding="utf-8").splitlines()
    name = next(p["name"] for p in on_call.load_config(path) if not p["enabled"] and p["name"] != "OS")
    on_call.World().switch_on(name, path)
    after = path.read_text(encoding="utf-8").splitlines()
    assert [(a, b) for a, b in zip(before, after, strict=True) if a != b] == [("enabled = false  # planned", "enabled = true  # planned")]
    assert {p["name"]: p["enabled"] for p in on_call.load_config(path)}[name]
    with pytest.raises(ValueError):
        on_call.World().switch_on(name, path)                          # it is on already


def test_an_own_session_is_a_listed_run_that_is_open(tmp_path, monkeypatch):
    listed = [{"name": "n", "kind": "campaign", "repository": "../N", "session": "impossible-n-run", "server": "-L kit"},
              {"name": "o", "kind": "campaign", "repository": "../O", "session": "impossible-n-run"},
              {"name": "m", "kind": "manual", "repository": "../M", "session": "impossible-m-terminal"}]
    monkeypatch.setattr(on_call.sessions, "load", lambda _root: listed)
    monkeypatch.setattr(on_call, "run", lambda cmd, *_a, **_k: (0, "impossible-n-run\nimpossible-m-terminal") if cmd[2].endswith("/kit") else (1, ""))
    world = on_call.World()
    assert world.own_session((on_call.ROOT / "../N").resolve())
    assert not world.own_session((on_call.ROOT / "../O").resolve())    # the same name on another tmux server is not its run
    assert not world.own_session((on_call.ROOT / "../M").resolve())    # the operator's own terminal is not a run
