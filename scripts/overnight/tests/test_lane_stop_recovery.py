"""The lane stop's recovery owner, its deadlines and the claude main's runner: the regressions of the first
round of the crash-safe lane lifecycle's review, each failing on a45a9313a. Kept beside
test_lane_lifecycle.py, which shares its fixture and helpers, so neither file nears the runner's per-file
limit."""
# ruff: noqa: F811  (each test takes the imported lane_env fixture as its parameter, as pytest requires)
import contextlib
import fcntl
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

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_lane_lifecycle import (  # noqa: E402,F401  (lane_env is the pytest fixture these tests take)
    REPO, _hold, _life, _pending, _quiesce, _release, _stop_request_file, _tagged, _wait, lane, lane_env, run)


def _claude_main(ctx, script: str) -> Path:
    """Main configured for claude, with a fake scripts/run.sh running SCRIPT; returns its call log."""
    calls = ctx["state"].parent / "run-sh-calls.txt"
    (ctx["primary"] / "scripts/run.sh").write_text("#!/usr/bin/env bash\n" + f'echo "$*" >> "{calls}"\n' + script)
    toml = ctx["primary"] / ".conclave/lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.main]")
    b = text.index("engine", a)
    toml.write_text(text[:b] + text[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    return calls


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


def test_the_bounded_tmux_wrapper_keeps_the_runs_recorded_server(tmp_path):
    """P1: with a command deadline, run-common.sh's bounded tmux called the binary through `timeout`, which
    never sees the socket-aware function, so a stop asked the caller's server instead of the run's."""
    shim = tmp_path / "bin"
    shim.mkdir()
    log = tmp_path / "tmux-args"
    (shim / "tmux").write_text(f'#!/bin/sh\necho "$*" >> "{log}"\n')
    (shim / "tmux").chmod(0o755)
    script = (f'source "{REPO / "scripts/overnight/run-common.sh"}"; RUN_TMUX_SOCKET=/run/the-runs-server; '
              'tmux list-sessions')
    env = {**os.environ, "PATH": f"{shim}:{os.environ['PATH']}", "RUN_STOP_DEADLINE": str(int(time.time()) + 60)}
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    assert log.read_text().split() == ["-S", "/run/the-runs-server", "list-sessions"], log.read_text()


def test_a_claude_start_runs_within_the_deadline_and_carries_its_admission(lane_env):
    """P1: the claude start ran run.sh unbounded and without the generation it was admitted on."""
    ctx = lane_env
    seen = ctx["state"].parent / "run-sh-env"
    _claude_main(ctx, f'echo "$RUN_START_BEGAN $RUN_START_DEADLINE" > "{seen}"\nexit 0\n')
    assert lane(ctx, "stop", "lane-1").returncode == 0                 # the journal now has a generation
    gen = json.loads(_stop_request_file(ctx).read_text())["gen"]
    t0 = time.time()
    r = lane(ctx, "start", "orchestrator")
    assert r.returncode == 0, r.stderr
    began, deadline = seen.read_text().split()
    assert int(began) == gen and t0 < int(deadline) <= t0 + 3600, seen.read_text()


def test_the_runner_start_refuses_under_its_lock_after_a_later_stop(lane_env):
    """P1: a claude start suspended after admission could launch the runner after a later stop finished.
    run.sh now asks the journal under the runner lock."""
    ctx = lane_env
    (ctx["primary"] / "scripts/overnight").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / "scripts/overnight/run-common.sh", ctx["primary"] / "scripts/overnight/run-common.sh")
    assert lane(ctx, "stop", "orchestrator").returncode == 0           # main's latest stop: this generation
    gen = json.loads(_stop_request_file(ctx).read_text())["last"]["main"]
    for began, rc in ((gen - 1, 2), (gen, 0)):
        r = run(["bash", "-c", "source scripts/overnight/run-common.sh; run_check_stop_after_start"],
                {**ctx["env"], "RUN_START_BEGAN": str(began)}, ctx["primary"])
        assert r.returncode == rc, (began, r.returncode, r.stderr)
        if rc:
            assert "stays stopped" in r.stderr, r.stderr


def test_a_killed_caller_leaves_no_runner_holding_the_lock(lane_env):
    """P1: run.sh ran in its own session with only the Python caller's wait to end it; a caller killed while
    run.sh waited on a hung query left it running, holding the runner lock. coreutils timeout now leads
    its group and ends it on its own."""
    ctx = lane_env
    pidfile = ctx["state"].parent / "run-sh-pid"
    _claude_main(ctx, f'echo $$ > "{pidfile}"\nexec sleep 300\n')
    probe = (f"import sys; sys.path.insert(0, {str(ctx['primary'] / 'scripts')!r}); import lanes; "
             "lanes._set_deadline(3); sys.exit(lanes._run_runner('stop'))")
    caller = subprocess.Popen([sys.executable, "-c", probe], env=ctx["env"], cwd=ctx["primary"], start_new_session=True)
    try:
        assert _wait(pidfile.exists, 10)
        time.sleep(0.3)
        pid = int(pidfile.read_text())
        os.killpg(caller.pid, signal.SIGKILL)                          # the caller, not run.sh's group
        caller.wait(timeout=10)
        assert Path(f"/proc/{pid}").exists()                           # still running once its caller died
        assert _wait(lambda: not Path(f"/proc/{pid}").exists() or
                     Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[0] == "Z", 15)
    finally:
        with contextlib.suppress(ProcessLookupError, ValueError, FileNotFoundError):
            os.kill(int(pidfile.read_text()), signal.SIGKILL)


def test_main_stays_pending_until_its_runner_stop_succeeds(lane_env):
    """P2: with four-lane state on main, whichever command reconciled main next finished its teardown and
    dropped its request, so a stop killed before its runner stop left main acknowledged with the runner
    live. Only the path that also stops the runner settles main now."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0          # an agy main, before the map changed
    _quiesce(ctx)
    calls = _claude_main(ctx, "exit 0\n")
    lane(ctx, "stop", "orchestrator", LANE_LIFE_FAULT="stop:writer-gone:SIGKILL")   # inside main's teardown
    assert "main" in _pending(ctx)
    lane(ctx, "status", "orchestrator")                               # finishes the four-lane teardown
    assert _wait(lambda: not _pending(ctx), 60), _pending(ctx)
    assert calls.exists() and calls.read_text().split().count("stop") >= 1   # never settled without it
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}


def test_a_runner_stop_never_settles_a_failed_four_lane_stop(lane_env):
    """P2: a four-lane teardown of main that timed out on its lane lock, followed by a runner stop that
    succeeded, took main out of the journal; the finisher then found nothing to do."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _quiesce(ctx)
    _claude_main(ctx, "exit 0\n")
    holder = _hold(ctx["state"] / "impossible-os/lanes/locks/main.lock")
    try:
        r = lane(ctx, "stop", "orchestrator", LANE_COMMAND_SECS="5")
        assert r.returncode == 2, (r.returncode, r.stderr)
        assert "main" in _pending(ctx)
    finally:
        _release(holder)
    assert _wait(lambda: "main" not in _pending(ctx) and _tagged(ctx, "main") == {"writer": [], "heartbeat": []}, 60)


def test_the_finisher_retries_a_runner_stop_on_another_clones_bus(lane_env, tmp_path):
    """P2: on another clone's bus the finisher raised at the bus check and never reached the runner stop,
    and `stop all` left the worker requests pending with no finisher."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    run([sys.executable, str(clone_b / "scripts/lane_bus.py"), "--repo-root", str(clone_b), "beat", "main",
         "--pid", str(os.getpid()), "--task", "b"], ctx["env"], clone_b, check=True)       # B owns the bus
    calls = _claude_main(ctx, '[ -e "$0.ok" ] || { touch "$0.ok"; exit 1; }\nexit 0\n')   # the first stop fails
    r = lane(ctx, "stop", "all")
    assert r.returncode == 2, (r.returncode, r.stderr)
    assert _pending(ctx) <= {"main"}, _pending(ctx)                   # the workers were confirmed empty
    assert _wait(lambda: not _pending(ctx), 60), _pending(ctx)
    logs = ctx["state"] / "impossible-os/lanes/sessions"
    assert calls.read_text().split().count("stop") == 2, (calls.read_text(), [(str(f), f.read_text()[-1500:]) for f in logs.glob("*/*.log")])


def test_a_stop_killed_after_its_heartbeat_went_is_finished_without_another_command(lane_env):
    """P2: a stop killed after it removed the heartbeat (and before it cleared claims and the journal) left
    no process to finish it; a finisher now exists before anything is torn down."""
    ctx = lane_env
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _quiesce(ctx)
    lane(ctx, "stop", "orchestrator", LANE_LIFE_FAULT="stop:heartbeat-gone:SIGKILL")
    assert "main" in _pending(ctx)
    logs = ctx["state"] / "impossible-os/lanes/sessions/main"
    def holders():
        out = []
        for d in Path("/proc").glob("[0-9]*"):
            with contextlib.suppress(OSError):
                for fd in (d / "fd").iterdir():
                    with contextlib.suppress(OSError):
                        if "stop-active" in os.readlink(fd):
                            out.append((d.name, (d / "cmdline").read_bytes().replace(b"\0", b" ")[:200]))
        return out
    assert _wait(lambda: not _pending(ctx), 60), (_pending(ctx), holders(), [(f.name, f.read_text()[-2000:]) for f in logs.glob("*.log")])
    assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}
    assert not _life(ctx, "main").get("stopping")


def test_a_lifecycle_helper_takes_only_the_time_left(lane_env):
    """P2: git, the bus and the phase guard each had a timeout of their own (up to an hour), and a
    TimeoutExpired escaped the stop loop."""
    ctx = lane_env
    mod = _module(ctx, "lanes_r1_bounded")
    mod._set_deadline(1.0)
    t0 = time.monotonic()
    with pytest.raises(mod.LifeError) as exc:
        mod._run_bounded(["sleep", "30"], 3600, "a hung helper")
    assert exc.value.code == 2 and time.monotonic() - t0 < 3, time.monotonic() - t0
    text = (ctx["primary"] / "scripts/lanes.py").read_text()
    body = text[text.index("# --- processes"):text.index("def lane_main(")]
    assert "subprocess.run(" not in body.replace(
        "return subprocess.run(cmd, capture_output=True, text=True, timeout=budget)", ""), \
        "a lifecycle subprocess with its own timeout"


@pytest.mark.parametrize("reply", [(125, "timed out"), (1, "permission denied"), (1, "server exited unexpectedly")])
def test_an_unanswered_tmux_is_never_an_empty_inventory(lane_env, reply):
    """P2: on the caller's own server every failed listing counted as "no sessions", so teardown could clear
    a lane whose session still existed. Only tmux's own "not there" counts as absence."""
    ctx = lane_env
    mod = _module(ctx, "lanes_r1_tmux")
    rc, err = reply
    mod._tmux = lambda socket, *args, timeout=10.0: subprocess.CompletedProcess(["tmux"], rc, "", err)
    assert mod.lane_sessions("main", set(), fresh=True) is None
    assert mod.kill_session("", "impossible-os-orchestrator-20261130000000-abcd") is False
    assert mod.pane_pids("", "impossible-os-orchestrator-20261130000000-abcd") is None
    mod._tmux = lambda socket, *args, timeout=10.0: subprocess.CompletedProcess(["tmux"], 1, "", "no server running on x")
    assert mod.lane_sessions("main", set(), fresh=True) == []


def test_the_term_markers_survive_the_record_schema(lane_env):
    """P2: writer_term_sent and heartbeat_term_sent were dropped as malformed, so a retry repeated TERM's
    grace period instead of going straight to KILL."""
    mod = _module(lane_env, "lanes_r1_schema")
    life, malformed = mod._valid_life({"stopping": True, "writer_term_sent": True, "heartbeat_term_sent": True})
    assert life == {"stopping": True, "writer_term_sent": True, "heartbeat_term_sent": True} and not malformed


def test_a_finisher_gives_up_on_time_while_the_journal_lock_is_held(lane_env):
    """P2: the finisher checked its lifetime only inside the journal lock, so a suspended holder kept it
    alive, holding its flock, indefinitely."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    holder = _hold(ctx["state"] / "impossible-os/lanes/locks/stop-request.lock")
    try:
        t0 = time.monotonic()
        r = run([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                {**ctx["env"], "LANE_FINISH_SECS": "3"}, ctx["primary"], timeout=60)
        assert r.returncode == 1 and time.monotonic() - t0 < 20, (r.returncode, time.monotonic() - t0)
    finally:
        _release(holder)
    key = hashlib.sha256(str(ctx["primary"].resolve()).encode()).hexdigest()[:16]
    lock = ctx["state"] / f"impossible-os/lanes/locks/lane-1.finisher-{key}.lock"
    fd = os.open(lock, os.O_RDWR)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)                 # released: a successor can start
    finally:
        os.close(fd)


def test_finisher_locks_are_per_repository(lane_env):
    """P2: the finisher's flock was keyed by lane only, so a finisher for one clone stood in for another's."""
    mod = _module(lane_env, "lanes_r1_key")
    key = hashlib.sha256(str(mod.LIFE_ROOT).encode()).hexdigest()[:16]
    assert mod._finisher_lock_path("main").name == f"main.finisher-{key}.lock"


def test_a_lane_lock_timeout_keeps_the_timeout_status(lane_env):
    """P2: a stop that ran out of time on a lane lock exited 1, while one that ran out on the bus lock
    exited 2."""
    ctx = lane_env
    holder = _hold(ctx["state"] / "impossible-os/lanes/locks/lane-1.lock")
    try:
        r = lane(ctx, "stop", "lane-1", LANE_COMMAND_SECS="3")
        assert r.returncode == 2, (r.returncode, r.stderr)
    finally:
        _release(holder)


def test_the_kill_wait_never_outlasts_the_deadline(lane_env):
    """P2: the KILL wait was at least one second, computed before TERM ran, so a process still visible
    after KILL held the lane lock past the command's deadline."""
    mod = _module(lane_env, "lanes_r1_kill")
    mod.proc_state = lambda pid, start: mod.ALIVE                     # never seen to die
    mod.os = type("os_stub", (), {"kill": staticmethod(lambda pid, sig: None)})
    mod._set_deadline(0.6)
    t0 = time.monotonic()
    mod._stop_batch([{"pid": 1, "start": "0"}], wait=30.0)
    assert time.monotonic() - t0 < 0.9, time.monotonic() - t0


# --- round 2 -------------------------------------------------------------------------------------------
def test_a_descendant_that_ignores_term_never_keeps_the_runner_lock(lane_env):
    """P1: coreutils timeout sends no KILL once its own child has died, so a run.sh helper that ignored TERM
    and inherited the runner lock kept it after the deadline. The watchdog now ends the whole group."""
    ctx = lane_env
    lock = ctx["state"].parent / "runner.lock"
    pidfile = ctx["state"].parent / "helper-pid"
    _claude_main(ctx, f'exec 9>"{lock}"; flock 9\n(trap "" TERM; exec sleep 300) &\necho $! > "{pidfile}"\nwait\n')
    probe = (f"import sys; sys.path.insert(0, {str(ctx['primary'] / 'scripts')!r}); import lanes; "
             "lanes._set_deadline(3); sys.exit(lanes._run_runner('stop'))")
    caller = subprocess.Popen([sys.executable, "-c", probe], env=ctx["env"], cwd=ctx["primary"], start_new_session=True)
    try:
        assert _wait(pidfile.exists, 10)
        os.killpg(caller.pid, signal.SIGKILL)                          # the caller dies too
        caller.wait(timeout=10)
        free = lambda: subprocess.run(["flock", "-n", str(lock), "true"], timeout=5).returncode == 0  # noqa: E731
        assert _wait(free, 15), "the runner lock is still held after the deadline"
    finally:
        with contextlib.suppress(ProcessLookupError, ValueError, FileNotFoundError):
            os.kill(int(pidfile.read_text()), signal.SIGKILL)


def _shell_tmux(tmp_path, reply: str) -> dict:
    """An environment whose tmux answers every call with REPLY on stderr and status 1 (logged)."""
    shim = tmp_path / "shim"
    shim.mkdir(exist_ok=True)
    (shim / "tmux").write_text(f'#!/bin/sh\necho "$*" >> "{tmp_path / "tmux-calls"}"\necho "{reply}" >&2\nexit 1\n')
    (shim / "tmux").chmod(0o755)
    return {**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"}


@pytest.mark.parametrize("reply, state", [("can't find session: x", 1), ("no server running on /tmp/x", 1),
                                          ("error connecting to /tmp/x (No such file or directory)", 1),
                                          ("error connecting to /tmp/x (Permission denied)", 2),
                                          ("REFUSED: tmux did not answer within the lane command's deadline", 2)])
def test_the_shell_tells_absent_from_cannot_tell(tmp_path, reply, state):
    """P1: run.sh read any failed has-session as "absent", so a denied socket passed the ownership check and
    the final check, removing the identity while the runner lived."""
    env = _shell_tmux(tmp_path, reply)
    script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_session_state =x; echo "rc=$?"; run_verify_session_owner =x; echo "own=$?"'
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert f"rc={state}" in r.stdout and f"own={0 if state == 1 else 1}" in r.stdout, (r.stdout, r.stderr)


def test_a_stop_that_cannot_ask_tmux_keeps_the_identity_and_kills_nothing(tmp_path):
    """P1: with the socket refused throughout, run.sh stop removed the identity and reported success."""
    repo = tmp_path / "repo"
    for rel in ("scripts/run.sh", "scripts/overnight/run-common.sh"):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, repo / rel)
    subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30)
    ident = repo / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    ident.write_text("/tmp/the-runs-socket\nimpossible-os-run\nimpossible-os-heartbeat\n")
    env = {**_shell_tmux(tmp_path, "error connecting to /tmp/the-runs-socket (Permission denied)"),
           "RUN_MAIN_LOCK": str(tmp_path / "main.lock")}
    r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=repo, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode != 0 and ident.exists(), (r.returncode, r.stdout, r.stderr)
    assert "kill-session" not in (tmp_path / "tmux-calls").read_text()


def test_the_start_deadline_never_reaches_what_the_start_launches(tmp_path):
    """P2: RUN_START_DEADLINE stayed exported, so a tmux server the start created (it copies its client's
    environment) handed it to the heartbeat, whose every tmux call then refused once it passed."""
    script = (f'source "{REPO / "scripts/overnight/run-common.sh"}"; echo "gen=$RUN_ADMITTED_GEN"; '
              'env | grep -c "^RUN_START_\\|^RUN_STOP_DEADLINE" || true')
    env = {**os.environ, "RUN_START_DEADLINE": str(int(time.time()) + 60), "RUN_START_BEGAN": "7",
           "RUN_STOP_DEADLINE": str(int(time.time()) + 60)}
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert r.stdout.split() == ["gen=7", "0"], (r.stdout, r.stderr)


def test_a_runner_lock_timed_out_by_the_deadline_has_the_timeout_status(tmp_path):
    """P2: a runner-lock wait that ran out of the lane command's deadline exited 1, read as a refusal."""
    lock = tmp_path / "main.lock"
    holder = _hold(lock)
    try:
        script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_acquire_main_lock; echo "rc=$?"'
        env = {**os.environ, "RUN_MAIN_LOCK": str(lock), "RUN_STOP_DEADLINE": str(int(time.time()) + 2)}
        r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
        assert "rc=124" in r.stdout, (r.stdout, r.stderr)
    finally:
        _release(holder)


def test_a_claude_stop_killed_at_publication_is_finished_unattended(lane_env):
    """P2: a stop killed right after it published its request, before any finisher started, left a claude
    main's runner running with nothing to finish the stop. Finishers now start before publication."""
    ctx = lane_env
    calls = _claude_main(ctx, "exit 0\n")
    lane(ctx, "stop", "orchestrator", LANE_LIFE_FAULT="stop:requested:SIGKILL")
    assert _wait(lambda: not _pending(ctx) and calls.exists() and "stop" in calls.read_text(), 60), _pending(ctx)


def test_a_term_resistant_runner_start_ends_on_time_with_the_timeout_status(lane_env):
    """P2: the watchdog rounded the budget up and added five seconds, the caller waited budget + 6, and a
    forced kill (-9) was mapped to exit 1."""
    ctx = lane_env
    _claude_main(ctx, 'trap "" TERM\nsleep 300 & wait $!\nsleep 300\n')
    t0 = time.monotonic()
    r = lane(ctx, "start", "orchestrator", LANE_COMMAND_SECS="4")
    took = time.monotonic() - t0
    assert r.returncode == 2 and took < 7, (r.returncode, took, r.stderr)


def test_stop_admission_gives_stalled_git_only_the_time_left(lane_env, tmp_path):
    """P2: the checkout-role lookup spent git's own ten seconds and swallowed a stall as "not a worker"."""
    ctx = lane_env
    shim = tmp_path / "gitshim"
    shim.mkdir()
    real = shutil.which("git")
    (shim / "git").write_text(f'#!/bin/sh\ncase "$*" in *--show-toplevel*) sleep 30 ;; esac\nexec "{real}" "$@"\n')
    (shim / "git").chmod(0o755)
    env = {**ctx["env"], "PATH": f"{shim}:{ctx['env']['PATH']}", "LANE_COMMAND_SECS": "2"}
    t0 = time.monotonic()
    r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"], env, ctx["primary"])
    took = time.monotonic() - t0
    assert r.returncode == 2 and took < 6 and "cannot tell" in r.stderr, (r.returncode, took, r.stderr)
    assert not _pending(ctx)                                          # refused before anything was published


# --- round 3 -------------------------------------------------------------------------------------------
@pytest.mark.parametrize("reply", ["error connecting to /tmp/no server running/s (Permission denied)",
                                   "error connecting to /tmp/x (No such file or directory) (Permission denied)",
                                   "can't find session: x\nsomething else"])
def test_a_tmux_phrase_inside_another_reply_is_not_absence(tmp_path, lane_env, reply):
    """P1: the absence phrases matched anywhere in stderr, so a denied socket whose path held one read as
    "no server" in both the shell probe and the lane tool."""
    env = _shell_tmux(tmp_path, reply.replace("\n", "\\n"))
    if "\n" in reply:                                 # a two-line reply: written by printf
        shim = tmp_path / "shim" / "tmux"
        shim.write_text(f'#!/bin/sh\nprintf "%s\\n" "can\'t find session: x" "something else" >&2\nexit 1\n')
    script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_session_state =x; echo "rc=$?"'
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert "rc=2" in r.stdout, (r.stdout, r.stderr)
    mod = _module(lane_env, "lanes_r3_absent")
    assert not mod._absent(subprocess.CompletedProcess(["tmux"], 1, "", reply))


def test_a_stop_through_a_denied_socket_named_like_absence_keeps_the_identity(tmp_path):
    """P1: the same, end to end: run.sh stop must neither kill nor remove the identity."""
    repo = tmp_path / "repo"
    for rel in ("scripts/run.sh", "scripts/overnight/run-common.sh"):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, repo / rel)
    subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30)
    ident = repo / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    ident.write_text("/tmp/no server running/s\nimpossible-os-run\nimpossible-os-heartbeat\n")
    env = {**_shell_tmux(tmp_path, "error connecting to /tmp/no server running/s (Permission denied)"),
           "RUN_MAIN_LOCK": str(tmp_path / "main.lock")}
    r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=repo, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode != 0 and ident.exists(), (r.returncode, r.stdout, r.stderr)
    assert "kill-session" not in (tmp_path / "tmux-calls").read_text()


def test_a_runner_call_without_room_for_both_signals_is_never_launched(lane_env):
    """P1: with under 20 ms left the grace formatted as 0.00, which timeout reads as "no KILL"."""
    ctx = lane_env
    marker = ctx["state"].parent / "launched"
    _claude_main(ctx, f'touch "{marker}"\nexit 0\n')
    mod = _module(ctx, "lanes_r3_min")
    mod.LIFE_ROOT = ctx["primary"]
    mod._set_deadline(0.2)
    assert mod._run_runner("stop") == 124 and not marker.exists()


def test_a_short_budget_still_kills_a_term_resistant_runner(lane_env):
    """P1: the same boundary, end to end: the lock is free again after the deadline."""
    ctx = lane_env
    lock = ctx["state"].parent / "runner.lock"
    _claude_main(ctx, f'exec 9>"{lock}"; flock 9\ntrap "" TERM\nsleep 300 & wait $!\nsleep 300\n')
    probe = (f"import sys; sys.path.insert(0, {str(ctx['primary'] / 'scripts')!r}); import lanes; "
             "lanes._set_deadline(0.6); sys.exit(lanes._run_runner('stop'))")
    r = run([sys.executable, "-c", probe], ctx["env"], ctx["primary"], timeout=60)
    assert r.returncode == 124, (r.returncode, r.stderr)
    free = lambda: subprocess.run(["flock", "-n", str(lock), "true"], timeout=5).returncode == 0  # noqa: E731
    assert _wait(free, 10), "the runner lock is still held"


def test_finisher_selection_and_publication_are_one_journal_transaction(lane_env):
    """P2: a stop chose its finishers, released the journal lock, then published; a finisher that was alive
    at the check could retire in between, leaving the published stop with no recovery owner."""
    mod = _module(lane_env, "lanes_r3_txn")
    held, seen = [False], []

    @contextlib.contextmanager
    def journal_lock():
        held[0] = True
        try:
            yield
        finally:
            held[0] = False
    mod._journal_lock = journal_lock
    mod._caller_refuses = mod._check_settings = mod._hold_stop_active = lambda *a: None
    mod._ensure_finisher_locked = lambda lane: seen.append(("ensure", lane, held[0]))
    mod._stop_request_write = lambda add=(), drop="", upto=0: seen.append(("publish", add, held[0])) or 1

    class Published(Exception):
        pass

    def step(name):
        if name == "stop:requested":
            raise Published
    mod._step = step
    with pytest.raises(Published):
        mod.life_stop("all")
    assert [k for k, *_ in seen] == ["ensure"] * 4 + ["publish"] and all(h for *_, h in seen), seen

    def cannot_start(lane):
        raise OSError("no such interpreter")
    seen.clear()
    mod._ensure_finisher_locked = cannot_start
    with pytest.raises(mod.LifeError):
        mod.life_stop("lane-1")
    assert not seen                                   # nothing was published


def test_stop_admission_refuses_git_that_fails_rather_than_stalls(lane_env, tmp_path):
    """P2: git exiting with an error (an unreadable .git pointer) read as "not a checkout", so a worker
    worktree's stop was admitted with no checkout role."""
    ctx = lane_env
    shim = tmp_path / "gitshim"
    shim.mkdir()
    real = shutil.which("git")
    (shim / "git").write_text(f'#!/bin/sh\ncase "$*" in *--show-toplevel*) echo "fatal: unable to read gitfile" >&2; '
                              f'exit 128 ;; esac\nexec "{real}" "$@"\n')
    (shim / "git").chmod(0o755)
    env = {**ctx["env"], "PATH": f"{shim}:{ctx['env']['PATH']}"}
    r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"], env, ctx["primary"])
    assert r.returncode == 2 and "cannot tell" in r.stderr, (r.returncode, r.stderr)
    assert not _pending(ctx)
    outside = tmp_path / "not-a-repo"
    outside.mkdir()
    r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], outside)
    assert r.returncode == 0, r.stderr                                # git's own "not a repository" passes


# --- round 4 -------------------------------------------------------------------------------------------
def test_a_stop_published_to_an_expiring_finisher_gets_a_window_of_its_own(lane_env):
    """P2: a stop that found a finisher alive in its last backoff chose it as the owner, and the finisher
    then expired without looking at the newer publication."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    holder = _hold(ctx["state"] / "impossible-os/lanes/locks/lane-1.lock")   # every attempt fails for now
    finisher = subprocess.Popen([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                                env={**ctx["env"], "LANE_FINISH_SECS": "4"}, cwd=ctx["primary"], start_new_session=True)
    try:
        time.sleep(2)                                 # a second stop publishes while the finisher lives
        path.write_text(json.dumps({"at": {"lane-1": 2}, "last": {"lane-1": 2}, "gen": 2, "root": str(ctx["primary"])}))
        time.sleep(3)                                 # past the first window's end
        _release(holder)
        holder = None
        assert _wait(lambda: not _pending(ctx), 30), _pending(ctx)
    finally:
        if holder:
            _release(holder)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(finisher.pid, signal.SIGKILL)
        finisher.wait(timeout=10)


def test_the_session_sweep_survives_a_process_name_that_is_not_utf8(lane_env, tmp_path):
    """P2: the fallback sweep decoded every stat as text, so one unrelated non-UTF-8 name aborted it before
    it reached the runner."""
    mod = _module(lane_env, "lanes_r4_sweep")
    target = subprocess.Popen(["sleep", "60"], start_new_session=True)
    try:
        fake = tmp_path / "proc"
        (fake / "1").mkdir(parents=True)
        (fake / "1" / "stat").write_bytes(b"1 (\xff\xfe) S 0 1 1 0 -1\n")    # another session, a bad name
        (fake / str(target.pid)).symlink_to(Path(f"/proc/{target.pid}"))
        mod._proc_root = lambda: fake
        mod._kill_session(target.pid)
        assert target.wait(timeout=5) is not None
    finally:
        with contextlib.suppress(ProcessLookupError):
            target.kill()


@pytest.mark.skipif(not Path("/dev/shm").is_dir(), reason="needs a second filesystem at /dev/shm")
def test_a_stop_from_outside_any_checkout_on_another_filesystem_is_admitted(lane_env):
    """P2: git's filesystem-boundary form of "not a git repository" was refused as cannot tell."""
    ctx = lane_env
    outside = Path(f"/dev/shm/lane-admission-{os.getpid()}")
    outside.mkdir(exist_ok=True)
    try:
        r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], outside)
        assert r.returncode == 0, r.stderr
    finally:
        outside.rmdir()


def test_a_worker_checked_out_before_the_map_existed_cannot_stop_lanes(lane_env):
    """P2: a configured worker at a revision without the map had no map of its own, so its stop was
    admitted with no checkout role. It is classified by the primary's map now."""
    ctx = lane_env
    primary = ctx["primary"]
    tree = run(["git", "-C", str(primary), "mktree"], ctx["env"], primary, check=True).stdout.strip()   # empty tree
    old = run(["git", "-C", str(primary), "-c", "user.email=t@example.com", "-c", "user.name=T", "commit-tree",
               tree, "-m", "before the map"], ctx["env"], primary, check=True).stdout.strip()
    wt = primary.parent / "impossible-os-lane-1"
    if wt.exists():
        run(["git", "-C", str(primary), "worktree", "remove", "--force", str(wt)], ctx["env"], primary)
    run(["git", "-C", str(primary), "worktree", "add", "-q", "--detach", str(wt), old], ctx["env"], primary, check=True)
    r = run(["bash", str(primary / "scripts/lane.sh"), "stop", "all"], ctx["env"], wt)
    assert r.returncode != 0 and "worker checkout cannot stop lanes" in r.stderr, (r.returncode, r.stderr)
    assert not _pending(ctx)


# --- round 5 -------------------------------------------------------------------------------------------
def test_a_publisher_holding_the_journal_across_expiry_keeps_its_finisher(lane_env):
    """P2: at expiry the finisher tried the journal lock with its deadline already spent, so a publisher that
    held it (having chosen this finisher) made it exit without seeing the new stop."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    locks = ctx["state"] / "impossible-os/lanes/locks"
    lane_lock = _hold(locks / "lane-1.lock")
    journal = _hold(locks / "stop-request.lock")       # the publisher, choosing this finisher
    finisher = subprocess.Popen([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                                env={**ctx["env"], "LANE_FINISH_SECS": "3"}, cwd=ctx["primary"], start_new_session=True)
    try:
        time.sleep(5)                                  # across the finisher's expiry
        path.write_text(json.dumps({"at": {"lane-1": 2}, "last": {"lane-1": 2}, "gen": 2, "root": str(ctx["primary"])}))
        _release(journal)                              # published; the publisher dies
        journal = None
        _release(lane_lock)
        lane_lock = None
        assert _wait(lambda: not _pending(ctx), 40), _pending(ctx)
    finally:
        for h in (journal, lane_lock):
            if h:
                _release(h)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(finisher.pid, signal.SIGKILL)
        finisher.wait(timeout=10)


def test_a_worker_set_up_at_an_uncommitted_path_cannot_stop_lanes(lane_env):
    """P2: admission read only the committed map, while the launcher and setup-worktrees use the working
    one, so a worker set up at an edited, uncommitted path was admitted."""
    ctx = lane_env
    primary = ctx["primary"]
    toml = primary / ".conclave/lanes.toml"
    toml.write_text(toml.read_text().replace('worktree = "../impossible-os-lane-1"', 'worktree = "../moved-lane-1"', 1))
    wt = primary.parent / "moved-lane-1"
    run(["git", "-C", str(primary), "worktree", "add", "-q", "--detach", str(wt), "HEAD"], ctx["env"], primary, check=True)
    r = run(["bash", str(primary / "scripts/lane.sh"), "stop", "all"], ctx["env"], wt)
    assert r.returncode != 0 and "worker checkout cannot stop lanes" in r.stderr, (r.returncode, r.stderr)
    assert not _pending(ctx)


def test_a_stop_from_a_checkout_with_a_non_utf8_git_directory_is_admitted(lane_env, tmp_path):
    """P2: the common-directory probe decoded git's output as text, so a git directory whose name is not
    UTF-8 crashed admission before the stop was published."""
    ctx = lane_env
    other = Path(os.fsdecode(bytes(tmp_path) + b"/other-\xff"))
    subprocess.run(["git", "init", "-q", str(other)], check=True, timeout=30)
    r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "lane-1"], ctx["env"], other)
    assert r.returncode == 0 and "Traceback" not in r.stderr, (r.returncode, r.stderr)


# --- round 6 -------------------------------------------------------------------------------------------
def test_a_publisher_stalled_past_the_expiry_wait_keeps_its_finisher(lane_env):
    """P2: a publisher that chose the live finisher and stalled (holding the journal) past the finisher's
    expiry wait, then was killed, left its stop with no owner. The finisher now waits while a stop runs."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    locks = ctx["state"] / "impossible-os/lanes/locks"
    key = hashlib.sha256(str(ctx["primary"].resolve()).encode()).hexdigest()[:16]
    lane_lock = _hold(locks / "lane-1.lock")
    journal = _hold(locks / "stop-request.lock")
    finisher = subprocess.Popen([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                                env={**ctx["env"], "LANE_FINISH_SECS": "2"}, cwd=ctx["primary"], start_new_session=True)
    time.sleep(0.5)                                    # the publisher starts after the finisher (a later stop)
    publisher = subprocess.Popen(["flock", "-s", str(locks / f"stop-active-{key}.lock"), "sleep", "120"],
                                 start_new_session=True)
    try:
        time.sleep(7)                                  # past the lifetime and the expiry wait
        path.write_text(json.dumps({"at": {"lane-1": 2}, "last": {"lane-1": 2}, "gen": 2, "root": str(ctx["primary"])}))
        for h in (publisher, journal, lane_lock):      # the publisher is killed; its locks go with it
            _release(h)
        publisher = journal = lane_lock = None
        assert _wait(lambda: not _pending(ctx), 40), _pending(ctx)
    finally:
        for h in (publisher, journal, lane_lock):
            if h:
                _release(h)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(finisher.pid, signal.SIGKILL)
        finisher.wait(timeout=10)


def test_another_clones_worker_cannot_stop_this_clones_lanes(lane_env, tmp_path):
    """P2: a worker set up at a path only clone B's working map names still holds B's old map, so admission
    to clone A, which read only the worker's own maps, let it publish stop all."""
    ctx = lane_env
    clone_b = tmp_path / "clone-b"
    subprocess.run(["git", "clone", "-q", str(ctx["primary"]), str(clone_b)], check=True, timeout=60)
    toml = clone_b / ".conclave/lanes.toml"
    toml.write_text(toml.read_text().replace('worktree = "../impossible-os-lane-1"', 'worktree = "../b-moved-lane-1"', 1))
    wt = tmp_path / "b-moved-lane-1"
    run(["git", "-C", str(clone_b), "worktree", "add", "-q", "--detach", str(wt), "HEAD"], ctx["env"], clone_b, check=True)
    r = run(["bash", str(ctx["primary"] / "scripts/lane.sh"), "stop", "all"], ctx["env"], wt)
    assert r.returncode != 0 and "worker checkout cannot stop lanes" in r.stderr, (r.returncode, r.stderr)
    assert not _pending(ctx)


# --- round 7 -------------------------------------------------------------------------------------------
def _finisher_holds(ctx, lane: str) -> bool:
    key = hashlib.sha256(str(ctx["primary"].resolve()).encode()).hexdigest()[:16]
    lock = ctx["state"] / f"impossible-os/lanes/locks/{lane}.finisher-{key}.lock"
    return lock.exists() and subprocess.run(["flock", "-n", str(lock), "true"], timeout=5).returncode != 0


def test_a_publisher_that_dies_between_the_finishers_checks_keeps_its_owner(lane_env):
    """P2: an expiring finisher found the journal held, then found no stop running and gave up without
    reading the journal again, so a publisher that published and died in between had no owner. The
    journal is now read under the stop lock held exclusively. Synchronized on the finisher holding its
    lock (it has read generation 1) and on it either renewing or exiting while the journal is still held."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    locks = ctx["state"] / "impossible-os/lanes/locks"
    key = hashlib.sha256(str(ctx["primary"].resolve()).encode()).hexdigest()[:16]
    log = ctx["state"] / "impossible-os/lanes/sessions/lane-1/heartbeat.log"
    lane_lock = _hold(locks / "lane-1.lock")
    journal = _hold(locks / "stop-request.lock")       # held by something that is not a stop
    publisher = subprocess.Popen(["flock", "-s", str(locks / f"stop-active-{key}.lock"), "sleep", "120"],
                                 start_new_session=True)
    trace = ctx["state"].parent / "finisher-trace"
    finisher = subprocess.Popen([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                                env={**ctx["env"], "LANE_FINISH_SECS": "3", "LANE_LIFE_TRACE": str(trace)},
                                cwd=ctx["primary"], start_new_session=True)
    try:
        # It has read generation 1 (the step right after that read), so publishing now is a newer stop.
        assert _wait(lambda: trace.exists() and "finish:window" in trace.read_text().split(), 15)
        path.write_text(json.dumps({"at": {"lane-1": 2}, "last": {"lane-1": 2}, "gen": 2, "root": str(ctx["primary"])}))
        _release(publisher)                            # published, then died, before the finisher expires
        publisher = None
        renewed = lambda: log.exists() and "renewed" in log.read_text()   # noqa: E731
        assert _wait(lambda: renewed() or not _finisher_holds(ctx, "lane-1"), 30)
        assert renewed(), "the finisher gave up with a newer stop pending"
        for h in (journal, lane_lock):
            _release(h)
        journal = lane_lock = None
        assert _wait(lambda: not _pending(ctx), 30), _pending(ctx)
    finally:
        for h in (publisher, journal, lane_lock):
            if h:
                _release(h)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(finisher.pid, signal.SIGKILL)
        finisher.wait(timeout=10)


def test_an_unwritable_log_never_breaks_a_finishers_exit(lane_env):
    """P2: a log write that raised left the finisher's exit to its outer handler, which let stops in again
    before the finisher's ownership was released. Logging is best effort, and the exit is orderly."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    (ctx["state"] / "impossible-os/lanes/sessions/lane-1/heartbeat.log").mkdir(parents=True)   # cannot be written
    holder = _hold(ctx["state"] / "impossible-os/lanes/locks/stop-request.lock")
    try:
        r = run([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                {**ctx["env"], "LANE_FINISH_SECS": "2"}, ctx["primary"], timeout=60)
        assert r.returncode == 1 and "Traceback" not in r.stderr, (r.returncode, r.stderr[-800:])
        assert not _finisher_holds(ctx, "lane-1")
    finally:
        _release(holder)


# --- round 9 -------------------------------------------------------------------------------------------
def test_a_journal_that_cannot_be_read_at_expiry_is_not_nothing_newer(lane_env):
    """P2: a failed journal read at expiry counted as generation 0, so the finisher retired as the only
    owner of a newer stop. It now gives up only on a journal it has read."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    locks = ctx["state"] / "impossible-os/lanes/locks"
    log = ctx["state"] / "impossible-os/lanes/sessions/lane-1/heartbeat.log"
    lane_lock = _hold(locks / "lane-1.lock")
    journal = _hold(locks / "stop-request.lock")       # held by something that is not a stop
    trace = ctx["state"].parent / "finisher-trace"
    finisher = subprocess.Popen([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                                env={**ctx["env"], "LANE_FINISH_SECS": "2", "LANE_LIFE_TRACE": str(trace)},
                                cwd=ctx["primary"], start_new_session=True)
    try:
        assert _wait(lambda: trace.exists() and "finish:window" in trace.read_text().split(), 15)
        path.write_text(json.dumps({"at": {"lane-1": 2}, "last": {"lane-1": 2}, "gen": 2, "root": str(ctx["primary"])}))
        path.chmod(0)                                   # the read fails for now
        assert _wait(lambda: log.exists() and "could not read the stop journal" in log.read_text(), 20), \
            (log.read_text() if log.exists() else "")
        assert _finisher_holds(ctx, "lane-1")          # it kept its ownership
        path.chmod(0o644)
        assert _wait(lambda: "renewed" in log.read_text(), 20), log.read_text()
        for h in (journal, lane_lock):
            _release(h)
        journal = lane_lock = None
        assert _wait(lambda: not _pending(ctx), 30), _pending(ctx)
    finally:
        with contextlib.suppress(OSError):
            path.chmod(0o644)
        for h in (journal, lane_lock):
            if h:
                _release(h)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(finisher.pid, signal.SIGKILL)
        finisher.wait(timeout=10)


# --- round 10 ------------------------------------------------------------------------------------------
def test_a_finisher_retiring_on_an_unreadable_journal_frees_ownership_before_stops_return(lane_env):
    """P2: after its extra lifetime the finisher let stops in again, then logged, and released its ownership
    last, so a stop admitted in between saw an owner that was already leaving. Stopped at the moment it
    lets stops in, its ownership is already free."""
    ctx = lane_env
    path = _stop_request_file(ctx)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"at": {"lane-1": 1}, "last": {"lane-1": 1}, "gen": 1, "root": str(ctx["primary"])}))
    locks = ctx["state"] / "impossible-os/lanes/locks"
    lane_lock = _hold(locks / "lane-1.lock")
    journal = _hold(locks / "stop-request.lock")       # held by something that is not a stop
    trace = ctx["state"].parent / "finisher-trace"
    finisher = subprocess.Popen([sys.executable, str(ctx["primary"] / "scripts/lanes.py"), "lane", "finish-stop", "lane-1"],
                                env={**ctx["env"], "LANE_FINISH_SECS": "1", "LANE_LIFE_TRACE": str(trace),
                                     "LANE_LIFE_FAULT": "finish:retire-unlock:SIGSTOP"},
                                cwd=ctx["primary"], start_new_session=True)
    try:
        assert _wait(lambda: trace.exists() and "finish:window" in trace.read_text().split(), 15)
        path.chmod(0)                                   # every read fails from here on
        assert _wait(lambda: "finish:retire-unlock" in trace.read_text().split(), 30), trace.read_text()
        assert not _finisher_holds(ctx, "lane-1")      # a stop let in now can start its own finisher
    finally:
        with contextlib.suppress(OSError):
            path.chmod(0o644)
        for h in (journal, lane_lock):
            _release(h)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(finisher.pid, signal.SIGKILL)
        finisher.wait(timeout=10)
