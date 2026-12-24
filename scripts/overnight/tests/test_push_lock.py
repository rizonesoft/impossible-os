"""The push lock (scripts/push_lock.py): one push to main at a time for every session.
"""
from __future__ import annotations

import fcntl
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS))
import push_lock  # noqa: E402

SCRIPT = SCRIPTS / "push_lock.py"


@pytest.fixture(autouse=True)
def lock(tmp_path, monkeypatch):
    """Every test gets its own state directory, so the real push lock is never taken."""
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "xdg"))
    return push_lock.session_state.push_lock_path()


def _gone(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z"
    except FileNotFoundError:
        return True


def _wait_for(path, secs=20):
    end = time.monotonic() + secs
    while not path.exists() or not path.read_text().strip():
        assert time.monotonic() < end, f"{path} never written"
        time.sleep(0.05)
    return path.read_text()


def _lock_taken():
    try:
        with push_lock.push_lock(timeout=0.2):
            return False
    except push_lock.Refused:
        return True


def test_the_command_runs_holding_the_lock_it_inherits(lock):
    """The command holds the push lock (a second taker is refused while it runs), keeps the caller's environment,
    and its exit status is the script's."""
    probe = ("import fcntl,os,sys;fd=os.open(sys.argv[1],os.O_RDWR)\n"
             "mine=[f for f in os.listdir('/proc/self/fd') if f!=str(fd) and\n"
             "      os.path.realpath(f'/proc/self/fd/{f}')==os.path.realpath(sys.argv[1])]\n"
             "if not mine: sys.exit(7)\n"                       # the locked descriptor was not inherited
             "try:\n fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB);sys.exit(9)\n"
             "except BlockingIOError:\n sys.exit(int(os.environ.get('PUSH_LOCK_PROBE','0')))\n")
    env = dict(os.environ, PUSH_LOCK_PROBE="5")
    r = subprocess.run([sys.executable, str(SCRIPT), "--", sys.executable, "-c", probe, str(lock)],
                       env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 5, r.stdout + r.stderr                 # held while it ran, environment kept
    assert push_lock.push_locked([]) == 2


def test_an_option_is_answered_without_the_lock(monkeypatch, capsys):
    """`--help` was taken for the command: it waited behind another session's push, to fail once it had the lock."""
    monkeypatch.setattr(push_lock, "push_locked", lambda argv: pytest.fail(f"waited for the lock to run {argv}"))
    assert push_lock.main(["--help"]) == 0 and "one push to main at a time" in capsys.readouterr().out
    assert push_lock.main(["--hold"]) == 2 and "--hold" in capsys.readouterr().err


def test_the_lock_file_is_where_sessions_on_an_older_checkout_take_it(lock, tmp_path):
    """The run and the operator's sessions pull at different times: a moved file would let two pushes run at once."""
    assert lock == tmp_path / "xdg/impossible-os/lanes/bus/push.lock"


def test_a_stalled_command_and_its_group_stop_at_the_deadline(tmp_path, monkeypatch):
    """A locked pull or push that stalls is stopped with its whole process group at PUSH_SECS (a grandchild holding
    the inherited lock descriptor included), the script reports the timeout, and the next taker gets the lock."""
    monkeypatch.setattr(push_lock, "PUSH_SECS", 1.0)
    pids = tmp_path / "pids"
    stall = ("import os,subprocess,sys,time\n"
             "g=subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)'],close_fds=False)\n"
             f"open({str(pids)!r},'w').write(f'{{os.getpid()}} {{g.pid}}')\n"
             "time.sleep(60)\n")
    start = time.monotonic()
    assert push_lock.push_locked([sys.executable, "-c", stall]) == push_lock.EXIT_PUSH_TIMEOUT
    assert time.monotonic() - start < 1.0 + push_lock.GROUP_GRACE + 5
    for pid in map(int, pids.read_text().split()):
        try:
            state = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0]
        except FileNotFoundError:
            state = "gone"
        assert state in ("gone", "Z"), (pid, state)
    with push_lock.push_lock(timeout=1.0):                    # the lock is free again
        pass


def test_a_killed_wrapper_still_frees_the_lock_at_the_deadline(tmp_path):
    """The deadline outlives the wrapper: with the wrapper killed outright while its locked command stalls, the
    command keeps the lock only until PUSH_SECS, then its whole group is stopped and the next pusher takes it."""
    pids = tmp_path / "pids"
    # The grandchild ignores TERM and holds the lock descriptor: a deadline that sent TERM first would see the
    # direct child exit and stop waiting while the grandchild kept the lock.
    stall = ("import os,subprocess,sys,time\n"
             "g=subprocess.Popen([sys.executable,'-c','import signal,time; "
             "signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)'],close_fds=False)\n"
             f"open({str(pids)!r},'w').write(f'{{os.getpid()}} {{g.pid}}')\n"
             "time.sleep(60)\n")
    code = (f"import sys\nsys.path.insert(0, {str(SCRIPTS)!r})\nimport push_lock\npush_lock.PUSH_SECS = 2.0\n"
            f"sys.exit(push_lock.push_locked([sys.executable, '-c', {stall!r}]))\n")
    waits = tmp_path / "waits"
    waits.mkdir()
    wrapper = subprocess.Popen([sys.executable, "-c", code], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               env={**os.environ, "TMPDIR": str(waits)})
    try:
        stalled = [int(p) for p in _wait_for(pids).split()]
        wrapper.kill()
        wrapper.wait(timeout=10)
        assert _lock_taken()                                     # the command still holds it: no push can overtake
        start = time.monotonic()
        with push_lock.push_lock(timeout=2.0 + push_lock.GROUP_GRACE + 8):
            assert time.monotonic() - start < 2.0 + push_lock.GROUP_GRACE + 8
        assert all(_gone(p) for p in stalled), stalled
        assert not list(waits.iterdir()), "the queue folder outlived the push"
    finally:
        if wrapper.poll() is None:
            wrapper.kill()
            wrapper.wait(timeout=10)


def test_lock_bound_kills_a_grandchild_when_the_direct_child_exits_early(tmp_path):
    lock_file = tmp_path / "push.lock"
    fh = open(lock_file, "a+")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        os.set_inheritable(fh.fileno(), True)
        cmd = [sys.executable, "-c", "import subprocess, sys; subprocess.Popen([sys.executable, '-c', "
               "'import time; time.sleep(60)'], close_fds=False)"]
        r = subprocess.run(push_lock.lock_bound(cmd, 30.0), pass_fds=(fh.fileno(),), timeout=10)
        assert r.returncode == 0
    finally:
        fh.close()
    with open(lock_file, "a+") as probe:                       # a surviving grandchild would still hold LOCK_EX
        fcntl.flock(probe.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(probe.fileno(), fcntl.LOCK_UN)


def test_killing_the_bound_group_frees_the_lock(tmp_path):
    lock_file = tmp_path / "push-term.lock"
    fh = open(lock_file, "a+")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        os.set_inheritable(fh.fileno(), True)
        bound = push_lock.lock_bound([sys.executable, "-c", "import time; time.sleep(60)"], 30.0)
        proc = subprocess.Popen(bound, pass_fds=(fh.fileno(),), start_new_session=True)
        time.sleep(0.3)
        os.killpg(proc.pid, signal.SIGKILL)
        assert proc.wait(timeout=5) == -signal.SIGKILL
        assert push_lock._group_gone(proc.pid, 2.0, proc=proc)
    finally:
        fh.close()
    with open(lock_file, "a+") as probe:
        fcntl.flock(probe.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(probe.fileno(), fcntl.LOCK_UN)


def test_stop_group_reaps_a_cooperative_child_promptly(monkeypatch):
    proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"], start_new_session=True)
    monkeypatch.setattr(push_lock, "GROUP_GRACE", 2.0)
    t0 = time.monotonic()
    push_lock._stop_group(proc)
    dt = time.monotonic() - t0
    assert proc.poll() is not None and dt < 1.0, f"cooperative child teardown stalled for {dt:.2f}s"


def test_lock_bound_does_not_trap_orphaned_grandchildren_as_zombies():
    """The supervisor must not be a child subreaper, or killed grandchildren inside a push-locked hook stay zombies
    until the whole push ends."""
    probe = (
        "import os, signal, subprocess, sys, time\n"
        "p = subprocess.Popen([sys.executable, '-c', "
        "\"import subprocess, sys, time; c = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); "
        "print(c.pid, flush=True); time.sleep(60)\"], stdout=subprocess.PIPE, text=True)\n"
        "gpid = int(p.stdout.readline().strip())\n"
        "p.kill(); p.wait()\n"
        "os.kill(gpid, signal.SIGKILL)\n"
        "for _ in range(100):\n"
        "    try:\n"
        "        os.kill(gpid, 0)\n"
        "    except ProcessLookupError:\n"
        "        sys.exit(0)\n"
        "    time.sleep(0.02)\n"
        "sys.exit(1)\n"
    )
    r = subprocess.run(push_lock.lock_bound([sys.executable, "-c", probe], 30.0), timeout=10)
    assert r.returncode == 0


def test_held_is_true_only_inside_the_locked_command(lock):
    """An unlocked descriptor on the lock file proves nothing, whether the lock is taken or free."""
    ask = [sys.executable, str(SCRIPT), "--held"]
    assert subprocess.run(ask, timeout=20).returncode == 1
    assert subprocess.run([sys.executable, str(SCRIPT), "--", *ask], timeout=60).returncode == 0
    holder, other = os.open(lock, os.O_RDWR), os.open(lock, os.O_RDONLY)
    env = {**os.environ, "IMPOSSIBLE_OS_PUSH_LOCK_HELD": "1", "IMPOSSIBLE_OS_PUSH_LOCK_FD": str(other)}
    try:
        for op in (fcntl.LOCK_EX | fcntl.LOCK_NB, fcntl.LOCK_UN):
            fcntl.flock(holder, op)
            assert subprocess.run(ask, env=env, pass_fds=(other,), timeout=20).returncode == 1
    finally:
        os.close(other)
        os.close(holder)


def test_a_worktree_beside_the_run_pushes_only_under_the_lock(tmp_path):
    repo = SCRIPTS.parent
    def git(cwd, *a, **k):
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(cwd), *a],
                              capture_output=True, text=True, timeout=120, **k)
    bare, main_tree, side = tmp_path / "o.git", tmp_path / "main", tmp_path / "side"
    git(tmp_path, "init", "-q", "--bare", "-b", "main", str(bare))
    git(tmp_path, "clone", "-q", str(bare), str(main_tree))
    shutil.copytree(repo / ".githooks", main_tree / ".githooks")
    (main_tree / "scripts").mkdir()
    for name in ("push_lock.py", "session_state.py"):
        shutil.copy(SCRIPTS / name, main_tree / "scripts" / name)
    git(main_tree, "add", ".")
    git(main_tree, "commit", "-qm", "one", check=True)
    git(main_tree, "worktree", "add", "-q", "--detach", str(side), check=True)
    git(main_tree, "config", "core.hooksPath", ".githooks")
    blocked = "holds the push lock"
    assert blocked in git(side, "push", "origin", "HEAD:refs/heads/main").stderr
    assert blocked not in git(main_tree, "push", "--dry-run", "origin", "HEAD:refs/heads/main").stderr
    r = subprocess.run([sys.executable, str(SCRIPT), "--", "git", "-C", str(side), "push", "--dry-run", "origin", "HEAD:refs/heads/main"],
                       capture_output=True, text=True, timeout=120)
    assert blocked not in r.stderr


def test_held_sees_the_lock_its_supervisor_keeps_and_nothing_else(lock):
    """The scheduled imports job pushes from a child that did not inherit the locked descriptor, only its supervisor
    has it: the pre-push hook refused that push (Astra, 2026-12-16). Without a holder above it the answer is no."""
    ask = f"import subprocess,sys; sys.exit(subprocess.run([sys.executable,{str(SCRIPT)!r},'--held'],close_fds=True).returncode)"
    under = subprocess.run([sys.executable, str(SCRIPT), "--", sys.executable, "-c", ask], timeout=60)
    assert under.returncode == 0
    with open(lock, "a+") as elsewhere:                        # another session holds it: this one only claims to
        fcntl.flock(elsewhere.fileno(), fcntl.LOCK_EX)
        env = dict(os.environ, IMPOSSIBLE_OS_PUSH_LOCK_HELD="1", IMPOSSIBLE_OS_PUSH_LOCK_FD="200")
        assert subprocess.run([sys.executable, "-c", ask], env=env, timeout=60).returncode == 1


def _fake_bosun(tmp_path, wait):
    """A bosun that keeps each job in its queue for `wait` seconds."""
    fake = tmp_path / "bin"
    fake.mkdir()
    (fake / "bosun").write_text(f'#!/usr/bin/env bash\necho "$*" > {tmp_path}/asked\nsleep {wait}\n'
                                 'while [ "$1" != "--" ]; do shift; done\nshift\nexec "$@"\n')
    (fake / "bosun").chmod(0o755)
    return f"{fake}:{os.environ['PATH']}"


def test_time_in_the_queue_does_not_count_toward_the_push_limit(tmp_path, monkeypatch):
    """2026-12-23: a push waits for bosun slots that other projects hold. The wait is not the push's own work."""
    monkeypatch.setenv("PATH", _fake_bosun(tmp_path, 4))
    monkeypatch.setattr(push_lock, "PUSH_SECS", 2.0)
    heavy = ["bash", str(SCRIPTS / "hooks/heavy.sh")]
    assert push_lock.push_locked([*heavy, "bash", "-c", "exit 7"]) == 7
    assert (tmp_path / "asked").read_text().startswith("run --max-wait 900 -- ")
    start = time.monotonic()                                # the job itself still has only PUSH_SECS
    assert push_lock.push_locked([*heavy, "sleep", "60"]) == push_lock.EXIT_PUSH_TIMEOUT
    assert time.monotonic() - start < 20


def test_a_queue_that_never_ends_is_bounded(tmp_path, monkeypatch):
    monkeypatch.setenv("PATH", _fake_bosun(tmp_path, 60))
    monkeypatch.setattr(push_lock, "PUSH_SECS", 1.0)
    monkeypatch.setattr(push_lock, "QUEUE_SECS", 2.0)
    start = time.monotonic()
    assert push_lock.push_locked(["bash", str(SCRIPTS / "hooks/heavy.sh"), "true"]) == push_lock.EXIT_PUSH_TIMEOUT
    assert time.monotonic() - start < 20


def test_the_runner_suite_waits_its_turn_like_the_other_heavy_gates():
    hook = (SCRIPTS.parent / ".githooks/pre-push").read_text()
    calls = [ln for ln in hook.replace("\\\n", " ").splitlines() if "run-all.sh" in ln and not ln.lstrip().startswith("#")]
    assert calls and all("scripts/hooks/heavy.sh" in ln for ln in calls), calls
