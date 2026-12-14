"""The smart-mechanics caller (scripts/mechanics.py): every judge failure falls back, only excerpts are sent,
and a use acts only once its replay is recorded (the smart-mechanics work)."""
import json
import os
import pathlib
import subprocess
import sys
import textwrap
import threading
import time

import pytest

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
import mechanics as m  # noqa: E402

SCHEMA = {"type": "object", "additionalProperties": False, "required": ["verdict"],
          "properties": {"verdict": {"type": "string", "enum": ["yes", "no"]}}}


def fake_judge(tmp_path, body):
    """A judge script that records its request and then runs `body` (Python). The log path is in its source: the
    caller passes the judge no environment beyond what it needs to run."""
    judge = tmp_path / "judge.py"
    judge.write_text(textwrap.dedent("""\
        import json, os, sys, time
        req = sys.stdin.read()
        open(%r, "a").write(req + "\\n")
        """ % str(tmp_path / "requests.log")) + textwrap.dedent(body))
    return judge


def setup(tmp_path, body, monkeypatch):
    judge = fake_judge(tmp_path, body)
    (tmp_path / ".conclave").mkdir(exist_ok=True)
    (tmp_path / ".conclave" / "local.toml").write_text('[mechanics]\njudge = "%s"\n' % judge)
    return tmp_path


def requests(root):
    path = root / "requests.log"
    return [json.loads(l) for l in path.read_text().splitlines() if l.strip()] if path.exists() else []


def ask(root, **kw):
    return m.ask("loop-detect", "Is it looping?", [m.excerpt("calls", "Bash: git status")], SCHEMA, root=root, **kw)


def test_an_answer_that_matches_the_schema_is_returned(tmp_path, monkeypatch):
    root = setup(tmp_path, 'print(json.dumps({"verdict": "yes"}))', monkeypatch)
    assert ask(root) == {"verdict": "yes"}
    req = requests(root)[0]
    assert req["use"] == "loop-detect" and req["schema"] == SCHEMA and req["evidence"][0]["text"] == "Bash: git status"


@pytest.mark.parametrize("body", [
    "sys.exit(1)",                                         # the judge failed: fall back
    "sys.exit(2)",                                         # a bad request
    'print("not json")',
    'print(json.dumps({"verdict": "maybe"}))',             # outside the enum
    'print(json.dumps({"verdict": "yes", "extra": 1}))',   # additionalProperties false
    'print(json.dumps(["yes"]))',
    "time.sleep(30)",                                      # past the deadline
])
def test_every_failure_returns_none(tmp_path, monkeypatch, body):
    root = setup(tmp_path, body, monkeypatch)
    started = time.monotonic()
    assert ask(root, timeout=3) is None
    assert time.monotonic() - started < 15


def test_a_timeout_kills_the_judges_whole_process_group(tmp_path, monkeypatch):
    pidfile = tmp_path / "child.pid"
    root = setup(tmp_path, """\
        import subprocess
        child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
        open(%r, "w").write(str(child.pid))
        time.sleep(60)
        """ % str(pidfile), monkeypatch)
    assert ask(root, timeout=3) is None
    pid = int(pidfile.read_text())
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            break
        time.sleep(0.1)
    else:
        pytest.fail("the judge's child outlived the deadline")


def test_exit_3_is_an_answer_and_tells_the_operator(tmp_path, monkeypatch):
    root = setup(tmp_path, 'print(json.dumps({"verdict": "no"})); print("judge: switched", file=sys.stderr); sys.exit(3)',
                 monkeypatch)
    told = []
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: told.append((line, timeout)) or True)
    assert ask(root) == {"verdict": "no"}
    assert told and "switched" in told[0][0]


def test_the_fallback_note_shares_the_callers_budget(tmp_path, monkeypatch):
    root = setup(tmp_path, 'print(json.dumps({"verdict": "no"})); print("judge: switched", file=sys.stderr); sys.exit(3)',
                 monkeypatch)
    told = []
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: told.append(timeout) or True)
    soon = time.monotonic() + 5
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, deadline=soon) == {"verdict": "no"}
    assert told and told[0] <= 5
    told.clear()
    # The answer lands just after the budget ran out: the note is skipped, the valid answer still returns.
    answer = (3, b'{"verdict": "no"}', "switched", "", False)
    monkeypatch.setattr(m, "_run_judge", lambda *a, **k: (time.sleep(0.4), answer)[1])
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root,
                 deadline=time.monotonic() + 0.2) == {"verdict": "no"}
    assert told == []


def test_a_deeply_nested_answer_is_a_failed_call_not_a_crash(tmp_path, monkeypatch):
    """JSON nested past the decoder's limit, still under OUTPUT_LIMIT, is a broken answer: ask() returns None and
    logs one failed call naming the pair that served it, instead of raising out of every caller (the park scan)."""
    root = setup(tmp_path, 'sys.stderr.write("judge: served by %s (api)\\n")\nprint("[" * 200000 + "]" * 200000)'
                 % SONNET, monkeypatch)
    assert ask(root) is None
    rows = [json.loads(x) for x in (tmp_path / m.REPORT_LOG).read_text().splitlines()]
    assert [(r["judge"], r["served_by"]) for r in rows] == [("failed", SONNET)]


def test_no_judge_path_means_off(tmp_path, monkeypatch):
    monkeypatch.delenv("CONCLAVE_JUDGE", raising=False)
    assert m.judge_path(tmp_path, environ={}) == ""
    assert ask(tmp_path) is None
    assert m.judge_path(tmp_path, environ={"CONCLAVE_JUDGE": "/x/judge.py"}) == "/x/judge.py"


def test_a_configured_judge_that_is_missing_is_reported_not_read_as_off(tmp_path, monkeypatch, capsys):
    """2026-12-06: the judge moved and the configured path pointed at nothing; every use fell back unseen."""
    told = []
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: told.append(line) or True)
    gone = str(tmp_path / "moved" / "judge.py")
    monkeypatch.setenv("CONCLAVE_JUDGE", gone)
    for _ in range(2):
        assert ask(tmp_path) is None
    assert capsys.readouterr().err.count(gone) == 2          # every call says so
    assert len(told) == 1 and gone in told[0]                  # the operator is told once a day per path
    other = str(tmp_path / "elsewhere.py")
    monkeypatch.setenv("CONCLAVE_JUDGE", other)
    assert ask(tmp_path) is None
    assert len(told) == 2 and other in told[1]


def test_a_readerless_fifo_at_the_report_log_never_holds_a_fallback(tmp_path, monkeypatch):
    """Whatever sits at the decision log, recording a call never waits: a FIFO with no reader drops the record
    and the fallback returns at once (open(path, "a") waited for a reader forever)."""
    root = setup(tmp_path, 'time.sleep(30)', monkeypatch)
    log = tmp_path / m.REPORT_LOG
    log.parent.mkdir(parents=True, exist_ok=True)
    os.mkfifo(log)
    done = []
    worker = threading.Thread(target=lambda: done.append(
        m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, timeout=0.5)), daemon=True)
    worker.start()
    worker.join(5)
    assert done == [None], "the call returned its fallback"
    m.report_only("loop-detect", "noted", root=root)          # a decision record drops the same way


def test_no_entry_point_waits_on_a_fifo_at_any_path_it_reads_or_writes(tmp_path, monkeypatch):
    """The class behind the readerless-log finding: a FIFO (or any non-regular object) at the acting record, the
    local setting, the missing-judge stamp, the report log or an excerpt source is treated as unreadable, and every
    entry point (status, the judge path, the acting record, a missing-judge call, an excerpt) returns at once."""
    paths = [m.MECHANICS_JSON, m.LOCAL_TOML, m.MISSING_STAMP, m.REPORT_LOG, "src.txt"]
    for rel in paths:
        (tmp_path / rel).parent.mkdir(parents=True, exist_ok=True)
        os.mkfifo(tmp_path / rel)
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: True)
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "moved" / "judge.py"))
    other = tmp_path / "other.jsonl"
    other.write_text('{"use": "loop-detect", "acted": true, "at": "t"}\n')
    results = {}
    calls = {
        "status": lambda: m.status(tmp_path, extra_logs=[other])["loop-detect"]["acted"],
        "judge_path": lambda: m.judge_path(tmp_path, {"CONCLAVE_JUDGE": "/x/j"}),
        "acting_record": lambda: m.acting_record(tmp_path),
        "ask": lambda: ask(tmp_path),
        "excerpt": lambda: m.lines_excerpt("src.txt", 1, 2, root=tmp_path),
    }
    for name, call in calls.items():
        worker = threading.Thread(target=lambda n=name, c=call: results.__setitem__(n, c()), daemon=True)
        worker.start()
        worker.join(5)
        assert name in results, name + " waited on a FIFO"
    assert results == {"status": 1, "judge_path": "/x/j", "acting_record": {}, "ask": None, "excerpt": None}


def test_recording_against_a_fifo_record_fails_at_once_and_releases_the_lock(tmp_path):
    """Both locked record readers refuse a non-regular acting record at once instead of waiting for a writer while
    holding the lock every other use publishes through; a second recorder then takes the lock and fails the same."""
    record = tmp_path / m.MECHANICS_JSON
    record.parent.mkdir(parents=True, exist_ok=True)
    os.mkfifo(record)
    outcomes = []

    def run():
        for call in (lambda: m.record_replay("loop-detect", "e.json", "t", root=tmp_path),
                     lambda: m.settle_replay("loop-detect", False, tmp_path / "ev.json", "{}", "t", root=tmp_path)):
            try:
                call()
                outcomes.append("returned")
            except OSError:
                outcomes.append("refused")

    worker = threading.Thread(target=run, daemon=True)
    worker.start()
    worker.join(5)
    assert outcomes == ["refused", "refused"], outcomes


def test_no_writer_waits_on_a_fifo_at_its_lock_or_any_old_temporary_name(tmp_path, monkeypatch):
    """The class behind the stamp and lock findings: a FIFO at the record's lock path makes both recorders fail at
    once, and FIFOs at every predictable temporary name (the stamp's and the record's old pid-named parts) are never
    opened, because replacements are created with O_EXCL; the missing-judge stamp still lands."""
    record = tmp_path / m.MECHANICS_JSON
    record.parent.mkdir(parents=True, exist_ok=True)
    os.mkfifo(record.with_suffix(".json.lock"))
    stamp = tmp_path / m.MISSING_STAMP
    stamp.parent.mkdir(parents=True, exist_ok=True)
    for name in (f"{stamp.name}.{os.getpid()}.part", f"{record.stem}.json.tmp{os.getpid()}"):
        os.mkfifo(stamp.parent / name if name.startswith(stamp.name) else record.parent / name)
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: True)
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "moved" / "judge.py"))
    outcomes = []

    def run():
        for call in (lambda: m.record_replay("loop-detect", "e.json", "t", root=tmp_path),
                     lambda: m.settle_replay("loop-detect", False, tmp_path / "ev.json", "{}", "t", root=tmp_path)):
            try:
                call()
                outcomes.append("returned")
            except OSError:
                outcomes.append("refused")
        outcomes.append(ask(tmp_path))

    worker = threading.Thread(target=run, daemon=True)
    worker.start()
    worker.join(5)
    assert outcomes == ["refused", "refused", None], outcomes
    assert json.loads(stamp.read_text())["judge"].endswith("judge.py")
    os.unlink(record.with_suffix(".json.lock"))
    m.record_replay("loop-detect", "e.json", "t", root=tmp_path)      # with the lock path clear, recording works
    assert m.acting_record(tmp_path)["loop-detect"]["replay"] == "passed"


def test_a_directory_at_a_log_path_is_skipped_without_a_leak(tmp_path):
    """status() checks the raw descriptor before making a stream of it: a directory log is skipped, another log
    still counts, and no descriptor is left open."""
    good = tmp_path / "good.jsonl"
    good.write_text('{"use": "loop-detect", "acted": true, "at": "t"}\n')
    before = len(os.listdir("/proc/self/fd"))
    for _ in range(3):
        assert m.status(tmp_path, extra_logs=[tmp_path, good])["loop-detect"]["acted"] == 1
    assert len(os.listdir("/proc/self/fd")) == before


def test_a_long_record_reaches_a_regular_log_whole(tmp_path):
    """The PIPE_BUF cap is for pipes only: a decision record longer than that stays one whole line in the file."""
    m.report_only("loop-detect", "noted", detail="d" * 10000, root=tmp_path)
    m.report_only("loop-detect", "again", root=tmp_path)
    rows = [json.loads(x) for x in (tmp_path / m.REPORT_LOG).read_text().splitlines()]
    assert [r["action"] for r in rows] == ["noted", "again"] and len(rows[0]["detail"]) == 10000


def test_the_missing_judge_line_never_writes_through_the_callers_descriptor(tmp_path, monkeypatch):
    """The caller's own stderr descriptor may carry O_SYNC or blocking flags that stall a write: the note goes
    through a new open file of its own, never a write on the inherited descriptor."""
    writes = []
    real_write = m.os.write
    monkeypatch.setattr(m.os, "write", lambda fd, data: writes.append(fd) or real_write(fd, data))
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: True)
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "moved" / "judge.py"))
    log = open(tmp_path / "err.log", "w")
    inherited = log.fileno()
    monkeypatch.setattr(sys, "stderr", log)
    assert ask(tmp_path) is None
    monkeypatch.undo()
    log.close()
    assert writes and inherited not in writes, (inherited, writes)
    assert "does not exist" in (tmp_path / "err.log").read_text()


def test_the_missing_judge_line_reaches_a_pipe_with_room_and_a_file(tmp_path):
    """The non-blocking note still arrives where it can: on a read pipe, and appended to a regular file after what
    the file already holds (a reopen would have started at offset 0 and overwritten it)."""
    script = tmp_path / "caller.py"
    gone = str(tmp_path / "moved" / "judge.py")
    script.write_text(textwrap.dedent("""\
        import os, sys
        sys.path.insert(0, %r)
        import mechanics
        sys.stderr.write("before\\n"); sys.stderr.flush()
        mechanics._tell_operator = lambda line, timeout=20: True
        os.environ["CONCLAVE_JUDGE"] = %r
        print(mechanics.ask("loop-detect", "q", [mechanics.excerpt("e", "x")],
                            {"type": "object", "properties": {"verdict": {"type": "string"}}}, root=%r, timeout=2))
        """ % (str(REPO / "scripts"), gone, str(tmp_path))))
    piped = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=20,
                           start_new_session=True)
    assert piped.stdout.strip() == "None" and gone in piped.stderr, piped.stderr
    log = tmp_path / "err.log"
    with open(log, "w") as err:
        done = subprocess.run([sys.executable, str(script)], stdout=subprocess.PIPE, stderr=err, text=True,
                              timeout=20, start_new_session=True)
    text = log.read_text()
    assert done.stdout.strip() == "None" and text.startswith("before\n") and gone in text, text


def test_a_full_stderr_never_holds_the_missing_judge_fallback(tmp_path):
    """The caller's stderr is a pipe that is full and never read: the missing-judge line is written only if it can
    go at once, so ask() returns its plain fallback instead of waiting for a reader that never comes."""
    script = tmp_path / "caller.py"
    script.write_text(textwrap.dedent("""\
        import fcntl, os, sys, time
        sys.path.insert(0, %r)
        import mechanics
        r, w = os.pipe()
        flags = fcntl.fcntl(w, fcntl.F_GETFL)
        fcntl.fcntl(w, fcntl.F_SETFL, flags | os.O_NONBLOCK)
        try:
            while True:
                os.write(w, b"x" * 4096)
        except BlockingIOError:
            pass
        fcntl.fcntl(w, fcntl.F_SETFL, flags)          # blocking again, as a caller's stderr normally is
        os.dup2(w, 2)
        class Ready:                                  # another writer fills the pipe after any readiness check
            def register(self, *a): pass
            def poll(self, *a): return [(2, 4)]
        mechanics.select.poll = Ready
        mechanics._tell_operator = lambda line, timeout=20: True
        os.environ["CONCLAVE_JUDGE"] = %r
        started = time.monotonic()
        got = mechanics.ask("loop-detect", "q", [mechanics.excerpt("e", "x")],
                            {"type": "object", "properties": {"verdict": {"type": "string"}}}, root=%r, timeout=2)
        print("returned", got, round(time.monotonic() - started, 2), flush=True)
        """ % (str(REPO / "scripts"), str(tmp_path / "moved" / "judge.py"), str(tmp_path))))
    done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=20,
                          start_new_session=True)
    assert done.stdout.startswith("returned None"), (done.returncode, done.stdout, done.stderr[-300:])


def test_the_missing_judge_stamp_is_touched_only_inside_the_budget(tmp_path, monkeypatch):
    """With the budget spent, the missing-judge path reads no stamp; a note that uses the rest of the budget is
    not stamped, so the next call sends it again."""
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "moved" / "judge.py"))
    stamp = tmp_path / m.MISSING_STAMP
    reads = []
    real_read_text = pathlib.Path.read_text
    monkeypatch.setattr(pathlib.Path, "read_text",
                        lambda self, *a, **k: reads.append(self) or real_read_text(self, *a, **k))
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: True)
    assert ask(tmp_path, deadline=time.monotonic() - 1) is None
    assert stamp not in reads
    end = time.monotonic() + 0.3
    monkeypatch.setattr(m, "_tell_operator",
                        lambda line, timeout=20: time.sleep(max(0, end - time.monotonic())) or True)
    assert ask(tmp_path, deadline=end) is None
    assert not stamp.exists()


def test_the_missing_judge_note_stays_inside_the_callers_deadline(tmp_path, monkeypatch):
    """A gate with under a second left must not wait the note's 20 s: the note gets what is left of the caller's
    budget, and with none left it is not sent and not stamped, so a later call still sends it."""
    told = []
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: told.append(timeout) or True)
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "moved" / "judge.py"))
    assert ask(tmp_path, deadline=time.monotonic() - 1) is None
    assert told == [] and not (tmp_path / m.MISSING_STAMP).exists()
    assert ask(tmp_path, deadline=time.monotonic() + 2) is None
    assert len(told) == 1 and 0 < told[0] <= 2


def test_a_missing_judge_note_helio_did_not_take_is_sent_again(tmp_path, monkeypatch):
    """A note that timed out or that helio refused is not stamped: the next call, with time to spare, sends it."""
    told, took = [], [False, True]
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: told.append(timeout) or took.pop(0))
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "moved" / "judge.py"))
    assert ask(tmp_path, deadline=time.monotonic() + 0.5) is None
    assert len(told) == 1 and not (tmp_path / m.MISSING_STAMP).exists()
    assert ask(tmp_path) is None
    assert len(told) == 2 and (tmp_path / m.MISSING_STAMP).exists()
    assert ask(tmp_path) is None and len(told) == 2           # delivered once: the stamp now holds for the day


def test_the_operator_note_reports_whether_helio_took_it(monkeypatch):
    monkeypatch.setattr(m.subprocess, "run", lambda argv, **kw: subprocess.CompletedProcess(argv, 2))
    assert m._tell_operator("x") is False

    def late(argv, **kw):
        raise subprocess.TimeoutExpired(argv, kw.get("timeout"))
    monkeypatch.setattr(m.subprocess, "run", late)
    assert m._tell_operator("x") is False


def test_the_operator_note_uses_a_verb_heliograph_has(tmp_path, monkeypatch):
    """`helio send` never existed, so every note vanished. The real CLI's help must list the verb the note uses,
    and the call carries the subject as an argument, a dedupe key and the same text as its body."""
    import shutil
    calls, real_run = [], subprocess.run
    monkeypatch.setattr(m.subprocess, "run",
                        lambda argv, **kw: calls.append((argv, kw)) or subprocess.CompletedProcess(argv, 0))
    assert m._tell_operator("judge moved\x00 to the fallback")
    argv, kw = calls[0]
    assert argv[:3] == ["helio", "tell", "impossible/main"] and argv[3] == "judge moved  to the fallback"
    assert argv[4:6] == ["--key", "mechanics:judge moved  to the fallback"] and argv[-1] == "--"
    assert kw["input"] == b"judge moved  to the fallback"           # helio refuses an empty body
    if shutil.which("helio"):
        helps = real_run(["helio", "help"], capture_output=True, text=True, timeout=20).stdout
        assert f"helio {m.TELL_ARGV[1]} <to> <subject>" in helps


def test_neither_key_variable_reaches_the_judge(tmp_path, monkeypatch):
    root = setup(tmp_path, """\
        print(json.dumps({"verdict": "yes" if not (os.environ.get("ANTHROPIC_API_KEY")
                          or os.environ.get("ANTHROPIC_API_KEY_MECHANICS")) else "no"}))""", monkeypatch)
    monkeypatch.setenv("ANTHROPIC_API_KEY", "sk-should-not-pass")
    monkeypatch.setenv("ANTHROPIC_API_KEY_MECHANICS", "sk-should-not-pass")
    assert ask(root) == {"verdict": "yes"}


def test_a_whole_file_is_never_sent(tmp_path):
    (tmp_path / "big.py").write_text("".join("line %d\n" % i for i in range(100)))
    whole = {"source": "big.py", "text": (tmp_path / "big.py").read_text()}
    with pytest.raises(ValueError, match="whole file"):
        m.ask("loop-detect", "q", [whole], SCHEMA, root=tmp_path)
    with pytest.raises(ValueError, match="over"):
        m.ask("loop-detect", "q", [{"source": "x", "text": "y" * (m.EXCERPT_CHARS + 1)}], SCHEMA, root=tmp_path)
    # A CRLF file: the excerpt of every line is still the whole file, however its line endings read.
    (tmp_path / "crlf.txt").write_bytes(b"".join(b"line %d\r\n" % i for i in range(5)))
    crlf = m.lines_excerpt("crlf.txt", 1, 5, root=tmp_path)
    with pytest.raises(ValueError, match="whole file"):
        m.ask("loop-detect", "q", [crlf], SCHEMA, root=tmp_path)
    crlf["text"] = crlf["text"].replace("\n", "\r\n")
    with pytest.raises(ValueError, match="whole file"):
        m.ask("loop-detect", "q", [crlf], SCHEMA, root=tmp_path)
    # Every splitlines() boundary, not only CRLF: a form feed, a vertical tab, NEL and U+2028 inside the file.
    (tmp_path / "ff.txt").write_bytes("a\r\nb\x0cc\x0bd\x85e\u2028f\r\n".encode("utf-8"))
    every = m.lines_excerpt("ff.txt", 1, 10, root=tmp_path)
    with pytest.raises(ValueError, match="whole file"):
        m.ask("loop-detect", "q", [every], SCHEMA, root=tmp_path)
    part = m.lines_excerpt("big.py", 3, 5, root=tmp_path)
    assert part == {"source": "big.py:3-5", "text": "line 2\nline 3\nline 4"}
    assert m.check_request("loop-detect", "q", [part], SCHEMA, root=tmp_path) is None


def test_a_use_acts_only_once_its_replay_is_recorded(tmp_path):
    assert not m.may_act("spiral-detector", tmp_path)
    assert not m.decide("spiral-detector", "refuse round", {"x": 1}, root=tmp_path)
    log = [json.loads(l) for l in (tmp_path / m.REPORT_LOG).read_text().splitlines()]
    assert log[-1]["use"] == "spiral-detector" and log[-1]["action"] == "refuse round"
    (tmp_path / ".conclave").mkdir(exist_ok=True)
    (tmp_path / m.MECHANICS_JSON).write_text(json.dumps({"uses": {"spiral-detector": {"replay": "failed"}}}))
    assert not m.may_act("spiral-detector", tmp_path)
    m.record_replay("spiral-detector", "scripts/overnight/replay/mechanics/spiral.json", "2026-11-29", root=tmp_path)
    assert m.may_act("spiral-detector", tmp_path)
    assert m.decide("spiral-detector", "refuse round", root=tmp_path)
    assert not m.may_act("loop-detect", tmp_path)


def test_the_tracked_record_names_only_known_uses():
    data = json.loads((REPO / m.MECHANICS_JSON).read_text())
    assert set(data["uses"]) <= set(m.USES)
    for use, entry in data["uses"].items():
        assert entry["replay"] == "passed" and entry["evidence"] and entry["at"], use


def test_an_answer_the_use_does_not_accept_is_a_failure(tmp_path, monkeypatch):
    root = setup(tmp_path, 'print(json.dumps({"verdict": "yes"}))', monkeypatch)
    assert ask(root, accept=lambda a: a["verdict"] == "no") is None
    assert ask(root, accept=lambda a: a["missing"]) is None                  # a validator that cannot read it
    assert ask(root, accept=lambda a: True) == {"verdict": "yes"}


def test_every_decision_is_logged_with_whether_it_acted(tmp_path):
    assert not m.decide("loop-detect", "nudge", {"x": 1}, root=tmp_path)
    m.record_replay("loop-detect", "evidence.json", "2026-11-29", root=tmp_path)
    assert m.decide("loop-detect", "nudge", root=tmp_path)
    lines = [json.loads(l) for l in (tmp_path / m.REPORT_LOG).read_text().splitlines()]
    assert [(l["use"], l["acted"]) for l in lines] == [("loop-detect", False), ("loop-detect", True)]
    st = m.status(tmp_path)["loop-detect"]
    assert st == {"acts": True, "acted": 1, "report_only": 1, "last": lines[-1]["at"]}


def test_a_log_that_cannot_be_written_changes_no_decision(tmp_path):
    (tmp_path / "a-file").write_text("x")
    m.record_replay("loop-detect", "evidence.json", "2026-11-29", root=tmp_path)
    assert m.decide("loop-detect", "nudge", root=tmp_path, log=tmp_path / "a-file" / "log.jsonl")


def test_status_reads_the_reviews_directory_the_dispatcher_used(tmp_path):
    reviews = tmp_path / "elsewhere"
    reviews.mkdir()
    (reviews / "mechanics-report.jsonl").write_text(json.dumps({"use": "one-pass", "acted": True, "at": "t"}) + "\n")
    env = dict(os.environ, CODEX_REVIEWS_DIR=str(reviews))
    out = subprocess.run([sys.executable, str(REPO / "scripts" / "mechanics.py"), "--status"], env=env,
                         capture_output=True, text=True, timeout=60)
    assert json.loads(out.stdout)["one-pass"]["acted"] >= 1


def test_two_replays_recording_at_once_both_land(tmp_path):
    import multiprocessing as mp
    uses = ["loop-detect", "park-matcher", "review-scope", "duplicate-section"] * 4
    procs = [mp.Process(target=m.record_replay, args=(u, "e.json", "2026-11-29"), kwargs={"root": tmp_path})
             for u in uses]
    for p in procs:
        p.start()
    for p in procs:
        p.join(30)
    assert {u for u in uses} <= set(json.loads((tmp_path / m.MECHANICS_JSON).read_text())["uses"])


# ---------------------------------------------------------------------------------------------- section 78 performance

def test_an_endless_stdout_is_killed_at_the_limit_not_the_deadline(tmp_path, monkeypatch):
    root = setup(tmp_path, """
        import mechanics_limit
        sys.stdout.write("x" * (mechanics_limit.LIMIT + 65536))   # a finite amount just past the limit
        sys.stdout.flush()
        time.sleep(60)
        """, monkeypatch)
    (tmp_path / "mechanics_limit.py").write_text("LIMIT = %d\n" % m.OUTPUT_LIMIT)
    started = time.monotonic()
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, timeout=60) is None
    assert time.monotonic() - started < 20, "the judge is stopped as soon as its output passes OUTPUT_LIMIT"


def test_a_noisy_stderr_is_drained_and_the_answer_still_read(tmp_path, monkeypatch):
    root = setup(tmp_path, """
        for _ in range(200):
            sys.stderr.write("log " * 16384)
        sys.stderr.flush()
        print(json.dumps({"verdict": "yes"}))
        """, monkeypatch)
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, timeout=60) == {"verdict": "yes"}


def test_a_spent_deadline_never_starts_the_judge(tmp_path, monkeypatch):
    root = setup(tmp_path, 'print(json.dumps({"verdict": "yes"}))\n', monkeypatch)
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root,
                 deadline=time.monotonic() - 1) is None
    assert not (tmp_path / "requests.log").exists()
    late = time.monotonic() + 30
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, deadline=late) == {"verdict": "yes"}


def _kill_group_of(pidfile):
    """Test cleanup: kill whatever is left of the judge group a pid in `pidfile` belongs to, so a regression the
    test detected never leaves its 120 s sleepers running. The callers run in sessions of their own, and the group
    is signalled only if it is neither this test runner's nor its session's: a judge that lost its own session
    falls into the caller's group, never pytest's."""
    import signal as sig
    try:
        pgid = os.getpgid(int(pidfile.read_text()))
    except (OSError, ValueError):
        return
    if pgid in (os.getpgrp(), os.getsid(0)):
        return
    try:
        os.killpg(pgid, sig.SIGKILL)
    except OSError:
        pass


def test_a_sigterm_during_judge_start_up_reaps_the_judge_and_still_terminates(tmp_path):
    """A caller with SIGTERM at its default is sent one while the judge starts (held, then delivered as the
    cleanup takes over): the judge is killed and reaped, and the caller still ends by SIGTERM."""
    import select
    import signal as sig
    pidfile = tmp_path / "judge.pid"
    script = tmp_path / "caller.py"
    script.write_text(textwrap.dedent("""\
        import os, signal, subprocess, sys
        sys.path.insert(0, %r)
        import mechanics
        real = subprocess.Popen
        def popen(*a, **k):
            p = real(*a, **k)
            open(%r, "w").write(str(p.pid))           # the judge's pid, known whether or not it ran yet
            os.kill(os.getpid(), signal.SIGTERM)       # arrives while the judge is being started
            return p
        subprocess.Popen = popen
        judge = [sys.executable, "-c", "import time; time.sleep(120)"]
        mechanics._run_judge(judge, b"", %r, dict(os.environ), 60)
        print("not terminated")
        """ % (str(REPO / "scripts"), str(pidfile), str(tmp_path))))
    try:
        done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=60,
                          start_new_session=True)
        assert done.returncode == -sig.SIGTERM and "not terminated" not in done.stdout, (done.returncode, done.stderr)
        pid = int(pidfile.read_text())
        try:
            fd = os.pidfd_open(pid)
        except ProcessLookupError:
            return                                     # already gone and reaped
        try:
            assert select.select([fd], [], [], 10)[0], "the judge outlived its terminated caller"
        finally:
            os.close(fd)
    finally:
        _kill_group_of(pidfile)


def test_a_sigterm_at_cleanup_entry_still_stops_a_leftover_worker(tmp_path):
    """The judge exits leaving a worker that closed its pipes; one SIGTERM arrives as the cleanup starts, just before
    the group kill: the kill and reap still finish, the worker is gone, and the caller ends by SIGTERM."""
    import select
    import signal as sig
    pidfile = tmp_path / "worker.pid"
    script = tmp_path / "caller.py"
    script.write_text(textwrap.dedent("""\
        import os, signal, sys
        sys.path.insert(0, %r)
        import mechanics
        real = os.killpg
        def killpg(pgid, signo):
            os.kill(os.getpid(), signal.SIGTERM)      # arrives at cleanup entry
            return real(pgid, signo)
        mechanics.os.killpg = killpg
        judge = [sys.executable, "-c", "import subprocess, sys; w = subprocess.Popen(['sleep', '120'], "
                 "stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); "
                 "open(%r, 'w').write(str(w.pid)); sys.stdout.write('{}')"]
        mechanics._run_judge(judge, b"", %r, dict(os.environ), 60)
        print("not terminated")
        """ % (str(REPO / "scripts"), str(pidfile), str(tmp_path))))
    try:
        done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=60,
                          start_new_session=True)
        assert done.returncode == -sig.SIGTERM and "not terminated" not in done.stdout, (done.returncode, done.stderr)
        pid = int(pidfile.read_text())
        try:
            fd = os.pidfd_open(pid)
        except ProcessLookupError:
            return
        try:
            assert select.select([fd], [], [], 10)[0], "the worker outlived the cleanup"
        finally:
            os.close(fd)
    finally:
        _kill_group_of(pidfile)


def test_a_sigterm_during_the_wait_stops_the_judge_group_and_still_terminates(tmp_path):
    """One SIGTERM while the judge's answer is awaited, with a worker it started: the signal is only recorded, the
    wait ends, the group is killed and reaped, and the caller ends by SIGTERM."""
    import select
    import signal as sig
    pidfile = tmp_path / "worker.pid"
    script = tmp_path / "caller.py"
    script.write_text(textwrap.dedent("""\
        import os, signal, sys, threading, time
        sys.path.insert(0, %r)
        import mechanics
        judge = [sys.executable, "-c", "import subprocess, time; w = subprocess.Popen(['sleep', '120']); "
                 "open(%r, 'w').write(str(w.pid)); time.sleep(120)"]
        def later():
            while not os.path.exists(%r):
                time.sleep(0.05)
            os.kill(os.getpid(), signal.SIGTERM)
        threading.Thread(target=later, daemon=True).start()
        mechanics._run_judge(judge, b"", %r, dict(os.environ), 60)
        print("not terminated")
        """ % (str(REPO / "scripts"), str(pidfile), str(pidfile), str(tmp_path))))
    started = time.monotonic()
    try:
        done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=60,
                          start_new_session=True)
        assert done.returncode == -sig.SIGTERM and "not terminated" not in done.stdout, (done.returncode, done.stderr)
        assert time.monotonic() - started < 20, "the recorded signal ended the wait promptly"
        try:
            fd = os.pidfd_open(int(pidfile.read_text()))
        except ProcessLookupError:
            return
        try:
            assert select.select([fd], [], [], 10)[0], "the worker outlived the terminated caller"
        finally:
            os.close(fd)
    finally:
        _kill_group_of(pidfile)


def test_the_callers_handlers_are_back_after_a_judge_call(tmp_path, monkeypatch):
    import signal as sig
    root = setup(tmp_path, 'print(json.dumps({"verdict": "yes"}))\n', monkeypatch)
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root) == {"verdict": "yes"}
    assert sig.getsignal(sig.SIGTERM) is sig.SIG_DFL and sig.getsignal(sig.SIGINT) is sig.default_int_handler


def test_an_answer_from_a_judge_that_exits_after_the_deadline_is_refused(tmp_path):
    judge = [sys.executable, "-c", "import os, sys, time; sys.stdin.read(); sys.stdout.write('{\"verdict\": \"yes\"}'); "
             "sys.stdout.flush(); os.close(1); os.close(2); time.sleep(0.6)"]
    started = time.monotonic()
    assert m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 0.3) is None
    assert time.monotonic() - started < 2
    quick = [sys.executable, "-c", "import sys; sys.stdin.read(); sys.stdout.write('{}')"]
    assert m._run_judge(quick, b"", str(tmp_path), dict(os.environ), 10)[0] == 0


def test_an_exit_inside_the_last_moments_of_the_budget_is_accepted(tmp_path):
    """The judge closes its pipes at once and exits about 40 ms before the deadline: the exit is awaited on a pidfd,
    not slept for, so the answer it gave in time is kept."""
    judge = ["sh", "-c", "printf '{}'; exec 1>&- 2>&-; sleep 0.96"]
    got = m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 1.0)
    assert got is not None and got[0] == 0 and got[1] == b"{}"


def test_launch_time_counts_against_the_callers_deadline(tmp_path, monkeypatch):
    """A launch that takes the whole remaining budget: the answer comes after the caller's deadline and is refused,
    because the deadline was fixed before the judge was started."""
    real = subprocess.Popen

    def slow(*a, **k):
        time.sleep(0.3)
        return real(*a, **k)
    monkeypatch.setattr(m.subprocess, "Popen", slow)
    quick = ["sh", "-c", "printf '{}'"]
    assert m._run_judge(quick, b"", str(tmp_path), dict(os.environ), 30, deadline=time.monotonic() + 0.2) is None


def test_an_answer_is_kept_when_a_worker_holds_only_stderr(tmp_path):
    """The judge answers and exits 0 while a worker it started still holds its stderr: the exit is seen, the
    worker's group is stopped, and the answer stands (no wait for an EOF that never comes)."""
    judge = [sys.executable, "-c", "import subprocess, sys; sys.stdin.read(); "
             "subprocess.Popen(['sleep', '30'], stdout=subprocess.DEVNULL); sys.stdout.write('{}'); sys.stdout.flush()"]
    started = time.monotonic()
    got = m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 10)
    assert got is not None and got[0] == 0 and got[1] == b"{}" and time.monotonic() - started < 5


def test_a_nul_in_the_fallback_diagnostic_never_costs_the_answer(tmp_path, monkeypatch):
    root = setup(tmp_path, 'print(json.dumps({"verdict": "no"})); sys.stderr.write("judge:\\0 switched\\n"); sys.exit(3)',
                 monkeypatch)
    sent = []
    monkeypatch.setattr(m.subprocess, "run", lambda argv, **k: sent.append(argv) or subprocess.CompletedProcess(argv, 0))
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root) == {"verdict": "no"}
    assert sent and "\0" not in sent[-1][-1]



def test_an_answer_is_kept_when_a_worker_holds_both_pipes(tmp_path):
    """The judge answers, its worker inherits stdout and stderr, and the judge exits soon after: the exit wakes the
    wait at once (no EOF can come) and the answer stands, well inside the budget."""
    judge = ["sh", "-c", "sleep 30 & printf '{}'; sleep 0.05"]     # the background sleep keeps both pipes
    got = m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 0.2)
    assert got is not None and got[0] == 0 and got[1] == b"{}"


# ------------------------------------------- keys and providers (smart mechanics: each use names its key)
SONNET, GEMINI = "anthropic/claude-sonnet-5-5", "google/gemini-4-neon"


def routed(monkeypatch):
    """loop-detect stands in for an integrator use: its own key and a two-pair order."""
    monkeypatch.setitem(m.ROUTES, "loop-detect", ("integrator", (("google", "gemini-4-neon"),
                                                                 ("anthropic", "claude-sonnet-5-5"))))


def serving(pair, verdict="yes", via="api"):
    return ('sys.stderr.write("judge: served by %s (%s)\\n")\nprint(json.dumps({"verdict": "%s"}))'
            % (pair, via, verdict))


def approve(root, pair):
    ev = root / ("ev-%s.json" % pair.replace("/", "-"))
    m.settle_replay("loop-detect", True, ev, '{"replay": "passed"}\n', "2026-12-08", root=root, pair=pair)
    return ev


def judge_lines(root):
    return [l for l in (json.loads(x) for x in (root / m.REPORT_LOG).read_text().splitlines()) if "judge" in l]


def test_a_use_without_a_route_asks_in_the_default_shape_with_the_mechanics_key(tmp_path, monkeypatch):
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    answer = ask(root)
    req = requests(root)[0]
    assert req["key"] == "mechanics" and "providers" not in req
    assert answer == {"verdict": "yes"} and answer.shape == "default" and answer.served == SONNET


def test_a_routed_use_acts_only_on_a_pair_its_replay_passed_on(tmp_path, monkeypatch):
    routed(monkeypatch)
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    # Nothing approved: the whole order is asked, the answer is returned for the report, and nothing acts.
    answer = ask(root)
    assert requests(root)[0]["key"] == "integrator"
    assert requests(root)[0]["providers"] == [{"provider": "google", "model": "gemini-4-neon"},
                                              {"provider": "anthropic", "model": "claude-sonnet-5-5"}]
    assert answer.shape == "report" and not m.decide("loop-detect", "nudge", root=root, answer=answer)
    # Approved on Sonnet only: only Sonnet is asked, and its answer acts, from the API and from the cache.
    approve(root, SONNET)
    for via in ("api", "cache"):
        setup(tmp_path, serving(SONNET, via=via), monkeypatch)
        answer = ask(root)
        assert requests(root)[-1]["providers"] == [{"provider": "anthropic", "model": "claude-sonnet-5-5"}]
        assert answer.shape == "approved" and m.decide("loop-detect", "nudge", root=root, answer=answer)
    # A decision about a routed use that names no answer cannot check its pair, so it never acts.
    assert not m.decide("loop-detect", "nudge", root=root)


def test_a_pair_outside_the_route_gives_no_permission(tmp_path, monkeypatch):
    routed(monkeypatch)
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    m.settle_replay("loop-detect", True, root / "ev.json", "{}\n", "2026-12-08", root=root, pair="openai/o3")
    assert not m.may_act("loop-detect", root=root)
    answer = ask(root)
    assert len(requests(root)[0]["providers"]) == 2 and answer.shape == "report"
    assert not m.decide("loop-detect", "nudge", root=root, answer=answer)


def test_a_pair_withdrawn_while_the_judge_answers_is_not_acted_on(tmp_path, monkeypatch):
    routed(monkeypatch)
    record = tmp_path / m.MECHANICS_JSON
    withdraw = 'd = json.load(open(%r)); d["uses"]["loop-detect"]["pairs"].pop(%r); json.dump(d, open(%r, "w"))\n'
    root = setup(tmp_path, withdraw % (str(record), SONNET, str(record)) + serving(SONNET), monkeypatch)
    approve(root, SONNET)
    approve(root, GEMINI)
    assert ask(root) is None                               # Gemini still approved, but Sonnet answered
    assert judge_lines(root)[-1]["judge"] == "unapproved" and judge_lines(root)[-1]["served_by"] == SONNET


def test_the_last_serving_line_names_the_pair_never_the_diagnostic_excerpt(tmp_path, monkeypatch):
    """Two orderings: an earlier tag for another pair, and a longer line cut at the 4 KB excerpt edge into what looks
    like a complete tag. Either way the pair is the last complete `served by` line, so Gemini's approval acts."""
    routed(monkeypatch)
    tag = "judge: served by %s (api)" % SONNET
    probes = ['sys.stderr.write("%s\\n")\n' % tag,
              'sys.stderr.write("x" * %d + "\\n%s and more\\n")\n' % (4096 - 1 - len(tag), tag)]
    for probe in probes:
        root = setup(tmp_path, probe + serving(GEMINI), monkeypatch)
        approve(root, GEMINI)
        answer = ask(root)
        assert answer is not None and answer.served == GEMINI
        assert m.decide("loop-detect", "nudge", root=root, answer=answer)


def test_a_pair_the_route_retired_never_serves_though_its_replay_passed(tmp_path, monkeypatch):
    """Both pairs passed their replays, then the route dropped Sonnet: only Gemini is sent, and a judge that answers
    on Sonnet anyway is not acted on, here or at decision time."""
    routed(monkeypatch)
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    approve(root, SONNET)
    approve(root, GEMINI)
    monkeypatch.setitem(m.ROUTES, "loop-detect", ("integrator", (("google", "gemini-4-neon"),)))
    assert ask(root) is None
    assert requests(root)[-1]["providers"] == [{"provider": "google", "model": "gemini-4-neon"}]
    assert judge_lines(root)[-1]["judge"] == "unapproved" and judge_lines(root)[-1]["served_by"] == SONNET
    assert not m.acts_on("loop-detect", m.Answer({"verdict": "yes"}, SONNET, "approved"), root=root)


def test_the_last_claim_of_who_served_decides_even_when_it_does_not_parse(tmp_path, monkeypatch):
    """Sonnet alone is sent and approved; the judge first names Sonnet, then a last line naming someone else: a CRLF
    Gemini tag names Gemini, and a malformed or overlong last claim names no pair. None of them lets Sonnet stand."""
    routed(monkeypatch)
    first = 'sys.stderr.write("judge: served by %s (api)\\n")\n' % SONNET
    lasts = {GEMINI: 'sys.stderr.write("judge: served by %s (cache)\\r\\n")\n' % GEMINI,
             "": 'sys.stderr.write("judge: served by ???\\n")\n',
             " ": 'sys.stderr.write("judge: served by " + "z" * 600 + "\\n")\n'}
    for named, last in lasts.items():
        root = setup(tmp_path, first + last + 'print(json.dumps({"verdict": "yes"}))', monkeypatch)
        approve(root, SONNET)
        assert ask(root) is None
        assert requests(root)[-1]["providers"] == [{"provider": "anthropic", "model": "claude-sonnet-5-5"}]
        assert judge_lines(root)[-1]["judge"] == "unapproved"
        assert judge_lines(root)[-1]["served_by"] == named.strip()


def test_a_pair_approved_while_the_judge_answers_was_never_sent_so_it_does_not_count(tmp_path, monkeypatch):
    """Only Sonnet is approved when the request goes out; the judge approves on-route Gemini during the call and
    answers on it. The request offered Sonnet alone, so the answer is dropped and the log names Gemini."""
    routed(monkeypatch)
    record = tmp_path / m.MECHANICS_JSON
    grant = ('d = json.load(open(%r)); p = d["uses"]["loop-detect"]["pairs"]; p[%r] = dict(p[%r]); '
             'json.dump(d, open(%r, "w"))\n')
    root = setup(tmp_path, grant % (str(record), GEMINI, SONNET, str(record)) + serving(GEMINI), monkeypatch)
    approve(root, SONNET)
    assert ask(root) is None
    assert requests(root)[-1]["providers"] == [{"provider": "anthropic", "model": "claude-sonnet-5-5"}]
    assert GEMINI in m.current_pairs("loop-detect", root)            # it really was approved by the time it answered
    assert judge_lines(root)[-1]["judge"] == "unapproved" and judge_lines(root)[-1]["served_by"] == GEMINI


def test_a_judge_that_names_its_pair_then_times_out_is_logged_with_that_pair(tmp_path, monkeypatch):
    """The judge flushes a complete serving tag and then outlives the budget: no answer is used, and the failed row
    still names the pair that served."""
    root = setup(tmp_path, 'sys.stderr.write("judge: served by %s (api)\\n"); sys.stderr.flush(); '
                           'time.sleep(30)' % GEMINI, monkeypatch)
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, timeout=1.5) is None
    assert judge_lines(root)[-1]["judge"] == "failed" and judge_lines(root)[-1]["served_by"] == GEMINI


def test_a_timeout_mid_line_reports_the_last_whole_claim_and_a_near_cap_line_is_a_failure(tmp_path, monkeypatch):
    """A judge flushes a whole Gemini tag, then a Sonnet tag with no newline, and stalls: the failed row names Gemini.
    A judge that exits 1 with `cap reached_at` is a failure, not a cap refusal."""
    root = setup(tmp_path, 'sys.stderr.write("judge: served by %s (api)\\njudge: served by %s (api)"); '
                           'sys.stderr.flush(); time.sleep(30)' % (GEMINI, SONNET), monkeypatch)
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, timeout=1.5) is None
    assert judge_lines(root)[-1]["judge"] == "failed" and judge_lines(root)[-1]["served_by"] == GEMINI
    setup(tmp_path, 'sys.stderr.write("judge: daily spend cap reached_at unavailable\\n"); sys.exit(1)', monkeypatch)
    assert ask(root) is None and judge_lines(root)[-1]["judge"] == "failed"


def test_an_approved_answer_that_names_no_pair_is_dropped(tmp_path, monkeypatch):
    routed(monkeypatch)
    root = setup(tmp_path, 'print(json.dumps({"verdict": "yes"}))', monkeypatch)
    approve(root, SONNET)
    assert ask(root) is None and judge_lines(root)[-1]["judge"] == "unapproved"


def test_a_cap_refusal_keeps_the_plain_behaviour_and_is_logged(tmp_path, monkeypatch):
    root = setup(tmp_path, """\
        sys.stderr.write("judge: daily spend cap reached ($8.00 / $8.00 UTC); try again tomorrow UTC\\n")
        sys.exit(1)""", monkeypatch)
    assert ask(root) is None
    assert judge_lines(root)[-1]["judge"] == "capped"
    st = m.status(root)["loop-detect"]
    assert st["judge"] == {"capped -": 1} and st["acted"] == st["report_only"] == 0


def test_every_served_call_is_logged_with_its_pair(tmp_path, monkeypatch):
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    m.record_replay("loop-detect", "e.json", "2026-12-08", root=root)
    answer = ask(root)
    assert m.decide("loop-detect", "nudge", {"x": 1}, root=root, answer=answer)
    lines = [json.loads(x) for x in (root / m.REPORT_LOG).read_text().splitlines()]
    assert lines[0]["judge"] == "served" and lines[0]["served_by"] == SONNET
    assert lines[1]["acted"] is True and lines[1]["detail"] == {"x": 1, "served_by": SONNET}
    assert m.status(root)["loop-detect"]["judge"] == {"served " + SONNET: 1}


def test_each_pair_keeps_its_own_evidence_and_approval(tmp_path):
    a = approve(tmp_path, SONNET)
    b = approve(tmp_path, GEMINI)
    m.record_replay("loop-detect", "default.json", "2026-12-08", root=tmp_path)
    m.settle_replay("loop-detect", False, b, '{"replay": "failed"}\n', "2026-12-09", root=tmp_path, pair=GEMINI)
    assert m.approved_pairs("loop-detect", tmp_path) == {SONNET} and "passed" in a.read_text()
    assert m.default_approved("loop-detect", tmp_path)       # a pair's failure leaves the default replay alone
    m.withdraw_replay("loop-detect", root=tmp_path)
    assert not m.default_approved("loop-detect", tmp_path) and m.approved_pairs("loop-detect", tmp_path)
    m.settle_replay("loop-detect", False, a, "{}\n", "2026-12-09", root=tmp_path, pair=SONNET)
    assert "loop-detect" not in m.acting_record(tmp_path)


def _replay(tmp_path, monkeypatch, body, replay_fn, *argv):
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    routed(monkeypatch)
    setup(tmp_path, body, monkeypatch)
    (tmp_path / "ev").mkdir(exist_ok=True)
    monkeypatch.setattr(rpl, "ROOT", tmp_path)
    monkeypatch.setattr(rpl, "HERE", tmp_path / "ev")
    monkeypatch.setitem(rpl.REPLAYS, "loop-detect", replay_fn)
    return rpl.main(["loop-detect", *argv])


def _asks_once():
    a = m.ask("loop-detect", "q", [m.excerpt("calls", "x")], SCHEMA, root=None)
    return (a or {}).get("verdict") == "yes", {"answer": a}


def test_a_pinned_replay_settles_only_its_pair(tmp_path, monkeypatch):
    monkeypatch.setattr(m, "ROOT", tmp_path)
    assert _replay(tmp_path, monkeypatch, serving(SONNET), _asks_once, "--record", "--provider", SONNET) == 0
    assert requests(tmp_path)[-1]["providers"] == [{"provider": "anthropic", "model": "claude-sonnet-5-5"}]
    assert m.approved_pairs("loop-detect", tmp_path) == {SONNET}
    assert (tmp_path / "ev" / "loop-detect@anthropic-claude-sonnet-5-5.json").exists()
    assert not m.default_approved("loop-detect", tmp_path)


def test_a_pinned_replay_that_never_reached_its_pair_does_not_pass(tmp_path, monkeypatch):
    monkeypatch.setattr(m, "ROOT", tmp_path)
    rule_only = lambda: (True, {})                                              # noqa: E731 (no judge call)
    assert _replay(tmp_path, monkeypatch, serving(SONNET), rule_only, "--record", "--provider", SONNET) == 1
    other = serving(GEMINI)                                                     # a different pair answered
    assert _replay(tmp_path, monkeypatch, other, _asks_once, "--record", "--provider", SONNET) == 1
    assert m.approved_pairs("loop-detect", tmp_path) == set()
    with pytest.raises(SystemExit):
        _replay(tmp_path, monkeypatch, serving(SONNET), _asks_once, "--provider", "openai/o3")


def test_the_integrator_uses_ask_with_their_own_key_and_order(tmp_path, monkeypatch):
    """The production routes, not a stand-in: pre-read and culprit are real uses, asked with the integrator key."""
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    for use, order in (("pre-read", ["google/gemini-4-neon", "openai/gpt-6.3-astra", SONNET]),
                       ("culprit", ["anthropic/claude-opus-5-5", "openai/gpt-6.3-astra"]),
                       ("integration-read", ["google/gemini-4-neon", "openai/gpt-6.3-astra", SONNET])):
        answer = m.ask(use, "q", [m.excerpt("diff", "x")], SCHEMA, root=root)
        req = requests(root)[-1]
        assert req["key"] == "integrator" and req["use"] == use
        assert ["%s/%s" % (p["provider"], p["model"]) for p in req["providers"]] == order
        assert answer.shape == "report" and not m.decide(use, "merge", root=root, answer=answer)
        assert use in m.status(root)


def test_a_serving_tag_after_long_diagnostics_is_still_read(tmp_path, monkeypatch):
    """The stderr excerpt keeps 4 KB; a tag printed after more than that, and split across writes, still counts."""
    noisy = ('sys.stderr.write("w" * 9000 + "\\n"); sys.stderr.flush()\n'
             'sys.stderr.write("judge: served by anthr"); sys.stderr.flush(); time.sleep(0.05)\n'
             'sys.stderr.write("opic/claude-sonnet-5-5 (api)\\n"); sys.stderr.flush()\n'
             'print(json.dumps({"verdict": "yes"}))\n')
    root = setup(tmp_path, noisy, monkeypatch)
    assert ask(root).served == SONNET
    capped = ('sys.stderr.write("w" * 9000 + "\\n")\n'
              'sys.stderr.write("judge: daily spend cap reached ($8.00)\\n"); sys.exit(1)\n')
    setup(tmp_path, capped, monkeypatch)
    assert ask(root) is None and judge_lines(root)[-1]["judge"] == "capped"


def test_tag_lines_keep_only_the_protocol_lines():
    t = m._TagLines()
    t.feed(b"judge: " + b"x" * 2000 + b"\njudge: served by a/b (api)\n" + b"noise\n" * 10)
    assert t.result() == ("a/b", False)
    for _ in range(100):                                    # other prefixed output never pushes a tag out
        t.feed(b"judge: diagnostic line\njudge: served by a/b (cache)\n")
    t.feed(b"judge: daily spend cap reached ($8)")           # the last line, no newline
    assert t.result() == ("a/b", False)                      # no EOF yet: the unterminated cap line waits
    t.close()
    assert t.result() == ("a/b", True) and len(t.lines) == 2


def test_the_tag_framer_reads_the_same_however_the_stream_is_split():
    """The framing class, not single cases: every stream is fed whole, split into two reads at every byte, and one
    byte at a time, and must give the same (pair, capped) each way."""
    tag = b"judge: served by openai/gpt-6.3-astra (api)"
    cap = b"judge: daily spend cap reached (" + b"$" * (512 - 33) + b")"
    assert len(cap) == 512
    cases = [
        (tag + b"\n", ("openai/gpt-6.3-astra", False)),
        (tag + b"\r\n", ("openai/gpt-6.3-astra", False)),
        (tag, ("openai/gpt-6.3-astra", False)),                        # cut by EOF, no CR
        (tag + b"\r", ("", False)),                                    # a CR not ended by LF is content
        (tag + b"\njudge: served bytes: 72\n", ("openai/gpt-6.3-astra", False)),
        (tag + b"\njudge: served bytes " + b"z" * 600 + b"\n", ("openai/gpt-6.3-astra", False)),
        (tag + b"\njudge: served by\n", ("", False)),
        (tag + b"\njudge: served by " + b"z" * 600 + b"\n", ("", False)),
        (cap + b"\n", ("", True)),
        (cap + b"\r\n", ("", True)),
        (cap[:-1] + b"$)" + b"\n", ("", False)),                        # 513 bytes: no cap line
        (b"judge: daily spend cap reached_at unavailable\n", ("", False)),
        (tag + b"\njudge: served by\r\n", ("", False)),                   # a bare claim, CRLF: the pair is unknown
        (b"judge: daily spend cap reached\r\n", ("", True)),
        (tag + b"\njudge: diagnostic\njudge: served\n\n", ("openai/gpt-6.3-astra", False)),
        # A later claim with another separator after `by` is still a claim: malformed, so the pair is unknown and
        # never the earlier pair's (a tab, a colon, a CR inside the line).
        (tag + b"\njudge: served by\tgoogle/gemini-4-neon (api)\n", ("", False)),
        (tag + b"\njudge: served by:google/gemini-4-neon (api)\n", ("", False)),
        (tag + b"\njudge: served by\rgoogle/gemini-4-neon (api)\n", ("", False)),
        (b"judge: daily spend cap reached\t(2 USD)\n", ("", True)),
    ]
    # Each case also mid-stream, between other lines, so the bulk scan (not only the edge framing) reads it.
    cases += [(b"x\n" + stream + b"y\n", want) for stream, want in cases if stream.endswith(b"\n")]
    for stream, want in cases:
        splits = [[stream]] + [[stream[:i], stream[i:]] for i in range(1, len(stream))]
        splits.append([stream[i:i + 1] for i in range(len(stream))])
        for reads in splits:
            t = m._TagLines()
            for r in reads:
                t.feed(r)
            t.close()
            assert t.result() == want, (stream[-40:], [len(r) for r in reads][:3])
    # Without EOF an unterminated last line never counts: the last whole claim stands.
    t = m._TagLines()
    t.feed(tag + b"\njudge: served by google/gemini-4-neon (api)")
    assert t.result() == ("openai/gpt-6.3-astra", False)


def test_short_diagnostic_lines_cost_no_more_than_one_long_one(tmp_path):
    """4 MiB of short diagnostic lines, bare and `judge: `-prefixed, then the answer, inside a one-second budget: the
    framer scans complete lines in bulk and frames only possible protocol lines, so the answer stands."""
    for line in (b"\\n", b"judge: diagnostic\\n"):
        judge = [sys.executable, "-c", "import sys; sys.stdin.read(); "
                 "sys.stderr.buffer.write(b'%s' * ((4 << 20) // %d)); "
                 "sys.stderr.flush(); sys.stdout.write('{}')" % (line.decode(), len(line) - 1)]
        got = m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 1.0)
        assert got is not None and got[1] == b"{}", line


def test_a_timeout_only_call_shares_its_budget_with_the_fallback_note(tmp_path, monkeypatch):
    """No absolute deadline, a 1.5 s timeout, and a judge that answers on the fallback (exit 3) after about 1.2 s:
    the note gets only what is left of the 1.5 s, never a fresh 20 s."""
    root = setup(tmp_path, 'time.sleep(1.2); print(json.dumps({"verdict": "no"})); '
                           'sys.stderr.write("judge: switched\\n"); sys.exit(3)', monkeypatch)
    budgets = []
    monkeypatch.setattr(m, "_tell_operator", lambda line, timeout=20: budgets.append(timeout) or True)
    assert m.ask("loop-detect", "q", [m.excerpt("e", "x")], SCHEMA, root=root, timeout=1.5) == {"verdict": "no"}
    assert budgets and all(b < 0.5 for b in budgets)


def test_the_drain_after_exit_stops_at_the_deadline(tmp_path):
    """The judge exits at once while a writer in its own session keeps refilling stderr: the drain stops at the
    budget instead of reading for as long as the writer runs. The writer is bounded (`timeout 5`) and dies of
    SIGPIPE once the pipe is closed."""
    judge = ["sh", "-c", "setsid timeout 5 yes >&2 & sleep 0.05; printf '{}'"]
    started = time.monotonic()
    m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 0.5)
    assert time.monotonic() - started < 2.0


def test_status_reads_the_approvals_once_and_streams_its_logs(tmp_path, monkeypatch):
    """One approval snapshot serves every use's flag, and the log is counted row by row (a row that is not an object
    is skipped, not fatal)."""
    (tmp_path / m.REPORT_LOG).parent.mkdir(parents=True, exist_ok=True)
    (tmp_path / m.REPORT_LOG).write_text('[1]\n{"use": "loop-detect", "acted": true, "at": "t"}\n')
    reads = []
    real = m.acting_record
    monkeypatch.setattr(m, "acting_record", lambda root=None: reads.append(1) or real(root))
    st = m.status(tmp_path)
    assert len(reads) == 1 and st["loop-detect"]["acted"] == 1


def test_a_writer_outside_the_group_never_costs_an_answer_delivered_in_time(tmp_path, monkeypatch):
    """The judge prints its answer and exits while something outside its group still holds its pipes, and from the
    group signal on every read returns as much as it asks for (a writer that refills faster than the drain reads):
    the drain reads only what was buffered at the exit, so the answer returns at once, not at the deadline."""
    refilling = []
    real_group_signal, real_read = m.os.killpg, m.os.read

    def group_signal(pid, signo):
        refilling.append(1)
        real_group_signal(pid, signo)

    monkeypatch.setattr(m.os, "killpg", group_signal)
    monkeypatch.setattr(m.os, "read", lambda fd, n: b"x" * n if refilling else real_read(fd, n))
    # The answer at the exit, and the answer read well before it (nothing written after the exit may join it).
    for tail in ("sleep 0.05; printf '{}'", "printf '{}'; sleep 0.3"):
        refilling.clear()
        judge = ["sh", "-c", "setsid timeout 5 sleep 5 & " + tail]    # the sleeper holds stdout and stderr
        started = time.monotonic()
        got = m._run_judge(judge, b"", str(tmp_path), dict(os.environ), 3.0)
        elapsed = time.monotonic() - started
        assert refilling, ("the drain path ran", tail)
        assert got is not None and got[1] == b"{}" and elapsed < 1.5, (tail, got and got[:2], elapsed)
    monkeypatch.undo()


def test_the_framer_frames_only_possible_protocol_lines(monkeypatch):
    """Inside a read, only claim and cap lines reach _end(); `judge: ` diagnostics are skipped by the bulk scan, so
    their cost does not depend on a Python step per line. The edge lines of each read are always framed."""
    calls = []
    real = m._TagLines._end
    monkeypatch.setattr(m._TagLines, "_end", lambda self, by_lf: calls.append(1) or real(self, by_lf))
    t = m._TagLines()
    t.feed(b"x\n" + b"judge: diagnostic\n" * 10000 + b"judge: served by openai/gpt-6.3-astra (api)\n" + b"y\n")
    t.close()
    assert len(calls) <= 4 and t.result() == ("openai/gpt-6.3-astra", False), len(calls)


def test_a_sigterm_during_the_post_exit_drain_ends_the_call_promptly(tmp_path):
    """The judge exits while a bounded sleeper in its own session still holds stderr, so the post-exit drain runs; a
    SIGTERM lands as it starts (at the group kill) and every read from then on returns data, as output that never
    runs dry would. With most of a 60 s budget left, the drain leaves at once and the caller ends by SIGTERM."""
    import signal as sig
    script = tmp_path / "caller.py"
    script.write_text(textwrap.dedent("""\
        import os, signal, sys
        sys.path.insert(0, %r)
        import mechanics
        draining = []
        real_killpg, real_read = mechanics.os.killpg, mechanics.os.read
        def killpg(pid, signo):
            if not draining:                  # before the real call: the group may be gone, and that raises
                draining.append(1)
                os.kill(os.getpid(), signal.SIGTERM)
            real_killpg(pid, signo)
        def read(fd, n):
            return b"judge: diagnostic\\n" * 64 if draining else real_read(fd, n)
        mechanics.os.killpg, mechanics.os.read = killpg, read
        judge = ["sh", "-c", "setsid timeout 8 sleep 8 >&2 & sleep 0.05; printf '{}'"]
        mechanics._run_judge(judge, b"", %r, dict(os.environ), 60)
        print("not terminated")
        """ % (str(REPO / "scripts"), str(tmp_path))))
    started = time.monotonic()
    done = subprocess.run([sys.executable, str(script)], capture_output=True, text=True, timeout=30,
                          start_new_session=True)
    assert done.returncode == -sig.SIGTERM and "not terminated" not in done.stdout, (done.returncode, done.stderr)
    assert time.monotonic() - started < 4, "the recorded signal ended the drain"


def test_a_tag_followed_by_many_prefixed_diagnostics_is_still_read(tmp_path, monkeypatch):
    body = ('sys.stderr.write("w" * 5000 + "\\n")\n'
            'sys.stderr.write("judge: served by anthropic/claude-sonnet-5-5 (api)\\n")\n'
            'sys.stderr.write("judge: diagnostic\\n" * 40)\n'
            'print(json.dumps({"verdict": "yes"}))\n')
    root = setup(tmp_path, body, monkeypatch)
    assert ask(root).served == SONNET
    capped = ('sys.stderr.write("w" * 5000 + "\\n")\n'
              'sys.stderr.write("judge: daily spend cap reached ($8.00)\\n")\n'
              'sys.stderr.write("judge: diagnostic\\n" * 40); sys.exit(1)\n')
    setup(tmp_path, capped, monkeypatch)
    assert ask(root) is None and judge_lines(root)[-1]["judge"] == "capped"


def test_the_smart_exit_replay_counts_its_sorting_under_smart_exit(monkeypatch):
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    seen = []
    monkeypatch.setattr(rpl, "replay_exit", lambda pin, log_as=None: seen.append(log_as) or (True, []))
    monkeypatch.setattr(rpl.rp, "load_pin", lambda: {})
    rpl.replay_smart_exit()
    assert seen == ["smart-exit"]
    sys.path.insert(0, str(REPO / "scripts"))
    import review_gates as g
    got = {}
    monkeypatch.setattr(g, "stop_findings", lambda receipts, pin: [{"level": "P2", "title": "t", "body": "b"}])
    monkeypatch.setattr(g, "classify", lambda *a, **k: got.update(k) or None)
    g._with_exit({"todo": "t.md", "section": 1}, [], {}, ".", context=[], log_as="smart-exit")
    assert got.get("log_as") == "smart-exit"


def test_a_cap_classification_is_counted_under_smart_exit(tmp_path, monkeypatch):
    """At the cap the classification decides only the smart exit: its call is counted there, still asked as the
    spiral detector's request (its replay and the judge's cache key)."""
    sys.path.insert(0, str(REPO / "scripts"))
    import review_spawn as rs
    seen = {}

    def classify(*a, **k):
        seen.update(k)
        return None
    monkeypatch.setattr(rs.review_gates, "classify", classify)
    monkeypatch.setattr(rs.review_gates, "exit_context", lambda *a, **k: ())
    rs._cap_sort(tmp_path, None, "todo/x.md", 1, [("t", "P2", "", "", "b", "r")], None, None)
    assert seen.get("log_as") == "smart-exit"
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    m.ask("spiral-detector", "q", [m.excerpt("f", "x")], SCHEMA, root=root, log_as="smart-exit")
    assert requests(root)[-1]["use"] == "spiral-detector"
    st = m.status(root)
    assert st["smart-exit"]["judge"] == {"served " + SONNET: 1} and "judge" not in st["spiral-detector"]


def test_a_pair_withdrawn_between_ask_and_decide_does_not_act(tmp_path, monkeypatch):
    routed(monkeypatch)
    root = setup(tmp_path, serving(SONNET), monkeypatch)
    approve(root, SONNET)
    approve(root, GEMINI)
    answer = ask(root)
    assert answer.shape == "approved" and answer.served == SONNET
    m.settle_replay("loop-detect", False, root / "ev-x.json", "{}\n", "2026-12-08", root=root, pair=SONNET)
    assert m.approved_pairs("loop-detect", root) == {GEMINI}
    assert not m.decide("loop-detect", "nudge", root=root, answer=answer)
    last = [json.loads(x) for x in (root / m.REPORT_LOG).read_text().splitlines()][-1]
    assert last["acted"] is False and last["detail"]["served_by"] == SONNET
