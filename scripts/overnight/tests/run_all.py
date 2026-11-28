#!/usr/bin/env python3
"""Parallel runner for overnight-runner control-plane tests."""

import ast
import concurrent.futures
import os
import pathlib
import re
import signal
import subprocess
import sys
import threading
import tokenize

_GIT_ENV_KEYS = (
    "GIT_INDEX_FILE", "GIT_DIR", "GIT_WORK_TREE", "GIT_PREFIX", "GIT_OBJECT_DIRECTORY",
    "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_AUTHOR_DATE", "GIT_COMMITTER_DATE", "GIT_EDITOR",
)
_OPT_OUT_RE = re.compile(r"^(SKIP_|ATTENDED_REPAIR_OVERRIDE$|CODEX_FLAG_OVERRIDE$)")
_PYTEST_SUMMARY_RE = re.compile(r"^\d+ (?:passed|skipped)")


def _scrub_env() -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if k not in _GIT_ENV_KEYS}
    cleared = sorted(k for k in list(env) if _OPT_OUT_RE.match(k))
    for k in cleared:
        env.pop(k, None)
    if cleared:
        print(f"run-all: cleared inherited opt-out env before gate tests: {' '.join(cleared)}", file=sys.stderr)
    return env


def uncalled_tests(path: pathlib.Path) -> list[str]:
    with tokenize.open(path) as fh:
        tree = ast.parse(fh.read(), filename=str(path))
    tests = [(i, n.name) for i, n in enumerate(tree.body)
             if isinstance(n, ast.FunctionDef) and n.name.startswith("test_")]
    main_idx = next((i for i, n in enumerate(tree.body)
                     if isinstance(n, ast.If) and "__main__" in ast.unparse(n.test)), None)
    def _calls(node: ast.AST) -> set[str]:
        return {n.func.id for n in ast.walk(node)
                if isinstance(n, ast.Call) and isinstance(n.func, ast.Name)}

    called: set[str] = set()
    if main_idx is not None:
        block = tree.body[main_idx]
        called |= _calls(block)
        if "globals()" in ast.unparse(block):
            called |= {name for i, name in tests if i < main_idx}
    for n in tree.body:
        if isinstance(n, ast.Expr):
            called |= _calls(n)
    return [name for i, name in tests if name not in called or (main_idx is not None and i > main_idx)]


def _kill_pg(pgid: int, sig: int) -> None:
    try:
        os.killpg(pgid, sig)
    except (ProcessLookupError, PermissionError):
        pass


def main() -> int:
    here = pathlib.Path(__file__).resolve().parent
    repo = here.parent.parent.parent
    env = _scrub_env()
    env["CLAUDE_PROJECT_DIR"] = str(repo)
    os.chdir(repo)

    if not (repo / "build/todo-cache.json").is_file():
        print("run-all: build/todo-cache.json absent -- building it (suite precondition)")
        rc = subprocess.run(
            ["bash", str(repo / "scripts/todo-graph/build-and-validate.sh"), "--keep-cache"],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
        ).returncode
        if rc != 0:
            print("run-all: cache build FAILED -- dependent tests will report it")

    has_pytest = subprocess.run(
        ["python3", "-c", "import pytest"], env=env,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode == 0
    files = sorted(p for p in here.glob("test_*.py") if p.is_file())
    if not files:
        print("== overnight-runner test suite ==")
        print(f"run-all: no test files found under {here}", file=sys.stderr)
        print("== 0 passed, 0 failed ==")
        return 1

    raw_jobs = env.get("RUN_ALL_JOBS", "").strip()
    jobs = int(raw_jobs) if raw_jobs.isdigit() and int(raw_jobs) > 0 else min(max(os.cpu_count() or 1, 1), 3)
    raw_to = env.get("RUN_ALL_TIMEOUT", "600").strip()
    timeout = float(raw_to) if raw_to.replace(".", "", 1).isdigit() and float(raw_to) > 0 else 600.0

    cancel_event = threading.Event()
    launch_lock = threading.Lock()
    active_pgids: set[int] = set()
    killed_pgids: set[int] = set()
    cancel_sig = [0]

    def _on_signal(signum: int, _frame) -> None:
        if cancel_sig[0] == 0:
            cancel_sig[0] = signum
        cancel_event.set()

    signal.signal(signal.SIGINT, _on_signal)
    signal.signal(signal.SIGTERM, _on_signal)

    def _run_child(cmd: list[str]) -> tuple[int, str]:
        with launch_lock:
            if cancel_event.is_set():
                return 128 + (cancel_sig[0] or signal.SIGTERM), ""
            proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, errors="replace", env=env, start_new_session=True,
            )
            active_pgids.add(proc.pid)
        try:
            out, _ = proc.communicate(timeout=timeout)
            return proc.returncode or 0, out
        except subprocess.TimeoutExpired:
            with launch_lock:
                first_kill = proc.pid not in killed_pgids
                killed_pgids.add(proc.pid)
            if first_kill:
                _kill_pg(proc.pid, signal.SIGTERM)
            try:
                out, _ = proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                _kill_pg(proc.pid, signal.SIGKILL)
                out, _ = proc.communicate()
            return 124, f"{out}\nrun-all: timed out after {timeout}s\n"
        finally:
            _kill_pg(proc.pid, signal.SIGKILL)
            with launch_lock:
                active_pgids.discard(proc.pid)

    def _run_file(path: pathlib.Path) -> tuple[str, bool, str, str]:
        try:
            extra = uncalled_tests(path)
        except (OSError, SyntaxError) as exc:
            return path.name, False, "", f"uncalled_tests failed: {exc}\n"
        if not extra:
            rc, out = _run_child(["python3", str(path)])
            return path.name, rc == 0, "", out
        if not has_pytest:
            return f"{path.name} (holds tests only pytest runs; pytest is not installed)", False, "", ""
        rc1, out1 = _run_child(["python3", str(path)])
        if rc1 != 0:
            return path.name, False, "", out1
        targets = [f"{path}::{name}" for name in extra]
        rc2, out2 = _run_child(["python3", "-m", "pytest", "-q", "-p", "no:cacheprovider", *targets])
        out = f"{out1}{out2}" if out1 and out2 else (out2 or out1)
        summary = ""
        if rc2 == 0:
            matches = [ln for ln in out2.splitlines() if _PYTEST_SUMMARY_RE.match(ln)]
            if matches:
                summary = re.sub(r" in [0-9.]+s.*$", "", matches[-1])
        return path.name, rc2 == 0, summary, out

    results: dict[pathlib.Path, tuple[str, bool, str, str]] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        future_map = {pool.submit(_run_file, p): p for p in files}
        pending = set(future_map)
        while pending:
            done, pending = concurrent.futures.wait(pending, timeout=0.05)
            for fut in done:
                results[future_map[fut]] = fut.result()
            if cancel_event.is_set():
                for fut in list(pending):
                    fut.cancel()
                with launch_lock:
                    to_kill = [pg for pg in active_pgids if pg not in killed_pgids]
                    killed_pgids.update(to_kill)
                for pg in to_kill:
                    _kill_pg(pg, signal.SIGTERM)
                break
        if cancel_event.is_set():
            return 128 + (cancel_sig[0] or signal.SIGTERM)

    print("== overnight-runner test suite ==")
    passed = failed = 0
    for p in files:
        label, ok, summary, out = results[p]
        if ok:
            print(f"  ok   {label} (pytest: {summary})" if summary else f"  ok   {label}")
            passed += 1
        else:
            print(f"  FAIL {label}")
            for line in out.rstrip("\n").splitlines():
                print(f"       | {line}")
            failed += 1
    print(f"== {passed} passed, {failed} failed ==")
    return 0 if failed == 0 and passed > 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
