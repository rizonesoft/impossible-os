#!/usr/bin/env python3
"""Scheduled job that files new program and SDK needs without blocking commits.

    python3 scripts/imports_needs_job.py                 # one cycle: fetch, check, file under push-lock
    python3 scripts/imports_needs_job.py --install-timer # install and enable the systemd user timer

Runs outside the primary working tree: when an unanswered need is detected against the
fetched remote branch, the job acquires the bus push lock (scripts/push_lock.py),
re-fetches both the OS and SDK revisions into private job-owned refs, re-checks
for unanswered needs, runs scripts/imports.py --file-needs in a throwaway detached worktree,
commits, and pushes HEAD:<branch>.
"""
import argparse
import contextlib
import fcntl
import json
import os
import secrets
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import imports

SERVICE_NAME = "impossible-os-needs.service"
TIMER_NAME = "impossible-os-needs.timer"
LOCK_NAME = "imports-needs-job.lock"
OWNED_WORKTREES_NAME = "imports-needs-job.worktrees.json"
LOCKED_BUDGET = 3500  # 100s inside push_lock.py PUSH_SECS (3600s) so subgroups and worktree unwind before lock release
COMMIT_TIMEOUT = 600
PUSH_TIMEOUT = 3300
OUTER_LOCK_TIMEOUT = 7320  # covers push_lock.py wait (3600s) + run (3600s) + grace
GROUP_GRACE = 5.0


def _resolved_state_home() -> Path:
    """Match scripts/session_state.py state_home() XDG_STATE_HOME resolution."""
    base = os.environ.get("XDG_STATE_HOME", "")
    if not os.path.isabs(base):
        base = os.path.join(os.path.expanduser("~"), ".local", "state")
    return Path(base)


def _push_lock_path() -> Path:
    return _resolved_state_home() / "impossible-os" / "lanes" / "bus" / "push.lock"


def _verify_push_lock_held() -> None:
    """Refuse --locked execution unless an inherited descriptor actually holds the bus push lock."""
    lock_path = _push_lock_path()
    try:
        st = os.stat(lock_path)
    except OSError:
        raise SystemExit(f"needs-job: --locked requires holding bus push lock ({lock_path} missing)") from None
    matched = False
    for fd in _inheritable_extra_fds():
        with contextlib.suppress(OSError):
            fst = os.fstat(fd)
            if fst.st_dev == st.st_dev and fst.st_ino == st.st_ino:
                matched = True
                break
    if not matched:
        raise SystemExit(f"needs-job: --locked requires an inherited bus push lock descriptor for {lock_path}")
    probe_fd = os.open(lock_path, os.O_RDWR | os.O_NOFOLLOW)
    try:
        try:
            fcntl.flock(probe_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return
        fcntl.flock(probe_fd, fcntl.LOCK_UN)
        raise SystemExit(f"needs-job: --locked requires {lock_path} to be actively locked by push_lock.py")
    finally:
        os.close(probe_fd)


def _owned_worktrees_path(common_dir: Path) -> Path:
    return common_dir / OWNED_WORKTREES_NAME


def _has_owned_worktrees(common_dir: Path) -> bool:
    return _owned_worktrees_path(common_dir).is_file()


def _record_owned_worktree(common_dir: Path, wt: Path, parent: Path) -> None:
    rec_path = _owned_worktrees_path(common_dir)
    entries = []
    if rec_path.is_file():
        with contextlib.suppress(OSError, ValueError):
            data = json.loads(rec_path.read_text(encoding="utf-8"))
            if isinstance(data, list):
                entries = data
    entries.append({"wt": str(wt), "parent": str(parent)})
    _atomic_write(rec_path, json.dumps(entries, indent=2) + "\n")


def _unrecord_owned_worktree(common_dir: Path, wt: Path) -> None:
    rec_path = _owned_worktrees_path(common_dir)
    if not rec_path.is_file():
        return
    try:
        data = json.loads(rec_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return
    if not isinstance(data, list):
        return
    kept = [e for e in data if not (isinstance(e, dict) and e.get("wt") == str(wt))]
    if kept:
        _atomic_write(rec_path, json.dumps(kept, indent=2) + "\n")
    else:
        with contextlib.suppress(OSError):
            rec_path.unlink()


def _reclaim_abandoned_worktrees(root: Path, common_dir: Path) -> None:
    """Safely remove only job-owned worktrees left behind by an earlier SIGKILLed run."""
    rec_path = _owned_worktrees_path(common_dir)
    if not rec_path.is_file():
        return
    try:
        data = json.loads(rec_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        with contextlib.suppress(OSError):
            rec_path.unlink()
        return
    if not isinstance(data, list):
        with contextlib.suppress(OSError):
            rec_path.unlink()
        return
    for entry in data:
        if not isinstance(entry, dict):
            continue
        wt_str = entry.get("wt")
        parent_str = entry.get("parent")
        if isinstance(wt_str, str) and wt_str:
            imports.git(root, "worktree", "remove", "--force", wt_str, check=False, env=imports.clean())
            # If the directory was already gone or partially created, remove only its own admin dir if present.
            wt_admin = common_dir / "worktrees"
            if wt_admin.is_dir():
                target_gitdir = str(Path(wt_str) / ".git")
                for child in wt_admin.iterdir():
                    gitdir_file = child / "gitdir"
                    if gitdir_file.is_file():
                        with contextlib.suppress(OSError):
                            if gitdir_file.read_text(encoding="utf-8").strip() == target_gitdir:
                                shutil.rmtree(child, ignore_errors=True)
        if isinstance(parent_str, str) and parent_str and Path(parent_str).name.startswith("imports-needs-"):
            shutil.rmtree(parent_str, ignore_errors=True)
    with contextlib.suppress(OSError):
        rec_path.unlink()


def _stop_group(proc: subprocess.Popen) -> None:
    """Stop every process in proc's process group (SIGTERM, then SIGKILL after grace) and reap."""
    if proc.poll() is not None:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(proc.pid, signal.SIGKILL)
        proc.wait()
        return
    with contextlib.suppress(ProcessLookupError):
        os.killpg(proc.pid, signal.SIGTERM)
    deadline = time.monotonic() + GROUP_GRACE
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            break
        time.sleep(0.05)
    with contextlib.suppress(ProcessLookupError):
        os.killpg(proc.pid, signal.SIGKILL)
    proc.wait()


def _inheritable_extra_fds() -> tuple[int, ...]:
    """Return open inheritable file descriptors above stderr (such as push_lock.py's push.lock fd)."""
    fds: list[int] = []
    proc_fd = Path("/proc/self/fd")
    if proc_fd.is_dir():
        for entry in proc_fd.iterdir():
            if not entry.name.isdigit():
                continue
            fd = int(entry.name)
            if fd <= 2:
                continue
            with contextlib.suppress(OSError):
                if os.get_inheritable(fd):
                    fds.append(fd)
    return tuple(sorted(fds))


def _set_child_subreaper() -> str | None:
    """Ask the Linux kernel to reparent orphaned descendants to this supervisor (PR_SET_CHILD_SUBREAPER=36)."""
    if not sys.platform.startswith("linux"):
        return None
    import ctypes
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.prctl(36, 1, 0, 0, 0) != 0:
            err = ctypes.get_errno()
            return f"prctl(PR_SET_CHILD_SUBREAPER) errno={err}"
    except Exception as exc:
        return str(exc)
    return None


def _descendant_pids_and_pgids(root_pid: int) -> tuple[list[int], set[int]]:
    """Return (descendant_pids, descendant_pgids) under root_pid by walking /proc/<pid>/stat."""
    children_of: dict[int, list[int]] = {}
    pgid_of: dict[int, int] = {}
    proc = Path("/proc")
    if not proc.is_dir():
        return [], set()
    for entry in proc.iterdir():
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        try:
            stat = (entry / "stat").read_text(encoding="ascii", errors="replace")
        except OSError:
            continue
        rparen = stat.rfind(")")
        if rparen < 0:
            continue
        fields = stat[rparen + 2 :].split()
        if len(fields) < 3:
            continue
        try:
            ppid = int(fields[1])
            pgid = int(fields[2])
        except ValueError:
            continue
        children_of.setdefault(ppid, []).append(pid)
        pgid_of[pid] = pgid
    descendants: list[int] = []
    pgids: set[int] = set()
    stack = list(children_of.get(root_pid, ()))
    seen: set[int] = set()
    while stack:
        pid = stack.pop()
        if pid in seen:
            continue
        seen.add(pid)
        descendants.append(pid)
        if pid in pgid_of:
            pgids.add(pgid_of[pid])
        stack.extend(children_of.get(pid, ()))
    return descendants, pgids


def _reap_all_children() -> bool:
    """Reap exited children non-blockingly. Returns True when no children remain (ECHILD)."""
    while True:
        try:
            pid, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return True
        if pid == 0:
            return False


def _run_supervisor(parent_pid: int, deadline_mono: float, argv: list[str]) -> int:
    """Surviving group supervisor for lock-bound commands: holds the inherited push.lock fd
    itself (never leaking it into Git or nested hook process groups via close_fds=True), marks
    itself PR_SET_CHILD_SUBREAPER so nested process groups (e.g. GNU timeout) cannot escape,
    arms SIGTERM handler BEFORE PR_SET_PDEATHSIG and Popen, enforces the absolute monotonic
    deadline before launching and while waiting, and unconditionally SIGKILLs the entire
    descendant tree and reaps all descendants on parent death, timeout, or exit."""
    import pdeathsig

    terminated = False
    child: subprocess.Popen | None = None
    self_pid = os.getpid()
    self_pgid = os.getpgid(0)

    def _kill_descendants_once() -> None:
        if child is not None:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(child.pid, signal.SIGKILL)
        pids, pgids = _descendant_pids_and_pgids(self_pid)
        for pgid in pgids:
            if pgid > 1 and pgid != self_pgid:
                with contextlib.suppress(ProcessLookupError, PermissionError):
                    os.killpg(pgid, signal.SIGKILL)
        for pid in pids:
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.kill(pid, signal.SIGKILL)

    def _on_terminate(*_args):
        nonlocal terminated
        terminated = True
        _kill_descendants_once()

    def _drain_descendants() -> None:
        kill_deadline = time.monotonic() + 5.0
        while True:
            _kill_descendants_once()
            if child is not None and child.poll() is None:
                with contextlib.suppress(subprocess.TimeoutExpired):
                    child.wait(timeout=0.02)
            no_children = _reap_all_children()
            pids, _ = _descendant_pids_and_pgids(self_pid)
            if no_children and not pids:
                break
            if time.monotonic() >= kill_deadline:
                break
            time.sleep(0.01)

    signal.signal(signal.SIGTERM, _on_terminate)
    signal.signal(signal.SIGINT, _on_terminate)

    subreaper_err = _set_child_subreaper()
    if subreaper_err:
        print(f"needs-job: supervisor subreaper unavailable ({subreaper_err})", file=sys.stderr)
        return 4

    err = pdeathsig.set_pdeathsig(signal.SIGTERM)
    if err:
        print(f"needs-job: supervisor pdeathsig unavailable ({err})", file=sys.stderr)
        return 4
    if terminated or os.getppid() != parent_pid:
        return 3
    if time.monotonic() >= float(deadline_mono):
        return 124

    child = subprocess.Popen(
        argv,
        close_fds=True,
        process_group=0,  # LIFECYCLE-WAIVER: SIGKILLed with entire subreaper descendant tree in finally
    )
    if terminated or os.getppid() != parent_pid:
        _drain_descendants()
        return 3
    try:
        rem = float(deadline_mono) - time.monotonic()
        if rem <= 0:
            _drain_descendants()
            return 124
        return child.wait(timeout=rem)
    except subprocess.TimeoutExpired:
        _drain_descendants()
        return 124
    finally:
        _drain_descendants()


def _run_group(
    argv: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    timeout: float,
    deadline: float | None = None,
    capture: bool = True,
    lock_bound: bool = False,
) -> subprocess.CompletedProcess:
    """Run argv in its own process group and stop the entire group on timeout or abort.

    When lock_bound is True, propagate inherited lock descriptors (e.g. push_lock.py's push.lock)
    through the surviving --supervise helper so parent SIGKILL, timeout, or lingering TERM-resistant
    descendants all receive immediate group-wide SIGKILL before the lock is released.
    """
    stdout = subprocess.PIPE if capture else None
    stderr = subprocess.PIPE if capture else None
    now = time.monotonic()
    deadline_mono = now + float(timeout)
    if deadline is not None:
        deadline_mono = min(deadline_mono, float(deadline))
    extra_fds = _inheritable_extra_fds() if lock_bound else ()
    rem_before_launch = deadline_mono - time.monotonic()
    if rem_before_launch <= 0:
        raise SystemExit(f"needs-job: command timed out before launch: {' '.join(argv[:4])}")
    launch_argv = list(argv)
    use_supervisor = False
    if lock_bound:
        use_supervisor = True
        launch_argv = [
            sys.executable,
            str(Path(__file__).resolve()),
            "--supervise",
            "--parent",
            str(os.getpid()),
            "--deadline",
            f"{deadline_mono:.6f}",
            "--",
            *launch_argv,
        ]
    proc = subprocess.Popen(
        launch_argv,
        cwd=str(cwd) if cwd is not None else None,
        env=env,
        stdout=stdout,
        stderr=stderr,
        pass_fds=extra_fds,
        process_group=0,  # LIFECYCLE-WAIVER: stopped with its entire group below
    )
    rem_for_wait = max(0.01, deadline_mono - time.monotonic())
    wait_timeout = rem_for_wait + GROUP_GRACE + 5.0 if use_supervisor else rem_for_wait
    try:
        out, err = proc.communicate(timeout=wait_timeout)
    except subprocess.TimeoutExpired:
        _stop_group(proc)
        raise SystemExit(f"needs-job: command timed out after {int(timeout)}s: {' '.join(argv[:4])}") from None
    except BaseException:
        _stop_group(proc)
        raise
    else:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(proc.pid, signal.SIGTERM)
    if use_supervisor and proc.returncode in (124, 137):
        _stop_group(proc)
        raise SystemExit(f"needs-job: command timed out after {int(timeout)}s: {' '.join(argv[:4])}")
    return subprocess.CompletedProcess(argv, proc.returncode, out or b"", err or b"")


def _git_common_dir(root: Path) -> Path:
    res = imports.git(root, "rev-parse", "--path-format=absolute", "--git-common-dir", env=imports.clean())
    return Path(res.stdout.decode().strip())


def resolve_primary_root(root: Path) -> Path:
    common = _git_common_dir(root)
    return common.parent if common.name == ".git" else root.resolve()


def resolve_repos_dir(root: Path, explicit: Path | None) -> Path:
    if explicit is not None:
        return explicit.resolve()
    env_repos = os.environ.get("IMPOSSIBLE_REPOS")
    if env_repos:
        return Path(env_repos).resolve()
    return resolve_primary_root(root).parent


def _check_single_destination(repo_dir: Path, remote: str) -> str:
    """Refuse a remote whose fetch and push URLs disagree or fan out to multiple destinations."""
    env = imports.clean()
    fetch_res = imports.git(repo_dir, "remote", "get-url", "--all", remote, check=False, env=env)
    push_res = imports.git(repo_dir, "remote", "get-url", "--all", "--push", remote, check=False, env=env)
    if fetch_res.returncode != 0 or push_res.returncode != 0:
        raise SystemExit(f"needs-job: remote {remote!r} is not configured in {repo_dir}")
    fetch_urls = [line.strip() for line in fetch_res.stdout.decode().splitlines() if line.strip()]
    push_urls = [line.strip() for line in push_res.stdout.decode().splitlines() if line.strip()]
    if len(fetch_urls) != 1 or len(push_urls) != 1 or fetch_urls != push_urls:
        raise SystemExit(
            f"needs-job: remote {remote!r} in {repo_dir} must resolve to one identical fetch/push URL "
            f"(fetch={fetch_urls}, push={push_urls})"
        )
    return fetch_urls[0]


def _push_target_for_worktree(root: Path, remote: str, verified_url: str) -> str:
    """Resolve relative local remote paths against root so pushing from /tmp worktree hits the same repo."""
    if verified_url and "://" not in verified_url and not verified_url.startswith("/"):
        first_slash = verified_url.find("/")
        first_colon = verified_url.find(":")
        # Exclude SCP-style SSH URLs (host:path) where ':' appears before any '/'.
        if first_colon < 0 or (first_slash >= 0 and first_slash < first_colon):
            candidate = (root / verified_url).resolve()
            if candidate.exists():
                return str(candidate)
    return remote


def _verify_worktree_push_target(wt: Path, root: Path, remote: str, verified_remote_url: str) -> str:
    """Verify the isolated worktree resolves the exact push target identically to root, including URL rewrites."""
    wt_remote_url = _check_single_destination(wt, remote)
    if wt_remote_url != verified_remote_url:
        raise SystemExit(
            f"needs-job: remote {remote!r} resolved differently in worktree ({wt_remote_url!r}) "
            f"than in primary checkout ({verified_remote_url!r})"
        )
    push_target = _push_target_for_worktree(root, remote, verified_remote_url)
    if push_target != remote:
        env = imports.clean()
        effective = imports.git(wt, "ls-remote", "--get-url", push_target, check=False, env=env)
        if effective.returncode != 0 or effective.stdout.decode().strip() != push_target:
            got = effective.stdout.decode().strip()
            raise SystemExit(
                f"needs-job: resolved push target {push_target!r} is rewritten in worktree to {got!r}"
            )
        rewrites = imports.git(wt, "config", "--null", "--get-regexp", r"^url\..*\.(push)?insteadof$", check=False, env=env)
        if rewrites.returncode == 0:
            for entry in rewrites.stdout.decode(errors="replace").split("\0"):
                if not entry or "\n" not in entry:
                    continue
                _key, prefix = entry.split("\n", 1)
                if push_target.startswith(prefix):
                    raise SystemExit(
                        f"needs-job: resolved push target {push_target!r} matches URL rewrite rule {_key!r}"
                    )
    return push_target


def _remaining_or_fail(deadline: float | None, cap: float) -> float:
    if deadline is None:
        return float(cap)
    left = deadline - time.monotonic()
    if left <= 0:
        raise SystemExit("needs-job: locked execution budget expired before step could start")
    return min(float(cap), left)


def _fetch_commit(repo_dir: Path, remote: str, branch: str, tag: str, *, deadline: float | None = None) -> str:
    """Fetch remote branch into a private job-owned ref without touching FETCH_HEAD or HEAD."""
    src = branch if branch.startswith("refs/") else f"refs/heads/{branch}"
    dst = f"refs/impossible-os/needs-job/{tag}-{os.getpid()}-{secrets.token_hex(4)}"
    env = imports.clean()
    try:
        fetched = _run_group(
            ["git", "-C", str(repo_dir), "fetch", "--no-write-fetch-head", "-q", remote, f"+{src}:{dst}"],
            env=env,
            timeout=_remaining_or_fail(deadline, 120.0),
            deadline=deadline,
            lock_bound=True,
        )
        if fetched.returncode != 0:
            detail = (fetched.stderr or fetched.stdout).decode(errors="replace").strip()
            raise SystemExit(f"needs-job: git fetch {remote} {branch} failed in {repo_dir}: {detail}")
        rev = imports.git(repo_dir, "rev-parse", "--verify", "-q", f"{dst}^{{commit}}", check=False, env=env)
        if rev.returncode != 0:
            raise SystemExit(f"needs-job: cannot resolve fetched commit for {remote}/{branch} in {repo_dir}")
        return rev.stdout.decode().strip()
    finally:
        # Best-effort ref cleanup uses a short bounded timeout outside any expired deadline.
        with imports.suspend_deadline():
            imports.git(repo_dir, "update-ref", "-d", dst, check=False, env=env, timeout=10)


def resolve_sdk_commit(
    repos_dir: Path,
    *,
    sdk_remote: str,
    sdk_branch: str,
    sdk_ref: str | None,
    fetch: bool,
    deadline: float | None = None,
) -> tuple[Path, str]:
    """Locate the authoritative ImpossibleSDK checkout and resolve the commit to inspect.

    When fetch is True, fetches <sdk_remote> <sdk_branch> into a private temporary ref without
    modifying the SDK working tree, local HEAD or FETCH_HEAD, and returns the commit SHA.
    """
    matches = imports.find_checkouts(repos_dir, "ImpossibleSDK", allow_tempdir=True, strict=True)
    if not matches:
        raise SystemExit(f"needs-job: impossible-sdk checkout not found in {repos_dir}")
    if len(matches) > 1:
        names = ", ".join(m.name for m in matches)
        raise SystemExit(f"needs-job: ambiguous impossible-sdk checkouts in {repos_dir}: {names}")
    sdk_dir = matches[0]
    if fetch:
        return sdk_dir, _fetch_commit(sdk_dir, sdk_remote, sdk_branch, "sdk", deadline=deadline)
    target = f"{sdk_ref or 'HEAD'}^{{commit}}"
    rev = imports.git(sdk_dir, "rev-parse", "--verify", "-q", target, check=False, env=imports.clean())
    if rev.returncode != 0:
        raise SystemExit(f"needs-job: cannot resolve {target} in {sdk_dir}")
    return sdk_dir, rev.stdout.decode().strip()


def resolve_os_commit(root: Path, *, remote: str, branch: str, os_ref: str | None, fetch: bool, deadline: float | None = None) -> str:
    """Resolve the authoritative OS commit SHA, fetching into a private ref when fetch is True."""
    if fetch:
        return _fetch_commit(root, remote, branch, "os", deadline=deadline)
    target = f"{os_ref or 'HEAD'}^{{commit}}"
    rev = imports.git(root, "rev-parse", "--verify", "-q", target, check=False, env=imports.clean())
    if rev.returncode != 0:
        raise SystemExit(f"needs-job: cannot resolve {target} in {root}")
    return rev.stdout.decode().strip()


@contextlib.contextmanager
def _with_repos_env(repos_dir: Path):
    old = os.environ.get("IMPOSSIBLE_REPOS")
    os.environ["IMPOSSIBLE_REPOS"] = str(repos_dir)
    try:
        yield
    finally:
        if old is None:
            os.environ.pop("IMPOSSIBLE_REPOS", None)
        else:
            os.environ["IMPOSSIBLE_REPOS"] = old


def _commit_message(found: list) -> str:
    ids = [name for _, name, _, _ in found[:3]]
    suffix = f" (+{len(found) - 3} more)" if len(found) > 3 else ""
    return f"todo: file program needs ({', '.join(ids)}{suffix})"


def _timeout_from_env(name: str, default: int, *, cap: float | None = None) -> float:
    raw = os.environ.get(name, "").strip()
    val = float(default)
    if raw:
        try:
            parsed = float(raw)
            if parsed > 0:
                val = parsed
        except ValueError:
            pass
    if cap is not None:
        val = min(val, cap)
    return val


def run_locked(
    root: Path,
    *,
    repos_dir: Path,
    remote: str,
    branch: str,
    sdk_remote: str,
    sdk_branch: str,
    sdk_ref: str | None,
    fetch: bool,
    os_ref: str | None,
) -> int:
    """Execute fresh fetch, recheck, filing, commit and push while holding the bus push lock."""
    old_sigterm = signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))
    deadline = time.monotonic() + _timeout_from_env("IMPORTS_NEEDS_LOCKED_BUDGET", LOCKED_BUDGET, cap=float(LOCKED_BUDGET))

    def remaining(step_cap: float) -> float:
        return _remaining_or_fail(deadline, step_cap)

    try:
        if not fetch:
            raise SystemExit("needs-job: --no-fetch refuses publication because remote state was not verified")
        _verify_push_lock_held()
        with imports.with_deadline(deadline):
            common_dir = _git_common_dir(root)
            _reclaim_abandoned_worktrees(root, common_dir)
            verified_remote_url = _check_single_destination(root, remote)
            sdk_dir, sdk_commit = resolve_sdk_commit(
                repos_dir,
                sdk_remote=sdk_remote,
                sdk_branch=sdk_branch,
                sdk_ref=sdk_ref,
                fetch=fetch,
                deadline=deadline,
            )
            os_commit = resolve_os_commit(root, remote=remote, branch=branch, os_ref=os_ref, fetch=fetch, deadline=deadline)
            with _with_repos_env(repos_dir):
                found = imports.unanswered(root, ref=os_commit, sdk_ref=sdk_commit, strict_sdk=True, sdk_only=True, sdk_dir=sdk_dir)
            remaining(1.0)
            if not found:
                print(f"needs-job: no unanswered needs on {os_commit[:12]}")
                return 0

            tmp_parent = Path(tempfile.mkdtemp(prefix="imports-needs-"))
            wt = tmp_parent / "wt"
            wt_created = False
            _record_owned_worktree(common_dir, wt, tmp_parent)
            env = {
                **imports.clean(),
                "IMPOSSIBLE_REPOS": str(repos_dir),
                "IMPORTS_NEEDS_SDK_ONLY": "1",
                "IMPORTS_NEEDS_SDK_REF": sdk_commit,
                "IMPORTS_NEEDS_SDK_DIR": str(sdk_dir),
            }
            commit_timeout = _timeout_from_env("IMPORTS_NEEDS_COMMIT_TIMEOUT", COMMIT_TIMEOUT)
            push_timeout = _timeout_from_env("IMPORTS_NEEDS_PUSH_TIMEOUT", PUSH_TIMEOUT)
            try:
                added = _run_group(
                    ["git", "-C", str(root), "worktree", "add", "--detach", "-q", str(wt), os_commit],
                    env=imports.clean(),
                    timeout=remaining(120.0),
                    deadline=deadline,
                    lock_bound=True,
                )
                if added.returncode != 0:
                    detail = (added.stderr or added.stdout).decode(errors="replace").strip()
                    raise SystemExit(f"needs-job: worktree add failed: {detail}")
                wt_created = True

                imports_script = wt / "scripts" / "imports.py"
                if not imports_script.is_file():
                    imports_script = Path(__file__).resolve().parent / "imports.py"
                filed = _run_group(
                    [sys.executable, str(imports_script), "--file-needs", "--root", str(wt), "--sdk-ref", sdk_commit, "--sdk-dir", str(sdk_dir), "--strict-sdk", "--sdk-only"],
                    cwd=wt,
                    env=env,
                    timeout=remaining(1900.0),
                    deadline=deadline,
                    lock_bound=True,
                )
                if filed.returncode != 0:
                    detail = (filed.stderr or filed.stdout).decode(errors="replace").strip()
                    raise SystemExit(f"needs-job: imports.py --file-needs failed (exit {filed.returncode}): {detail}")

                diff = imports.git(wt, "diff", "--cached", "--quiet", check=False, env=env)
                if diff.returncode == 0:
                    print("needs-job: nothing staged after --file-needs")
                    return 0

                msg = _commit_message(found)
                committed = _run_group(
                    ["git", "-C", str(wt), "commit", "-m", msg],
                    cwd=wt,
                    env=env,
                    timeout=remaining(commit_timeout),
                    deadline=deadline,
                    lock_bound=True,
                )
                if committed.returncode != 0:
                    detail = (committed.stderr or committed.stdout).decode(errors="replace").strip()
                    raise SystemExit(f"needs-job: git commit failed: {detail}")

                new_sha_res = imports.git(wt, "rev-parse", "--verify", "-q", "HEAD^{commit}", check=False, env=env)
                if new_sha_res.returncode != 0:
                    raise SystemExit("needs-job: cannot resolve newly created filing commit")
                new_sha = new_sha_res.stdout.decode().strip()
                ref_target = branch if branch.startswith("refs/") else f"refs/heads/{branch}"
                # Verify the isolated worktree resolves the exact push target identically to root (including any
                # gitdir conditional includes and url.*.insteadOf/pushInsteadOf rules), then push from the worktree.
                push_target = _verify_worktree_push_target(wt, root, remote, verified_remote_url)
                pushed = _run_group(
                    ["git", "-C", str(wt), "push", push_target, f"{new_sha}:{ref_target}"],
                    cwd=wt,
                    env=env,
                    timeout=remaining(push_timeout),
                    deadline=deadline,
                    lock_bound=True,
                )
                if pushed.returncode != 0:
                    # A refusing hook says why on standard output; git's own line on standard error says only that it refused.
                    detail = (pushed.stdout[-2000:] + b"\n" + pushed.stderr[-1000:]).decode(errors="replace").strip()
                    raise SystemExit(f"needs-job: git push {remote} HEAD:{branch} failed: {detail}")

                print(f"needs-job: filed {len(found)} need(s) and pushed to {remote}/{branch}")
                return 0
            finally:
                with imports.suspend_deadline():
                    cleaned_wt = wt_created
                    if wt_created:
                        try:
                            removed = _run_group(
                                ["git", "-C", str(root), "worktree", "remove", "--force", str(wt)],
                                env=imports.clean(),
                                timeout=30.0,
                                lock_bound=True,
                            )
                            if removed.returncode != 0:
                                cleaned_wt = False
                                detail = (removed.stderr or removed.stdout).decode(errors="replace").strip()
                                print(f"needs-job: warning: failed to remove worktree {wt}: {detail}", file=sys.stderr)
                        except SystemExit as exc:
                            cleaned_wt = False
                            print(f"needs-job: warning: worktree remove timed out for {wt}: {exc}", file=sys.stderr)
                    if cleaned_wt:
                        with contextlib.suppress(OSError):
                            tmp_parent.rmdir()
                        if not tmp_parent.exists():
                            _unrecord_owned_worktree(common_dir, wt)
    finally:
        signal.signal(signal.SIGTERM, old_sigterm)


def run_once(
    root: Path,
    *,
    repos_dir: Path | None,
    remote: str,
    branch: str,
    sdk_remote: str,
    sdk_branch: str,
    sdk_ref: str | None,
    fetch: bool,
    os_ref: str | None,
) -> int:
    """Fast-path check outside the push lock, then file and push under the push lock."""
    common_dir = _git_common_dir(root)
    lock_path = common_dir / LOCK_NAME
    fd = os.open(lock_path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print("needs-job: another run is in progress")
            return 0

        resolved_repos = resolve_repos_dir(root, repos_dir)
        _check_single_destination(root, remote)
        sdk_dir, sdk_commit = resolve_sdk_commit(
            resolved_repos,
            sdk_remote=sdk_remote,
            sdk_branch=sdk_branch,
            sdk_ref=sdk_ref,
            fetch=fetch,
        )
        os_commit = resolve_os_commit(root, remote=remote, branch=branch, os_ref=os_ref, fetch=fetch)
        with _with_repos_env(resolved_repos):
            found = imports.unanswered(root, ref=os_commit, sdk_ref=sdk_commit, strict_sdk=True, sdk_only=True, sdk_dir=sdk_dir)
        if not found and (not fetch or not _has_owned_worktrees(common_dir)):
            return 0
        if not fetch:
            raise SystemExit("needs-job: --no-fetch refuses publication because remote state was not verified")

        locker = root / "scripts" / "push_lock.py"
        if not locker.is_file():
            locker = Path(__file__).resolve().parent / "push_lock.py"
        cmd = [
            sys.executable,
            str(locker),
            "--",
            sys.executable,
            str(Path(__file__).resolve()),
            "--locked",
            "--root",
            str(root.resolve()),
            "--repos",
            str(resolved_repos),
            "--remote",
            remote,
            "--branch",
            branch,
            "--sdk-remote",
            sdk_remote,
            "--sdk-branch",
            sdk_branch,
        ]
        if not fetch:
            cmd += ["--no-fetch", "--sdk-ref", sdk_commit]
            if os_ref:
                cmd += ["--os-ref", os_ref]
        outer_timeout = _timeout_from_env("IMPORTS_NEEDS_OUTER_TIMEOUT", OUTER_LOCK_TIMEOUT)
        res = _run_group(cmd, env=imports.clean(), timeout=outer_timeout, capture=False)
        return res.returncode
    finally:
        os.close(fd)


def _escape_systemd_exec_arg(value: str) -> str:
    out = value.replace("\\", "\\\\").replace('"', '\\"').replace("%", "%%").replace("$", "$$")
    return f'"{out}"'


def _escape_systemd_env_value(value: str) -> str:
    """Quote a systemd Environment= assignment (escapes \\, \", and % specifiers; $ is literal in Environment=)."""
    out = value.replace("\\", "\\\\").replace('"', '\\"').replace("%", "%%")
    return f'"{out}"'


def _atomic_write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp, path)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise


def render_units(
    root: Path,
    *,
    repos_dir: Path | None = None,
    remote: str = "origin",
    branch: str = "main",
    sdk_remote: str = "origin",
    sdk_branch: str = "main",
    require_primary_script: bool = False,
) -> tuple[str, str]:
    primary = resolve_primary_root(root)
    effective_repos = resolve_repos_dir(root, repos_dir)
    script = primary / "scripts" / "imports_needs_job.py"
    if require_primary_script and not script.is_file():
        raise SystemExit(
            f"needs-job: {script} does not exist in primary checkout {primary}; land it on main before enabling the timer"
        )
    exec_parts = [
        _escape_systemd_exec_arg(sys.executable),
        _escape_systemd_exec_arg(str(script)),
        "--root",
        _escape_systemd_exec_arg(str(primary)),
        "--repos",
        _escape_systemd_exec_arg(str(effective_repos)),
        "--remote",
        _escape_systemd_exec_arg(remote),
        "--branch",
        _escape_systemd_exec_arg(branch),
        "--sdk-remote",
        _escape_systemd_exec_arg(sdk_remote),
        "--sdk-branch",
        _escape_systemd_exec_arg(sdk_branch),
    ]
    state_home = _resolved_state_home()
    env_line = f"Environment={_escape_systemd_env_value(f'XDG_STATE_HOME={state_home}')}"
    # The job commits and pushes through the hooks, and systemd's own PATH has none of the tools a person installs for
    # themselves: from 2026-12-18 14:55 every run failed on "ruff is not installed". The push builds the image, and mkfs.fat is in an sbin folder.
    path_line = f"Environment={_escape_systemd_env_value(f'PATH={Path.home()}/.local/bin:{Path.home()}/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/snap/bin')}"
    service = "\n".join([
        "[Unit]",
        "Description=Impossible OS automatic program and SDK needs filing job",
        "",
        "[Service]",
        "Type=oneshot",
        env_line,
        path_line,
        f"ExecStart={' '.join(exec_parts)}",
        "",
    ])
    timer = "\n".join([
        "[Unit]",
        "Description=Run Impossible OS needs filing job every 3 minutes",
        "",
        "[Timer]",
        "OnBootSec=1min",
        "OnUnitActiveSec=3min",
        "AccuracySec=30s",
        "Persistent=false",
        f"Unit={SERVICE_NAME}",
        "",
        "[Install]",
        "WantedBy=timers.target",
        "",
    ])
    return service, timer


def install_timer(
    root: Path,
    *,
    systemd_dir: Path | None = None,
    enable: bool = True,
    repos_dir: Path | None = None,
    remote: str = "origin",
    branch: str = "main",
    sdk_remote: str = "origin",
    sdk_branch: str = "main",
) -> tuple[Path, Path]:
    if systemd_dir is None:
        xdg = os.environ.get("XDG_CONFIG_HOME", "")
        base = Path(xdg) if os.path.isabs(xdg) else Path.home() / ".config"
        systemd_dir = base / "systemd" / "user"
    service_text, timer_text = render_units(
        root,
        repos_dir=repos_dir,
        remote=remote,
        branch=branch,
        sdk_remote=sdk_remote,
        sdk_branch=sdk_branch,
        require_primary_script=enable,
    )
    service_path = systemd_dir / SERVICE_NAME
    timer_path = systemd_dir / TIMER_NAME
    _atomic_write(service_path, service_text)
    _atomic_write(timer_path, timer_text)
    if enable:
        subprocess.run(["systemctl", "--user", "daemon-reload"], check=True, timeout=30)
        subprocess.run(["systemctl", "--user", "enable", "--now", TIMER_NAME], check=True, timeout=30)
    return service_path, timer_path


def main(argv: list[str] | None = None) -> int:
    if argv is None:
        argv = sys.argv[1:]
    if argv[:1] == ["--supervise"]:
        sp = argparse.ArgumentParser(prog="imports_needs_job.py --supervise")
        sp.add_argument("--parent", type=int, required=True)
        sp.add_argument("--deadline", type=float, required=True)
        sp.add_argument("cmd", nargs=argparse.REMAINDER)
        sargs = sp.parse_args(argv[1:])
        cmd = sargs.cmd[1:] if sargs.cmd[:1] == ["--"] else sargs.cmd
        if not cmd:
            sp.error("--supervise requires a command after --")
        return _run_supervisor(sargs.parent, sargs.deadline, cmd)

    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--repos", type=Path, default=None)
    parser.add_argument("--remote", default="origin")
    parser.add_argument("--branch", default="main")
    parser.add_argument("--sdk-remote", default="origin")
    parser.add_argument("--sdk-branch", default="main")
    parser.add_argument("--sdk-ref", default=None)
    parser.add_argument("--os-ref", default=None)
    parser.add_argument("--no-fetch", action="store_true")
    parser.add_argument("--locked", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--install-timer", action="store_true")
    parser.add_argument("--systemd-dir", type=Path, default=None)
    parser.add_argument("--no-enable", action="store_true")
    args = parser.parse_args(argv)

    if args.install_timer:
        bad_flags = [flag for flag, val in (
            ("--no-fetch", args.no_fetch),
            ("--sdk-ref", args.sdk_ref),
            ("--os-ref", args.os_ref),
            ("--locked", args.locked),
        ) if val]
        if bad_flags:
            parser.error(f"--install-timer cannot be combined with {', '.join(bad_flags)}")
        service_path, timer_path = install_timer(
            args.root,
            systemd_dir=args.systemd_dir,
            enable=not args.no_enable,
            repos_dir=args.repos,
            remote=args.remote,
            branch=args.branch,
            sdk_remote=args.sdk_remote,
            sdk_branch=args.sdk_branch,
        )
        print(f"needs-job: installed {service_path} and {timer_path}")
        return 0

    if args.locked:
        if args.no_fetch and not args.sdk_ref:
            parser.error("--locked with --no-fetch requires --sdk-ref")
        resolved_repos = resolve_repos_dir(args.root, args.repos)
        return run_locked(
            args.root,
            repos_dir=resolved_repos,
            remote=args.remote,
            branch=args.branch,
            sdk_remote=args.sdk_remote,
            sdk_branch=args.sdk_branch,
            sdk_ref=args.sdk_ref,
            fetch=not args.no_fetch,
            os_ref=args.os_ref,
        )

    return run_once(
        args.root,
        repos_dir=args.repos,
        remote=args.remote,
        branch=args.branch,
        sdk_remote=args.sdk_remote,
        sdk_branch=args.sdk_branch,
        sdk_ref=args.sdk_ref,
        fetch=not args.no_fetch,
        os_ref=args.os_ref,
    )


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit as err:
        if isinstance(err.code, str):
            print(err.code, file=sys.stderr)
            raise SystemExit(2) from None
        raise
    except (OSError, UnicodeError, subprocess.SubprocessError) as error:
        print(f"needs-job: failed ({error})", file=sys.stderr)
        raise SystemExit(2)
