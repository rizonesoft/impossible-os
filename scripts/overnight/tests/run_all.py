#!/usr/bin/env python3
"""Parallel runner for overnight-runner control-plane tests."""

import ast
import concurrent.futures
import contextlib
import os
import pathlib
import re
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
import tokenize

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]))
import clean_tmp  # noqa: E402  (scripts/clean_tmp.py)

_GIT_ENV_KEYS = frozenset("GIT_INDEX_FILE GIT_DIR GIT_WORK_TREE GIT_PREFIX GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_AUTHOR_DATE GIT_COMMITTER_DATE GIT_EDITOR".split())
_OPT_OUT_RE = re.compile(r"^(SKIP_|ATTENDED_REPAIR_OVERRIDE$|CODEX_FLAG_OVERRIDE$)")
# The live run's own identity. A suite started from inside the run (a commit or push hook, the runner checking
# its own work) inherits these, and TMUX also points a test at the operator's real tmux server.
# RUN_MAIN_LOCK names the live runner lock: inherited, a fixture's run.sh takes the real lock instead of its
# own, so a test that holds its own lock never makes it wait (the autostart test failed so on 2026-12-05).
SESSION_ENV_KEYS = frozenset(
    "OVERNIGHT_SEQUENCER_RUN TMUX TMUX_PANE RUN_ENGINE RUN_MAIN_LOCK"
    " CODEX_REVIEWER_DISPATCH IMPOSSIBLE_OS_PUSH_WAIT_DIR".split())


def is_session_key(key: str) -> bool:
    """True for a variable that carries the live run's identity into a suite."""
    return key in SESSION_ENV_KEYS
_PYTEST_FINAL_RE = re.compile(r"^(\d+ [a-z][a-z ]*?(?:, \d+ [a-z][a-z ]*?)*) in [0-9.]+s")
_PYTEST_PLURAL = {"warning": "warnings", "error": "errors"}


def batch_counts(out: str) -> list[tuple[int, str]]:
    """The (count, outcome) pairs of a pytest -q run's final summary line, plural outcomes merged
    ("1 warning" and "2 warnings" count together). Empty when the output has no such line."""
    finals = [m.group(1) for ln in out.splitlines() if (m := _PYTEST_FINAL_RE.match(ln.strip()))]
    if not finals:
        return []
    pairs = [part.split(" ", 1) for part in finals[-1].split(", ")]
    return [(int(n), _PYTEST_PLURAL.get(w, w)) for n, w in pairs]
_MAX_OUT_BYTES = 262144


def private_state_home() -> str:
    """A fresh XDG_STATE_HOME, removed when this process exits. The suites never see the live run's
    records and push lock under ~/.local/state."""
    import atexit
    import shutil
    path = tempfile.mkdtemp(prefix="overnight-tests-state-")
    atexit.register(shutil.rmtree, path, True)
    return path


def _scrub_env() -> dict[str, str]:
    cleared = sorted(k for k in os.environ if k not in _GIT_ENV_KEYS and (_OPT_OUT_RE.match(k) or is_session_key(k)))
    env = {k: v for k, v in os.environ.items() if k not in _GIT_ENV_KEYS and k not in cleared}
    if cleared:
        print(f"run-all: cleared inherited opt-out env before gate tests: {' '.join(cleared)}", file=sys.stderr)
    env["XDG_STATE_HOME"] = private_state_home()
    return env


def uncalled_tests(path: pathlib.Path) -> list[str]:
    with tokenize.open(path) as fh:
        tree = ast.parse(fh.read(), filename=str(path))
    tests = [(i, n.name) for i, n in enumerate(tree.body) if isinstance(n, ast.FunctionDef) and n.name.startswith("test_")]
    main_idx = next((i for i, n in enumerate(tree.body) if isinstance(n, ast.If) and "__main__" in ast.unparse(n.test)), None)
    called: set[str] = set()
    if main_idx is not None:
        blk = tree.body[main_idx]
        called |= {n.func.id for n in ast.walk(blk) if isinstance(n, ast.Call) and isinstance(n.func, ast.Name)}
        called |= {name for i, name in tests if i < main_idx} if "globals()" in ast.unparse(blk) else set()
    called |= {x.func.id for n in tree.body if isinstance(n, ast.Expr)
               for x in ast.walk(n) if isinstance(x, ast.Call) and isinstance(x.func, ast.Name)}
    if main_idx is not None and "pytest.main" in ast.unparse(tree.body[main_idx]):
        return []  # the script hands the whole file to pytest: one run covers every test
    return [name for i, name in tests if name not in called or (main_idx is not None and i > main_idx)]


def _kill_pg(pgid: int, sig: int) -> None:
    with contextlib.suppress(ProcessLookupError, PermissionError):  # the group is already gone
        os.killpg(pgid, sig)


def _kill_tagged(tag: bytes) -> None:
    """Kill every process whose RUN_ALL_CHILD list (ancestors' tags kept) holds TAG, setsid fixtures included."""
    for env_file in pathlib.Path("/proc").glob("[0-9]*/environ"):
        with contextlib.suppress(OSError, ValueError):  # gone already, or another user's: not ours
            if any(e.startswith(b"RUN_ALL_CHILD=") and tag in e[14:].split(b":") for e in env_file.read_bytes().split(b"\0")):
                os.kill(int(env_file.parent.name), signal.SIGKILL)


def _append_capped(buf: bytearray, data: bytes, truncated: list[bool]) -> None:
    buf.extend(data)
    if len(buf) > _MAX_OUT_BYTES:
        del buf[:-_MAX_OUT_BYTES]
        truncated[0] = True


def _drain_pipe(fd: int, buf: bytearray, truncated: list[bool], limit_secs: float) -> bool:
    end = time.monotonic() + limit_secs
    while time.monotonic() < end and select.select([fd], [], [], 0.02)[0]:
        data = os.read(fd, 65536)
        if not data:
            return False
        _append_capped(buf, data, truncated)
    return True


def _cache_unusable(repo: pathlib.Path) -> str | None:
    """Why the tree's TODO-graph cache cannot serve the suites ("absent", "stale", ...), or None when it can: the
    readers' own validator decides, under its most permissive profile."""
    cache = repo / "build/todo-cache.json"
    if not cache.is_file():
        return "absent"
    sys.path.insert(0, str(repo / "scripts/todo-graph"))
    try:
        import cache_schema
        cache_schema.load_and_validate(cache, repo / "todo", profile=cache_schema.PROFILE_SECTIONS)
    except ImportError:
        return None                                # fail-direction: the readers report their own refusal
    except cache_schema.CacheSchemaError as exc:
        return f"unusable ({exc.reason})"
    finally:
        sys.path.pop(0)
    return None


def second_run_files(failed: list[pathlib.Path], results: dict) -> list[pathlib.Path]:
    """The failed files that get one more run, alone. Only on an overloaded host (the 1-minute load above twice its
    CPUs), only when at most three failed, and never one that timed out: on 2026-12-20, at loads of 19 to 41 on 6 CPUs,
    three pushes in a row were each refused by a different timing check. A real defect fails both runs; one that fails
    only under load is printed as RERUN, never hidden."""
    if os.getloadavg()[0] <= 2 * (os.cpu_count() or 1) or len(failed) > 3:
        return []
    return [p for p in failed if "\nrun-all: timed out after " not in results[p][3]]


def main() -> int:
    here, repo = pathlib.Path(__file__).resolve().parent, pathlib.Path(__file__).resolve().parents[3]
    env = {**_scrub_env(), "CLAUDE_PROJECT_DIR": str(repo)}
    # The receipts are this run's alone: a test that starts a suite of its own over scratch files neither reads
    # nor writes them.
    receipts_file = env.pop("RUN_ALL_RECEIPTS", "")
    os.chdir(repo)
    why = _cache_unusable(repo)
    if why:
        # Absent or stale alike: a rebase or pull that brings TODO edits leaves the cache stale, and the suites
        # that run the cache readers on this tree would then fail on the tree's state, not on what they test.
        print(f"run-all: build/todo-cache.json {why} -- building it (suite precondition)")
        rc_c = subprocess.run(["bash", str(repo / "scripts/todo-graph/build-and-validate.sh"), "--keep-cache"],
                              env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False).returncode
        if rc_c != 0:
            print("run-all: cache build FAILED -- dependent tests will report it")
    has_pytest = subprocess.run(["python3", "-c", "import pytest"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False).returncode == 0
    files = sorted(p for p in here.glob("test_*.py") if p.is_file())
    if not files:
        print("== overnight-runner test suite ==\n== 0 passed, 0 failed ==")
        print(f"run-all: no test files found under {here}", file=sys.stderr)
        return 1
    raw_jobs, raw_to = env.get("RUN_ALL_JOBS", "").strip(), env.get("RUN_ALL_TIMEOUT", "600").strip()
    jobs = int(raw_jobs) if raw_jobs.isdigit() and int(raw_jobs) > 0 else min(max(os.cpu_count() or 1, 1), 3)
    timeout = float(raw_to) if raw_to.replace(".", "", 1).isdigit() and float(raw_to) > 0 else 600.0
    # A file's pytest tests run in batches of `chunk`, each its own child under `timeout`: the timeout guards a hang,
    # and a file that grows past it (one held 120 tests in 680 s on 2026-12-13) must not fail whole.
    raw_chunk = env.get("RUN_ALL_CHUNK", "").strip()
    chunk = int(raw_chunk) if raw_chunk.isascii() and raw_chunk.isdigit() and 0 < len(raw_chunk) <= 6 and int(raw_chunk) > 0 else 25
    lock, active_pgids, killed_pgids, cancel_sig, seq = threading.Lock(), set(), set(), [0], iter(range(1 << 30))
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda signum, _f: cancel_sig.__setitem__(0, cancel_sig[0] or signum))

    def _run_child(cmd: list[str]) -> tuple[int, str]:
        with lock:
            if cancel_sig[0]:
                return 128 + cancel_sig[0], ""
            tag = f"{os.getpid()}-{next(seq)}"
            own_tmp = pathlib.Path(tempfile.mkdtemp(prefix="suite-"))   # what the file leaves in it fails the file
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True,
                                    env={**env, "TMPDIR": str(own_tmp), "RUN_ALL_CHILD": ":".join(filter(None, (env.get("RUN_ALL_CHILD"), tag)))})
            active_pgids.add(proc.pid)
        assert proc.stdout is not None
        fd, buf, truncated, pipe_open = proc.stdout.fileno(), bytearray(), [False], True
        deadline, timed_out, cancelled_at, rc = time.monotonic() + timeout, False, 0.0, None
        try:
            while (rc := proc.poll()) is None:
                now = time.monotonic()
                if cancel_sig[0]:
                    cancelled_at = cancelled_at or now
                    if now - cancelled_at >= 2.0:
                        break
                elif now >= deadline:
                    timed_out = True
                    _kill_pg(proc.pid, signal.SIGTERM)
                    pipe_open = _drain_pipe(fd, buf, truncated, 2.0) if pipe_open else False
                    break
                if pipe_open and select.select([fd], [], [], 0.05)[0]:
                    data = os.read(fd, 65536)
                    _append_capped(buf, data, truncated) if data else None
                    pipe_open = bool(data)
                elif not pipe_open:
                    time.sleep(0.05)
            _kill_pg(proc.pid, signal.SIGKILL)
            if pipe_open:
                _drain_pipe(fd, buf, truncated, 0.2)
            if rc is None:
                try:
                    rc = proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    rc = 124 if timed_out else 128 + (cancel_sig[0] or signal.SIGTERM)
        finally:
            _kill_pg(proc.pid, signal.SIGKILL)
            _kill_tagged(tag.encode())
            proc.stdout.close()
            left = clean_tmp.leftovers(own_tmp)
            clean_tmp.remove(own_tmp)
            with lock:
                active_pgids.discard(proc.pid)
        out = ("[run-all: output truncated]\n" if truncated[0] else "") + buf.decode("utf-8", errors="replace")
        if timed_out:
            return 124, f"{out}\nrun-all: timed out after {timeout}s\n"
        return (1, f"{out}\nrun-all: {left}\n") if left and not rc else (rc or 0, out)

    results: dict[pathlib.Path, tuple[str, bool, str, str]] = {}

    def _finish(path: pathlib.Path, script_out: str, batches: list[tuple[int, str]]) -> None:
        """Record PATH's result from its script run and its pytest batches."""
        fails = [out for rc, out in batches if rc != 0]
        if fails:
            results[path] = (path.name, False, "", "".join([script_out, *fails]))
            return
        counts: dict[str, int] = {}
        for _rc, out in batches:
            for num, word in batch_counts(out):
                counts[word] = counts.get(word, 0) + num
        singular = {v: k for k, v in _PYTEST_PLURAL.items()}
        summary = ", ".join(f"{n} {singular.get(w, w) if n == 1 else w}" for w, n in counts.items())
        results[path] = (path.name, True, summary, "")

    def _run_files(paths: list[pathlib.Path], workers: int) -> int:
        """Run PATHS into results; 0, or the exit code of a cancelled suite.

        A file's script runs first, then its pytest batches as separate jobs of the same pool. One file's batches in a
        row held a push for over 40 minutes on 2026-12-23 (224 tests), while the other workers stood idle.
        """
        extras: dict[pathlib.Path, list[str]] = {}
        script_out: dict[pathlib.Path, str] = {}
        got: dict[pathlib.Path, dict[int, tuple[int, str]]] = {}
        want: dict[pathlib.Path, int] = {}
        t0, total, finished = time.monotonic(), len(paths), 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            jobs_of: dict[concurrent.futures.Future, tuple[pathlib.Path, int]] = {}   # the batch number, -1 = the script
            for p in paths:
                try:
                    extras[p] = uncalled_tests(p)
                except (OSError, SyntaxError) as exc:
                    results[p] = (p.name, False, "", f"uncalled_tests failed: {exc}\n")
                    continue
                if extras[p] and not has_pytest:
                    results[p] = (f"{p.name} (holds tests only pytest runs; pytest is not installed)", False, "", "")
                    continue
                jobs_of[pool.submit(_run_child, ["python3", str(p)])] = (p, -1)
            pending = set(jobs_of)
            while pending:
                done, pending = concurrent.futures.wait(pending, timeout=0.05)
                for fut in done:
                    p, n = jobs_of[fut]
                    rc, out = fut.result()
                    if n < 0:
                        if rc != 0 or not extras[p]:
                            results[p] = (p.name, rc == 0, "", "" if rc == 0 else out)
                        else:
                            script_out[p], got[p] = out, {}
                            starts = range(0, len(extras[p]), chunk)   # every batch runs: an early failure hides none later
                            want[p] = len(starts)
                            for k, i in enumerate(starts):
                                f = pool.submit(_run_child, ["python3", "-m", "pytest", "-q", "-p", "no:cacheprovider",
                                                             *[f"{p}::{name}" for name in extras[p][i:i + chunk]]])
                                jobs_of[f] = (p, k)
                                pending.add(f)
                    else:
                        got[p][n] = (rc, out)
                        if len(got[p]) == want[p]:
                            _finish(p, script_out[p], [got[p][k] for k in range(want[p])])
                    if p in results:
                        finished += 1
                        if results[p][1]:
                            passed_now(p)
                        print(f"run-all: [{finished}/{total}] {time.monotonic() - t0:.0f} s "
                              f"{'ok' if results[p][1] else 'FAILED'} {p.name}", file=sys.stderr, flush=True)
                if cancel_sig[0]:
                    _ = [fut.cancel() for fut in pending]
                    with lock:
                        to_kill = [pg for pg in active_pgids if pg not in killed_pgids]
                        killed_pgids.update(to_kill)
                    for pg in to_kill:
                        _kill_pg(pg, signal.SIGTERM)
                    grace_end = time.monotonic() + 2.0
                    while active_pgids and time.monotonic() < grace_end:
                        time.sleep(0.05)
                    return 128 + cancel_sig[0]   # leaving the pool waits for every thread's group and tag kill
        return 0

    # RUN_ALL_RECEIPTS names the file of receipts: a test file that passed on the same content of all it can reach
    # (reach.py) is not run again. Only the push sets it; a run by hand, or with no readable receipts, runs everything.
    stands: list[pathlib.Path] = []
    if receipts_file:
        sys.path.insert(0, str(here))
        import reach
        receipts, reached = reach.Receipts(pathlib.Path(receipts_file)), reach.Reach(repo)
        keys = {p: reached.key(p.relative_to(repo).as_posix()) for p in files}
        stands = [p for p in files if receipts.stands(p.name, keys[p])]
        files = [p for p in files if p not in stands]
        print(f"run-all: {len(files)} files to run, {len(stands)} passed on the same content", file=sys.stderr, flush=True)

        def passed_now(p: pathlib.Path) -> None:
            receipts.add(p.name, keys[p])
    else:
        def passed_now(p: pathlib.Path) -> None:
            pass

    if rc_cancel := _run_files(files, jobs):
        return rc_cancel
    again = second_run_files([p for p in files if not results[p][1]], results)
    first = {p: results[p][3] for p in again}
    if again and (rc_cancel := _run_files(again, 1)):    # one at a time, with nothing else of this suite running
        return rc_cancel

    print("== overnight-runner test suite ==")
    passed = failed = 0
    for p in files:
        label, ok, summary, out = results[p]
        if p in first:
            was = "\n".join(f"       | {ln}" for ln in first[p].rstrip("\n").splitlines())
            print(f"  RERUN {label}: failed beside the others on an overloaded host, "
                  f"{'passed' if ok else 'failed again'} alone. First failure:\n{was}")
        passed, failed = passed + int(ok), failed + int(not ok)
        body = "\n".join(f"       | {ln}" for ln in out.rstrip("\n").splitlines())
        ok_line = f"  ok   {label} (pytest: {summary})" if summary else f"  ok   {label}"
        print(ok_line if ok else (f"  FAIL {label}\n{body}" if body else f"  FAIL {label}"))
    for p in stands:
        print(f"  same {p.name}: passed before on the same content, not run")
    also = f", {len(stands)} not run (passed on the same content)" if stands else ""
    print(f"== {passed} passed, {failed} failed{also} ==")
    return 0 if failed == 0 and passed + len(stands) > 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
