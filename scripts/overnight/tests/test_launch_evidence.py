#!/usr/bin/env python3
"""The review recorder credits only a review a wrapper actually launched.

A launch is proven by the wrapper's own launch line (the broker's {logFile}
line per registered job, the direct dispatcher's transcript line printed once
nothing can refuse any more), never by the absence of a refusal banner. Every
writer of last-codex-review.json goes through one locked update, and a trigger
is published once and never over a newer one.

Run: python3 -m pytest -q scripts/overnight/tests/test_launch_evidence.py
"""
import importlib
import json
import os
import pathlib
import shutil
import pytest
import signal
import time
import shlex
import sys
import textwrap
import subprocess

REPO = pathlib.Path(__file__).resolve().parents[3]
HOOK = REPO / ".claude/hooks/codex_review_completed.py"
sys.path.insert(0, str(REPO / ".claude/hooks"))
crc = importlib.import_module("codex_review_completed")

BROKER = "bash scripts/overnight/review-broker-codex-dispatch.sh"
TODO = "todo/00-x/TODO-01-x.md"



def _run_group(argv, *, timeout, cwd=None, env=None, capture_output=True, text=True):
    """subprocess.run in its own process group, and the whole group stopped when it returns or times out: a
    dispatcher's child must never outlive the test (on 2026-11-22 a `review_pin.py --verdicts` started by a
    dispatcher here was still blocked on a FIFO ten hours later, because run(timeout=) kills only bash)."""
    proc = subprocess.Popen(argv, cwd=cwd, env=env, start_new_session=True,
                            stdout=subprocess.PIPE if capture_output else None,
                            stderr=subprocess.PIPE if capture_output else None, text=text)
    try:
        out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.communicate()
        raise
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    return subprocess.CompletedProcess(argv, proc.returncode, out, err)


def test_a_dispatcher_child_never_outlives_its_test(tmp_path):
    pid_file = tmp_path / "child.pid"
    _run_group(["bash", "-c", f"sleep 300 >/dev/null 2>&1 & echo $! > {pid_file}"], timeout=30)
    pid = int(pid_file.read_text())
    for _ in range(50):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        time.sleep(0.1)
    raise AssertionError(f"pid {pid} outlived the run")

def _repo(tmp):
    root = pathlib.Path(tmp)
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    (root / ".claude/state").mkdir(parents=True)
    (root / TODO).parent.mkdir(parents=True)
    (root / TODO).write_text("# x\n## 1. One\n")
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@t",
                    "commit", "-qm", "x"], check=True)
    return root


def _dispatch(kind):
    return f"{BROKER} '[review-kind: {kind}] {TODO} section 1 body'"


def _hook(root, command, stdout="", stderr=""):
    payload = {"tool_name": "Bash", "session_id": "s", "tool_input": {"command": command},
               "tool_response": {"stdout": stdout, "stderr": stderr}}
    env = {k: v for k, v in os.environ.items() if not k.startswith("SKIP_")}
    r = subprocess.run([sys.executable, str(HOOK)], input=json.dumps(payload), text=True,
                       cwd=root, env=env, capture_output=True, timeout=60)
    assert r.returncode == 0, r.stderr          # a refusal is handled, never a crash
    state = root / ".claude/state/last-codex-review.json"
    stamps = root / ".claude/state/last-review-stamps.json"
    return (json.loads(state.read_text()) if state.exists() else None,
            json.loads(stamps.read_text()) if stamps.exists() else {})


def _job(kind, log="/x/a.out"):
    return json.dumps({"kind": kind, "jobId": "detached:j", "logFile": log})


def _prompt(kind, todo=TODO, section=1):
    return f"[review-kind: {kind}] {todo} section {section} body"


def _row(root, kind, log, section=1, todo=TODO, prompt=None, head=None):
    """The receipt row a dispatcher writes for each job, with its prompt hash."""
    import hashlib
    body = prompt if prompt is not None else _prompt(kind, todo, section)
    m = root / ".claude/overnight/reviews/manifest.jsonl"
    m.parent.mkdir(parents=True, exist_ok=True)
    import time
    import uuid
    row = {"ts": int(time.time()), "jobId": f"detached:{uuid.uuid4().hex}", "kind": kind, "todo": todo,
           "section": section, "logFile": log,
           "prompt_sha256": hashlib.sha256(body.encode()).hexdigest()}
    if head:
        row["head"] = head
    with m.open("a") as fh:
        fh.write(json.dumps(row) + "\n")


def test_a_registered_broker_job_is_recorded_and_stamped(tmp_path):
    root = _repo(tmp_path)
    _row(root, "adversarial", "/x/a.out", prompt=f"[review-kind: adversarial] {TODO} section 1 body")
    state, stamps = _hook(root, _dispatch("adversarial"), stdout=_job("adversarial") + "\n")
    assert state and state["review_kind"] == "adversarial" and state["log_file"] == "/x/a.out"
    assert isinstance(stamps.get(TODO, {}).get("adversarial"), int), stamps


# ---- the class: printed text is never evidence of a launch ----
# Every case below once fooled a rule that read the tool output (a refusal
# banner on either stream, a banner or launch line quoted by a review, a
# transcript path, a script named in a prompt). Evidence is now only a receipt
# row the dispatcher wrote, claimed once; so any text, with no row, records
# nothing, and the same row is never credited to a second call.
TEXTS = [
    ("", "[review-broker] BLOCK -- expected exactly one prompt argument.\n"),
    ("[review-broker] BLOCK -- expected exactly one prompt argument.\n", ""),
    (json.dumps({"kind": "adversarial", "jobId": "detached:q", "logFile": "/x/q.out"}) + "\n", ""),
    ("review text quoting [codex-dispatch] transcript: /r/1-1-adversarial-direct.out\n", ""),
    ("", "[codex-dispatch] transcript: /tmp/review logs/1-1-adversarial-direct.out\n"),
    ("finding: [codex-bg-dispatch] BLOCK -- x\n", "[codex-dispatch] launched: adversarial\n"),
]


def test_printed_text_never_credits_a_launch_and_a_receipt_credits_once(tmp_path):
    root = _repo(tmp_path)
    for out, err in TEXTS:
        for cmd in (_dispatch("adversarial"), "bash scripts/codex-dispatch.sh " + shlex.quote(_prompt("adversarial"))):
            state, stamps = _hook(root, cmd, stdout=out, stderr=err)
            assert state is None and stamps == {}, (out, err, state, stamps)
    _row(root, "adversarial", "/x/a.out")
    state, stamps = _hook(root, _dispatch("adversarial"))
    assert state and state["log_file"] == "/x/a.out" and isinstance(stamps[TODO]["adversarial"], int)
    (root / ".claude/state/last-codex-review.json").unlink()
    (root / ".claude/state/last-review-stamps.json").unlink()
    for out, err in TEXTS + [("", "")]:                     # the same prompt again, refused: its row is spent
        state, stamps = _hook(root, _dispatch("adversarial"), stdout=out, stderr=err)
        assert state is None and stamps == {}, (out, err, state, stamps)


def test_a_broker_refusal_records_nothing_whatever_stream_it_is_on(tmp_path):
    root = _repo(tmp_path)
    banner = "[review-broker] BLOCK -- expected exactly one prompt argument.\n"
    for out, err in (("", banner), (banner, "")):          # stderr, or redirected 2>&1
        state, stamps = _hook(root, _dispatch("adversarial") + " extra", stdout=out, stderr=err)
        assert state is None and stamps == {}, (state, stamps)


def test_a_refused_leg_beside_a_launched_one_earns_no_stamp(tmp_path):
    cmd = _dispatch("adversarial") + " extra; " + _dispatch("perf")
    root = _repo(tmp_path)
    _row(root, "perf", "/x/p.out")
    _state, stamps = _hook(root, cmd, stdout=_job("perf", "/x/p.out") + "\n",
                           stderr="[review-broker] BLOCK -- expected exactly one prompt argument.\n")
    entry = stamps.get(TODO, {})
    assert isinstance(entry.get("perf"), int) and not entry.get("adversarial"), entry
    assert _state["review_kind"] == "perf" and _state["log_file"] == "/x/p.out", _state


def test_a_refused_section_never_takes_its_same_kind_siblings_stamp(tmp_path):
    root = _repo(tmp_path)
    (root / "todo/00-x/TODO-02-y.md").write_text("# y\n## 35. Thirty-five\n")
    other = "todo/00-x/TODO-02-y.md"
    cmd = (_dispatch("adversarial") + " extra; "
           + f"{BROKER} " + shlex.quote(_prompt("adversarial", other, 35)))
    _row(root, "adversarial", "/x/b.out", section=35, todo=other)
    _state, stamps = _hook(root, cmd, stdout=_job("adversarial", "/x/b.out") + "\n",
                           stderr="[review-broker] BLOCK -- expected exactly one prompt argument.\n")
    assert not stamps.get(TODO, {}).get("adversarial"), stamps
    assert isinstance(stamps.get(other, {}).get("adversarial"), int), stamps
    assert stamps[other].get("adversarial_section") == "35", stamps[other]


def test_a_quoted_launch_line_in_a_review_stamps_nothing_of_its_own(tmp_path):
    # A direct review streams its text to stdout; it quotes a real broker job of
    # another TODO. Only the direct review's own receipt earns a stamp.
    root = _repo(tmp_path)
    other = "todo/00-x/TODO-02-y.md"
    (root / other).write_text("# y\n## 9. Nine\n")
    direct_log = "/r/20261121-1-1-adversarial-direct.out"
    _row(root, "adversarial", direct_log, head="a" * 40)
    _row(root, "adversarial", "/x/q.out", section=9, todo=other)       # a same-kind job the review quotes
    cmd = "bash scripts/codex-dispatch.sh " + shlex.quote(_prompt("adversarial"))
    state, stamps = _hook(root, cmd, stdout="review text\n" + _job("adversarial", "/x/q.out") + "\nmore\n",
                          stderr=f"[codex-dispatch] transcript: {direct_log}\n")
    assert isinstance(stamps.get(TODO, {}).get("adversarial"), int), stamps
    assert other not in stamps, stamps
    # Auto-receive is bound to the review's own log, never the quoted job's.
    assert state["log_file"] == direct_log, state
    # The stamp names the commit the review launched on, not the hook's HEAD.
    assert stamps[TODO].get("adversarial_head") == "a" * 40, stamps[TODO]


def test_a_lone_launch_claimed_only_on_stdout_is_not_enough_without_a_receipt(tmp_path):
    cmd = "bash scripts/codex-dispatch.sh " + shlex.quote(_prompt("adversarial"))
    _state, stamps = _hook(_repo(tmp_path), cmd, stdout="[codex-dispatch] transcript: /r/x-adversarial-direct.out\n")
    assert stamps == {}, stamps


def test_a_prompt_naming_the_background_wrapper_still_needs_a_launch_line(tmp_path):
    cmd = f"{BROKER} '[review-kind: adversarial] {TODO} section 1 review scripts/codex-bg-dispatch.sh' extra"
    state, stamps = _hook(_repo(tmp_path), cmd, stdout="[review-broker] BLOCK -- expected exactly one prompt argument.\n")
    assert state is None and stamps == {}, (state, stamps)


def test_a_receive_leaves_another_sessions_review_pending(tmp_path):
    root = _repo(tmp_path)
    state = root / ".claude/state/last-codex-review.json"
    state.write_text(json.dumps({"timestamp_ns": 1, "received": False, "session_id": "B"}))
    payload = {"tool_name": "Skill", "session_id": "A",
               "tool_input": {"skill": "superpowers:receiving-code-review"}}
    subprocess.run([sys.executable, str(HOOK)], input=json.dumps(payload), text=True, cwd=root,
                   capture_output=True, timeout=60)
    assert json.loads(state.read_text())["received"] is False


def _locked(path):
    import fcntl
    fd = os.open(str(path) + ".lock", os.O_RDWR | os.O_CREAT, 0o644)
    fcntl.flock(fd, fcntl.LOCK_EX)
    return fd


def test_a_trigger_is_not_published_without_the_lock(tmp_path):
    path = tmp_path / "last-codex-review.json"
    path.write_text(json.dumps({"timestamp_ns": 1, "review_kind": "round"}))
    fd = _locked(path)
    try:
        ok, _err = crc._publish_trigger(path, {"timestamp_ns": 5, "review_kind": "perf"})
    finally:
        os.close(fd)
    assert not ok and json.loads(path.read_text())["review_kind"] == "round"


def test_a_skip_whose_reset_cannot_be_made_is_reported(tmp_path):
    scg = importlib.import_module("section_commit_gate")
    state = tmp_path / ".claude/state/last-codex-review.json"
    state.parent.mkdir(parents=True)
    state.write_text(json.dumps({"timestamp_ns": 1, "received": True}))
    fd = _locked(state)
    try:
        assert scg._reset_review_state(tmp_path) is False
    finally:
        os.close(fd)
    assert scg._reset_review_state(tmp_path) is True
    assert json.loads(state.read_text())["received"] is False
    assert scg._reset_review_state(tmp_path) is True          # already reset


def test_the_broker_ends_a_review_past_its_runtime_limit(tmp_path):
    import time
    repo = _repo(tmp_path / "r")
    fake = tmp_path / "companion.js"
    # Prints and does not end on its own within the limit; bounded at 20 s so a
    # broken limit cannot leave it running.
    fake.write_text("setInterval(() => process.stdout.write('.'), 200);\n"
                    "setTimeout(() => process.exit(0), 20000);\n")
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1",
           "CODEX_REVIEW_MAX_SECS": "2"}
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                        f"[review-kind: adversarial] {TODO} section 1 body"],
                       capture_output=True, text=True, timeout=60, cwd=repo, env=env)
    assert r.returncode == 0, r.stderr
    log = pathlib.Path(json.loads(r.stdout.strip().splitlines()[-1])["logFile"])
    done = pathlib.Path(str(log) + ".done")
    t = time.monotonic()
    while not done.exists() and time.monotonic() - t < 45:
        time.sleep(0.5)
    assert done.exists() and done.read_text().strip() == "124", (done.exists(), log.read_text()[-200:])


LIMIT = REPO / "scripts/overnight/review-runtime-limit.sh"


def test_the_runtime_limit_ends_a_descendant_that_ignores_term(tmp_path):
    import signal
    import time
    out = tmp_path / "ticks"
    pg = tmp_path / "pgid"
    # The leader exits on TERM; its child ignores TERM and keeps writing
    # (bounded at 60 ticks so a broken limit cannot run on).
    cmd = (f"echo $$ > {pg}; ( trap '' TERM; for i in $(seq 60); do echo $i >> {out}; sleep 0.2; done ) & "
           "wait")
    try:
        r = subprocess.run(["bash", str(LIMIT), "2", cmd], capture_output=True, text=True, timeout=30)
        assert r.returncode == 124, (r.returncode, r.stderr)
        size = out.stat().st_size
        time.sleep(1.2)
        assert out.stat().st_size == size, "a process of the attempt wrote after the limit returned"
    finally:
        try:
            os.killpg(int(pg.read_text().strip()), signal.SIGKILL)
        except (OSError, ValueError):  # the group is already gone: the expected case
            pass


def test_the_runtime_limit_passes_a_normal_status_through(tmp_path):
    r = subprocess.run(["bash", str(LIMIT), "30", "exit 3"], capture_output=True, text=True, timeout=30)
    assert r.returncode == 3, r
    assert subprocess.run(["bash", str(LIMIT), "0", "true"], capture_output=True, timeout=10).returncode == 2


def test_a_bad_runtime_limit_is_refused(tmp_path):
    env = {**os.environ, "CODEX_OUTAGE_OVERRIDE": "1", "CODEX_REVIEW_MAX_SECS": "soon",
           "CODEX_COMPANION_PATH": str(tmp_path / "c.js")}
    (tmp_path / "c.js").write_text("")
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                        f"[review-kind: adversarial] {TODO} section 1 body"],
                       capture_output=True, text=True, timeout=60, cwd=_repo(tmp_path / "r"), env=env)
    assert r.returncode == 2 and "[review-broker] BLOCK" in r.stderr, r.stderr


def test_a_trigger_never_replaces_a_newer_one(tmp_path):
    path = tmp_path / "last-codex-review.json"
    path.write_text(json.dumps({"timestamp_ns": 20, "review_kind": "round"}))
    crc._publish_trigger(path, {"timestamp_ns": 10, "review_kind": "adversarial"})
    assert json.loads(path.read_text())["review_kind"] == "round"
    crc._publish_trigger(path, {"timestamp_ns": 30, "review_kind": "perf"})
    assert json.loads(path.read_text())["review_kind"] == "perf"


def test_a_receive_that_cannot_take_the_lock_leaves_the_review_pending(tmp_path):
    import fcntl
    path = tmp_path / "last-codex-review.json"
    path.write_text(json.dumps({"timestamp_ns": 1, "received": False}))
    fd = os.open(str(path) + ".lock", os.O_RDWR | os.O_CREAT, 0o644)
    fcntl.flock(fd, fcntl.LOCK_EX)
    try:
        got = crc._update_state(path, lambda cur: {**cur, "received": True})
    finally:
        os.close(fd)
    assert got is None and json.loads(path.read_text())["received"] is False


def test_a_wrapper_call_beside_a_background_fallback_still_needs_its_receipt(tmp_path):
    root = _repo(tmp_path)
    bg = json.dumps({"kind": "adversarial", "jobId": "bg:1", "logFile": "/x/bg.out"})
    for cmd in (_dispatch("adversarial") + " || bash scripts/codex-bg-dispatch.sh " + shlex.quote(_prompt("adversarial")),
                "test -f scripts/codex-bg-dispatch.sh && " + _dispatch("adversarial")):
        state, stamps = _hook(root, cmd, stdout=bg + "\n")
        assert state is None and stamps == {}, (cmd, state, stamps)


def test_the_direct_receipt_hashes_the_callers_prompt(tmp_path):
    import hashlib
    import time
    repo = _repo(tmp_path / "r")
    fake = tmp_path / "companion.js"
    fake.write_text("process.stdout.write('Verdict: approve\\nHIGHEST: none\\n');\n")
    prompt = _prompt("round")                      # a pinned pass: the dispatcher appends its lenses
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1",
           "REVIEW_BASE": "HEAD"}                  # a later pass names its section start
    _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), prompt], capture_output=True, text=True,
                   timeout=60, cwd=repo, env=env)
    rows = [json.loads(x) for x in (repo / ".claude/overnight/reviews/manifest.jsonl").read_text().splitlines()]
    want = hashlib.sha256(prompt.encode()).hexdigest()
    assert rows and rows[-1]["prompt_sha256"] == want, (rows[-1:], want)


def test_a_quoted_wrapper_path_with_a_space_still_needs_its_receipt(tmp_path):
    cmd = "false && bash '/opt/my tools/scripts/codex-dispatch.sh' " + shlex.quote(_prompt("adversarial"))
    state, stamps = _hook(_repo(tmp_path), cmd)
    assert state is None and stamps == {}, (state, stamps)


def test_the_heredoc_template_claims_its_receipt(tmp_path):
    root = _repo(tmp_path)
    body = _prompt("adversarial")
    _row(root, "adversarial", "/x/h.out", prompt=body)        # the dispatcher hashed $PROMPT, newline stripped
    cmd = "PROMPT=$(cat <<'EOF'\n" + body + "\nEOF\n)\nbash scripts/codex-dispatch.sh \"$PROMPT\""
    state, stamps = _hook(root, cmd)
    assert state and state["log_file"] == "/x/h.out", state


def test_the_limit_reports_124_even_when_it_missed_the_term_window(tmp_path):
    import signal
    import time
    pg = tmp_path / "pgid"
    proc = subprocess.Popen(["bash", str(LIMIT), "2", f"echo $$ > {pg}; sleep 30"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.5)
        os.kill(proc.pid, signal.SIGSTOP)          # the supervisor sleeps through TERM and the deadline
        time.sleep(3.5)
        os.kill(proc.pid, signal.SIGCONT)
        assert proc.wait(timeout=20) == 124
    finally:
        if proc.poll() is None:
            proc.kill()
        try:
            os.killpg(int(pg.read_text().strip()), signal.SIGKILL)
        except (OSError, ValueError):  # the group is already gone: the expected case
            pass



def test_an_unreadable_ledger_credits_nothing(tmp_path):
    root = _repo(tmp_path)
    _row(root, "adversarial", "/x/a.out")
    (root / ".claude/state/credited-receipts.json").write_text("{not json")
    state, stamps = _hook(root, _dispatch("adversarial"))
    assert state is None and stamps == {}, (state, stamps)
    assert (root / ".claude/state/credited-receipts.json").read_text() == "{not json"


def test_two_launched_legs_after_a_refused_one_are_each_stamped_and_name_no_single_target(tmp_path):
    root = _repo(tmp_path)
    cmd = (_dispatch("round") + " extra; " + _dispatch("adversarial") + "; " + _dispatch("perf"))
    _row(root, "adversarial", "/x/a.out")
    _row(root, "perf", "/x/p.out")
    state, stamps = _hook(root, cmd)
    assert state["review_kind"] == "bundle" and state["log_file"] == "", state
    e = stamps.get(TODO, {})
    assert isinstance(e.get("adversarial"), int) and isinstance(e.get("perf"), int), e


def test_the_limit_polls_without_starting_a_process(tmp_path):
    bindir = tmp_path / "bin"
    bindir.mkdir()
    used = tmp_path / "used"
    (bindir / "sleep").write_text(f'#!/bin/sh\n: > "{used}"\nexec "{shutil.which("sleep")}" "$@"\n')
    (bindir / "sleep").chmod(0o755)
    done = subprocess.run(["bash", str(LIMIT), "5", f"{sys.executable} -c 'import time; time.sleep(0.6)'"],
                          capture_output=True, text=True, timeout=30,
                          env={**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"})
    assert done.returncode == 0 and not used.exists(), done


def test_the_limit_reads_the_state_after_a_name_holding_spaces(tmp_path):
    named = tmp_path / "review Z job"
    shutil.copy(shutil.which("sleep"), named)          # the process name is the executable's: "review Z job"
    began = time.monotonic()
    done = subprocess.run(["bash", str(LIMIT), "1", f"exec {shlex.quote(str(named))} 30"], capture_output=True,
                          text=True, timeout=20)
    assert done.returncode == 124 and time.monotonic() - began < 2.5, done


def test_a_command_seen_ending_after_the_deadline_is_the_limits(tmp_path):
    """The supervisor is not scheduled across the deadline and the command ends meanwhile: still 124."""
    proc = subprocess.Popen(["bash", str(LIMIT), "1", f"{sys.executable} -c 'import time; time.sleep(1.15)'"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.3)
        os.kill(proc.pid, signal.SIGSTOP)
        time.sleep(1.5)
        os.kill(proc.pid, signal.SIGCONT)
        assert proc.wait(timeout=10) == 124
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def _gone(pid, within=3.0):
    """Whether `pid` is gone (or a zombie no one can signal into running again) within `within` seconds."""
    end = time.monotonic() + within
    while True:                                        # checked at least once, even with no time to wait
        try:
            with open(f"/proc/{pid}/stat") as fh:
                if fh.read().rsplit(") ", 1)[1].startswith("Z"):
                    return True
        except (FileNotFoundError, ProcessLookupError):
            return True
        if time.monotonic() >= end:
            return False
        time.sleep(0.05)


def test_cancelling_the_limit_ends_its_command(tmp_path):
    pidfile = tmp_path / "pid"
    proc = subprocess.Popen(["bash", str(LIMIT), "30", f"echo $$ > {pidfile}; exec sleep 30"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        end = time.monotonic() + 5
        while not pidfile.exists() or not pidfile.read_text().strip():
            assert time.monotonic() < end
            time.sleep(0.05)
        proc.terminate()
        assert proc.wait(timeout=10) == 143
        assert _gone(int(pidfile.read_text()))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        if pidfile.exists() and not _gone(int(pidfile.read_text()), 0):
            os.kill(int(pidfile.read_text()), signal.SIGKILL)


def test_the_limit_ends_a_session_its_command_started(tmp_path):
    """A step that starts its own session (git under the candidate reader) is ended with the attempt, even
    when the step's parent ignores TERM and only the KILL at the deadline ends it."""
    pidfile = tmp_path / "pid"
    cmd = f'trap "" TERM; setsid sh -c "echo \\$\\$ > {pidfile}; exec sleep 30" & wait'
    try:
        done = subprocess.run(["bash", str(LIMIT), "1", cmd], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=20)
        assert done.returncode == 124
        assert _gone(int(pidfile.read_text()))
    finally:
        if pidfile.exists() and not _gone(int(pidfile.read_text()), 0):
            os.kill(int(pidfile.read_text()), signal.SIGKILL)


def test_a_process_name_holding_a_newline_does_not_stop_the_limit(tmp_path):
    """The supervisor reads every process on the host: an unrelated one named across lines must not end it."""
    odd = tmp_path / "x\ny) Z 1"
    shutil.copy(shutil.which("sleep"), odd)
    other = subprocess.Popen([str(odd), "30"])
    pidfile = tmp_path / "pid"
    try:
        proc = subprocess.Popen(["bash", str(LIMIT), "30", f"echo $$ > {pidfile}; exec sleep 30"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        end = time.monotonic() + 5
        while not pidfile.exists() or not pidfile.read_text().strip():
            assert time.monotonic() < end
            time.sleep(0.05)
        proc.terminate()
        assert proc.wait(timeout=10) == 143, proc.stderr.read()
        assert _gone(int(pidfile.read_text()))
    finally:
        other.kill()
        other.wait()


def test_a_session_started_by_a_term_handler_is_ended_with_the_attempt(tmp_path):
    """The handler starts its cleanup in a session of its own and exits at once: it was not there when the
    TERM went out, and its parent is gone, so only a supervisor its orphans return to can still end it."""
    pidfile = tmp_path / "pid"
    cmd = (f'trap \'setsid sh -c "echo \\$\\$ > {pidfile}; exec sleep 30" & exit 0\' TERM; '
           'sleep 30 & wait')
    try:
        done = subprocess.run(["bash", str(LIMIT), "2", cmd], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=20)
        assert done.returncode == 124
        # Either the warden's group KILL ended the cleanup before it left the group (it never writes its id),
        # or it reached its own session, wrote its id, and came back to the supervisor as an orphan. In both
        # orders nothing it started may outlive the attempt.
        end = time.monotonic() + 3
        while (not pidfile.exists() or not pidfile.read_text().strip()) and time.monotonic() < end:
            time.sleep(0.05)
        if pidfile.exists() and pidfile.read_text().strip():
            assert _gone(int(pidfile.read_text()))
    finally:
        if pidfile.exists() and pidfile.read_text().strip() and not _gone(int(pidfile.read_text()), 0):
            os.kill(int(pidfile.read_text()), signal.SIGKILL)


def _limiter_in_process(tmp_path, body):
    """Runs the limiter's main() in a child python with `body` patching it first; returns (rc, spawned)."""
    import sys
    script = tmp_path / "drive.py"
    script.write_text("import importlib.util, os, sys\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n"
                      "spawned = []\n"
                      "real_spawn = os.posix_spawnp\n"
                      "def spawn(*a, **k):\n    spawned.append(a[1]); return real_spawn(*a, **k)\n"
                      "os.posix_spawnp = spawn\n" + body +
                      "rc = rl.main(sys.argv[1:])\nprint('spawned', len(spawned)); sys.exit(rc)\n")
    return subprocess.run([sys.executable, str(script), "30", "true"], capture_output=True, text=True, timeout=30)


def test_a_deadline_that_passes_while_the_supervisor_sets_up_runs_nothing(tmp_path):
    # The parse reads the clock once; every later read is past the deadline (a host that stalled the setup).
    done = _limiter_in_process(tmp_path, "calls = [0]\nreal = rl.now_cs\n"
                                         "def late():\n    calls[0] += 1\n"
                                         "    return real() if calls[0] == 1 else real() + 10**6\n"
                                         "rl.now_cs = late\n")
    assert done.returncode == 124 and "spawned 0" in done.stdout, done


def test_a_cancellation_before_the_start_runs_nothing(tmp_path):
    done = _limiter_in_process(tmp_path, "import signal\nreal_mask = signal.pthread_sigmask\n"
                                         "def mask(how, sigs):\n"
                                         "    if how == signal.SIG_BLOCK:\n        os.kill(os.getpid(), signal.SIGTERM)\n"
                                         "    return real_mask(how, sigs)\n"
                                         "signal.pthread_sigmask = mask\n")
    assert done.returncode == 143 and "spawned 0" in done.stdout, done


def test_a_number_given_up_and_reused_is_never_signalled(tmp_path):
    """A member's number freed and taken by an unrelated process between the walk and the signal: only a
    process held by a pidfd while proved a member is signalled, so the stranger lives. Run in a child that
    has no other children, so nothing of the test's own is in reach."""
    import sys
    script = tmp_path / "reuse.py"
    script.write_text("import importlib.util, os, signal, subprocess, time\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n"
                      # Not this process's child: started by a shell that exits at once.
                      "pid = int(subprocess.run(['sh', '-c', 'sleep 30 >/dev/null 2>&1 & echo $!'], capture_output=True,"
                      " text=True, timeout=10).stdout)\n"
                      "real, told = rl._stat, []\n"
                      "def lying(p):\n"
                      "    if int(p) == pid and not told:\n        told.append(p); return (b'S', os.getpid())\n"
                      "    return real(p)\n"
                      "rl._stat = lying\n"
                      "n = rl.signal_all(signal.SIGTERM)[0]\n"
                      "time.sleep(0.2)\n"
                      "alive = os.path.exists(f'/proc/{pid}') and "
                      "not open(f'/proc/{pid}/stat').read().rsplit(') ', 1)[1].startswith('Z')\n"
                      "os.kill(pid, signal.SIGTERM)\n"
                      "print('told' if told else 'untold', n, alive)\n")
    done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    assert done.stdout.split() == ["told", "0", "True"], done

def test_the_teardown_ends_by_the_deadline(tmp_path):
    """TERM ignored by a descendant: it is killed before the deadline, and the answer comes by it."""
    began = time.monotonic()
    done = subprocess.run(["bash", str(LIMIT), "2", 'trap "" TERM; sh -c \'trap "" TERM; sleep 30\' & wait'],
                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, timeout=20)
    took = time.monotonic() - began
    # The limiter ends the attempt by its deadline, measured from its own start; this clock also counts bash and
    # Python starting it (tens of ms idle, more on a loaded host), so the bound is the deadline plus that start-up
    # slack. Without the KILL the descendant would run its full 30 s.
    assert done.returncode == 124 and took < 2.5, (took, done.stderr)   # KILLed by the deadline


def test_an_attempt_that_never_finishes_ending_is_answered_by_the_deadline(tmp_path):
    """A process the kernel keeps after KILL (uninterruptible I/O): no fresh budget is started after the
    deadline, the limit answers by it. Modelled in a child: no signal is delivered and no child is ever
    reaped."""
    import sys
    script = tmp_path / "stuck.py"
    script.write_text("import importlib.util, os, sys, time\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n"
                      "rl.signal_all = lambda sig, sent=None, cutoff=None: (0, 0)\n"
                      "os.waitpid = lambda pid, flags: (0, 0)\n"
                      "began = time.monotonic()\n"
                      "rc = rl.main(['2', 'true'])   # exits at once; the model never reaps it\n"
                      "print(rc, round(time.monotonic() - began, 2), flush=True)\n"
                      "os._exit(0)\n")
    proc = subprocess.Popen([sys.executable, str(script)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            start_new_session=True)
    try:
        out, err = proc.communicate(timeout=30)
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
    rc, took = out.split()
    assert rc == "124" and float(took) < 2.5, (out, err)


def test_a_cancellation_held_behind_the_mask_runs_nothing(tmp_path):
    # Delivered after the mask is taken: pending in the kernel, never seen by the handler before the start.
    done = _limiter_in_process(tmp_path, "import signal\nreal_mask = signal.pthread_sigmask\n"
                                         "def mask(how, sigs):\n    old = real_mask(how, sigs)\n"
                                         "    if how == signal.SIG_BLOCK:\n        os.kill(os.getpid(), signal.SIGTERM)\n"
                                         "    return old\n"
                                         "signal.pthread_sigmask = mask\n")
    assert done.returncode == 143 and "spawned 0" in done.stdout, done


def test_a_member_whose_first_thread_ended_is_still_ended(tmp_path):
    """A process whose leader thread exited while another runs shows Z in its stat record; it is still a
    member and is ended with the attempt."""
    import sys
    pidfile = tmp_path / "member.pid"
    member = ("import ctypes, os, threading, time\n"
              f"open({str(pidfile)!r} + '.part', 'w').write(str(os.getpid()))\n"
              f"os.rename({str(pidfile)!r} + '.part', {str(pidfile)!r})\n"
              "threading.Thread(target=time.sleep, args=(60,)).start()\n"
              "ctypes.CDLL(None).pthread_exit(None)\n")
    script = tmp_path / "member.py"
    script.write_text(member)
    cmd = f"{sys.executable} {script} & wait"
    try:
        done = subprocess.run([str(LIMIT), "2", cmd], capture_output=True, text=True, timeout=30)
        assert done.returncode == 124, done
        pid = int(pidfile.read_text())
        assert not os.path.exists(f"/proc/{pid}"), "a member outlived the attempt"
    finally:
        try:
            os.kill(int(pidfile.read_text()), signal.SIGKILL)
        except (FileNotFoundError, ValueError, ProcessLookupError):   # never started, or already gone
            pass


def test_a_member_that_cannot_be_held_is_counted_not_skipped(tmp_path):
    """pidfd_open failing for a reason other than the process's exit (descriptor pressure) is reported as
    unheld, never taken for a finished member."""
    import sys
    script = tmp_path / "unheld.py"
    script.write_text("import errno, importlib.util, os, signal, subprocess\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n"
                      "child = subprocess.Popen(['sleep', '30'])\n"
                      "real = os.pidfd_open\n"
                      "def full(pid, flags=0):\n"
                      "    if pid == child.pid:\n        raise OSError(errno.EMFILE, 'Too many open files')\n"
                      "    return real(pid, flags)\n"
                      "os.pidfd_open = full\n"
                      "print(*rl.signal_all(signal.SIGTERM))\n"
                      "child.terminate(); child.wait()\n")
    done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    assert done.stdout.split() == ["0", "1"], done


def _uptime_cs():
    with open("/proc/uptime") as f:
        up = f.read().split()[0]
    whole, frac = up.split(".")
    return int(whole) * 100 + int(frac[:2].ljust(2, "0"))


def test_the_job_supervisor_publishes_a_review_its_deadline_ended(tmp_path):
    """One supervisor for the detached job: the review it ends at the steps' deadline is published as 124 by
    the final one (a limiter nested in another had its grace end the job before it could publish)."""
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    end = _uptime_cs() + 150
    r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log),
                        str(prompt), "--publish-by", str(end + 20), "--until-cs", str(end),
                        f"echo started >> {log}; sleep 30"], capture_output=True, text=True, timeout=30)
    done = pathlib.Path(str(log) + ".done")
    assert r.returncode == 124 and done.read_text().strip() == "124", (r, done.exists())
    assert "started" in log.read_text() and not prompt.exists()


def test_the_job_supervisor_leaves_a_claimed_result_alone(tmp_path):
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    log.write_text("owned elsewhere\n")
    prompt.write_text("p")
    mark = tmp_path / "ran"
    r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log),
                        str(prompt), "--no-deadline", f"touch {mark}"], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and not mark.exists() and log.read_text() == "owned elsewhere\n", r
    assert not pathlib.Path(str(log) + ".done").exists()


def test_a_stuck_teardown_with_no_deadline_ends_within_its_own_budget(tmp_path):
    """No deadline: a process the kernel keeps after KILL is reported once the teardown's own budget is spent,
    never waited for until the 'no deadline' horizon (centuries) with a /proc walk every few milliseconds."""
    import sys
    script = tmp_path / "stuck.py"
    script.write_text("import importlib.util, os, sys, time\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n"
                      "rl.signal_all = lambda sig, sent=None, cutoff=None: (0, 0)\n"
                      "real = os.waitpid\n"
                      "seen = []\n"
                      "def waitpid(pid, flags):\n"
                      "    if not seen:\n"
                      "        got = real(pid, flags)\n"
                      "        if got[0]:\n"
                      "            seen.append(got)\n"
                      "        return got\n"
                      "    return (0, 0)\n"
                      "os.waitpid = waitpid\n"
                      "began = time.monotonic()\n"
                      "rc = rl.main(['--no-deadline', 'true'])\n"
                      "print(rc, round(time.monotonic() - began, 2), flush=True)\n"
                      "os._exit(0)\n")
    proc = subprocess.Popen([sys.executable, str(script)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            start_new_session=True)
    try:
        out, err = proc.communicate(timeout=30)
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
    rc, took = out.split()
    assert rc == "0" and float(took) < 5, (out, err)


def test_a_job_first_scheduled_after_its_deadline_publishes_the_limit(tmp_path):
    """A detached job the broker handed off but which first ran after the steps' deadline: it still claims the
    result and publishes 124, so the waiter sees a finished attempt, never a review pending for ever."""
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    mark = tmp_path / "ran"
    end = _uptime_cs() - 50                    # the steps' deadline has passed; the final one has not
    r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log),
                        str(prompt), "--publish-by", str(end + 1000), "--until-cs", str(end), f"touch {mark}"],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 124 and not mark.exists(), r
    assert pathlib.Path(str(log) + ".done").read_text().strip() == "124" and not prompt.exists()
    # A result another owner holds is left alone, late or not.
    other = tmp_path / "o.out"
    other.write_text("owned\n")
    r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(other),
                        str(prompt), "--publish-by", str(end + 1000), "--until-cs", str(end), f"touch {mark}"],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and other.read_text() == "owned\n" and not pathlib.Path(str(other) + ".done").exists()


def test_a_cancellation_during_the_claim_is_published(tmp_path):
    """TERM to the job's supervisor while its claim runs: the cancellation is watched from the start, so the
    claimed result is published with the cancellation's status and nothing is run."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    mark = tmp_path / "ran"
    script = tmp_path / "cancel.py"
    script.write_text("import importlib.util, os, signal, sys\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n"
                      "real = rl._result.claim\n"
                      "def claim(log):\n"
                      "    got = real(log)\n"
                      "    os.kill(os.getpid(), signal.SIGTERM)   # lands after the claim, before the review\n"
                      "    return got\n"
                      "rl._result.claim = claim\n"
                      f"sys.exit(rl.main(['--job', {str(log)!r}, {str(prompt)!r}, '--no-deadline', 'touch {mark}']))\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 128 + signal.SIGTERM and not mark.exists(), r
    assert pathlib.Path(str(log) + ".done").read_text().strip() == str(128 + signal.SIGTERM)


def test_a_handoff_larger_than_the_pipe_does_not_stall_the_broker(tmp_path):
    """The fallback job's command can outgrow the pipe (a long checkout path, quoted several times): the
    supervisor reads the hand-off while the broker runs, so the broker's write completes and it exits."""
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    mark = tmp_path / "launched"
    record = b'response {"logFile": 1}\njob touch ' + str(mark).encode() + b' #' + b'x' * 100000 + b'\nstep answered\n'
    writer = f"import os; os.write(int(os.environ['REVIEW_BROKER_HANDOFF_FD']), {record!r})"
    r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--broker", str(log),
                        str(prompt), "--no-deadline", f"python3 -c {shlex.quote(writer)}"],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and r.stdout == '{"logFile": 1}\n', r
    t = time.monotonic()
    while not mark.exists() and time.monotonic() - t < 10:
        time.sleep(0.1)
    assert mark.exists()


def _rl_script(tmp_path, body):
    """A child that loads the limiter, applies `body` (patches), and runs the rest of `body`."""
    script = tmp_path / "rl_child.py"
    script.write_text("import importlib.util, os, signal, sys, time\n"
                      f"spec = importlib.util.spec_from_file_location('rl', {str(LIMIT.parent / 'review_runtime_limit.py')!r})\n"
                      "rl = importlib.util.module_from_spec(spec); spec.loader.exec_module(rl)\n" + body)
    return script


def test_an_answer_the_caller_cannot_receive_is_a_failed_dispatch(tmp_path):
    """The supervisor delivers the broker's answer itself and checks the write: an answer that could not be
    written is exit 1, never a success with no job handle."""
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    record = b'response {"logFile": 1}\nstep answered\n'
    writer = f"import os; os.write(int(os.environ['REVIEW_BROKER_HANDOFF_FD']), {record!r})"
    with open("/dev/full", "w") as full:
        r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--broker", str(log),
                            str(prompt), "--no-deadline", f"python3 -c {shlex.quote(writer)}"],
                           stdout=full, stderr=subprocess.PIPE, text=True, timeout=30)
    assert r.returncode == 1 and "could not be delivered" in r.stderr, r
    r = subprocess.run(["python3", str(REPO / "scripts/overnight/review_runtime_limit.py"), "--broker", str(log),
                        str(prompt), "--no-deadline", f"python3 -c {shlex.quote(writer)}"],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and r.stdout == '{"logFile": 1}\n', r


def test_a_review_that_cannot_be_started_after_the_claim_is_published_as_failed(tmp_path):
    """A process limit at the review's start, after the job owns the result: the owner publishes 1."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    script = _rl_script(tmp_path, "import errno\n"
                        "real = os.posix_spawnp\n"
                        "def refuse(path, argv, *a, **k):\n"
                        "    if len(argv) > 1 and argv[1] == rl.WARDEN:\n"
                        "        raise OSError(errno.EAGAIN, 'Resource temporarily unavailable')\n"
                        "    return real(path, argv, *a, **k)\n"
                        "os.posix_spawnp = refuse\n"
                        f"sys.exit(rl.main(['--job', {str(log)!r}, {str(prompt)!r}, '--no-deadline', 'true']))\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    # The job's diagnostics for its attempt land in its log, with the review's own output.
    assert r.returncode == 1 and "could not be started" in log.read_text(), (r, log.read_text())
    assert pathlib.Path(str(log) + ".done").read_text().strip() == "1"


def test_the_job_claims_and_publishes_in_one_process(tmp_path):
    """The class behind three late-claim findings: a claim handed to a helper whose wait can time out. The
    job's supervisor makes both calls itself, so no helper is started for its result at all."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    script = _rl_script(tmp_path, "def no_helper(*a, **k):\n"
                        "    raise AssertionError('the job handed its result to a helper')\n"
                        "rl._result_step = no_helper\n"
                        f"sys.exit(rl.main(['--job', {str(log)!r}, {str(prompt)!r}, '--no-deadline', 'exit 3']))\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 3, r
    assert pathlib.Path(str(log) + ".done").read_text().strip() == "3" and not prompt.exists()


def test_a_cancelled_publication_wait_ends_and_the_helper_holds_no_caller_stream(tmp_path):
    """A publication helper stalled in I/O: a cancellation ends the supervisor's wait within a second, and
    the helper has streams of its own, so a caller capturing the output sees EOF when the supervisor ends."""
    import sys
    here = tmp_path / "here"
    here.mkdir()
    (here / "review_result.py").write_text("import sys, time\nprint('helper says', file=sys.stderr, flush=True)\n"
                                           "time.sleep(4)\n")
    script = _rl_script(tmp_path, f"rl.HERE = {str(here)!r}\n"
                        "class C:\n    sig = 143\n    at = rl.now_cs()\n"
                        "began = time.monotonic()\n"
                        "rc = rl._result_step(['publish', 'x', '1'], rl.now_cs() + 100_000, C())\n"
                        "print(rc, round(time.monotonic() - began, 2), flush=True)\n")
    began = time.monotonic()
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    took = time.monotonic() - began
    rc, waited = r.stdout.split()
    assert rc == "None" and float(waited) < 1.6 and took < 3, (r, took)
    assert "helper says" in r.stderr, r


def _full_pipe():
    """A pipe whose buffer is full; the caller keeps the read end open and never drains it."""
    rd, wr = os.pipe()
    os.set_blocking(wr, False)
    try:
        while True:
            os.write(wr, b"x" * 65536)
    except BlockingIOError:
        pass
    os.set_blocking(wr, True)
    return rd, wr


def test_an_answer_to_a_reader_that_stopped_reading_ends_at_the_deadline(tmp_path):
    """The caller's stdout pipe is full and its reader still open: the answer waits for room only until the
    deadline, so the supervisor exits (1, the answer undelivered) instead of hanging."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    record = b'response {"logFile": 1}\nstep answered\n'
    writer = f"import os; os.write(int(os.environ['REVIEW_BROKER_HANDOFF_FD']), {record!r})"
    rd, wr = _full_pipe()
    end = _uptime_cs() + 150
    began = time.monotonic()
    try:
        r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/review_runtime_limit.py"), "--broker",
                            str(log), str(prompt), "--publish-by", str(end + 50), "--until-cs", str(end),
                            f"python3 -c {shlex.quote(writer)}"], stdout=wr, stderr=subprocess.PIPE, text=True,
                           timeout=30)
    finally:
        os.close(wr)
        os.close(rd)
    assert r.returncode == 1 and "could not be delivered" in r.stderr and time.monotonic() - began < 6, r


def test_diagnostics_to_a_full_stderr_end_at_the_deadline(tmp_path):
    """A caller that waits for the supervisor before draining stderr: a diagnostic waits for room only until
    the deadline, and everything after it is dropped rather than waited on."""
    import sys
    rd, wr = _full_pipe()
    script = _rl_script(tmp_path, "os.dup2(int(sys.argv[1]), 2)\n"
                        "sys.stderr = rl.Bounded(2, rl.now_cs() + 50)\n"
                        "began = time.monotonic()\n"
                        "for _ in range(5):\n"
                        "    print('x' * 10000, file=sys.stderr)\n"
                        "print(round(time.monotonic() - began, 2), flush=True)\n")
    try:
        r = subprocess.run([sys.executable, str(script), str(wr)], capture_output=True, text=True, timeout=30,
                           pass_fds=(wr,))
    finally:
        os.close(wr)
        os.close(rd)
    assert r.returncode == 0 and float(r.stdout) < 1.5, r


def test_a_job_whose_supervisor_died_takes_its_review_with_it_and_is_recovered(tmp_path):
    """The job's supervisor ends without publishing (out of memory): the attempt's warden ends its whole group
    the moment the supervisor's lifeline closes, so nothing it started keeps running; the owner lock is free,
    so the waiter's recovery publishes 1. A live owner's result is never touched."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    result = REPO / "scripts/overnight/review_result.py"
    pids = tmp_path / "pids"
    cmd = f"sleep 60 & echo $$ $! > {pids}; wait"
    sup = subprocess.Popen([sys.executable, str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log),
                            str(prompt), "--no-deadline", cmd], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, start_new_session=True)
    live = []
    try:
        t = time.monotonic()
        while time.monotonic() - t < 10 and len(live) < 2:
            live = [int(x) for x in pids.read_text().split()] if pids.exists() else []
            time.sleep(0.05)
        assert len(live) == 2
        r = subprocess.run([sys.executable, str(result), "recover", str(log)], capture_output=True, text=True,
                           timeout=30)
        assert r.returncode == 0 and not pathlib.Path(str(log) + ".done").exists(), r   # alive: untouched
        os.kill(sup.pid, signal.SIGKILL)
        sup.wait()
        t = time.monotonic()
        while any(os.path.exists(f"/proc/{p}") for p in live) and time.monotonic() - t < 5:
            time.sleep(0.05)
        assert not any(os.path.exists(f"/proc/{p}") for p in live), "the attempt outlived its supervisor"
        r = subprocess.run([sys.executable, str(result), "recover", str(log)], capture_output=True, text=True,
                           timeout=30)
        assert r.returncode == 0 and pathlib.Path(str(log) + ".done").read_text().strip() == "1", r
    finally:
        if sup.poll() is None:
            os.kill(sup.pid, signal.SIGKILL)
            sup.wait()
        for p in live:
            if os.path.exists(f"/proc/{p}"):
                os.kill(p, signal.SIGKILL)


def test_recovery_never_takes_a_claim_in_progress(tmp_path):
    """A claimant has opened LOG.owner but not yet locked it, and the waiter recovers then: recovery acts only
    once LOG exists (a claim creates it only after holding the lock), so it never holds the lock a claim is
    reaching for; the claim succeeds and nothing is published for it."""
    import sys
    log = tmp_path / "r.out"
    pathlib.Path(str(log) + ".owner").write_text("")
    rr_path = REPO / "scripts/overnight/review_result.py"
    claimer = tmp_path / "claim.py"
    claimer.write_text("import importlib.util, sys\n"
                       f"spec = importlib.util.spec_from_file_location('rr', {str(rr_path)!r})\n"
                       "rr = importlib.util.module_from_spec(spec); spec.loader.exec_module(rr)\n"
                       f"sys.exit(rr.claim({str(log)!r}))\n")
    during = tmp_path / "claim-during-recovery"
    recoverer = tmp_path / "recover.py"
    # The claim runs at the worst moment: while recovery holds the owner lock, if it ever takes it.
    recoverer.write_text("import importlib.util, subprocess, sys\n"
                         f"spec = importlib.util.spec_from_file_location('rr', {str(rr_path)!r})\n"
                         "rr = importlib.util.module_from_spec(spec); spec.loader.exec_module(rr)\n"
                         "real = rr.fcntl.flock\n"
                         "def flock(fd, op):\n"
                         "    real(fd, op)\n"
                         f"    rc = subprocess.run([sys.executable, {str(claimer)!r}], timeout=30).returncode\n"
                         f"    open({str(during)!r}, 'w').write(str(rc))\n"
                         "rr.fcntl.flock = flock\n"
                         f"sys.exit(rr.recover({str(log)!r}))\n")
    r = subprocess.run([sys.executable, str(recoverer)], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0 and not pathlib.Path(str(log) + ".done").exists(), r
    assert not during.exists() or during.read_text() == "0", "recovery took the lock from a claim in progress"
    if not during.exists():
        assert subprocess.run([sys.executable, str(claimer)], timeout=30).returncode == 0 and log.exists()


def test_a_writer_that_loses_the_room_to_another_never_blocks(tmp_path):
    """Two writers share a full pipe: poll reports room, the other writer takes it, and this one's write
    would block. Writes go through a private nonblocking descriptor, so the loop only waits again, until the
    deadline; the inherited descriptor's flags are left alone."""
    import sys
    rd, wr = _full_pipe()
    script = _rl_script(tmp_path, "import select\n"
                        "fd = int(sys.argv[1])\n"
                        "class Always:\n"
                        "    def register(self, *a): pass\n"
                        "    def poll(self, ms): return [(0, select.POLLOUT)]   # room, taken before the write\n"
                        "rl.select.poll = Always\n"
                        "began = time.monotonic()\n"
                        "ok = rl.emit(fd, b'answer\\n', rl.now_cs() + 30)\n"
                        "print(ok, round(time.monotonic() - began, 2), os.get_blocking(fd), flush=True)\n")
    try:
        r = subprocess.run([sys.executable, str(script), str(wr)], capture_output=True, text=True, timeout=30,
                           pass_fds=(wr,))
    finally:
        os.close(wr)
        os.close(rd)
    ok, took, blocking = r.stdout.split()
    assert ok == "False" and float(took) < 1.5 and blocking == "True", r


def test_a_prompt_that_is_not_the_registered_one_runs_nothing(tmp_path):
    """The job reads the prompt once and checks it against the digest the broker registered: a short or
    changed read is a failed attempt (1) and the reviewer is never started."""
    import hashlib
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("[review-kind: round] todo/x.md section 1")   # the first line only: the rest was lost
    mark = tmp_path / "ran"
    whole = hashlib.sha256(b"[review-kind: round] todo/x.md section 1\nthe rest of the scope\n").hexdigest()
    r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log),
                        str(prompt), "--prompt-sha", whole, "--no-deadline", f"touch {mark}"],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 1 and not mark.exists(), r
    assert pathlib.Path(str(log) + ".done").read_text().strip() == "1" and "digest differs" in log.read_text()
    # The registered prompt reaches the reviewer whole, trailing newline included.
    log2 = tmp_path / "s.out"
    prompt.write_text("p\n")
    r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log2),
                        str(prompt), "--prompt-sha", hashlib.sha256(b"p\n").hexdigest(), "--no-deadline",
                        f"cat /dev/fd/$REVIEW_PROMPT_FD > {mark}"], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and mark.read_text() == "p\n", r


def test_the_warden_ends_what_the_command_left_in_its_group(tmp_path):
    """The command exits and leaves a helper in its group: the warden reports the command's status, then ends
    the group, so the helper never outlives it, even with the supervisor (the lifeline) still there or gone."""
    import sys
    pidfile = tmp_path / "helper"
    life_rd, life_wr = os.pipe()
    said_rd, said_wr = os.pipe()
    os.set_inheritable(life_rd, True)
    os.set_inheritable(said_wr, True)
    helper = None
    try:
        warden = subprocess.Popen([sys.executable, str(REPO / "scripts/overnight/review_warden.py"), str(life_rd),
                                   str(said_wr), f"sleep 30 & echo $! > {pidfile}; exit 3"],
                                  close_fds=False, start_new_session=True)
        os.close(life_rd)
        os.close(said_wr)
        os.write(life_wr, b"g")                        # the gate: the start is the supervisor's own
        warden.wait(timeout=20)
        assert os.read(said_rd, 32).strip() == b"3"
        helper = int(pidfile.read_text())
        t = time.monotonic()
        while os.path.exists(f"/proc/{helper}") and time.monotonic() - t < 5:
            time.sleep(0.05)
        assert not os.path.exists(f"/proc/{helper}"), "the command's helper outlived the command"
    finally:
        os.close(life_wr)
        os.close(said_rd)
        if helper is not None and os.path.exists(f"/proc/{helper}"):
            os.kill(helper, signal.SIGKILL)


def test_a_write_that_cannot_be_nonblocking_never_holds_the_supervisor(tmp_path):
    """A regular file on a filesystem that stalls the write: it goes through a writer process, which is
    waited on only until the deadline, so the supervisor returns by then."""
    import sys
    bindir = tmp_path / "bin"
    bindir.mkdir()
    (bindir / "cat").write_text("#!/bin/sh\nexec sleep 5\n")      # a write the filesystem holds
    (bindir / "cat").chmod(0o755)
    out = tmp_path / "answer.txt"
    script = _rl_script(tmp_path, f"os.environ['PATH'] = {str(bindir)!r} + ':' + os.environ['PATH']\n"
                        f"fd = os.open({str(out)!r}, os.O_WRONLY | os.O_CREAT)\n"
                        "began = time.monotonic()\n"
                        "ok = rl.emit(fd, b'answer\\n', rl.now_cs() + 50)\n"
                        "print(ok, round(time.monotonic() - began, 2), flush=True)\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    ok, took = r.stdout.split()
    assert ok == "False" and float(took) < 1.5, r
    # A regular file that accepts the write: delivered through the same writer.
    script2 = _rl_script(tmp_path, f"fd = os.open({str(out)!r}, os.O_WRONLY | os.O_CREAT | os.O_TRUNC)\n"
                         "print(rl.emit(fd, b'answer\\n', rl.now_cs() + 500), flush=True)\n")
    r = subprocess.run([sys.executable, str(script2)], capture_output=True, text=True, timeout=30)
    assert r.stdout.strip() == "True" and out.read_text() == "answer\n", r


def test_a_terminal_that_stops_draining_never_holds_the_supervisor(tmp_path):
    """A terminal shared with another writer: poll reports room the other writer takes. The terminal is
    reopened nonblocking too, so the supervisor returns by the deadline instead of blocking in write."""
    import pty
    import sys
    master, slave = pty.openpty()
    script = _rl_script(tmp_path, "import select\n"
                        "fd = int(sys.argv[1])\n"
                        "class Always:\n"
                        "    def register(self, *a): pass\n"
                        "    def poll(self, ms): return [(0, select.POLLOUT)]\n"
                        "rl.select.poll = Always\n"
                        "began = time.monotonic()\n"
                        "ok = rl.emit(fd, b'x' * 200000, rl.now_cs() + 30)\n"
                        "print(ok, round(time.monotonic() - began, 2), flush=True)\n")
    try:
        r = subprocess.run([sys.executable, str(script), str(slave)], capture_output=True, text=True, timeout=30,
                           pass_fds=(slave,))
    finally:
        os.close(slave)
        os.close(master)
    ok, took = r.stdout.split()
    assert ok == "False" and float(took) < 1.5, r


def test_a_recovery_that_cannot_publish_writes_the_log_once(tmp_path):
    """The status cannot be created (no room for the sidecar): each retry of the recovery leaves the log as
    the first one left it, so the waiter's activity clock (the log's mtime) shows the stall."""
    import sys
    d = tmp_path / "reviews"
    d.mkdir()
    log = d / "r.out"
    log.write_text("partial\n")
    pathlib.Path(str(log) + ".owner").write_text("")
    result = REPO / "scripts/overnight/review_result.py"
    d.chmod(0o555)
    try:
        if os.access(d, os.W_OK):
            pytest.skip("this user writes a read-only directory")
        sizes = []
        for _ in range(3):
            r = subprocess.run([sys.executable, str(result), "recover", str(log)], capture_output=True, text=True,
                               timeout=30)
            assert r.returncode == 1 and not pathlib.Path(str(log) + ".done").exists(), r
            sizes.append(log.stat().st_size)
    finally:
        d.chmod(0o755)
    assert sizes[0] > len("partial\n") and sizes == [sizes[0]] * 3, sizes


def test_a_prompt_larger_than_one_argument_once_quoted_is_dispatched(tmp_path):
    """A prompt that fits one argument raw but not shell-quoted (spaces and quotes double under %q): the inner
    run gets it through the environment, so the broker registers and answers instead of failing at exec."""
    import json
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight/tests"))
    from test_review_pin import _tmp_repo
    repo, _git = _tmp_repo(tmp_path)
    fake = tmp_path / "c.js"
    fake.write_text("process.stdout.write('# Codex Adversarial Review\\n\\nHIGHEST: none\\n');\n")
    prompt = "[review-kind: round] todo/x.md section 9\n" + "' " * 50000
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"), prompt],
                       capture_output=True, text=True, timeout=60, cwd=str(repo), env=env)
    assert r.returncode == 0 and "Argument list too long" not in r.stderr, r.stderr[-2000:]
    log = pathlib.Path(json.loads(r.stdout.strip().splitlines()[-1])["logFile"])
    t = time.monotonic()
    while not pathlib.Path(f"{log}.done").exists() and time.monotonic() - t < 60:
        time.sleep(0.1)
    assert pathlib.Path(f"{log}.done").exists()


def test_a_recovery_cut_short_after_its_note_completes_the_same_note(tmp_path):
    """A recovery that ended after recording where its note goes and writing part of it: the next one writes
    the same bytes at the same place, so the log holds one note and the status is 1."""
    import importlib.util
    import sys
    spec = importlib.util.spec_from_file_location("rr", REPO / "scripts/overnight/review_result.py")
    rr = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(rr)
    log = tmp_path / "r.out"
    base = b"partial\n"
    note = (b"review_result: the result's owner ended without publishing it; recorded as 1\n"
            b"Turn completed (rc=1)\n")
    log.write_bytes(base + note[:20])
    pathlib.Path(str(log) + ".owner").write_text(f"note-at {len(base)}\n")
    r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/review_result.py"), "recover", str(log)],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and pathlib.Path(str(log) + ".done").read_text().strip() == "1", r
    assert log.read_bytes() == base + note and getattr(rr, "NOTE", note) == note


def test_a_prompt_replaced_by_a_fifo_fails_without_waiting(tmp_path):
    """The registered prompt path replaced by a FIFO no one writes: the job never waits on it (it would hold
    the owner lock for ever); the attempt fails as 1 and the reviewer is never started."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    os.mkfifo(prompt)
    mark = tmp_path / "ran"
    r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/review_runtime_limit.py"), "--job", str(log),
                        str(prompt), "--no-deadline", f"touch {mark}"], capture_output=True, text=True, timeout=20)
    assert r.returncode == 1 and not mark.exists(), r
    assert pathlib.Path(str(log) + ".done").read_text().strip() == "1"
    assert "not a regular file" in log.read_text()


def test_an_answer_to_a_pty_master_reaches_its_terminal(tmp_path):
    """Reopening a PTY master through /proc opens the multiplexer and a new master; the answer must reach the
    terminal the caller holds, so a master goes through the writer process."""
    import pty
    import select
    import sys
    master, slave = pty.openpty()
    script = _rl_script(tmp_path, "fd = int(sys.argv[1])\n"
                        "print(rl.emit(fd, b'answer\\n', rl.now_cs() + 500), flush=True)\n")
    try:
        r = subprocess.run([sys.executable, str(script), str(master)], capture_output=True, text=True, timeout=30,
                           pass_fds=(master,))
        assert r.stdout.strip() == "True", r
        got = b""
        while select.select([slave], [], [], 2)[0]:
            got += os.read(slave, 1024)
            if b"answer" in got:
                break
        assert b"answer" in got, got
    finally:
        os.close(slave)
        os.close(master)


def test_a_cut_short_offset_record_never_moves_the_note_into_the_log(tmp_path):
    """The owner record holds a digit prefix with no newline (a write that stopped part way): it is not
    trusted, so the note goes at the end of the log and the transcript before it is unchanged."""
    import sys
    log = tmp_path / "r.out"
    body = b"x" * 12345
    log.write_bytes(body)
    pathlib.Path(str(log) + ".owner").write_bytes(b"note-at 1")
    r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/review_result.py"), "recover", str(log)],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, r
    data = log.read_bytes()
    assert data[:len(body)] == body and b"recorded as 1" in data[len(body):], data[:40]


def test_a_writer_past_the_deadline_is_ended_and_delivers_nothing_late(tmp_path):
    """A terminal that stopped reading: the answer is not delivered by the deadline, and the writer is ended
    then, so draining the terminal afterwards finds nothing and no writer is left."""
    import pty
    import select
    import sys
    import termios
    import tty
    master, slave = pty.openpty()
    tty.setraw(slave)
    fill = b"f" * 4096
    os.set_blocking(master, False)
    # The pty moves what it holds on to the line discipline asynchronously, freeing room again: fill it until
    # a pause frees nothing, so the buffer is full the way one whose reader stopped stays full.
    for _ in range(20):
        wrote = 0
        for chunk in (fill, b"f"):
            try:
                while True:
                    wrote += os.write(master, chunk)
            except BlockingIOError:
                pass                            # no room for this size: try the smaller one, then pause
        if not wrote:
            break
        time.sleep(0.05)
    os.set_blocking(master, True)
    script = _rl_script(tmp_path, "fd = int(sys.argv[1])\n"
                        "print(rl.emit(fd, b'LATEANSWER', rl.now_cs() + 20), flush=True)\n")
    try:
        r = subprocess.run([sys.executable, str(script), str(master)], capture_output=True, text=True, timeout=30,
                           pass_fds=(master,))
        assert r.stdout.strip() == "False", r
        time.sleep(0.3)
        got = b""
        while select.select([slave], [], [], 0.5)[0]:
            chunk = os.read(slave, 1 << 16)
            if not chunk:
                break
            got += chunk
        assert b"LATEANSWER" not in got
        termios.tcflush(slave, termios.TCIFLUSH)
    finally:
        os.close(slave)
        os.close(master)


def test_a_cancelled_publication_waits_a_second_from_the_signal(tmp_path):
    """The grace after a cancellation counts from the signal, not from when the publication wait sees it: a
    grace spent in teardown leaves a stalled publication no further second."""
    import sys
    here = tmp_path / "here"
    here.mkdir()
    (here / "review_result.py").write_text("import time\ntime.sleep(5)\n")
    script = _rl_script(tmp_path, "rl.HERE = sys.argv[3]\n"
                        "c = rl.Cancel()\n"
                        "c.sig, c.at = 143, rl.now_cs() - 100\n"
                        "r = rl.Broker(sys.argv[1], sys.argv[2])\n"
                        "began = time.monotonic()\n"
                        "rl._publish(r, 1, rl.now_cs() + 1000, c)\n"
                        "print(round(time.monotonic() - began, 2), flush=True)\n")
    r = subprocess.run([sys.executable, str(script), str(tmp_path / "r.out"), str(tmp_path / "r.prompt"),
                        str(here)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and float(r.stdout.split()[-1]) < 0.5, r


def test_a_job_that_cannot_supervise_publishes_its_failure(tmp_path):
    """The job claims before its setup checks: a host refusing the subreaper (prctl) still gets the result
    published as 1, with the reason in the log, and the review is never started."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p\n")
    mark = tmp_path / "ran"
    script = _rl_script(tmp_path, "rl._setup = lambda: 'cannot supervise the attempt (test)'\n"
                        "sys.argv = [sys.argv[0]] + sys.argv[1:]\n"
                        "sys.exit(rl.main(sys.argv[1:]))\n")
    r = subprocess.run([sys.executable, str(script), "--job", str(log), str(prompt), "--no-deadline",
                        f"touch {mark}"], capture_output=True, text=True, timeout=30)
    assert r.returncode == 1 and not mark.exists(), r
    assert pathlib.Path(str(log) + ".done").read_text().strip() == "1"
    assert "cannot supervise" in log.read_text()


def test_a_prompt_at_the_argument_limit_reaches_the_reviewer_exactly(tmp_path):
    """The longest prompt a reviewer can take as one argument (131071 bytes and its NUL) passes every
    hand-off: no exec string or environment string on the way carries it, and the reviewer gets its bytes."""
    import json
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight/tests"))
    from test_review_pin import _tmp_repo
    repo, _git = _tmp_repo(tmp_path)
    got = tmp_path / "got"
    fake = tmp_path / "c.js"
    fake.write_text("require('fs').writeFileSync(%r, process.argv[process.argv.length - 1]);\n"
                    "process.stdout.write('# Codex Adversarial Review\\n\\nHIGHEST: none\\n');\n" % str(got))
    # A kind the broker runs the reviewer for directly, so the prompt is the reviewer's whole argument (a
    # pass of the pin is given its lenses too, by the dispatcher both routes share).
    head = "[review-kind: design] todo/x.md section 9\n"
    prompt = head + "y" * (131071 - len(head))
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"), prompt],
                       capture_output=True, text=True, timeout=60, cwd=str(repo), env=env)
    assert r.returncode == 0, r.stderr[-2000:]
    log = pathlib.Path(json.loads(r.stdout.strip().splitlines()[-1])["logFile"])
    t = time.monotonic()
    while not pathlib.Path(f"{log}.done").exists() and time.monotonic() - t < 60:
        time.sleep(0.1)
    assert got.exists() and got.read_text() == prompt, log.read_text()[-2000:]


def _broker_repo(tmp_path):
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight/tests"))
    from test_review_pin import _tmp_repo
    return _tmp_repo(tmp_path)[0]


def test_a_stall_creating_the_prompt_is_held_to_the_deadline(tmp_path):
    """The supervisor starts before the broker touches the review directory: a mkdir that stalls is ended by
    CODEX_REVIEW_MAX_SECS, and the caller gets 124 back within its limit."""
    repo = _broker_repo(tmp_path)
    bindir = tmp_path / "bin"
    bindir.mkdir()
    (bindir / "mkdir").write_text("#!/bin/sh\nexec sleep 5\n")
    (bindir / "mkdir").chmod(0o755)
    (tmp_path / "c.js").write_text("\n")
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "CODEX_COMPANION_PATH": str(tmp_path / "c.js"),
           "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD", "CODEX_REVIEW_MAX_SECS": "1"}
    began = time.monotonic()
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                        "[review-kind: design] todo/x.md section 9\nReview it."],
                       capture_output=True, text=True, timeout=30, cwd=str(repo), env=env)
    assert time.monotonic() - began < 1 + 1.5 and r.returncode in (2, 124), (r.returncode, r.stderr[-1500:])


def test_a_broker_refused_at_startup_leaves_no_prompt(tmp_path):
    """The supervisor starts after the deadline has passed: it refuses with 124, and nothing was written to
    the review directory first, so no prompt file is left behind."""
    repo = _broker_repo(tmp_path)
    bindir = tmp_path / "bin"
    bindir.mkdir()
    real = subprocess.run(["sh", "-c", "command -v python3"], capture_output=True, text=True).stdout.strip()
    (bindir / "python3").write_text('#!/bin/sh\ncase " $* " in *" --broker "*) sleep 1.6;; esac\n'
                                    f'exec {real} "$@"\n')
    (bindir / "python3").chmod(0o755)
    (tmp_path / "c.js").write_text("\n")
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "CODEX_COMPANION_PATH": str(tmp_path / "c.js"),
           "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD", "CODEX_REVIEW_MAX_SECS": "1"}
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                        "[review-kind: design] todo/x.md section 9\nReview it."],
                       capture_output=True, text=True, timeout=30, cwd=str(repo), env=env)
    assert r.returncode == 124, (r.returncode, r.stderr[-1500:])
    reviews = repo / ".claude/overnight/reviews"
    assert not (reviews.exists() and list(reviews.glob(".prompt.*")))


def test_trailing_newlines_reach_the_reviewer(tmp_path):
    """The prompt's bytes reach the reviewer as they were registered, trailing newlines included: both reads
    on the way (the broker's and the job's) keep them."""
    import json
    repo = _broker_repo(tmp_path)
    got = tmp_path / "got"
    fake = tmp_path / "c.js"
    fake.write_text("require('fs').writeFileSync(%r, process.argv[process.argv.length - 1]);\n"
                    "process.stdout.write('# Codex Adversarial Review\\n\\nHIGHEST: none\\n');\n" % str(got))
    prompt = "[review-kind: design] todo/x.md section 9\nReview it.\n\n"
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"), prompt],
                       capture_output=True, text=True, timeout=60, cwd=str(repo), env=env)
    assert r.returncode == 0, r.stderr[-2000:]
    log = pathlib.Path(json.loads(r.stdout.strip().splitlines()[-1])["logFile"])
    t = time.monotonic()
    while not pathlib.Path(f"{log}.done").exists() and time.monotonic() - t < 60:
        time.sleep(0.1)
    assert got.read_bytes() == prompt.encode(), got.read_bytes()[-40:]


def test_a_malformed_dispatch_with_a_full_stderr_returns_by_its_deadline(tmp_path):
    """Nothing runs before the supervisor: a malformed prompt whose diagnostic meets a full stderr pipe (its
    reader still open) is ended by CODEX_REVIEW_MAX_SECS, never left blocked on the write."""
    repo = _broker_repo(tmp_path)
    rd, wr = os.pipe()
    os.set_blocking(wr, False)
    try:
        while True:
            os.write(wr, b"x" * 65536)
    except BlockingIOError:
        pass
    os.set_blocking(wr, True)
    env = {**os.environ, "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD", "CODEX_REVIEW_MAX_SECS": "1"}
    began = time.monotonic()
    proc = subprocess.Popen(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                             "not a review prompt"], stdout=subprocess.DEVNULL, stderr=wr, cwd=str(repo),
                            env=env, start_new_session=True)
    try:
        proc.wait(timeout=1 + 1.5)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, 9)
        proc.wait()
        raise AssertionError("the dispatch was still blocked on its diagnostic past its deadline")
    finally:
        os.close(wr)
        os.close(rd)
    assert time.monotonic() - began < 1 + 1.5


def test_an_answer_past_its_deadline_is_never_delivered():
    """The broker's answer is written only before its deadline: past it, a writable pipe still gets nothing
    and the delivery reports failure (a diagnostic keeps its one late try)."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    rd, wr = os.pipe()
    try:
        assert rl.emit(wr, b"answer\n", rl.now_cs() - 100, late=False) is False
        os.set_blocking(rd, False)
        try:
            got = os.read(rd, 64)
        except BlockingIOError:
            got = b""
        assert got == b"", got
        assert rl.emit(wr, b"late diagnostic\n", rl.now_cs() - 100) is True
    finally:
        os.close(rd)
        os.close(wr)


def test_a_replaced_prompt_of_another_size_is_refused_before_it_is_read(tmp_path):
    """The job reads no more than the registered prompt: a replacement of another size (here a sparse file
    of a gibibyte) is refused from its size, and growth past the registered length is never held."""
    import sys
    import hashlib
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    text = b"[review-kind: design] todo/x.md section 9\nReview it.\n"
    digest = hashlib.sha256(text).hexdigest()
    p = tmp_path / "prompt"
    with open(p, "wb") as f:
        f.truncate(1 << 30)
    began = time.monotonic()
    got, why = rl._read_prompt(str(p), digest, len(text))
    assert got is None and "size differs" in why, why
    assert time.monotonic() - began < 1
    p.write_bytes(text)
    got, why = rl._read_prompt(str(p), digest, len(text))
    assert got is not None, why


def _stub_reader(monkeypatch, tmp_path, body):
    """The reader program replaced by a shell stub (its arguments: the script, --read-prompt, PROMPT, DIGEST,
    LENGTH, MEMFD, ANSWER_FD, so the answer descriptor is $7)."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    stub = tmp_path / "reader"
    stub.write_text("#!/bin/bash\n" + body + "\n")
    stub.chmod(0o755)
    monkeypatch.setattr(rl.sys, "executable", str(stub))
    return rl


@pytest.mark.parametrize("body", ["exec sleep 30", "printf '\\0' >&$7; exec sleep 30"])
def test_a_prompt_read_that_stalls_is_ended_by_the_deadline(monkeypatch, tmp_path, body):
    """The owner never reads the prompt itself: a reader held by its storage (one that never answers, or one
    that answered and never exits) is ended at the deadline, so the owner still publishes on time."""
    import types
    rl = _stub_reader(monkeypatch, tmp_path, body)
    began = time.monotonic()
    fd, failed = rl._prompt_under_deadline(str(tmp_path / "prompt"), "0" * 64, 1, rl.now_cs() + 50,
                                           types.SimpleNamespace(sig=0, at=0))
    assert time.monotonic() - began < 0.5 + 1
    if body.startswith("exec"):
        assert fd is None and failed[0] == 124, failed
    else:
        assert fd is not None and failed is None
        os.close(fd)


def test_a_prompt_reader_whose_start_is_held_is_given_up_on_by_the_deadline(monkeypatch, tmp_path):
    """The reader's start is held past the deadline: the owner records 124 by then, and the reader that
    starts afterwards is ended."""
    import types
    rl = _stub_reader(monkeypatch, tmp_path, f": > {tmp_path}/ran; exec sleep 30")
    real = os.posix_spawn

    def held(*a, **k):
        time.sleep(1)
        return real(*a, **k)
    monkeypatch.setattr(os, "posix_spawn", held)
    began = time.monotonic()
    fd, failed = rl._prompt_under_deadline(str(tmp_path / "prompt"), "0" * 64, 1, rl.now_cs() + 40,
                                           types.SimpleNamespace(sig=0, at=0))
    assert fd is None and failed[0] == 124 and time.monotonic() - began < 0.4 + 0.5, failed


def tmp_path_prompt():
    import tempfile
    return pathlib.Path(tempfile.mkdtemp()) / "prompt"


def test_a_checked_prompt_reaches_the_attempt_through_its_reader():
    """The reader child checks the prompt and hands it over whole: the attempt's descriptor reads it back."""
    import sys
    import types
    import hashlib
    import tempfile
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    p = pathlib.Path(tempfile.mkdtemp()) / "prompt"
    text = b"[review-kind: design] todo/x.md section 9\nReview it.\n\n"
    p.write_bytes(text)
    fd, failed = rl._prompt_under_deadline(str(p), hashlib.sha256(text).hexdigest(), len(text), rl.now_cs() + 500,
                                           types.SimpleNamespace(sig=0, at=0))
    assert failed is None, failed
    try:
        assert os.read(fd, 1 << 16) == text
    finally:
        os.close(fd)


def test_a_held_prompt_reader_never_keeps_a_dead_owners_lock(tmp_path):
    """The owner claims its result, its prompt reader is held in I/O, and the owner is killed: the lock is
    free at once (the reader closed its copies), so recovery can publish while the reader is still held."""
    import fcntl
    import signal
    log = tmp_path / "r.out"
    code = textwrap.dedent(f"""
        import sys, time, types
        sys.path.insert(0, {str(REPO / "scripts/overnight")!r})
        import review_runtime_limit as rl
        assert rl._result.claim({str(log)!r}) == 0
        rl._read_prompt = lambda *a, **k: (time.sleep(30), (None, "x"))[1]
        rl._prompt_under_deadline("p", "0" * 64, 1, rl.now_cs() + 3000, types.SimpleNamespace(sig=0, at=0))
    """)
    owner = subprocess.Popen([sys.executable, "-c", code], start_new_session=True)
    try:
        deadline = time.monotonic() + 10
        while not log.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        time.sleep(0.5)                                # the reader has forked and is held
        os.kill(owner.pid, signal.SIGKILL)
        owner.wait()
        fd = os.open(str(log) + ".owner", os.O_RDWR)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)  # raises BlockingIOError while the reader holds it
        finally:
            os.close(fd)
    finally:
        try:
            os.killpg(owner.pid, signal.SIGKILL)       # the held reader, in the owner's group
        except ProcessLookupError:
            pass


def _held_spawn(monkeypatch, match):
    """os.posix_spawnp held for a second before it forks, for the one program `match` names."""
    real = os.posix_spawnp

    def spawnp(path, argv, *a, **k):
        if match(argv):
            time.sleep(1)
        return real(path, argv, *a, **k)
    monkeypatch.setattr(os, "posix_spawnp", spawnp)


def test_a_warden_start_held_past_the_deadline_returns_124_and_runs_nothing(monkeypatch, tmp_path):
    """The attempt's start stalls: the supervisor answers 124 by its deadline, and the warden that starts
    afterwards finds its gate closed and never runs the command."""
    import types
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    marker = tmp_path / "ran"
    _held_spawn(monkeypatch, lambda argv: len(argv) > 1 and argv[1] == rl.WARDEN)
    began = time.monotonic()
    rc = rl._attempt(f": > {marker}", rl.now_cs() + 40, None, types.SimpleNamespace(sig=0, at=0))
    assert rc == 124 and time.monotonic() - began < 0.4 + 0.5, rc
    time.sleep(2)
    assert not marker.exists(), "the warden ran the command after its start was given up on"


def test_a_writer_start_held_past_the_deadline_delivers_nothing(monkeypatch, tmp_path):
    """The answer's writer process starts late: the write is reported undelivered by its deadline, and the
    writer that starts afterwards has no input, so the destination never receives a late answer."""
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    out = tmp_path / "out"
    _held_spawn(monkeypatch, lambda argv: argv[:1] == ["cat"])
    fd = os.open(out, os.O_WRONLY | os.O_CREAT, 0o644)
    try:
        began = time.monotonic()
        assert rl._emit_through_writer(fd, b"late answer\n", rl.now_cs() + 30, None, late=False) is False
        assert time.monotonic() - began < 0.3 + 0.5
    finally:
        os.close(fd)
    time.sleep(2)
    assert out.read_bytes() == b""


def test_a_transcript_replaced_by_a_fifo_never_holds_the_publication(tmp_path):
    """After the claim the log is replaced by a FIFO with no reader, and a FIFO sits at the old shared
    temporary status name: the publication refuses the log at once rather than blocking in its open, and its
    status file is still written through a name of its own."""
    log = tmp_path / "r.out"
    log.write_text("")
    os.mkfifo(str(log) + ".done.tmp")
    tool = REPO / "scripts/overnight/review_result.py"
    os.unlink(log)
    os.mkfifo(log)
    r = subprocess.run([sys.executable, str(tool), "publish", str(log), "0"], capture_output=True, text=True,
                       timeout=20)
    assert r.returncode == 1 and "could not be published" in r.stderr, r
    os.unlink(log)
    log.write_text("")
    r = subprocess.run([sys.executable, str(tool), "publish", str(log), "0"], capture_output=True, text=True,
                       timeout=20)
    assert r.returncode == 0 and pathlib.Path(str(log) + ".done").read_text() == "0\n", r
    assert not [p for p in tmp_path.iterdir() if p.name.endswith(".tmp") and p.name != "r.out.done.tmp"]


def test_the_direct_dispatcher_refuses_to_publish_into_a_directory(tmp_path):
    """A directory has taken the status path while the review ran: the dispatcher reports it could not
    publish (75) and leaves nothing inside it, rather than exiting 0 with no readable status."""
    repo = _repo(tmp_path / "r")
    fake = tmp_path / "companion.js"
    fake.write_text("const fs = require('fs'); const d = '.claude/overnight/reviews';\n"
                    "for (const f of fs.readdirSync(d)) if (f.endsWith('-direct.out')) fs.mkdirSync(d + '/' + f + '.done');\n"
                    "process.stdout.write('Verdict: approve\\nHIGHEST: none\\n');\n")
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    r = _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], capture_output=True,
                       text=True, timeout=60, cwd=repo, env=env)
    dirs = [p for p in (repo / ".claude/overnight/reviews").iterdir() if p.name.endswith(".done")]
    assert r.returncode == 75 and dirs and all(p.is_dir() and not list(p.iterdir()) for p in dirs), (r, dirs)


def test_a_teardown_walk_stops_at_its_cutoff(monkeypatch):
    """A walk over a crowded /proc that has passed its cutoff stops there (WalkCut) instead of finishing."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    monkeypatch.setattr(rl.os, "listdir", lambda p: [str(n) for n in range(100000)])
    began = time.monotonic()
    with pytest.raises(rl.WalkCut):
        rl.signal_all(0, cutoff=rl.now_cs() - 1)
    assert time.monotonic() - began < 0.5


def test_a_job_log_replaced_by_a_fifo_never_holds_its_owner(tmp_path):
    """Between the claim and the command's start the log is replaced by a FIFO with no reader, with no
    deadline set: the job refuses it at once (the command never opens the path), runs nothing and
    publishes 1."""
    import sys
    log, prompt = tmp_path / "r.out", tmp_path / "r.prompt"
    prompt.write_text("p")
    mark = tmp_path / "ran"
    script = _rl_script(tmp_path, "orig = rl._attempt_into\n"
                        "def into(log_, *a):\n"
                        f"    os.unlink({str(log)!r}); os.mkfifo({str(log)!r})\n"
                        "    return orig(log_, *a)\n"
                        "rl._attempt_into = into\n"
                        f"sys.exit(rl.main(['--job', {str(log)!r}, {str(prompt)!r}, '--no-deadline', "
                        f"'touch {mark}']))\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 1 and "log could not be opened" in r.stderr and not mark.exists(), r


def test_recovery_never_replaces_a_status_it_could_not_read(tmp_path, monkeypatch):
    """A published status reads as EIO: recovery reports the error and leaves the status and transcript as
    they are, rather than replacing a possible success with 1."""
    import errno
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_result as rr
    log = tmp_path / "r.out"
    log.write_text("review\n")
    done = pathlib.Path(str(log) + ".done")
    done.write_text("0\n")
    (tmp_path / "r.out.owner").write_text("")
    real = rr.os.read

    def eio(fd, n):
        if os.readlink(f"/proc/self/fd/{fd}") == str(done):
            raise OSError(errno.EIO, "Input/output error")
        return real(fd, n)
    monkeypatch.setattr(rr.os, "read", eio)
    assert rr.recover(str(log)) == 1
    monkeypatch.setattr(rr.os, "read", real)
    assert done.read_text() == "0\n" and log.read_text() == "review\n"


def test_a_term_walk_that_runs_into_the_kill_time_goes_straight_to_teardown(tmp_path):
    """The TERM walk over a crowded /proc is still running at the KILL time: it stops there and the attempt
    is torn down and answered by its deadline, the walk never holding it past that."""
    import sys
    script = _rl_script(tmp_path, "real = rl.signal_all\n"
                        "def slow(sig, sent=None, cutoff=None):\n"
                        "    if sig == signal.SIGTERM:\n"
                        "        while cutoff is None or rl.now_cs() < cutoff:\n"
                        "            time.sleep(0.01)\n"
                        "            if cutoff is None and time.monotonic() > began + 10:\n"
                        "                break\n"
                        "        raise rl.WalkCut(0, 0)\n"
                        "    return real(sig, sent, cutoff)\n"
                        "rl.signal_all = slow\n"
                        "began = time.monotonic()\n"
                        "rc = rl._attempt('exec sleep 30', rl.now_cs() + 200, None, rl.Cancel())\n"
                        "print(rc, round(time.monotonic() - began, 2))\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=60)
    rc, took = r.stdout.split()
    assert rc == "124" and float(took) < 2 + 0.5, r


def test_every_status_reader_parses_the_same_bytes_the_same_way(tmp_path):
    """One parser: bytes the recovery would replace (an extra newline) are credited by no reader, and a
    clean status is read alike by the gate and the recovery."""
    import sys
    sys.path.insert(0, str(REPO / "scripts"))
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_pin
    import review_result as rr
    done = tmp_path / "r.out.done"
    for data, want in ((b"0\n\n", None), (b" 0\n", None), (b"0\n", "0"), (b"124", "124")):
        done.write_bytes(data)
        assert review_pin.published_status(str(done)) == want == rr.read_status(str(tmp_path / "r.out"))[0], data


def test_a_status_read_error_is_its_own_answer_from_the_status_tool(tmp_path, monkeypatch):
    """The status tool answers 3 for a status it could not read, distinct from 1 (none, or damaged)."""
    import errno
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_result as rr
    log = tmp_path / "r.out"
    pathlib.Path(str(log) + ".done").write_text("0\n")
    monkeypatch.setattr(rr, "read_status_file", lambda p: (None, OSError(errno.EIO, "Input/output error")))
    assert rr.main(["status", str(log)]) == 3
    monkeypatch.undo()
    assert rr.main(["status", str(tmp_path / "none.out")]) == 1


def test_verdict_reads_refuse_a_transcript_replaced_by_a_fifo(tmp_path):
    """--highest and --verdicts read the transcript only as a regular file: a FIFO with no writer at the
    path is refused at once."""
    import sys
    fifo = tmp_path / "t.out"
    os.mkfifo(fifo)
    for args in (["--highest"], ["--verdicts", "round"]):
        r = subprocess.run([sys.executable, str(REPO / "scripts/review_pin.py"), *args, "--transcript", str(fifo)],
                           capture_output=True, text=True, timeout=20, cwd=REPO)
        assert r.returncode != 0, (args, r)


def test_the_direct_dispatcher_never_reopens_its_transcript(tmp_path):
    """The review ends, then its transcript path is replaced by a FIFO with no reader: the dispatcher checks,
    appends and publishes through the descriptor it opened, so it finishes and publishes its status."""
    repo = _repo(tmp_path / "r")
    fake = tmp_path / "companion.js"
    fake.write_text("const fs = require('fs'); const cp = require('child_process');\n"
                    "process.stdout.write('Verdict: approve\\nHIGHEST: none\\n', () => {\n"
                    "  setTimeout(() => { const d = '.claude/overnight/reviews';\n"
                    "    for (const f of fs.readdirSync(d)) if (f.endsWith('-direct.out')) {\n"
                    "      fs.unlinkSync(d + '/' + f); cp.execFileSync('mkfifo', [d + '/' + f]); } }, 200); });\n")
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    r = _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], capture_output=True,
                       text=True, timeout=60, cwd=repo, env=env)
    dones = [p for p in (repo / ".claude/overnight/reviews").iterdir() if p.name.endswith("-direct.out.done")]
    assert dones and dones[0].read_text().strip().isdigit(), (r, dones)


def test_a_fallback_launch_not_confirmed_by_the_deadline_publishes_a_failure(monkeypatch):
    """The fallback job's start is still held at the deadline: the broker records the failure through the
    exclusive claim (a job that started and claimed first keeps its own result) and still answers."""
    import sys
    import types
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    monkeypatch.setattr(rl, "_start", lambda *a, **k: (False, None))
    assert rl._launch("true", "unused.out", rl.now_cs() + 10) is False
    steps = []
    monkeypatch.setattr(rl, "_result_step", lambda args, until, cancel=None: steps.append(args) or 0)
    monkeypatch.setattr(rl, "_deliver", lambda b: True)
    broker = types.SimpleNamespace(read=lambda: None, step="answered", response="{}", job="true",
                                   log="/x/r.out", prompt="/x/r.prompt")
    assert rl.finish_broker(broker, 0, False, False, rl.now_cs() + 10) == 0
    assert steps == [["publish", "/x/r.out", "1", "--prompt", "/x/r.prompt", "--claim"]], steps


def test_the_direct_dispatcher_holds_its_transcript_from_its_creation(tmp_path):
    """The transcript path is replaced by a FIFO with no reader while the candidate is identified, after the
    transcript was created and before the reviewer starts: the dispatcher never opens the path again, so it
    finishes and publishes its status."""
    import shutil
    repo = _repo(tmp_path / "r")
    bindir = tmp_path / "bin"
    bindir.mkdir()
    real = shutil.which("python3")
    (bindir / "python3").write_text(
        "#!/bin/bash\n"
        "case \" $* \" in *review_candidate.py*)\n"
        "  for f in .claude/overnight/reviews/*-direct.out; do\n"
        "    if [ -f \"$f\" ] && [ ! -p \"$f\" ]; then rm -f \"$f\"; mkfifo \"$f\"; fi; done;;\n"
        f"esac\nexec {real} \"$@\"\n")
    (bindir / "python3").chmod(0o755)
    fake = tmp_path / "companion.js"
    fake.write_text("process.stdout.write('Verdict: approve\\nHIGHEST: none\\n');\n")
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD",
           "PATH": f"{bindir}:{os.environ['PATH']}"}
    r = _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], capture_output=True,
                       text=True, timeout=60, cwd=repo, env=env)
    reviews = repo / ".claude/overnight/reviews"
    fifos = [p for p in reviews.iterdir() if p.name.endswith("-direct.out") and p.is_fifo()]
    dones = [p for p in reviews.iterdir() if p.name.endswith("-direct.out.done")]
    assert fifos and dones and dones[0].read_text().strip().isdigit(), (r, fifos, dones)


def test_a_wide_member_never_carries_the_walk_past_its_cutoff(monkeypatch):
    """One member with a hundred children, each pidfd open charged a centisecond: the walk stops within a
    centisecond or two of its cutoff, and every descriptor it held is closed."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    me = os.getpid()
    clock = [0]
    held = set()
    children = [str(100000 + i) for i in range(100)]
    monkeypatch.setattr(rl, "now_cs", lambda: clock[0])
    monkeypatch.setattr(rl.os, "listdir", lambda path: list(children))
    monkeypatch.setattr(rl, "_stat", lambda pid: (b"S", me))
    monkeypatch.setattr(rl, "_exited", lambda fd: False)

    def pidfd_open(pid):
        clock[0] += 1
        fd = os.open(os.devnull, os.O_RDONLY)
        held.add(fd)
        return fd
    real_close = os.close

    def close(fd):
        held.discard(fd)
        real_close(fd)
    monkeypatch.setattr(rl.os, "pidfd_open", pidfd_open, raising=False)
    monkeypatch.setattr(rl.os, "close", close)
    try:
        rl.signal_all(15, cutoff=5)
        raise AssertionError("the walk was not cut")
    except rl.WalkCut:
        pass
    finally:
        monkeypatch.undo()
    assert clock[0] <= 6 and not held, (clock[0], held)


def test_a_fallback_start_and_its_failure_record_both_unconfirmed_fail_the_broker(monkeypatch):
    """The job's start is given half the time left, and when neither it nor the record of its failure is
    confirmed by the deadline the broker fails (its nonzero status marks the pass crashed) instead of handing
    back a job that may not exist."""
    import sys
    import types
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    seen = {}
    monkeypatch.setattr(rl, "now_cs", lambda: 1000)
    monkeypatch.setattr(rl, "_launch", lambda job, log, until, cancel=None: seen.setdefault("until", until) and False)
    monkeypatch.setattr(rl, "_result_step", lambda args, until, cancel=None: None)
    delivered = []
    monkeypatch.setattr(rl, "_deliver", lambda b: delivered.append(b) or True)
    broker = types.SimpleNamespace(read=lambda: None, step="answered", response="{}", job="true",
                                   log="/x/r.out", prompt="/x/r.prompt")
    assert rl.finish_broker(broker, 0, False, False, 1200) == 1
    assert seen["until"] == 1100 and not delivered, (seen, delivered)


def test_a_failed_failure_record_after_an_unconfirmed_start_fails_the_broker(monkeypatch):
    """The record of the failure is back but failed (exit 1, a full disk; or ended by a signal): the broker
    fails and hands back no job, exactly as when the record is not back at all."""
    import sys
    import types
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    for code in (1, -9, 137):
        monkeypatch.setattr(rl, "_launch", lambda job, log, until, cancel=None: False)
        monkeypatch.setattr(rl, "_result_step", lambda args, until, cancel=None, code=code: code)
        delivered = []
        monkeypatch.setattr(rl, "_deliver", lambda b: delivered.append(b) or True)
        broker = types.SimpleNamespace(read=lambda: None, step="answered", response="{}", job="true",
                                       log="/x/r.out", prompt="/x/r.prompt")
        assert rl.finish_broker(broker, 0, False, False, rl.now_cs() + 100) == 1 and not delivered, code


def test_a_start_pending_across_a_suspend_ends_at_its_deadline(monkeypatch):
    """The host sleeps past the deadline while a start is pending (the elapsed-time clock jumps, the
    monotonic one does not): on resume the start is given up at once, not after the old remainder."""
    import sys
    import threading
    import time
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    base = rl.now_cs()
    clock = [base]
    monkeypatch.setattr(rl, "now_cs", lambda: clock[0])
    release = threading.Event()

    def spawn():
        release.wait(5)
        return 42
    timer = threading.Timer(0.2, lambda: clock.__setitem__(0, base + 1000))
    timer.start()
    began = time.monotonic()
    try:
        started, pid = rl._start(spawn, base + 400, abandon=lambda p: None)
    finally:
        release.set()
        timer.cancel()
    assert started is False and time.monotonic() - began < 1.5, (started, pid, time.monotonic() - began)


def test_a_busy_owner_lock_with_no_log_is_never_an_acknowledged_claim(tmp_path):
    """Another process holds the owner lock and dies before creating the log: a publisher that claims first
    waits for the lock, takes it and publishes, instead of reporting success for a result nobody owns."""
    import fcntl
    import os
    import subprocess
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_result as rr
    log = tmp_path / "r.out"
    holder = subprocess.Popen([sys.executable, "-c",
                               "import fcntl, os, sys, time\n"
                               "fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o644)\n"
                               "fcntl.flock(fd, fcntl.LOCK_EX); print('held', flush=True); time.sleep(0.5)",
                               str(log) + ".owner"], stdout=subprocess.PIPE, text=True)
    try:
        assert holder.stdout.readline().strip() == "held"
        assert rr.publish(str(log), "1", claim_first=True) == 0
    finally:
        holder.wait(10)
    assert log.exists() and (tmp_path / "r.out.done").read_text() == "1\n"
    # A competing claim that did create its log is another owner's result: 4, at once. (This process keeps
    # the first claim's lock until it ends, so the second case uses a log of its own.)
    other = tmp_path / "s.out"
    other.write_text("")
    fd = os.open(str(other) + ".owner", os.O_RDWR | os.O_CREAT, 0o644)
    fcntl.flock(fd, fcntl.LOCK_EX)
    try:
        assert rr.claim(str(other)) == 4
    finally:
        os.close(fd)


def test_a_held_metadata_read_of_the_output_never_holds_the_answer(monkeypatch):
    """Classifying the broker's output descriptor waits on a stalled filesystem (fstat held): the delivery is
    reported failed at its deadline instead of holding the supervisor until storage answers."""
    import os
    import sys
    import time
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    monkeypatch.setattr(rl, "_writer", lambda fd: time.sleep(5))
    rd, wr = os.pipe()
    try:
        began = time.monotonic()
        assert rl.emit(wr, b"answer\n", rl.now_cs() + 50, late=False) is False
        assert time.monotonic() - began < 1.5, time.monotonic() - began
    finally:
        os.close(rd)
        os.close(wr)



def test_a_cancellation_during_the_handoff_read_launches_nothing(monkeypatch):
    """SIGTERM lands while the broker's handoff is read (after the attempt's cancellation snapshot): no job is
    started, the answer is not delivered, and the broker exits with the cancellation's status."""
    import sys
    import types
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    cancel = types.SimpleNamespace(sig=0, at=0)

    def read():
        cancel.sig, cancel.at = 143, rl.now_cs()
    broker = types.SimpleNamespace(read=read, step="answered", response='{"logFile": 1}', job="true",
                                   log="r.out", prompt="r.prompt", owns=True, claimed=True)
    launched, delivered, published = [], [], []
    monkeypatch.setattr(rl, "_launch", lambda *a, **k: launched.append(a) or True)
    monkeypatch.setattr(rl, "_deliver", lambda b: delivered.append(b) or True)
    monkeypatch.setattr(rl, "_publish", lambda b, status, *a, **k: published.append(status) or True)
    rc = rl.finish_broker(broker, 0, False, False, rl.now_cs() + 500, cancel)
    assert rc == 143 and launched == [] and delivered == [] and published == [143], (rc, launched, delivered,
                                                                                       published)



def test_a_walk_cut_short_on_a_crowded_host_still_ends_the_attempt(tmp_path):
    """Every /proc walk is cut at its cutoff before it signals anyone (a crowded host): the teardown's one
    signal to the warden's own group, sent before any walk, ends the command before the attempt is
    answered (the warden's own end of its group comes only when the supervisor exits)."""
    import sys
    pidfile = tmp_path / "pid"
    script = _rl_script(tmp_path, "rl.signal_all = lambda sig, sent=None, cutoff=None: "
                                  "(_ for _ in ()).throw(rl.WalkCut(0, 0))\n"
                                  f"rc = rl._attempt('echo $$ > {pidfile}; exec sleep 30', rl.now_cs() + 150, None, "
                                  "rl.Cancel())\n"
                                  # judged inside the supervisor, before it exits and its lifeline closes
                                  f"pid = int(open({str(pidfile)!r}).read())\n"
                                  "end = time.monotonic() + 1\n"
                                  "alive = True\n"
                                  "while alive and time.monotonic() < end:\n"
                                  "    try:\n"
                                  "        os.kill(pid, 0); time.sleep(0.02)\n"
                                  "    except ProcessLookupError:\n"
                                  "        alive = False\n"
                                  "print(rc, alive)\n")
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=60)
    assert r.stdout.split() == ["124", "False"], r
    pid = int(pidfile.read_text())
    end = time.monotonic() + 3
    while time.monotonic() < end:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            break
        time.sleep(0.05)
    else:
        os.kill(pid, signal.SIGKILL)
        raise AssertionError("the command outlived its teardown")



def test_a_cancellation_during_the_fallback_start_releases_nothing(tmp_path, monkeypatch):
    """SIGTERM lands inside the fallback job's spawn, before the child exists: the child is never released
    (it reads EOF and runs nothing), _launch says so, and the broker publishes the cancellation."""
    import sys
    import types
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    marker = tmp_path / "ran"
    cancel = types.SimpleNamespace(sig=0, at=0)
    real = os.posix_spawnp

    def spawnp(*a, **k):
        cancel.sig, cancel.at = 143, rl.now_cs()           # the signal arrives here, before the child exists
        return real(*a, **k)
    monkeypatch.setattr(rl.os, "posix_spawnp", spawnp)
    assert rl._launch(f"touch {marker}", str(marker), rl.now_cs() + 500, cancel) == "cancelled"
    time.sleep(1)
    assert not marker.exists(), "a cancelled start ran the job"
    monkeypatch.setattr(rl.os, "posix_spawnp", real)
    broker = types.SimpleNamespace(read=lambda: None, step="answered", response='{"logFile": 1}',
                                   job="true", log="r.out", prompt="r.prompt", owns=True, claimed=True)
    late = types.SimpleNamespace(sig=0, at=0)
    published, delivered = [], []

    def launch(job, log, until, c=None):
        late.sig, late.at = 143, rl.now_cs()               # cancelled while the job was being started
        return "cancelled"
    monkeypatch.setattr(rl, "_launch", launch)
    monkeypatch.setattr(rl, "_deliver", lambda b: delivered.append(b) or True)
    monkeypatch.setattr(rl, "_publish", lambda b, status, *a, **k: published.append(status) or True)
    rc = rl.finish_broker(broker, 0, False, False, rl.now_cs() + 500, late)
    assert rc == 143 and published == [143] and delivered == [], (rc, published, delivered)

def test_a_writer_seen_ending_only_past_the_deadline_is_not_a_delivery(tmp_path, monkeypatch):
    """The host suspends after the answer is fed to the writer, and the writer is seen ending only past the
    deadline: the delivery is a failure, never success with the answer late."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    out = os.open(tmp_path / "answer", os.O_WRONLY | os.O_CREAT, 0o644)
    real_now, skew = rl.now_cs, [0]
    monkeypatch.setattr(rl, "now_cs", lambda: real_now() + skew[0])
    real_waitpid = os.waitpid

    def waitpid(pid, flags):
        r = real_waitpid(pid, 0)                           # the writer has ended
        skew[0] = 10_000                                   # and is seen only after a long suspend
        return r
    monkeypatch.setattr(rl.os, "waitpid", waitpid)
    try:
        assert rl._emit_through_writer(out, b"answer\n", real_now() + 500, None) is False
    finally:
        os.close(out)



def test_a_fallback_job_that_ends_without_claiming_its_log_is_no_confirmed_start(tmp_path):
    """The released job cannot claim its result (no inodes, say) and exits: the start is not confirmed, so
    the broker records the failure through the exclusive claim rather than hand back a log nothing will
    publish. A job that does claim (its log appears) is confirmed."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    log = tmp_path / "r.out"
    assert rl._launch("exit 1", str(log), rl.now_cs() + 500) is False
    assert rl._launch(f"touch {log}; exec sleep 1", str(log), rl.now_cs() + 500) is True


def test_an_answer_whose_last_write_crosses_the_deadline_is_not_delivered_in_time(monkeypatch):
    """The host suspends inside the answer's last write: the pipe took it, but only after the deadline, so
    the answer is not delivered in time."""
    import sys
    sys.path.insert(0, str(REPO / "scripts/overnight"))
    import review_runtime_limit as rl
    rd, wr = os.pipe()
    real_now, skew = rl.now_cs, [0]
    monkeypatch.setattr(rl, "now_cs", lambda: real_now() + skew[0])

    def write(view):
        n = os.write(wr, view)
        skew[0] = 10_000                                   # the write returns after a long suspend
        return n
    try:
        assert rl._emit(memoryview(b"answer\n"), write, wr, real_now() + 200, None, late=False) is False
    finally:
        os.close(rd)
        os.close(wr)


def test_no_child_of_a_pass_holds_the_section_lock(tmp_path):
    """The dispatcher holds the section lock and its `.hold` twin itself; the reviewer and the output tail run
    without them, so a tail left alive after the receipt (stuck writing to the caller) never keeps a handoff
    or an import of the section out (performance pass of section 18 of the lanes-and-integration TODO)."""
    import hashlib
    repo = _repo(tmp_path / "r")
    started, release = tmp_path / "started", tmp_path / "release"
    fake = tmp_path / "companion.js"
    fake.write_text(f"require('fs').writeFileSync({json.dumps(str(started))}, 'x');\n"
                    f"const t = setInterval(() => {{ if (require('fs').existsSync({json.dumps(str(release))})) {{\n"
                    "  clearInterval(t); process.stdout.write('Verdict: approve\\nHIGHEST: none\\n'); } }, 50);\n")
    common = subprocess.run(["git", "-C", str(repo), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                            capture_output=True, text=True, check=True).stdout.strip()
    lock = pathlib.Path(common) / "review-locks" / (hashlib.sha256(f"{TODO}#1".encode()).hexdigest()[:24] + ".lock")
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    proc = subprocess.Popen(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], cwd=repo, env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
    try:
        deadline = time.time() + 60
        while not started.exists() and proc.poll() is None and time.time() < deadline:
            time.sleep(0.05)
        assert started.exists(), proc.poll()
        holders = []
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                comm = pathlib.Path(f"/proc/{pid}/comm").read_text().strip()
                fds = [os.readlink(f"/proc/{pid}/fd/{fd}") for fd in os.listdir(f"/proc/{pid}/fd")]
            except OSError:
                continue
            if comm in ("tail", "node", "python3", "env") and {str(lock), str(lock) + ".hold"} & set(fds):
                holders.append((pid, comm))
        assert holders == [], holders
    finally:
        release.write_text("x")
        try:
            proc.communicate(timeout=60)
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)


def test_a_linked_worktree_never_reviews_without_the_section_lock(tmp_path):
    """A lane's linked worktree runs a pass only while it holds the section's review lock: the handoff and the
    import hold it, and the admission (lane_bus.py review-admit) is an answer only under it. With the lock held
    the dispatcher refuses before the reviewer starts, whatever the one-pass replay says; the primary tree keeps
    its own rule (the busy check)."""
    import fcntl
    import hashlib
    repo = _repo(tmp_path / "r")
    wt = tmp_path / "w"
    subprocess.run(["git", "-C", str(repo), "worktree", "add", "-q", "--detach", str(wt)], check=True)
    ran = tmp_path / "ran"
    fake = tmp_path / "companion.js"
    fake.write_text(f"require('fs').writeFileSync({json.dumps(str(ran))}, 'x');\n"
                    "process.stdout.write('Verdict: approve\\nHIGHEST: none\\n');\n")
    common = subprocess.run(["git", "-C", str(wt), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                            capture_output=True, text=True, check=True).stdout.strip()
    lock_dir = pathlib.Path(common) / "review-locks"
    lock_dir.mkdir(parents=True, exist_ok=True)
    name = hashlib.sha256(f"{TODO}#1".encode()).hexdigest()[:24] + ".lock"
    env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_OUTAGE_OVERRIDE": "1", "REVIEW_BASE": "HEAD"}
    with open(lock_dir / name, "a") as fh:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)        # a handoff validating its chain
        r = _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], capture_output=True,
                       text=True, timeout=60, cwd=wt, env=env)
    assert r.returncode == 2 and "review lock" in r.stderr and "is held" in r.stderr, r.stderr[-1500:]
    assert not ran.exists()
    # A git-directory read that fails is never "the primary tree" or a checkout-local lock: refused, no review.
    shim = tmp_path / "git-shim"
    shim.mkdir()
    real_git = shutil.which("git")
    for failing in ("--git-common-dir", "--git-dir"):                 # each read on its own
        (shim / "git").write_text(f'#!/bin/sh\nfor a in "$@"; do [ "$a" = "{failing}" ] && exit 128; done\n'
                                  f'exec {real_git} "$@"\n')
        (shim / "git").chmod(0o755)
        r = _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], capture_output=True,
                       text=True, timeout=60, cwd=wt, env={**env, "PATH": f"{shim}:{env['PATH']}"})
        assert r.returncode == 2 and "git directories could not be read" in r.stderr, (failing, r.stderr[-1500:])
        assert not ran.exists()
    # The primary tree falls back to its busy check while a pass holds the lock, but never beside a handoff or
    # an import: they take the `.hold` twin exclusive first (lane_bus._section_review_lock), here before even
    # the section lock, which is the window between their two acquisitions.
    with open(lock_dir / (name + ".hold"), "a") as hold:
        fcntl.flock(hold.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        r = _run_group(["bash", str(REPO / "scripts/codex-dispatch.sh"), _prompt("round")], capture_output=True,
                       text=True, timeout=60, cwd=repo, env=env)
    assert r.returncode == 2 and "a handoff or an import" in r.stderr, r.stderr[-1500:]
    assert not ran.exists()
    # And the other side: a pass holds the twin shared for its whole life, so no handoff or import starts
    # beside it, even one whose section lock it never took (lane_bus refuses on the exclusive twin first).
    import importlib.util
    spec = importlib.util.spec_from_file_location("lane_bus_t", REPO / "scripts" / "lane_bus.py")
    lane_bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lane_bus)
    with open(lock_dir / (name + ".hold"), "a") as hold:
        fcntl.flock(hold.fileno(), fcntl.LOCK_SH | fcntl.LOCK_NB)      # a running pass on the busy fallback
        try:
            lane_bus._section_review_lock(repo, TODO, "1")
            raise AssertionError("an import started beside a running pass")
        except lane_bus.BusError as exc:
            assert "is running" in str(exc)
    held = lane_bus._section_review_lock(repo, TODO, "1")          # free again: taken, then released
    held.close()


def test_a_broker_registers_nothing_beside_a_handoff_or_an_import(tmp_path):
    """A broker's registration is a pass of its section (integrate-import waits for one), so it is appended under
    the section's `.hold` twin, shared: while a handoff or an import holds the twin exclusive, between reading
    main's manifest and writing it, the broker refuses and registers nothing."""
    import fcntl
    import hashlib
    repo = _broker_repo(tmp_path)
    (tmp_path / "c.js").write_text("process.stdout.write('Verdict: approve\\nHIGHEST: none\\n');\n")
    env = {**os.environ, "CODEX_COMPANION_PATH": str(tmp_path / "c.js"), "CODEX_OUTAGE_OVERRIDE": "1",
           "REVIEW_BASE": "HEAD"}
    common = subprocess.run(["git", "-C", str(repo), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                            capture_output=True, text=True, check=True).stdout.strip()
    lock_dir = pathlib.Path(common) / "review-locks"
    lock_dir.mkdir(parents=True, exist_ok=True)
    hold_path = lock_dir / (hashlib.sha256(b"todo/x.md#9").hexdigest()[:24] + ".lock.hold")
    manifest = pathlib.Path(repo) / ".claude/overnight/reviews/manifest.jsonl"
    before = manifest.read_text() if manifest.exists() else ""
    with open(hold_path, "a") as hold:
        fcntl.flock(hold.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)          # an import between scan and write
        r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                            "[review-kind: design] todo/x.md section 9\nReview it."],
                           capture_output=True, text=True, timeout=60, cwd=str(repo), env=env)
    assert r.returncode == 2 and "nothing was registered" in r.stderr, (r.returncode, r.stderr[-1500:])
    assert (manifest.read_text() if manifest.exists() else "") == before
    # A lock that cannot be prepared refuses too, never registers without it.
    for f in lock_dir.iterdir():
        f.unlink()
    lock_dir.rmdir()
    lock_dir.write_text("not a directory\n")
    r = subprocess.run(["bash", str(REPO / "scripts/overnight/review-broker-codex-dispatch.sh"),
                        "[review-kind: design] todo/x.md section 9\nReview it."],
                       capture_output=True, text=True, timeout=60, cwd=str(repo), env=env)
    assert r.returncode == 2 and "could not be prepared" in r.stderr, (r.returncode, r.stderr[-1500:])
    assert (manifest.read_text() if manifest.exists() else "") == before
