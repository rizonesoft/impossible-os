"""Every lane command interrupted at every step is repaired by the next: the class regression of the lane
lifecycle (test_lane_lifecycle.py), kept in its own file. Its three signals take about 280 s between them, which
took the shared file past the runner's 600 s per-file limit (627 s on 2026-11-30); split here, the two files run
side by side, each with room."""
import json
import os
import signal
import sys
import time
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_lane_lifecycle import (  # noqa: E402,F401  (lane_env is the pytest fixture this test takes)
    _quiesce, _settle, _steps, _tagged, _wait, _writer, assert_consistent, lane, lane_env, run)


def _faulted(ctx, call, step: str, sig: str):
    """CALL with the fault at STEP, and whether the command itself reached STEP (its own trace) and ended
    on the fault: a fault that never fired would let the assertions after it pass on an ordinary run
    (section 75 round 1)."""
    trace = ctx["state"].parent / "trace-fault"
    trace.unlink(missing_ok=True)
    r = call(LANE_LIFE_FAULT=f"{step}:{sig}", LANE_LIFE_TRACE=str(trace))
    reached = trace.exists() and step in trace.read_text().split()
    return r, reached and r.returncode != 0


@pytest.mark.parametrize("sig", ["SIGINT", "SIGTERM", "SIGKILL"])
def test_every_command_interrupted_at_every_step_is_repaired_by_the_next(lane_env, sig):  # noqa: F811 (fixture)
    ctx = lane_env
    start_steps = _steps(ctx, "start", "orchestrator")
    _settle(ctx)
    stop_steps = _steps(ctx, "stop", "orchestrator")
    assert start_steps and stop_steps
    for step in start_steps:                          # start, interrupted; then the next start finishes it
        _r, fired = _faulted(ctx, lambda **e: lane(ctx, "start", "orchestrator", **e), step, sig)
        assert fired, (step, _r.returncode, _r.stderr[-500:])
        _settle(ctx)
        assert lane(ctx, "status", "orchestrator").returncode == 0
        # The first command after it leaves the lane supervised (a restored heartbeat may then recover the
        # writer itself) or stopped: never a writer on its own.
        _quiesce(ctx)
        running = _tagged(ctx, "main")
        assert len(running["heartbeat"]) == 1 or running == {"writer": [], "heartbeat": []}, (step, running)
        assert_consistent(ctx)
        assert lane(ctx, "start", "orchestrator").returncode == 0, step
        _settle(ctx)
        assert_consistent(ctx)
        assert len(_tagged(ctx, "main")["writer"]) == 1, step
        assert lane(ctx, "stop", "orchestrator").returncode == 0, step
        assert_consistent(ctx)
    life_file = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"
    for step in stop_steps:                           # stop, interrupted; then the next stop finishes it
        assert lane(ctx, "start", "orchestrator").returncode == 0
        _settle(ctx)
        _r, fired = _faulted(ctx, lambda **e: lane(ctx, "stop", "orchestrator", **e), step, sig)
        assert fired, (step, _r.returncode, _r.stderr[-500:])
        assert lane(ctx, "status", "orchestrator").returncode == 0
        assert_consistent(ctx)
        assert lane(ctx, "stop", "orchestrator").returncode == 0, step
        assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []}, step
        assert_consistent(ctx)
    for step in stop_steps:                           # stop, interrupted; the next command is a send
        assert lane(ctx, "start", "orchestrator").returncode == 0
        _settle(ctx)
        _r, fired = _faulted(ctx, lambda **e: lane(ctx, "stop", "orchestrator", **e), step, sig)
        assert fired, (step, _r.returncode, _r.stderr[-500:])
        (ctx["fake"] / "calls.log").write_text("")
        lane(ctx, "send", "orchestrator", "probe-after-stop")
        armed = (json.loads(life_file.read_text()) if life_file.exists() else {}).get("armed")
        delivered = "probe-after-stop" in (ctx["fake"] / "calls.log").read_text()
        if not armed:                                 # a stop that got as far as disarming is finished
            assert _tagged(ctx, "main") == {"writer": [], "heartbeat": []} and not delivered, step
        else:                                         # interrupted before it changed anything: still supervised
            assert len(_tagged(ctx, "main")["writer"]) == 1 and len(_tagged(ctx, "main")["heartbeat"]) == 1, step
        assert_consistent(ctx)
        assert lane(ctx, "stop", "orchestrator").returncode == 0, step
    # A writer that crashes, recovered by a heartbeat tick interrupted at each of its steps.
    assert lane(ctx, "start", "orchestrator").returncode == 0
    _settle(ctx)
    tick = ["python3", str(ctx["primary"] / "scripts/lanes.py"), "lane", "tick", "main"]
    os.killpg(_writer(ctx), signal.SIGKILL)
    _wait(lambda: not _tagged(ctx, "main")["writer"])
    life_path = ctx["state"] / "impossible-os/lanes/sessions/main/life.json"

    def due_tick(**env):                              # a tick whose recovery backoff has run out
        life = json.loads(life_path.read_text())
        life["recovery"] = {}
        life_path.write_text(json.dumps(life))
        return run(tick, {**ctx["env"], **env}, ctx["primary"])

    trace = ctx["state"].parent / "trace-tick"
    tick_steps: list[str] = []
    for _ in range(5):
        # The traced tick must be the one that recovers: under load the lane's own heartbeat can run its
        # first tick late and recover the writer itself, and a tick that finds the lane lock held skips.
        if _tagged(ctx, "main")["writer"]:
            _settle(ctx)
            os.killpg(_writer(ctx), signal.SIGKILL)
            _wait(lambda: not _tagged(ctx, "main")["writer"])
        trace.unlink(missing_ok=True)
        due_tick(LANE_LIFE_TRACE=str(trace))
        tick_steps = [s for s in dict.fromkeys(trace.read_text().split()) if s.startswith("launch:")] if trace.exists() else []
        if tick_steps:
            break
        time.sleep(1)
    assert tick_steps, (ctx["state"] / "impossible-os/lanes/sessions/main/heartbeat.log").read_text()[-1500:]

    for step in tick_steps:
        for _ in range(5):                            # the lane's own heartbeat may recover the writer first
            _settle(ctx)
            os.killpg(_writer(ctx), signal.SIGKILL)
            _wait(lambda: not _tagged(ctx, "main")["writer"])
            _r, fired = _faulted(ctx, due_tick, step, sig)   # the recovery, interrupted at this step
            if fired:
                break
        assert fired, (step, _r.returncode, _r.stderr[-500:])
        _settle(ctx)
        assert lane(ctx, "status", "orchestrator").returncode == 0
        assert_consistent(ctx)
        if not _tagged(ctx, "main")["writer"]:
            due_tick()                                # the next tick recovers what the interrupted one left
            _settle(ctx)
        assert len(_tagged(ctx, "main")["writer"]) == 1, step
        assert_consistent(ctx)
    assert lane(ctx, "stop", "orchestrator").returncode == 0
    assert_consistent(ctx)
