#!/usr/bin/env python3
"""Tests for .githooks/post-commit commit-pinned line tally.

Verifies:
1. A commit made beside untracked files, unstaged edits, and staged-but-uncommitted
   edits publishes the exact same COUNT.md tables and README.md badge as a clean
   checkout of the pre-amend commit.
2. Blob deduplication preserves per-path multiplicity across same and different
   buckets, honors VENDORED/VENDORED_DIRS/VENDORED_KEEP, ignores symlinks, and
   matches wc -l newline counting (including files without a trailing newline).
3. Neither a losing concurrent amend hook nor a losing manual COUNT_ONLY refresh
   can overwrite the winning commit's working COUNT.md.
4. Heavy stderr from git cat-file (such as GIT_TRACE_PACK_ACCESS=1) does not
   deadlock the tally.
5. Tallying the real repository completes in under 1.0 second.
"""
from __future__ import annotations

import fcntl
import os
import pathlib
import re
import resource
import shutil
import signal
import subprocess
import tempfile
import time

REPO = pathlib.Path(__file__).resolve().parents[3]
HOOK = REPO / ".githooks" / "post-commit"


def _clean_env(**extra: str) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith(("GIT_CONFIG_KEY_", "GIT_CONFIG_VALUE_"))
    }
    for key in (
        "SKIP_COUNT",
        "COUNT_ONLY",
        "GIT_DIR",
        "GIT_WORK_TREE",
        "GIT_INDEX_FILE",
        "GIT_COMMON_DIR",
        "GIT_PREFIX",
        "GIT_CONFIG",
        "GIT_CONFIG_PARAMETERS",
        "GIT_CONFIG_COUNT",
    ):
        env.pop(key, None)
    env["GIT_CONFIG_GLOBAL"] = os.devnull
    env["GIT_CONFIG_SYSTEM"] = os.devnull
    env["GIT_CONFIG_NOSYSTEM"] = "1"
    env.update(extra)
    return env


def _run_tree(
    cmd: list[str],
    cwd: pathlib.Path,
    env: dict[str, str],
    timeout: float = 120.0,
) -> subprocess.CompletedProcess[str]:
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
    )
    try:
        stdout, stderr = proc.communicate(timeout=timeout)
    except BaseException:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.communicate()
        raise
    return subprocess.CompletedProcess(cmd, proc.returncode, stdout, stderr)


def _git(*args: str, cwd: pathlib.Path, env: dict[str, str] | None = None, check: bool = True) -> str:
    r = _run_tree(
        ["git", *args],
        cwd=cwd,
        env=env if env is not None else _clean_env(),
        timeout=120.0,
    )
    if check and r.returncode != 0:
        raise AssertionError(f"git {' '.join(args)} failed ({r.returncode}): {r.stderr}")
    return r.stdout


def _install_hook(root: pathlib.Path, text: str | None = None) -> pathlib.Path:
    hooks = root / ".git" / "hooks"
    hooks.mkdir(parents=True, exist_ok=True)
    dst = hooks / "post-commit"
    dst.write_text(HOOK.read_text(encoding="utf-8") if text is None else text, encoding="utf-8")
    dst.chmod(0o755)
    lib_dst = hooks / "lib"
    if not lib_dst.exists() and (HOOK.parent / "lib").exists():
        shutil.copytree(HOOK.parent / "lib", lib_dst)
    # Stub scripts/site/build.py so README badge sync runs without the full repo site builder.
    site_dir = root / "scripts" / "site"
    site_dir.mkdir(parents=True, exist_ok=True)
    (site_dir / "build.py").write_text(
        "import subprocess, sys\n"
        "ref = sys.argv[sys.argv.index('--ref') + 1]\n"
        "sys.stdout.buffer.write(subprocess.check_output(['git', 'cat-file', 'blob', f'{ref}:README.md']))\n",
        encoding="utf-8",
    )
    return dst


def _init_repo(root: pathlib.Path) -> None:
    _git("init", "-b", "main", ".", cwd=root)
    _git("config", "--local", "user.email", "t@example.com", cwd=root)
    _git("config", "--local", "user.name", "Test", cwd=root)
    _git("config", "--local", "commit.gpgSign", "false", cwd=root)
    _git("config", "--local", "core.hooksPath", str(root / ".git" / "hooks"), cwd=root)


def _strip_footer(count_md: str) -> str:
    return re.sub(r"\*Last updated:.*\*", "*Last updated: <normalized>*", count_md)


def _extract_badge(readme: str) -> str:
    m = re.search(r"https://img\.shields\.io/badge/lines-[^\"]+", readme)
    assert m is not None, f"missing lines badge in README:\n{readme}"
    return m.group(0)


def _parse_table_row(count_md: str, label: str) -> tuple[int, int]:
    pat = re.compile(rf"^\|\s*{re.escape(label)}\s*\|\s*\**(\d+)\**\s*\|\s*\**(\d+)\**\s*\|$", re.M)
    m = pat.search(count_md)
    assert m is not None, f"row {label!r} not found in COUNT.md:\n{count_md}"
    return int(m.group(1)), int(m.group(2))


def _extract_tally_script() -> str:
    hook_text = HOOK.read_text(encoding="utf-8")
    m = re.search(r"<< 'TALLY'\n(.*?)\nTALLY\n", hook_text, re.S)
    assert m is not None, "TALLY python block not found in .githooks/post-commit"
    return m.group(1)


def test_dirty_commit_matches_independent_clean_clone_of_pre_amend_commit() -> None:
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        dirty = tmp / "dirty"
        clean = tmp / "clean"
        dirty.mkdir()
        _init_repo(dirty)

        (dirty / "src" / "kernel").mkdir(parents=True)
        (dirty / "src" / "kernel" / "main.c").write_text("int main(void) {\n    return 0;\n}\n", encoding="utf-8")
        (dirty / "src" / "kernel" / "keep.h").write_text("#define KEEP 1\n", encoding="utf-8")
        (dirty / "src" / "other.c").write_text("int other(void) { return 1; }\n", encoding="utf-8")
        (dirty / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (dirty / "README.md").write_text(
            "# Demo\n<!-- COUNT-BADGE:START -->\n  <img src=\"old\" alt=\"Lines of Code\" />\n<!-- COUNT-BADGE:END -->\n",
            encoding="utf-8",
        )
        _git("add", "-A", cwd=dirty)
        _git("commit", "-m", "seed", cwd=dirty)

        # Install hook with refs/before capture right after shebang so we know the exact pre-amend commit.
        hook_text = HOOK.read_text(encoding="utf-8")
        shebang, rest = hook_text.split("\n", 1)
        _install_hook(dirty, f"{shebang}\ngit update-ref refs/before HEAD\n{rest}")

        # Dirty the tree with untracked code, untracked vendored code, an unstaged edit, and an unrelated staged edit.
        (dirty / "src" / "kernel" / "untracked.c").write_text("/* untracked */\n" * 200, encoding="utf-8")
        (dirty / "src" / "libs").mkdir(parents=True)
        (dirty / "src" / "libs" / "untracked_vendor.c").write_text("/* vendor */\n" * 300, encoding="utf-8")
        (dirty / "src" / "kernel" / "main.c").write_text("int main(void) {\n" + "    /* unstaged */\n" * 150 + "}\n", encoding="utf-8")
        (dirty / "src" / "other.c").write_text("/* staged */\n" * 250, encoding="utf-8")
        _git("add", "src/other.c", cwd=dirty)

        # Path-limited commit of keep.h only.
        (dirty / "src" / "kernel" / "keep.h").write_text("#define KEEP 2\n#define MORE 3\n", encoding="utf-8")
        _git("commit", "-m", "update keep.h", "--", "src/kernel/keep.h", cwd=dirty)

        dirty_count_head = _git("show", "HEAD:COUNT.md", cwd=dirty)
        dirty_count_work = (dirty / "COUNT.md").read_text(encoding="utf-8")
        dirty_readme_head = _git("show", "HEAD:README.md", cwd=dirty)
        assert dirty_count_work == dirty_count_head

        # Build an independent clean checkout of the exact pre-amend commit and run the hook manually there.
        before_sha = _git("rev-parse", "refs/before", cwd=dirty).strip()
        _git("clone", "--no-hardlinks", str(dirty), str(clean), cwd=tmp)
        _git("config", "--local", "commit.gpgSign", "false", cwd=clean)
        _git("config", "--local", "core.hooksPath", str(clean / ".git" / "hooks"), cwd=clean)
        _git("fetch", str(dirty), f"{before_sha}:refs/remotes/origin/before", cwd=clean)
        _git("checkout", "--detach", before_sha, cwd=clean)
        _install_hook(clean)
        r = _run_tree(
            ["bash", str(clean / ".git" / "hooks" / "post-commit")],
            cwd=clean,
            env=_clean_env(COUNT_ONLY="1"),
            timeout=60.0,
        )
        assert r.returncode == 0, r.stderr

        clean_count = (clean / "COUNT.md").read_text(encoding="utf-8")
        clean_readme = (clean / "README.md").read_text(encoding="utf-8")

        assert _strip_footer(dirty_count_head) == _strip_footer(clean_count)
        assert _extract_badge(dirty_readme_head) == _extract_badge(clean_readme)

        # Verify the unrelated dirty state survived untouched.
        assert (dirty / "src" / "kernel" / "untracked.c").exists()
        assert "src/other.c" in _git("diff", "--cached", "--name-only", cwd=dirty).split()
        assert "/* unstaged */" in (dirty / "src" / "kernel" / "main.c").read_text(encoding="utf-8")


def test_identical_blobs_across_paths_and_vendored_rules() -> None:
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        _init_repo(root)

        # Identical 10-line blob at two explicit VENDORED paths.
        vendor_blob = "/* stb */\n" * 10
        (root / "include").mkdir(parents=True)
        (root / "tools").mkdir(parents=True)
        (root / "include" / "stb_image.h").write_text(vendor_blob, encoding="utf-8")
        (root / "tools" / "stb_image.h").write_text(vendor_blob, encoding="utf-8")

        # Identical 5-line blob at two paths in `c` and one path in `tool_c`.
        shared_c = "int f(void) {\n    return 1;\n}\n// a\n// b\n"
        (root / "src").mkdir(parents=True)
        (root / "src" / "a.c").write_text(shared_c, encoding="utf-8")
        (root / "src" / "b.c").write_text(shared_c, encoding="utf-8")
        (root / "tools" / "c.c").write_text(shared_c, encoding="utf-8")

        # No trailing newline: 1 newline byte (exact wc -l semantics).
        (root / "src" / "no_nl.h").write_text("int x;\nint y;", encoding="utf-8")

        # Symlink in src/ must not be counted.
        os.symlink("a.c", root / "src" / "link.c")

        # VENDORED_KEEP stays counted; vendored tree code goes to vendored; uncounted LICENSE is ignored.
        (root / "src" / "libs" / "foo").mkdir(parents=True)
        (root / "src" / "libs" / "PROVENANCE.md").write_text("p1\np2\np3\np4\n", encoding="utf-8")
        (root / "src" / "libs" / "foo" / "bar.c").write_text("/* v */\n" * 7, encoding="utf-8")
        (root / "src" / "libs" / "foo" / "LICENSE").write_text("MIT\n" * 50, encoding="utf-8")

        (root / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (root / "README.md").write_text(
            "<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n",
            encoding="utf-8",
        )
        _git("add", "-A", cwd=root)
        _install_hook(root)
        _git("commit", "-m", "initial", cwd=root)

        count_md = _git("show", "HEAD:COUNT.md", cwd=root)
        readme = _git("show", "HEAD:README.md", cwd=root)

        # Kernel & OS Code: src/a.c (5) + src/b.c (5) = 2 files, 10 lines; src/no_nl.h = 1 file, 1 line.
        # Host Tools: tools/c.c = 1 file, 5 lines.
        c_matches = re.findall(r"^\|\s*\*\*C sources\*\* \(`\.c`\)\s*\|\s*(\d+)\s*\|\s*(\d+)\s*\|$", count_md, re.M)
        assert c_matches == [("2", "10"), ("1", "5")], c_matches
        h_matches = re.findall(r"^\|\s*\*\*Headers\*\* \(`\.h`\)\s*\|\s*(\d+)\s*\|\s*(\d+)\s*\|$", count_md, re.M)
        assert h_matches == [("1", "1"), ("0", "0")], h_matches

        # Markdown: PROVENANCE.md (4) + COUNT.md (1) + README.md (2) = 3 files, 7 lines.
        assert _parse_table_row(count_md, "**Markdown** (`.md`)") == (3, 7)

        # Vendored: include/stb_image.h (10) + tools/stb_image.h (10) + src/libs/foo/bar.c (7) = 3 files, 27 lines.
        assert _parse_table_row(count_md, "**Vendored ([third-party](src/libs/PROVENANCE.md))**") == (3, 27)

        # Whole tree: core(4 files, 16 lines) + support(3 files, 7 lines) + vendored(3 files, 27 lines) = 10 files, 50 lines.
        assert _parse_table_row(count_md, "**All lines in tree**") == (10, 50)
        assert _extract_badge(readme) == "https://img.shields.io/badge/lines-50-blueviolet"


def test_losing_concurrent_hook_does_not_clobber_winning_working_count() -> None:
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        _init_repo(root)

        (root / "src").mkdir()
        (root / "src" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
        (root / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (root / "README.md").write_text("<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n", encoding="utf-8")
        _git("add", "-A", cwd=root)
        _git("commit", "-m", "seed", cwd=root)

        pause_flag = root / ".git" / "pause-a"
        ready_flag = root / ".git" / "ready-a"
        release_flag = root / ".git" / "release-a"
        pause_flag.write_text("1", encoding="utf-8")

        # Pause right after BASE is pinned, before any tally or working-file write can happen.
        hook_text = HOOK.read_text(encoding="utf-8")
        marker = "# Vendored files to exclude"
        assert hook_text.count(marker) == 1
        injected = (
            f'if [ -f "{pause_flag}" ]; then\n'
            f'    rm -f "{pause_flag}"\n'
            f'    : > "{ready_flag}"\n'
            f'    while [ ! -f "{release_flag}" ]; do sleep 0.05; done\n'
            f'fi\n'
            f'{marker}'
        )
        _install_hook(root, hook_text.replace(marker, injected, 1))

        # Start commit A; its hook pauses right after pinning BASE.
        (root / "src" / "a.c").write_text("int a = 2;\n", encoding="utf-8")
        proc_a = subprocess.Popen(
            ["git", "commit", "-m", "commit A", "--", "src/a.c"],
            cwd=root,
            env=_clean_env(),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=True,
        )
        try:
            deadline = time.monotonic() + 30.0
            while not ready_flag.exists():
                assert time.monotonic() < deadline, "hook A never reached the pause point"
                assert proc_a.poll() is None, f"commit A exited early: {proc_a.communicate()}"
                time.sleep(0.05)

            # While hook A is paused, commit B lands and finishes its post-commit amend with 100 added lines.
            (root / "src" / "b.c").write_text("int b = 1;\n" * 100, encoding="utf-8")
            _git("add", "src/b.c", cwd=root)
            _git("commit", "-m", "commit B", "--", "src/b.c", cwd=root)
            winning_count = _git("show", "HEAD:COUNT.md", cwd=root)
            assert _parse_table_row(winning_count, "**C sources** (`.c`)") == (2, 101)
            assert (root / "COUNT.md").read_text(encoding="utf-8") == winning_count

            # Release hook A; its amend must lose and must NOT overwrite working COUNT.md.
            release_flag.write_text("1", encoding="utf-8")
            out_a, err_a = proc_a.communicate(timeout=30)
            assert proc_a.returncode == 0, f"commit A failed: {out_a}\n{err_a}"
            assert (root / "COUNT.md").read_text(encoding="utf-8") == winning_count
            assert _git("show", "HEAD:COUNT.md", cwd=root) == winning_count
        finally:
            if proc_a.poll() is None:
                os.killpg(proc_a.pid, signal.SIGKILL)
                proc_a.wait()


def test_losing_manual_refresh_does_not_clobber_winning_working_count() -> None:
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        _init_repo(root)

        (root / "src").mkdir()
        (root / "src" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
        (root / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (root / "README.md").write_text("<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n", encoding="utf-8")
        _git("add", "-A", cwd=root)
        _git("commit", "-m", "seed", cwd=root)

        pause_flag = root / ".git" / "pause-manual"
        ready_flag = root / ".git" / "ready-manual"
        release_flag = root / ".git" / "release-manual"
        pause_flag.write_text("1", encoding="utf-8")

        hook_text = HOOK.read_text(encoding="utf-8")
        marker = "# Vendored files to exclude"
        injected = (
            f'if [ -f "{pause_flag}" ]; then\n'
            f'    rm -f "{pause_flag}"\n'
            f'    : > "{ready_flag}"\n'
            f'    while [ ! -f "{release_flag}" ]; do sleep 0.05; done\n'
            f'fi\n'
            f'{marker}'
        )
        hook_path = _install_hook(root, hook_text.replace(marker, injected, 1))

        # Start a manual refresh on commit A; it pauses right after pinning BASE.
        proc_m = subprocess.Popen(
            ["bash", str(hook_path)],
            cwd=root,
            env=_clean_env(COUNT_ONLY="1"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=True,
        )
        try:
            deadline = time.monotonic() + 30.0
            while not ready_flag.exists():
                assert time.monotonic() < deadline, "manual refresh never reached the pause point"
                assert proc_m.poll() is None, f"manual refresh exited early: {proc_m.communicate()}"
                time.sleep(0.05)

            # Commit B lands with 100 added lines and publishes the winning COUNT.md.
            (root / "src" / "b.c").write_text("int b = 1;\n" * 100, encoding="utf-8")
            _git("add", "src/b.c", cwd=root)
            _git("commit", "-m", "commit B", "--", "src/b.c", cwd=root)
            winning_count = _git("show", "HEAD:COUNT.md", cwd=root)
            assert _parse_table_row(winning_count, "**C sources** (`.c`)") == (2, 101)
            assert (root / "COUNT.md").read_text(encoding="utf-8") == winning_count

            # Release the stale manual refresh; it must detect HEAD moved and leave COUNT.md untouched.
            release_flag.write_text("1", encoding="utf-8")
            out_m, err_m = proc_m.communicate(timeout=30)
            assert proc_m.returncode == 0, f"manual refresh failed: {out_m}\n{err_m}"
            assert "HEAD moved" in err_m
            assert (root / "COUNT.md").read_text(encoding="utf-8") == winning_count
        finally:
            if proc_m.poll() is None:
                os.killpg(proc_m.pid, signal.SIGKILL)
                proc_m.wait()


def test_fixture_git_config_ignores_inherited_git_config_env() -> None:
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        sentinel = tmp / "operator.gitconfig"
        original = "[user]\n\tname = Operator\n\temail = op@example.com\n[commit]\n\tgpgSign = true\n"
        sentinel.write_text(original, encoding="utf-8")
        repo_dir = tmp / "repo"
        repo_dir.mkdir()

        old_git_config = os.environ.get("GIT_CONFIG")
        os.environ["GIT_CONFIG"] = str(sentinel)
        try:
            _init_repo(repo_dir)
        finally:
            if old_git_config is None:
                os.environ.pop("GIT_CONFIG", None)
            else:
                os.environ["GIT_CONFIG"] = old_git_config

        assert sentinel.read_text(encoding="utf-8") == original
        local_cfg = (repo_dir / ".git" / "config").read_text(encoding="utf-8")
        assert "t@example.com" in local_cfg
        assert "gpgSign = false" in local_cfg


def test_stale_manual_refresh_holding_lock_does_not_abort_winning_amend() -> None:
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        _init_repo(root)

        (root / "src").mkdir()
        (root / "src" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
        (root / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (root / "README.md").write_text("<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n", encoding="utf-8")
        _git("add", "-A", cwd=root)
        _git("commit", "-m", "seed", cwd=root)

        pause_flag = root / ".git" / "pause-lock"
        ready_flag = root / ".git" / "ready-lock"
        waiting_flag = root / ".git" / "waiting-b"
        release_flag = root / ".git" / "release-lock"
        pause_flag.write_text("1", encoding="utf-8")

        hook_text = HOOK.read_text(encoding="utf-8")
        marker = '        if ! cur_head="$(git -C "$ROOT" rev-parse --verify HEAD 2>/dev/null)" || [ "$cur_head" != "$BASE" ]; then'
        amend_marker = '    if ! acquire_pub_lock; then'
        assert hook_text.count(marker) == 1
        assert hook_text.count(amend_marker) == 1
        injected = (
            f'        if [ -f "{pause_flag}" ]; then\n'
            f'            rm -f "{pause_flag}"\n'
            f'            : > "{ready_flag}"\n'
            f'            while [ ! -f "{release_flag}" ]; do sleep 0.05; done\n'
            f'        fi\n'
            f'{marker}'
        )
        # Probe FD 8 nonblockingly first; signal waiting_flag only after observing real contention (BlockingIOError).
        probe_block = (
            '    python3 -I -c "import fcntl, sys\n'
            'try:\n'
            '    fcntl.flock(8, fcntl.LOCK_EX | fcntl.LOCK_NB)\n'
            '    sys.exit(2)\n'
            'except BlockingIOError:\n'
            '    sys.exit(0)" && : > "' + str(waiting_flag) + '"\n'
            f'{amend_marker}'
        )
        edited = hook_text.replace(marker, injected, 1).replace(amend_marker, probe_block, 1)
        hook_path = _install_hook(root, edited)

        # Start manual refresh A; it pauses while holding post-commit-count.lock right before checking HEAD.
        proc_m = subprocess.Popen(
            ["bash", str(hook_path)],
            cwd=root,
            env=_clean_env(COUNT_ONLY="1"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=True,
        )
        proc_b: subprocess.Popen[str] | None = None
        try:
            deadline = time.monotonic() + 30.0
            while not ready_flag.exists():
                assert time.monotonic() < deadline, "manual refresh never acquired publisher lock"
                assert proc_m.poll() is None, f"manual refresh exited early: {proc_m.communicate()}"
                time.sleep(0.05)

            # While A holds post-commit-count.lock, start commit B with 100 added lines.
            (root / "src" / "b.c").write_text("int b = 1;\n" * 100, encoding="utf-8")
            _git("add", "src/b.c", cwd=root)
            proc_b = subprocess.Popen(
                ["git", "commit", "-m", "commit B", "--", "src/b.c"],
                cwd=root,
                env=_clean_env(),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                start_new_session=True,
            )
            # Wait deterministically until commit B reaches the publisher lock while A still holds it.
            deadline = time.monotonic() + 30.0
            while not waiting_flag.exists():
                assert time.monotonic() < deadline, "commit B never reached the publisher lock"
                assert proc_b.poll() is None, f"commit B exited before contention: {proc_b.communicate()}"
                time.sleep(0.05)
            release_flag.write_text("1", encoding="utf-8")

            out_b, err_b = proc_b.communicate(timeout=30)
            out_m, err_m = proc_m.communicate(timeout=30)
            assert proc_b.returncode == 0, f"commit B failed: {out_b}\n{err_b}"
            assert proc_m.returncode == 0, f"manual refresh failed: {out_m}\n{err_m}"
            assert "could not be committed" not in err_b

            winning_count = _git("show", "HEAD:COUNT.md", cwd=root)
            assert _parse_table_row(winning_count, "**C sources** (`.c`)") == (2, 101)
            assert (root / "COUNT.md").read_text(encoding="utf-8") == winning_count
        finally:
            for p in (proc_b, proc_m):
                if p is not None and p.poll() is None:
                    os.killpg(p.pid, signal.SIGKILL)
                    p.wait()


def test_publisher_lock_timeout_leaves_head_index_and_working_count_consistent() -> None:
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        _init_repo(root)

        (root / "src").mkdir()
        (root / "src" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
        (root / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (root / "README.md").write_text("<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n", encoding="utf-8")
        _git("add", "-A", cwd=root)
        _git("commit", "-m", "seed", cwd=root)
        _install_hook(root)

        # Hold post-commit-count.lock past POST_COMMIT_LOCK_TIMEOUT=1 so plumb_amend times out before touching HEAD/index.
        lock_path = root / ".git" / "post-commit-count.lock"
        with lock_path.open("w", encoding="utf-8") as lf:
            fcntl.flock(lf.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            try:
                (root / "src" / "a.c").write_text("int a = 2;\n", encoding="utf-8")
                r = _run_tree(
                    ["git", "commit", "-m", "timeout test", "--", "src/a.c"],
                    cwd=root,
                    env=_clean_env(POST_COMMIT_LOCK_TIMEOUT="1"),
                    timeout=30.0,
                )
            finally:
                fcntl.flock(lf.fileno(), fcntl.LOCK_UN)

        assert r.returncode == 0, r.stderr
        assert "could not be committed" in r.stderr
        assert _git("show", "HEAD:COUNT.md", cwd=root) == "seed\n"
        assert _git("show", ":COUNT.md", cwd=root) == "seed\n"
        assert (root / "COUNT.md").read_text(encoding="utf-8") == "seed\n"


def test_commit_and_manual_refresh_work_without_flock_binary() -> None:
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        root = tmp / "repo"
        no_flock_bin = tmp / "no_flock_bin"
        root.mkdir()
        no_flock_bin.mkdir()
        _init_repo(root)

        (root / "src").mkdir()
        (root / "src" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
        (root / "COUNT.md").write_text("seed\n", encoding="utf-8")
        (root / "README.md").write_text("<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n", encoding="utf-8")
        _git("add", "-A", cwd=root)
        _git("commit", "-m", "seed", cwd=root)
        hook_path = _install_hook(root)

        for tool in (
            "bash", "git", "python3", "awk", "sed", "tr", "mktemp",
            "cat", "chmod", "mv", "rm", "cp", "date", "head", "grep",
        ):
            src_tool = shutil.which(tool)
            assert src_tool is not None, f"missing tool {tool}"
            os.symlink(src_tool, no_flock_bin / tool)

        # 1. A real source-changing commit succeeds and updates HEAD, index, and working COUNT.md without flock on PATH.
        (root / "src" / "a.c").write_text("int a = 1;\n" * 10, encoding="utf-8")
        r_commit = _run_tree(
            ["git", "commit", "-m", "no-flock commit", "--", "src/a.c"],
            cwd=root,
            env=_clean_env(PATH=str(no_flock_bin)),
            timeout=30.0,
        )
        assert r_commit.returncode == 0, r_commit.stderr
        assert "could not be committed" not in r_commit.stderr
        head_count = _git("show", "HEAD:COUNT.md", cwd=root)
        assert _parse_table_row(head_count, "**C sources** (`.c`)") == (1, 10)
        assert _git("show", ":COUNT.md", cwd=root) == head_count
        assert (root / "COUNT.md").read_text(encoding="utf-8") == head_count

        # 2. Manual COUNT_ONLY=1 refresh also succeeds without flock on PATH.
        (root / "COUNT.md").write_text("stale\n", encoding="utf-8")
        r_manual = _run_tree(
            ["bash", str(hook_path)],
            cwd=root,
            env=_clean_env(COUNT_ONLY="1", PATH=str(no_flock_bin)),
            timeout=30.0,
        )
        assert r_manual.returncode == 0, r_manual.stderr
        assert _parse_table_row((root / "COUNT.md").read_text(encoding="utf-8"), "**C sources** (`.c`)") == (1, 10)


def test_tally_does_not_deadlock_when_git_emits_heavy_stderr() -> None:
    tally_py = _extract_tally_script()
    real_git = shutil.which("git")
    assert real_git is not None
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        repo_dir = tmp / "repo"
        bindir = tmp / "bin"
        repo_dir.mkdir()
        bindir.mkdir()
        _init_repo(repo_dir)
        (repo_dir / "src").mkdir()
        (repo_dir / "src" / "a.c").write_text("int a = 1;\n" * 5, encoding="utf-8")
        _git("add", "-A", cwd=repo_dir)
        _git("commit", "-m", "seed", cwd=repo_dir)
        head = _git("rev-parse", "HEAD", cwd=repo_dir).strip()

        # Emit 256 KiB (> 4x Linux 64 KiB pipe buffer) on stderr during cat-file --batch before execing real git.
        wrapper = bindir / "git"
        wrapper.write_text(
            "#!/usr/bin/env bash\n"
            'for arg in "$@"; do\n'
            '    if [ "$arg" = "--batch" ]; then\n'
            '        python3 -c \'import sys; sys.stderr.buffer.write(b"trace-line\\n" * 24000); sys.stderr.buffer.flush()\'\n'
            "        break\n"
            "    fi\n"
            "done\n"
            f'exec "{real_git}" "$@"\n',
            encoding="utf-8",
        )
        wrapper.chmod(0o755)

        env = _clean_env(GIT_NO_REPLACE_OBJECTS="1")
        env["PATH"] = f"{bindir}{os.pathsep}{env.get('PATH', '')}"
        r = _run_tree(
            ["python3", "-I", "-c", tally_py, str(repo_dir), head],
            cwd=repo_dir,
            env=env,
            timeout=10.0,
        )
        assert r.returncode == 0, r.stderr
        counts = dict(line.split("=", 1) for line in r.stdout.strip().splitlines())
        assert counts["c_files"] == "1"
        assert counts["c_lines"] == "5"


def _children_cpu() -> float:
    used = resource.getrusage(resource.RUSAGE_CHILDREN)
    return used.ru_utime + used.ru_stime


def test_tally_on_real_repo_costs_under_one_second() -> None:
    """Processor time, not the clock: on 2026-12-19 six projects were building, the tally waited its turn, and a push was
    refused at 1.17 s of which it had used a fraction."""
    tally_py = _extract_tally_script()
    head = _git("rev-parse", "HEAD", cwd=REPO).strip()

    best = float("inf")
    last_out = ""
    for _ in range(2):
        t0 = _children_cpu()
        r = _run_tree(
            ["python3", "-I", "-c", tally_py, str(REPO), head],
            cwd=REPO,
            env=_clean_env(GIT_NO_REPLACE_OBJECTS="1"),
            timeout=30.0,
        )
        elapsed = _children_cpu() - t0
        assert r.returncode == 0, r.stderr
        best = min(best, elapsed)
        last_out = r.stdout
    assert best < 1.0, f"commit tally used {best:.3f}s of processor time (must be < 1.0s)"

    counts = dict(line.split("=", 1) for line in last_out.strip().splitlines())
    assert int(counts["c_files"]) > 100
    assert int(counts["c_lines"]) > 10000
    assert int(counts["vendored_files"]) > 100
    assert int(counts["vendored_lines"]) > 100000


if __name__ == "__main__":
    test_dirty_commit_matches_independent_clean_clone_of_pre_amend_commit()
    test_identical_blobs_across_paths_and_vendored_rules()
    test_losing_concurrent_hook_does_not_clobber_winning_working_count()
    test_losing_manual_refresh_does_not_clobber_winning_working_count()
    test_fixture_git_config_ignores_inherited_git_config_env()
    test_stale_manual_refresh_holding_lock_does_not_abort_winning_amend()
    test_publisher_lock_timeout_leaves_head_index_and_working_count_consistent()
    test_commit_and_manual_refresh_work_without_flock_binary()
    test_tally_does_not_deadlock_when_git_emits_heavy_stderr()
    test_tally_on_real_repo_costs_under_one_second()
    print("PASS: post-commit line tally counts the commit in <1s")
