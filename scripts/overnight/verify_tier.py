#!/usr/bin/env python3
"""verify_tier.py -- the integration checks a set of changed paths needs.

    python3 scripts/overnight/verify_tier.py [--json] [--run] PATH...
    python3 scripts/overnight/verify_tier.py [--json] [--run] --range BASE..HEAD

Every path is one of four tiers, and a set takes the highest of its paths:

    docs     docs/, todo/, gh-pages/, specs/, Markdown outside the machinery directories
    tooling  scripts/, .claude/, .githooks/, .conclave/, .agents/, .github/, tests/ and host config files
    product  src/, include/, user/, tools/, resources/, the Makefile, and the scripts and data the build
             and the product checks read
    boot     BOOT_PATHS: the kernel and boot surface, and what only the smoke matrix exercises

A path no rule names is `boot`: a new top-level directory gets every check until someone classifies it.
The checks are cumulative (`checks`), so a tier never skips one a lower tier runs, and a path that a
tier's check executes classifies at that tier or higher, or a change to the checker would skip its own
check (tests enforce both against the build and smoke scripts).

BOOT_PATHS is the one boot-path list: the post-commit smoke hook, the commit gate's smoke check and the
section manifest read it from here. It is the whole kernel and boot surface, not the hand-picked boot
files: a narrower list missed two boot breaks (the record is in post_commit_smoketest_boot.py).

`--run` runs each check through scripts/overnight/run-artifact.sh (heavy ones through
scripts/hooks/heavy.sh, which queues them with bosun) and stops at the first failure (exit 1).
Design: docs/specs/2026-12-02-scripted-integrator-design.md part 2.
"""
from __future__ import annotations

import argparse
import contextlib
import fcntl
import inspect
import json
import os
import posixpath
import signal
import subprocess
import time
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TIERS = ("docs", "tooling", "product", "boot")

# Each entry is a path prefix: one ending in "/" names a directory, any other names a file or a file-name
# prefix (`scripts/build` covers build.sh and build-eif.py).
BOOT_PATHS = (
    "src/boot/", "src/kernel/", "src/libc/", "include/kernel/", "include/boot/",
    "resources/boot/", "boot.conf", "keys/", "shim/",
    # What the smoke matrix and the smoke test run or read, and nothing lower runs: the UKI packer (the
    # matrix's UKI-direct legs), the ESP staging and signing, the verdict helpers and their baseline.
    "scripts/test-smoke", "scripts/test-secureboot-smoke.sh", "scripts/smoke-", "scripts/log-baseline.txt",
    "scripts/lib/boot-conf-lock.sh", "scripts/uki-pack.sh", "scripts/stage-esp-loader.sh",
    "scripts/sign-efi.sh", "scripts/secure-boot/", "scripts/extract-shim-ca.sh",
    "tools/BOOTX64", "tools/uefi-varstore/", "tools/boot-header-tests/",
    "tools/ixfs-mount",                      # the smoke test builds it and reads C: with it
)
# The never-narrow set (operator, 2026-12-05, todo/answers.md Q115): product code where a missed defect costs most
# (kernel and boot, memory management, storage and filesystems, security and crypto, SMP, the graphics drivers under
# src/kernel/gfx/, the compositor, the installer's disk writes). It is the deep review tier: the deep pass cap (55),
# `review_scope --deep` (a finding in settled code counts at its own level), the deep effort tier and the longer
# follow-up lineage allowance all read it. Product source only: machinery (scripts/, .claude/) never qualifies.
# An entry ending in "/" is a directory, any other names one file.
DEEP_PATHS = (
    "src/kernel/", "include/kernel/", "src/boot/", "include/boot/", "src/libc/",
    "src/desktop/wm.c", "src/desktop/desktop.c", "include/desktop/wm.h", "include/desktop/desktop.h",
    "src/installer/", "src/libs/mbedtls/", "src/libs/monocypher/",
)
PRODUCT_PATHS = (
    "src/", "include/", "user/", "tools/", "abi/", "resources/", "Makefile", "shim-review/",
    # The files the Makefile installs into the image.
    "tests/usermode.manifest", "tests/usermode-cleanup.manifest", "tests/perf-baseline.json",
    # The scripts and data the build and the product checks (build.sh, CI-parity test.sh) run or read.
    "scripts/build", "scripts/gen-", "scripts/release/", "scripts/abi-stamp-check.sh",
    "scripts/check-release-symbols.sh", "scripts/lib/release-seam-inventory.py",
    "scripts/overnight/bss-headroom.py", "scripts/overnight/receipts.py", "scripts/brand_contract.py",
    "scripts/test.sh", "scripts/test-coverage.sh", "scripts/run-with-boot-conf.sh",
    "scripts/with-boot-conf-lock.sh", "scripts/ci-qemu-version.txt",
    # What the CI-parity suite runs: the boot.conf patcher, the QEMU launcher and reaper, the result parsers.
    "scripts/patch-boot-conf.sh", "scripts/pdeathsig.py", "scripts/qemu-orphan.py", "scripts/utest-",
)
TOOLING_PATHS = (
    "scripts/", ".claude/", ".githooks/", ".conclave/", ".agents/", ".github/", "tests/",
    "ruff.toml", ".mcp.json", "helio.conf", "project.json", ".gitignore", ".gitattributes", ".mailmap",
)
DOCS_PATHS = ("docs/", "todo/", "gh-pages/", "specs/", "LICENSE")
# Markdown is docs except where it is the machinery itself (skills, agent prompts, hook manifests).
_MACHINERY_DIRS = (".claude/", ".agents/", ".conclave/", ".github/", ".githooks/")

_CONTROL_PLANE_MATCH = "scripts/overnight/control-plane-match.sh"


def _under(path: str, prefixes: tuple[str, ...]) -> bool:
    return any(path == p.rstrip("/") or path.startswith(p) for p in prefixes)


def canonical(path: str) -> str | None:
    """One repository-relative spelling for a path (`scripts/../src/a.c` is `src/a.c`), or None for a path
    that is absolute or leaves the repository."""
    p = path.strip()
    if not p or p.startswith("/"):
        return None
    p = posixpath.normpath(p)
    return None if p == ".." or p.startswith("../") else p


def tier_of(path: str) -> str:
    """The tier of one repository-relative path, in any spelling; one outside the repository reads as boot,
    which over-states the checks rather than under-states them."""
    p = canonical(path)
    if p is None:
        return "boot"
    if _under(p, BOOT_PATHS):
        return "boot"
    if _under(p, PRODUCT_PATHS):
        return "product"
    if p.endswith(".md") and not _under(p, _MACHINERY_DIRS):
        return "docs"
    if _under(p, TOOLING_PATHS):
        return "tooling"
    if _under(p, DOCS_PATHS):
        return "docs"
    return "boot"


def is_deep(path: str) -> bool:
    """True for a path in the never-narrow set (DEEP_PATHS): a directory entry covers what is under it, a file entry
    only that file. A path outside the repository is not deep (it is no product source)."""
    p = canonical(path)
    return p is not None and any(p == d or (d.endswith("/") and p.startswith(d)) for d in DEEP_PATHS)


def is_boot(path: str) -> bool:
    """True for a path in the boot tier (BOOT_PATHS, or a path no rule names)."""
    return tier_of(path) == "boot"


def classify(paths) -> str:
    """The highest tier of a path set; an empty set needs only the docs checks."""
    ranks = [TIERS.index(tier_of(p)) for p in paths if p and p.strip()]
    return TIERS[max(ranks)] if ranks else "docs"


def _budget_timeout(deadline: float | None, cap: float = 60.0) -> float:
    if deadline is None:
        return cap
    left = deadline - time.monotonic()
    if left <= 0:
        raise subprocess.TimeoutExpired(["verify_tier"], 0)
    return min(cap, left)


def touches_control_plane(paths, root: Path = ROOT, deadline: float | None = None) -> bool:
    """Whether a path is in the runner control-plane manifest, by the matcher the git hooks use. A matcher
    that cannot answer counts as a match: the suite runs rather than being skipped."""
    names = [p for p in paths if p and p.strip()]
    if not names:
        return False
    timeout = _budget_timeout(deadline, 60.0)
    try:
        r = subprocess.run(["bash", str(root / _CONTROL_PLANE_MATCH), *names], cwd=root,
                           capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        if deadline is not None:
            raise
        return True
    except OSError:
        return True
    return r.returncode != 1


def manifest_match(paths, manifest: str | None) -> bool:
    """control-plane-match.sh's rule applied to the manifest TEXT, run by no script of the candidate's: a path
    matches a line it equals, or a line ending in "/" it starts with. A missing manifest matches."""
    if manifest is None:
        return True
    entries = [e.split("#", 1)[0].strip() for e in manifest.splitlines()]
    entries = [e for e in entries if e]
    for p in paths:
        p = (p or "").strip().removeprefix("./")
        if p and any(p == e or (e.endswith("/") and p.startswith(e)) for e in entries):
            return True
    return False


def checks(tier: str, paths, root: Path = ROOT, paths_file: str = "<changed-paths file>",
           control_plane=None, deadline: float | None = None) -> list[dict]:
    """The checks for `tier`, cumulative: every check of a lower tier comes first. `paths_file` is the file
    of changed paths the tooling pack scopes itself by (TEST_TOOLING_CHANGED_PATHS). `control_plane`, when
    given, answers whether the paths touch the runner control plane instead of running root's matcher."""
    if tier not in TIERS:
        raise ValueError(f"unknown tier {tier!r}")
    rank = TIERS.index(tier)
    out = [
        # The site and plan legs below run lint's Checks 30 and 37 in full, so lint skips its copies.
        {"label": "lint", "cmd": ["env", "SKIP_LINT_SITE=1", "SKIP_LINT_TODO_PLAN=1", "bash", "scripts/lint.sh"],
         "heavy": False},
        {"label": "site", "cmd": ["python3", "scripts/site/build.py", "--check"], "heavy": False},
        {"label": "plan", "cmd": ["python3", "scripts/todo-plan.py", "--check"], "heavy": False},
    ]
    # The control-plane manifest names paths of any tier (a README beside the runner code included), and
    # its suite is owed whatever the extension makes the tier.
    if control_plane:
        cp_hit = control_plane(paths)
    elif deadline is not None and _runner_accepts(touches_control_plane, "deadline"):
        cp_hit = touches_control_plane(paths, root, deadline=deadline)
    else:
        cp_hit = touches_control_plane(paths, root)
    if cp_hit:
        out.append({"label": "runner-suite", "cmd": ["bash", "scripts/overnight/tests/run-all.sh"],
                    "heavy": True})
    if rank >= TIERS.index("tooling"):
        out.append({"label": "tooling",
                    "cmd": ["env", f"TEST_TOOLING_CHANGED_PATHS={paths_file}", "bash", "scripts/test-tooling.sh",
                            "--quiet"], "heavy": True})
    if rank >= TIERS.index("product"):
        out.append({"label": "build", "cmd": ["bash", "scripts/build.sh"], "heavy": True})
        # As .github/workflows/build.yml runs it: TCG needs the 300 s deadline, and QUIET keeps the log small.
        out.append({"label": "ci-parity", "cmd": ["env", "CI_PARITY=1", "TIMEOUT=300", "bash", "scripts/test.sh",
                                                  "QUIET=1"], "heavy": True})
    if rank >= TIERS.index("boot"):
        out.append({"label": "smoke-matrix", "cmd": ["bash", "scripts/test-smoke-matrix.sh"], "heavy": True})
    for c in out:
        inner = (["bash", "scripts/hooks/heavy.sh"] if c["heavy"] else []) + c["cmd"]
        c["argv"] = ["bash", "scripts/overnight/run-artifact.sh", f"verify-{c['label']}", "--", *inner]
    return out


def _git(root: Path, *args: str, deadline: float | None = None) -> str:
    timeout = _budget_timeout(deadline, 60.0)
    r = subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} failed: {r.stderr.strip()}")
    return r.stdout


def _nul_paths(out: str) -> list[str]:
    return [p for p in out.split("\x00") if p]


def _resolve_range(spec: str, root: Path = ROOT, deadline: float | None = None) -> tuple[str, str]:
    """Resolve a `BASE..HEAD` range once to immutable commit OIDs so a moving ref (like `HEAD`)
    cannot advance between path discovery and checkout verification."""
    base, sep, head = spec.partition("..")
    if not sep or not base or not head:
        raise ValueError(f"--range wants BASE..HEAD, got {spec!r}")
    base_oid = _git(root, "rev-parse", "--verify", f"{base}^{{commit}}", deadline=deadline).strip()
    head_oid = _git(root, "rev-parse", "--verify", f"{head}^{{commit}}", deadline=deadline).strip()
    return base_oid, head_oid


def range_paths(spec: str, root: Path = ROOT, deadline: float | None = None) -> list[str]:
    """Every path a BASE..HEAD range adds, changes or removes (a rename counts as both of its names), read
    NUL-delimited so a name Git would quote keeps its spelling."""
    base, sep, head = spec.partition("..")
    if not sep or not base or not head:
        raise ValueError(f"--range wants BASE..HEAD, got {spec!r}")
    return _nul_paths(_git(root, "diff", "--no-renames", "--name-only", "-z", base, head, deadline=deadline))


_ORIG_RANGE_PATHS = range_paths


def checkout_problem(spec: str, root: Path = ROOT, deadline: float | None = None) -> tuple[str, str | None]:
    """(the commit a range ends at, why the checkout at `root` cannot stand for it, or None). The checks run
    against the working files, and every tier's checks read docs too (the plan and site checks), so they
    prove the range only in a clean checkout of its tip: HEAD is the tip, no tracked file differs from it
    and no untracked file is present (the integrator's own worktree, reset each cycle)."""
    tip = _git(root, "rev-parse", "--verify", spec.partition("..")[2] + "^{commit}", deadline=deadline).strip()
    head = _git(root, "rev-parse", "--verify", "HEAD^{commit}", deadline=deadline).strip()
    if head != tip:
        return tip, f"HEAD is {head[:12]}, not the range's tip {tip[:12]}: check out the tip to verify it"
    status = _nul_paths(
        _git(root, "status", "--porcelain=v1", "-z", "--untracked-files=all", "--no-renames", deadline=deadline),
    )
    dirty = sorted(entry[3:] for entry in status if len(entry) > 3)
    if dirty:
        return tip, f"the checkout differs from the tip in {len(dirty)} file(s): {dirty[:5]}; use a clean checkout"
    return tip, None


def _envelope(stdout: str, label: str) -> tuple[dict | None, str | None]:
    """run-artifact.sh's envelope (its whole stdout, one JSON document), or why it is not one. A check whose
    envelope is missing, names another label or is unfinished fails: its verdict cannot be read."""
    try:
        env = json.loads(stdout)
    except ValueError:
        return None, "run-artifact printed no JSON envelope"
    if not isinstance(env, dict) or env.get("label") != label or not isinstance(env.get("exit"), int):
        return None, "the envelope does not name this check and its exit code"
    if env.get("state") != "complete":
        return None, f"the envelope's state is {env.get('state')!r}, not complete"
    return env, None


def _group_alive(pgid: int) -> bool:
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def _stop_group(proc: subprocess.Popen, grace: float = 10) -> None:
    """Stop a check's whole process group: TERM to every member, then `grace` seconds for the WHOLE group to
    finish (a supervisor such as run_all.py stops its own workers, which run in sessions of their own, from
    its TERM handler, and may still be doing so after the leader has exited), then KILL whatever remains.
    The leader is reaped throughout, so its zombie never keeps the group alive."""
    pgid = proc.pid
    try:
        os.killpg(pgid, signal.SIGTERM)
    except ProcessLookupError:
        proc.poll()
        return
    end = time.monotonic() + grace
    while time.monotonic() < end:
        proc.poll()
        if not _group_alive(pgid):
            break
        time.sleep(0.1)
    else:
        try:
            os.killpg(pgid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        pass  # deadline: the group was sent KILL; a leader the kernel has not yet reaped is left to init


def with_kept_disk(argv: list[str]) -> list[str]:
    """Return a copy of a `ci-parity` argv with `KEEP_DISK=1` inserted before `QUIET=1` (or at end).
    Never mutates the caller's list."""
    out = list(argv)
    if "KEEP_DISK=1" in out:
        return out
    try:
        idx = out.index("QUIET=1")
        out.insert(idx, "KEEP_DISK=1")
    except ValueError:
        out.append("KEEP_DISK=1")
    return out


@contextlib.contextmanager
def boot_conf_lock(root: Path, timeout: float = 30.0):
    """Hold `root/.boot-conf.lock` exclusively across a `build` -> `ci-parity` kept-disk handoff.
    Yields the open lock file descriptor (or None if contended past `timeout`), and closes it on exit."""
    lock_path = Path(root) / ".boot-conf.lock"
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o644)
    locked = False
    try:
        deadline = time.monotonic() + max(0.0, float(timeout))
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                locked = True
                break
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.05)
        if locked:
            yield fd
        else:
            os.close(fd)
            fd = -1
            yield None
    finally:
        if fd >= 0:
            try:
                if locked:
                    fcntl.flock(fd, fcntl.LOCK_UN)
            finally:
                os.close(fd)


def _runner_accepts(runner, name: str) -> bool:
    try:
        sig = inspect.signature(runner)
    except (TypeError, ValueError):
        return False
    return (
        name in sig.parameters
        or any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values())
    )


def _run_group(argv: list[str], cwd: Path, timeout: float, *,
               env: dict[str, str] | None = None,
               pass_fds: tuple[int, ...] = ()) -> subprocess.CompletedProcess:
    """Run one check in its own process group; past `timeout` seconds or on cancellation (including
    SIGTERM delivered to a standalone verifier) the whole group is stopped and reaped before
    returning/raising, so a hung or cancelled check leaves no process behind. Inherited `pass_fds`
    keep any held lock open for the entire child lifetime."""
    import threading

    def _raise_cancel(signum: int) -> None:
        if signum == signal.SIGINT:
            raise KeyboardInterrupt
        raise SystemExit(128 + signum)

    prev_term = None
    prev_int = None
    installed_sigs = False
    in_communicate = False
    sig_received: int | None = None
    if threading.current_thread() is threading.main_thread():
        def _on_cancel(signum, _frame):
            nonlocal sig_received, in_communicate
            if sig_received is None:
                sig_received = signum
            # Only raise while blocked inside primary `proc.communicate(...)`, and clear
            # `in_communicate` first. Because `communicate()` sits inside an inner `try/finally`
            # nested inside the outer cleanup `try/finally`, even a signal firing at the entry
            # of the inner `finally:` unwinds into the outer `finally:` with `in_communicate`
            # already False, so outer teardown and handler restoration can never be interrupted.
            if in_communicate:
                in_communicate = False
                _raise_cancel(signum)
        prev_term = signal.signal(signal.SIGTERM, _on_cancel)
        prev_int = signal.signal(signal.SIGINT, _on_cancel)
        installed_sigs = True
    proc = None
    completed_ok = False
    abs_deadline = time.monotonic() + timeout
    try:
        if sig_received is not None:
            _raise_cancel(sig_received)
        # A check in its own group so the budget stops it and its children as one; it is waited on here.
        proc = subprocess.Popen(argv, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                env=env, pass_fds=pass_fds,
                                start_new_session=True)  # LIFECYCLE-WAIVER: stopped with its group on expiry
        if sig_received is not None:
            _raise_cancel(sig_received)
        try:
            comm_left = abs_deadline - time.monotonic()
            if comm_left <= 0.0:
                raise subprocess.TimeoutExpired(argv, timeout)
            in_communicate = True
            if sig_received is not None:
                in_communicate = False
                _raise_cancel(sig_received)
            out, err = proc.communicate(timeout=comm_left)
            in_communicate = False
            completed_ok = True
        finally:
            in_communicate = False
    finally:
        if proc is not None and not completed_ok:
            if installed_sigs:
                signal.signal(signal.SIGTERM, signal.SIG_IGN)
                signal.signal(signal.SIGINT, signal.SIG_IGN)
            _stop_group(proc)
            try:
                proc.communicate(timeout=10)
            except BaseException:
                pass  # deadline: the group is killed; a pipe a detached grandchild holds is abandoned
        if installed_sigs:
            signal.signal(signal.SIGTERM, prev_term)
            signal.signal(signal.SIGINT, prev_int)
    if sig_received is not None:
        _raise_cancel(sig_received)
    return subprocess.CompletedProcess(argv, proc.returncode, out, err)


DEFAULT_BUDGET = 4 * 3600  # seconds for a whole --run; the slowest tier (boot) takes well under one hour


def _has_build_to_parity(plan: list[dict]) -> bool:
    labels = [c.get("label") for c in plan]
    return "build" in labels and "ci-parity" in labels and labels.index("build") < labels.index("ci-parity")


def run_checks(plan: list[dict], root: Path = ROOT, runner=_run_group,
               budget: float = DEFAULT_BUDGET, *,
               lock_fd: int | None = None,
               env: dict[str, str] | None = None) -> tuple[bool, list[dict]]:
    """Run the checks in order, stopping at the first that fails or when the run's `budget` (seconds, wall
    clock) is spent; a check still running then is stopped with its whole process group. When `plan` runs
    `build` followed by `ci-parity`, holds `.boot-conf.lock` uninterrupted across both legs (passing the
    lock fd + `BOOT_CONF_LOCK_HELD=1` to children) and hands the verified disk to `ci-parity` via
    `KEEP_DISK=1` only after `build` succeeds under that lock. Isolated `ci-parity` runs still rebuild."""
    results = []
    deadline = time.monotonic() + budget
    handoff = _has_build_to_parity(plan) and lock_fd is None
    built_under_lock = False
    accepts_env = _runner_accepts(runner, "env")
    accepts_fds = _runner_accepts(runner, "pass_fds")

    with contextlib.ExitStack() as stack:
        active_lock_fd = lock_fd
        for c in plan:
            remaining = deadline - time.monotonic()
            label = c["label"]
            argv = c["argv"]
            if handoff and label == "build" and active_lock_fd is None and remaining > 0:
                active_lock_fd = stack.enter_context(boot_conf_lock(root, timeout=min(30.0, remaining)))
                remaining = deadline - time.monotonic()
            if label == "ci-parity" and built_under_lock and active_lock_fd is not None:
                argv = with_kept_disk(argv)
            kwargs: dict[str, object] = {}
            if active_lock_fd is not None and label in ("build", "ci-parity"):
                if accepts_env:
                    child_env = dict(os.environ if env is None else env)
                    child_env["BOOT_CONF_LOCK_HELD"] = "1"
                    kwargs["env"] = child_env
                if accepts_fds:
                    kwargs["pass_fds"] = (active_lock_fd,)
            elif env is not None and accepts_env:
                kwargs["env"] = env
            try:
                if remaining <= 0:
                    raise subprocess.TimeoutExpired(argv, 0)
                r = runner(argv, cwd=root, timeout=remaining, **kwargs)
            except subprocess.TimeoutExpired:
                results.append({"label": label, "exit": 124, "envelope": None,
                                "problem": f"stopped: the run's {budget:g}s budget ran out"})
                return False, results
            envelope, problem = _envelope(r.stdout or "", f"verify-{label}")
            exit_code = envelope["exit"] if envelope else r.returncode
            results.append({"label": label, "exit": exit_code, "envelope": envelope, "problem": problem})
            if exit_code != 0 or r.returncode != 0 or envelope is None:
                return False, results
            if label == "build" and active_lock_fd is not None:
                built_under_lock = True
            if handoff and label == "ci-parity" and active_lock_fd is not None:
                stack.close()
                active_lock_fd = None
    return True, results


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="The integration checks a set of changed paths needs.")
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--range", dest="range_spec", help="classify the paths a BASE..HEAD range touches")
    ap.add_argument("--json", action="store_true", help="print the tier and checks as JSON")
    ap.add_argument("--run", action="store_true", help="run the checks, stopping at the first failure")
    ap.add_argument("--budget", type=float, default=DEFAULT_BUDGET,
                    help="seconds the whole --run may take; a check still running then is stopped")
    started = time.monotonic()  # --budget counts from here: discovery and planning spend it too
    args = ap.parse_args(argv)
    deadline = (started + args.budget) if args.run else None
    paths = []
    for raw in args.paths:
        p = canonical(raw)
        if p is None:
            print(f"verify_tier: {raw!r} is not a path inside the repository", file=sys.stderr)
            return 2
        paths.append(p)
    effective_range = args.range_spec
    if args.range_spec:
        try:
            if args.run and range_paths is _ORIG_RANGE_PATHS:
                b_oid, h_oid = _resolve_range(args.range_spec, ROOT, deadline=deadline)
                effective_range = f"{b_oid}..{h_oid}"
            rp_kwargs: dict[str, object] = {}
            if _runner_accepts(range_paths, "root"):
                rp_kwargs["root"] = ROOT
            if deadline is not None and _runner_accepts(range_paths, "deadline"):
                rp_kwargs["deadline"] = deadline
            paths += range_paths(effective_range, **rp_kwargs)
        except (ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:  # fail-direction: exit 2
            print(f"verify_tier: {exc}", file=sys.stderr)
            return 2
    tier = classify(paths)
    paths_file = "<changed-paths file>"
    tested = None
    if args.run and effective_range:
        try:
            cp_kwargs: dict[str, object] = {}
            if _runner_accepts(checkout_problem, "root"):
                cp_kwargs["root"] = ROOT
            if deadline is not None and _runner_accepts(checkout_problem, "deadline"):
                cp_kwargs["deadline"] = deadline
            tested, problem = checkout_problem(effective_range, **cp_kwargs)
        except (RuntimeError, subprocess.TimeoutExpired) as exc:
            print(f"verify_tier: {exc}", file=sys.stderr)
            return 2
        if problem:
            print(f"verify_tier: {problem}", file=sys.stderr)
            return 2
    listing = ROOT / "build" / "verify-tier" / f"changed-paths-{os.getpid()}.txt"
    try:
        if deadline is not None and _runner_accepts(checks, "deadline"):
            plan = checks(tier, paths, ROOT, str(listing) if args.run else paths_file, deadline=deadline)
        else:
            plan = checks(tier, paths, ROOT, str(listing) if args.run else paths_file)
    except subprocess.TimeoutExpired as exc:
        print(f"verify_tier: {exc}", file=sys.stderr)
        return 2
    if args.run and any(c["label"] == "tooling" for c in plan):
        # Only the tooling leg reads the changed-path listing; it is removed once the run ends.
        listing.parent.mkdir(parents=True, exist_ok=True)
        listing.write_text("".join(p + "\n" for p in paths), encoding="utf-8")
    else:
        listing = None
    if not args.run:
        if args.json:
            print(json.dumps({"tier": tier, "paths": len(paths), "checks": plan}))
        else:
            print(f"tier: {tier} ({len(paths)} path(s))")
            for c in plan:
                print("  " + " ".join(c["argv"]))
        return 0
    try:
        ok, results = run_checks(plan, budget=args.budget - (time.monotonic() - started))
        if ok and effective_range:
            try:
                post_kwargs: dict[str, object] = {}
                if _runner_accepts(checkout_problem, "root"):
                    post_kwargs["root"] = ROOT
                if deadline is not None and _runner_accepts(checkout_problem, "deadline"):
                    post_kwargs["deadline"] = deadline
                _, post_problem = checkout_problem(effective_range, **post_kwargs)
            except (RuntimeError, subprocess.TimeoutExpired) as exc:
                print(f"verify_tier: {exc}", file=sys.stderr)
                return 2
            if post_problem:
                print(f"verify_tier: {post_problem}", file=sys.stderr)
                return 2
    finally:
        if listing is not None:
            listing.unlink(missing_ok=True)
    report = {"tier": tier, "paths": len(paths), "commit": tested, "ok": ok, "results": results}
    print(json.dumps(report) if args.json else
          "\n".join([f"tier: {tier}" + (f" at {tested[:12]}" if tested else "")]
                    + [f"  {r['label']}: exit {r['exit']}" + (f" ({r['problem']})" if r["problem"] else "")
                       for r in results]
                    + [f"verify_tier: {'all checks passed' if ok else 'a check failed'}"]))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
