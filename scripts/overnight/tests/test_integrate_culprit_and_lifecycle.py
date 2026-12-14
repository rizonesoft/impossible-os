#!/usr/bin/env python3
"""Tests for the integrator culprit judge (single-verify isolation + halving fallback),
replay registration, automatic shadow-to-live daemon lifecycle with lanes, and watcher log reading."""
from __future__ import annotations

import contextlib
import fcntl
import json
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(REPO / "scripts" / "overnight"))
sys.path.insert(0, str(REPO / "scripts" / "watcher"))

import integrate  # noqa: E402
import lanes  # noqa: E402
import mechanics  # noqa: E402
import record as watcher_record  # noqa: E402


def _make_cycle(tmp_path: Path, failing_id: str | None, *, interaction: bool = False):
    """Build a minimal Cycle subclass with deterministic fake check/base_run/record tracking verify count."""
    repo = tmp_path / "repo"
    wt = tmp_path / "wt"
    state = tmp_path / "state"
    repo.mkdir(parents=True, exist_ok=True)
    wt.mkdir(parents=True, exist_ok=True)
    state.mkdir(parents=True, exist_ok=True)
    art = state / "check-output" / "unit.log"
    art.parent.mkdir(parents=True, exist_ok=True)
    art.write_text("FAIL test_demo: broken in h-bad\n", encoding="utf-8")

    calls: list[tuple[str, ...]] = []
    recorded: list[tuple[str, str, str]] = []

    class FakeCycle(integrate.Cycle):
        def __init__(self):
            self.repo = repo
            self.wt = wt
            self.state = state
            self.base = "a" * 40
            self._last = None

        def check(self, picks):
            ids = tuple(p["id"] for p in picks)
            calls.append(ids)
            if interaction:
                is_red = len(ids) >= 2 and failing_id in ids
            else:
                is_red = failing_id in ids
            if is_red:
                res = {"status": "red", "label": "unit", "artifact": str(art), "paths": ["src/a.c"], "check": {"label": "unit"}}
            else:
                res = {"status": "green", "label": "unit", "paths": ["src/a.c"]}
            self._last = (ids, res)
            return res

        def base_run(self, check, paths):
            return {"status": "green"}

        def escalation_labels(self, paths):
            return set()

        def record(self, h, verdict, why, picks, **kw):
            recorded.append((h["id"], verdict, why))

    return FakeCycle(), calls, recorded, str(art), repo


def _enable_culprit_pair(repo: Path, pair: str = "anthropic/claude-opus-5-5") -> None:
    """Activate culprit in .conclave/mechanics.json through mechanics.settle_replay (no mocking of acts_on)."""
    ev_path = repo / "scripts" / "overnight" / "replay" / "mechanics" / f"culprit@{pair.replace('/', '-')}.json"
    ev_path.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay("culprit", True, ev_path, '{"use":"culprit","replay":"passed"}\n', "2026-12-13", root=repo, pair=pair)


def _enable_integration_read_pair(repo: Path, pair: str = "anthropic/claude-sonnet-5-5") -> None:
    """Activate integration-read in .conclave/mechanics.json for live admission tests."""
    ev_path = repo / "scripts" / "overnight" / "replay" / "mechanics" / f"integration-read@{pair.replace('/', '-')}.json"
    ev_path.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay("integration-read", True, ev_path, '{"use":"integration-read","replay":"passed"}\n', "2026-12-14", root=repo, pair=pair)


def test_culprit_judge_isolates_red_batch_of_three_in_one_verify_run(tmp_path, monkeypatch):
    """Fixture judge naming the failing handoff isolates a red batch of three in ONE solo verify run."""
    cycle, calls, recorded, art, repo = _make_cycle(tmp_path, "h2")
    _enable_culprit_pair(repo)
    members = [{"id": "h1"}, {"id": "h2"}, {"id": "h3"}]
    red = {"status": "red", "label": "unit", "artifact": art, "paths": ["src/a.c"], "check": {"label": "unit"}}

    def fake_ask(use, question, evidence, schema, **kw):
        assert use == "culprit"
        ans = mechanics.Answer({"culprit": "h2", "reason": "diff touches failing symbol"})
        ans.served = "anthropic/claude-opus-5-5"
        ans.shape = "approved"
        return ans

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    suspect, stop = cycle._first_failing(members, red)
    assert stop is None and suspect is not None and suspect["id"] == "h2"
    assert calls == [("h2",)], f"expected exactly 1 solo verify run, got {calls}"
    assert recorded == [("h2", "fail", "check")]


def test_culprit_judge_wrong_or_capped_or_report_only_falls_back_to_halving(tmp_path, monkeypatch):
    """Wrong suspect, capped judge (None), and report-only (unapproved) all fall back cleanly to binary-search halving."""
    members = [{"id": "h1"}, {"id": "h2"}, {"id": "h3"}]

    # 1. Judge names wrong member (h1 is green solo) -> falls back to halving and isolates h3.
    cycle1, calls1, rec1, art1, repo1 = _make_cycle(tmp_path / "c1", "h3")
    _enable_culprit_pair(repo1)
    red1 = {"status": "red", "label": "unit", "artifact": art1, "paths": ["src/a.c"], "check": {"label": "unit"}}

    def wrong_ask(*a, **kw):
        ans = mechanics.Answer({"culprit": "h1", "reason": "wrong guess"})
        ans.served = "anthropic/claude-opus-5-5"
        ans.shape = "approved"
        return ans

    monkeypatch.setattr(mechanics, "ask", wrong_ask)
    s1, stop1 = cycle1._first_failing(members, red1)
    assert stop1 is None and s1["id"] == "h3" and rec1 == [("h3", "fail", "check")]
    assert calls1[0] == ("h1",) and len(calls1) >= 2

    # 2. Capped judge (ask returns None) -> straight to halving with zero extra solo guess.
    cycle2, calls2, rec2, art2, repo2 = _make_cycle(tmp_path / "c2", "h2")
    _enable_culprit_pair(repo2)
    red2 = {"status": "red", "label": "unit", "artifact": art2, "paths": ["src/a.c"], "check": {"label": "unit"}}
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: None)
    s2, stop2 = cycle2._first_failing(members, red2)
    assert stop2 is None and s2["id"] == "h2" and rec2 == [("h2", "fail", "check")]

    # 3. Report-only (no .conclave/mechanics.json activation) -> decide() returns False -> halving.
    cycle3, calls3, rec3, art3, _repo3 = _make_cycle(tmp_path / "c3", "h2")
    red3 = {"status": "red", "label": "unit", "artifact": art3, "paths": ["src/a.c"], "check": {"label": "unit"}}

    def unapproved_ask(*a, **kw):
        ans = mechanics.Answer({"culprit": "h2", "reason": "report only"})
        ans.served = "anthropic/claude-opus-5-5"
        ans.shape = "report"
        return ans

    monkeypatch.setattr(mechanics, "ask", unapproved_ask)
    s3, stop3 = cycle3._first_failing(members, red3)
    assert stop3 is None and s3["id"] == "h2" and ("h2",) not in calls3[:1]


def test_culprit_interaction_falls_back_to_halving_and_records_interaction(tmp_path, monkeypatch):
    """When the judge names a member that only fails in combination (green solo), halving records interaction."""
    cycle, calls, recorded, art, repo = _make_cycle(tmp_path, "h2", interaction=True)
    _enable_culprit_pair(repo)
    members = [{"id": "h1"}, {"id": "h2"}, {"id": "h3"}]
    red = {"status": "red", "label": "unit", "artifact": art, "paths": ["src/a.c"], "check": {"label": "unit"}}

    def guess_h2(*a, **kw):
        ans = mechanics.Answer({"culprit": "h2", "reason": "suspect"})
        ans.served = "anthropic/claude-opus-5-5"
        ans.shape = "approved"
        return ans

    monkeypatch.setattr(mechanics, "ask", guess_h2)
    suspect, stop = cycle._first_failing(members, red)
    assert stop is None and suspect["id"] == "h2"
    assert recorded == [("h2", "interaction", "fails only with earlier picks")]


def test_replay_culprit_registered_and_passes_with_fixture_judge(monkeypatch):
    """replay.py registers 'culprit' and passes all labelled cases when the judge names the exact culprits."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("mech_replay_test", REPO / "scripts" / "overnight" / "replay" / "mechanics" / "replay.py")
    replay_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(replay_mod)
    assert "culprit" in replay_mod.REPLAYS

    def fake_ask(use, q, ev, schema, **kw):
        text = "\n".join(e["text"] for e in ev)
        for cid in ("h-fat32", "h-lanes", "h-ntfile"):
            if (cid == "h-fat32" and "fat32_dir.c" in text and "FAIL test_fat32_rename" in text) or \
               (cid == "h-lanes" and "scripts/lanes.py:1240" in text) or \
               (cid == "h-ntfile" and "nt_file.c:882" in text):
                ans = mechanics.Answer({"culprit": cid, "reason": "matches failure path"})
                ans.served = "anthropic/claude-opus-5-5"
                ans.shape = "approved"
                return ans
        if "QEMU timed out" in text:
            ans = mechanics.Answer({"culprit": None, "reason": "ambiguous timeout"})
            ans.served = "anthropic/claude-opus-5-5"
            ans.shape = "approved"
            return ans
        return None

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    passed, detail = replay_mod.replay_culprit()
    assert passed is True and detail["hits"] == detail["cases"] == 4
    # Unavailable judge (returns None) must NOT pass the ambiguous null-expected case.
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: None)
    passed_none, detail_none = replay_mod.replay_culprit()
    assert passed_none is False and detail_none["hits"] == 0


def test_step_reconciles_interrupted_building_journal_before_shadow_scan(tmp_path, monkeypatch):
    """Plan finding 3 & round-1 P3: an interrupted `building` journal runs Live.reconcile() directly without calling _compare."""
    state = tmp_path / "state"
    state.mkdir()
    integrate.write_journal(state, {"attempt": "a1", "phase": "building", "members": []})
    called = []

    def fail_compare(*a, **kw):
        raise AssertionError("_compare must not run while a building journal is reconciling")

    class FakeLive:
        def __init__(self, repo, wt, st, sb):
            pass
        def reconcile(self):
            called.append("reconcile")

    monkeypatch.setattr(integrate, "_compare", fail_compare)
    monkeypatch.setattr(integrate, "Live", FakeLive)
    ns = type("Args", (), {"worktree": tmp_path / "wt"})()
    rc = integrate._step(ns, state, tmp_path)
    assert rc == 0 and called == ["reconcile"]


def test_step_shadow_to_live_transition_clears_stale_lease_and_runs_recheck(tmp_path, monkeypatch):
    """Round-1 P2 regressions: _step runs Lander.recheck() before shadow/live dispatch, clears any stale live lease
    when falling back to shadow, transitions to live once record passes, and respects single_instance."""
    state = tmp_path / "state"
    state.mkdir()
    events = []
    rec_state = {"passes": False, "counted": 2, "needed": 10, "disagreements": [], "rows": []}

    monkeypatch.setattr(integrate, "_compare", lambda *a, **kw: dict(rec_state))
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {})

    class FakeLander:
        def __init__(self, repo, wt, st, sb):
            pass
        def recheck(self):
            events.append("recheck")

    class FakeCycle:
        def __init__(self, repo, wt, st, sb):
            self.base = "b" * 40
        def run(self, ready):
            events.append("shadow")
            return []

    monkeypatch.setattr(integrate, "Lander", FakeLander)
    monkeypatch.setattr(integrate, "Cycle", FakeCycle)
    monkeypatch.setattr(integrate, "_land_locked", lambda st, repo, wt, held, **kw: events.append("live") or {"ok": True})
    ns = type("Args", (), {"worktree": tmp_path / "wt"})()

    # Pre-seed a fresh live lease, then fall back to shadow with a ready handoff: live.json MUST be cleared and recheck MUST run.
    (state / lanes.INTEGRATOR_LEASE).write_text(json.dumps({"pid": os.getpid(), "at": time.time(), "admits": True}))
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {"h1": {"id": "h1", "state": "ready"}})
    assert integrate._step(ns, state, tmp_path) == 0
    assert events == ["recheck", "shadow"] and not (state / lanes.INTEGRATOR_LEASE).exists()

    # Idle shadow (no ready handoffs) must NOT instantiate Cycle or fetch/reset the worktree.
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {})
    assert integrate._step(ns, state, tmp_path) == 0
    assert events == ["recheck", "shadow", "recheck"]

    # Record passes + landed_with_read >= 10 + integration-read approved -> transitions automatically to live.
    _enable_integration_read_pair(tmp_path)
    rec_state["passes"] = True
    rec_state["landed_with_read"] = 10
    rec_state["read_disagreements"] = []
    rec_state["compare_rev"] = integrate.COMPARE_CACHE_REV
    assert integrate._step(ns, state, tmp_path) == 0
    assert events == ["recheck", "shadow", "recheck", "recheck", "live"]

    # Contention: holding single_instance(state) makes _step exit EXIT_BUSY without touching worktree.
    with integrate.single_instance(state):
        assert integrate._step(ns, state, tmp_path) == integrate.EXIT_BUSY


def test_living_serve_daemon_does_not_pin_handover_lease_past_grace(tmp_path, monkeypatch):
    """Plan finding 2: because serve spawns short-lived step children, a living daemon does not keep
    lanes.integrator_live() True past INTEGRATOR_GRACE when a journal poll did not renew the lease."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    # Simulate a living serve daemon (our own PID) and a lease written by a now-exited step child past grace.
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    (st / "serve.json").write_text(json.dumps({"pid": pid, "start": start, "mode": "live"}))
    stale_at = time.time() - lanes.INTEGRATOR_GRACE - 60
    (st / lanes.INTEGRATOR_LEASE).write_text(json.dumps({
        "pid": 99999999, "start": "1", "at": stale_at, "admits": True,
    }))
    assert lanes._integrator_serve_alive(st)[0] is True
    assert lanes.integrator_live() is False


@contextlib.contextmanager
def _reap_spawned_pgroups(monkeypatch):
    """Track every subprocess spawned by lanes.subprocess.Popen and kill its entire process group on teardown."""
    real_popen = lanes.subprocess.Popen
    spawned: list[subprocess.Popen] = []

    def _tracking_popen(*args, **kwargs):
        proc = real_popen(*args, **kwargs)
        spawned.append(proc)
        return proc

    monkeypatch.setattr(lanes.subprocess, "Popen", _tracking_popen)
    try:
        yield spawned
    finally:
        for proc in spawned:
            pgid = None
            with contextlib.suppress(ProcessLookupError, OSError):
                pgid = os.getpgid(proc.pid)
            if pgid is not None and pgid != os.getpgrp():
                with contextlib.suppress(ProcessLookupError, OSError):
                    os.killpg(pgid, signal.SIGTERM)
            else:
                with contextlib.suppress(ProcessLookupError, OSError):
                    os.kill(proc.pid, signal.SIGTERM)
        deadline = time.monotonic() + 1.0
        for proc in spawned:
            rem = max(0.05, deadline - time.monotonic())
            with contextlib.suppress(OSError, subprocess.TimeoutExpired):
                proc.wait(timeout=rem)
            pgid = None
            with contextlib.suppress(ProcessLookupError, OSError):
                pgid = os.getpgid(proc.pid)
            if pgid is not None and pgid != os.getpgrp():
                with contextlib.suppress(ProcessLookupError, OSError):
                    os.killpg(pgid, signal.SIGKILL)
            elif proc.poll() is None:
                with contextlib.suppress(ProcessLookupError, OSError):
                    os.kill(proc.pid, signal.SIGKILL)
            with contextlib.suppress(OSError, subprocess.TimeoutExpired):
                proc.wait(timeout=1.0)


def test_lane_ensure_and_stop_integrator_starts_one_instance_and_stops_cleanly(tmp_path, monkeypatch):
    """Fixture lane start with a live runner starts ONE integrator daemon; a second start does not start another;
    stopping stops it cleanly."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)

    # Create a tiny fake integrate.py serve script that holds serve.lock, writes serve.json, and exits on SIGTERM.
    fake_root = tmp_path / "root"
    fake_script = fake_root / "scripts" / "overnight" / "integrate.py"
    fake_script.parent.mkdir(parents=True)
    fake_script.write_text(
        "import fcntl, json, os, signal, sys, time\n"
        "from pathlib import Path\n"
        "st = Path(os.environ['XDG_STATE_HOME']) / 'impossible-os' / 'lanes' / 'bus' / 'integrator'\n"
        "st.mkdir(parents=True, exist_ok=True)\n"
        "fd = os.open(st / 'serve.lock', os.O_RDWR | os.O_CREAT, 0o600)\n"
        "fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
        "stat_f = Path(f'/proc/{os.getpid()}/stat').read_text()\n"
        "start = stat_f[stat_f.rfind(')') + 2:].split()[19]\n"
        "(st / 'serve.json').write_text(json.dumps({'pid': os.getpid(), 'start': start, 'mode': 'shadow'}))\n"
        "(st / 'cycle.log').write_text('2026-12-13 serve: mode=shadow\\n')\n"
        "stop = [False]\n"
        "signal.signal(signal.SIGTERM, lambda *_: stop.__setitem__(0, True))\n"
        "end = time.monotonic() + 30.0\n"
        "while not stop[0] and time.monotonic() < end:\n"
        "    time.sleep(0.05)\n"
        "(st / 'serve.json').unlink(missing_ok=True)\n"
        "os.close(fd)\n",
        encoding="utf-8",
    )
    monkeypatch.setattr(lanes, "LIFE_ROOT", fake_root)
    with _reap_spawned_pgroups(monkeypatch) as spawned:
        try:
            assert lanes._ensure_integrator() is True
            alive1, rec1 = lanes._integrator_serve_alive(st)
            assert alive1 is True and rec1 and rec1["mode"] == "shadow"
            # Second start must NOT start another instance.
            assert lanes._ensure_integrator() is False
            alive2, rec2 = lanes._integrator_serve_alive(st)
            assert alive2 is True and rec2["pid"] == rec1["pid"]
            # Stopping stops it cleanly.
            assert lanes._stop_integrator(timeout=5.0) is True
            assert lanes._integrator_serve_alive(st)[0] is False
        finally:
            lanes._stop_integrator(timeout=2.0)
    for proc in spawned:
        assert proc.poll() is not None


def test_lane_ensure_and_stop_integrator_teardown_kills_process_group(tmp_path, monkeypatch):
    """Regression: a test-spawned integrator daemon and any grandchild in its process group never outlive teardown."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)

    fake_root = tmp_path / "root"
    fake_script = fake_root / "scripts" / "overnight" / "integrate.py"
    fake_script.parent.mkdir(parents=True)
    child_pid_file = tmp_path / "grandchild.pid"
    fake_script.write_text(
        "import fcntl, json, os, signal, subprocess, sys, time\n"
        "from pathlib import Path\n"
        "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
        "st = Path(os.environ['XDG_STATE_HOME']) / 'impossible-os' / 'lanes' / 'bus' / 'integrator'\n"
        "st.mkdir(parents=True, exist_ok=True)\n"
        "fd = os.open(st / 'serve.lock', os.O_RDWR | os.O_CREAT, 0o600)\n"
        "fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
        "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'])\n"
        f"Path({str(child_pid_file)!r}).write_text(str(child.pid))\n"
        "stat_f = Path(f'/proc/{os.getpid()}/stat').read_text()\n"
        "start = stat_f[stat_f.rfind(')') + 2:].split()[19]\n"
        "(st / 'serve.json').write_text(json.dumps({'pid': os.getpid(), 'start': start, 'mode': 'shadow'}))\n"
        "end = time.monotonic() + 30.0\n"
        "while time.monotonic() < end:\n"
        "    time.sleep(0.05)\n",
        encoding="utf-8",
    )
    monkeypatch.setattr(lanes, "LIFE_ROOT", fake_root)
    with _reap_spawned_pgroups(monkeypatch) as spawned:
        assert lanes._ensure_integrator() is True
        daemons = [p for p in spawned if any("integrate.py" in str(a) for a in (p.args or ()))]
        assert len(daemons) == 1
        daemon_proc = daemons[0]
        daemon_pid = daemon_proc.pid
        child_pid = int(child_pid_file.read_text().strip())
    # After teardown, BOTH the SIGTERM-ignoring daemon and its grandchild must be dead.
    assert daemon_proc.poll() is not None
    for pid in (daemon_pid, child_pid):
        deadline = time.monotonic() + 2.0
        alive = True
        while time.monotonic() < deadline:
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                alive = False
                break
            time.sleep(0.05)
        assert not alive, f"process {pid} survived teardown"


def test_watcher_reads_integrator_cycle_log_safely_and_refuses_symlinks(tmp_path):
    """Watcher reads integrator cycle.log bounded/non-blocking, surfaces refusals, and refuses symlinks/FIFOs."""
    st = tmp_path / "integrator"
    st.mkdir()
    (st / "cycle.log").write_text("line1\n2026-12-13 refused: bad tree\n2026-12-13 serve: mode=shadow\n", encoding="utf-8")
    tail = watcher_record.integrator_log_tail(st, max_lines=2)
    assert len(tail) == 2 and "serve: mode=shadow" in tail[-1]
    alerts = watcher_record.integrator_alerts(st)
    assert any("refused: bad tree" in a for a in alerts)
    summary = watcher_record.integrator_summary(st)
    assert "integrator: stopped" in summary and "serve: mode=shadow" in summary

    # Symlink cycle.log must be refused (O_NOFOLLOW -> empty tail).
    st_sym = tmp_path / "sym_int"
    st_sym.mkdir()
    secret = tmp_path / "secret.txt"
    secret.write_text("secret\n", encoding="utf-8")
    (st_sym / "cycle.log").symlink_to(secret)
    assert watcher_record.integrator_log_tail(st_sym) == []


def test_land_locked_rechecks_admission_on_moved_main_rebuild(tmp_path, monkeypatch):
    """Plan finding 4: _land_locked wires lander.admit so a moved-main rebuild after the shadow record turns red is refused."""
    state = tmp_path / "state"
    state.mkdir()
    passes = [True]
    admit_results = []

    monkeypatch.setattr(integrate, "_compare", lambda *a, **kw: {
        "passes": passes[0], "counted": 10 if passes[0] else 2, "needed": 10,
        "landed_with_read": 10 if passes[0] else 0, "read_disagreements": [],
        "compare_rev": integrate.COMPARE_CACHE_REV, "disagreements": [],
    })
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {})

    class FakeLander:
        def __init__(self, repo, wt, st, sb):
            self.admit = None
        def land(self, ready_fn):
            ready_fn()
            # Simulate main moving and shadow record turning red before rebuild reselection.
            passes[0] = False
            admit_results.append(self.admit())
            return {"admit_after_red": admit_results[-1]}

    class FakeHeld:
        def keep(self): pass
        def set(self, v): pass

    _enable_integration_read_pair(tmp_path)
    monkeypatch.setattr(integrate, "Lander", FakeLander)
    out = integrate._land_locked(state, tmp_path, tmp_path / "wt", FakeHeld(), j=None)
    assert out["admit_after_red"] is False and admit_results == [False]


def test_serve_cooperative_sigterm_waits_for_active_step_before_releasing_lock(tmp_path, monkeypatch):
    """Plan finding 5: SIGTERM to _serve forwards SIGTERM to its active step child and waits for the child to exit
    before removing serve.json and releasing serve.lock, so an immediate restart sees no orphaned writer."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    marker = tmp_path / "step-exited"
    ready_file = tmp_path / "step-started"

    fake_step = tmp_path / "fake_step.py"
    fake_step.write_text(
        f"import pathlib, signal, time\n"
        f"def _on_term(*_):\n"
        f"    time.sleep(0.2)\n"
        f"    pathlib.Path({str(marker)!r}).write_text('clean')\n"
        f"    raise SystemExit(0)\n"
        f"signal.signal(signal.SIGTERM, _on_term)\n"
        f"pathlib.Path({str(ready_file)!r}).write_text('up')\n"
        f"time.sleep(30)\n",
        encoding="utf-8",
    )
    harness = tmp_path / "run_serve.py"
    harness.write_text(
        f"import os, signal, subprocess, sys, time\n"
        f"from pathlib import Path\n"
        f"sys.path.insert(0, {str(REPO / 'scripts')!r})\n"
        f"sys.path.insert(0, {str(REPO / 'scripts' / 'overnight')!r})\n"
        f"import integrate, lanes\n"
        f"lanes._runner_live = lambda: True\n"
        f"real_popen = subprocess.Popen\n"
        f"def fake_popen(cmd, **kw):\n"
        f"    if len(cmd) >= 3 and cmd[2] == 'step':\n"
        f"        return real_popen([sys.executable, {str(fake_step)!r}], **kw)\n"
        f"    return real_popen(cmd, **kw)\n"
        f"subprocess.Popen = fake_popen\n"
        f"ns = type('Args', (), {{'worktree': None, 'poll_secs': 0.1, 'once': False}})()\n"
        f"sys.exit(integrate._serve(ns, Path({str(st)!r}), Path({str(tmp_path)!r})))\n",
        encoding="utf-8",
    )
    env = {**os.environ, "XDG_STATE_HOME": str(xdg)}
    proc = subprocess.Popen([sys.executable, str(harness)], env=env, start_new_session=True)
    try:
        end = time.monotonic() + 5.0
        while not ready_file.exists() and time.monotonic() < end:
            time.sleep(0.05)
        assert ready_file.exists(), "fake step never started"
        proc.send_signal(signal.SIGTERM)
        rc = proc.wait(timeout=5)
        assert rc == 0
        # The step child MUST have finished its cleanup before _serve exited!
        assert marker.exists() and marker.read_text() == "clean"
        assert not (st / integrate.SERVE_FILE).exists()
    finally:
        with contextlib.suppress(ProcessLookupError, OSError):
            os.killpg(proc.pid, signal.SIGKILL)
        with contextlib.suppress(OSError, subprocess.TimeoutExpired):
            proc.wait(timeout=2)


def test_serve_json_fifo_never_blocks_lanes_or_watcher(tmp_path):
    """Round-1 P1 regression: a FIFO at serve.json must be refused non-blockingly by both lanes and watcher."""
    st = tmp_path / "integrator"
    st.mkdir()
    os.mkfifo(st / "serve.json")
    t0 = time.monotonic()
    alive, rec = lanes._integrator_serve_alive(st)
    summary = watcher_record.integrator_summary(st)
    assert time.monotonic() - t0 < 2.0
    assert alive is False and rec is None
    assert "integrator: stopped" in summary


def test_culprit_evidence_reads_tail_of_transcript_over_256kib(tmp_path):
    """Round-1 P3 regression: failing transcripts larger than 256 KiB still deliver their failure tail."""
    cycle, _calls, _rec, art_str, _repo = _make_cycle(tmp_path, "h2")
    art = Path(art_str)
    art.write_text(("x" * (300 * 1024)) + "\nFAIL_AT_VERY_END_MARKER\n", encoding="utf-8")
    red = {"status": "red", "label": "unit", "artifact": str(art), "paths": ["src/a.c"]}
    ev = cycle._culprit_evidence([{"id": "h1"}, {"id": "h2"}], red)
    assert any("FAIL_AT_VERY_END_MARKER" in e["text"] for e in ev)


def test_ensure_integrator_raises_when_daemon_exits_during_startup(tmp_path, monkeypatch):
    """Round-1 P2 regression: _ensure_integrator raises LifeError with stderr diagnostic if launch fails."""
    xdg = tmp_path / "xdg"
    (xdg / "impossible-os" / "lanes" / "bus" / "integrator").mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    fake_root = tmp_path / "root"
    bad = fake_root / "scripts" / "overnight" / "integrate.py"
    bad.parent.mkdir(parents=True)
    bad.write_text("import sys; print('boom-startup', file=sys.stderr); sys.exit(9)\n", encoding="utf-8")
    monkeypatch.setattr(lanes, "LIFE_ROOT", fake_root)
    with pytest.raises(lanes.LifeError, match="boom-startup"):
        lanes._ensure_integrator()


def test_cycle_log_fifo_never_blocks_integrate_log(tmp_path):
    """Round-2 P1 regression: a FIFO at cycle.log must not hang integrate.log()."""
    st = tmp_path / "integrator"
    st.mkdir()
    os.mkfifo(st / "cycle.log")
    t0 = time.monotonic()
    integrate.log(st, "serve: started")
    assert time.monotonic() - t0 < 1.0


def test_recheck_failure_clears_existing_live_lease(tmp_path, monkeypatch):
    """Round-2 P2 regression: a refused Lander.recheck() clears any stale live.json lease before propagating."""
    state = tmp_path / "state"
    state.mkdir()
    (state / lanes.INTEGRATOR_LEASE).write_text(json.dumps({"pid": os.getpid(), "at": time.time(), "admits": True}))

    class FailingLander:
        def __init__(self, repo, wt, st, sb):
            pass
        def recheck(self):
            raise integrate.Refused("bus unreadable")

    monkeypatch.setattr(integrate, "Lander", FailingLander)
    ns = type("Args", (), {"worktree": tmp_path / "wt"})()
    with pytest.raises(integrate.Refused, match="bus unreadable"):
        integrate._step(ns, state, tmp_path)
    assert not (state / lanes.INTEGRATOR_LEASE).exists()


def test_watcher_reports_stopped_for_reused_pid_with_mismatched_start_time(tmp_path):
    """Round-2 P3 regression: a stale serve.json with a live PID but mismatched start time reports stopped."""
    st = tmp_path / "integrator"
    st.mkdir()
    (st / "serve.json").write_text(json.dumps({"pid": os.getpid(), "start": "999999999999", "mode": "live"}))
    assert "integrator: stopped" in watcher_record.integrator_summary(st)


def test_stop_integrator_non_forced_keeps_daemon_when_another_worker_is_live(tmp_path, monkeypatch):
    """Round-2/3 P2 regression: _stop_integrator(force=False) rechecks _any_other_lane_live() inside the ctrl lock
    and clears the atomic stop-journal integrator_gen when superseded."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    (st / "serve.json").write_text(json.dumps({"pid": pid, "start": start, "mode": "shadow"}))
    lanes._stop_request_update(add=("lane-1",))
    assert lanes._integrator_stop_pending() > 0
    monkeypatch.setattr(lanes, "_any_other_lane_live", lambda exclude=(): True)
    # While lane-1 still has a pending stop request, shutdown intent MUST be preserved for it.
    assert lanes._stop_integrator(timeout=2.0, force=False) is True
    assert lanes._integrator_stop_pending() > 0
    # Once all lane stop requests are retired and another worker is still live, shutdown intent clears.
    lanes._stop_request_update(drop="lane-1", upto=999)
    assert lanes._stop_integrator(timeout=2.0, force=False) is True
    assert lanes._integrator_stop_pending() == 0


def test_superseded_worker_start_does_not_launch_integrator(tmp_path, monkeypatch):
    """Round-3 P2 regression: a delayed worker start whose lane was stopped at a newer generation refuses to launch
    the daemon and leaves pending integrator shutdown intact."""
    xdg = tmp_path / "xdg"
    (xdg / "impossible-os" / "lanes" / "bus" / "integrator").mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    gen = lanes._stop_request_update(add=("lane-1",))
    assert gen >= 1
    assert lanes._ensure_integrator(lane="lane-1", began=0) is False
    assert lanes._integrator_stop_pending() == gen


def test_ensure_integrator_startup_timeout_respects_command_deadline(tmp_path, monkeypatch):
    """Round-3 P2 regression: startup timeout cleanup stays within LANE_COMMAND_SECS instead of adding 2s."""
    xdg = tmp_path / "xdg"
    (xdg / "impossible-os" / "lanes" / "bus" / "integrator").mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    fake_root = tmp_path / "root"
    slow = fake_root / "scripts" / "overnight" / "integrate.py"
    slow.parent.mkdir(parents=True)
    slow.write_text("import time; time.sleep(30)\n", encoding="utf-8")
    monkeypatch.setattr(lanes, "LIFE_ROOT", fake_root)
    lanes._set_deadline(0.4)
    t0 = time.monotonic()
    with _reap_spawned_pgroups(monkeypatch):
        try:
            with pytest.raises(lanes.LifeError, match="did not publish serve.json"):
                lanes._ensure_integrator()
            assert time.monotonic() - t0 < 1.2
        finally:
            lanes._DEADLINE = None


def test_foreign_bus_finish_pending_clears_integrator_gen_without_re_stopping_runner(tmp_path, monkeypatch):
    """Round-4 P2 regression: when only integrator_gen remains on a ForeignBus, _finish_pending clears it without
    invoking _foreign_bus_stop or re-stopping a restarted runner."""
    xdg = tmp_path / "xdg"
    (xdg / "impossible-os" / "lanes" / "bus" / "integrator").mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    gen = lanes._stop_request_update(add=("main",))
    lanes._stop_request_update(drop="main", upto=gen)
    assert lanes._integrator_stop_pending() == gen
    called = []
    monkeypatch.setattr(lanes, "_bus_owner", lambda bind=False: (_ for _ in ()).throw(lanes.ForeignBus("other")))
    monkeypatch.setattr(lanes, "_foreign_bus_stop", lambda *a, **kw: called.append("foreign"))
    lanes._finish_pending("main")
    assert called == [] and lanes._integrator_stop_pending() == 0


def test_superseded_main_stop_does_not_kill_restarted_integrator(tmp_path, monkeypatch):
    """Round-5 P2 regression: an older main stop whose integrator_gen was cleared by a newer main restart must NOT
    kill the newly restarted integrator daemon."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    (st / "serve.json").write_text(json.dumps({"pid": pid, "start": start, "mode": "shadow"}))
    gen = lanes._stop_request_update(add=("main",))
    lanes._clear_integrator_stop_pending(upto=gen)
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    # Must return True WITHOUT signalling our own PID!
    assert lanes._stop_integrator(timeout=2.0, force=True, stop_gen=gen) is True


def test_ensure_integrator_skips_on_foreign_bus(tmp_path, monkeypatch):
    """Round-5 P2 regression: Claude main startup on a foreign bus must not touch the foreign clone's daemon."""
    xdg = tmp_path / "xdg"
    (xdg / "impossible-os" / "lanes" / "bus" / "integrator").mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    monkeypatch.setattr(lanes, "_bus_owner", lambda bind=False: (_ for _ in ()).throw(lanes.ForeignBus("other-clone")))
    assert lanes._ensure_integrator(lane="main", began=0) is False


def test_wrong_first_member_guess_reuses_green_solo_result_without_repeat_verify(tmp_path, monkeypatch):
    """Performance P2 regression: a wrong first-member guess in a 2-member batch does not re-verify [m0] during halving."""
    cycle, calls, recorded, art, repo = _make_cycle(tmp_path, "h2")
    _enable_culprit_pair(repo)
    members = [{"id": "h1"}, {"id": "h2"}]
    red = {"status": "red", "label": "unit", "artifact": art, "paths": ["src/a.c"], "check": {"label": "unit"}}

    def guess_h1(*a, **kw):
        ans = mechanics.Answer({"culprit": "h1", "reason": "wrong first-member guess"})
        ans.served = "anthropic/claude-opus-5-5"
        ans.shape = "approved"
        return ans

    monkeypatch.setattr(mechanics, "ask", guess_h1)
    suspect, stop = cycle._first_failing(members, red)
    assert stop is None and suspect["id"] == "h2" and recorded == [("h2", "fail", "check")]
    assert calls.count(("h1",)) == 1, f"repeated singleton check on h1: {calls}"


def test_stale_main_finisher_does_not_kill_restarted_integrator_when_gen_is_zero(tmp_path, monkeypatch):
    """Completion P2 regression: when main's lane request was already retired (gen==0) and a restart clears
    integrator_gen before _stop_integrator acquires the control lock, _finish_pending passes ig_seen as stop_gen
    and does NOT signal the restarted daemon."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    gen = lanes._stop_request_update(add=("main",))
    lanes._stop_request_update(drop="main", upto=gen)
    assert lanes._stop_request_at() == {} and lanes._integrator_stop_pending() == gen
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    (st / "serve.json").write_text(json.dumps({"pid": pid, "start": start, "mode": "shadow"}))
    monkeypatch.setattr(lanes, "_bus_owner", lambda bind=False: None)
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    # Simulate a restart clearing integrator_gen during reconcile, before _stop_integrator runs.
    monkeypatch.setattr(lanes, "reconcile", lambda one: lanes._clear_integrator_stop_pending(upto=gen))
    lanes._finish_pending("main")  # must return cleanly without signalling our own PID!


def test_ensure_integrator_refuses_to_reuse_stopping_daemon(tmp_path, monkeypatch):
    """Completion P2 regression: a daemon marked `serve.stopping` is never accepted as a healthy reusable instance."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    (st / "serve.json").write_text(json.dumps({"pid": pid, "start": start, "mode": "shadow"}))
    lanes._mark_serve_stopping(st, pid, start)
    gen = lanes._stop_request_update(add=("lane-1",))
    monkeypatch.setattr(lanes, "_bus_owner", lambda bind=False: None)
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    lanes._set_deadline(0.45)
    try:
        with pytest.raises(lanes.LifeError, match="still stopping"):
            lanes._ensure_integrator()
        # Shutdown intent must stay intact when start refuses due to a still-stopping daemon.
        assert lanes._integrator_stop_pending() == gen
    finally:
        lanes._DEADLINE = None


def test_stale_main_finisher_single_snapshot_survives_restart_during_bus_owner(tmp_path, monkeypatch):
    """Completion P2 regression: clearing integrator_gen during _bus_owner (between finisher admission and
    reconcile) still preserves ig_seen from the single journal snapshot so _stop_integrator never signals."""
    xdg = tmp_path / "xdg"
    st = xdg / "impossible-os" / "lanes" / "bus" / "integrator"
    st.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    gen = lanes._stop_request_update(add=("main",))
    lanes._stop_request_update(drop="main", upto=gen)
    pid = os.getpid()
    _, start = lanes.proc_identity(pid)
    (st / "serve.json").write_text(json.dumps({"pid": pid, "start": start, "mode": "shadow"}))
    # Simulate a restart clearing integrator_gen right inside _bus_owner.
    monkeypatch.setattr(lanes, "_bus_owner", lambda bind=False: lanes._clear_integrator_stop_pending(upto=gen))
    monkeypatch.setattr(lanes, "_runner_live", lambda: True)
    monkeypatch.setattr(lanes, "reconcile", lambda one: None)
    lanes._finish_pending("main")


def test_real_serve_dispatches_real_step_and_publishes_shadow_mode(tmp_path):
    """Completion P3 regression: real `integrate.py serve --once` spawns real `integrate.py step` against a real
    git repo fixture, transitions to shadow mode, logs to cycle.log, and exits cleanly."""
    xdg = tmp_path / "xdg"
    bus_d = xdg / "impossible-os" / "lanes" / "bus"
    bus_d.mkdir(parents=True)
    (bus_d / "handoffs.json").write_text(json.dumps({"handoffs": {}}), encoding="utf-8")
    repo = tmp_path / "repo"
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "--bare", "-q", str(origin)], check=True)
    subprocess.run(["git", "init", "-q", str(repo)], check=True)
    subprocess.run(["git", "-C", str(repo), "config", "user.email", "t@example.com"], check=True)
    subprocess.run(["git", "-C", str(repo), "config", "user.name", "T"], check=True)
    (repo / "README.md").write_text("hi\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
    subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
    subprocess.run(["git", "-C", str(repo), "branch", "-M", "main"], check=True)
    subprocess.run(["git", "-C", str(repo), "remote", "add", "origin", str(origin)], check=True)
    subprocess.run(["git", "-C", str(repo), "push", "-q", "-u", "origin", "main"], check=True)
    common = subprocess.run(["git", "-C", str(repo), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                            capture_output=True, text=True, check=True).stdout.strip()
    (bus_d / "repo.json").write_text(json.dumps({"common_dir": str(Path(common).resolve()), "root": str(repo)}), encoding="utf-8")
    env = {**os.environ, "XDG_STATE_HOME": str(xdg)}
    r = subprocess.run(
        [sys.executable, str(REPO / "scripts" / "overnight" / "integrate.py"), "serve", "--once", "--worktree", str(tmp_path / "wt")],
        cwd=str(repo), env=env, capture_output=True, text=True, timeout=30,
    )
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
    log_text = (bus_d / "integrator" / "cycle.log").read_text(encoding="utf-8")
    assert "serve: mode=shadow" in log_text and "serve: stopped" in log_text









