#!/usr/bin/env python3
"""The post-commit hook's COUNT.md and README amend and the pre-commit hook audit, through the real hook in throwaway repositories."""
import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path
import pytest
REPO = Path(__file__).resolve().parents[3]
GIT = ["git", "-c", "user.email=t@example.com", "-c", "user.name=T"]


def run(argv, cwd=None, input=None, env=None, timeout=60, check=False):
    """The command in its own process group, ended whole on a timeout: git starts hooks, checks and editors."""
    p = subprocess.Popen(argv, cwd=cwd, env=env, text=True, start_new_session=True, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, stdin=subprocess.PIPE if input is not None else subprocess.DEVNULL)
    try:
        out, err = p.communicate(input, timeout=timeout)
    except BaseException:
        os.killpg(p.pid, signal.SIGKILL)
        p.communicate()
        raise
    r = subprocess.CompletedProcess(argv, p.returncode, out, err)
    if check:
        r.check_returncode()
    return r


def git(cwd, *args, check=True, env=None, input=None):
    return run([*GIT, "-C", str(cwd), *args], check=check, env=env, input=input)


@pytest.fixture
def repo(tmp_path, monkeypatch):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    primary = tmp_path / "primary"
    (primary / "scripts").mkdir(parents=True)
    # The rest of pre-commit's chain, so an allowed commit lands through the real hooks: the dash gate runs
    # for real, and the lint (with its own suite) is stubbed.
    for helper in ("staged_dash_check.py", "bounded_run.py"):
        shutil.copy(REPO / "scripts" / helper, primary / "scripts" / helper)
    (primary / "scripts" / "lint.sh").write_text("exit 0\n")
    for d in ("user", "src/shell", "src/kernel", "todo/11-apps"):
        (primary / d).mkdir(parents=True, exist_ok=True)
    (primary / "user" / "a.c").write_text("a\n")
    (primary / "src" / "shell" / "cmds.c").write_text("c\n")
    (primary / "src" / "kernel" / "k.c").write_text("k\n")
    (primary / "COUNT.md").write_text("0\n")
    git(tmp_path, "init", "-q", "-b", "main", str(primary))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "seed")
    # The hooks find the repository root as their own parent, so they sit in this repository's .githooks
    # (untracked: never part of a staged change).
    hooks = primary / ".githooks"
    (hooks / "lib").mkdir(parents=True)
    for name in ("pre-commit", "prepare-commit-msg", "commit-msg"):
        shutil.copy(REPO / ".githooks" / name, hooks / name)
    for lib in (REPO / ".githooks" / "lib").iterdir():
        shutil.copy(lib, hooks / "lib" / lib.name)
    git(primary, "worktree", "add", "-q", "--detach", str(tmp_path / "wt-second"))
    return {"tmp": tmp_path, "primary": primary, "second": tmp_path / "wt-second", "hooks": hooks, "state": state}


def head(tree):
    return git(tree, "log", "-1", "--format=%s").stdout.strip()


def stage(tree, rel, text="changed\n"):
    p = tree / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text)
    git(tree, "add", "--", rel)


def test_post_commit_run_by_hand_amends_nothing(repo):
    tree = repo["second"]
    shutil.copy(REPO / ".githooks" / "post-commit", tree / "post-commit.sh")
    before = git(tree, "rev-parse", "HEAD").stdout
    env = {k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"}
    run(["bash", "post-commit.sh"], cwd=tree, timeout=60, env=env)
    assert git(tree, "rev-parse", "HEAD").stdout == before
    assert (tree / "COUNT.md").read_text() != "0\n"                   # refreshed, as COUNT_ONLY=1 does


def test_a_linked_worktree_commit_is_amended_by_the_hook_git_runs(repo):
    p, tree = repo["primary"], repo["second"]
    shutil.copy(REPO / ".githooks" / "post-commit", repo["hooks"] / "post-commit")
    (repo["hooks"] / "post-commit").chmod(0o755)
    stage(tree, "user/a.c")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x"], cwd=tree, timeout=60,
            env=os.environ.copy())
    assert r.returncode == 0 and git(tree, "show", "HEAD:COUNT.md").stdout != "0\n", r
    assert git(p, "show", "HEAD:COUNT.md").stdout == "0\n"
README_TEXT = "<!-- COUNT-BADGE:START -->\nold\n<!-- COUNT-BADGE:END -->\n"
EMIT = "import subprocess, sys\nsys.stdout.write(subprocess.run(['git', 'show', 'HEAD:README.md'], capture_output=True,\n    text=True, timeout=20).stdout)\n"


@pytest.mark.parametrize("case", ["clean", "dirty", "staged before", "staged during", "mode during", "executable"])
def test_post_commit_never_replaces_another_readme_edit(repo, case):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    during = {"staged during": "import pathlib\np = pathlib.Path('README.md')\nold = p.read_text()\n"
                               "p.write_text('staged edit\\n')\n"
                               "subprocess.run(['git', 'add', 'README.md'], timeout=20)\np.write_text(old)\n",
              "mode during": "subprocess.run(['git', 'update-index', '--chmod=+x', 'README.md'], timeout=20)\n"}
    (p / "scripts" / "site" / "build.py").write_text(EMIT + during.get(case, ""))
    git(p, "add", "--", "README.md", "scripts/site")
    if case == "executable":
        (p / "README.md").chmod(0o755)
        git(p, "add", "--", "README.md")
    git(p, "commit", "-qm", "readme")
    if case == "staged before":
        (p / "README.md").write_text("staged edit\n")
        git(p, "add", "--", "README.md")
        (p / "README.md").write_text(README_TEXT)
    if case == "dirty":
        (p / "README.md").write_text("mine\n")
    shutil.copy(REPO / ".githooks" / "post-commit", repo["hooks"] / "post-commit")
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / "src/kernel/k.c").write_text("k2\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    assert r.returncode == 0, r
    head, index, work = git(p, "show", "HEAD:README.md").stdout, git(p, "show", ":README.md").stdout, \
        (p / "README.md").read_text()
    # HEAD always gets the synced README and COUNT.md (the site check reads them there); another edit stays its own.
    assert "img.shields.io" in head and git(p, "show", "HEAD:COUNT.md").stdout != "0\n", r
    assert index == {"staged before": "staged edit\n", "staged during": "staged edit\n",
                     "mode during": README_TEXT}.get(case, head), r
    assert work == {"clean": head, "executable": head, "dirty": "mine\n"}.get(case, README_TEXT), r
    modes = git(p, "ls-tree", "HEAD", "--", "README.md").stdout[:6], git(p, "ls-files", "-s", "README.md").stdout[:6]
    assert modes == {"mode during": ("100644", "100755"), "executable": ("100755", "100755")}.get(case, ("100644", "100644")), r


def test_a_manual_refresh_brings_a_clean_readme_along(repo):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    env = {k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"}
    r = run(["bash", str(REPO / ".githooks" / "post-commit")], cwd=p, timeout=60, env=env)
    assert "img.shields.io" in (p / "README.md").read_text(), r
    assert git(p, "show", "HEAD:README.md").stdout == README_TEXT and git(p, "diff", "--cached", "--name-only").stdout == ""


def test_a_linked_readme_is_never_written_through(repo):
    p = repo["primary"]
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    (p / "intro.md").write_text(README_TEXT)
    (p / "README.md").symlink_to("intro.md")
    git(p, "add", "--", "README.md", "intro.md", "scripts/site")
    git(p, "commit", "-qm", "link")
    (p / "intro.md").write_text("mine\n")
    shutil.copy(REPO / ".githooks" / "post-commit", repo["hooks"] / "post-commit")
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / "src/kernel/k.c").write_text("k2\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env=os.environ.copy())
    assert r.returncode == 0 and (p / "intro.md").read_text() == "mine\n", r
    run(["bash", str(REPO / ".githooks" / "post-commit")], cwd=p, timeout=60,
        env={k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"})
    assert (p / "intro.md").read_text() == "mine\n" and (p / "README.md").is_symlink()
    assert git(p, "show", "HEAD:COUNT.md").stdout != "0\n"


@pytest.mark.parametrize("staged", [True, False])
def test_a_failed_index_publish_is_reported_without_a_command(repo, staged):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    if staged:
        (p / "README.md").write_text("staged edit\n")
        git(p, "add", "--", "README.md")
    hook = (REPO / ".githooks" / "post-commit").read_text()
    assert hook.count('if mv -f "$lock" "$idx"; then') == 1
    (repo["hooks"] / "post-commit").write_text(hook.replace('if mv -f "$lock" "$idx"; then', "if false; then"))
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / "src/kernel/k.c").write_text("k2\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    # It names the state, not a command: any reset run later can drop what was staged in between.
    assert f"still holds the old COUNT.md{'' if staged else ' and README.md'}\n" in r.stderr, r
    assert "HEAD is unchanged" not in r.stderr and "reset" not in r.stderr, r
    assert git(p, "show", "HEAD:COUNT.md").stdout != "0\n" and "img.shields.io" in git(p, "show", "HEAD:README.md").stdout
    if staged:
        assert git(p, "show", ":README.md").stdout == (p / "README.md").read_text() == "staged edit\n"
    else:                                                             # a clean working README still follows HEAD
        assert (p / "README.md").read_text() == git(p, "show", "HEAD:README.md").stdout


@pytest.mark.parametrize("by_hand", [True, False])
@pytest.mark.parametrize("case", ["assume-unchanged edit", "hard link"])
def test_publishing_readme_reads_the_file_and_writes_a_new_one(repo, case, by_hand):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "README.md").chmod(0o640)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    if case == "hard link":
        (repo["tmp"] / "backup.md").hardlink_to(p / "README.md")
    else:
        git(p, "update-index", "--assume-unchanged", "README.md")
        (p / "README.md").write_text("mine\n")
    hook = REPO / ".githooks" / "post-commit"
    if by_hand:
        run(["bash", str(hook)], cwd=p, timeout=60, env={k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"})
    else:
        shutil.copy(hook, repo["hooks"] / "post-commit")
        (repo["hooks"] / "post-commit").chmod(0o755)
        (p / "src/kernel/k.c").write_text("k2\n")
        run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
        assert "img.shields.io" in git(p, "show", "HEAD:README.md").stdout
    if case == "hard link":
        assert (repo["tmp"] / "backup.md").read_text() == README_TEXT
        assert "img.shields.io" in (p / "README.md").read_text() and (p / "README.md").stat().st_mode & 0o777 == 0o640
    else:
        assert (p / "README.md").read_text() == "mine\n"
    assert not list(p.glob(".README.md.*"))


def test_a_second_manual_refresh_keeps_an_unstaged_reversal(repo):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    env = {k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"}
    hook = ["bash", str(REPO / ".githooks" / "post-commit")]
    run(hook, cwd=p, timeout=60, env=env)
    git(p, "add", "--", "README.md")
    (p / "README.md").write_text(README_TEXT)                         # reversed in the working tree only
    run(hook, cwd=p, timeout=60, env=env)
    assert (p / "README.md").read_text() == README_TEXT and "img.shields.io" in git(p, "show", ":README.md").stdout


@pytest.mark.parametrize("index_fails", [False, True])
@pytest.mark.parametrize("edited", [False, True])
def test_a_readme_that_cannot_be_written_is_reported(repo, edited, index_fails):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    hook = (REPO / ".githooks" / "post-commit").read_text()
    if index_fails:
        hook = hook.replace('if mv -f "$lock" "$idx"; then', "if false; then")
    (repo["hooks"] / "post-commit").write_text(hook)
    (repo["hooks"] / "post-commit").chmod(0o755)
    if edited:
        (p / "README.md").write_text("mine\n")
    (p / "src/kernel/k.c").write_text("k2\n")
    p.chmod(0o555)
    try:
        r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
                timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    finally:
        p.chmod(0o755)
    assert "img.shields.io" in git(p, "show", "HEAD:README.md").stdout, r
    assert ("README.md could not be written" in r.stderr) == (not edited), r
    if edited:
        assert (p / "README.md").read_text() == "mine\n"
    else:
        assert (p / "README.md").read_text() == README_TEXT           # as it was, and the report says so


def test_a_held_index_lock_leaves_the_commit_and_every_entry_alone(repo):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT + "open('.git/index.lock', 'x').close()\n")
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    (p / "README.md").write_text("staged edit\n")
    git(p, "add", "--", "README.md")
    shutil.copy(REPO / ".githooks" / "post-commit", repo["hooks"] / "post-commit")
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / "src/kernel/k.c").write_text("k2\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    assert (p / ".git" / "index.lock").exists(), r                    # never another process's lock to remove
    (p / ".git" / "index.lock").unlink()
    assert "could not be committed" in r.stderr and "run" not in r.stderr.split("could not be committed")[1], r
    assert git(p, "show", "HEAD:README.md").stdout == README_TEXT
    assert git(p, "show", ":README.md").stdout == (p / "README.md").read_text() == "staged edit\n"
    # as the report says, the next commit brings them
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    (p / "src/kernel/k.c").write_text("k3\n")
    run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "y", "--only", "src/kernel/k.c"], cwd=p,
        timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    assert "img.shields.io" in git(p, "show", "HEAD:README.md").stdout and git(p, "show", "HEAD:COUNT.md").stdout != "0\n"
    assert git(p, "show", ":README.md").stdout == (p / "README.md").read_text() == "staged edit\n"


@pytest.mark.parametrize("case", ["lock held", "HEAD moved", "HEAD moved during the count"])
def test_a_count_only_amend_is_pinned_and_a_refusal_is_reported(repo, case):
    p = repo["primary"]
    (p / "intro.md").write_text(README_TEXT)
    (p / "README.md").symlink_to("intro.md")                          # no README to sync: COUNT.md alone is amended
    git(p, "add", "--", "README.md", "intro.md")
    git(p, "commit", "-qm", "link")
    hook = (REPO / ".githooks" / "post-commit").read_text()
    call = "if plumb_amend; then"
    assert hook.count(call) == 1
    move = 'b="$(git commit-tree -p HEAD -m theirs "HEAD^{tree}")"; git update-ref HEAD "$b"; echo "$b" > "$ROOT/.git/b"\n'
    if case == "lock held":
        edited = hook.replace(call, ': > "$ROOT/.git/index.lock"\n' + call)
    elif case == "HEAD moved":
        edited = hook.replace(call, move + call)
    else:
        start = "# Vendored files to exclude"
        assert hook.count(start) == 1
        edited = hook.replace(start, move + start)
    (repo["hooks"] / "post-commit").write_text(edited)
    (repo["hooks"] / "post-commit").chmod(0o755)
    env = {**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com",
           "GIT_AUTHOR_NAME": "T", "GIT_AUTHOR_EMAIL": "t@example.com"}
    (p / "src/kernel/k.c").write_text("k2\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env=env)
    assert r.returncode == 0 and "the new COUNT.md could not be committed" in r.stderr, r
    assert git(p, "show", "HEAD:COUNT.md").stdout == "0\n"
    if case == "lock held":
        (p / ".git" / "index.lock").unlink()
        assert git(p, "log", "-1", "--format=%s").stdout == "x\n"
    else:                                                             # the later commit keeps its identity
        assert git(p, "rev-parse", "HEAD").stdout == (p / ".git" / "b").read_text()
    (repo["hooks"] / "post-commit").write_text(hook)                  # as the report says, the next commit brings it
    (p / "src/kernel/k.c").write_text("k3\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "y", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env=env)
    assert "post-commit:" not in r.stderr and git(p, "show", "HEAD:COUNT.md").stdout != "0\n", r
    assert git(p, "log", "-1", "--format=%s").stdout == "y\n" and git(p, "diff", "--cached", "--name-only").stdout == ""
    assert (p / "README.md").is_symlink() and git(p, "ls-tree", "HEAD", "--", "README.md").stdout[:6] == "120000"


def test_an_unchanged_readme_is_not_rewritten(repo):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    env = {k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"}
    hook = ["bash", str(REPO / ".githooks" / "post-commit")]
    for _ in range(3):                                                # the badge's own line counts, so it settles
        run(hook, cwd=p, timeout=60, env=env)
        git(p, "commit", "-qm", "badge", "--allow-empty", "--only", "README.md", "COUNT.md")
    before = (p / "README.md").stat()
    run(hook, cwd=p, timeout=60, env=env)
    after = (p / "README.md").stat()
    assert (after.st_ino, after.st_mtime_ns) == (before.st_ino, before.st_mtime_ns)


@pytest.mark.parametrize("by_hand", [True, False])
@pytest.mark.parametrize("link", ["hard", "symbolic"])
def test_count_is_never_written_through_a_link(repo, link, by_hand):
    p = repo["primary"]
    other = repo["tmp"] / "mine.md"
    other.write_text("mine\n")
    (p / "COUNT.md").unlink()
    if link == "hard":
        (p / "COUNT.md").hardlink_to(other)
    else:
        (p / "COUNT.md").symlink_to(other)
    hook = REPO / ".githooks" / "post-commit"
    if by_hand:
        run(["bash", str(hook)], cwd=p, timeout=60, env={k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"})
    else:
        shutil.copy(hook, repo["hooks"] / "post-commit")
        (repo["hooks"] / "post-commit").chmod(0o755)
        (p / "src/kernel/k.c").write_text("k2\n")
        run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", "src/kernel/k.c"], cwd=p,
            timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
        assert git(p, "show", "HEAD:COUNT.md").stdout == (p / "COUNT.md").read_text()
        assert git(p, "ls-tree", "HEAD", "--", "COUNT.md").stdout[:6] == "100644"
    assert other.read_text() == "mine\n" and "Line Count" in (p / "COUNT.md").read_text()
    assert not (p / "COUNT.md").is_symlink() and not list(p.glob(".COUNT.md.*"))


def test_the_amend_keeps_every_other_entry(repo):
    p = repo["primary"]
    for name in ("a b.txt", "caf\u00e9.txt", "t\tab.txt", "x COUNT.md", "README.md.bak", "sub/COUNT.md"):
        (p / name).parent.mkdir(exist_ok=True)
        (p / name).write_text(name)
    (p / "run.sh").write_text("x")
    (p / "run.sh").chmod(0o755)
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "-A", "--", "a b.txt", "caf\u00e9.txt", "t\tab.txt", "x COUNT.md", "README.md.bak", "sub", "run.sh",
        "README.md", "scripts/site")
    git(p, "commit", "-qm", "names")
    before = git(p, "ls-tree", "-r", "HEAD").stdout.splitlines()
    shutil.copy(REPO / ".githooks" / "post-commit", repo["hooks"] / "post-commit")
    (repo["hooks"] / "post-commit").chmod(0o755)
    run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--allow-empty"], cwd=p,
        timeout=60, env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    after = git(p, "ls-tree", "-r", "HEAD").stdout.splitlines()
    changed = {x.split("\t")[1] for x in set(before) ^ set(after)}
    assert changed == {"COUNT.md", "README.md"} and len(before) == len(after)
    assert git(p, "status", "--porcelain", "-uno").stdout == ""


def commit_with_hook(repo, hook_text, path="src/kernel/k.c", text="k2\n"):
    p = repo["primary"]
    (repo["hooks"] / "post-commit").write_text(hook_text)
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / path).write_text(text)
    return run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qm", "x", "--only", path], cwd=p, timeout=60,
               env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})


@pytest.mark.parametrize("broken", ["filter fails", "filter drops an entry"])
def test_a_failed_amend_step_never_drops_a_file(repo, broken):
    p = repo["primary"]
    names = git(p, "ls-tree", "-r", "--name-only", "HEAD").stdout
    hook = (REPO / ".githooks" / "post-commit").read_text()
    filt = """awk -F '\\t' -v r="$rb" '$2 != "COUNT.md\""""
    assert hook.count(filt) == 1
    hook = hook.replace(filt, filt.replace("awk", "false") if broken == "filter fails"
                        else filt.replace("'$2", "'$2 != \"src\" && $2"))
    r = commit_with_hook(repo, hook)
    assert "could not be committed" in r.stderr and git(p, "ls-tree", "-r", "--name-only", "HEAD").stdout == names, r
    assert git(p, "show", "HEAD:src/kernel/k.c").stdout == "k2\n" and git(p, "diff", "--cached", "--name-only").stdout == ""


@pytest.mark.parametrize("backend", ["files", "reftable"])
def test_a_busy_ref_is_refused_at_once(repo, backend):
    p = repo["primary"]
    if backend == "reftable":
        p = repo["tmp"] / "reftable"                                  # git cannot migrate one that has worktrees
        if run([*GIT, "init", "-q", "--ref-format=reftable", str(p)], cwd=repo["tmp"], timeout=60).returncode:
            pytest.skip("this git has no reftable")
        (p / "src" / "kernel").mkdir(parents=True)
        (p / "src/kernel/k.c").write_text("k\n")
        (p / "COUNT.md").write_text("0\n")
        git(p, "add", "--", "src", "COUNT.md")
        git(p, "commit", "-qm", "seed")
        (repo["tmp"] / "ref-hooks").mkdir()                          # the fixture's other hooks stay out of it
        repo = {**repo, "primary": p, "hooks": repo["tmp"] / "ref-hooks"}
        lock = p / ".git" / "reftable" / "tables.list.lock"
    else:
        lock = p / ".git" / (git(p, "symbolic-ref", "HEAD").stdout.strip() + ".lock")
    git(p, "config", "core.filesRefLockTimeout", "-1")
    git(p, "config", "reftable.lockTimeout", "-1")
    hook = (REPO / ".githooks" / "post-commit").read_text()
    call = "if plumb_amend; then"
    assert hook.count(call) == 1
    r = commit_with_hook(repo, hook.replace(call, f': > "{lock}"\n' + call))
    lock.unlink()
    assert r.returncode == 0 and "could not be committed" in r.stderr, r
    assert not (p / ".git" / "index.lock").exists() and git(p, "show", "HEAD:COUNT.md").stdout == "0\n"


@pytest.mark.parametrize("markers", ["no end", "no start", "reversed", "two pairs", "one line"])
def test_broken_badge_markers_never_cost_readme_text(repo, markers):
    p = repo["primary"]
    start, end = "<!-- COUNT-BADGE:START -->\n", "<!-- COUNT-BADGE:END -->\n"
    body = {"no end": start, "no start": end, "reversed": end + start, "two pairs": (start + end) * 2,
            "one line": start.strip() + end}[markers]
    text = "# Top\n" + body + "the rest\n"
    (p / "README.md").write_text(text)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    r = commit_with_hook(repo, (REPO / ".githooks" / "post-commit").read_text())
    assert "COUNT-BADGE" in r.stderr and git(p, "show", "HEAD:README.md").stdout == (p / "README.md").read_text() == text, r
    assert git(p, "show", "HEAD:COUNT.md").stdout != "0\n" and git(p, "status", "--porcelain", "-uno").stdout == ""


@pytest.mark.parametrize("kind", ["directory", "link to a directory"])
def test_count_is_never_moved_into_a_directory(repo, kind):
    p = repo["primary"]
    (p / "COUNT.md").unlink()
    target = p / "COUNT.md"
    if kind != "directory":
        target = repo["tmp"] / "dir"
        (p / "COUNT.md").symlink_to(target)
    target.mkdir()
    r = run(["bash", str(REPO / ".githooks" / "post-commit")], cwd=p, timeout=60,
            env={k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"})
    assert list(target.iterdir()) == [] and not list(p.glob(".COUNT.md.*"))
    if kind == "directory":
        assert "COUNT.md could not be written" in r.stderr, r
    else:
        assert (p / "COUNT.md").is_file() and not (p / "COUNT.md").is_symlink()


def test_a_count_that_cannot_be_generated_changes_nothing(repo):
    hook = (REPO / ".githooks" / "post-commit").read_text()
    write = 'if ! cat > "$COUNT_TARGET" << EOF'
    assert hook.count(write) == 1
    p = repo["primary"]
    r = commit_with_hook(repo, hook.replace(write, 'if ! { head -c 10 > "$COUNT_TARGET"; false; } << EOF'))   # a short write
    assert "could not be generated" in r.stderr and git(p, "show", "HEAD:COUNT.md").stdout == "0\n", r
    assert (p / "COUNT.md").read_text() == "0\n"


def monitor(repo):
    """A filesystem monitor that records every question it is asked, and the record."""
    asked, script = repo["tmp"] / "asked", repo["tmp"] / "monitor"
    script.write_text(f'#!/bin/sh\necho asked >> "{asked}"\nprintf "token\\0/\\0"\n')
    script.chmod(0o755)
    return script, asked


def test_post_commit_never_waits_for_a_filesystem_monitor(repo):
    p = repo["primary"]
    script, asked = monitor(repo)
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    git(p, "config", "core.fsmonitor", str(script))
    git(p, "ls-files", "-s", "--", "README.md")
    assert asked.exists(), "the monitor answers the plain lookup"
    hook = (REPO / ".githooks" / "post-commit").read_text()
    shebang, rest = hook.split("\n", 1)
    r = commit_with_hook(repo, f'{shebang}\nrm -f "{asked}"\n{rest}')          # what git asked before the hook ran is not ours
    assert r.returncode == 0 and git(p, "show", "HEAD:COUNT.md").stdout != "0\n", r
    assert not asked.exists()


def test_a_local_replacement_never_becomes_committed_text(repo):
    p = repo["primary"]
    (p / "README.md").write_text("old text\n")
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "old")
    old = git(p, "rev-parse", "HEAD:README.md").stdout.strip()
    (p / "README.md").write_text("new text\n")
    git(p, "add", "--", "README.md")
    git(p, "commit", "-qm", "new")
    git(p, "replace", git(p, "rev-parse", "HEAD:README.md").stdout.strip(), old)
    assert git(p, "show", "HEAD:README.md").stdout == "old text\n", "the replacement is live"
    r = commit_with_hook(repo, (REPO / ".githooks" / "post-commit").read_text())
    assert r.returncode == 0 and git(p, "show", "HEAD:COUNT.md").stdout != "0\n", r
    assert git(p, "--no-replace-objects", "show", "HEAD:README.md").stdout == "new text\n"
    assert (p / "README.md").read_text() == "new text\n"


def raw_commit(tree, rev):
    return subprocess.run([*GIT, "cat-file", "commit", rev], cwd=tree, capture_output=True, timeout=20, check=True).stdout


def test_the_amend_changes_only_the_commits_tree(repo):
    p = repo["primary"]
    hook = (REPO / ".githooks" / "post-commit").read_text()
    shebang, rest = hook.split("\n", 1)
    git(p, "config", "i18n.logOutputEncoding", "ASCII//TRANSLIT")
    git(p, "config", "i18n.commitEncoding", "ISO-8859-1")
    (repo["hooks"] / "post-commit").write_text(f"{shebang}\ngit update-ref refs/before HEAD\n{rest}")
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / "src/kernel/k.c").write_text("k2\n")
    message = "lanes: \u00a757 caf\u00e9\n\n\n gpgsig in the text\ngpgsig kept\n\nno newline at the end".encode("latin-1")
    (repo["tmp"] / "message").write_bytes(message)
    run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-q", "--cleanup=verbatim", "-F", str(repo["tmp"] / "message"),
         "--author=Other <o@example.com>", "--date=2020-01-02T03:04:05+0200", "--only", "src/kernel/k.c"], cwd=p, timeout=60,
        env={**os.environ, "GIT_COMMITTER_NAME": "T", "GIT_COMMITTER_EMAIL": "t@example.com"})
    before, after = raw_commit(p, "refs/before"), raw_commit(p, "HEAD")
    assert b"encoding ISO-8859-1" in after and after.endswith(message)
    assert before.split(b"\n", 1)[0] != after.split(b"\n", 1)[0] and before.split(b"\n", 1)[1] == after.split(b"\n", 1)[1]
    assert git(p, "show", "HEAD:COUNT.md").stdout != "0\n"


def test_a_signed_commit_keeps_its_signature(repo):
    p = repo["primary"]
    key = repo["tmp"] / "key"
    if not shutil.which("ssh-keygen"):
        pytest.skip("no ssh-keygen")
    run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)], cwd=p, timeout=30)
    signers = repo["tmp"] / "signers"
    signers.write_text("t@example.com " + key.with_suffix(".pub").read_text())
    for name, value in (("gpg.format", "ssh"), ("user.signingKey", str(key)), ("gpg.ssh.allowedSignersFile", str(signers)),
                        ("commit.gpgSign", "true")):
        git(p, "config", name, value)
    (repo["tmp"] / "message").write_text("x\n\n" + "a long message\n" * 20000)         # larger than a pipe holds
    shutil.copy(REPO / ".githooks" / "post-commit", repo["hooks"] / "post-commit")
    (repo["hooks"] / "post-commit").chmod(0o755)
    (p / "src/kernel/k.c").write_text("k2\n")
    r = run([*GIT, "-c", f"core.hooksPath={repo['hooks']}", "commit", "-qF", str(repo["tmp"] / "message"), "--only",
             "src/kernel/k.c"], cwd=p, timeout=60, env={**os.environ, "SHELLOPTS": "pipefail", "GIT_COMMITTER_NAME": "T",
                                                        "GIT_COMMITTER_EMAIL": "t@example.com"})
    assert r.returncode == 0 and "the commit is signed" in r.stderr, r
    git(p, "verify-commit", "HEAD")
    assert git(p, "show", "HEAD:COUNT.md").stdout == "0\n" and git(p, "status", "--porcelain", "-uno").stdout == ""


def test_the_committed_readme_keeps_its_bytes(repo):
    p = repo["primary"]
    text = (b"caf\xc3\xa9\r\n<!-- COUNT-BADGE:START -->\r\nold\r\n<!-- COUNT-BADGE:END -->\r\nlast line, no newline")
    (p / ".gitattributes").write_text("README.md -text\n")
    (p / "README.md").write_bytes(text)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(
        "import subprocess, sys\nsys.stdout.buffer.write(subprocess.run(['git', 'show', 'HEAD:README.md'],\n"
        "    capture_output=True, timeout=20).stdout)\n")
    git(p, "add", "--", ".gitattributes", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    git(p, "config", "core.autocrlf", "true")
    r = commit_with_hook(repo, (REPO / ".githooks" / "post-commit").read_text())
    out = subprocess.run([*GIT, "cat-file", "blob", "HEAD:README.md"], cwd=p, capture_output=True, timeout=20).stdout
    before, _, after = out.partition(b"<!-- COUNT-BADGE:START -->\r\n")
    assert before == b"caf\xc3\xa9\r\n" and after.endswith(b"<!-- COUNT-BADGE:END -->\r\nlast line, no newline"), (out, r)
    assert b"old" not in out and b"img.shields.io" in out and (p / "README.md").read_bytes() == out
    assert git(p, "status", "--porcelain", "-uno").stdout == ""


def test_a_crlf_checkout_keeps_its_line_endings(repo):
    p = repo["primary"]
    (p / ".gitattributes").write_text("/README.md text eol=crlf\n")
    (p / "README.md").write_bytes(b"caf\xc3\xa9\r\n<!-- COUNT-BADGE:START -->\r\n<!-- COUNT-BADGE:END -->\r\n")
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", ".gitattributes", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    r = commit_with_hook(repo, (REPO / ".githooks" / "post-commit").read_text())
    shown = subprocess.run([*GIT, "cat-file", "blob", "HEAD:README.md"], cwd=p, capture_output=True, timeout=20).stdout
    assert b"img.shields.io" in shown and b"\r" not in shown, r
    assert (p / "README.md").read_bytes() == shown.replace(b"\n", b"\r\n")
    assert git(p, "status", "--porcelain", "-uno").stdout == ""


def test_a_hangup_after_the_ref_moves_still_publishes_the_index(repo):
    p = repo["primary"]
    hook = (REPO / ".githooks" / "post-commit").read_text()
    publish = '    if mv -f "$lock" "$idx"; then'
    assert hook.count(publish) == 1
    commit_with_hook(repo, hook.replace(publish, "    kill -HUP $$\n" + publish))
    assert git(p, "show", "HEAD:COUNT.md").stdout != "0\n" and git(p, "diff", "--cached", "--name-only").stdout == ""
    assert not (p / ".git" / "index.lock").exists()


def test_a_hangup_while_the_lock_is_taken_leaves_no_lock(repo):
    p = repo["primary"]
    hook = (REPO / ".githooks" / "post-commit").read_text()
    owned = '    LOCK_OWNED="$lock"\n'
    assert hook.count(owned) == 1
    commit_with_hook(repo, hook.replace(owned, "    kill -HUP $$\n" + owned))
    assert not (p / ".git" / "index.lock").exists()
    git(p, "add", "--", "src/kernel/k.c")


@pytest.mark.parametrize("by_hand", [True, False])
@pytest.mark.parametrize("driver", ["mine", "unset"])
def test_post_commit_starts_no_filter(repo, driver, by_hand):
    p = repo["primary"]
    (p / "README.md").write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    (p / ".git" / "info").mkdir(exist_ok=True)
    (p / ".git" / "info" / "attributes").write_text(f"COUNT.md filter={driver}\nREADME.md filter={driver}\n")
    started = repo["tmp"] / "started"
    for side in ("clean", "smudge"):
        git(p, "config", f"filter.{driver}.{side}", f"touch '{started}'; cat")
    git(p, "hash-object", "README.md")
    assert started.exists(), "the driver answers git"
    started.unlink()
    hook = REPO / ".githooks" / "post-commit"
    if by_hand:
        r = run(["bash", str(hook)], cwd=p, timeout=60, env={k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"})
    else:
        shebang, rest = hook.read_text().split("\n", 1)
        r = commit_with_hook(repo, f'{shebang}\nrm -f "{started}"\n{rest}')           # git's own commit may have run it
    assert r.returncode == 0 and not started.exists() and (p / "COUNT.md").read_text() != "0\n", r


@pytest.mark.parametrize("kind", ["link", "pipe", "gone", "directory", "unreadable", "edit", "big", "mode"])
@pytest.mark.parametrize("when", ["before", "between"])
def test_what_is_put_in_readmes_place_is_kept(repo, kind, when):
    p = repo["primary"]
    readme = p / "README.md"
    readme.write_text(README_TEXT)
    (p / "scripts" / "site").mkdir()
    (p / "scripts" / "site" / "build.py").write_text(EMIT)
    git(p, "add", "--", "README.md", "scripts/site")
    git(p, "commit", "-qm", "readme")
    other = repo["tmp"] / "same.md"
    other.write_text(README_TEXT)
    put = {"link": f"ln -sf '{other}' README.md", "pipe": "rm -f README.md; mkfifo README.md", "gone": "rm -f README.md",
           "directory": "rm -f README.md; mkdir README.md", "unreadable": "chmod 0 README.md",
           "edit": "echo mine >> README.md", "big": "truncate -s 4G README.md", "mode": "chmod 755 README.md"}[kind]
    hook = (REPO / ".githooks" / "post-commit").read_text()
    if when == "before":
        place, text = "publish_readme() {\n", f'publish_readme() {{\n( cd "$ROOT" && {put} )\n'
    else:
        place = "    if not staged() and read(most) == found:\n"
        text = f'    subprocess.run("""{put}""", shell=True, cwd=root, timeout=20)\n' + place
    assert hook.count(place) == 1
    if kind == "big":                                          # a sparse file: reading it whole would not fit in this
        text = 'ulimit -v 2000000\n' + text if when == "before" else text.replace(
            "    subprocess", "    import resource; resource.setrlimit(resource.RLIMIT_AS, (2 << 30, 2 << 30))\n    subprocess", 1)
    r = commit_with_hook(repo, hook.replace(place, text))
    kept = {"link": readme.is_symlink, "pipe": readme.is_fifo, "gone": lambda: not readme.exists(), "directory": readme.is_dir,
            "unreadable": lambda: readme.stat().st_mode & 0o777 == 0, "mode": lambda: readme.stat().st_mode & 0o777 == 0o755,
            "big": lambda: readme.stat().st_size == 4 << 30,
            "edit": lambda: readme.read_text() == README_TEXT + "mine\n"}[kind]
    assert kept() and other.read_text() == README_TEXT and not list(p.glob(".README.md.*")), r
    assert ("README.md could not be written" in r.stderr) == (kind == "unreadable"), r


def test_precommit_hook_audit_survives_unstaged_deletion_and_dies_with_the_hook(repo):
    """The staged hook audit runs from the exported index, so an unstaged deletion
    of the auditor cannot skip it, a missing auditor fails closed, and a signal to the hook alone stops
    the audit and removes its scratch tree."""
    primary, hooks, tmp = repo["primary"], repo["hooks"], repo["tmp"]
    git(primary, "config", "core.hooksPath", str(hooks))
    auditor = primary / "scripts" / "audit-hooks.sh"
    auditor.write_text("#!/usr/bin/env bash\necho 'DRIFT: fake manifest row missing'\nexit 1\n")
    git(primary, "add", "scripts/audit-hooks.sh")
    r0 = git(primary, "commit", "-qm", "fake auditor", check=False, env=os.environ.copy())
    assert r0.returncode == 0, r0.stdout + r0.stderr

    # 1. Unstaged deletion of the auditor: the index still holds it, so the audit still runs and blocks.
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    (primary / ".claude" / "hooks" / "new_hook.py").write_text("print('x')\n")
    git(primary, "add", ".claude/hooks/new_hook.py")
    auditor.unlink()
    r1 = git(primary, "commit", "-qm", "hook change", check=False, env=os.environ.copy())
    assert r1.returncode != 0 and "DRIFT: fake manifest row missing" in r1.stdout + r1.stderr, r1.stdout + r1.stderr

    # 2. Auditor gone from the index as well: the gate fails closed and says why.
    git(primary, "rm", "-q", "--cached", "scripts/audit-hooks.sh")
    r2 = git(primary, "commit", "-qm", "hook change", check=False, env=os.environ.copy())
    out2 = r2.stdout + r2.stderr
    assert r2.returncode != 0 and "commit blocked" in out2 and "audit-hooks.sh" in out2, out2

    # 3. TERM to the hook process alone stops the running audit and removes the exported tree.
    info = tmp / "audit-info"
    auditor.write_text(f"#!/usr/bin/env bash\necho \"$$ $PWD\" > '{info}'\nsleep 120\n")
    git(primary, "add", "scripts/audit-hooks.sh")
    commit = subprocess.Popen(["git", "-C", str(primary), "commit", "-qm", "hook change"],
                              start_new_session=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              env={**os.environ, "STAGED_TREE_GRACE": "2"})
    try:
        deadline = time.monotonic() + 60
        while not info.exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        audit_pid, tree = info.read_text().split(maxsplit=1)
        tree = tree.strip()
        def hook_process(d: Path) -> bool:
            try:                                 # a process may exit while /proc is being scanned
                return (str(hooks / "pre-commit") in (d / "cmdline").read_bytes().decode(errors="replace")
                        and os.getpgid(int(d.name)) == commit.pid)
            except (OSError, ProcessLookupError):
                return False

        hook_pid = next(int(d.name) for d in Path("/proc").iterdir() if d.name.isdigit() and hook_process(d))
        os.kill(hook_pid, signal.SIGTERM)
        commit.wait(timeout=60)
        end = time.monotonic() + 30
        while Path(f"/proc/{audit_pid}").exists() and time.monotonic() < end:
            time.sleep(0.1)
        assert not Path(f"/proc/{audit_pid}").exists(), "audit outlived the cancelled hook"
        assert not Path(tree).exists(), f"scratch tree {tree} left behind"
        assert commit.returncode != 0
    finally:
        if commit.poll() is None:
            os.killpg(commit.pid, signal.SIGKILL)
            commit.wait(timeout=10)
