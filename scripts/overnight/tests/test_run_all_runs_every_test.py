#!/usr/bin/env python3
"""run-all.sh runs every test a file defines, and a file it cannot run fails.

Until 2026-11-12 a pytest-style file (tests taking tmp_path, no __main__ runner) was
run with plain python3, which defines its tests and exits 0: test_review_pin.py and
test_three_pass_gate.py passed the suite with no assertion run.
"""
import os
import pathlib
import shutil
import subprocess
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
FAILING_PYTEST_STYLE = "def test_x(tmp_path):\n    assert False, 'ran'\n"
PASSING_PYTEST_STYLE = "def test_x(tmp_path):\n    assert tmp_path.exists()\n"
PLAIN = 'def test_x():\n    assert True\n\n\nif __name__ == "__main__":\n    test_x()\n'


def _suite(files, path=None, env_extra=None, load=0.0):
    """Run the suite over FILES at a stated host LOAD, written into its copy: no variable can claim a load."""
    with tempfile.TemporaryDirectory() as d:
        tests = pathlib.Path(d) / "a/b/c"
        tests.mkdir(parents=True)
        (pathlib.Path(d) / "build").mkdir()
        (pathlib.Path(d) / "build/todo-cache.json").write_text("{}")  # skip the cache precondition
        shutil.copy(HERE / "run-all.sh", tests / "run-all.sh")
        shutil.copy(HERE.parents[1] / "clean_tmp.py", tests.parents[1] / "clean_tmp.py")
        source = (HERE / "run_all.py").read_text()
        assert source.count("os.getloadavg()[0]") == 1
        (tests / "run_all.py").write_text(source.replace("os.getloadavg()[0]", str(float(load))))
        for name, body in files.items():
            (tests / name).write_text(body)
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        if path is not None:
            env["PATH"] = path
        if env_extra is not None:
            env.update(env_extra)
        return subprocess.run(["bash", str(tests / "run-all.sh")], capture_output=True, text=True,
                              timeout=120, env=env)


def test_refusal_a_failing_pytest_style_test_fails_the_suite():
    done = _suite({"test_a.py": FAILING_PYTEST_STYLE, "test_b.py": PLAIN})
    assert done.returncode != 0 and "FAIL test_a.py" in done.stdout, done.stdout
    assert "ok   test_b.py" in done.stdout, done.stdout


def test_refusal_a_fixture_test_after_the_runner_fails_the_suite():
    done = _suite({"test_a.py": PLAIN + "\n\n" + FAILING_PYTEST_STYLE})
    assert done.returncode != 0 and "FAIL test_a.py" in done.stdout, done.stdout


LEGACY_FAILING = ("FAILS = []\n\n\ndef test_x():\n    FAILS.append('x')\n\n\n"
                  'if __name__ == "__main__":\n    test_x()\n    raise SystemExit(1 if FAILS else 0)\n')
FORGOTTEN = ('def test_listed():\n    assert True\n\n\ndef test_forgotten():\n    assert False\n\n\n'
             'if __name__ == "__main__":\n    test_listed()\n')


def test_refusal_a_legacy_check_that_failed_fails_the_suite():
    """Its `__main__` turns collected failures into the exit code; pytest alone would not."""
    done = _suite({"test_a.py": LEGACY_FAILING})
    assert done.returncode != 0 and "FAIL test_a.py" in done.stdout, done.stdout


def test_refusal_a_test_its_runner_does_not_call_still_runs():
    done = _suite({"test_a.py": FORGOTTEN})
    assert done.returncode != 0 and "FAIL test_a.py" in done.stdout, done.stdout
    referenced = FORGOTTEN.replace("    test_listed()\n", "    tests = [test_listed, test_forgotten]\n    test_listed()\n")
    done = _suite({"test_a.py": referenced})  # named in a list, never called
    assert done.returncode != 0 and "FAIL test_a.py" in done.stdout, done.stdout


def test_a_passing_pytest_style_test_passes():
    done = _suite({"test_a.py": PASSING_PYTEST_STYLE})
    assert done.returncode == 0 and "== 1 passed, 0 failed ==" in done.stdout, done.stdout


def test_a_pytest_file_reports_its_test_count():
    """The ok line of a file pytest ran carries pytest's count; a plain file's does not."""
    two = PASSING_PYTEST_STYLE + "\n\ndef test_y(tmp_path):\n    assert tmp_path.is_dir()\n"
    done = _suite({"test_a.py": two, "test_b.py": PLAIN})
    assert done.returncode == 0, done.stdout
    assert "ok   test_a.py (pytest: 2 passed)" in done.stdout, done.stdout
    assert "ok   test_b.py\n" in done.stdout, done.stdout


def test_refusal_without_pytest_such_a_file_fails():
    with tempfile.TemporaryDirectory() as bindir:
        shim = pathlib.Path(bindir) / "python3"  # a python3 that cannot import pytest
        shim.write_text('#!/bin/sh\n[ "$1" = -c ] && case "$2" in *pytest*) exit 1;; esac\nexec /usr/bin/python3 "$@"\n')
        shim.chmod(0o755)
        done = _suite({"test_a.py": PASSING_PYTEST_STYLE}, path=f"{bindir}:/usr/bin:/bin")
        assert done.returncode != 0 and "pytest is not installed" in done.stdout, done.stdout
        done = _suite({"test_a.py": PLAIN + "\n\n" + PASSING_PYTEST_STYLE}, path=f"{bindir}:/usr/bin:/bin")
        assert done.returncode != 0 and "pytest is not installed" in done.stdout, done.stdout
        done = _suite({"test_b.py": PLAIN, "test_c.py": "assert True\n"}, path=f"{bindir}:/usr/bin:/bin")
        assert done.returncode == 0 and "== 2 passed, 0 failed ==" in done.stdout, done.stdout


def test_parallel_jobs_overlap_and_respect_bound():
    with tempfile.TemporaryDirectory() as logdir:
        def _probe(name: str) -> str:
            return (
                "import pathlib, time\n"
                f"d = pathlib.Path({logdir!r})\n"
                f"(d / '{name}.start').write_text(f'{{time.monotonic():.6f}}\\n')\n"
                "time.sleep(0.25)\n"
                f"(d / '{name}.end').write_text(f'{{time.monotonic():.6f}}\\n')\n"
            )

        files = {f"test_{i}.py": _probe(f"p{i}") for i in range(4)}
        done = _suite(files, env_extra={"RUN_ALL_JOBS": "2"})
        assert done.returncode == 0, done.stdout + done.stderr
        assert "== 4 passed, 0 failed ==" in done.stdout, done.stdout
        events = []
        for i in range(4):
            events.append((float((pathlib.Path(logdir) / f"p{i}.start").read_text()), 1))
            events.append((float((pathlib.Path(logdir) / f"p{i}.end").read_text()), -1))
        events.sort(key=lambda item: (item[0], item[1]))
        cur = 0
        peak = 0
        for _, delta in events:
            cur += delta
            peak = max(peak, cur)
        assert peak == 2, f"expected peak concurrency 2, got {peak}"

        for p in pathlib.Path(logdir).glob("*"):
            p.unlink()
        done_serial = _suite(files, env_extra={"RUN_ALL_JOBS": "1"})
        assert done_serial.returncode == 0, done_serial.stdout + done_serial.stderr
        events_s = []
        for i in range(4):
            events_s.append((float((pathlib.Path(logdir) / f"p{i}.start").read_text()), 1))
            events_s.append((float((pathlib.Path(logdir) / f"p{i}.end").read_text()), -1))
        events_s.sort(key=lambda item: (item[0], item[1]))
        cur_s = 0
        peak_s = 0
        for _, delta in events_s:
            cur_s += delta
            peak_s = max(peak_s, cur_s)
        assert peak_s == 1, f"expected serial peak concurrency 1, got {peak_s}"


def test_an_overloaded_host_gives_a_failed_file_one_more_run_and_says_so():
    """2026-12-20: three pushes in a row were refused, each by another timing check, at loads of 19 to 41 on 6 CPUs."""
    with tempfile.TemporaryDirectory() as d:
        seen = pathlib.Path(d) / "seen"
        once = ("import pathlib, sys\n"
                f"p = pathlib.Path({str(seen)!r})\n"
                "n = len(p.read_text()) if p.exists() else 0\n"
                "p.write_text('x' * (n + 1))\n"
                "print('LATE_BY_40_MS')\n"
                "sys.exit(0 if n else 1)\n")
        always = once.replace("sys.exit(0 if n else 1)", "sys.exit(1)")
        busy = 100000

        done = _suite({"test_a.py": once, "test_b.py": PLAIN}, load=busy)
        assert done.returncode == 0 and "== 2 passed, 0 failed ==" in done.stdout, done.stdout
        assert "RERUN test_a.py" in done.stdout and "LATE_BY_40_MS" in done.stdout, done.stdout
        assert len(seen.read_text()) == 2

        seen.unlink()                                     # a real defect fails both runs, and only two are made
        done = _suite({"test_a.py": always}, load=busy)
        assert done.returncode != 0 and "FAIL test_a.py" in done.stdout and "failed again" in done.stdout, done.stdout
        assert len(seen.read_text()) == 2

        seen.unlink()                                     # a host that is not overloaded: the first answer stands
        done = _suite({"test_a.py": once})
        assert done.returncode != 0 and "RERUN" not in done.stdout and len(seen.read_text()) == 1, done.stdout

        broken = {f"test_{i}.py": "raise SystemExit(1)\n" for i in range(4)}   # many at once is no timing check
        done = _suite(broken, load=busy)
        assert done.returncode != 0 and "RERUN" not in done.stdout, done.stdout


def test_a_file_that_timed_out_is_not_run_again():
    done = _suite({"test_a.py": "import time\ntime.sleep(30)\n"}, env_extra={"RUN_ALL_TIMEOUT": "1"}, load=100000)
    assert done.returncode != 0 and "RERUN" not in done.stdout and "timed out after" in done.stdout, done.stdout


def test_refusal_a_file_that_leaves_a_folder_fails_and_nothing_stays():
    """/tmp held 122 GB in 140,000 entries on 2026-12-24, most of it left by tests."""
    leaves = 'import tempfile\n\n\ndef test_x():\n    tempfile.mkdtemp(prefix="left-")\n'
    with tempfile.TemporaryDirectory() as tmp:
        done = _suite({"test_a.py": leaves, "test_b.py": PLAIN}, env_extra={"TMPDIR": tmp})
        assert done.returncode != 0 and "FAIL test_a.py" in done.stdout, done.stdout
        assert "left 1 in its temporary folder: left-" in done.stdout and "ok   test_b.py" in done.stdout, done.stdout
        assert list(pathlib.Path(tmp).iterdir()) == []


def test_empty_inventory_fails():
    done = _suite({})
    assert done.returncode != 0, done.stdout + done.stderr


def test_failing_file_fails_suite_and_reports_output():
    files = {
        "test_fail.py": "import sys\nprint('FAIL_OUTPUT_MARKER')\nsys.exit(1)\n",
        "test_pass.py": PLAIN,
    }
    done = _suite(files, env_extra={"RUN_ALL_JOBS": "2"})
    assert done.returncode != 0, done.stdout
    assert "FAIL test_fail.py" in done.stdout, done.stdout
    assert "FAIL_OUTPUT_MARKER" in done.stdout, done.stdout
    assert "ok   test_pass.py" in done.stdout, done.stdout
    assert "== 1 passed, 1 failed ==" in done.stdout, done.stdout


def test_normal_exit_kills_leftover_child_in_group():
    with tempfile.TemporaryDirectory() as d:
        pid_file = pathlib.Path(d) / "child.pid"
        # Child inherits stdout/stderr so this also proves normal leader exit does not wait for pipe EOF.
        test_src = (
            "import pathlib, subprocess\n"
            "p = subprocess.Popen(['sleep', '60'])\n"
            f"pathlib.Path({str(pid_file)!r}).write_text(str(p.pid))\n"
        )
        done = _suite({"test_bg.py": test_src}, env_extra={"RUN_ALL_JOBS": "1", "RUN_ALL_TIMEOUT": "2"})
        assert done.returncode == 0, done.stdout + done.stderr
        child_pid = int(pid_file.read_text().strip())
        alive = True
        import time
        for _ in range(50):
            try:
                os.kill(child_pid, 0)
            except (ProcessLookupError, PermissionError):
                alive = False
                break
            time.sleep(0.02)
        if alive:
            try:
                os.kill(child_pid, 9)
            except OSError:
                pass
        assert not alive, f"leftover child pid {child_pid} survived normal test exit"


def test_cancel_sigterm_escalates_past_term_ignoring_test_promptly():
    import signal
    import time
    with tempfile.TemporaryDirectory() as d:
        tests = pathlib.Path(d) / "a/b/c"
        tests.mkdir(parents=True)
        (pathlib.Path(d) / "build").mkdir()
        (pathlib.Path(d) / "build/todo-cache.json").write_text("{}")
        shutil.copy(HERE / "run-all.sh", tests / "run-all.sh")
        shutil.copy(HERE.parents[1] / "clean_tmp.py", tests.parents[1] / "clean_tmp.py")
        shutil.copy(HERE / "run_all.py", tests / "run_all.py")
        ready = pathlib.Path(d) / "ready"
        (tests / "test_ignore_term.py").write_text(
            "import os, pathlib, signal, time\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            f"pathlib.Path({str(ready)!r}).write_text(str(os.getpid()))\n"
            "time.sleep(60)\n"
        )
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env["RUN_ALL_JOBS"] = "1"
        env["RUN_ALL_TIMEOUT"] = "600"
        proc = subprocess.Popen(
            ["bash", str(tests / "run-all.sh")],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
        )
        fixture_pid = None
        try:
            dl = time.monotonic() + 10.0
            while not ready.exists() and time.monotonic() < dl:
                time.sleep(0.02)
            assert ready.exists(), "fixture did not start"
            fixture_pid = int(ready.read_text().strip())
            t0 = time.monotonic()
            proc.send_signal(signal.SIGTERM)
            proc.send_signal(signal.SIGINT)
            rc = proc.wait(timeout=10)
            elapsed = time.monotonic() - t0
            assert rc in (130, 143), f"expected signal exit code, got {rc}"
            assert elapsed < 8.0, f"cancel took too long: {elapsed:.2f}s"
            alive = True
            for _ in range(50):
                try:
                    os.kill(fixture_pid, 0)
                except (ProcessLookupError, PermissionError):
                    alive = False
                    break
                time.sleep(0.02)
            assert not alive, f"TERM-ignoring fixture pid {fixture_pid} survived cancel"
        finally:
            if fixture_pid is not None:
                try:
                    os.kill(fixture_pid, signal.SIGKILL)
                except OSError:
                    pass
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)


def test_cancel_kills_a_fixture_that_left_the_test_process_group():
    """A fixture started in its own session (start_new_session, setsid) is outside the test's process
    group; cancelling the runner still stops it, because every test child carries the runner's tag."""
    import signal
    import time
    with tempfile.TemporaryDirectory() as d:
        tests = pathlib.Path(d) / "a/b/c"
        tests.mkdir(parents=True)
        (pathlib.Path(d) / "build").mkdir()
        (pathlib.Path(d) / "build/todo-cache.json").write_text("{}")
        shutil.copy(HERE / "run-all.sh", tests / "run-all.sh")
        shutil.copy(HERE.parents[1] / "clean_tmp.py", tests.parents[1] / "clean_tmp.py")
        shutil.copy(HERE / "run_all.py", tests / "run_all.py")
        ready = pathlib.Path(d) / "fixture.pid"
        (tests / "test_detached.py").write_text(
            "import pathlib, subprocess, time\n"
            "p = subprocess.Popen(['sleep', '120'], start_new_session=True)\n"
            f"pathlib.Path({str(ready)!r}).write_text(str(p.pid))\n"
            "time.sleep(60)\n"
        )
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env.update({"RUN_ALL_JOBS": "1", "RUN_ALL_TIMEOUT": "600"})
        proc = subprocess.Popen(["bash", str(tests / "run-all.sh")], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, env=env)
        fixture_pid = None
        try:
            dl = time.monotonic() + 10.0
            while not ready.exists() and time.monotonic() < dl:
                time.sleep(0.02)
            fixture_pid = int(ready.read_text().strip())
            proc.send_signal(signal.SIGTERM)
            assert proc.wait(timeout=15) in (130, 143)
            gone = False
            for _ in range(100):
                try:
                    os.kill(fixture_pid, 0)
                except ProcessLookupError:
                    gone = True
                    break
                time.sleep(0.02)
            assert gone, f"detached fixture pid {fixture_pid} survived the cancelled run"
        finally:
            if fixture_pid is not None:
                try:
                    os.kill(fixture_pid, signal.SIGKILL)
                except OSError:
                    pass                          # already gone: the assertion above decides the test
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)


def test_an_outer_timeout_stops_an_inner_runners_detached_fixture():
    """The suite runs nested copies of the runner. When the outer one times out a test whose inner runner
    has a detached fixture alive, that fixture still exits: the inner tags keep the outer tag."""
    import time
    with tempfile.TemporaryDirectory() as d:
        inner = pathlib.Path(d) / "inner/a/b/c"
        inner.mkdir(parents=True)
        (pathlib.Path(d) / "inner/build").mkdir()
        (pathlib.Path(d) / "inner/build/todo-cache.json").write_text("{}")
        shutil.copy(HERE / "run-all.sh", inner / "run-all.sh")
        shutil.copy(HERE.parents[1] / "clean_tmp.py", inner.parents[1] / "clean_tmp.py")
        shutil.copy(HERE / "run_all.py", inner / "run_all.py")
        ready = pathlib.Path(d) / "fixture.pid"
        (inner / "test_detached.py").write_text(
            "import pathlib, signal, subprocess, time\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            "p = subprocess.Popen(['sleep', '120'], start_new_session=True)\n"
            f"pathlib.Path({str(ready)!r}).write_text(str(p.pid))\n"
            "time.sleep(60)\n"
        )
        outer_test = (
            "import os, subprocess, sys\n"
            f"sys.exit(subprocess.run(['bash', {str(inner / 'run-all.sh')!r}],\n"
            "                        env={**os.environ, 'RUN_ALL_TIMEOUT': '600'}).returncode)\n"
        )
        done = _suite({"test_outer.py": outer_test}, env_extra={"RUN_ALL_JOBS": "1", "RUN_ALL_TIMEOUT": "4"})
        assert done.returncode != 0
        fixture = int(ready.read_text())
        gone = False
        for _ in range(100):
            try:
                os.kill(fixture, 0)
            except ProcessLookupError:
                gone = True
                break
            time.sleep(0.05)
        if not gone:
            os.kill(fixture, 9)
        assert gone, f"inner detached fixture {fixture} outlived the outer timeout"


def test_a_file_that_hands_itself_to_pytest_runs_once():
    """A __main__ that runs pytest.main([__file__]) already runs every test: no second pytest pass."""
    with tempfile.TemporaryDirectory() as d:
        count = pathlib.Path(d) / "runs"
        body = (
            "import pathlib, pytest\n"
            f"def test_counted(tmp_path):\n    with open({str(count)!r}, 'a') as fh:\n        fh.write('x')\n"
            'if __name__ == "__main__":\n    raise SystemExit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))\n'
        )
        done = _suite({"test_self_pytest.py": body}, env_extra={"RUN_ALL_JOBS": "1"})
        assert done.returncode == 0, done.stdout + done.stderr
        assert count.read_text() == "x", count.read_text()


def test_large_failing_output_is_bounded_and_marked_truncated():
    noisy = (
        "import sys\n"
        "for i in range(4000):\n"
        "    print('X' * 128)\n"
        "print('TAIL_SENTINEL')\n"
        "sys.exit(1)\n"
    )
    done = _suite({"test_noisy.py": noisy}, env_extra={"RUN_ALL_JOBS": "1"})
    assert done.returncode != 0, done.stdout
    assert "[run-all: output truncated]" in done.stdout, done.stdout[:400]
    assert "TAIL_SENTINEL" in done.stdout, done.stdout[-400:]



def test_a_stale_or_unreadable_cache_is_rebuilt_like_an_absent_one():
    """The suite's cache precondition asks the readers' own validator: a cache a rebase left stale is rebuilt
    before the suites run, as an absent one is (2026-12-09: a push gate failed twice on a stale cache)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("run_all_under_test", HERE / "run_all.py")
    ra = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ra)
    repo = HERE.parents[2]
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        (root / "scripts").mkdir()
        (root / "scripts/todo-graph").symlink_to(repo / "scripts/todo-graph")
        (root / "todo").mkdir()
        assert ra._cache_unusable(root) == "absent"
        (root / "build").mkdir()
        (root / "build/todo-cache.json").write_text("not json")
        assert (ra._cache_unusable(root) or "").startswith("unusable"), ra._cache_unusable(root)


if __name__ == "__main__":
    for name, fn in list(globals().items()):
        if name.startswith("test_"):
            fn()
    print("OK")


def test_a_file_longer_than_the_timeout_runs_in_batches_that_each_fit():
    """The per-child timeout bounds a batch of a file's tests, not the whole file.

    On 2026-12-13 one suite grew to 120 tests and 680 s on a loaded host; the
    600 s per-file timeout then killed it on every push with no test failing. A file is run in
    batches of RUN_ALL_CHUNK tests, each under its own timeout, and the counts are summed.
    """
    slow = "import time\n\n\n" + "".join(
        f"def test_{n}(tmp_path):\n    time.sleep(7)\n\n\n" for n in "abc")
    # Together over the timeout, each far under it: a batch's own start took 3 s on a loaded host (2026-12-22).
    done = _suite({"test_slow.py": slow}, env_extra={"RUN_ALL_TIMEOUT": "20", "RUN_ALL_CHUNK": "1"})
    assert done.returncode == 0, done.stdout
    assert "ok   test_slow.py (pytest: 3 passed)" in done.stdout, done.stdout
    hang = "import time\n\n\ndef test_a(tmp_path):\n    time.sleep(30)\n\n\ndef test_b(tmp_path):\n    pass\n"
    done = _suite({"test_hang.py": hang}, env_extra={"RUN_ALL_TIMEOUT": "3", "RUN_ALL_CHUNK": "1"})
    assert done.returncode != 0 and "timed out after 3.0s" in done.stdout, done.stdout


def test_one_files_batches_run_side_by_side_and_progress_is_printed():
    """Two batches of one file meet: each waits for the other's mark, which batches run in a row never see.

    On 2026-12-23 one file of 224 tests ran its nine batches in a row for over 40 minutes, and a push was stopped at its
    60-minute limit with no test failing and no line saying where it was.
    """
    with tempfile.TemporaryDirectory() as d:
        meet = "".join(
            f"def test_{me}(tmp_path):\n    (M / '{me}').touch()\n    end = time.monotonic() + 40\n"
            f"    while not (M / '{other}').exists():\n        assert time.monotonic() < end, 'ran alone'\n"
            "        time.sleep(0.05)\n\n\n" for me, other in ("ab", "ba"))
        body = f"import pathlib\nimport time\nM = pathlib.Path({d!r})\n\n\n" + meet
        done = _suite({"test_meet.py": body}, env_extra={"RUN_ALL_CHUNK": "1", "RUN_ALL_JOBS": "2"})
    assert done.returncode == 0, done.stdout
    assert "ok   test_meet.py (pytest: 2 passed)" in done.stdout, done.stdout
    assert "[1/1]" in done.stdout + (done.stderr or ""), done.stderr


def test_a_failing_batch_does_not_stop_the_later_batches():
    """Every batch runs: a failure in the first still reports a failure in the last."""
    body = ("def test_a(tmp_path):\n    assert False, 'first-batch-ran'\n\n\n"
            "def test_b(tmp_path):\n    assert False, 'last-batch-ran'\n")
    done = _suite({"test_two.py": body}, env_extra={"RUN_ALL_CHUNK": "1"})
    assert done.returncode != 0, done.stdout
    assert "first-batch-ran" in done.stdout and "last-batch-ran" in done.stdout, done.stdout


def test_batch_counts_merge_every_outcome_and_plural():
    import importlib.util
    spec = importlib.util.spec_from_file_location("run_all_mod", HERE / "run_all.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert mod.batch_counts("..x\n1 xfailed in 0.01s\n") == [(1, "xfailed")]
    assert mod.batch_counts("2 passed, 1 warning in 0.2s\n") == [(2, "passed"), (1, "warnings")]
    assert mod.batch_counts("no summary\n") == []
    assert mod.batch_counts("1 passed, 1 subtests passed in 0.03s\n") == [(1, "passed"), (1, "subtests passed")]
    body = ("import pytest, warnings\n\n\ndef test_a(tmp_path):\n    warnings.warn('w')\n\n\n"
            "@pytest.mark.xfail\ndef test_b(tmp_path):\n    assert False\n\n\n"
            "def test_c(tmp_path):\n    warnings.warn('x'); warnings.warn('y')\n")
    done = _suite({"test_mix.py": body}, env_extra={"RUN_ALL_CHUNK": "1"})
    assert done.returncode == 0, done.stdout
    assert "ok   test_mix.py (pytest: 2 passed, 3 warnings, 1 xfailed)" in done.stdout, done.stdout


def test_a_non_ascii_digit_chunk_falls_back_to_the_default():
    done = _suite({"test_a.py": PASSING_PYTEST_STYLE}, env_extra={"RUN_ALL_CHUNK": "²"})
    assert done.returncode == 0 and "== 1 passed, 0 failed ==" in done.stdout, done.stdout


def test_an_overlong_chunk_value_falls_back_to_the_default():
    done = _suite({"test_a.py": PASSING_PYTEST_STYLE}, env_extra={"RUN_ALL_CHUNK": "9" * 4301})
    assert done.returncode == 0 and "== 1 passed, 0 failed ==" in done.stdout, done.stdout
