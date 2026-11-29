#!/usr/bin/env python3
"""A `git commit` that skipped pre-commit is refused by git itself.

`--no-verify` skips .githooks/pre-commit, the lint and section-commit gate. The harness
layer reads the Bash command to spot it, and four review rounds (2026-11-12) found a new
spelling each time ($'\\x2dn', a heredoc, a NUL, a nested substitution). prepare-commit-msg
still runs under --no-verify and shares pre-commit's git process, so it refuses a commit
whose process pre-commit never recorded, however -n was written.

These run real git in a scratch repo with the real prepare-commit-msg and a pre-commit
stub that records itself through the same library the real one uses.
"""
from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[3]
STUB_PRE_COMMIT = """#!/usr/bin/env bash
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
. "$REPO_ROOT/.githooks/lib/pre-commit-mark.sh"
mark_pre_commit_ran
"""

def _repo(root: pathlib.Path, post_commit: bool = False) -> pathlib.Path:
    hooks = root / "repo" / ".githooks"
    (hooks / "lib").mkdir(parents=True)
    shutil.copy(REPO / ".githooks/prepare-commit-msg", hooks / "prepare-commit-msg")
    shutil.copy(REPO / ".githooks/lib/pre-commit-mark.sh", hooks / "lib/pre-commit-mark.sh")
    (hooks / "pre-commit").write_text(STUB_PRE_COMMIT)
    # prepare-commit-msg runs the lane check for a revert or cherry-pick, as in a real checkout.
    (root / "repo" / "scripts").mkdir()
    shutil.copy(REPO / "scripts/lanes.py", root / "repo" / "scripts/lanes.py")
    (root / "repo" / ".conclave").mkdir()
    shutil.copy(REPO / ".conclave/lanes.toml", root / "repo" / ".conclave/lanes.toml")
    if post_commit:
        shutil.copy(REPO / ".githooks/post-commit", hooks / "post-commit")
    for h in hooks.iterdir():
        h.chmod(0o755)
    repo = root / "repo"
    for args in (["init", "-q", "-b", "main"], ["config", "core.hooksPath", ".githooks"],
                 ["config", "user.name", "t"], ["config", "user.email", "t@example.invalid"],
                 ["config", "alias.ci", "commit"]):
        _git(repo, *args)
    _git(repo, "add", "--", ".conclave/lanes.toml")    # the lane check judges with the map the commit stands on
    return repo


# Set by the ps-path tests: the hook reads argv from `ps` when this has no cmdline files.
EXTRA_ENV: dict[str, str] = {}


def _git(repo: pathlib.Path, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")} | EXTRA_ENV
    return subprocess.run(["git", *args], cwd=str(repo), capture_output=True, text=True,
                          timeout=60, check=check, env=env)


def _commit_file(repo: pathlib.Path, name: str, *flags: str) -> subprocess.CompletedProcess:
    (repo / name).write_text(name + "\n")
    _git(repo, "add", name)
    return _git(repo, "commit", "-q", *flags, "-m", name, check=False)


def test_refusal_every_spelling_of_no_verify_is_refused():
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        assert _commit_file(repo, "a").returncode == 0
        for i, flags in enumerate((["--no-verify"], ["-n"], ["-qn"])):
            done = _commit_file(repo, f"nv{i}", *flags)
            assert done.returncode != 0 and "pre-commit did not run" in done.stderr, (flags, done.stderr)
        done = _git(repo, "ci", "-q", "-n", "-m", "alias", check=False)
        assert done.returncode != 0, "an alias for commit is still a commit"
        done = _git(repo, "-c", "x.y=z", "commit", "-q", "--amend", "--no-verify", "-m", "amend", check=False)
        assert done.returncode != 0, "an amend is refused too"
        done = _git(repo, "-c", "alias.commit=status", "commit", "-q", "-n", "-m", "shadow", check=False)
        assert done.returncode != 0, "an alias cannot shadow the commit built-in"
        exec_path = _git(repo, "--exec-path").stdout.strip()
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        (repo / "dashed").write_text("dashed\n")
        _git(repo, "add", "dashed")
        done = subprocess.run([os.path.join(exec_path, "git-commit"), "-q", "-n", "-m", "dashed"],
                              cwd=str(repo), capture_output=True, text=True, timeout=60, env=env)
        assert done.returncode != 0, "git-commit run directly is a commit"


def test_refusal_a_stale_record_from_another_commit_does_not_count():
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        (repo / ".git/pre-commit.ran.1").write_text("1\n")
        done = _commit_file(repo, "a", "--no-verify")
        assert done.returncode != 0, done.stderr


def test_ordinary_commits_pass():
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        assert _commit_file(repo, "a").returncode == 0
        assert _git(repo, "commit", "-q", "--amend", "-m", "a2", check=False).returncode == 0
        assert _git(repo, "commit", "-q", "--allow-empty", "-m", "empty", check=False).returncode == 0
        _git(repo, "checkout", "-q", "-b", "side")
        _commit_file(repo, "b")
        _commit_file(repo, "c")
        _git(repo, "checkout", "-q", "main")
        _commit_file(repo, "d")
        assert _git(repo, "cherry-pick", "side~1", check=False).returncode == 0, "cherry-pick runs no pre-commit"
        assert _git(repo, "revert", "--no-edit", "HEAD", check=False).returncode == 0, "nor does revert"
        assert _git(repo, "merge", "-q", "--no-ff", "-m", "m", "side", check=False).returncode == 0
        _git(repo, "checkout", "-q", "side")
        assert _git(repo, "rebase", "-q", "main", check=False).returncode == 0


def test_rebase_commits_through_its_sequencer():
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        _commit_file(repo, "a")
        _commit_file(repo, "b")
        _commit_file(repo, "c")
        squash = {"GIT_SEQUENCE_EDITOR": "sed -i '2s/^pick/squash/'", "GIT_EDITOR": "true"}
        done = _git_env(repo, squash, "rebase", "-q", "-i", "HEAD~2")
        assert done.returncode == 0, ("interactive squash", done.stderr)
        # A conflict, resolved and continued.
        _git(repo, "checkout", "-q", "-b", "side", "HEAD~1")
        (repo / "a").write_text("side\n")
        _git(repo, "commit", "-q", "-am", "side")
        _git(repo, "checkout", "-q", "main")
        (repo / "a").write_text("main\n")
        _git(repo, "commit", "-q", "-am", "main")
        assert _git(repo, "rebase", "-q", "side", check=False).returncode != 0, "the conflict stops it"
        (repo / "a").write_text("both\n")
        _git(repo, "add", "a")
        done = _git(repo, "commit", "-q", "-n", "-m", "by hand", check=False)
        assert done.returncode != 0, "a hand -n commit during a paused rebase is still refused"
        done = _git_env(repo, {"GIT_EDITOR": "true"}, "rebase", "--continue")
        assert done.returncode == 0, ("rebase --continue", done.stderr)
        # A todo line the user wrote is not the sequencer, whatever its parent.
        before = _git(repo, "rev-parse", "HEAD").stdout
        done = _git(repo, "rebase", "-q", "HEAD~1", "--exec",
                    "exec git commit -q --allow-empty -n -m bypass", check=False)
        assert done.returncode != 0, "an exec line's commit -n is refused"
        _git(repo, "rebase", "--abort", check=False)
        assert _git(repo, "rev-parse", "HEAD").stdout == before


def _git_env(repo: pathlib.Path, extra: dict, *args: str) -> subprocess.CompletedProcess:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")} | EXTRA_ENV
    env.update(extra)
    return subprocess.run(["git", *args], cwd=str(repo), capture_output=True, text=True,
                          timeout=60, env=env)


def test_without_proc_the_hook_reads_ps():
    EXTRA_ENV["PREPARE_COMMIT_MSG_PROC_ROOT"] = "/nonexistent-proc"
    try:
        test_refusal_every_spelling_of_no_verify_is_refused()
        with tempfile.TemporaryDirectory() as d:  # ps cannot keep a spaced value whole
            repo = _repo(pathlib.Path(d))
            (repo / "a").write_text("a\n")
            _git(repo, "add", "a")
            done = _git(repo, "-c", "x.y=a rebase", "commit", "-q", "-n", "-m", "a", check=False)
            assert done.returncode != 0, "a spaced global option cannot pose as rebase"
            _git(repo, "commit", "-q", "-m", "a")
            _commit_file(repo, "b")
            _git(repo, "checkout", "-q", "-b", "side", "HEAD~1")
            _commit_file(repo, "c")
            _git(repo, "checkout", "-q", "main")
            (pathlib.Path(d) / "my repo").symlink_to(repo)
            done = _git(repo, "-C", str(pathlib.Path(d) / "my repo"), "cherry-pick", "side", check=False)
            assert done.returncode == 0, ("cherry-pick after a spaced -C path", done.stderr)
            done = _git(repo, "-c", "core.editor=true", "rebase", "-q", "side", check=False)
            assert done.returncode == 0, ("rebase after a global option", done.stderr)
            # The same spaced option during a paused rebase, where rebase state exists.
            _git(repo, "checkout", "-q", "-b", "c2")
            (repo / "c").write_text("other\n")
            _git(repo, "commit", "-q", "-am", "c2")
            _git(repo, "checkout", "-q", "main")
            (repo / "c").write_text("mine\n")
            _git(repo, "commit", "-q", "-am", "mine")
            _git(repo, "checkout", "-q", "c2")
            assert _git(repo, "rebase", "-q", "main", check=False).returncode != 0, "a conflict pauses it"
            (repo / "c").write_text("both\n")
            _git(repo, "add", "c")
            done = _git(repo, "-c", "x.y=a rebase", "commit", "-q", "-n", "-m", "manual", check=False)
            assert done.returncode != 0, "paused-rebase state does not vouch for a hand commit"
            _git(repo, "rebase", "--abort", check=False)
        test_ordinary_commits_pass()
        test_rebase_commits_through_its_sequencer()
    finally:
        EXTRA_ENV.clear()


def test_git_named_git_exe_is_still_git():
    """Git for Windows runs as git.exe: its history operations pass, its -n is refused."""
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        bindir = pathlib.Path(d) / "bin"
        bindir.mkdir()
        (bindir / "git.exe").symlink_to(shutil.which("git"))
        exe = str(bindir / "git.exe")
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")} | EXTRA_ENV

        def run(*args):
            return subprocess.run([exe, *args], cwd=str(repo), capture_output=True, text=True,
                                  timeout=60, env=env)
        _commit_file(repo, "a")
        _git(repo, "checkout", "-q", "-b", "side")
        _commit_file(repo, "b")
        _git(repo, "checkout", "-q", "main")
        _commit_file(repo, "c")
        done = run("cherry-pick", "side")
        assert done.returncode == 0, ("git.exe cherry-pick", done.stderr)
        (repo / "d").write_text("d\n")
        _git(repo, "add", "d")
        done = run("commit", "-q", "-n", "-m", "d")
        assert done.returncode != 0 and "pre-commit did not run" in done.stderr, done.stderr


def test_the_post_commit_amend_runs_no_hook_and_leaves_no_way_round():
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d), post_commit=True)
        assert _commit_file(repo, "a").returncode == 0
        shown = _git(repo, "show", "--name-only", "--format=", "HEAD").stdout.split()
        assert "COUNT.md" in shown, "the post-commit amend landed"
        (repo / ".git/hook-amend.by").write_text(f"{os.getpid()}\n")      # the record an older hook left to be let through
        (repo / "b").write_text("b\n")
        _git(repo, "add", "b")
        done = _git(repo, "commit", "-q", "-n", "-m", "b", check=False)
        assert done.returncode != 0 and "pre-commit did not run" in done.stderr, done.stderr


def test_a_reused_pid_does_not_inherit_a_stale_record():
    """A failed pre-commit leaves its record; a later git commit that reuses the PID and skipped pre-commit must not
    read it as its own. The hook is driven directly from a shell posing as `git commit` (argv from a fake proc
    root), so the PID is known: the record carries that PID and another process's start identity."""
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        fake = pathlib.Path(d) / "proc"
        msg = pathlib.Path(d) / "msg"
        msg.write_text("m\n")
        drive = ('mkdir -p "$FAKE/$$" && printf "git\\0commit\\0" > "$FAKE/$$/cmdline" && '
                 '. .githooks/lib/pre-commit-mark.sh && '
                 'if [ "$MODE" = stale ]; then printf "%s 1\\n" "$$"; else printf "%s %s\\n" "$$" "$(proc_start $$)"; fi '
                 '> ".git/pre-commit.ran.$$" && .githooks/prepare-commit-msg "$MSG" message; rc=$?; exit $rc')
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")} | {
            "PREPARE_COMMIT_MSG_PROC_ROOT": str(fake), "FAKE": str(fake), "MSG": str(msg)}
        for mode, ok in (("stale", False), ("own", True)):
            done = subprocess.run(["bash", "-c", drive], cwd=str(repo), capture_output=True, text=True,
                                  timeout=60, env=env | {"MODE": mode})
            assert (done.returncode == 0) is ok, (mode, done.stderr)
            if not ok:
                assert "pre-commit did not run" in done.stderr, done.stderr


def test_a_record_being_written_is_never_swept():
    """The record is renamed into place complete: a sweep that runs while another commit's pre-commit is writing
    finds no half-written `pre-commit.ran.*` to take for stale, and leaves the live writer's temporary file."""
    with tempfile.TemporaryDirectory() as d:
        repo = _repo(pathlib.Path(d))
        writing = repo / ".git" / ("pre-commit.writing.%d" % os.getpid())   # a live writer, mid-write
        writing.write_text("")
        dead = repo / ".git" / "pre-commit.writing.999999999"             # a writer killed mid-write
        dead.write_text("")
        assert _commit_file(repo, "a").returncode == 0
        assert writing.exists() and not dead.exists()
        mark = subprocess.run(["bash", "-c", ". .githooks/lib/pre-commit-mark.sh && mark_pre_commit_ran && "
                               "cat \"$(pre_commit_mark_path $PPID)\" && ls .git | grep -c '^pre-commit.writing' ; true"],
                              cwd=str(repo), capture_output=True, text=True, timeout=60)
        first, count = mark.stdout.splitlines()[0], mark.stdout.splitlines()[-1]
        assert len(first.split()) == 2 and first.split()[1].isdigit(), mark.stdout
        assert count == "1", "only the live writer's file remains: the rename left no temporary behind"


def test_no_start_identity_never_authenticates():
    """With neither /proc nor a usable ps, pre-commit writes no record and a bare-PID record is not accepted: the
    commit is refused rather than credited on a PID a later process could reuse."""
    with tempfile.TemporaryDirectory() as d:
        bindir = pathlib.Path(d) / "bin"
        bindir.mkdir()
        (bindir / "ps").write_text("#!/bin/sh\nexit 0\n")             # a ps that reports nothing
        (bindir / "ps").chmod(0o755)
        EXTRA_ENV.update({"PREPARE_COMMIT_MSG_PROC_ROOT": "/nonexistent-proc",
                          "PATH": "%s:%s" % (bindir, os.environ["PATH"])})
        try:
            repo = _repo(pathlib.Path(d))
            done = _commit_file(repo, "a")
            assert done.returncode != 0 and "pre-commit did not run" in done.stderr, done.stderr
            assert not list((repo / ".git").glob("pre-commit.ran.*"))
        finally:
            EXTRA_ENV.clear()


if __name__ == "__main__":
    for name, fn in list(globals().items()):
        if name.startswith("test_"):
            fn()
    print("OK")


def test_two_commits_whose_pre_commits_overlap_both_land():
    """2026-11-29: one shared record meant a second commit's pre-commit overwrote the first's, and the first was
    refused as if --no-verify had been used. Each commit's record is its own now."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        repo = _repo(root)
        _commit_file(repo, "base")
        gate = root / "gate"
        # A pre-commit that records itself, then waits until both commits have recorded.
        (repo / ".githooks/pre-commit").write_text(STUB_PRE_COMMIT + (
            # The first waits until the second has recorded itself (their pre-commits overlap); the second then
            # waits a moment, so the two commits end apart and do not race for HEAD (git's own, unrelated lock).
            'n=$(ls %s | wc -l); touch "%s/$PPID"\n'
            'if [ "$n" -eq 0 ]; then for _ in $(seq 100); do [ "$(ls %s | wc -l)" -ge 2 ] && break; sleep 0.1; done;'
            ' else sleep 2; fi\n' % (gate, gate, gate)))
        gate.mkdir()
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        (repo / "x").write_text("x\n")
        _git(repo, "add", "x")
        a = subprocess.Popen(["git", "commit", "-q", "-m", "x"], cwd=str(repo), env=env, stderr=subprocess.PIPE,
                             text=True)
        for _ in range(100):                  # A's pre-commit has recorded itself and is still running
            if any(gate.iterdir()):
                break
            import time
            time.sleep(0.05)
        (repo / "y").write_text("y\n")
        _git(repo, "add", "y")
        b = subprocess.Popen(["git", "commit", "-q", "-m", "y"], cwd=str(repo), env=env, stderr=subprocess.PIPE,
                             stdout=subprocess.PIPE, text=True)
        assert a.wait(60) == 0, a.stderr.read()
        b.wait(60)
        b_err = b.stderr.read()
        # Neither is refused as if pre-commit had been skipped. (A commits the whole index, so y may already be in
        # A's commit and B then has nothing to commit: plain git, not a refusal.)
        assert "pre-commit did not run" not in b_err, b_err
        assert {"x", "y"} <= set(_git(repo, "ls-tree", "--name-only", "HEAD").stdout.split())
