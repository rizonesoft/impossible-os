#!/usr/bin/env python3
"""Lane lifecycle: interrupted at any step, the next lane command repairs it (TODO-08 four-lane workflow).

scripts/lanes.py owns the lanes' lifecycle: every command reconciles the lane's one record with what runs
(tagged processes confirmed by PID plus /proc start time, tagged tmux sessions), then acts in steps that
are each safe to repeat. The class regression interrupts start, stop and a heartbeat tick recovering a
crashed writer at every step they pass, with SIGINT, SIGTERM and SIGKILL, then runs the next command and
checks that the records match reality and that no operator session or window was touched. A fake tmux
(fake_tmux.py) runs real pane processes, so /proc is real; every process a test starts is reaped by
process group at teardown.
"""
import contextlib
import hashlib
import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent
GIT = ["git", "-c", "user.email=t@example.com", "-c", "user.name=T", "-c", "commit.gpgsign=false"]
_spec = importlib.util.spec_from_file_location("four_lanes_map", HERE / "test_four_lanes.py")
FOUR_LANE_MAP = None


def _four_lane_map() -> str:
    global FOUR_LANE_MAP
    if FOUR_LANE_MAP is None:
        mod = importlib.util.module_from_spec(_spec)
        _spec.loader.exec_module(mod)
        FOUR_LANE_MAP = mod.FOUR_LANE_MAP
    return FOUR_LANE_MAP


def run(argv, env, cwd, check=False, timeout=120):
    r = subprocess.run(argv, env=env, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise AssertionError(f"{argv} failed ({r.returncode}): {r.stdout}{r.stderr}")
    return r


@pytest.fixture
def lane_env(tmp_path):
    primary = tmp_path / "primary"
    for rel in ("scripts/lanes.py", "scripts/lane_bus.py", "scripts/lane.sh", "scripts/review_pin.py", "scripts/lane_registry.py",
                "scripts/todo_fence.py", "scripts/todo-graph/cache_schema.py",   # the bus reads sections with these
                "scripts/agy-hook-bridge.py", "scripts/overnight/lane-heartbeat.sh",
                "docs/infrastructure/lane-prompts/orchestrator.md", "docs/infrastructure/lane-prompts/worker.md",
                ".agents/hooks.json", ".agents/skills.json"):
        (primary / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, primary / rel)
    (primary / ".conclave").mkdir()
    # A long liveness deadline, so the fixture's hour-long heartbeat interval (no automatic ticks during
    # a test) stays inside it, as the lifecycle requires.
    (primary / ".conclave/lanes.toml").write_text(_four_lane_map().replace("stale_secs = 180", "stale_secs = 7200", 1))
    (primary / ".conclave/registry.toml").write_text("")      # the lane registry: no session beside any lane
    for d in ("src/kernel", "user", "docs/design", "todo/02-kernel-core"):
        (primary / d).mkdir(parents=True, exist_ok=True)
    (primary / "COUNT.md").write_text("0\n")
    (primary / "README.md").write_text("# r\n")
    subprocess.run([*GIT, "init", "-q", "-b", "main", str(primary)], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "add", "-A"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "commit", "-qm", "seed"], check=True, timeout=30)
    bindir = tmp_path / "bin"
    bindir.mkdir()
    (bindir / "tmux").write_text(f"#!/bin/sh\nexec {sys.executable} {HERE / 'fake_tmux.py'} \"$@\"\n")
    (bindir / "agy").write_text(f"#!/bin/sh\nprintf '%s' \"$*\" > {tmp_path}/agy-args.$$\n"
                                f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done\n")
    # A Codex writer: records the arguments it was started with, then waits like the agy fake.
    # Written whole then renamed: a test that waits for the file never reads it half-written.
    (bindir / "codex").write_text(f"#!/bin/sh\nprintf '%s\\n' \"$@\" > \"{tmp_path}/codex-argv.tmp\" && "
                                  f"mv \"{tmp_path}/codex-argv.tmp\" \"{tmp_path}/codex-argv\"\n"
                                  f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done\n")
    for f in ("tmux", "agy", "codex"):
        (bindir / f).chmod(0o755)
    fake = tmp_path / "tmux-server"
    env = {**{k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX", "GIT_"))},
           "PATH": f"{bindir}:{os.environ['PATH']}", "XDG_STATE_HOME": str(tmp_path / "state"),
           "FAKE_TMUX_DIR": str(fake), "LANE_HEARTBEAT_SECS": "3600", "LANE_STOP_WAIT_SECS": "2",
           "AGY_SETTINGS_PATH": str(tmp_path / "no-settings.json"), "RUN_AGY_BRAIN_DIR": str(tmp_path / "brain"),
           "RUN_MAIN_LOCK": str(tmp_path / "main.lock"),
           # Every stop starts its finisher before it tears anything down (section 75 round 1); bounded
           # here so a test that leaves a stop pending never leaves one running for the default hour.
           "LANE_FINISH_SECS": "90"}
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    for name in ("operator-scratch", "impossible-os-orchestrator"):      # an operator's, one with a lane's base name
        run(["tmux", "new-session", "-d", "-s", name, "--", "bash", "-c", loop], env, primary, check=True)
    ctx = {"primary": primary, "env": env, "fake": fake, "state": tmp_path / "state"}
    ctx["operator"] = _operator_snapshot(ctx)
    yield ctx
    beat = str(primary / "scripts/overnight/lane-heartbeat.sh").encode()
    for d in Path("/proc").glob("[0-9]*"):          # this test's stop finishers and lane heartbeats
        try:
            argv = d.joinpath("cmdline").read_bytes().split(b"\0")
        except OSError:
            continue
        # A heartbeat loops forever by design; a test that ends before its lane's stop must not leave one.
        if (str(primary / "scripts/lanes.py").encode() in argv and b"finish-stop" in argv) or beat in argv:
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.killpg(int(d.name), signal.SIGKILL)
    pids = (fake / "pids").read_text().split() if (fake / "pids").exists() else []
    for pid in pids:
        for target in (-int(pid), int(pid)):
            try:
                os.kill(target, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass                                  # already gone: nothing of this test left to stop


def _fake_state(ctx) -> dict:
    try:
        return json.loads((ctx["fake"] / "state.json").read_text())
    except (OSError, ValueError):
        return {"sessions": {}}


def _operator_snapshot(ctx) -> dict:
    s = _fake_state(ctx)["sessions"]
    return {n: [p["pid"] for p in s[n]["panes"]] for n in ("operator-scratch", "impossible-os-orchestrator")}


def _alive(pid: int) -> bool:
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[0] not in ("Z", "X")
    except (OSError, IndexError):
        return False


def _tagged(ctx, lane: str) -> dict[str, list[int]]:
    out: dict[str, list[int]] = {"writer": [], "heartbeat": []}
    for d in Path("/proc").glob("[0-9]*"):
        try:
            env = dict(e.split("=", 1) for e in d.joinpath("environ").read_bytes().decode(errors="replace").split("\0") if "=" in e)
        except OSError:
            continue
        tag = env.get("IMPOSSIBLE_OS_LANE_PROC", "")
        if env.get("IMPOSSIBLE_OS_PRIMARY_ROOT") == str(ctx["primary"]) and tag.split(":")[1:2] == [lane] and _alive(int(d.name)):
            try:
                parent = int(d.joinpath("stat").read_text().rsplit(") ", 1)[1].split()[1])
            except (OSError, IndexError, ValueError):
                continue                      # it exited after its environment was read: not running
            penv = {}
            try:
                penv = dict(e.split("=", 1) for e in Path(f"/proc/{parent}/environ").read_bytes().decode(errors="replace").split("\0") if "=" in e)
            except OSError:
                pass                          # the parent exited: this process is then the top-most of its tag
            if penv.get("IMPOSSIBLE_OS_LANE_PROC") != tag:
                out[tag.split(":")[0]].append(int(d.name))
    return out


def lane(ctx, *args, **env_extra):
    return run(["bash", str(ctx["primary"] / "scripts/lane.sh"), *args], {**ctx["env"], **env_extra}, ctx["primary"])


def assert_consistent(ctx, lane_name="main") -> None:
    """The record matches what runs; launcher sessions exist exactly for running processes; operator
    sessions are untouched."""
    life = _life(ctx, lane_name)
    procs = _tagged(ctx, lane_name)
    sessions = _fake_state(ctx)["sessions"]
    for kind in ("writer", "heartbeat"):
        rec = life.get(kind) or {}
        running = procs[kind]
        assert len(running) <= 1, (kind, running)
        if running:
            assert rec.get("pid") == running[0], (kind, rec, running)
            assert rec.get("session") in sessions, (kind, rec, list(sessions))
        else:
            assert not rec.get("pid"), (kind, rec)
    ours = [n for n, s in sessions.items() if s["env"].get("IMPOSSIBLE_OS_PRIMARY_ROOT") == str(ctx["primary"])]
    live_sessions = {(life.get(k) or {}).get("session") for k in ("writer", "heartbeat") if (life.get(k) or {}).get("pid")}
    assert set(ours) <= live_sessions, (ours, live_sessions)            # no orphaned launcher session
    for name, pids in ctx["operator"].items():
        assert name in sessions and [p["pid"] for p in sessions[name]["panes"]] == pids, name
        assert all(_alive(p) for p in pids), name


def _wait(pred, secs=10.0):
    end = time.monotonic() + secs
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(0.1)
    return pred()


def _writer(ctx) -> int:
    """The running writer's PID; on none, fail with what the lifecycle logged and recorded."""
    found = _tagged(ctx, "main")["writer"]
    if found:
        return found[0]
    sdir = ctx["state"] / "impossible-os/lanes/sessions/main"
    log = (sdir / "heartbeat.log").read_text() if (sdir / "heartbeat.log").exists() else ""
    calls = (ctx["fake"] / "calls.log").read_text().splitlines()[-15:]
    raise AssertionError(f"no writer running\nlife={(sdir / 'life.json').read_text()}\nlog={log[-1500:]}\ncalls={calls}")


def _quiesce(ctx, lane_name="main", secs=30.0) -> None:
    """Wait until no launch of LANE is in progress: every recorded entry is registered or gone, and the
    record names what runs (a restored heartbeat may be recovering the writer meanwhile)."""
    path = ctx["state"] / "impossible-os/lanes/sessions" / lane_name / "life.json"

    def quiet() -> bool:
        try:
            life = json.loads(path.read_text()) if path.exists() else {}
        except (OSError, ValueError):
            return False                              # mid-replace: look again
        procs = _tagged(ctx, lane_name)
        return all(((life.get(k) or {}).get("pid") is not None or not life.get(k))
                   and [(life.get(k) or {}).get("pid")] == (procs[k] or [None]) for k in ("writer", "heartbeat"))
    _wait(quiet, secs)
    _settle(ctx, lane_name)


def _settle(ctx, lane_name: str = "main") -> None:
    """Let LANE's pane that waited for the lane lock finish registering and exec its writer."""
    def started() -> bool:
        try:
            return all(Path(f"/proc/{p}/cmdline").read_bytes().startswith((b"/bin/sh", b"sh", b"bash"))
                       for p in _tagged(ctx, lane_name)["writer"])
        except OSError:
            return False                              # it exited while being read: look again
    _wait(started, 15)


def test_start_stop_status_round_trip(lane_env):
    ctx = lane_env
    r = lane(ctx, "start", "orchestrator")
    assert r.returncode == 0, r.stderr
    _settle(ctx)
    assert lane(ctx, "status", "orchestrator").returncode == 0
    assert_consistent(ctx)
    assert len(_tagged(ctx, "main")["writer"]) == 1 and len(_tagged(ctx, "main")["heartbeat"]) == 1
    r = lane(ctx, "stop", "orchestrator")
    assert r.returncode == 0, r.stderr
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}
    assert_consistent(ctx)


def _steps(ctx, *args, **env) -> list[str]:
    trace = ctx["state"].parent / f"trace-{'-'.join(args)}"
    trace.unlink(missing_ok=True)
    r = lane(ctx, *args, LANE_LIFE_TRACE=str(trace), **env)
    assert r.returncode == 0, r.stderr
    return list(dict.fromkeys(trace.read_text().split())) if trace.exists() else []


def test_a_malformed_record_is_rebuilt_from_what_runs(lane_env):
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _settle(ctx)
    writer = _tagged(ctx, "main")["writer"][0]
    (ctx["state"] / "impossible-os/lanes/sessions/main/life.json").write_text("garbage{")
    assert lane(ctx, "status", "orchestrator").returncode == 0
    life = _life(ctx, "main")
    assert life["writer"]["pid"] == writer and life["armed"] is True
    assert_consistent(ctx)
    assert lane(ctx, "stop", "orchestrator").returncode == 0
    assert_consistent(ctx)


def test_a_record_with_fields_of_the_wrong_type_is_rebuilt(lane_env):
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _settle(ctx)
    writer = _tagged(ctx, "main")["writer"][0]
    path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
    path.write_text(json.dumps({"sockets": 42, "writer": "x", "heartbeat": {"pid": "1"}, "recovery": [], "stopping": "no"}))
    r = lane(ctx, "status", "orchestrator")
    assert r.returncode == 0, r.stderr
    life = json.loads(path.read_text())
    assert life["writer"]["pid"] == writer and life["armed"] is True and isinstance(life["sockets"], list)
    assert_consistent(ctx)
    r = lane(ctx, "stop", "orchestrator")
    assert r.returncode == 0, r.stderr
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}
    assert_consistent(ctx)


def test_a_live_entry_missing_a_routing_field_is_rebuilt_from_its_pane(lane_env):
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _settle(ctx)
    path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
    life = json.loads(path.read_text())
    socket = life["writer"].pop("socket")
    path.write_text(json.dumps(life))
    r = lane(ctx, "status", "orchestrator")
    assert r.returncode == 0, r.stderr
    rebuilt = json.loads(path.read_text())["writer"]
    assert rebuilt["pid"] == life["writer"]["pid"] and rebuilt["socket"] == socket, rebuilt
    r = lane(ctx, "stop", "orchestrator")
    assert r.returncode == 0, r.stderr
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}
    assert_consistent(ctx)


def test_a_tagged_helper_a_crashed_writer_left_is_never_adopted(lane_env):
    """A writer's child carries the writer's tag; when the writer crashes and the child lives on, it is
    top-most of its tag but not the pane process, so the next due tick launches a real writer."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _settle(ctx)
    writer = _writer(ctx)
    env = dict(e.split("=", 1) for e in Path(f"/proc/{writer}/environ").read_bytes().decode().split("\0") if "=" in e)
    helper = subprocess.Popen(["bash", "-c", f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"],
                              env=env, start_new_session=True)
    try:
        os.kill(writer, signal.SIGKILL)                # the writer alone: its helper survives
        _wait(lambda: not _alive(writer))
        life_path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
        life = json.loads(life_path.read_text())
        life["recovery"] = {}
        life_path.write_text(json.dumps(life))
        run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "tick", "main"], ctx["env"], ctx["primary"])
        _settle(ctx)
        rec = json.loads(life_path.read_text())["writer"]
        assert rec and rec["pid"] not in (writer, helper.pid), rec
        assert _alive(rec["pid"]) and helper.poll() is None
    finally:
        os.killpg(helper.pid, signal.SIGKILL)
        helper.wait(timeout=10)
    assert lane(ctx, "stop", "orchestrator").returncode == 0
    assert_consistent(ctx)


def test_single_lane_admission_counts_an_unanswerable_busy_check_as_busy(lane_env):
    """run.sh admits itself only on an explicit idle answer: a lane lock held past the busy check's
    deadline is busy, never idle."""
    ctx = lane_env
    common = REPO / "scripts/overnight/run-common.sh"
    probe = f'cd "{ctx["primary"]}" && source "{common}" && run_four_lanes_busy main; echo "rc=$?"'
    idle = run(["bash", "-c", probe], ctx["env"], ctx["primary"])
    assert "rc=1" in idle.stdout, idle.stdout + idle.stderr
    lock = ctx["state"] / "impossible-os/lanes/locks/main.lock"
    lock.parent.mkdir(parents=True, exist_ok=True)
    holder = subprocess.Popen(["flock", str(lock), "sleep", "60"], start_new_session=True)
    try:
        time.sleep(0.5)
        held = run(["bash", "-c", probe], ctx["env"], ctx["primary"], timeout=120)
        assert "rc=0" in held.stdout and "cannot tell" in held.stdout, held.stdout + held.stderr
    finally:
        os.killpg(holder.pid, signal.SIGKILL)
        holder.wait(timeout=10)


def _stop_request_file(ctx, root: Path | None = None) -> Path:
    """A repository's own stop request (scripts/lanes.py _stop_request_path)."""
    key = hashlib.sha256(str((root or ctx["primary"]).resolve()).encode()).hexdigest()[:16]
    return ctx["state"] / "impossible-os/lanes/sessions" / f"stop-request-{key}.json"


def _pending(ctx, root: Path | None = None) -> set:
    """The lanes a repository's stop journal names as pending. The journal is kept after its stops are
    finished (its generation counter must never restart, the single-transaction lane lifecycle), so "no stop pending" is an
    empty "at", not a missing file."""
    f = _stop_request_file(ctx, root)
    if not f.exists():
        return set()
    return set(json.loads(f.read_text()).get("at") or {})


def _life(ctx, lane_name: str) -> dict:
    """LANE's lifecycle record; a lane with nothing has none, which reads as empty."""
    path = ctx["state"] / "impossible-os/lanes/sessions" / lane_name / "life.json"
    return json.loads(path.read_text()) if path.exists() else {}


def _set_life(ctx, lane_name: str, life: dict) -> None:
    (ctx["state"] / "impossible-os/lanes/sessions" / lane_name / "life.json").write_text(json.dumps(life))


def test_a_stale_routing_field_never_directs_teardown_at_another_lane(lane_env):
    """Two live lanes; lane-1's record is left naming lane-2's session. Stopping lane-1 stops lane-1's
    own writer and leaves lane-2's running: where a process is reached comes from the process."""
    ctx = lane_env
    for name in ("orchestrator", "lane-1"):
        r = lane(ctx, "start", name)
        assert r.returncode == 0, r.stderr
    _quiesce(ctx, "main")
    _quiesce(ctx, "lane-1")
    main_w, w1 = _life(ctx, "main")["writer"], _life(ctx, "lane-1")["writer"]
    _set_life(ctx, "lane-1", {**_life(ctx, "lane-1"), "writer": {**w1, "session": main_w["session"], "pane": main_w["pane"]}})
    r = lane(ctx, "stop", "lane-1")
    assert r.returncode == 0, r.stderr
    assert _alive(main_w["pid"]) and not _alive(w1["pid"]), (main_w, w1)
    assert main_w["session"] in _fake_state(ctx)["sessions"]
    assert lane(ctx, "stop", "orchestrator").returncode == 0
    assert_consistent(ctx)


def test_no_record_shape_can_direct_teardown_at_another_lane(lane_env):
    """The class: whatever lane-1's record names (a registered entry or a launch not yet registered,
    pointing at main's session), stopping lane-1 never touches main. Teardown kills only sessions tmux
    tags as lane-1's own."""
    ctx = lane_env
    for name in ("orchestrator", "lane-1"):
        assert lane(ctx, "start", name).returncode == 0
    _quiesce(ctx, "main")
    _quiesce(ctx, "lane-1")
    main_w = _life(ctx, "main")["writer"]
    me_start = Path(f"/proc/{os.getpid()}/stat").read_text().rsplit(") ", 1)[1].split()[19]
    pending = {"token": "0123456789abcdef", "session": main_w["session"], "socket": main_w["socket"], "pid": None,
               "launcher_pid": os.getpid(), "launcher_start": me_start}       # a live launcher: the entry is kept
    registered = {**_life(ctx, "lane-1")["writer"], "session": main_w["session"]}
    _set_life(ctx, "lane-1", {**_life(ctx, "lane-1"), "writer": registered})   # lane-1 running: a stale field
    r = lane(ctx, "stop", "lane-1")
    assert _alive(main_w["pid"]) and main_w["session"] in _fake_state(ctx)["sessions"], r.stderr
    # lane-1 stopped, its record left naming a launch of its own that points at main's session.
    _set_life(ctx, "lane-1", {**_life(ctx, "lane-1"), "armed": True, "writer": pending})
    r = lane(ctx, "stop", "lane-1")
    assert _alive(main_w["pid"]) and main_w["session"] in _fake_state(ctx)["sessions"], r.stderr
    assert lane(ctx, "stop", "orchestrator").returncode == 0
    assert_consistent(ctx)


def test_stop_confirms_a_helpers_own_child_is_gone_too(lane_env):
    """A detached helper of a crashed writer with a long-running child of its own: stop rescans until
    nothing with the lane's tag runs, and only then reports the lane stopped."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _settle(ctx)
    writer = _writer(ctx)
    env = dict(e.split("=", 1) for e in Path(f"/proc/{writer}/environ").read_bytes().decode().split("\0") if "=" in e)
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    helper = subprocess.Popen(["bash", "-c", f"bash -c '{loop}' & wait"], env=env, start_new_session=True)
    try:
        _wait(lambda: len([d for d in Path("/proc").glob("[0-9]*") if _ppid(d) == helper.pid]) >= 1)
        child = next(int(d.name) for d in Path("/proc").glob("[0-9]*") if _ppid(d) == helper.pid)
        os.kill(writer, signal.SIGKILL)
        _wait(lambda: not _alive(writer))
        r = lane(ctx, "stop", "orchestrator")
        assert r.returncode == 0, r.stderr
        assert not _alive(helper.pid) and not _alive(child), (helper.pid, child)
    finally:
        try:
            os.killpg(helper.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass                                      # stop already took the helper's group
        helper.wait(timeout=10)
    assert_consistent(ctx)


def _ppid(d: Path) -> int:
    try:
        return int(d.joinpath("stat").read_text().rsplit(") ", 1)[1].split()[1])
    except (OSError, ValueError, IndexError):
        return 0                                      # gone, or not a process directory: no parent to report


def test_the_writer_runs_on_the_path_the_start_checked(lane_env, tmp_path):
    """A tmux server started before agy's directory was on PATH: the start checks agy on its own PATH
    and hands that PATH to the pane, so the writer runs (and a recovery runs it the same way)."""
    ctx = lane_env
    fresh = tmp_path / "old-server"
    # No directory on the old server's PATH holds any agy (this host may have the real one installed).
    old_env = {**ctx["env"], "FAKE_TMUX_DIR": str(fresh),
               "PATH": os.pathsep.join(d for d in ctx["env"]["PATH"].split(os.pathsep) if not (Path(d) / "agy").exists())}
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    run([str(tmp_path / "bin" / "tmux"), "new-session", "-d", "-s", "older-operator", "--", "bash", "-c", loop],
        old_env, ctx["primary"], check=True)            # the server now holds a PATH without agy
    env = {**ctx["env"], "FAKE_TMUX_DIR": str(fresh)}
    try:
        assert run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "start", "orchestrator"], env, ctx["primary"]).returncode == 0

        def running_agy() -> bool:
            w = (_life(ctx, "main").get("writer") or {}).get("pid")
            return bool(w) and _alive(w) and b"lanes.py" not in Path(f"/proc/{w}/cmdline").read_bytes()
        assert _wait(running_agy, 15), (ctx["state"] / "impossible-os/lanes/sessions/main/heartbeat.log").read_text()[-800:]
        assert run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "orchestrator"], env, ctx["primary"]).returncode == 0
    finally:
        for pid in ((fresh / "pids").read_text().split() if (fresh / "pids").exists() else []):
            for target in (-int(pid), int(pid)):
                try:
                    os.kill(target, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    pass                              # already gone


def test_an_unclassifiable_recorded_pid_is_never_signalled(lane_env, tmp_path):
    """lane-1's record names main's live writer (right start time) whose environment cannot be read:
    the entry cannot be classified, so stopping lane-1 keeps ownership and signals nothing."""
    ctx = lane_env
    for name in ("orchestrator", "lane-1"):
        assert lane(ctx, "start", name).returncode == 0
    _quiesce(ctx, "main")
    _quiesce(ctx, "lane-1")
    main_w = _life(ctx, "main")["writer"]
    proc = tmp_path / "proc"
    proc.mkdir()
    (proc / "self").symlink_to(Path("/proc/self"))
    (proc / str(main_w["pid"])).mkdir()
    (proc / str(main_w["pid"]) / "stat").write_text(Path(f"/proc/{main_w['pid']}/stat").read_text())
    (proc / str(main_w["pid"]) / "environ").mkdir()            # exists, cannot be read
    for d in Path("/proc").glob("[0-9]*"):                      # everything else as it is
        if d.name != str(main_w["pid"]):
            (proc / d.name).symlink_to(d)
    assert lane(ctx, "stop", "lane-1").returncode == 0          # nothing of lane-1 runs to reconcile it
    _set_life(ctx, "lane-1", {**_life(ctx, "lane-1"), "armed": True, "writer": {**main_w}})
    r = lane(ctx, "stop", "lane-1", LANE_WRITER_PROC=str(proc))
    assert r.returncode != 0 and "keeping its lane ownership" in r.stderr, r.stderr
    assert _alive(main_w["pid"]) and main_w["session"] in _fake_state(ctx)["sessions"]
    for name in ("lane-1", "orchestrator"):
        lane(ctx, "stop", name)
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}


def test_restored_supervision_launches_on_the_path_the_start_checked(lane_env, tmp_path):
    """A start interrupted before its heartbeat, then status from a shell without agy on PATH: the
    restored heartbeat, and the recovery it runs, use the PATH the start checked."""
    ctx = lane_env
    tmux_only = tmp_path / "tmux-only"
    tmux_only.mkdir()
    (tmux_only / "tmux").symlink_to(tmp_path / "bin" / "tmux")
    bare = os.pathsep.join([str(tmux_only), *(d for d in os.environ["PATH"].split(os.pathsep) if not (Path(d) / "agy").exists())])
    lane(ctx, "start", "orchestrator", LANE_LIFE_FAULT="launch:beat:SIGTERM")
    _settle(ctx)
    assert lane(ctx, "status", "orchestrator", PATH=bare).returncode == 0
    _quiesce(ctx)
    assert len(_tagged(ctx, "main")["heartbeat"]) == 1
    os.killpg(_writer(ctx), signal.SIGKILL)
    _wait(lambda: not _tagged(ctx, "main")["writer"])
    life = _life(ctx, "main")
    life["recovery"] = {}
    _set_life(ctx, "main", life)
    run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "tick", "main"], {**ctx["env"], "PATH": bare}, ctx["primary"])

    def running_agy() -> bool:
        w = (_life(ctx, "main").get("writer") or {}).get("pid")
        return bool(w) and _alive(w) and b"lanes.py" not in Path(f"/proc/{w}/cmdline").read_bytes()
    assert _wait(running_agy, 15), (ctx["state"] / "impossible-os/lanes/sessions/main/heartbeat.log").read_text()[-800:]
    assert lane(ctx, "stop", "orchestrator").returncode == 0


def test_a_linked_worktree_cannot_take_the_shared_record(lane_env, tmp_path):
    """lane.sh from a linked worktree is refused before it writes the record every checkout shares, so
    the primary checkout can still start the lane."""
    ctx = lane_env
    wt = tmp_path / "linked"
    subprocess.run(["git", "-C", str(ctx["primary"]), "worktree", "add", "-q", "-b", "side", str(wt)], check=True, timeout=30)
    r = run(["bash", str(wt / "scripts/lane.sh"), "status", "orchestrator"], ctx["env"], wt)
    assert r.returncode == 2 and "linked worktree" in r.stderr, r.stdout + r.stderr
    assert not (ctx["state"] / "impossible-os/lanes/sessions/main/life.json").exists()
    assert lane(ctx, "start", "orchestrator").returncode == 0
    assert lane(ctx, "stop", "orchestrator").returncode == 0


def test_a_session_name_with_spaces_neither_blocks_nor_is_taken(lane_env):
    ctx = lane_env
    spaced = "archived impossible-os-orchestrator-20261128000000-abcd"
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    run(["tmux", "new-session", "-d", "-s", spaced, "--", "bash", "-c", loop], ctx["env"], ctx["primary"], check=True)
    assert lane(ctx, "start", "orchestrator").returncode == 0
    r = lane(ctx, "stop", "orchestrator")
    assert r.returncode == 0, r.stderr
    assert spaced in _fake_state(ctx)["sessions"]
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}


def test_a_recovery_count_out_of_range_is_rebuilt_not_crashed_on(lane_env):
    """Valid JSON whose recovery count no integer holds: the schema drops it, and the tick runs."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _quiesce(ctx)
    path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
    text = json.dumps({**_life(ctx, "main"), "recovery": {"deaths": 0}}).replace('"deaths": 0', '"deaths": 1e999')
    path.write_text(text)
    r = run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "tick", "main"], ctx["env"], ctx["primary"])
    assert r.returncode == 0 and "Traceback" not in r.stderr, r.stderr
    assert _life(ctx, "main").get("recovery", {}).get("deaths", 0) == 0
    assert json.loads((path.parent / "health.json").read_text())["alive"] is True
    assert lane(ctx, "stop", "orchestrator").returncode == 0


@pytest.mark.parametrize("sig", ["SIGINT", "SIGTERM", "SIGKILL"])
def test_a_stop_of_several_lanes_interrupted_partway_is_finished_by_the_next_command(lane_env, sig):
    """stop all names every lane at once before touching any: interrupted after its first lane, the next
    command (a status, not another stop) finishes the rest."""
    ctx = lane_env
    for name in ("orchestrator", "lane-1", "lane-2"):
        assert lane(ctx, "start", name).returncode == 0
    for name in ("main", "lane-1", "lane-2"):
        _quiesce(ctx, name)
    lane(ctx, "stop", "all", LANE_LIFE_FAULT=f"stop:cleared:{sig}")        # lane-1 stopped, the rest not reached
    assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
    assert lane(ctx, "status", "all").returncode == 0
    for name in ("main", "lane-1", "lane-2"):
        assert _tagged(ctx, name) == {"writer": [], "heartbeat": []}, name
        assert not _life(ctx, name).get("armed"), name
    assert not _pending(ctx)
    assert lane(ctx, "start", "lane-1").returncode == 0                    # a new start is not stopped again
    _quiesce(ctx, "lane-1")
    assert len(_tagged(ctx, "lane-1")["writer"]) == 1
    assert lane(ctx, "stop", "lane-1").returncode == 0
    assert_consistent(ctx)


def test_a_status_from_another_clone_claims_no_lane(lane_env, tmp_path):
    """Two clones share a state directory: a status from clone B neither reconciles clone A's lanes nor
    writes a record that would block clone A from starting an unused lane."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    assert lane(ctx, "start", "orchestrator").returncode == 0
    run(["bash", str(clone_b / "scripts/lane.sh"), "status", "lane-1"], ctx["env"], clone_b)
    assert not (ctx["state"] / "impossible-os/lanes/sessions/lane-1/life.json").exists()
    r = lane(ctx, "start", "lane-1")
    assert r.returncode == 0, r.stderr
    for name in ("lane-1", "orchestrator"):
        assert lane(ctx, "stop", name).returncode == 0
    assert_consistent(ctx)


def test_a_huge_integer_time_is_rebuilt_not_crashed_on(lane_env):
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _quiesce(ctx)
    path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
    path.write_text(json.dumps({**_life(ctx, "main"), "armed_at": 0}).replace('"armed_at": 0', '"armed_at": 1' + "0" * 400))
    r = lane(ctx, "status", "orchestrator")
    assert r.returncode == 0 and "Traceback" not in r.stderr, r.stderr
    assert _life(ctx, "main").get("armed_at", 0) < 1e12
    r = lane(ctx, "stop", "orchestrator")
    assert r.returncode == 0, r.stderr


def test_a_malformed_stop_request_stops_no_lane(lane_env):
    """A stop request no lane command wrote is an error to fix: no lane it might name is torn down."""
    ctx = lane_env
    for name in ("orchestrator", "lane-1"):
        assert lane(ctx, "start", name).returncode == 0
    _quiesce(ctx, "main")
    _quiesce(ctx, "lane-1")
    req = _stop_request_file(ctx)
    for bad in ('{"lanes": "lane-1"}', "not json", '{"lanes": ["lane-9"]}'):
        req.write_text(bad)
        r = lane(ctx, "status", "all")
        assert r.returncode != 0 and "stop request" in r.stderr, (bad, r.stderr)
        assert len(_tagged(ctx, "main")["writer"]) == 1 and len(_tagged(ctx, "lane-1")["writer"]) == 1, bad
        assert req.read_text() == bad
    req.unlink()
    for name in ("lane-1", "orchestrator"):
        assert lane(ctx, "stop", name).returncode == 0
    assert_consistent(ctx)


def test_a_claude_main_stop_stops_the_runner_once_and_only_from_a_stop(lane_env):
    """main configured for claude, an agy worker still running from before: stop all tears the four-lane
    lanes down first and stops the single-lane runner last, once. Killed inside the runner stop, the
    lanes are already stopped; a status never replays the runner stop (it cannot know which runner the
    stopping shell meant): the stop's own finisher, started before the teardown, finishes it (section 75
    round 1), and a later stop runs it once more."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    calls = ctx["state"].parent / "run-sh-calls.txt"
    (ctx["primary"] / "scripts/run.sh").write_text(
        "#!/usr/bin/env bash\n"
        f'echo "$*" >> "{calls}"\n'
        # The first stop: the lane command that called it dies (run.sh runs under coreutils timeout, so
        # the lane command is its grandparent).
        f'[ "$(grep -c stop "{calls}")" -eq 1 ] && kill -TERM "$(ps -o ppid= -p "$PPID" | tr -d " ")"\n'
        "sleep 1\n"
        "exit 0\n")
    toml = ctx["primary"] / ".conclave/lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.main]")
    b = text.index("engine", a)
    toml.write_text(text[:b] + text[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    r = lane(ctx, "stop", "all")                    # killed inside its run.sh stop
    assert r.returncode != 0
    assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
    assert _wait(lambda: not _pending(ctx), 60), _pending(ctx)   # the finisher stopped the runner
    assert calls.read_text().count("stop") == 2, calls.read_text()
    assert lane(ctx, "status", "all").returncode == 0
    assert calls.read_text().count("stop") == 2, calls.read_text()      # status replays nothing
    r = lane(ctx, "stop", "all")
    assert r.returncode == 0, r.stderr
    assert calls.read_text().count("stop") == 3, calls.read_text()
    assert not _pending(ctx)


def test_a_stop_from_one_clone_never_tears_down_another_clones_lane(lane_env, tmp_path):
    """Clone A's stop passes its ownership check on an unbound state directory, then clone B binds it and
    starts lane-1 before A names its targets. A's request is A's alone: B's next status leaves B's writer."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    a_stop = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"],
                              env={**ctx["env"], "LANE_LIFE_FAULT": "stop:admitted:SIGSTOP"}, cwd=ctx["primary"],
                              start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        # lane.sh execs lanes.py, which stops itself (SIGSTOP) right after its ownership check.
        assert _wait(lambda: any(_proc_state(p) == "T" for p in [a_stop.pid, *_descendants(a_stop.pid)]), 15)
        r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-1"], ctx["env"], clone_b)
        assert r.returncode == 0, r.stderr
        b_writer = _wait_writer_of(ctx, clone_b, "lane-1")
        for pid in [a_stop.pid, *_descendants(a_stop.pid)]:
            os.kill(pid, signal.SIGCONT)
        a_stop.wait(timeout=60)
        assert run(["bash", str(clone_b / "scripts/lane.sh"), "status", "lane-1"], ctx["env"], clone_b).returncode == 0
        assert _alive(b_writer), "clone A's stop request tore down clone B's lane"
        assert run(["bash", str(clone_b / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], clone_b).returncode == 0
    finally:
        if a_stop.poll() is None:
            os.killpg(a_stop.pid, signal.SIGKILL)
            a_stop.wait(timeout=10)


def test_a_stop_from_one_clone_leaves_no_claim_on_another_clones_unused_lane(lane_env, tmp_path):
    """Clone A's stop of lane-2 is admitted on an unbound state directory, clone B binds it with lane-1,
    then A goes on: A's stop leaves no record behind, so B can still start lane-2."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    a_stop = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-2"],
                              env={**ctx["env"], "LANE_LIFE_FAULT": "stop:admitted:SIGSTOP"}, cwd=ctx["primary"],
                              start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        assert _wait(lambda: any(_proc_state(p) == "T" for p in [a_stop.pid, *_descendants(a_stop.pid)]), 15)
        r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-1"], ctx["env"], clone_b)
        assert r.returncode == 0, r.stderr
        for pid in [a_stop.pid, *_descendants(a_stop.pid)]:
            os.kill(pid, signal.SIGCONT)
        a_stop.wait(timeout=60)
        r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-2"], ctx["env"], clone_b)
        assert r.returncode == 0, r.stderr
        for name in ("lane-2", "lane-1"):
            r = run(["bash", str(clone_b / "scripts/lane.sh"), "stop", name], ctx["env"], clone_b)
            log = ctx["state"] / "impossible-os/lanes/sessions" / name / "heartbeat.log"
            assert r.returncode == 0, (name, r.stderr, log.read_text()[-2000:] if log.exists() else "no log")
    finally:
        if a_stop.poll() is None:
            os.killpg(a_stop.pid, signal.SIGKILL)
            a_stop.wait(timeout=10)


def test_busy_answers_cannot_tell_when_uncertainty_is_the_only_evidence(lane_env, tmp_path):
    """main's writer and heartbeat run but neither can be read: lane busy has no positive evidence either
    way, so it answers "cannot tell" (4), never "busy" (which run.sh stop reads as "the orchestrator owns
    the phase") and never "idle"."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _quiesce(ctx)
    life = _life(ctx, "main")
    pids = {life["writer"]["pid"], life["heartbeat"]["pid"]}
    proc = tmp_path / "proc"
    proc.mkdir()
    (proc / "self").symlink_to(Path("/proc/self"))
    for d in Path("/proc").glob("[0-9]*"):
        if int(d.name) in pids:
            (proc / d.name / "stat").mkdir(parents=True)      # exists, cannot be read
        else:
            (proc / d.name).symlink_to(d)
    r = run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "busy", "main"],
            {**ctx["env"], "LANE_WRITER_PROC": str(proc)}, ctx["primary"])
    assert r.returncode == 4 and "cannot tell" in r.stdout, (r.returncode, r.stdout, r.stderr)
    r = run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "busy", "main"], ctx["env"], ctx["primary"])
    assert r.returncode == 0, r.stdout                         # readable: positively running
    assert lane(ctx, "stop", "orchestrator").returncode == 0


def test_four_lane_admission_finds_the_runner_on_its_recorded_server(tmp_path):
    """A single-lane runner on tmux server A (recorded by its start) blocks a four-lane start issued from
    a shell whose own server is B: admission asks the recorded server."""
    real = shutil.which("tmux")
    if not real:
        return                                        # no tmux on this host: nothing to start a runner on
    root = tmp_path / "repo"
    (root / "scripts").mkdir(parents=True)
    shutil.copy(REPO / "scripts/lanes.py", root / "scripts/lanes.py")
    subprocess.run([*GIT, "init", "-q", "-b", "main", str(root)], check=True, timeout=30)
    sock_a = tmp_path / "server-a.sock"
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    (root / ".claude/state").mkdir(parents=True)
    (root / ".claude/state/run-identity").write_text(f"{sock_a}\nimpossible-os-run\nimpossible-os-heartbeat\n")
    probe = ("import sys; sys.path.insert(0, 'scripts'); import lanes\n"
             "try:\n    lanes._single_lane_conflict()\n    print('admitted')\n"
             "except lanes.LifeError as e:\n    print('refused:', e)\n")
    env = {**{k: v for k, v in os.environ.items() if not k.startswith(("TMUX", "IMPOSSIBLE_OS_", "RUN_"))},
           "TMUX_TMPDIR": str(tmp_path / "server-b")}
    (tmp_path / "server-b").mkdir()
    try:
        subprocess.run([real, "-S", str(sock_a), "new-session", "-d", "-s", "impossible-os-run",
                        "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={root}", loop], check=True, timeout=30)
        r = subprocess.run([sys.executable, "-c", probe], cwd=root, env=env, capture_output=True, text=True, timeout=60)
        assert "refused:" in r.stdout and "single-lane runner" in r.stdout, (r.stdout, r.stderr)
    finally:
        subprocess.run([real, "-S", str(sock_a), "kill-server"], capture_output=True, timeout=30)


def test_a_path_no_subprocess_can_take_is_rebuilt_and_supervision_restored(lane_env):
    """An armed lane whose heartbeat is gone, with a recorded PATH holding a NUL: the schema drops the
    PATH, and status restores the heartbeat instead of crashing on it."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _quiesce(ctx)
    hb = _life(ctx, "main")["heartbeat"]["pid"]
    os.killpg(hb, signal.SIGKILL)
    _wait(lambda: not _tagged(ctx, "main")["heartbeat"])
    path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
    for bad in ("/usr/bin\\u0000/bin", "/usr/bin\\ud800"):  # a NUL; an unpaired surrogate (both JSON escapes)
        _wait(lambda: not _tagged(ctx, "main")["heartbeat"])
        path.write_text(json.dumps({**_life(ctx, "main"), "path": "PLACEHOLDER"}).replace("PLACEHOLDER", bad))
        r = lane(ctx, "status", "orchestrator")
        assert r.returncode == 0 and "Traceback" not in r.stderr, (bad, r.stderr)
        _quiesce(ctx)
        assert len(_tagged(ctx, "main")["heartbeat"]) == 1, bad
        assert "\x00" not in (_life(ctx, "main").get("path") or "") and "\ud800" not in (_life(ctx, "main").get("path") or "")
        os.killpg(_tagged(ctx, "main")["heartbeat"][0], signal.SIGKILL)
    assert lane(ctx, "stop", "orchestrator").returncode == 0


def test_attach_to_a_claude_main_is_the_single_lane_runners(lane_env):
    """With main configured for claude, lane.sh attach and watch hand over to run.sh (no four-lane
    record exists for it), as the orchestrator desktop shortcut does right after its start."""
    ctx = lane_env
    calls = ctx["state"].parent / "run-sh-calls.txt"
    (ctx["primary"] / "scripts/run.sh").write_text(f'#!/usr/bin/env bash\necho "$*" >> "{calls}"\nexit 0\n')
    toml = ctx["primary"] / ".conclave/lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.main]")
    b = text.index("engine", a)
    toml.write_text(text[:b] + text[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    for verb in ("attach", "watch"):
        r = lane(ctx, verb, "orchestrator")
        assert r.returncode == 0, (verb, r.stderr)
    assert calls.read_text().split() == ["attach", "watch"], calls.read_text()


def test_a_malformed_runner_identity_is_refused_not_crashed_on(lane_env):
    """The single-lane runner's identity record has one format: a record no run.sh wrote (invalid UTF-8,
    a NUL in a session name, a missing line) makes a lane start refuse with what to fix, not crash."""
    ctx = lane_env
    ident = ctx["primary"] / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True, exist_ok=True)
    for bad in (b"\xff\xfe/tmp/s\nimpossible-os-run\nimpossible-os-heartbeat\n",
                b"/tmp/s\nimpossible-os\x00run\nimpossible-os-heartbeat\n",
                b"/tmp/s\nimpossible-os-run\n"):
        ident.write_bytes(bad)
        r = lane(ctx, "start", "orchestrator")
        assert r.returncode != 0 and "not one run.sh writes" in r.stderr and "Traceback" not in r.stderr, (bad, r.stderr)
        assert not _tagged(ctx, "main")["writer"], bad
    ident.unlink()
    assert lane(ctx, "start", "orchestrator").returncode == 0
    assert lane(ctx, "stop", "orchestrator").returncode == 0


def test_a_stop_reports_a_failed_claim_release_and_its_retry_finishes(lane_env):
    """The lanes stop, but if releasing their bus claims fails the stop says so and exits nonzero; the
    retry, once the bus can be read, finishes."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    claims = ctx["state"] / "impossible-os/lanes/bus/claims.json"
    claims.parent.mkdir(parents=True, exist_ok=True)
    if not claims.exists():
        claims.write_text('{"schema_version": 1, "claims": {}}\n')
    claims.chmod(0)
    try:
        r = lane(ctx, "stop", "lane-1")
        assert r.returncode != 0 and "releasing their bus claims failed" in r.stderr, (r.returncode, r.stderr)
        assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
    finally:
        claims.chmod(0o600)
    r = lane(ctx, "stop", "lane-1")
    assert r.returncode == 0, r.stderr


def test_a_claim_release_that_times_out_still_stops_the_runner(lane_env):
    """main configured for claude and lane-1 running: lane-1's claim release is held up past its deadline,
    and stop all still stops the single-lane runner (once), then reports the failed release and exits
    nonzero."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0      # binds the bus; lane-1 has claims to release
    _quiesce(ctx, "lane-1")
    assert (ctx["state"] / "impossible-os/lanes/bus/repo.json").exists()
    calls = ctx["state"].parent / "run-sh-calls.txt"
    (ctx["primary"] / "scripts/run.sh").write_text(f'#!/usr/bin/env bash\necho "$*" >> "{calls}"\nexit 0\n')
    toml = ctx["primary"] / ".conclave/lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.main]")
    b = text.index("engine", a)
    toml.write_text(text[:b] + text[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    # The bus's claim release outlasts its deadline (a stand-in lane_bus.py whose release-stopped hangs).
    (ctx["primary"] / "scripts/lane_bus.py").write_text(
        "import sys, time\nif 'release-stopped' in sys.argv:\n    time.sleep(30)\nsys.exit(0)\n")
    r = lane(ctx, "stop", "all", LANE_REAP_SECS="2")
    assert r.returncode != 0 and "releasing their bus claims failed" in r.stderr, (r.returncode, r.stderr)
    assert calls.read_text().split() == ["stop"], calls.read_text()
    assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}


def test_a_lane_start_is_not_mistaken_for_the_runner_by_a_session_name(lane_env):
    """RUN_SESSION in the caller names a live worker's session and no runner identity is recorded:
    admission does not take that tagged lane session for the single-lane runner."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    w1 = _life(ctx, "lane-1")["writer"]["session"]
    r = lane(ctx, "start", "lane-2", RUN_SESSION=w1)
    assert r.returncode == 0, r.stderr
    for name in ("lane-2", "lane-1"):
        assert lane(ctx, "stop", name).returncode == 0


def test_an_interrupted_stop_finished_by_status_releases_the_lanes_claims(lane_env):
    """A worker holds a bus claim; stop all is interrupted right after it names its targets. The next
    command (a status, not another stop) finishes the stop, and the claim release is part of it."""
    ctx = lane_env
    todo = ctx["primary"] / "todo/02-kernel-core/TODO-01-sched.md"
    todo.write_text("# Sched\n\n## 1. One\n\n- [ ] work\n")
    (ctx["primary"] / "src/kernel/k.c").write_text("int k;\n")
    subprocess.run([*GIT, "-C", str(ctx["primary"]), "add", "-A"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(ctx["primary"]), "commit", "-qm", "work"], check=True, timeout=30)
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    bus = [sys.executable, str(ctx["primary"] / "scripts/lane_bus.py"), "--repo-root", str(ctx["primary"])]
    r = run([*bus, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
             "--paths", "src/kernel/k.c"], ctx["env"], ctx["primary"])
    assert r.returncode == 0, r.stdout + r.stderr
    claims = ctx["state"] / "impossible-os/lanes/bus/claims.json"
    assert json.loads(claims.read_text())["claims"]
    lane(ctx, "stop", "all", LANE_LIFE_FAULT="stop:requested:SIGTERM")
    assert lane(ctx, "status", "all").returncode == 0
    assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
    assert json.loads(claims.read_text())["claims"] == {}, claims.read_text()


def test_stopping_an_unused_lane_binds_no_bus(lane_env, tmp_path):
    """An idle stop from clone A on an empty shared state directory leaves the bus unbound, so clone B
    can still start its first lane there."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    assert lane(ctx, "stop", "lane-1").returncode == 0
    assert not (ctx["state"] / "impossible-os/lanes/bus/repo.json").exists()
    r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-1"], ctx["env"], clone_b)
    assert r.returncode == 0, r.stderr
    assert run(["bash", str(clone_b / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], clone_b).returncode == 0


def test_status_fails_when_the_bus_report_fails(lane_env):
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    claims = ctx["state"] / "impossible-os/lanes/bus/claims.json"
    if not claims.exists():
        claims.write_text('{"schema_version": 1, "claims": {}}\n')
    claims.chmod(0)
    try:
        r = lane(ctx, "status", "all")
        assert r.returncode != 0, (r.returncode, r.stdout, r.stderr)
    finally:
        claims.chmod(0o600)
    assert lane(ctx, "stop", "lane-1").returncode == 0


def test_a_refused_lane_start_leaves_the_bus_unbound(lane_env, tmp_path):
    """Clone A's lane start is refused because its single-lane runner is live: the refusal leaves the
    shared bus unbound, so clone B can start the lane."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    run(["tmux", "new-session", "-d", "-s", "impossible-os-run", "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={ctx['primary']}",
         "--", "bash", "-c", loop], ctx["env"], ctx["primary"], check=True)
    r = lane(ctx, "start", "lane-1")
    assert r.returncode == 2 and "single-lane runner" in r.stderr, r.stderr
    assert not (ctx["state"] / "impossible-os/lanes/bus/repo.json").exists()
    r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-1"], ctx["env"], clone_b)
    assert r.returncode == 0, r.stderr
    assert run(["bash", str(clone_b / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], clone_b).returncode == 0


def test_a_worker_can_finish_another_lanes_interrupted_stop(lane_env):
    """An interrupted stop of lane-2 is finished by a status run from inside lane-1's writer (a worker
    caller): its claim release is scoped to the stopped lane and needs no orchestrator."""
    ctx = lane_env
    todo = ctx["primary"] / "todo/02-kernel-core/TODO-01-sched.md"
    todo.write_text("# Sched\n\n## 1. One\n\n- [ ] work\n")
    (ctx["primary"] / "src/kernel/k.c").write_text("int k;\n")
    subprocess.run([*GIT, "-C", str(ctx["primary"]), "add", "-A"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(ctx["primary"]), "commit", "-qm", "work"], check=True, timeout=30)
    for name in ("lane-1", "lane-2"):
        assert lane(ctx, "start", name).returncode == 0
        _quiesce(ctx, name)
    bus = [sys.executable, str(ctx["primary"] / "scripts/lane_bus.py"), "--repo-root", str(ctx["primary"])]
    r = run([*bus, "claim-section", "lane-2", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
             "--paths", "src/kernel/k.c"], ctx["env"], ctx["primary"])
    assert r.returncode == 0, r.stdout + r.stderr
    lane(ctx, "stop", "lane-2", LANE_LIFE_FAULT="stop:requested:SIGTERM")
    w1 = _life(ctx, "lane-1")["writer"]["pid"]
    worker_env = dict(e.split("=", 1) for e in Path(f"/proc/{w1}/environ").read_bytes().decode().split("\0") if "=" in e)
    r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "status", "lane-2"], worker_env, ctx["primary"])
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert _tagged(ctx, "lane-2") == {"writer": [], "heartbeat": []}
    claims = json.loads((ctx["state"] / "impossible-os/lanes/bus/claims.json").read_text())["claims"]
    assert not [c for c in claims.values() if c.get("owner") == "lane-2"], claims
    assert lane(ctx, "stop", "lane-1").returncode == 0


def test_a_refused_start_keeps_a_pending_stop(lane_env):
    """A stop interrupted right after naming its targets, then a start of that lane refused by its
    checkout (an unfinished merge): the pending stop stands, and the next status finishes it."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    # A stop still running holds the stop lock, so no finisher (the heartbeat's included) finishes the
    # request first: this test is about a start meeting a stop nothing else has finished.
    active = _stop_running(ctx)
    lane(ctx, "stop", "lane-1", LANE_LIFE_FAULT="stop:requested:SIGTERM")
    wt = ctx["primary"].parent / "impossible-os-lane-1"
    merge_head = subprocess.run(["git", "-C", str(wt), "rev-parse", "--git-path", "MERGE_HEAD"],
                                capture_output=True, text=True, check=True, timeout=30).stdout.strip()
    mh = Path(merge_head) if os.path.isabs(merge_head) else wt / merge_head
    mh.write_text("0" * 40 + "\n")
    try:
        r = lane(ctx, "start", "lane-1")
        assert r.returncode != 0 and "MERGE_HEAD" in r.stderr, r.stderr
        assert _pending(ctx)
        _release(active)
        active = None
        assert lane(ctx, "status", "lane-1").returncode == 0
        assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
        assert not _life(ctx, "lane-1").get("armed")
    finally:
        mh.unlink(missing_ok=True)
        if active:
            _release(active)


def test_a_start_that_cannot_tell_keeps_a_pending_stop(lane_env, tmp_path):
    """A stop interrupted right after naming its targets, then a start while the writer's /proc entry
    cannot be read: the start refuses with the stop still pending, and once the writer can be read the
    next status finishes the original stop."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    writer = _life(ctx, "lane-1")["writer"]["pid"]
    # A stop still running holds the stop lock, so no finisher finishes the request first (see above).
    active = _stop_running(ctx)
    lane(ctx, "stop", "lane-1", LANE_LIFE_FAULT="stop:requested:SIGTERM")
    proc = tmp_path / "proc"
    proc.mkdir()
    (proc / "self").symlink_to(Path("/proc/self"))
    for d in Path("/proc").glob("[0-9]*"):
        if int(d.name) == writer:
            (proc / d.name / "stat").mkdir(parents=True)      # exists, cannot be read
        else:
            (proc / d.name).symlink_to(d)
    try:
        r = lane(ctx, "start", "lane-1", LANE_WRITER_PROC=str(proc))
        assert r.returncode != 0 and "cannot tell" in r.stderr, (r.returncode, r.stderr)
        assert _pending(ctx)
    finally:
        _release(active)
    assert lane(ctx, "status", "lane-1").returncode == 0
    assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
    assert not _life(ctx, "lane-1").get("armed")


def test_a_stop_published_while_a_start_runs_is_not_lost(lane_env):
    """A start of an already-running lane is paused right after its reconcile; a stop is published and
    waits for the lane lock; the start finishes. The stop then finds its request and stops the lane."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    start = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "start", "lane-1"],
                             env={**ctx["env"], "LANE_LIFE_FAULT": "start:reconciled:SIGSTOP"}, cwd=ctx["primary"],
                             start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    stop = None
    try:
        assert _wait(lambda: any(_proc_state(p) == "T" for p in [start.pid, *_descendants(start.pid)]), 15)
        stop = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"], env=ctx["env"],
                                cwd=ctx["primary"], start_new_session=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        assert _wait(lambda: bool(_pending(ctx)), 15)   # the stop published, and waits for the lock
        for pid in [start.pid, *_descendants(start.pid)]:
            os.kill(pid, signal.SIGCONT)
        start.wait(timeout=60)
        out, err = stop.communicate(timeout=120)
        assert stop.returncode == 0, (out, err)
        assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}, "the stop said stopped, the lane runs"
    finally:
        for proc in (start, stop):
            if proc is not None and proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait(timeout=10)


def test_a_start_refused_for_its_launch_settings_leaves_the_bus_unbound(lane_env, tmp_path):
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    r = lane(ctx, "start", "lane-1", LANE_EFFORT="high")
    assert r.returncode != 0 and "effort" in r.stderr, r.stderr
    assert not (ctx["state"] / "impossible-os/lanes/bus/repo.json").exists()
    # lane-2: clone A's refused start already prepared its own lane-1 worktree at the shared sibling path
    r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-2"], ctx["env"], clone_b)
    assert r.returncode == 0, r.stderr
    assert run(["bash", str(clone_b / "scripts/lane.sh"), "stop", "lane-2"], ctx["env"], clone_b).returncode == 0


@pytest.mark.parametrize("fault", ["stop:requested", "stop:reconciled", "stop:disarmed"])
def test_a_stop_of_unused_lanes_leaves_nothing_to_strand(lane_env, tmp_path, fault):
    """A stop of lanes that have nothing (no record, no process) writes no lifecycle record, so however
    it is interrupted no record of this clone is left to block another clone: after clone A's stop all is
    interrupted, clone B binds the bus with lane-2 and can then still start lane-1."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    lane(ctx, "stop", "all", LANE_LIFE_FAULT=f"{fault}:SIGTERM")
    for name in ("main", "lane-1", "lane-2", "lane-3"):
        assert not _life(ctx, name), (name, _life(ctx, name))
    for name in ("lane-2", "lane-1"):
        r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", name], ctx["env"], clone_b)
        assert r.returncode == 0, (name, r.stderr)
    for name in ("lane-1", "lane-2"):
        run(["bash", str(clone_b / "scripts/lane.sh"), "stop", name], ctx["env"], clone_b)


@pytest.mark.parametrize("bad", ["abc", "0", "86401", "3601", "\u00b2", "1" * 40])   # 3601: past half stale_secs   # 3601: past half this map's stale_secs
def test_a_bad_heartbeat_interval_is_refused_before_anything_is_bound(lane_env, bad):
    ctx = lane_env
    r = lane(ctx, "start", "lane-1", LANE_HEARTBEAT_SECS=bad)
    assert r.returncode == 2 and "LANE_HEARTBEAT_SECS" in r.stderr and "Traceback" not in r.stderr, r.stderr
    assert not (ctx["state"] / "impossible-os/lanes/bus/repo.json").exists()
    assert not _life(ctx, "lane-1")


def test_a_repeated_start_keeps_the_armed_lanes_settings(lane_env):
    """A second start of a running lane, from a shell with other settings, leaves the settings the lane
    was armed with, which its recoveries use."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1", LANE_MODEL_OVERRIDE="gemini-pro-orchestrator-argon",
                LANE_HEARTBEAT_SECS="1800").returncode == 0
    _quiesce(ctx, "lane-1")
    before = {k: _life(ctx, "lane-1").get(k) for k in ("model", "tick_secs", "path")}
    r = lane(ctx, "start", "lane-1", PATH=ctx["env"]["PATH"] + ":/nonexistent-extra")
    assert r.returncode == 0 and "already running" in r.stdout, r.stdout + r.stderr
    assert {k: _life(ctx, "lane-1").get(k) for k in ("model", "tick_secs", "path")} == before
    assert lane(ctx, "stop", "lane-1").returncode == 0


def test_a_recovery_launches_with_the_settings_the_start_recorded(lane_env):
    """A lane started with a model override and its own supervision interval: after the writer crashes,
    a recovery run from a shell with neither still launches that model, and the heartbeat ticks at the
    interval the start chose."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1", LANE_MODEL_OVERRIDE="gemini-pro-orchestrator-argon",
                LANE_HEARTBEAT_SECS="1800").returncode == 0
    _quiesce(ctx, "lane-1")
    life = _life(ctx, "lane-1")
    assert life["model"] == "gemini-pro-orchestrator-argon" and life["tick_secs"] == 1800, life
    hb = life["heartbeat"]["pid"]
    hb_env = dict(e.split("=", 1) for e in Path(f"/proc/{hb}/environ").read_bytes().decode().split("\0") if "=" in e)
    assert hb_env.get("LANE_HEARTBEAT_SECS") == "1800", hb_env.get("LANE_HEARTBEAT_SECS")
    os.killpg(_life(ctx, "lane-1")["writer"]["pid"], signal.SIGKILL)
    _wait(lambda: not _tagged(ctx, "lane-1")["writer"])
    life = _life(ctx, "lane-1")
    life["recovery"] = {}
    _set_life(ctx, "lane-1", life)
    (ctx["fake"] / "calls.log").write_text("")
    env = {k: v for k, v in ctx["env"].items() if k not in ("LANE_MODEL_OVERRIDE",)}
    run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "tick", "lane-1"], env, ctx["primary"])
    launches = [ln for ln in (ctx["fake"] / "calls.log").read_text().splitlines() if " lane exec lane-1 " in ln]
    assert launches and all("--model=gemini-pro-orchestrator-argon" in ln for ln in launches), launches
    assert lane(ctx, "stop", "lane-1").returncode == 0


def _commit_sched_todo(ctx) -> None:
    (ctx["primary"] / "todo/02-kernel-core/TODO-01-sched.md").write_text("# Sched\n\n## 1. One\n\n- [ ] work\n")
    (ctx["primary"] / "src/kernel/k.c").write_text("int k;\n")
    subprocess.run([*GIT, "-C", str(ctx["primary"]), "add", "-A"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(ctx["primary"]), "commit", "-qm", "work"], check=True, timeout=30)


def test_stopping_a_worker_that_never_started_releases_what_the_bus_holds_for_it(lane_env):
    """The orchestrator gave lane-1 a claim (and the bus a worker record) before lane-1 ever started: the
    lane has no lifecycle record and no process, but this repository's bus holds something for it, so a
    stop of lane-1 releases the claim and the worker record."""
    ctx = lane_env
    _commit_sched_todo(ctx)
    assert lane(ctx, "setup-worktrees").returncode == 0           # as the orchestrator's assign needs
    bus = [sys.executable, str(ctx["primary"] / "scripts/lane_bus.py"), "--repo-root", str(ctx["primary"])]
    r = run([*bus, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
             "--paths", "src/kernel/k.c"], ctx["env"], ctx["primary"])
    assert r.returncode == 0, r.stdout + r.stderr
    run([*bus, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "assigned"], ctx["env"], ctx["primary"], check=True)
    worker_rec = ctx["state"] / "impossible-os/lanes/lane-1.json"
    assert worker_rec.exists() and not _life(ctx, "lane-1")
    r = lane(ctx, "stop", "lane-1")
    assert r.returncode == 0, r.stderr
    claims = json.loads((ctx["state"] / "impossible-os/lanes/bus/claims.json").read_text())["claims"]
    assert not [c for c in claims.values() if c.get("owner") == "lane-1"], claims
    assert not worker_rec.exists()


def test_a_stop_admitted_on_an_unbound_bus_keeps_a_later_owners_heartbeat(lane_env, tmp_path):
    """Clone A's stop of main passes its ownership check on an unbound bus and pauses; clone B then beats
    main (binding the bus and writing main's bus record); A goes on. B's record survives."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    a_stop = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "orchestrator"],
                              env={**ctx["env"], "LANE_LIFE_FAULT": "stop:admitted:SIGSTOP"}, cwd=ctx["primary"],
                              start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        assert _wait(lambda: any(_proc_state(p) == "T" for p in [a_stop.pid, *_descendants(a_stop.pid)]), 15)
        run([sys.executable, str(clone_b / "scripts/lane_bus.py"), "--repo-root", str(clone_b), "beat", "main",
             "--pid", str(os.getpid()), "--task", "b"], ctx["env"], clone_b, check=True)
        main_rec = ctx["state"] / "impossible-os/lanes/bus/main.json"
        assert main_rec.exists()
        for pid in [a_stop.pid, *_descendants(a_stop.pid)]:
            os.kill(pid, signal.SIGCONT)
        a_stop.wait(timeout=60)
        assert main_rec.exists(), "clone A's stop removed clone B's orchestrator record"
    finally:
        if a_stop.poll() is None:
            os.killpg(a_stop.pid, signal.SIGKILL)
            a_stop.wait(timeout=10)


def test_a_claude_main_starts_and_stops_on_another_clones_bus(lane_env, tmp_path):
    """main configured for claude in clone A, the shared bus bound to clone B: lane.sh start and stop
    orchestrator both reach A's own single-lane runner, and B's bus records stay."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    run([sys.executable, str(clone_b / "scripts/lane_bus.py"), "--repo-root", str(clone_b), "beat", "main",
         "--pid", str(os.getpid()), "--task", "b"], ctx["env"], clone_b, check=True)       # B owns the bus
    calls = ctx["state"].parent / "run-sh-calls.txt"
    (ctx["primary"] / "scripts/run.sh").write_text(f'#!/usr/bin/env bash\necho "$*" >> "{calls}"\nexit 0\n')
    toml = ctx["primary"] / ".conclave/lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.main]")
    b = text.index("engine", a)
    toml.write_text(text[:b] + text[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    assert lane(ctx, "start", "orchestrator").returncode == 0
    r = lane(ctx, "stop", "orchestrator")
    assert r.returncode == 0, r.stderr
    assert calls.read_text().split() == ["start", "--engine", "claude", "stop"], calls.read_text()
    assert (ctx["state"] / "impossible-os/lanes/bus/main.json").exists()


def test_a_malformed_claims_map_does_not_stop_a_stop_all_short(lane_env):
    """stop all with an empty lane-1 first, a malformed claims map and a running lane-2: every lane is
    still torn down, and the failed claim release is reported, not a crash."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-2").returncode == 0
    _quiesce(ctx, "lane-2")
    (ctx["state"] / "impossible-os/lanes/bus/claims.json").write_text('{"claims": [1]}')
    r = lane(ctx, "stop", "all")
    assert r.returncode != 0 and "Traceback" not in r.stderr and "releasing their bus claims failed" in r.stderr, r.stderr
    assert _tagged(ctx, "lane-2") == {"writer": [], "heartbeat": []}


def test_another_clones_lane_record_does_not_block_this_clones_runner_stop(lane_env, tmp_path):
    """Clone B runs lane-1 (its record and the bus are B's); clone A's main is configured for claude.
    A's stop orchestrator and stop all stop A's own runner, once each, and leave B's lane running."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    r = run(["bash", str(clone_b / "scripts/lane.sh"), "start", "lane-1"], ctx["env"], clone_b)
    assert r.returncode == 0, r.stderr
    calls = ctx["state"].parent / "run-sh-calls.txt"
    (ctx["primary"] / "scripts/run.sh").write_text(f'#!/usr/bin/env bash\necho "$*" >> "{calls}"\nexit 0\n')
    toml = ctx["primary"] / ".conclave/lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.main]")
    b = text.index("engine", a)
    toml.write_text(text[:b] + text[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    try:
        for verb in ("orchestrator", "all"):
            r = lane(ctx, "stop", verb)
            assert r.returncode == 0, (verb, r.stderr)
        assert calls.read_text().split() == ["stop", "stop"], calls.read_text()
        b_writer = json.loads((ctx["state"] / "impossible-os/lanes/sessions/lane-1/life.json").read_text())["writer"]["pid"]
        assert _alive(b_writer)
    finally:
        run(["bash", str(clone_b / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], clone_b)


def test_release_stopped_after_a_restart_keeps_the_new_workers_record(lane_env):
    """A release-stopped call that arrives after the lane was stopped and started again has no recorded
    stop to complete: it refuses and the restarted worker's bus record stays. (The worker record is only
    ever removed inside the bus lock that checked the stop, so a slower caller cannot remove a newer one.)"""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    assert lane(ctx, "stop", "lane-1").returncode == 0
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    rec = ctx["state"] / "impossible-os/lanes/lane-1.json"
    assert rec.exists()
    r = run([sys.executable, str(ctx["primary"] / "scripts/lane_bus.py"), "--repo-root", str(ctx["primary"]),
             "release-stopped", "lane-1"], ctx["env"], ctx["primary"])
    assert r.returncode != 0 and "no recorded stop" in (r.stdout + r.stderr), (r.stdout, r.stderr)
    assert rec.exists()
    assert lane(ctx, "stop", "lane-1").returncode == 0


@pytest.mark.parametrize("stale, interval, ok", [("1", "", False), ("200000", "90000", False), ("200000", "86400", True)])
def test_one_interval_bound_for_admission_and_the_record(lane_env, stale, interval, ok):
    """A start accepts exactly the intervals the record keeps: at most half stale_secs and at most 86400,
    and a window too small for any whole second refuses. An accepted interval round-trips the record."""
    ctx = lane_env
    toml = ctx["primary"] / ".conclave/lanes.toml"
    toml.write_text(toml.read_text().replace("stale_secs = 7200", f"stale_secs = {stale}", 1))
    r = lane(ctx, "start", "lane-1", **({"LANE_HEARTBEAT_SECS": interval} if interval else {"LANE_HEARTBEAT_SECS": ""}))
    if not ok:
        assert r.returncode == 2 and "Traceback" not in r.stderr, (r.returncode, r.stderr)
        assert not _life(ctx, "lane-1")
        return
    assert r.returncode == 0, r.stderr
    assert _life(ctx, "lane-1")["tick_secs"] == int(interval)
    assert lane(ctx, "status", "lane-1").returncode == 0
    assert _life(ctx, "lane-1")["tick_secs"] == int(interval)          # kept by reconcile's schema
    assert lane(ctx, "stop", "lane-1").returncode == 0


@pytest.mark.parametrize("name, bad", [("LANE_STOP_WAIT_SECS", v) for v in ("2s", "inf", "nan", "0", "601")]
                         + [("LANE_REAP_SECS", "2s"), ("LANE_REAP_SECS", "inf"), ("LANE_IDLE_SECS", "x")])
def test_a_bad_stop_wait_refuses_before_anything_is_recorded(lane_env, name, bad):
    """stop with an unusable numeric lane setting refuses cleanly before it records a stop, so nothing is
    left half-stopped; the lane keeps running. (One parser reads every such setting.)"""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    r = lane(ctx, "stop", "all", **{name: bad})
    assert r.returncode == 2 and name in r.stderr and "Traceback" not in r.stderr, r.stderr
    assert not _pending(ctx) and _life(ctx, "lane-1").get("armed") is True
    assert _tagged(ctx, "lane-1")["writer"]
    assert lane(ctx, "stop", "lane-1").returncode == 0


@pytest.mark.parametrize("name", ["LANE_STOP_WAIT_SECS", "LANE_REAP_SECS"])
def test_a_recorded_stop_finishes_despite_a_bad_stop_wait(lane_env, name):
    """A stop killed after recording itself is finished by the next command even when that command
    carries a bad setting (the default is used), never a crash; the claim release runs too."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    lane(ctx, "stop", "lane-1", LANE_LIFE_FAULT="stop:requested:SIGKILL")
    assert _pending(ctx)
    r = lane(ctx, "status", "lane-1", **{name: "2s"})
    assert "Traceback" not in r.stderr, r.stderr
    assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
    assert _life(ctx, "lane-1").get("armed") is not True


def test_a_stop_requested_while_a_start_holds_the_lock_wins(lane_env):
    """A start holds the lane lock (paused before its reconcile) when a stop is requested: the start then
    finishes that request and arms the lane, but the stop, which came last, still leaves the lane stopped
    before it reports success."""
    ctx = lane_env
    start = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "start", "lane-1"],
                             env={**ctx["env"], "LANE_LIFE_FAULT": "start:locked:SIGSTOP"}, cwd=ctx["primary"],
                             start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    stop = None
    try:
        assert _wait(lambda: any(_proc_state(p) == "T" for p in [start.pid, *_descendants(start.pid)]), 15)
        stop = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"],
                                env=ctx["env"], cwd=ctx["primary"], start_new_session=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        assert _wait(lambda: bool(_pending(ctx)), 15)
        for pid in [start.pid, *_descendants(start.pid)]:
            os.kill(pid, signal.SIGCONT)
        start.wait(timeout=60)
        out, err = stop.communicate(timeout=60)
        assert stop.returncode == 0, err
        _settle(ctx, "lane-1")
        assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
        assert _life(ctx, "lane-1").get("armed") is not True
    finally:
        for proc in (start, stop):
            if proc is not None and proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait(timeout=10)
        lane(ctx, "stop", "lane-1")


@pytest.mark.parametrize("pause", ["start:locked", "start:bound"])
def test_a_start_never_arms_over_a_newer_interrupted_stop(lane_env, pause):
    """A start holds the lane lock (paused before its reconcile); a stop is requested and then killed at
    once. When the start resumes it finishes that stop and yields, because the stop came after it began:
    a later status finds the lane disarmed with nothing running."""
    ctx = lane_env
    start = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "start", "lane-1"],
                             env={**ctx["env"], "LANE_LIFE_FAULT": f"{pause}:SIGSTOP"}, cwd=ctx["primary"],
                             start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    try:
        assert _wait(lambda: any(_proc_state(p) == "T" for p in [start.pid, *_descendants(start.pid)]), 15)
        lane(ctx, "stop", "lane-1", LANE_LIFE_FAULT="stop:requested:SIGTERM")
        assert _pending(ctx)
        for pid in [start.pid, *_descendants(start.pid)]:
            os.kill(pid, signal.SIGCONT)
        _, err = start.communicate(timeout=60)
        assert start.returncode != 0 and "requested after this start began" in err, err
        lane(ctx, "status", "lane-1")
        _settle(ctx, "lane-1")
        assert _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}
        assert _life(ctx, "lane-1").get("armed") is not True and not _pending(ctx)
        assert lane(ctx, "start", "lane-1").returncode == 0      # an older stop never blocks a later start
    finally:
        if start.poll() is None:
            os.killpg(start.pid, signal.SIGKILL)
            start.wait(timeout=10)
        lane(ctx, "stop", "lane-1")


def _proc_state(pid: int) -> str:
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0]
    except (OSError, IndexError):
        return ""                                     # gone: no state to report


def _descendants(pid: int) -> list[int]:
    kids, frontier = [], [pid]
    while frontier:
        parent = frontier.pop()
        for d in Path("/proc").glob("[0-9]*"):
            if _ppid(d) == parent:
                kids.append(int(d.name))
                frontier.append(int(d.name))
    return kids


def _wait_writer_of(ctx, root: Path, lane_name: str) -> int:
    path = ctx["state"] / "impossible-os/lanes/sessions" / lane_name / "life.json"
    for _ in range(150):
        try:
            w = (json.loads(path.read_text()).get("writer") or {}).get("pid")
        except (OSError, ValueError):
            w = None                                  # mid-replace: look again
        if w and _alive(w) and b"lanes.py" not in Path(f"/proc/{w}/cmdline").read_bytes():
            return w
        time.sleep(0.1)
    raise AssertionError(f"no writer for {lane_name} from {root}")


def test_a_lane_start_waiting_for_the_runner_lock_holds_no_lane_lock(lane_env):
    """One lock order: a lane start waits for the main-runner lock before it takes the lane lock, so
    run.sh (which holds the runner lock and then asks lane busy) is never held up by it."""
    ctx = lane_env
    lock = Path(ctx["env"]["RUN_MAIN_LOCK"])
    holder = subprocess.Popen(["flock", str(lock), "sleep", "30"], start_new_session=True)
    starter = None
    try:
        time.sleep(0.5)
        starter = subprocess.Popen(["bash", str(ctx["primary"] / "scripts/lane.sh"), "start", "orchestrator"],
                                   env=ctx["env"], cwd=ctx["primary"], start_new_session=True,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2)                                 # the start is now waiting for the runner lock
        t0 = time.monotonic()
        r = run(["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "busy", "main"], ctx["env"], ctx["primary"])
        assert r.returncode == 3 and time.monotonic() - t0 < 5, (r.returncode, r.stdout, time.monotonic() - t0)
    finally:
        os.killpg(holder.pid, signal.SIGKILL)
        holder.wait(timeout=10)
        if starter is not None:
            starter.wait(timeout=60)
            os.killpg(starter.pid, signal.SIGKILL) if starter.poll() is None else None
    lane(ctx, "stop", "orchestrator")


def test_repeated_worker_deaths_escalate_to_main_once(lane_env):
    """A worker that keeps dying is escalated to main once per crash sequence, however many restarts
    succeed in between."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    tick = ["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "tick", "lane-1"]
    for _ in range(3):
        _quiesce(ctx, "lane-1")
        w = _life(ctx, "lane-1")["writer"]["pid"]
        os.killpg(w, signal.SIGKILL)
        _wait(lambda w=w: not _alive(w))
        life = _life(ctx, "lane-1")
        life["recovery"] = {**life.get("recovery", {}), "wait_until": 0}
        _set_life(ctx, "lane-1", life)
        run(tick, ctx["env"], ctx["primary"])
    _quiesce(ctx, "lane-1")
    rec = _life(ctx, "lane-1")["recovery"]
    assert rec["deaths"] == 3 and rec.get("escalated") is True, rec
    inbox = ctx["state"] / "impossible-os/lanes/bus/messages/main.jsonl"
    heals = [ln for ln in inbox.read_text().splitlines() if '"heal"' in ln] if inbox.exists() else []
    assert len(heals) == 1, heals
    assert lane(ctx, "stop", "lane-1").returncode == 0


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))


# ------------------------------------------------------------------------------- the single-transaction lane lifecycle

def _stop_running(ctx) -> subprocess.Popen:
    """Hold this repository's stop lock shared, as a stop that is still running does (lanes._hold_stop_active)."""
    key = hashlib.sha256(str(ctx["primary"].resolve()).encode()).hexdigest()[:16]
    path = ctx["state"] / f"impossible-os/lanes/locks/stop-active-{key}.lock"
    path.parent.mkdir(parents=True, exist_ok=True)
    holder = subprocess.Popen(["flock", "-s", str(path), "sleep", "120"], start_new_session=True)
    time.sleep(0.5)
    return holder


def _hold(path: Path) -> subprocess.Popen:
    path.parent.mkdir(parents=True, exist_ok=True)
    holder = subprocess.Popen(["flock", str(path), "sleep", "120"], start_new_session=True)
    time.sleep(0.5)
    return holder


def _release(holder: subprocess.Popen) -> None:
    os.killpg(holder.pid, signal.SIGKILL)
    holder.wait(timeout=10)


def test_a_held_bus_lock_refuses_a_stop_in_time_and_its_finisher_completes_it(lane_env):
    """Section 75: a lane_bus command holding the bus lock (here a plain holder) made `stop all` wait
    forever. Now the stop refuses within its deadline with the request recorded, and the detached finisher
    completes it once the lock is free, with no further command."""
    ctx = lane_env
    assert lane(ctx, "start", "lane-1").returncode == 0
    _quiesce(ctx, "lane-1")
    holder = _hold(ctx["state"] / "impossible-os/lanes/bus/bus.lock")
    try:
        t0 = time.monotonic()
        r = lane(ctx, "stop", "lane-1", LANE_COMMAND_SECS="6", LANE_FINISH_SECS="120")
        took = time.monotonic() - t0
        assert r.returncode == 2 and took < 20, (r.returncode, took, r.stderr)
        assert "lane-1" in _pending(ctx)
    finally:
        _release(holder)
    assert _wait(lambda: not _pending(ctx) and _tagged(ctx, "lane-1") == {"writer": [], "heartbeat": []}, 90)
    assert not _life(ctx, "lane-1").get("armed")


def test_a_start_that_resumes_after_a_finished_stop_stays_stopped(lane_env):
    """Section 75: a start that recorded when it began, then waited, armed the lane after a stop that came
    later and was already finished (its request consumed). The journal keeps each lane's latest stop
    generation, so the start refuses."""
    ctx = lane_env
    spec = importlib.util.spec_from_file_location("lanes_t75", ctx["primary"] / "scripts/lanes.py")
    mod = importlib.util.module_from_spec(spec)
    old = dict(os.environ)
    os.environ.update(ctx["env"])
    try:
        spec.loader.exec_module(mod)
        began = mod._stop_gen()                      # the start is admitted here, then waits
    finally:
        os.environ.clear()
        os.environ.update(old)
    assert lane(ctx, "stop", "lane-1").returncode == 0     # a stop of an idle lane: recorded and finished
    assert not _pending(ctx)
    probe = (f"import sys; sys.argv=['x']; sys.path.insert(0, {str(ctx['primary'] / 'scripts')!r}); import lanes; "
             f"lanes.os.chdir({str(ctx['primary'])!r}); sys.exit(lanes.life_start('lane-1', 'resume', {began}))")
    r = run([sys.executable, "-c", probe], ctx["env"], ctx["primary"], timeout=120)
    assert r.returncode != 0 and "stays stopped" in r.stderr, r.stdout + r.stderr
    assert not _life(ctx, "lane-1").get("armed")


def test_a_process_that_ignores_term_is_killed_inside_the_deadline(lane_env):
    """Section 75: the TERM wait took the whole budget, so KILL never came before the command gave up. TERM
    now takes at most half the time left and KILL the rest."""
    ctx = lane_env
    spec = importlib.util.spec_from_file_location("lanes_t75k", ctx["primary"] / "scripts/lanes.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    stubborn = subprocess.Popen([sys.executable, "-c", "import signal,time; signal.signal(signal.SIGTERM, signal.SIG_IGN); "
                                 "[time.sleep(1) for _ in range(120)]"], start_new_session=True)
    try:
        time.sleep(0.3)
        state, start = mod.proc_identity(stubborn.pid)
        mod._set_deadline(4.0)
        t0 = time.monotonic()
        mod._stop_batch([{"pid": stubborn.pid, "start": start}], wait=30.0)
        took = time.monotonic() - t0
        assert stubborn.wait(timeout=5) is not None and took < 5.5, took
    finally:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(stubborn.pid, signal.SIGKILL)


def test_status_all_reads_each_tmux_server_once(lane_env):
    """Section 75: `status all` listed every server and read every session's environment once per lane
    (about 18 tmux calls a lane). One command now reads each server once."""
    ctx = lane_env
    for name in ("lane-1", "lane-2"):
        assert lane(ctx, "start", name).returncode == 0
        _quiesce(ctx, name)
    log = ctx["state"] / "tmux-calls.log"
    shim = ctx["state"] / "shim"
    shim.mkdir(exist_ok=True)
    real = shutil.which("tmux", path=ctx["env"]["PATH"])
    (shim / "tmux").write_text(f'#!/bin/sh\necho "$*" >> "{log}"\nexec "{real}" "$@"\n')
    (shim / "tmux").chmod(0o755)
    env = {**ctx["env"], "PATH": f"{shim}:{ctx['env']['PATH']}"}
    assert run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "status", "all"], env, ctx["primary"]).returncode == 0
    lists = [ln for ln in log.read_text().splitlines() if ln.split()[-3:-2] == ["-F"] or "list-sessions" in ln]
    assert len(lists) <= 2, lists                   # one listing per server (the default and any recorded)
    for name in ("lane-1", "lane-2"):
        assert lane(ctx, "stop", name).returncode == 0


def test_an_open_lane_window_does_not_hold_a_nudge_back_but_typing_does(monkeypatch):
    """2026-12-01: the operator keeps every lane window attached, and any writable client held every nudge."""
    import types
    sys.path.insert(0, str(REPO / "scripts"))
    import lanes
    out = {}
    monkeypatch.setattr(lanes, "_tmux", lambda *a: types.SimpleNamespace(returncode=out.get("rc", 0),
                                                                          stdout=out["stdout"], stderr=""))
    monkeypatch.delenv("LANE_TYPING_SECS", raising=False)
    now = time.time()
    out["stdout"] = f"0 {int(now - 900)}\n"
    assert lanes._attached("sock", "s") is False            # attached, last key 15 minutes ago
    out["stdout"] = f"0 {int(now - 30)}\n"
    assert lanes._attached("sock", "s") is True             # someone typed 30 s ago
    out["stdout"] = f"1 {int(now - 5)}\n0 {int(now - 900)}\n"
    assert lanes._attached("sock", "s") is False            # a read-only watcher never counts
    out["stdout"] = "0 garbage\n"
    assert lanes._attached("sock", "s") is True             # cannot tell: never "nobody is there"
    out.update(rc=1, stdout="")
    assert lanes._attached("sock", "s") is True


# --- retiring a temporary focus-plan lane (lane.sh retire) ---------------------------------------------------------
def _temp_table() -> str:
    mod = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(mod)
    return mod.TEMP_TABLE


def _desktop_stub(ctx, rc: int) -> None:
    """scripts/lane-desktop.sh as retire runs it: exit 3 is "no Windows desktop", anything else a failed removal."""
    stub = ctx["primary"] / "scripts/lane-desktop.sh"
    stub.write_text(f"#!/bin/sh\nexit {rc}\n")
    stub.chmod(0o755)


@pytest.fixture
def temp_env(lane_env):
    primary = lane_env["primary"]
    path = primary / ".conclave/lanes.toml"
    path.write_text(path.read_text() + _temp_table())
    _desktop_stub(lane_env, 3)
    subprocess.run([*GIT, "-C", str(primary), "add", "-A"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "commit", "-qm", "lane-11"], check=True, timeout=30)
    lane(lane_env, "setup-worktrees")
    tree = primary.parent / "impossible-os-lane-11"
    assert tree.is_dir()
    return {**lane_env, "tree": tree}


def _branch(ctx, name: str = "lane/lane-11") -> bool:
    return subprocess.run([*GIT, "-C", str(ctx["primary"]), "rev-parse", "--verify", "-q", f"refs/heads/{name}"],
                          capture_output=True, timeout=30).returncode == 0


def _mapped(ctx) -> bool:
    return "[lane.lane-11]" in (ctx["primary"] / ".conclave/lanes.toml").read_text()


def test_retire_removes_a_started_clean_lane(temp_env):
    r = lane(temp_env, "start", "lane-11")
    assert r.returncode == 0, r.stdout + r.stderr
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode == 0 and "retired lane-11" in r.stdout, r.stdout + r.stderr
    assert not temp_env["tree"].exists() and not _branch(temp_env) and not _mapped(temp_env)
    assert not (temp_env["state"] / "impossible-os/lanes/sessions/lane-11").exists()
    assert _tagged(temp_env, "lane-11") == {"writer": [], "heartbeat": []}
    assert _branch(temp_env, "lane/lane-1")                      # only the retired lane is touched


def test_retire_keeps_a_branch_main_does_not_hold_and_the_lane_stays_retiring(temp_env):
    (temp_env["tree"] / "work.c").write_text("int w;\n")
    subprocess.run([*GIT, "-C", str(temp_env["tree"]), "add", "work.c"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(temp_env["tree"]), "commit", "-qm", "unlanded"], check=True, timeout=30)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "main does not hold it" in r.stdout + r.stderr
    assert temp_env["tree"].is_dir() and _branch(temp_env) and _mapped(temp_env)
    r = lane(temp_env, "start", "lane-11")
    assert r.returncode != 0 and "being retired" in r.stdout + r.stderr
    shutil.rmtree(temp_env["tree"])                              # the checkout is gone, but the branch still is not
    subprocess.run([*GIT, "-C", str(temp_env["primary"]), "worktree", "prune"], check=True, timeout=30)
    lane(temp_env, "setup-worktrees")                            # a retiring lane's checkout is never made again
    assert not temp_env["tree"].exists()


def test_retire_keeps_a_detached_checkout_with_unlanded_work(temp_env):
    tree = temp_env["tree"]
    subprocess.run([*GIT, "-C", str(tree), "checkout", "-q", "--detach"], check=True, timeout=30)
    (tree / "work.c").write_text("int w;\n")
    subprocess.run([*GIT, "-C", str(tree), "add", "work.c"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(tree), "commit", "-qm", "detached"], check=True, timeout=30)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "is not lane/lane-11" in r.stdout + r.stderr
    assert tree.is_dir() and (tree / "work.c").exists() and _mapped(temp_env)


def test_retire_is_refused_while_main_has_the_lanes_work_unsettled(temp_env):
    r = lane(temp_env, "start", "lane-11")
    assert r.returncode == 0, r.stdout + r.stderr
    bus = temp_env["state"] / "impossible-os/lanes/bus"
    bus.mkdir(parents=True, exist_ok=True)
    (bus / "handoffs.json").write_text(json.dumps({"handoffs": {"h1": {"lane": "lane-11", "state": "ready"}}}))
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "handoff h1 is ready" in r.stdout + r.stderr
    assert temp_env["tree"].is_dir() and _branch(temp_env) and _mapped(temp_env)
    assert not (temp_env["state"] / "impossible-os/lanes/sessions/lane-11/retiring").exists()
    assert _life(temp_env, "lane-11").get("armed") is True       # refused before anything: the lane still runs


def test_a_failed_shortcut_removal_keeps_the_lane_retiring_until_a_retry(temp_env):
    _desktop_stub(temp_env, 1)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "shortcut could not be removed" in r.stdout + r.stderr
    assert _mapped(temp_env) and (temp_env["state"] / "impossible-os/lanes/sessions/lane-11/retiring").exists()
    _desktop_stub(temp_env, 0)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode == 0 and not _mapped(temp_env), r.stdout + r.stderr


def test_only_a_temporary_lane_is_retired(temp_env):
    r = lane(temp_env, "retire", "lane-1")
    assert r.returncode != 0 and "only a temporary lane" in r.stdout + r.stderr
    assert _branch(temp_env, "lane/lane-1")


def test_retire_stops_a_writer_whose_record_is_damaged(temp_env):
    r = lane(temp_env, "start", "lane-11")
    assert r.returncode == 0, r.stdout + r.stderr
    assert _tagged(temp_env, "lane-11")["writer"]
    (temp_env["state"] / "impossible-os/lanes/sessions/lane-11/life.json").write_text("{not json")
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode == 0, r.stdout + r.stderr
    assert _tagged(temp_env, "lane-11") == {"writer": [], "heartbeat": []} and not temp_env["tree"].exists()


def test_retire_refuses_another_clones_bus_and_writes_nothing(temp_env):
    bus = temp_env["state"] / "impossible-os/lanes/bus"
    bus.mkdir(parents=True, exist_ok=True)
    (bus / "repo.json").write_text(json.dumps({"common_dir": "/somewhere/else/.git"}))
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "belong to" in r.stdout + r.stderr
    assert not (temp_env["state"] / "impossible-os/lanes/sessions/lane-11/retiring").exists()
    assert temp_env["tree"].is_dir() and _mapped(temp_env)


def test_a_retiring_lanes_dead_writer_is_not_relaunched(temp_env):
    r = lane(temp_env, "start", "lane-11")
    assert r.returncode == 0, r.stdout + r.stderr
    (temp_env["state"] / "impossible-os/lanes/sessions/lane-11/retiring").write_text("0\n")   # an interrupted retire
    for pid in _tagged(temp_env, "lane-11")["writer"]:
        os.kill(pid, signal.SIGKILL)
    deadline = time.time() + 10
    while _tagged(temp_env, "lane-11")["writer"] and time.time() < deadline:
        time.sleep(0.1)
    lane(temp_env, "tick", "lane-11")
    assert _tagged(temp_env, "lane-11")["writer"] == []


def test_retire_keeps_a_moved_checkout_of_its_branch(temp_env):
    moved = temp_env["primary"].parent / "moved-lane-11"
    subprocess.run([*GIT, "-C", str(temp_env["primary"]), "worktree", "move", str(temp_env["tree"]), str(moved)],
                   check=True, timeout=30)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "checked out at" in r.stdout + r.stderr
    assert moved.is_dir() and _branch(temp_env) and _mapped(temp_env)


def test_retire_never_deletes_main_through_a_symbolic_lane_ref(temp_env):
    primary = temp_env["primary"]
    subprocess.run([*GIT, "-C", str(primary), "worktree", "remove", str(temp_env["tree"])], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "update-ref", "-d", "refs/heads/lane/lane-11"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "symbolic-ref", "refs/heads/lane/lane-11", "refs/heads/main"],
                   check=True, timeout=30)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "symbolic ref" in r.stdout + r.stderr
    assert _branch(temp_env, "main") and _mapped(temp_env)


def test_retire_refuses_when_the_map_changes_while_it_runs(temp_env):
    stub = temp_env["primary"] / "scripts/lane-desktop.sh"
    stub.write_text("#!/bin/sh\necho '# edited while retiring' >> .conclave/lanes.toml\nexit 3\n")
    stub.chmod(0o755)
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode != 0 and "changed while" in r.stdout + r.stderr
    assert _mapped(temp_env) and "# edited while retiring" in (temp_env["primary"] / ".conclave/lanes.toml").read_text()


def test_retire_leaves_other_worktree_registrations_and_binds_the_bus(temp_env):
    primary = temp_env["primary"]
    other = primary.parent / "unrelated"
    subprocess.run([*GIT, "-C", str(primary), "worktree", "add", "-q", "--detach", str(other), "main"],
                   check=True, timeout=30)
    os.rename(other, primary.parent / "unrelated-moved")      # moved by hand: git still has its registration
    r = lane(temp_env, "retire", "lane-11")
    assert r.returncode == 0, r.stdout + r.stderr
    listing = subprocess.run([*GIT, "-C", str(primary), "worktree", "list", "--porcelain"], capture_output=True,
                             text=True, timeout=30).stdout
    assert f"worktree {other}" in listing                     # never pruned by a retire
    owner = json.loads((temp_env["state"] / "impossible-os/lanes/bus/repo.json").read_text())
    assert owner["repo_root"] == str(primary)


def test_a_setup_waiting_on_the_lane_lock_sees_a_retire_that_held_it(temp_env):
    """Setup and retire serialise on the lane lock: a setup that waits while retire holds it, and finds the retiring
    mark when it gets the lock, never makes the checkout again (round P3: setup against retire)."""
    primary = temp_env["primary"]
    subprocess.run([*GIT, "-C", str(primary), "worktree", "remove", str(temp_env["tree"])], check=True, timeout=30)
    lock = temp_env["state"] / "impossible-os/lanes/locks/lane-11.lock"
    lock.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(lock, os.O_CREAT | os.O_RDWR, 0o600)
    import fcntl
    fcntl.flock(fd, fcntl.LOCK_EX)                   # retire holds the lane lock
    setup = subprocess.Popen(["bash", str(primary / "scripts/lane.sh"), "setup-worktrees"], env=temp_env["env"],
                             cwd=primary, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(1.0)
    mark = temp_env["state"] / "impossible-os/lanes/sessions/lane-11/retiring"
    mark.parent.mkdir(parents=True, exist_ok=True)
    mark.write_text("0\n")                           # ... and marks the lane before letting go
    fcntl.flock(fd, fcntl.LOCK_UN)
    os.close(fd)
    out, err = setup.communicate(timeout=60)
    assert setup.returncode == 0, out + err
    assert not temp_env["tree"].exists()


def test_lane_desktop_remove_one_never_reads_a_damaged_map(tmp_path):
    """Performance pass: only install, remove and check list the lanes; remove-one and start never open the map,
    so a FIFO in its place cannot hang them."""
    root = tmp_path / "repo"
    (root / "scripts").mkdir(parents=True)
    (root / ".conclave").mkdir()
    shutil.copy(REPO / "scripts/lane-desktop.sh", root / "scripts/lane-desktop.sh")
    os.mkfifo(root / ".conclave" / "lanes.toml")
    env = {**os.environ, "LANE_DESKTOP_NO_PWSH": "1", "LANE_DESKTOP_HOST": "linux"}   # no desktop: remove-one says 3
    r = subprocess.run(["bash", str(root / "scripts/lane-desktop.sh"), "remove-one", "lane-11"], env=env,
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 3, r.stdout + r.stderr
    # On WSL, PowerShell out of reach is not "no desktop": a shortcut may be installed, so the removal fails and
    # retire keeps the lane retiring for a retry (completion pass P2).
    r = subprocess.run(["bash", str(root / "scripts/lane-desktop.sh"), "remove-one", "lane-11"],
                       env={**env, "LANE_DESKTOP_HOST": "wsl"}, capture_output=True, text=True, timeout=30)
    assert r.returncode == 1, r.stdout + r.stderr
    r = subprocess.run(["bash", str(root / "scripts/lane-desktop.sh"), "check"], env=env, capture_output=True,
                       text=True, timeout=30)
    assert r.returncode != 0 and "cannot read" in r.stderr


def test_a_lane_does_not_start_while_its_registered_session_runs(lane_env, tmp_path):
    """One writer per lane number (the lane registry): lane-1 refuses to start while a session the registry lists
    under number 1 runs (lane 5's Codex writer beside the mapped helper is the real case)."""
    primary = lane_env["primary"]
    sock = str(tmp_path / "other.sock")
    run(["tmux", "-S", sock, "new-session", "-d", "-s", "lane-1-codex", "--", "sleep", "600"], lane_env["env"],
        primary, check=True)                         # the lifecycle's own (fake) tmux, which the start asks
    try:
        (primary / ".conclave/registry.toml").write_text(
            '[[entry]]\nnumber = 1\nname = "lane-1-codex"\nkind = "session"\nengine = "codex"\n'
            f'repository = "../c"\nsession = "lane-1-codex"\nserver = "{sock}"\n')
        r = lane(lane_env, "start", "lane-1")
        assert r.returncode != 0 and "lane-1-codex is running" in r.stdout + r.stderr, r.stdout + r.stderr
        assert _tagged(lane_env, "lane-1")["writer"] == []
    finally:
        run(["tmux", "-S", sock, "kill-session", "-t", "lane-1-codex"], lane_env["env"], primary)


def test_a_lane_does_not_start_without_a_readable_registry(lane_env):
    (lane_env["primary"] / ".conclave/registry.toml").unlink()
    r = lane(lane_env, "start", "lane-1")
    assert r.returncode != 0 and "registry cannot be read" in r.stdout + r.stderr, r.stdout + r.stderr
    assert _tagged(lane_env, "lane-1")["writer"] == []


def _codex_entry(sock):
    return ('[[entry]]\nnumber = 1\nname = "lane-1-codex"\nkind = "session"\nengine = "codex"\n'
            f'repository = "../c"\nsession = "lane-1-codex"\nserver = "{sock}"\n')


def test_a_registered_session_starts_only_while_its_mapped_lane_has_no_writer(lane_env, tmp_path):
    """lane.sh session-start (codex-lane.sh's start): refused while the mapped lane is armed or its record is
    damaged; otherwise the session is made with its writer pane recorded in it."""
    primary = lane_env["primary"]
    sock = str(tmp_path / "codex.sock")
    (primary / ".conclave/registry.toml").write_text(_codex_entry(sock))
    try:
        assert lane(lane_env, "start", "lane-1").returncode == 0
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600")
        assert r.returncode != 0 and "armed" in r.stderr, r.stdout + r.stderr
        assert lane(lane_env, "stop", "lane-1").returncode == 0
        life = lane_env["state"] / "impossible-os/lanes/sessions/lane-1/life.json"
        life.write_text("{")                                   # a damaged record: who runs cannot be told
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600")
        assert r.returncode != 0 and "damaged" in r.stderr, r.stdout + r.stderr
        life.unlink()
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600")
        assert r.returncode == 0 and r.stdout.strip().startswith("%"), r.stdout + r.stderr
        pane = run(["tmux", "-S", sock, "show-environment", "-t", "=lane-1-codex", "IMPOSSIBLE_OS_WRITER_PANE"],
                   lane_env["env"], primary).stdout.strip()
        assert pane == f"IMPOSSIBLE_OS_WRITER_PANE={r.stdout.strip()}"
        r = lane(lane_env, "start", "lane-1")                  # and the other direction refuses in turn
        assert r.returncode != 0 and "lane-1-codex is running" in r.stdout + r.stderr
    finally:
        run(["tmux", "-S", sock, "kill-server"], lane_env["env"], primary)


def test_an_inconclusive_tmux_answer_refuses_the_start(lane_env, tmp_path):
    sock = str(tmp_path / "unreachable.sock")
    (lane_env["primary"] / ".conclave/registry.toml").write_text(_codex_entry(sock))
    r = lane(lane_env, "start", "lane-1", FAKE_TMUX_REFUSE_SOCKET=sock)
    assert r.returncode != 0 and "cannot tell whether lane-1-codex runs" in r.stdout + r.stderr, r.stdout + r.stderr
    assert _tagged(lane_env, "lane-1")["writer"] == []


def test_a_codex_lane_session_blocks_the_start_even_when_the_registry_no_longer_lists_it(lane_env):
    """Emptying the registry while lane 1's Codex session runs never lets lane 1 start beside it."""
    primary = lane_env["primary"]
    run(["tmux", "new-session", "-d", "-s", "impossible-os-lane-1-codex", "--", "sleep", "600"], lane_env["env"],
        primary, check=True)
    try:
        r = lane(lane_env, "start", "lane-1")
        assert r.returncode != 0 and "lane-1-codex is running" in r.stdout + r.stderr, r.stdout + r.stderr
        assert _tagged(lane_env, "lane-1")["writer"] == []
    finally:
        run(["tmux", "kill-session", "-t", "impossible-os-lane-1-codex"], lane_env["env"], primary)


def test_session_start_refuses_while_a_writer_runs_with_no_record(lane_env, tmp_path):
    primary = lane_env["primary"]
    (primary / ".conclave/registry.toml").write_text(_codex_entry(str(tmp_path / "codex.sock")))
    assert lane(lane_env, "start", "lane-1").returncode == 0
    try:
        (lane_env["state"] / "impossible-os/lanes/sessions/lane-1/life.json").unlink()   # the record lost; the writer runs
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600")
        assert r.returncode != 0 and ("armed" in r.stderr or "is running" in r.stderr), r.stdout + r.stderr
    finally:
        lane(lane_env, "stop", "lane-1")


def test_send_with_an_expected_writer_refuses_a_replacement(lane_env):
    assert lane(lane_env, "start", "lane-1").returncode == 0
    try:
        r = lane(lane_env, "send", "lane-1", "hello", "--expect", "/nowhere:old-session:%999")
        assert r.returncode != 0 and "no longer /nowhere:old-session:%999" in r.stderr, r.stdout + r.stderr
        life = json.loads(next(lane_env["state"].rglob("sessions/lane-1/life.json")).read_text())["writer"]
        same_pane = f"{life['socket']}:a-replaced-session:{life['pane']}"     # same socket and pane, new launch
        r = lane(lane_env, "send", "lane-1", "hello", "--expect", same_pane)
        assert r.returncode != 0 and "no longer" in r.stderr, r.stdout + r.stderr
        r = lane(lane_env, "send", "lane-1", "hello", "--expect", f"{life['socket']}:{life['session']}:{life['pane']}")
        assert r.returncode == 0, r.stdout + r.stderr
    finally:
        lane(lane_env, "stop", "lane-1")


def test_send_refuses_while_the_number_s_codex_session_runs_beside_the_lane(lane_env):
    assert lane(lane_env, "start", "lane-1").returncode == 0
    try:
        life = json.loads(next(lane_env["state"].rglob("sessions/lane-1/life.json")).read_text())["writer"]
        run(["tmux", "new-session", "-d", "-s", "impossible-os-lane-1-codex", "--", "sleep", "600"], lane_env["env"],
            lane_env["primary"], check=True)
        r = lane(lane_env, "send", "lane-1", "hello", "--expect", f"{life['socket']}:{life['session']}:{life['pane']}")
        assert r.returncode != 0 and "runs beside lane-1" in r.stderr, r.stdout + r.stderr
    finally:
        run(["tmux", "kill-session", "-t", "impossible-os-lane-1-codex"], lane_env["env"], lane_env["primary"])
        lane(lane_env, "stop", "lane-1")


def test_steer_to_a_mapped_lane_sends_to_its_writer_and_never_reports_delivered(lane_env, tmp_path):
    """The watcher's steer.sh on a lane: text, Enter and Alt+M on the lane's own pane, reported unverified (exit 3);
    a failed Alt+M is not delivered and logs nothing."""
    keys = tmp_path / "keys.log"
    assert lane(lane_env, "start", "lane-1").returncode == 0
    try:
        life = json.loads(next(lane_env["state"].rglob("sessions/lane-1/life.json")).read_text())["writer"]
        env = {**lane_env["env"], "WATCHER_ROOT": str(lane_env["primary"]), "FAKE_TMUX_KEYS_LOG": str(keys)}
        steer = ["bash", str(REPO / "scripts/watcher/steer.sh")]
        for _ in range(50):                          # the pane execs its writer once its start is recorded
            if run([sys.executable, str(REPO / "scripts/watcher/panes.py"), "lane-1"], env, lane_env["primary"]).returncode == 0:
                break
            time.sleep(0.1)
        r = run([*steer, "lane-1", "hello"], env, lane_env["primary"])
        assert r.returncode == 3 and "unverified" in r.stderr, r.stdout + r.stderr
        sent = keys.read_text().splitlines()
        assert any("[Watcher] hello" in k for k in sent) and any(k.endswith("M-m") for k in sent), sent
        assert all(k.startswith(life["pane"]) for k in sent), sent
        log = lane_env["primary"] / ".claude/overnight/watcher/steering.log"
        before = log.read_text()
        r = run([*steer, "lane-1", "again"], {**env, "FAKE_TMUX_FAIL_KEY": "M-m"}, lane_env["primary"])
        assert r.returncode == 1 and "failed" in r.stderr, r.stdout + r.stderr
        assert log.read_text() == before
    finally:
        lane(lane_env, "stop", "lane-1")


def test_a_session_whose_pane_record_fails_is_reported_not_called_removed(lane_env, tmp_path):
    """The pane is recorded by the command that makes the session and read back: a record that did not land is
    reported as a writer to stop and start again; a clean start records it."""
    primary = lane_env["primary"]
    (primary / ".conclave/registry.toml").write_text(_codex_entry(str(tmp_path / "codex.sock")))
    try:
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600",
                 FAKE_TMUX_FAIL_VERB="set-environment")
        assert r.returncode != 0 and "not recorded; stop it" in r.stderr, r.stdout + r.stderr
        run(["tmux", "kill-session", "-t", "lane-1-codex"], lane_env["env"], primary)
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600")
        assert r.returncode == 0 and r.stdout.strip().startswith("%"), r.stdout + r.stderr
        env = run(["tmux", "show-environment", "-t", "=lane-1-codex", "IMPOSSIBLE_OS_WRITER_PANE"], lane_env["env"],
                  primary).stdout.strip()
        assert env == f"IMPOSSIBLE_OS_WRITER_PANE={r.stdout.strip()}"
    finally:
        run(["tmux", "kill-session", "-t", "lane-1-codex"], lane_env["env"], primary)


def test_a_lost_creation_reply_is_never_read_as_not_made(lane_env, tmp_path):
    """tmux made the session but its reply was lost: the start says the writer may run, and a later start refuses a
    running session with no recorded writer pane instead of calling it running."""
    primary = lane_env["primary"]
    (primary / ".conclave/registry.toml").write_text(_codex_entry(str(tmp_path / "codex.sock")))
    try:
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600",
                 FAKE_TMUX_LOSE_REPLY="new-session", FAKE_TMUX_FAIL_VERB="set-environment")
        assert r.returncode != 0 and "may be running" in r.stderr, r.stdout + r.stderr
        r = lane(lane_env, "session-start", "lane-1", "lane-1-codex", str(tmp_path), "--", "sleep 600")
        assert r.returncode != 0 and "without a recorded writer pane" in r.stderr, r.stdout + r.stderr
    finally:
        run(["tmux", "kill-session", "-t", "lane-1-codex"], lane_env["env"], primary)


def test_send_keeps_a_trailing_semicolon(lane_env, tmp_path):
    keys = tmp_path / "keys.log"
    assert lane(lane_env, "start", "lane-1").returncode == 0
    try:
        r = lane(lane_env, "send", "lane-1", "return 0;", FAKE_TMUX_KEYS_LOG=str(keys))
        assert r.returncode == 0, r.stdout + r.stderr
        sent = [k.split("\t")[1] for k in keys.read_text().splitlines()]
        assert sent == ["return 0", "-H 3b", "Enter"], sent
        keys.unlink()
        for literal in ("{pane}", "{pane};"):                         # a message is never rewritten
            assert lane(lane_env, "send", "lane-1", literal, FAKE_TMUX_KEYS_LOG=str(keys)).returncode == 0
        sent = [k.split("\t")[1] for k in keys.read_text().splitlines()]
        assert sent == ["{pane}", "Enter", "{pane}", "-H 3b", "Enter"], sent
    finally:
        lane(lane_env, "stop", "lane-1")


def _module(ctx, name: str):
    """scripts/lanes.py of the fixture's checkout, imported with the fixture's environment."""
    spec = importlib.util.spec_from_file_location(name, ctx["primary"] / "scripts/lanes.py")
    mod = importlib.util.module_from_spec(spec)
    old = dict(os.environ)
    os.environ.update(ctx["env"])
    try:
        spec.loader.exec_module(mod)
    finally:
        os.environ.clear()
        os.environ.update(old)
    return mod


def _codex_lane_1(ctx):
    """Switch lane-1 of the fixture map to the codex engine (a Codex writer in the lane system)."""
    p = ctx["primary"] / ".conclave/lanes.toml"
    p.write_text(p.read_text().replace('[lane.lane-1]\nengine = "agy"\nmodel = "gemini-pro-orchestrator-neon"',
                                       '[lane.lane-1]\nengine = "codex"\nmodel = "gpt-6.3-astra"', 1))


def test_a_codex_lane_starts_codex_in_its_sandbox_and_records_its_engine(lane_env, tmp_path):
    _codex_lane_1(lane_env)
    try:
        r = lane(lane_env, "start", "lane-1")
        assert r.returncode == 0 and "started lane-1 (codex/gpt-6.3-astra)" in r.stdout, r.stdout + r.stderr
        argv_file = tmp_path / "codex-argv"
        for _ in range(100):
            if argv_file.exists():
                break
            time.sleep(0.05)
        argv = argv_file.read_text().splitlines()
        assert argv[:2] == ["-m", "gpt-6.3-astra"] and "workspace-write" in argv and "never" in argv, argv
        roots = next(a for a in argv if a.startswith("sandbox_workspace_write.writable_roots="))
        assert ".git" in roots and "impossible-os" in roots, roots
        assert "sandbox_workspace_write.network_access=true" in argv
        assert "--no-daemon" in argv          # its commands run in the lane's session, not a shared app-server's
        assert any("Codex lane" in a and "poll lane-1 --ack" in a for a in argv)     # it polls the bus itself
        assert _life(lane_env, "lane-1")["engine"] == "codex"
    finally:
        lane(lane_env, "stop", "lane-1")


def test_send_gives_alt_m_to_antigravity_only(lane_env, tmp_path):
    keys = tmp_path / "keys.log"
    _codex_lane_1(lane_env)
    try:
        assert lane(lane_env, "start", "lane-1").returncode == 0
        assert lane(lane_env, "start", "lane-2").returncode == 0
        for one in ("lane-1", "lane-2"):
            assert lane(lane_env, "send", one, "hello", "--now", FAKE_TMUX_KEYS_LOG=str(keys)).returncode == 0
        sent = [ln.split("\t")[1] for ln in keys.read_text().splitlines()]
        assert sent == ["hello", "Enter", "hello", "Enter", "M-m"], sent          # lane-1 (codex) gets no Alt+M
    finally:
        lane(lane_env, "stop", "lane-1")
        lane(lane_env, "stop", "lane-2")


def test_a_codex_lane_is_idle_by_its_own_pane_and_never_nudged_when_unreadable(lane_env, monkeypatch):
    mod = _module(lane_env, "lanes_codex_idle")
    monkeypatch.setenv("XDG_STATE_HOME", lane_env["env"]["XDG_STATE_HOME"])     # the fixture's state, never the user's
    assert str(mod.life_dir("lane-1")).startswith(str(lane_env["state"]))
    monkeypatch.setattr(mod, "_route_of", lambda lane, life: ("/s", "%7"))
    screens = iter(["one", "one", "two"])
    monkeypatch.setattr(mod, "_tmux", lambda *a, **k: subprocess.CompletedProcess(a, 0, next(screens), ""))
    life = {"engine": "codex"}
    t = [1000.0]
    monkeypatch.setattr(mod.time, "time", lambda: t[0])
    assert mod._idle_secs("lane-1", life) == 0
    t[0] += 50
    assert mod._idle_secs("lane-1", life) == 50                                 # same screen: idle grows
    t[0] += 10
    assert mod._idle_secs("lane-1", life) == 0                                  # it changed: active again
    monkeypatch.setattr(mod, "_tmux", lambda *a, **k: subprocess.CompletedProcess(a, 1, "", "no pane"))
    monkeypatch.setenv("LANE_IDLE_SECS", "0")
    assert mod._idle_secs("lane-1", life) is None and not mod._nudge_due("lane-1", life, mod.ALIVE)
    # A damaged or future timestamp in the activity record restarts the count; it never aborts the tick.
    monkeypatch.setattr(mod, "_tmux", lambda *a, **k: subprocess.CompletedProcess(a, 0, "same", ""))
    rec = mod.life_dir("lane-1") / "codex-activity.json"
    seen = mod.hashlib.sha256(b"same").hexdigest()
    for since in ("NaN", "1e400", str(t[0] + 999)):
        rec.write_text(f'{{"pane": "%7", "hash": "{seen}", "since": {since}}}')
        assert mod._idle_secs("lane-1", life) == 0, since


def test_a_lane_does_not_start_while_its_standalone_session_runs(lane_env):
    primary = lane_env["primary"]
    run(["tmux", "new-session", "-d", "-s", "impossible-os-lane-1", "--", "sleep", "600"], lane_env["env"], primary,
        check=True)
    try:
        r = lane(lane_env, "start", "lane-1")
        assert r.returncode != 0 and "standalone lane-1 is running" in r.stdout + r.stderr, r.stdout + r.stderr
    finally:
        run(["tmux", "kill-session", "-t", "impossible-os-lane-1"], lane_env["env"], primary)


def test_a_detached_checkout_with_unpublished_commits_is_never_switched(lane_env, tmp_path):
    primary = lane_env["primary"]
    wt = tmp_path / "impossible-os-lane-1"
    run(["git", "-C", str(primary), "worktree", "add", "-q", "--detach", str(wt), "main"], lane_env["env"], primary,
        check=True)
    (wt / "loose.txt").write_text("work\n")
    run(["git", "-C", str(wt), "add", "loose.txt"], lane_env["env"], primary, check=True)
    run(["git", "-C", str(wt), "-c", "core.hooksPath=/dev/null", "-c", "user.name=t", "-c", "user.email=t@t",
         "commit", "-qm", "loose"], lane_env["env"], primary, check=True)
    r = lane(lane_env, "start", "lane-1")
    assert r.returncode != 0 and "commits no branch or remote holds" in r.stdout + r.stderr, r.stdout + r.stderr
    assert run(["git", "-C", str(wt), "symbolic-ref", "-q", "HEAD"], lane_env["env"], primary).returncode != 0


def test_setup_worktrees_leaves_a_running_standalone_session_s_checkout_alone(lane_env):
    primary = lane_env["primary"]
    run(["tmux", "new-session", "-d", "-s", "impossible-os-lane-1", "--", "sleep", "600"], lane_env["env"], primary,
        check=True)
    try:
        r = lane(lane_env, "setup-worktrees")
        assert r.returncode == 0 and "skipped lane-1: standalone lane-1 is running" in r.stdout, r.stdout + r.stderr
    finally:
        run(["tmux", "kill-session", "-t", "impossible-os-lane-1"], lane_env["env"], primary)


def test_send_never_refuses_after_it_has_sent(lane_env, monkeypatch):
    """The engine comes from the reconciled record before the first key: a lane map that breaks between the routing
    and the send (an edit in progress) can no longer turn a delivered steer into a refusal, and an Antigravity
    writer still gets Alt+M."""
    import contextlib as _cl
    mod = _module(lane_env, "lanes_send_engines")
    sent, calls = [], {"map": 0}
    monkeypatch.setattr(mod, "_caller_refuses", lambda mode: None)
    monkeypatch.setattr(mod, "_bus_owner", lambda bind=False: None)
    monkeypatch.setattr(mod, "lane_lock", lambda lane, timeout=10.0: _cl.nullcontext())
    monkeypatch.setattr(mod, "reconcile", lambda lane, supervise=False: {"engine": "agy", "writer": {"session": "s"}})
    monkeypatch.setattr(mod, "_route_of", lambda lane, life: ("/sock", "%3"))

    def broken_map(root):
        calls["map"] += 1
        raise mod.LaneError("the lane map is being edited")
    monkeypatch.setattr(mod, "working_map", broken_map)
    monkeypatch.setattr(mod, "_tmux", lambda sock, *a, **k: sent.append(a) or subprocess.CompletedProcess(a, 0, "", ""))
    assert mod.life_send("lane-2", "hi", now=True) == 0
    assert any("M-m" in a for a in sent) and calls["map"] == 0, (sent, calls)


def test_one_session_under_two_names_is_probed_once(lane_env, monkeypatch):
    mod = _module(lane_env, "lanes_probe_once")
    monkeypatch.setenv("XDG_STATE_HOME", lane_env["env"]["XDG_STATE_HOME"])
    monkeypatch.syspath_prepend(str(lane_env["primary"] / "scripts"))
    monkeypatch.setattr(mod, "LIFE_ROOT", lane_env["primary"])
    (lane_env["primary"] / ".conclave/registry.toml").write_text(
        '[[entry]]\nnumber = 1\nname = "lane-1-standalone"\nkind = "session"\nengine = "codex"\n'
        'repository = "../c"\nsession = "impossible-os-lane-1"\nmigrating_to = "lane-1"\n')
    asked = []
    monkeypatch.setattr(mod, "_tmux", lambda sock, *a, **k: asked.append((sock, a)) or
                        subprocess.CompletedProcess(a, 1, "", "can't find session: x"))
    assert mod._registered_writer_running("lane-1") == ""
    sessions = [a[-1] for _, a in asked]
    assert len(sessions) == len(set(zip([s for s, _ in asked], sessions))), asked


def test_lane_14_starts_as_a_codex_lane_and_claims_its_phase_4_row(lane_env):
    """Lane 14's own start through the lifecycle (fake Codex writer), then a claim from its worktree: its phase 4 row
    is admitted, a row outside its pin is refused. Its handoff and landing through main are the integrator suite's
    test_a_codex_lane_claims_its_pinned_row_hands_off_and_lands_through_main."""
    primary = lane_env["primary"]
    head = "| Done | Section | Deliverable | Needs | Items |\n| :--: | ------- | ----------- | ----- | ----: |\n"

    def row(sec, title):
        return f"| [ ]  | `{'D' + '02'} {'T' + '01'} §{sec}` | {title} | none | 1 |\n"
    plan = ("# Focus Plan\n\n## 3. What the critics hit first\n\n" + head + row(1, "Sched")
            + "\n## 4. The desktop shell\n\n" + head + row(2, "Shell row"))
    plan += f"\n<!-- track: end sha256={hashlib.sha256(plan.encode()).hexdigest()} -->\n"
    (primary / "todo/focus-plan.md").write_text(plan)
    sched = "todo/02-kernel-core/TODO-01-sched.md"
    (primary / sched).write_text("## 1. Sched\n\n- [ ] Change `src/kernel/k.c`\n\n"
                                 "## 2. Shell row\n\n- [ ] Change `src/kernel/k.c`\n")
    (primary / "src/kernel/k.c").write_text("int k(void) { return 0; }\n")
    shutil.copy(REPO / "scripts/todo-plan.py", primary / "scripts/todo-plan.py")     # the plan writer's track grammar
    mp = primary / ".conclave/lanes.toml"
    mp.write_text(mp.read_text() + '\n[lane.lane-14]\nengine = "codex"\nmodel = "gpt-6.3-astra"\neffort = "medium"\n'
                  'worktree = "../impossible-os-lane-14"\npaths = []\noutput = "commits"\nrole = "worker"\n'
                  'branch = "lane/lane-14"\ntemporary = true\npin = ["phase 4", "todo/02-kernel-core/TODO-01"]\n'
                  'limits = { memory = "6G", cpu = "200%" }\n')
    subprocess.run([*GIT, "-C", str(primary), "add", "-A"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "commit", "-qm", "lane 14 on codex, pinned to phase 4"], check=True,
                   timeout=30)
    try:
        r = lane(lane_env, "start", "lane-14")
        assert r.returncode == 0 and "started lane-14 (codex/gpt-6.3-astra)" in r.stdout, r.stdout + r.stderr
        assert _life(lane_env, "lane-14")["engine"] == "codex"
        wt = primary.parent / "impossible-os-lane-14"
        env = {**lane_env["env"], "IMPOSSIBLE_OS_LANE": "lane-14", "IMPOSSIBLE_OS_LANE_ROLE": "worker"}

        def claim(sec):
            return run([sys.executable, str(wt / "scripts/lane_bus.py"), "claim-section", "lane-14", "--todo", sched,
                        "--section", str(sec), "--paths", "src/kernel/k.c"], env, wt)
        out = claim(1)
        assert out.returncode != 0, out.stdout                 # phase 3: outside lane 14's pin
        out = claim(2)
        assert out.returncode == 0 and '"claimed"' in out.stdout, out.stdout + out.stderr
    finally:
        lane(lane_env, "stop", "lane-14")


def test_models_table_validates_engine_model_pairs(lane_env):
    """Per-engine models table: accepts valid pairs, rejects mismatched engine/model pairs, missing active engine,
    or a conflicting model key."""
    mod = _module(lane_env, "lanes_models_check")
    base = (lane_env["primary"] / ".conclave/lanes.toml").read_text()

    def with_lane5(extra: str) -> str:
        return (base + "\n[lane.lane-5]\n" + extra
                + 'effort = "medium"\nworktree = "../impossible-os-lane-5"\npaths = []\n'
                  'output = "commits"\nrole = "worker"\nbranch = "lane/lane-5"\n'
                  'helper = true\npile = ["spawned-by:*"]\nlimits = { memory = "6G", cpu = "200%" }\n')

    ok_codex = mod.parse_map(with_lane5(
        'engine = "codex"\nmodels = { agy = "gemini-4-neon-medium", codex = "gpt-6.3-astra" }\n'))
    assert ok_codex["lanes"]["lane-5"]["model"] == "gpt-6.3-astra"
    ok_agy = mod.parse_map(with_lane5(
        'engine = "agy"\nmodels = { agy = "gemini-4-neon-medium", codex = "gpt-6.3-astra" }\n'))
    assert ok_agy["lanes"]["lane-5"]["model"] == "gemini-4-neon-medium"

    # Mismatched engine+model pairs are refused.
    for bad_extra in (
        'engine = "codex"\nmodels = { agy = "gpt-6.3-astra", codex = "gpt-6.3-astra" }\n',
        'engine = "agy"\nmodels = { agy = "gemini-4-neon-medium", codex = "gemini-4-neon-medium" }\n',
        'engine = "codex"\nmodels = { agy = "gemini-4-neon-medium" }\n',
        'engine = "codex"\nmodel = "gemini-4-neon-medium"\nmodels = { agy = "gemini-4-neon-medium", codex = "gpt-6.3-astra" }\n',
        'engine = "codex"\nmodel = "gemini-4-neon-medium"\n',
        'engine = "agy"\nmodel = "gpt-6.3-astra"\n',
    ):
        with pytest.raises(mod.LaneError):
            mod.parse_map(with_lane5(bad_extra))


def test_lane_5_switches_engine_on_one_line_and_keeps_recorded_pair_on_recovery(lane_env):
    """Lane 5 starts on codex, stops, switches engine to agy on one line of the map, starts on agy, and when
    the map switches back while armed, recovery keeps the recorded (engine, model) pair."""
    primary = lane_env["primary"]
    mp = primary / ".conclave/lanes.toml"
    lane5_block = (
        '\n[lane.lane-5]\nengine = "codex"\n'
        'models = { agy = "gemini-4-neon-medium", codex = "gpt-6.3-astra" }\n'
        'effort = "medium"\nworktree = "../impossible-os-lane-5"\npaths = []\n'
        'output = "commits"\nrole = "worker"\nbranch = "lane/lane-5"\n'
        'helper = true\npile = ["spawned-by:*"]\nlimits = { memory = "6G", cpu = "200%" }\n'
    )
    mp.write_text(mp.read_text() + lane5_block)
    subprocess.run([*GIT, "-C", str(primary), "add", ".conclave/lanes.toml"], check=True, timeout=30)
    subprocess.run([*GIT, "-C", str(primary), "commit", "-qm", "lane 5 with per-engine models"], check=True, timeout=30)
    try:
        r = lane(lane_env, "start", "lane-5")
        assert r.returncode == 0 and "started lane-5 (codex/gpt-6.3-astra)" in r.stdout, r.stdout + r.stderr
        life = _life(lane_env, "lane-5")
        assert life["engine"] == "codex" and life["model"] == "gpt-6.3-astra"
        assert lane(lane_env, "stop", "lane-5").returncode == 0

        # Flip one line of the map from codex to agy.
        mp.write_text(mp.read_text().replace('engine = "codex"', 'engine = "agy"', 1))
        r = lane(lane_env, "start", "lane-5")
        assert r.returncode == 0 and "started lane-5 (agy/gemini-4-neon-medium)" in r.stdout, r.stdout + r.stderr
        life = _life(lane_env, "lane-5")
        assert life["engine"] == "agy" and life["model"] == "gemini-4-neon-medium"

        # Flip the map back to codex while armed, kill the writer, and trigger recovery tick:
        # recovery MUST keep the recorded (agy, gemini-4-neon-medium) pair.
        mp.write_text(mp.read_text().replace('engine = "agy"\nmodels =', 'engine = "codex"\nmodels =', 1))
        sess = life["writer"]["session"]
        subprocess.run(["tmux", "kill-session", "-t", f"={sess}"], env=lane_env["env"], check=False, timeout=15)
        r = lane(lane_env, "tick", "lane-5")
        assert r.returncode == 0, r.stdout + r.stderr
        recovered = _life(lane_env, "lane-5")
        assert recovered["engine"] == "agy" and recovered["model"] == "gemini-4-neon-medium"
        assert recovered["writer"]["session"] != sess
        # A start while already armed also preserves the recorded pair rather than failing or switching.
        r = lane(lane_env, "start", "lane-5")
        assert r.returncode == 0, r.stdout + r.stderr
        after_start = _life(lane_env, "lane-5")
        assert after_start["engine"] == "agy" and after_start["model"] == "gemini-4-neon-medium"
    finally:
        lane(lane_env, "stop", "lane-5")


def test_a_long_worker_prompt_still_starts_the_lane(lane_env, tmp_path):
    # tmux refuses a command past about 16 KiB, and the worker prompt is 12 KB: it must reach the writer through a
    # file, whole, never through the tmux command (2026-12-13: lanes 11 to 13 refused to start).
    ctx = lane_env
    marker = "PROMPT-END-MARKER"
    (ctx["primary"] / "docs/infrastructure/lane-prompts/worker.md").write_text("x" * 20000 + marker + "\n")
    try:
        r = lane(ctx, "start", "lane-1")
        assert r.returncode == 0, r.stdout + r.stderr
        deadline, got = time.monotonic() + 30, ""
        while time.monotonic() < deadline and marker not in got:
            got = "".join(p.read_text() for p in tmp_path.glob("agy-args.*"))
            time.sleep(0.2)
        assert marker in got and "--prompt-interactive=" + "x" * 100 in got
        assert "@@lane-prompt-" not in got
        sdir = lane_env["state"] / "impossible-os/lanes/sessions/lane-1"
        assert sdir.is_dir(), sdir
        assert not list(sdir.glob("prompt-*")), list(sdir.glob("prompt-*"))     # read once, then removed
    finally:
        lane(ctx, "stop", "lane-1")

