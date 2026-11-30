#!/usr/bin/env python3
"""One session, its stop guard and its heartbeat. tmux is a shim that logs its calls."""
import json
import os
import pathlib
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time

REPO = pathlib.Path(__file__).resolve().parents[3]
HOOKS = REPO / ".claude/hooks"
sys.path.insert(0, str(HOOKS))


def _fixture(d, alive=True, idle=0):
    root = pathlib.Path(d) / "repo"
    (root / "scripts/overnight").mkdir(parents=True)
    (root / ".claude/state").mkdir(parents=True)
    for rel in ("scripts/overnight/heartbeat.sh", "scripts/overnight/run-common.sh"):
        shutil.copy(REPO / rel, root / rel)
    (root / "scripts/overnight/supervisor.py").write_text(
        'print(\'{"repair_needed": %s}\' % ("true" if __import__("os").environ.get("STALLED") else "false"))\n')
    (root / "scripts/overnight/notify.sh").write_text("echo notified >> \"$LOG\"\n")
    (root / ".claude/state/sequencer-armed").write_text("x\n")
    bindir = pathlib.Path(d) / "bin"
    bindir.mkdir()
    log = pathlib.Path(d) / "calls.log"
    tmux = bindir / "tmux"
    tmux.write_text(
        f'#!/bin/bash\n'
        f'echo "tmux $*" >> "$LOG"\n'
        f'while [ "$1" = -S ] || [ "$1" = -L ]; do shift 2; done   # tmux global options come before the command\n'
        # STALL: the server stops answering the pane queries the loop and nudge path makes (bounded there).
        f'[ -n "${{STALL:-}}" ] && case "$1" in list-panes|display) sleep 30;; esac\n'
        # STALL_OWNER_AFTER=N: the first N ownership lookups answer (the liveness check), later ones stall (the
        # ones nudge delivery makes).
        f'if [ -n "${{STALL_OWNER_AFTER:-}}" ] && [ "$1" = show-environment ] && [[ "$*" == *PRIMARY_ROOT* ]]; then\n'
        f'  n=$(( $(cat "$LOG.owner" 2>/dev/null || echo 0) + 1 )); echo "$n" > "$LOG.owner"\n'
        f'  [ "$n" -gt "$STALL_OWNER_AFTER" ] && {{ echo $$ >> "$LOG.stalled"; date +%s.%N >> "$LOG.stalled_at"; sleep 60; }}\n'
        f'fi\n'
        f'case "$1" in\n'
        # A missing session is reported as tmux reports it: run.sh reads only that as "absent".
        f'  has-session) rc="${{SESSION_RC:-0}}"; [ "$rc" -eq 0 ] || echo "can\'t find session: x" >&2; exit "$rc";;\n'
        # A buffer the heartbeat sets is consumed by the guarded paste, unless a client attached after the shell-side
        # checks (ATTACH_LATE: the server-side condition is false and nothing is typed).
        f'  set-buffer) printf "%s\\n" "$3" >> "$LOG.buffers";;\n'
        f'  display) echo "@1";;\n'
        f'  display-message) echo "${{SESSION_PATH:-}}";;\n'
        f'  list-windows) echo "@1 impossible-os-run"; [ -n "${{LIST_WINDOWS_CUT:-}}" ] && exit 143;;\n'
        f'  if-shell) [ -n "${{SERVER_LOST:-}}" ] && exit 1; [ -z "${{ATTACH_LATE:-}}" ] && : > "$LOG.buffers";;\n'
        f'  list-buffers) [ -n "${{SERVER_LOST:-}}" ] && exit 1; cat "$LOG.buffers" 2>/dev/null;;\n'
        f'  delete-buffer) : > "$LOG.buffers";;\n'
        f'  list-clients) [ -n "${{CLIENTS_FAIL:-}}" ] && exit 1; echo "${{CLIENTS:-}}";;\n'
        f'  list-sessions) printf "%s\\n" ${{MOCK_SESSIONS:-}};;\n'
        f'  list-panes) [ -n "${{MOCK_PANES-%1}}" ] && printf "%s\\n" "${{MOCK_PANES-%1}}";;\n'
        f'  show-environment)\n'
        f'    if [[ "$*" == *"IMPOSSIBLE_OS_WRITER_PANE"* ]]; then\n'
        f'      [ -n "${{MOCK_PANE_ENV-IMPOSSIBLE_OS_WRITER_PANE=%1}}" ] && printf "%s\\n" "${{MOCK_PANE_ENV-IMPOSSIBLE_OS_WRITER_PANE=%1}}"\n'
        f'    elif [ -n "${{MOCK_ROOT_ENV-__DEFAULT__}}" ]; then\n'
        f'      if [ "${{MOCK_ROOT_ENV-__DEFAULT__}}" = "__DEFAULT__" ]; then\n'
        f'        printf "IMPOSSIBLE_OS_PRIMARY_ROOT=%s\\n" {str(root)!r}\n'
        f'      else\n'
        f'        printf "%s\\n" "${{MOCK_ROOT_ENV}}"\n'
        f'      fi\n'
        f'    fi;;\n'
        f'esac\n'
        f'exit 0\n'
    )
    tmux.chmod(tmux.stat().st_mode | stat.S_IEXEC)
    tdir = pathlib.Path(d) / "transcripts"
    tdir.mkdir()
    (root / ".claude/state/run-session-id").write_text("abc\n")
    os.utime(root / ".claude/state/run-session-id", (time.time() - idle, time.time() - idle))
    # A newer transcript from an attended session must not read as this run working.
    t = tdir / "abc.jsonl"
    (tdir / "attended.jsonl").write_text("{}\n")
    t.write_text("{}\n")
    os.utime(t, (time.time() - idle, time.time() - idle))
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "LOG": str(log),
           "SESSION_RC": "0" if alive else "1", "HEARTBEAT_TRANSCRIPTS": str(tdir),
           "RUN_NOTIFY_ENV": "/nonexistent", "XDG_STATE_HOME": str(pathlib.Path(d) / "state")}
    return root, log, env


def _once(root, env):
    r = subprocess.run(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root, env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r
    return r


def test_a_working_session_is_left_alone():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=60)
        _once(root, env)
        calls = log.read_text()
        assert "send-keys" not in calls and "new-session" not in calls, calls


def test_a_dead_session_restarts_with_continue_and_alerts():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        _once(root, env)
        calls = log.read_text()
        assert "new-session" in calls and "--resume abc" in calls and "notified" in calls, calls
        assert "--continue" not in calls, "--continue could resume an attended session"
        assert "OVERNIGHT_SEQUENCER_RUN=1" in calls and "CLAUDE_CODE_AUTO_COMPACT_WINDOW=400000" in calls
        # ChromeMCP stays off for this repo's run (the systemd units set this until 2026-11-07).
        assert "MCP_NO_AUTO_CHROME=1" in calls and "MCP_NO_AUTO_BRIDGE=1" in calls, calls


def test_an_id_that_never_became_a_conversation_starts_fresh():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        (pathlib.Path(d) / "transcripts/abc.jsonl").unlink()
        _once(root, env)
        calls = log.read_text()
        assert "--session-id" in calls and "--resume" not in calls, calls


def test_refusal_undo_is_not_offered_while_someone_is_attached():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        (root / "scripts/overnight/supervisor.py").write_text(
            'import sys,os\nopen(os.environ["LOG"],"a").write("supervisor %s\\n" % sys.argv[1:])\nprint("{}")\n')
        _once(root, {**env, "CLIENTS": "0"})
        assert "--idle" not in log.read_text(), log.read_text()
        _once(root, env)
        assert "--idle" in log.read_text(), log.read_text()


def test_a_read_only_viewer_does_not_switch_the_nudges_off():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, {**env, "CLIENTS": "1"})
        assert "Continue the run." in log.read_text(), log.read_text()


def test_real_tmux_reports_a_read_only_client_as_1():
    if not shutil.which("tmux") or not shutil.which("script"):
        return
    sock = "hb-ro-%d" % os.getpid()
    try:
        assert _real_tmux("new-session", "-d", "-s", "ro", "sleep 60", sock=sock).returncode == 0
        pty_env = {**os.environ, "TERM": "xterm-256color"}
        viewer = subprocess.Popen(["script", "-qc", f"tmux -L {sock} attach -r -t =ro", "/dev/null"],
                                  stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL, env=pty_env, start_new_session=True,
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        try:
            seen = ""
            for _ in range(50):
                seen = _real_tmux("list-clients", "-t", "=ro", "-F", "#{client_readonly}", sock=sock).stdout.strip()
                if seen:
                    break
                time.sleep(0.1)
            assert seen == "1", seen
        finally:
            os.killpg(viewer.pid, 15)
            viewer.wait(timeout=10)
    finally:
        _real_tmux("kill-server", sock=sock)


def test_stop_acquires_main_lock_refuses_unowned_session_and_aborts_locked_relaunch():
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        for rel in ("scripts/run.sh",):
            shutil.copy(REPO / rel, root / rel)
        # 1. Simulate run.sh stop holding RUN_MAIN_LOCK while disarming RUN_MARKER before heartbeat relaunches.
        lock_file = pathlib.Path(d) / "main.lock"
        env_locked = {**env, "RUN_MAIN_LOCK": str(lock_file)}
        import fcntl
        fd = os.open(lock_file, os.O_CREAT | os.O_RDWR, 0o600)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            hb = subprocess.Popen(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root, env=env_locked,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=no_win)
            time.sleep(0.3)
            (root / ".claude/state/sequencer-armed").unlink()
            fcntl.flock(fd, fcntl.LOCK_UN)
            hb.communicate(timeout=15)
            assert hb.returncode == 0
        finally:
            os.close(fd)
        calls = log.read_text() if log.exists() else ""
        assert "new-session" not in calls, calls

        # 2. run.sh stop refuses to kill an unowned real tmux session without IMPOSSIBLE_OS_PRIMARY_ROOT.
        if shutil.which("tmux"):
            sock = f"hb-own-{os.getpid()}"
            bindir = pathlib.Path(d) / "realbin"
            bindir.mkdir()
            real_tmux = shutil.which("tmux")
            tmux_wrap = bindir / "tmux"
            tmux_wrap.write_text(f"#!/usr/bin/env bash\nexec {real_tmux!r} -L {sock!r} \"$@\"\n")
            tmux_wrap.chmod(0o755)
            try:
                assert _real_tmux("new-session", "-d", "-s", "impossible-os-run", "sleep 20", sock=sock).returncode == 0
                r_stop = subprocess.run(
                    ["bash", "scripts/run.sh", "stop"],
                    cwd=root,
                    env={**env, "PATH": f"{bindir}:{os.environ['PATH']}", "RUN_MAIN_LOCK": str(lock_file)},
                    capture_output=True, text=True, timeout=15, creationflags=no_win,
                )
                assert r_stop.returncode != 0 and "IMPOSSIBLE_OS_PRIMARY_ROOT" in r_stop.stderr
                assert _real_tmux("has-session", "-t", "=impossible-os-run", sock=sock).returncode == 0
            finally:
                _real_tmux("kill-server", sock=sock)

        # 3. heartbeat.sh never nudges when ownership marker is absent or pane enumeration is empty/ambiguous.
        root2, log2, env2 = _fixture(d + "/sub2", alive=True, idle=4000)
        subprocess.run(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root2,
                       env={**env2, "MOCK_ROOT_ENV": ""}, capture_output=True, text=True, timeout=15, creationflags=no_win)
        assert "send-keys" not in log2.read_text()
        log2.write_text("")
        subprocess.run(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root2,
                       env={**env2, "MOCK_PANES": ""}, capture_output=True, text=True, timeout=15, creationflags=no_win)
        assert "send-keys" not in log2.read_text()

        # 4. Stopping an active run clears sequencer-run.json unless the four-lane orchestrator is running,
        #    judged by lane main's writer record, never by the name of a tmux session: an unrelated session
        #    named impossible-os-orchestrator does not keep the phase state.
        seq_file = root2 / ".claude/state/sequencer-run.json"
        for rel in ("scripts/run.sh", "scripts/lanes.py", ".claude/hooks/run_phase_guard.py"):
            (root2 / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO / rel, root2 / rel)
        bindir2 = pathlib.Path(d + "/sub2") / "bin"
        (bindir2 / "tmux").write_text(
            '#!/bin/bash\n'
            'while [ "$1" = -S ] || [ "$1" = -L ]; do shift 2; done   # tmux global options come before the command\n'
            'case "$1" in\n'
            '  has-session) echo "can\'t find session: x" >&2; exit 1;;\n'
            '  list-sessions) echo "impossible-os-orchestrator";;\n'
            'esac\nexit 0\n'
        )
        lane_state = pathlib.Path(d) / "lane-state"
        stop_env = {**env2, "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m2.lock"), "XDG_STATE_HOME": str(lane_state)}
        main_sdir = lane_state / "impossible-os" / "lanes" / "sessions" / "main"
        owner = subprocess.Popen(["bash", "-c", f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"],
                                 start_new_session=True,   # tagged as lane main's writer, as a launch tags it
                                 env={**os.environ, "IMPOSSIBLE_OS_LANE_PROC": "writer:main:t",
                                      "IMPOSSIBLE_OS_PRIMARY_ROOT": str(root2.resolve())})
        try:
            other_clone = pathlib.Path(d) / "other-clone"
            subprocess.run(["git", "init", "-q", str(other_clone)], check=True, timeout=30)
            bus_marker = lane_state / "impossible-os" / "lanes" / "bus" / "repo.json"
            for writer_running, foreign_bus, kept in ((True, False, True), (False, False, False), (True, True, False)):
                bus_marker.parent.mkdir(parents=True, exist_ok=True)
                if foreign_bus:          # the lanes belong to another clone sharing this XDG state home
                    bus_marker.write_text(json.dumps({"common_dir": str((other_clone / ".git").resolve())}))
                else:
                    bus_marker.unlink(missing_ok=True)
                (root2 / ".claude/state/sequencer-armed").write_text("1\n")       # an active run
                seq_file.write_text('{"active": true, "phase": "SECTIONS"}\n')
                main_sdir.mkdir(parents=True, exist_ok=True)
                writer = None
                if writer_running:                # lane main's lifecycle record (scripts/lanes.py) names it
                    start = pathlib.Path(f"/proc/{owner.pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]
                    writer = {"pid": owner.pid, "start": start, "token": "t", "session": "s", "socket": "", "pane": "%1"}
                (main_sdir / "life.json").write_text(json.dumps({"armed": False, "writer": writer}))
                subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root2, env=stop_env,
                               check=True, capture_output=True, text=True, timeout=15, creationflags=no_win)
                assert ('"active": true' in seq_file.read_text()) == kept, (writer_running, foreign_bus, seq_file.read_text())
        finally:
            os.killpg(owner.pid, signal.SIGKILL)
            owner.wait(timeout=10)

        # 5. heartbeat.sh aborts send-keys when the pinned writer pane vanishes between lookup and delivery.
        root3, log3, env3 = _fixture(d + "/sub3", alive=True, idle=4000)
        bindir3 = pathlib.Path(d + "/sub3") / "bin"
        pane_seq_file = pathlib.Path(d + "/sub3") / "pane-calls"
        (bindir3 / "tmux").write_text(
            f'#!/bin/bash\n'
            f'echo "tmux $*" >> "$LOG"\n'
            f'while [ "$1" = -S ] || [ "$1" = -L ]; do shift 2; done   # tmux global options come before the command\n'
            f'case "$1" in\n'
            f'  has-session) exit 0;;\n'
            f'  list-clients) exit 0;;\n'
            f'  list-panes)\n'
            f'    c="$(cat {str(pane_seq_file)!r} 2>/dev/null || echo 0)"\n'
            f'    c=$((c + 1))\n'
            f'    printf "%s\\n" "$c" > {str(pane_seq_file)!r}\n'
            f'    [ "$c" -eq 1 ] && echo "%9" || echo "%10"\n'
            f'    ;;\n'
            f'  show-environment)\n'
            f'    if [[ "$*" == *"IMPOSSIBLE_OS_WRITER_PANE"* ]]; then\n'
            f'      echo "IMPOSSIBLE_OS_WRITER_PANE=%9"\n'
            f'    else\n'
            f'      printf "IMPOSSIBLE_OS_PRIMARY_ROOT=%s\\n" {str(root3)!r}\n'
            f'    fi;;\n'
            f'esac\nexit 0\n'
        )
        (bindir3 / "tmux").chmod(0o755)
        subprocess.run(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root3,
                       env=env3, check=True, capture_output=True, text=True, timeout=15, creationflags=no_win)
        assert "send-keys" not in log3.read_text()


def test_refusal_a_session_that_keeps_dying_backs_off():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        _once(root, env)
        _once(root, env)
        assert log.read_text().count("new-session") == 1, log.read_text()


def test_an_idle_session_is_nudged():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, env)
        calls = log.read_text()
        assert "Continue the run." in calls
        assert "set-buffer -b heartbeat-nudge-" in calls and "-d -t %1 ; send-keys -t %1 Enter" in calls
        assert "if-shell -t %1 -F #{&&:" in calls and "#{==:#{client_session},impossible-os-run}" in calls, calls
        assert "#{==:#{pane_input_off},0}" in calls, "the server re-checks the pane's input as it types"


def test_a_session_listing_cut_short_stops_delivery_before_the_buffer():
    """list-windows prints the run's session and then fails (a grouped session is missing from what it printed):
    discovery fails, so the heartbeat never reaches set-buffer."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, {**env, "LIST_WINDOWS_CUT": "1"})
        calls = log.read_text()
        assert "list-windows" in calls and "set-buffer" not in calls, calls


def test_a_lost_server_after_the_buffer_is_no_delivery():
    """The tmux server exits between set-buffer and the guarded paste: if-shell and list-buffers fail, and the
    heartbeat reports nothing typed (no acted loop entry follows)."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        _once(root, {**env, "SERVER_LOST": "1"})
        assert "delivered" not in log.read_text().splitlines(), log.read_text()


def test_a_client_attaching_after_the_checks_gets_no_nudge():
    """The shell-side checks pass, then a person attaches before the send: the server-side condition fails, nothing is
    typed, and the leftover buffer is removed."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, {**env, "ATTACH_LATE": "1"})
        calls = log.read_text()
        assert "if-shell" in calls and "delete-buffer -b heartbeat-nudge-" in calls, calls
        assert pathlib.Path(str(log) + ".buffers").read_text() == ""


def test_an_unrelated_legacy_named_session_does_not_hold_back_recovery():
    """Recovery admits the run as run.sh start does, by the lanes' records: a tmux session that merely
    carries an old lane name (impossible-os-orchestrator) does not stop the relaunch."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        _once(root, {**env, "MOCK_SESSIONS": "impossible-os-orchestrator impossible-os-lane-1"})
        assert "new-session" in log.read_text(), log.read_text()


def test_refusal_a_failed_client_query_sends_no_nudge():
    """A failed list-clients never reads as "nobody attached": no keys go to a pane an operator may be typing in."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, {**env, "CLIENTS_FAIL": "1"})
        assert "send-keys" not in log.read_text(), log.read_text()


def test_refusal_a_person_attached_is_never_typed_over():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, {**env, "CLIENTS": "0"})
        assert "send-keys" not in log.read_text(), log.read_text()


def _real_tmux(*args, sock):
    return subprocess.run(["tmux", "-L", sock, *args], capture_output=True, text=True, timeout=20)


def test_real_tmux_a_live_heartbeat_does_not_make_a_dead_run_look_alive():
    """The shim cannot model prefix matching, which is exactly what broke this."""
    if not shutil.which("tmux"):
        return
    sock = f"impossible-test-{os.getpid()}"
    try:
        assert _real_tmux("new-session", "-d", "-s", "impossible-os-run-x", "sleep 60", sock=sock).returncode == 0
        assert _real_tmux("has-session", "-t", "impossible-os-run", sock=sock).returncode == 0, \
            "the control: a bare name matches by prefix"
        assert _real_tmux("has-session", "-t", "=impossible-os-run", sock=sock).returncode != 0
        assert _real_tmux("has-session", "-t", "=impossible-os-run-x", sock=sock).returncode == 0
        text = (REPO / "scripts/overnight/run-common.sh").read_text()
        assert "RUN_HEARTBEAT_SESSION:-impossible-os-heartbeat" in text
        for rel in ("scripts/run.sh", "scripts/overnight/heartbeat.sh"):
            assert '-t "$RUN_SESSION"' not in (REPO / rel).read_text(), rel
    finally:
        _real_tmux("kill-server", sock=sock)


def test_refusal_the_run_cannot_stop_itself():
    r = subprocess.run(["bash", str(REPO / "scripts/run.sh"), "stop"], capture_output=True, text=True,
                       env={**os.environ, "OVERNIGHT_SEQUENCER_RUN": "1"}, timeout=30)
    assert r.returncode == 1 and "cannot stop itself" in r.stderr, r
    import run_phase_guard as g
    assert g._is_self_teardown("bash scripts/run.sh stop")


def test_refusal_every_frozen_file_is_refused_through_the_whole_path():
    import gate
    import run_phase_guard as g
    state = {"active": True, "phase": "SECTIONS"}
    os.environ["OVERNIGHT_SEQUENCER_RUN"] = "1"
    try:
        for rel in sorted(gate.FROZEN):
            target = str(REPO / rel)
            allow, msg = g.evaluate("Edit", {"file_path": target}, state, armed=True,
                                    headless=True)
            assert not allow and msg.startswith("[SEQ-CONTROL-PLANE]"), rel
        # The rest of the machinery is the run's to repair.
        allow, _ = g.evaluate("Edit", {"file_path": str(REPO / ".claude/hooks/section_commit_gate.py")},
                              state, armed=True, headless=True)
        assert allow
    finally:
        del os.environ["OVERNIGHT_SEQUENCER_RUN"]


def test_a_stalled_idle_session_is_told_to_diagnose():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=4000)
        _once(root, {**env, "STALLED": "1"})
        calls = log.read_text()
        assert "find out why" in calls and "Continue the run." not in calls, calls


def test_refusal_a_stopped_run_is_not_restarted():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        (root / ".claude/state/sequencer-armed").unlink()
        _once(root, env)
        assert not log.exists() or "new-session" not in log.read_text()
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        (root / ".claude/state/sequencer-fixpoint").write_text("done\n")
        _once(root, env)
        assert not log.exists() or "new-session" not in log.read_text()


def _autostart_fixture(d):
    """A copy of the run's scripts with tmux and systemctl as logging shims."""
    root, log, env = _fixture(d, alive=False)
    for rel in ("scripts/run.sh", "scripts/overnight/skill_denies.py",
                ".claude/hooks/run_phase_guard.py", ".claude/settings.json"):
        (root / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, root / rel)
    bindir = pathlib.Path(d) / "bin"
    sysctl = bindir / "systemctl"
    sysctl.write_text('#!/bin/bash\necho "systemctl $*" >> "$LOG"\nexit 0\n')
    sysctl.chmod(sysctl.stat().st_mode | stat.S_IEXEC)
    claude = bindir / "claude"
    claude.write_text("#!/bin/bash\nexit 0\n")
    claude.chmod(claude.stat().st_mode | stat.S_IEXEC)
    units = pathlib.Path(d) / "units"
    return root, log, {**env, "RUN_SYSTEMD_DIR": str(units)}, units


def _autostart(root, env):
    r = subprocess.run(["bash", "scripts/run.sh", "autostart"], cwd=root, env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r
    return r


def test_autostart_resumes_a_live_run_and_installs_the_boot_service():
    with tempfile.TemporaryDirectory() as d:
        root, log, env, units = _autostart_fixture(d)
        _autostart(root, env)
        calls = log.read_text()
        assert "new-session -d -s impossible-os-run" in calls and "--resume abc" in calls, calls
        unit = (units / "impossible-os-run.service").read_text()
        assert "RemainAfterExit=yes" in unit, "the tmux server must outlive ExecStart"
        assert f'ExecStart=/bin/bash "{root}/scripts/run.sh" autostart' in unit, unit
        assert f'Environment="PATH={env["PATH"]}"' in unit, unit
        assert "systemctl --user enable impossible-os-run.service" in calls, calls


def test_refusal_start_without_claude_on_path_does_not_claim_started():
    """A desktop shortcut runs a non-login bash with no ~/.local/bin: the pane died at once
    while `start` printed "started" (2026-11-09)."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _autostart_fixture(d)
        (pathlib.Path(d) / "bin/claude").unlink()
        tools = pathlib.Path(d) / "tools"
        tools.mkdir()
        for name in ("tmux", "systemctl", "git", "python3", "clang-19", "nasm", "ld.lld-19",
                     "bash", "awk", "date", "rm", "mkdir", "cat", "mktemp", "cmp", "mv", "sed"):
            src = pathlib.Path(d) / "bin" / name
            src = src if src.exists() else shutil.which(name)
            if src:
                (tools / name).symlink_to(src)
        r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root,
                           env={**env, "PATH": str(tools)}, capture_output=True, text=True, timeout=60)
        assert r.returncode == 1 and "REFUSED: claude is not on PATH" in r.stderr, r
        assert "started" not in r.stdout, r
        assert not log.exists() or "new-session" not in log.read_text()


def test_refusal_autostart_leaves_a_stopped_or_finished_run_down():
    with tempfile.TemporaryDirectory() as d:
        root, log, env, units = _autostart_fixture(d)
        (root / ".claude/state/sequencer-armed").unlink()
        assert "no live run" in _autostart(root, env).stdout
        assert not log.exists() or "new-session" not in log.read_text()
    with tempfile.TemporaryDirectory() as d:
        root, log, env, units = _autostart_fixture(d)
        (root / ".claude/state/sequencer-fixpoint").write_text("done\n")
        assert "no live run" in _autostart(root, env).stdout
        assert not log.exists() or "new-session" not in log.read_text()


def test_refusal_autostart_leaves_a_finished_bounded_run_down():
    """A bounded run that shipped its sections keeps its marker, so the bound must be read."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, units = _autostart_fixture(d)
        (root / ".claude/hooks/run_phase_guard.py").write_text(
            "import sys\nsys.exit(0 if sys.argv[1:] == ['ship-limit-reached'] else 1)\n")
        assert "no live run" in _autostart(root, env).stdout
        assert not log.exists() or "new-session" not in log.read_text()


def test_the_boot_service_escapes_systemd_specifiers():
    """A `%` or `$` passed through raw would be expanded by systemd at boot."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, units = _autostart_fixture(d)
        weird = str(pathlib.Path(d) / "x%h$Y")
        _autostart(root, {**env, "PATH": f"{env['PATH']}:{weird}"})
        unit = (units / "impossible-os-run.service").read_text()
        assert "x%%h$Y" in unit and "x%h$Y" not in unit.replace("%%", ""), unit


def _stop(armed=True, fixpoint=False, oracle="NEEDS_WORK", rollover=False):
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        g.ARMED_MARKER = root / "armed"
        g.FIXPOINT_SENTINEL = root / "fix"
        g.STATE_PATH = root / "state.json"
        if armed:
            g.ARMED_MARKER.write_text("x")
        if fixpoint:
            g.FIXPOINT_SENTINEL.write_text("x")
        g._live_oracle_status = lambda: oracle
        g.repo_root = lambda: root
        g.save_state({"active": True, "rollover": {"pending": rollover, "epoch": time.time()}})
        os.environ["OVERNIGHT_SEQUENCER_RUN"] = "1"
        try:
            return g.handle_stop()
        finally:
            del os.environ["OVERNIGHT_SEQUENCER_RUN"]


def ROW(n, status):
    return f"| s | {n} | Section {n} | none | [{status}] |\n"


def _bounded(d):
    root = pathlib.Path(d)
    def git(*a):
        subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@t", *a],
                       check=True, capture_output=True)
    git("init", "-q")
    origin = root / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", str(origin)], check=True)
    (root / ".gitignore").write_text("origin.git\n.claude/\n")
    (root / "todo").mkdir()
    (root / "todo/T.md").write_text(ROW(1, " "))
    git("add", "-A")
    git("commit", "-qm", "start")
    branch = subprocess.run(["git", "-C", str(root), "branch", "--show-current"],
                            capture_output=True, text=True).stdout.strip()
    git("remote", "add", "origin", str(origin))
    git("push", "-q", "-u", "origin", branch)
    start = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                           capture_output=True, text=True).stdout.strip()
    (root / ".claude/state").mkdir(parents=True)
    (root / ".claude/state/run-ship-limit").write_text(f"1 {start}\n")
    return root, git


def test_a_bounded_run_stops_only_once_the_section_is_shipped_and_pushed():
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root, git = _bounded(d)
        assert not g.ship_limit_reached(root), "nothing shipped yet"
        (root / "todo/T.md").write_text(ROW(1, "/") + "> **Verified:** a\n")
        git("add", "-A")
        git("commit", "-qm", "work in progress")
        git("push", "-q")
        assert not g.ship_limit_reached(root), "a row in progress is not a ship"
        (root / "todo/T.md").write_text(ROW(1, "x") + "> **Verified:** a\n> **Quality reviewed:** b\n")
        git("add", "-A")
        git("commit", "-qm", "ship")
        assert not g.ship_limit_reached(root), "not pushed yet"
        git("push", "-q")
        assert g.ship_limit_reached(root)


def test_git_colour_settings_do_not_hide_a_ship():
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root, git = _bounded(d)
        git("config", "color.ui", "always")
        (root / "todo/T.md").write_text(ROW(1, "x"))
        git("add", "-A")
        git("commit", "-qm", "ship")
        git("push", "-q")
        assert g.ship_limit_reached(root)


def test_refusal_correcting_a_stamp_ships_nothing():
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root, git = _bounded(d)
        (root / "todo/T.md").write_text(ROW(1, "x") + "> **Quality reviewed:** old\n")
        git("add", "-A")
        git("commit", "-qm", "before the run")
        git("push", "-q")
        start = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                               capture_output=True, text=True).stdout.strip()
        (root / ".claude/state/run-ship-limit").write_text(f"1 {start}\n")
        (root / "todo/T.md").write_text(ROW(1, "x") + "> **Quality reviewed:** corrected\n")
        git("add", "-A")
        git("commit", "-qm", "correct a stamp")
        git("push", "-q")
        assert not g.ship_limit_reached(root)


def test_refusal_editing_a_shipped_row_is_not_a_ship():
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root, git = _bounded(d)
        (root / "todo/T.md").write_text(ROW(1, "x"))
        git("add", "-A")
        git("commit", "-qm", "shipped earlier")
        git("push", "-q")
        start = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                               capture_output=True, text=True).stdout.strip()
        (root / ".claude/state/run-ship-limit").write_text(f"1 {start}\n")
        (root / "todo/T.md").write_text(ROW(1, "x").replace("Section 1", "Renamed"))
        git("add", "-A")
        git("commit", "-qm", "rename the row")
        git("push", "-q")
        assert not g.ship_limit_reached(root)


def test_a_reopened_section_shipping_again_reaches_the_bound():
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root, git = _bounded(d)
        (root / "todo/T.md").write_text(ROW(1, "/") + "> **Quality reviewed:** august\n")
        git("add", "-A")
        git("commit", "-qm", "reopened")
        git("push", "-q")
        start = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                               capture_output=True, text=True).stdout.strip()
        (root / ".claude/state/run-ship-limit").write_text(f"1 {start}\n")
        (root / "todo/T.md").write_text(ROW(1, "x") + "> **Quality reviewed:** november\n")
        git("add", "-A")
        git("commit", "-qm", "ship again")
        git("push", "-q")
        assert g.ship_limit_reached(root)


def test_rows_in_both_real_layouts_are_read():
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import ship_count
    badge = ("+++ b/todo/a/TODO-04.md\n"
             "-| \u2b50  |  56   | Fork publication | \u00a749 |  [/]   |\n"
             "+| \u2b50  |  56   | Fork publication | \u00a749 |  [x]   |\n")
    numeric_first = ("+++ b/todo/b/TODO-14.md\n"
                     "-| 6 | Late-phase harness | \u00a75 | [ ] |\n"
                     "+| 6 | Late-phase harness | \u00a75 | [x] |\n")
    assert ship_count.ships_in_diff(badge) == 1
    assert ship_count.ships_in_diff(numeric_first) == 1
    # REFUSAL: a table row with no section number or no status is not a section.
    assert ship_count.ships_in_diff("+++ b/todo/c.md\n-| a | b | [ ] |\n+| a | b | [x] |\n") == 0


def test_a_section_reopened_and_shipped_inside_the_run_counts():
    # Review, 2026-11-08: endpoints show [x] at both ends and read no ship.
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root, git = _bounded(d)
        (root / "todo/T.md").write_text(ROW(1, "x"))
        git("add", "-A")
        git("commit", "-qm", "shipped before the run")
        git("push", "-q")
        start = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                               capture_output=True, text=True).stdout.strip()
        (root / ".claude/state/run-ship-limit").write_text(f"1 {start}\n")
        for status, msg in (("/", "reopen"), ("x", "ship again")):
            (root / "todo/T.md").write_text(ROW(1, status))
            git("add", "-A")
            git("commit", "-qm", msg)
        git("push", "-q")
        assert g.ship_limit_reached(root)


def test_the_real_first_run_counts_as_one_ship():
    """Known answer: the 2026-11-08 bounded run shipped TODO-04 s56 between these."""
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import ship_count
    probe = subprocess.run(["git", "-C", str(REPO), "cat-file", "-e", "200486a0b"],
                           capture_output=True)
    if probe.returncode == 0:
        assert ship_count.ships_between(REPO, "6b2eae2ac", "200486a0b") == 1


def test_refusal_an_unbounded_run_or_a_bad_limit_never_reads_as_reached():
    import run_phase_guard as g
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        assert not g.ship_limit_reached(root)
        (root / ".claude/state").mkdir(parents=True)
        (root / ".claude/state/run-ship-limit").write_text("garbage\n")
        assert not g.ship_limit_reached(root)


def test_the_bound_reaches_the_prompt_and_only_when_set():
    common = (REPO / "scripts/overnight/run-common.sh").read_text()
    assert 'prompt="$prompt$(run_limit_note)"' in common
    run = (REPO / "scripts/run.sh").read_text()
    start = run[run.index("  start)"):run.index("  attach)")]
    assert 'rm -f .claude/state/sequencer-fixpoint "$RUN_SHIP_LIMIT"' not in start, \
        "a restart must keep the run's bound"
    assert "keeping this run's bound" in start
    stop = run[run.index("  stop)"):]
    assert 'rm -f "$RUN_MARKER" "$RUN_SHIP_LIMIT"' in stop, "an old limit must not bound the next run"
    r = subprocess.run(["bash", str(REPO / "scripts/run.sh"), "start", "--ships", "0"],
                       capture_output=True, text=True, timeout=60,
                       env={**os.environ, "RUN_SESSION": "no-such-test-session"})
    assert r.returncode == 2 and "usage" in r.stderr, r


def test_every_start_and_restart_begins_with_the_goal():
    """Operator decision 2026-11-09: the run always starts with this goal."""
    out = subprocess.run(["bash", "-c", '. scripts/overnight/run-common.sh; '
                          'printf "%s\\n%s\\n%s" "$RUN_GOAL" "$RUN_PROMPT" "$RUN_RESUME_PROMPT"'],
                         cwd=REPO, capture_output=True, text=True, timeout=30, check=True).stdout
    goal, fresh, resume = out.split("\n")
    assert "rivals Windows and Linux" in goal and "verified fixpoint" in goal, goal
    assert "Operating Mandate in CLAUDE.md" in goal, goal
    mandate = (REPO / "CLAUDE.md").read_text()
    assert "## Operating Mandate" in mandate and "Autonomy never lowers the proof" in mandate
    assert fresh.startswith(goal) and resume.startswith(goal), (fresh, resume)
    # The prompt is spliced into a double-quoted tmux command line.
    assert not any(c in goal for c in '"$`\\'), goal


def test_no_skill_tells_a_session_to_ask_the_operator():
    """Operating Mandate 2026-11-10: skills decide and record. On 2026-11-11 five skills still
    said to ask or wait for sign-off, a day after the mandate landed in CLAUDE.md."""
    phrases = ("ask the user", "asks the user", "ask user", "escalate to the user",
               "user sign-off", "wait for approval", "ask the operator")
    hits = [f"{p.relative_to(REPO)}:{n}: {phrase}"
            for p in sorted((REPO / ".claude/skills").rglob("*.md"))
            if "incidents" not in p.name
            for n, line in enumerate(p.read_text().lower().splitlines(), 1)
            for phrase in phrases if phrase in line]
    assert not hits, "\n".join(hits)


def test_stop_guard_holds_the_session_until_the_work_is_done():
    assert _stop() == 2
    # A verified rollover used to end the session for a relaunch. Nothing relaunches now.
    assert _stop(rollover=True) == 2
    assert _stop(fixpoint=True) == 0
    assert _stop(armed=False) == 0
    assert _stop(oracle="DONE") == 0
    assert _stop(oracle="BLOCKED") == 0


def test_the_desktop_shortcuts_attach_with_the_keyboard_on():
    text = (REPO / "scripts/run-desktop.sh").read_text()
    assert "$RUN watch" not in text, "a shortcut that attaches read-only cannot talk to the run"
    assert text.count("exec $RUN attach") == 3, text
    subprocess.run(["bash", "-n", str(REPO / "scripts/run-desktop.sh")], check=True)


def test_the_desktop_shortcuts_target_the_terminal_alias_that_survives_updates():
    # Get-Command resolves wt.exe to the versioned package folder, which a Windows Terminal
    # update removes: on 2026-11-14 the shortcuts pointed at 1.25.2733.0 after the update to 1.25.3131.0.
    text = (REPO / "scripts/run-desktop.sh").read_text()
    assert "Get-Command wt.exe" not in text, "that path dies with the next Windows Terminal update"
    assert r"Microsoft\WindowsApps\wt.exe" in text, "target the per-user app execution alias"


def test_run_script_shape():
    text = (REPO / "scripts/run.sh").read_text()
    for verb in ("start)", "attach)", "watch)", "status)", "stop)", "autostart)"):
        assert verb in text, verb
    subprocess.run(["bash", "-n", str(REPO / "scripts/run.sh")], check=True)


def _agy_autostart_fixture(d):
    root, log, env, units = _autostart_fixture(d)
    bindir = pathlib.Path(d) / "bin"
    (bindir / "claude").unlink()
    agy = bindir / "agy"
    agy.write_text("#!/bin/bash\nexit 0\n")
    agy.chmod(agy.stat().st_mode | stat.S_IEXEC)
    (root / ".agents").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".agents/hooks.json", root / ".agents/hooks.json")
    shutil.copy(REPO / ".agents/skills.json", root / ".agents/skills.json")
    (root / ".claude/state/run-session-id").unlink(missing_ok=True)
    return root, log, env, units


def test_agy_start_resume_engine_switch_and_refusals():
    import run_phase_guard as g
    assert g._is_self_teardown("pkill agy")
    assert g._is_self_teardown("killall claude")

    # 1. Fresh agy start launches agy in tmux with OVERNIGHT_SEQUENCER_RUN=1 and persists run-engine.
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _agy_autostart_fixture(d)
        r = subprocess.run(["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root, env=env,
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == 0 and "started (agy)" in r.stdout, r
        assert (root / ".claude/state/run-engine").read_text(encoding="utf-8").strip() == "agy"
        calls = log.read_text()
        assert "new-session" in calls and "agy --model=" in calls and "--prompt-interactive=" in calls, calls
        assert "OVERNIGHT_SEQUENCER_RUN=1" in calls and "RUN_ENGINE=agy" in calls, calls
        assert "--effort=" not in calls, "default Neon model carries effort in model id"

    # 2. Dead agy session with captured conversationId + transcript resumes via --conversation=<id>.
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _agy_autostart_fixture(d)
        (root / ".claude/state/run-engine").write_text("agy\n", encoding="utf-8")
        (root / ".claude/state/run-session-id").write_text("conv-12345678\n", encoding="utf-8")
        tfile = pathlib.Path(d) / "transcripts" / "conv-12345678.jsonl"
        tfile.write_text("{}\n", encoding="utf-8")
        os.utime(tfile, (time.time() - 60, time.time() - 60))
        _once(root, env)
        calls = log.read_text()
        assert "new-session" in calls and "--conversation=conv-12345678" in calls, calls

    # 3. Missing agy binary on PATH refuses cleanly without claiming started.
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _agy_autostart_fixture(d)
        (pathlib.Path(d) / "bin/agy").unlink()
        tools = pathlib.Path(d) / "tools"
        tools.mkdir()
        for name in ("tmux", "systemctl", "git", "python3", "clang-19", "nasm", "ld.lld-19",
                     "bash", "awk", "date", "rm", "mkdir", "cat", "mktemp", "cmp", "mv", "sed", "tr"):
            src = pathlib.Path(d) / "bin" / name
            src = src if src.exists() else shutil.which(name)
            if src:
                (tools / name).symlink_to(src)
        r = subprocess.run(["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
                           env={**env, "PATH": str(tools)}, capture_output=True, text=True, timeout=60)
        assert r.returncode == 1 and "REFUSED: agy is not on PATH" in r.stderr, r
        assert not log.exists() or "new-session" not in log.read_text()

    # 4. Orchestrator model paired with RUN_EFFORT is refused; switching engine clears stale session id.
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _agy_autostart_fixture(d)
        (root / ".claude/state/run-engine").write_text("claude\n", encoding="utf-8")
        (root / ".claude/state/run-session-id").write_text("claude-uuid-1234\n", encoding="utf-8")
        r_orch = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
            env={**env, "RUN_MODEL": "gemini-pro-orchestrator-neon", "RUN_EFFORT": "high"},
            capture_output=True, text=True, timeout=60,
        )
        assert r_orch.returncode == 2 and "rejects --effort" in r_orch.stderr, r_orch
        r_switch = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
            env=env, capture_output=True, text=True, timeout=60,
        )
        assert r_switch.returncode == 0, r_switch
        switch_calls = log.read_text()
        assert "--conversation=claude-uuid-1234" not in switch_calls, switch_calls
        assert "kill-session -t =impossible-os-heartbeat" in switch_calls, switch_calls

        # Pre-upgrade dead run without run-engine still defaults prev_engine to claude on switch.
        (root / ".claude/state/run-engine").unlink()
        (root / ".claude/state/run-session-id").write_text("claude-legacy-5678\n", encoding="utf-8")
        log.write_text("")
        r_pre = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
            env=env, capture_output=True, text=True, timeout=60,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        assert r_pre.returncode == 0, r_pre
        pre_calls = log.read_text()
        assert "--conversation=claude-legacy-5678" not in pre_calls, pre_calls
        assert "kill-session -t =impossible-os-heartbeat" in pre_calls, pre_calls

    # 5. Live session refuses mismatched --engine switch without touching run-engine or run-session-id.
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _agy_autostart_fixture(d)
        (root / ".claude/state/run-engine").write_text("claude\n", encoding="utf-8")
        (root / ".claude/state/run-session-id").write_text("claude-live-1234\n", encoding="utf-8")
        r_live = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
            env={**env, "SESSION_RC": "0"}, capture_output=True, text=True, timeout=60,
        )
        assert r_live.returncode == 2 and "already alive on 'claude'" in r_live.stderr, r_live
        assert (root / ".claude/state/run-engine").read_text(encoding="utf-8").strip() == "claude"
        assert (root / ".claude/state/run-session-id").read_text(encoding="utf-8").strip() == "claude-live-1234"

        # Missing/empty run-engine on a pre-upgrade live tmux session defaults to claude and refuses agy.
        no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        (root / ".claude/state/run-engine").unlink()
        r_legacy = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy", "--ships", "2"], cwd=root,
            env={**env, "SESSION_RC": "0"}, capture_output=True, text=True, timeout=60,
            creationflags=no_win,
        )
        assert r_legacy.returncode == 2 and "already alive on 'claude'" in r_legacy.stderr, r_legacy
        assert (root / ".claude/state/run-session-id").read_text(encoding="utf-8").strip() == "claude-live-1234"
        assert not (root / ".claude/state/run-ship-limit").exists()

        # Matching-engine live session accepts --ships N once and preserves an existing bound.
        r_live_ships = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--ships", "2"], cwd=root,
            env={**env, "SESSION_RC": "0"}, capture_output=True, text=True, timeout=60,
            creationflags=no_win,
        )
        assert r_live_ships.returncode == 0 and "already running" in r_live_ships.stdout, r_live_ships
        assert (root / ".claude/state/run-ship-limit").read_text(encoding="utf-8").startswith("2 "), (
            (root / ".claude/state/run-ship-limit").read_text(encoding="utf-8")
        )
        r_live_keep = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--ships", "5"], cwd=root,
            env={**env, "SESSION_RC": "0"}, capture_output=True, text=True, timeout=60,
            creationflags=no_win,
        )
        assert r_live_keep.returncode == 0 and "keeping this run's bound: 2 section(s)" in r_live_keep.stdout, r_live_keep
        assert (root / ".claude/state/run-ship-limit").read_text(encoding="utf-8").startswith("2 ")

    # 6. Malformed run-session-id is refused rather than interpolated, and launch uses `--` argv passing.
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _agy_autostart_fixture(d)
        (root / ".claude/state/run-engine").write_text("agy\n", encoding="utf-8")
        (root / ".claude/state/run-session-id").write_text("bad;touch /tmp/pwn\n", encoding="utf-8")
        r_bad = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
            env=env, capture_output=True, text=True, timeout=60,
        )
        assert r_bad.returncode == 2 and "REFUSED: invalid session id" in r_bad.stderr, r_bad
        assert not log.exists() or "new-session" not in log.read_text()

        (root / ".claude/state/run-session-id").unlink()
        r_ok = subprocess.run(
            ["bash", "scripts/run.sh", "start", "--engine", "agy"], cwd=root,
            env=env, capture_output=True, text=True, timeout=60,
        )
        assert r_ok.returncode == 0 and "-- agy --model=" in log.read_text(), (r_ok, log.read_text())



def test_stop_fails_while_a_runner_session_survives_its_kill():
    """run.sh stop reports success only once both its sessions are gone: a kill that leaves a session
    (here, a tmux whose kill does nothing) is a failed stop the caller retries."""
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=True)                 # has-session always succeeds
        for rel in ("scripts/run.sh", ".claude/hooks/run_phase_guard.py"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO / rel, root / rel)
        r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root,
                           env={**env, "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")},
                           capture_output=True, text=True, timeout=30, creationflags=no_win)
        assert r.returncode == 1 and "survived its kill" in r.stderr, (r.returncode, r.stdout, r.stderr)
        assert "stopped." not in r.stdout



def test_a_retried_stop_clears_a_phase_its_interrupted_stop_left_active():
    """An interrupted stop killed both sessions and removed the marker but not the phase: the retry, with
    nothing left running, still clears it. A clear that fails fails the stop."""
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)                # both sessions already gone
        for rel in ("scripts/run.sh", ".claude/hooks/run_phase_guard.py"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO / rel, root / rel)
        (root / ".claude/state/sequencer-armed").unlink()        # the marker went with the first stop
        seq = root / ".claude/state/sequencer-run.json"
        seq.write_text('{"active": true, "phase": "SECTIONS"}\n')
        stop_env = {**env, "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")}
        r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root, env=stop_env,
                           capture_output=True, text=True, timeout=30, creationflags=no_win)
        assert r.returncode == 0, r.stderr
        assert '"active": true' not in seq.read_text(), seq.read_text()
        seq.write_text('{"active": true, "phase": "SECTIONS"}\n')
        (root / ".claude/hooks/run_phase_guard.py").write_text("import sys\nsys.exit(1)\n")
        r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root, env=stop_env,
                           capture_output=True, text=True, timeout=30, creationflags=no_win)
        assert r.returncode == 1 and "could not clear the run phase" in r.stderr, (r.returncode, r.stderr)


def test_stop_refuses_from_a_shell_without_tmux():
    """Without a tmux client every session query fails and would read as "gone": stop refuses first and
    keeps the run's marker."""
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=True)
        shutil.copy(REPO / "scripts/run.sh", root / "scripts/run.sh")
        shim = pathlib.Path(d) / "no-tmux-bin"                 # every tool on PATH except tmux
        shim.mkdir()
        keep = []
        for p in os.environ["PATH"].split(os.pathsep):
            if not (pathlib.Path(p) / "tmux").exists():
                keep.append(p)
                continue
            for tool in pathlib.Path(p).iterdir():
                if tool.name != "tmux" and not (shim / tool.name).exists():
                    (shim / tool.name).symlink_to(tool)
        no_tmux = os.pathsep.join([str(shim), *keep])
        r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root,
                           env={**env, "PATH": no_tmux, "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")},
                           capture_output=True, text=True, timeout=30, creationflags=no_win)
        assert r.returncode == 1 and "tmux is not on PATH" in r.stderr, (r.returncode, r.stderr)
        assert (root / ".claude/state/sequencer-armed").exists()



def test_stop_reaches_the_run_by_the_identity_its_start_recorded():
    """The run's identity (tmux server and session names) is the one its start recorded: a stop from a
    shell on another server and without the start's RUN_SESSION overrides still stops both sessions,
    instead of finding nothing there and reporting success."""
    real = shutil.which("tmux")
    if not real:
        return                                        # no tmux on this host: nothing to start a run on
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=True)
        for rel in ("scripts/run.sh", ".claude/hooks/run_phase_guard.py"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO / rel, root / rel)
        sock = pathlib.Path(d) / "run-server.sock"
        loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
        env = {**{k: v for k, v in env.items() if k != "TMUX"}, "PATH": os.environ["PATH"],
               "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock"), "TMUX_TMPDIR": str(pathlib.Path(d) / "default-server")}
        (pathlib.Path(d) / "default-server").mkdir()
        try:
            for name in ("custom-run", "custom-heartbeat"):
                subprocess.run([real, "-S", str(sock), "new-session", "-d", "-s", name, "-e",
                                f"IMPOSSIBLE_OS_PRIMARY_ROOT={root}", loop], check=True, timeout=30)
            (root / ".claude/state/run-identity").write_text(f"{sock}\ncustom-run\ncustom-heartbeat\n")
            env = {k: v for k, v in env.items() if k not in ("RUN_SESSION", "RUN_HEARTBEAT_SESSION")}
            r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root, env=env,
                               capture_output=True, text=True, timeout=60, creationflags=no_win)
            assert r.returncode == 0, (r.stdout, r.stderr)
            for name in ("custom-run", "custom-heartbeat"):
                assert subprocess.run([real, "-S", str(sock), "has-session", "-t", f"={name}"],
                                      capture_output=True, timeout=30).returncode != 0, name
            assert not (root / ".claude/state/run-identity").exists()
        finally:
            subprocess.run([real, "-S", str(sock), "kill-server"], capture_output=True, timeout=30)


def test_a_stop_that_cannot_tell_who_owns_the_phase_fails_and_its_retry_clears_it():
    """Whether the four-lane orchestrator owns the run phase cannot be told while its lane lock is held:
    the stop fails and keeps the phase, and the retry, once it can tell, clears it."""
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        for rel in ("scripts/run.sh", "scripts/lanes.py", ".claude/hooks/run_phase_guard.py"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO / rel, root / rel)
        subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=30)
        seq = root / ".claude/state/sequencer-run.json"
        seq.write_text('{"active": true, "phase": "SECTIONS"}\n')
        stop_env = {**env, "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")}
        lock = pathlib.Path(env["XDG_STATE_HOME"]) / "impossible-os/lanes/locks/main.lock"
        lock.parent.mkdir(parents=True, exist_ok=True)
        holder = subprocess.Popen(["flock", str(lock), "sleep", "60"], start_new_session=True)
        try:
            time.sleep(0.5)
            r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root, env=stop_env,
                               capture_output=True, text=True, timeout=120, creationflags=no_win)
            assert r.returncode == 1 and "cannot tell whether the four-lane orchestrator" in r.stderr, (r.returncode, r.stderr)
            assert '"active": true' in seq.read_text()
        finally:
            os.killpg(holder.pid, signal.SIGKILL)
            holder.wait(timeout=10)
        r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root, env=stop_env,
                           capture_output=True, text=True, timeout=120, creationflags=no_win)
        assert r.returncode == 0, r.stderr
        assert '"active": true' not in seq.read_text()



def test_a_launch_records_its_tmux_server_before_it_creates_the_writer():
    """The run's server is recorded before run_launch creates anything there, and the writer is created
    on that explicit server: a start interrupted right after creating its writer has already said where
    it is (here new-session itself fails, standing in for that interruption)."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        sock = pathlib.Path(d) / "operator-server.sock"
        stub = pathlib.Path(d) / "bin" / "tmux"
        stub.write_text('#!/bin/bash\necho "tmux $*" >> "$LOG"\ncase " $* " in *" new-session "*) exit 1;; esac\nexit 0\n')
        probe = ". scripts/overnight/run-common.sh; RUN_ENGINE=claude; run_apply_engine_defaults; run_launch fresh; echo rc=$?"
        r = subprocess.run(["bash", "-c", probe], cwd=root, env={**env, "TMUX": f"{sock},4242,0"},
                           capture_output=True, text=True, timeout=60)
        assert "rc=0" not in r.stdout, (r.stdout, r.stderr)
        assert (root / ".claude/state/run-identity").read_text().split("\n")[0] == str(sock)
        created = [ln for ln in log.read_text().splitlines() if " new-session " in f" {ln} "]
        assert created and all(ln.startswith(f"tmux -S {sock} ") for ln in created), created



def test_start_settles_its_identity_before_any_ownership_check():
    """The recorded server is gone and the caller's server B already holds another checkout's heartbeat
    under the run's name: start settles its identity (server B) first, so the ownership check looks at B
    and refuses, instead of checking the dead server, passing, and accepting the foreign heartbeat."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _autostart_fixture(d)
        sock_b = pathlib.Path(d) / "server-b.sock"
        (root / ".claude/state/run-identity").write_text(f"{pathlib.Path(d) / 'gone.sock'}\nimpossible-os-run\nimpossible-os-heartbeat\n")
        (root / ".claude/state/run-tmux-socket").write_text(f"{pathlib.Path(d) / 'gone.sock'}\n")   # an older layout
        stub = pathlib.Path(d) / "bin" / "tmux"
        stub.write_text(
            '#!/bin/bash\necho "tmux $*" >> "$LOG"\n'
            f'srv=default; if [ "$1" = -S ]; then srv="$2"; shift 2; fi\n'
            f'if [ "$srv" = {str(sock_b)!r} ]; then\n'
            '  case "$1:$*" in\n'
            '    has-session:*=impossible-os-heartbeat*) exit 0;;\n'
            '    show-environment:*) echo "IMPOSSIBLE_OS_PRIMARY_ROOT=/elsewhere/other-checkout"; exit 0;;\n'
            '  esac\n'
            'fi\n'
            'case "$1" in has-session) echo "can\'t find session: x" >&2; exit 1;; esac\nexit 0\n')
        r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root,
                           env={**env, "TMUX": f"{sock_b},4242,0", "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")},
                           capture_output=True, text=True, timeout=60)
        assert r.returncode != 0 and "belongs to" in r.stderr, (r.returncode, r.stdout, r.stderr)
        assert "new-session" not in log.read_text()



def _real_tmux_env(d, env):
    """env with real tmux on PATH and a private default server (no stub, no caller's $TMUX)."""
    (pathlib.Path(d) / "default-server").mkdir(exist_ok=True)
    return {**{k: v for k, v in env.items() if k not in ("TMUX", "RUN_SESSION", "RUN_HEARTBEAT_SESSION")},
            "PATH": os.environ["PATH"], "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock"),
            "TMUX_TMPDIR": str(pathlib.Path(d) / "default-server")}


def test_stop_reads_the_identity_after_it_takes_the_lock():
    """A start holding the main-runner lock records a new identity (another server, custom names) while a
    stop waits for the lock: the stop uses the identity as it stands once it has the lock."""
    real = shutil.which("tmux")
    if not real:
        return                                        # no tmux on this host
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, alive=False)
        for rel in ("scripts/run.sh", ".claude/hooks/run_phase_guard.py"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO / rel, root / rel)
        env = _real_tmux_env(d, env)
        sock = pathlib.Path(d) / "new-server.sock"
        loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
        holder = subprocess.Popen(["flock", env["RUN_MAIN_LOCK"], "sleep", "60"], start_new_session=True)
        stop = None
        try:
            time.sleep(0.5)
            stop = subprocess.Popen(["bash", "scripts/run.sh", "stop"], cwd=root, env=env, start_new_session=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, creationflags=no_win)
            time.sleep(1.5)                           # the stop has sourced its old identity and waits
            for name in ("late-run", "late-heartbeat"):
                subprocess.run([real, "-S", str(sock), "new-session", "-d", "-s", name, "-e",
                                f"IMPOSSIBLE_OS_PRIMARY_ROOT={root}", loop], check=True, timeout=30)
            (root / ".claude/state/run-identity").write_text(f"{sock}\nlate-run\nlate-heartbeat\n")
            os.killpg(holder.pid, signal.SIGKILL)
            holder.wait(timeout=10)
            out, err = stop.communicate(timeout=60)
            assert stop.returncode == 0, (out, err)
            for name in ("late-run", "late-heartbeat"):
                assert subprocess.run([real, "-S", str(sock), "has-session", "-t", f"={name}"],
                                      capture_output=True, timeout=30).returncode != 0, name
        finally:
            if holder.poll() is None:
                os.killpg(holder.pid, signal.SIGKILL)
                holder.wait(timeout=10)
            if stop is not None and stop.poll() is None:
                os.killpg(stop.pid, signal.SIGKILL)
                stop.wait(timeout=10)
            subprocess.run([real, "-S", str(sock), "kill-server"], capture_output=True, timeout=30)


def test_a_lane_session_is_never_taken_for_the_runner():
    """A start asked to use a live four-lane writer's session name is refused and records no identity,
    and a stop pointed at that name (an identity left by an older start) refuses rather than killing the
    lane writer."""
    real = shutil.which("tmux")
    if not real:
        return                                        # no tmux on this host
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _autostart_fixture(d)
        subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=30)
        env = _real_tmux_env(d, env)
        lane_sess = "impossible-os-lane-1-20261129000000-abcd"
        loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
        subprocess.run(["tmux", "new-session", "-d", "-s", lane_sess, "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={root}",
                        "-e", "IMPOSSIBLE_OS_LANE_PROC=writer:lane-1:feedfacefeedface", loop], check=True, timeout=30, env=env)
        try:
            r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root, env={**env, "RUN_SESSION": lane_sess},
                               capture_output=True, text=True, timeout=60)
            assert r.returncode != 0 and "four-lane lane session" in r.stderr, (r.returncode, r.stderr)
            assert not (root / ".claude/state/run-identity").exists()
            sock = f"{env['TMUX_TMPDIR']}/tmux-{os.getuid()}/default"
            (root / ".claude/state/run-identity").write_text(f"{sock}\n{lane_sess}\nimpossible-os-heartbeat\n")
            r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=root, env=env, capture_output=True, text=True, timeout=60)
            assert r.returncode != 0 and "four-lane lane session" in r.stderr, (r.returncode, r.stderr)
            assert subprocess.run(["tmux", "has-session", "-t", f"={lane_sess}"], env=env, timeout=30).returncode == 0
        finally:
            subprocess.run(["tmux", "kill-server"], env=env, capture_output=True, timeout=30)


def test_one_name_for_both_sessions_is_refused_before_anything_exists():
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _autostart_fixture(d)
        (root / ".claude/state/sequencer-armed").unlink(missing_ok=True)
        r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root,
                           env={**env, "RUN_SESSION": "same", "RUN_HEARTBEAT_SESSION": "same",
                                "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")},
                           capture_output=True, text=True, timeout=60)
        assert r.returncode != 0 and "needs a session of its own" in r.stderr, (r.returncode, r.stderr)
        assert not (root / ".claude/state/run-identity").exists()
        assert not (root / ".claude/state/sequencer-armed").exists()
        assert "new-session" not in (log.read_text() if log.exists() else "")



def test_a_start_refused_for_its_saved_id_records_and_arms_nothing():
    """A start whose saved conversation id is invalid is refused before it records an identity or arms
    the campaign, so four-lane admission does not afterwards see a single-lane run that never started."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _autostart_fixture(d)
        (root / ".claude/state/sequencer-armed").unlink(missing_ok=True)
        (root / ".claude/state/run-session-id").write_text("not/a valid id\n")
        r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root,
                           env={**env, "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")},
                           capture_output=True, text=True, timeout=60)
        assert r.returncode != 0 and "invalid session id" in r.stderr, (r.returncode, r.stderr)
        assert not (root / ".claude/state/run-identity").exists()
        assert not (root / ".claude/state/sequencer-armed").exists()
        assert "new-session" not in (log.read_text() if log.exists() else "")



def test_a_start_refuses_an_identity_its_readers_would_refuse():
    """What a start resolves is checked by the same validator the readers use, before anything is
    recorded or armed: a session name tmux would rewrite (a dot) and a relative socket path (from a
    relative TMUX_TMPDIR) are both refused, leaving no identity, no marker and no session."""
    with tempfile.TemporaryDirectory() as d:
        for extra in ({"RUN_SESSION": "night.run", "RUN_HEARTBEAT_SESSION": "night_run"},
                      {"TMUX_TMPDIR": "relative-dir"},
                      {"TMUX": "/tmp/server-\udcff.sock,4242,0"}):         # a socket path that is not UTF-8
            root, log, env, _ = _autostart_fixture(tempfile.mkdtemp(dir=d))
            (root / ".claude/state/sequencer-armed").unlink(missing_ok=True)
            env = {k: v for k, v in env.items() if k != "TMUX"}   # the case's own TMUX, if any, is in extra
            r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root,
                               env={**env, **extra, "RUN_MAIN_LOCK": str(root.parent / "m.lock")},
                               capture_output=True, text=True, errors="replace", timeout=60)
            assert r.returncode != 0 and "must be an absolute socket path" in r.stderr, (extra, r.returncode, r.stderr)
            assert not (root / ".claude/state/run-identity").exists(), extra
            assert not (root / ".claude/state/sequencer-armed").exists(), extra
            assert "new-session" not in (log.read_text() if log.exists() else ""), extra



def test_a_start_that_finds_its_run_live_records_its_identity():
    """A run started before identities were recorded is live and passes the ownership and engine checks:
    the start that adopts it records its identity, so a later stop from any shell finds it."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, _ = _autostart_fixture(d)
        assert not (root / ".claude/state/run-identity").exists()
        r = subprocess.run(["bash", "scripts/run.sh", "start"], cwd=root,
                           env={**{k: v for k, v in env.items() if k != "TMUX"}, "SESSION_RC": "0",
                                "RUN_MAIN_LOCK": str(pathlib.Path(d) / "m.lock")},
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == 0 and "already running" in r.stdout, (r.returncode, r.stdout, r.stderr)
        lines = (root / ".claude/state/run-identity").read_text().split("\n")
        assert lines[1:3] == ["impossible-os-run", "impossible-os-heartbeat"], lines


def test_the_runner_and_its_heartbeat_get_the_path_the_start_checked():
    """Both single-lane sessions are created with the caller's PATH (the one start checked its writer
    CLI on), not a tmux server's older one."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env, units = _autostart_fixture(d)
        _autostart(root, env)
        created = [ln for ln in log.read_text().splitlines() if " new-session " in f" {ln} "]
        assert created and all(f"-e PATH={env['PATH']}" in ln for ln in created), created

def _loop_fixture(d, check_rewrites_session=False):
    """A busy session (idle 0) with a stand-in loop_detect.py: check returns a repeating verdict, progress reports
    "none", delivered logs. check_rewrites_session: the run restarts while the judge is answering."""
    root, log, env = _fixture(d, idle=0)
    restart = 'open(".claude/state/run-session-id", "w").write("restarted\\n")\n' if check_rewrites_session else ""
    (root / "scripts/overnight/loop_detect.py").write_text(
        "import json, os, sys\n"
        "cmd = sys.argv[1]\n"
        "if cmd == 'check':\n"
        "    " + (restart or "pass\n") + ("    " if restart else "") +
        "\n    print(json.dumps({'verdict': 'repeating', 'loop': 'the same wait', 'nudge': 'LOOP-NUDGE'}))\n"
        "elif cmd == 'progress':\n    sys.exit(3)\n"
        "elif cmd == 'delivered':\n    open(os.environ['LOG'], 'a').write('delivered\\n')\n")
    return root, log, env


def test_a_loop_nudge_is_logged_acted_only_when_the_heartbeat_typed_it():
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        _once(root, env)
        calls = log.read_text()
        assert "LOOP-NUDGE" in calls and calls.count("delivered") == 1, calls
    with tempfile.TemporaryDirectory() as d:     # someone attached after the checks: nothing typed, nothing acted
        root, log, env = _loop_fixture(d)
        _once(root, {**env, "ATTACH_LATE": "1"})
        assert "delivered" not in log.read_text().splitlines()
    with tempfile.TemporaryDirectory() as d:     # the run restarted while the judge answered: a different session
        root, log, env = _loop_fixture(d, check_rewrites_session=True)
        _once(root, env)
        calls = log.read_text()
        assert "set-buffer" not in calls and "delivered" not in calls.splitlines(), calls


def test_real_tmux_the_send_guard_sees_every_writable_client_on_the_pane():
    """heartbeat.sh's send_guard, evaluated by a real tmux server against the writer pane: true with nobody or a
    read-only viewer, or a writable client on an unrelated session; false with a writable client in the run's
    session after a viewer leaves, or in a session grouped with it; false when the pane's input is disabled."""
    if not (shutil.which("tmux") and shutil.which("script")):
        return
    sock = "hbguard-%d" % os.getpid()
    tm = ["tmux", "-L", sock]
    clients = []

    def tmux(*a):
        return subprocess.run(tm + list(a), capture_output=True, text=True, timeout=30).stdout.strip()

    def attach(session, readonly):
        before = set(tmux("list-clients", "-F", "#{client_name}").splitlines())
        clients.append(subprocess.Popen(["script", "-qfc", "tmux -L %s attach %s -t %s" % (
            sock, "-r" if readonly else "", shlex.quote(session)), "/dev/null"], stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True,
            env={**os.environ, "TERM": "xterm"}))
        deadline = time.time() + 20
        while time.time() < deadline:      # wait until the client is really attached, never a fixed sleep
            rows = tmux("list-clients", "-F", "#{client_name}\t#{client_session}\t#{client_readonly}").splitlines()
            new = [r.split("\t") for r in rows if r.split("\t")[0] not in before]
            if new and new[0][1] == session.lstrip("=") and new[0][2] == ("1" if readonly else "0"):
                return
            time.sleep(0.1)
        raise AssertionError("the %s client never attached to %s" % ("read-only" if readonly else "writable", session))

    hb = str(REPO / "scripts/overnight/heartbeat.sh")
    defs = 'eval "$(sed -n "/^sessions_showing() {/,/^}/p;/^send_guard() {/,/^}/p" "$1")"; shift; '

    def discovered(pane):     # heartbeat.sh's own discovery, run against this server
        return subprocess.run(["bash", "-c", defs + 'tmux() { command tmux -L "$SOCK" "$@"; }; tmuxq() { tmux "$@"; }; sessions_showing "$1"',
                               "_", hb, pane], capture_output=True, text=True, timeout=30, check=True,
                              env={**os.environ, "SOCK": sock}).stdout.splitlines()

    def guard(pane, *sessions):
        fmt = subprocess.run(["bash", "-c", defs + 'send_guard "$@"', "_", hb, *sessions],
                             capture_output=True, text=True, timeout=30, check=True).stdout
        return tmux("display", "-p", "-t", pane, fmt)

    def detach(c):
        os.killpg(c.pid, 15)
        c.wait(timeout=30)
    try:
        tmux("new-session", "-d", "-s", "run", "sleep 120")
        tmux("new-session", "-d", "-t", "run", "-s", "night shift,x}y#q")    # a grouped session, any name
        tmux("new-session", "-d", "-s", "other", "sleep 120")
        pane = tmux("display", "-p", "-t", "run", "#{pane_id}")
        assert sorted(discovered(pane)) == ["night shift,x}y#q", "run"], discovered(pane)
        assert guard(pane, "run", "night shift,x}y#q") == "1"
        attach("run", True)
        assert guard(pane, "run", "night shift,x}y#q") == "1", "a read-only viewer does not hold the nudge back"
        attach("other", False)
        assert guard(pane, "run", "night shift,x}y#q") == "1", "a writable client elsewhere does not either"
        detach(clients[0])
        attach("run", False)
        assert guard(pane, "run", "night shift,x}y#q") == "0", "a writable client in the viewer's place does"
        detach(clients[2])
        attach("=night shift,x}y#q", False)
        assert guard(pane, "run", "night shift,x}y#q") == "0", "so does one in a grouped session"
        detach(clients[3])
        assert guard(pane, "run", "night shift,x}y#q") == "1", "a detached grouped session, whatever its name, does not"
        tmux("copy-mode", "-t", pane)
        assert guard(pane, "run", "night shift,x}y#q") == "0", "a pane in copy mode would swallow the Enter"
        tmux("send-keys", "-t", pane, "-X", "cancel")
        tmux("split-window", "-d", "-t", pane, "sleep 120")
        tmux("set", "-w", "-t", pane, "synchronize-panes", "on")
        assert guard(pane, "run", "night shift,x}y#q") == "0", "synchronized panes would all receive the Enter"
        tmux("kill-pane", "-a", "-t", pane)        # the sibling closes; synchronization stays on with no one to reach
        assert guard(pane, "run", "night shift,x}y#q") == "1", "a lone synchronized pane has no sibling for the Enter"
        tmux("set", "-w", "-t", pane, "synchronize-panes", "off")
        assert guard(pane, "run", "night shift,x}y#q") == "1"
        tmux("select-pane", "-d", "-t", pane)
        assert guard(pane, "run", "night shift,x}y#q") == "0", "a pane with input disabled is never typed into"
    finally:
        for c in clients:
            try:
                os.killpg(c.pid, 9)
            except OSError:
                pass
        subprocess.run(tm + ["kill-server"], capture_output=True, timeout=30)

def test_a_slow_check_shortens_the_sleep_so_ticks_keep_their_schedule():
    """Each tick is scheduled from its start: a check that takes 2 s of a 4 s tick sleeps only the 2 s left. The
    stand-in supervisor takes 2 s and disarms the run on its second call, so the loop ends at the third tick's
    start, about 8 s in (a full sleep after every check would take about 12)."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _fixture(d, idle=0)
        (root / "scripts/overnight/supervisor.py").write_text(
            "import os, pathlib, time\n"
            "n = pathlib.Path(os.environ['LOG'] + '.sup')\n"
            "count = int(n.read_text()) + 1 if n.exists() else 1\n"
            "n.write_text(str(count))\n"
            "time.sleep(2)\n"
            "if count >= 2:\n"
            "    pathlib.Path('.claude/state/sequencer-armed').unlink(missing_ok=True)\n"
            "print('{\"repair_needed\": false}')\n")
        started = time.monotonic()
        proc = subprocess.Popen(["bash", "scripts/overnight/heartbeat.sh"], cwd=root,       # agy: no loop check
                                env={**env, "HEARTBEAT_TICK_SECS": "4", "RUN_ENGINE": "agy"}, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            proc.wait(timeout=40)
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait()
        elapsed = time.monotonic() - started
        assert pathlib.Path(str(log) + ".sup").read_text() == "2"
        assert elapsed < 10.5, "the loop slept a whole tick after a slow check (%.1f s)" % elapsed


def test_a_short_claude_tick_is_lengthened_so_the_loop_assessment_still_runs():
    """A Claude run asked to tick every 70 s (too short for a loop assessment) ticks every 120 s instead, says so,
    and the assessment runs and delivers; it never exits and leaves the writer without a heartbeat. An agy run,
    which has no loop assessment, keeps the tick it was given."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        (root / "scripts/overnight/supervisor.py").write_text(      # the checks before the assessment take 2 s
            "import time; time.sleep(2); print('{\"repair_needed\": false}')\n")
        r = _once(root, {**env, "HEARTBEAT_TICK_SECS": "70"})
        assert "ticking every 120 s" in r.stderr, r.stderr
        assert log.read_text().splitlines().count("delivered") == 1, "the assessment runs on the lengthened tick"
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        r = _once(root, {**env, "HEARTBEAT_TICK_SECS": "70", "RUN_ENGINE": "agy"})
        assert "ticking every" not in r.stderr

def test_the_tick_clock_is_the_boot_clock():
    up = float(open("/proc/uptime").read().split()[0]) if os.path.exists("/proc/uptime") else None
    got = subprocess.run(["bash", "-c", 'eval "$(sed -n "/^mono_now() {/,/^}/p" "$1")"; mono_now', "_",
                          str(REPO / "scripts/overnight/heartbeat.sh")], capture_output=True, text=True,
                         timeout=30, check=True).stdout
    if up is not None:
        assert abs(int(got) - up) < 5, (got, up)


def _run_tree(argv, cwd, env, timeout):
    """Run argv in its own session and, on timeout or any failure, kill its whole process group (the heartbeat and
    every shim, sleep or probe under it) before returning, so nothing outlives the test or its fixture."""
    proc = subprocess.Popen(argv, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            start_new_session=True)
    try:
        out, err = proc.communicate(timeout=timeout)
        return subprocess.CompletedProcess(argv, proc.returncode, out, err)
    finally:
        # Every process in the run's session, not only its first group: GNU timeout puts itself and its command in
        # a group of their own within the same session.
        for entry in pathlib.Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            try:   # bytes: a process name cut mid-character is not text, and only the numbers after it are read
                fields = (entry / "stat").read_bytes().rsplit(b")", 1)[1].split()
            except (OSError, IndexError):
                continue
            if len(fields) > 3 and fields[3] == str(proc.pid).encode():  # field 6 of stat: the session id
                try:
                    os.kill(int(entry.name), signal.SIGKILL)
                except OSError:
                    pass
        proc.wait()


def test_a_stalled_tmux_server_never_holds_the_tick():
    """The tmux server stops answering pane queries after the supervisor returns: every query on the loop and
    nudge path is bounded, so the tick ends promptly and nothing is typed or logged as delivered."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        started = time.monotonic()
        _run_tree(["bash", "scripts/overnight/heartbeat.sh", "--once"], root,
                  {**env, "STALL": "1", "HEARTBEAT_TMUX_SECS": "1"}, 60)
        assert time.monotonic() - started < 20, "a stalled tmux query held the tick"
        assert "delivered" not in log.read_text().splitlines() and "set-buffer" not in log.read_text()


def test_tmuxq_uses_the_recorded_server_and_never_outlasts_the_tick():
    """The bounded tmux helper talks to the run's recorded socket, as run-common's tmux does, and caps each call at
    what is left of the tick: with none left it does not call tmux at all."""
    with tempfile.TemporaryDirectory() as d:
        bindir = pathlib.Path(d)
        (bindir / "tmux").write_text("#!/bin/sh\necho \"$@\" >> \"$LOG\"\n")
        (bindir / "tmux").chmod(0o755)
        log = bindir / "calls"
        hb = str(REPO / "scripts/overnight/heartbeat.sh")
        script = ('eval "$(sed -n "/^tmuxq() {/,/^}/p;/^tick_left_cs() {/,/^}/p;/^mono_now() {/,/^}/p;/^tick_left() {/,/^}/p" "$1")"; '
                  'HEARTBEAT_TMUX_SECS=10; RUN_TMUX_SOCKET=/tmp/run.sock; '
                  'TICK_DEADLINE=$(( $(mono_now) + 100 )); tmuxq list-panes; '
                  'TICK_DEADLINE=$(( $(mono_now) - 1 )); tmuxq list-clients; echo "rc=$?"')
        r = subprocess.run(["bash", "-c", script, "_", hb], capture_output=True, text=True, timeout=30,
                           env={**os.environ, "PATH": "%s:%s" % (bindir, os.environ["PATH"]), "LOG": str(log)})
        assert log.read_text().splitlines() == ["-S /tmp/run.sock list-panes"], log.read_text()
        assert "rc=124" in r.stdout, r
        # With one second left in the tick, TERM and its kill grace share that second whatever the setting:
        # never "no limit" (0, 00), never the setting's own fraction, never an oversized number bash cannot compare.
        # The stand-in records the duration and the kill grace (`timeout -k 1 SECS ...`).
        (bindir / "timeout").write_text("#!/bin/sh\necho \"timeout $3 kill-after $2\" >> \"$LOG\"\n")
        (bindir / "timeout").chmod(0o755)
        for setting, want in (("00", "1"), ("9223372036854775808", "1"), ("0", "1"), ("10.5", "1"), ("3", "1")):
            log.write_text("")
            run = ('eval "$(sed -n "/^HEARTBEAT_TMUX_SECS=/,/^}/p;/^tmuxq() {/,/^}/p" "$1")"; '
                   'tick_left_cs() { echo 100; }; tmuxq list-panes')   # exactly one second left, deterministically
            subprocess.run(["bash", "-c", run, "_", hb], capture_output=True, text=True, timeout=30,
                           env={**os.environ, "PATH": "%s:%s" % (bindir, os.environ["PATH"]), "LOG": str(log),
                                "HEARTBEAT_TMUX_SECS": setting})
            assert log.read_text().splitlines()[:1] == ["timeout 0.50 kill-after 0.50"], (setting, log.read_text())


def test_the_tick_setting_is_read_as_decimal_and_validated():
    """A zero-padded tick is decimal (0180 is 180 s, never octal), and anything else is replaced by 300."""
    hb = str(REPO / "scripts/overnight/heartbeat.sh")
    get = 'eval "$(sed -n "/^TICK_SECS=/,/^fi$/p" "$1")"; echo "tick=$TICK_SECS"'
    for setting, want in (("0180", "180"), ("300", "300"), ("0", "300"), ("09", "9"), ("12x", "300"),
                          ("9223372036854775808", "300")):
        r = subprocess.run(["bash", "-c", get, "_", hb], capture_output=True, text=True, timeout=30,
                           env={**os.environ, "HEARTBEAT_TICK_SECS": setting})
        assert "tick=%s" % want in r.stdout, (setting, r.stdout, r.stderr)


def test_a_stalled_ownership_check_during_delivery_never_holds_the_tick():
    """The liveness check's ownership lookup answers; the ones nudge delivery makes stall. Delivery's check is
    bounded by the tick (run-common's tmux shadowed by tmuxq for it), so the tick ends and nothing is typed."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        started = time.monotonic()
        subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=60)
        _run_tree(["bash", "scripts/overnight/heartbeat.sh", "--once"], root,
                  {**env, "STALL_OWNER_AFTER": "1", "HEARTBEAT_TMUX_SECS": "1", "SESSION_PATH": str(root)}, 120)
        assert time.monotonic() - started < 25, "a stalled ownership lookup held the tick"
        calls = log.read_text()
        assert int(pathlib.Path(str(log) + ".owner").read_text()) >= 2, "delivery's own lookup was reached"
        assert "set-buffer" not in calls and "delivered" not in calls.splitlines(), calls
        assert "set-environment" not in calls, "no ownership marker is written on a lookup that timed out"

    with tempfile.TemporaryDirectory() as d:  # a per-call tmux limit longer than the check: the check still ends it
        root, log, env = _loop_fixture(d)
        subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=60)
        proc = subprocess.Popen(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root,
                                env={**env, "STALL_OWNER_AFTER": "1", "HEARTBEAT_TMUX_SECS": "60",
                                     "HEARTBEAT_OWNER_CHECK_SECS": "5", "SESSION_PATH": str(root)},
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            proc.wait(timeout=120)
            returned = time.time()
            stalled_at = float(pathlib.Path(str(log) + ".stalled_at").read_text().split()[0])
            assert returned - stalled_at < 20, "the 5 s ownership cap ended the check, not the 60 s tmux limit"
            stalled = [int(x) for x in pathlib.Path(str(log) + ".stalled").read_text().split()]
            assert stalled, "the ownership lookup stalled"
            time.sleep(0.5)
            for pid in stalled:  # checked as the heartbeat returns, before any teardown kills anything
                try:
                    state = pathlib.Path("/proc/%d/stat" % pid).read_bytes().rsplit(b")", 1)[1].split()[0]
                except (OSError, IndexError):
                    continue                                              # gone
                assert state == b"Z", "the stalled tmux client %d outlived the ownership check" % pid
        finally:
            for entry in pathlib.Path("/proc").iterdir():                # then the whole session goes, as always
                if entry.name.isdigit():
                    try:
                        if entry.joinpath("stat").read_bytes().rsplit(b")", 1)[1].split()[3] == str(proc.pid).encode():
                            os.kill(int(entry.name), signal.SIGKILL)
                    except (OSError, IndexError):
                        pass
            proc.wait()


def test_a_stalled_git_lookup_during_delivery_never_holds_the_tick():
    """The liveness check's git lookups answer; the ones nudge delivery's ownership check makes stall. The whole
    delivery-time check is bounded by the tick (timeout ends its group, git included): the tick ends, nothing typed."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        bindir = pathlib.Path(d) / "gitbin"
        bindir.mkdir()
        real_git = shutil.which("git")
        (bindir / "git").write_text(
            "#!/bin/bash\n"
            "n=$(( $(cat \"$LOG.git\" 2>/dev/null || echo 0) + 1 )); echo \"$n\" > \"$LOG.git\"\n"
            "[ \"$n\" -gt \"$STALL_GIT_AFTER\" ] && sleep 60\n"
            "exec %s \"$@\"\n" % real_git)
        (bindir / "git").chmod(0o755)
        started = time.monotonic()
        _run_tree(["bash", "scripts/overnight/heartbeat.sh", "--once"], root,
                  {**env, "PATH": "%s:%s" % (bindir, env["PATH"]), "STALL_GIT_AFTER": "2",
                   "HEARTBEAT_TICK_SECS": "130", "HEARTBEAT_OWNER_CHECK_SECS": "5"}, 120)
        assert time.monotonic() - started < 40, "a stalled git lookup held the tick (the check is capped at 5 s here)"
        assert int(pathlib.Path(str(log) + ".git").read_text()) > 2, "delivery's own git lookup was reached"
        calls = log.read_text()
        assert "set-buffer" not in calls and "delivered" not in calls.splitlines(), calls


def _session_of(pid):
    try:
        return int(pathlib.Path("/proc/%d/stat" % pid).read_bytes().rsplit(b")", 1)[1].split()[3])
    except (OSError, IndexError, ValueError):
        return None


def _live_members(sid):
    """Live (not zombie) processes of session `sid`."""
    out = []
    for entry in pathlib.Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            fields = entry.joinpath("stat").read_bytes().rsplit(b")", 1)[1].split()
        except (OSError, IndexError):
            continue
        if len(fields) > 3 and fields[3] == str(sid).encode() and fields[0] != b"Z":
            out.append(int(entry.name))
    return out


def _kill_session(sid):
    for pid in _live_members(sid):
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass


def test_a_terminated_heartbeat_still_ends_its_ownership_check():
    """The heartbeat is sent SIGTERM while delivery's ownership check is stalled in a git lookup: the check's
    session is killed on the way out (and has its own deadline besides), so the stalled git is gone when the
    heartbeat has exited, before any teardown runs."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        bindir = pathlib.Path(d) / "gitbin"
        bindir.mkdir()
        (bindir / "git").write_text(
            "#!/bin/bash\n"
            "n=$(( $(cat \"$LOG.git\" 2>/dev/null || echo 0) + 1 )); echo \"$n\" > \"$LOG.git\"\n"
            "if [ \"$n\" -gt 2 ]; then echo $$ >> \"$LOG.gitstall\"; sleep 120; fi\n"
            "exec %s \"$@\"\n" % shutil.which("git"))
        (bindir / "git").chmod(0o755)
        proc = subprocess.Popen(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root,
                                env={**env, "PATH": "%s:%s" % (bindir, env["PATH"]), "HEARTBEAT_TICK_SECS": "130"},
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        stall = pathlib.Path(str(log) + ".gitstall")
        check_sid = None
        try:
            deadline = time.time() + 60
            while not stall.exists() and time.time() < deadline:
                time.sleep(0.1)
            assert stall.exists(), "delivery's git lookup never stalled"
            gpid = int(stall.read_text().split()[0])
            check_sid = _session_of(gpid)                      # the ownership check's own session
            assert check_sid and check_sid != proc.pid
            proc.send_signal(signal.SIGTERM)
            proc.wait(timeout=30)
            time.sleep(0.5)
            assert _live_members(check_sid) == [], "the check's session outlived the terminated heartbeat"
        finally:
            for entry in pathlib.Path("/proc").iterdir():
                if entry.name.isdigit():
                    try:
                        if entry.joinpath("stat").read_bytes().rsplit(b")", 1)[1].split()[3] == str(proc.pid).encode():
                            os.kill(int(entry.name), signal.SIGKILL)
                    except (OSError, IndexError):
                        pass
            if check_sid:
                _kill_session(check_sid)
            elif stall.exists():                                      # a failure before the session was captured
                for x in stall.read_text().split():
                    sid = _session_of(int(x))
                    if sid:
                        _kill_session(sid)
            if proc.poll() is None:
                proc.kill()
            proc.wait()


def test_a_hangup_to_the_heartbeat_ends_a_stalled_ownership_check():
    """run.sh stop closes the heartbeat's tmux pane (SIGHUP) while delivery's ownership check waits on a stalled
    tmux client with a per-call limit longer than the check: the check's whole session is gone when the heartbeat
    has exited."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=60)
        proc = subprocess.Popen(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root,
                                env={**env, "STALL_OWNER_AFTER": "1", "HEARTBEAT_TMUX_SECS": "60",
                                     "SESSION_PATH": str(root)},
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        stalled = pathlib.Path(str(log) + ".stalled")
        sids = []
        try:
            deadline = time.time() + 60
            while not stalled.exists() and time.time() < deadline:
                time.sleep(0.1)
            assert stalled.exists(), "the ownership lookup never stalled"
            sids = [x for x in (_session_of(int(p)) for p in stalled.read_text().split()) if x]
            assert sids and all(x != proc.pid for x in sids)
            proc.send_signal(signal.SIGHUP)
            proc.wait(timeout=30)
            time.sleep(0.5)
            for sid in sids:
                assert _live_members(sid) == [], "the check's session outlived the hung-up heartbeat"
        finally:
            for sid in sids:
                _kill_session(sid)
            _kill_session(proc.pid)
            if proc.poll() is None:
                proc.kill()
            proc.wait()


def test_a_hangup_at_the_ownership_check_launch_still_cleans_up():
    """A hangup arrives at the very moment the ownership check is being launched (a setsid stand-in sends it, then
    runs the real setsid): the stop was recorded by a handler armed before the launch, so the heartbeat still kills
    the check's session, removes its directory, and then ends by the hangup."""
    with tempfile.TemporaryDirectory() as d:
        root, log, env = _loop_fixture(d)
        bindir = pathlib.Path(d) / "setsidbin"
        bindir.mkdir()
        real = shutil.which("setsid")
        # The stand-in records itself, sends the hangup, and holds the child before it makes its session (cleanup
        # must then end it by its own pid, there being no session yet), then runs the real setsid.
        (bindir / "setsid").write_text("#!/bin/bash\necho $$ > \"$LOG.checkpid\"\nkill -HUP \"$PPID\"\nsleep 60\n"
                                       "exec %s \"$@\"\n" % real)
        (bindir / "setsid").chmod(0o755)
        tmp = pathlib.Path(d) / "tmpdir"
        tmp.mkdir()
        proc = subprocess.Popen(["bash", "scripts/overnight/heartbeat.sh", "--once"], cwd=root,
                                env={**env, "PATH": "%s:%s" % (bindir, env["PATH"]), "TMPDIR": str(tmp),
                                     "STALL_OWNER_AFTER": "1", "HEARTBEAT_TMUX_SECS": "60"},
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        pidfile = pathlib.Path(str(log) + ".checkpid")
        try:
            started = time.monotonic()
            rc = proc.wait(timeout=60)
            assert time.monotonic() - started < 15, "the recorded stop was delivered promptly, not after the watchdog"
            assert pidfile.exists(), "the ownership check was launched"
            child = int(pidfile.read_text())
            time.sleep(0.5)
            assert rc == -signal.SIGHUP, rc
            assert not pathlib.Path("/proc/%d" % child).exists() or _session_of(child) is None \
                or pathlib.Path("/proc/%d/stat" % child).read_bytes().rsplit(b")", 1)[1].split()[0] == b"Z", \
                "the child held before its session outlived the hangup"
            assert _live_members(child) == [], "nothing of the check's session survived"
            assert not list(tmp.glob("heartbeat-owner.*")), "the check's directory was removed"
        finally:
            if pidfile.exists():                    # recovered even when the heartbeat itself timed out
                try:
                    child = int(pidfile.read_text())
                    os.kill(child, signal.SIGKILL)
                except (OSError, ValueError):
                    child = None
                if child:
                    _kill_session(child)
            _kill_session(proc.pid)
            if proc.poll() is None:
                proc.kill()
            proc.wait()


def test_the_ownership_cap_setting_can_only_shorten_it():
    hb = str(REPO / "scripts/overnight/heartbeat.sh")
    get = 'eval "$(sed -n "/^OWNER_CHECK_SECS=/,/^esac/p" "$1")"; echo "cap=$OWNER_CHECK_SECS"'
    for setting, want in (("5", "5"), ("30", "30"), ("31", "30"), ("0", "30"), ("05", "30"), ("x", "30")):
        r = subprocess.run(["bash", "-c", get, "_", hb], capture_output=True, text=True, timeout=30,
                           env={**os.environ, "HEARTBEAT_OWNER_CHECK_SECS": setting})
        assert "cap=%s" % want in r.stdout, (setting, r.stdout)


def test_tmuxq_kills_a_client_that_ignores_term_within_the_tick():
    """A tmux client that ignores TERM (or is stopped) cannot hold a tick: tmuxq KILLs it a second after the TERM
    and reports the query as timed out (124)."""
    with tempfile.TemporaryDirectory() as d:
        bindir = pathlib.Path(d)
        (bindir / "tmux").write_text("#!/bin/bash\ntrap '' TERM\nsleep 30 & wait; sleep 30\n")
        (bindir / "tmux").chmod(0o755)
        hb = str(REPO / "scripts/overnight/heartbeat.sh")
        script = ('eval "$(sed -n "/^tmuxq() {/,/^}/p;/^tick_left_cs() {/,/^}/p;/^mono_now() {/,/^}/p;/^tick_left() {/,/^}/p" "$1")"; '
                  'HEARTBEAT_TMUX_SECS=1; TICK_DEADLINE=$(( $(mono_now) + 300 )); '
                  'rc=0; tmuxq display -p x || rc=$?; echo "rc=$rc"')
        started = time.monotonic()
        r = subprocess.run(["bash", "-c", script, "_", hb], capture_output=True, text=True, timeout=30,
                           env={**os.environ, "PATH": "%s:%s" % (bindir, os.environ["PATH"])},
                           start_new_session=True)
        took = time.monotonic() - started
        assert "rc=124" in r.stdout, r
        assert took < 5, took


def test_tmuxq_in_the_last_second_of_the_tick_ends_by_the_deadline():
    """A query started with one second left, on a client that ignores TERM, still ends by the tick's deadline."""
    with tempfile.TemporaryDirectory() as d:
        bindir = pathlib.Path(d)
        (bindir / "tmux").write_text("#!/bin/bash\ntrap '' TERM\nsleep 30 & wait; sleep 30\n")
        (bindir / "tmux").chmod(0o755)
        hb = str(REPO / "scripts/overnight/heartbeat.sh")
        # The query starts late in the tick's last second (the whole-second deadline is under a second away, and
        # tick_left still says 1): it must end by the absolute deadline, read on the same uptime clock.
        script = ('eval "$(sed -n "/^tmuxq() {/,/^}/p;/^tick_left_cs() {/,/^}/p;/^mono_now() {/,/^}/p;/^tick_left() {/,/^}/p" "$1")"; '
                  'HEARTBEAT_TMUX_SECS=10; '
                  'while :; do read -r up _ < /proc/uptime; f=${up#*.}; [ "${f:0:1}" -ge 6 ] && break; sleep 0.05; done; '
                  'TICK_DEADLINE=$(( ${up%%.*} + 1 )); '
                  'rc=0; tmuxq display -p x || rc=$?; read -r end _ < /proc/uptime; '
                  'echo "rc=$rc deadline=$TICK_DEADLINE end=$end"')
        r = subprocess.run(["bash", "-c", script, "_", hb], capture_output=True, text=True, timeout=30,
                           env={**os.environ, "PATH": "%s:%s" % (bindir, os.environ["PATH"])},
                           start_new_session=True)
        assert "rc=124" in r.stdout, r
        fields = dict(x.split("=") for x in r.stdout.split())
        assert float(fields["end"]) <= int(fields["deadline"]) + 0.15, r.stdout   # by the deadline, plus exit slack



if __name__ == "__main__":
    for name, fn in list(globals().items()):
        if name.startswith("test_"):
            fn()
    print("OK")



def test_a_session_from_before_the_ownership_marker_is_adopted_only_in_its_own_repository(tmp_path):
    """A run started before IMPOSSIBLE_OS_PRIMARY_ROOT existed is managed after an upgrade when tmux
    started it in this repository (it then gets the marker); one started elsewhere is still refused."""
    real_tmux = shutil.which("tmux")
    if not real_tmux:
        return
    sock = f"legacy-owner-{os.getpid()}"
    repo, other = tmp_path / "repo", tmp_path / "other"
    for r in (repo, other):
        subprocess.run(["git", "init", "-q", str(r)], check=True, timeout=30)
    common = REPO / "scripts" / "overnight" / "run-common.sh"
    bindir = tmp_path / "bin"
    bindir.mkdir()
    (bindir / "tmux").write_text(f"#!/usr/bin/env bash\nexec {real_tmux!r} -L {sock!r} \"$@\"\n")
    (bindir / "tmux").chmod(0o755)
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"}
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"
    try:
        for name, where in (("legacy-here", repo), ("legacy-there", other)):
            subprocess.run([real_tmux, "-L", sock, "new-session", "-d", "-s", name, "-c", str(where), loop],
                           check=True, timeout=30)
        def verify(name):
            return subprocess.run(["bash", "-c", f'. "{common}"; run_verify_session_owner "={name}"'], cwd=repo,
                                  env=env, capture_output=True, text=True, timeout=30)
        assert verify("legacy-here").returncode == 0
        marker = subprocess.run([real_tmux, "-L", sock, "show-environment", "-t", "=legacy-here",
                                 "IMPOSSIBLE_OS_PRIMARY_ROOT"], capture_output=True, text=True, timeout=30).stdout
        assert marker.strip() == f"IMPOSSIBLE_OS_PRIMARY_ROOT={repo}", marker
        r = verify("legacy-there")
        assert r.returncode == 1 and "ownership marker" in r.stderr, r.stderr
    finally:
        subprocess.run([real_tmux, "-L", sock, "kill-server"], capture_output=True, timeout=30)
