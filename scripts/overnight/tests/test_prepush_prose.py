#!/usr/bin/env python3
"""A push that changes only plans and pages does not run the kernel suite; every other push does.

On 2026-12-23 such a push waited 27 minutes for a queue slot with the push lock held, and no session
could push meanwhile. The hook's own function, pattern and condition are run here on real commits.
"""
import pathlib
import re
import subprocess
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[3]
HOOK = (REPO / ".githooks/pre-push").read_text()


def _gate_runs(changes, moved=None, old=None, more="", ref="refs/heads/main"):
    """Whether the suite would run for a push of CHANGES (paths written) and MOVED (from, to), with MORE records."""
    function = re.search(r"^only_prose_pushed\(\) \{\n.*?^\}\n", HOOK, re.M | re.S).group(0)
    pattern = re.search(r"^PROSE_PATHS_RE=.*$", HOOK, re.M).group(0)
    assert HOOK.count("elif only_prose_pushed; then") == 1
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)

        def git(*a):
            return subprocess.run(["git", "-C", d, "-c", "user.name=t", "-c", "user.email=t@example.invalid", *a],
                                  capture_output=True, text=True, check=True, timeout=30).stdout.strip()

        def write(path):
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text(f"text of {path}\n" * 20)

        git("init", "-q")
        for path in ["seed", *([moved[0]] if moved else [])]:
            write(path)
        git("add", ".")
        git("commit", "-qm", "base")
        base = git("rev-parse", "HEAD")
        for path in changes:
            write(path)
        if moved:
            (root / moved[1]).parent.mkdir(parents=True, exist_ok=True)
            git("mv", *moved)
        git("add", ".")
        git("commit", "-qm", "change", "--allow-empty")
        records = f"refs/heads/main {git('rev-parse', 'HEAD')} {ref} {old or base}{more}"
        script = (f'REPO_ROOT="$1"; PUSH_RECORDS="$2"\n'
                  f"{pattern}\n{function}\nif only_prose_pushed; then echo prose; else echo suite; fi")
        out = subprocess.run(["bash", "-c", script, "_", d, records], capture_output=True, text=True, check=True, timeout=30)
        return out.stdout.strip() == "suite"


def test_plans_and_pages_alone_need_no_suite():
    assert not _gate_runs(["todo/a/TODO-01.md", "docs/a/b.md", "docs/a/picture.png", "README.md", "COUNT.md"])


def test_refusal_anything_else_in_the_push_runs_the_suite():
    for path in ("src/kernel/main.c", "include/x.h", "Makefile", "scripts/build.sh", ".githooks/pre-push", "resources/boot/boot.conf",
                 "user/readme.md", "src/README.md", "docs/design/tokens.json", "todo/imports.json", "notdocs/a.md"):
        assert _gate_runs(["todo/a.md", path]), path


def test_refusal_a_source_moved_into_the_pages_runs_the_suite():
    assert _gate_runs([], moved=("src/a.c", "docs/a.md"))


def test_refusal_a_push_that_names_no_file_runs_the_suite():
    assert _gate_runs([])


def test_refusal_a_new_branch_a_tag_a_second_ref_and_an_unknown_base_run_the_suite():
    page = ["docs/a.md"]
    assert _gate_runs(page, old="0" * 40)
    assert _gate_runs(page, ref="refs/tags/v1")
    assert _gate_runs(page, old="1" * 40)
    assert _gate_runs(page, more="\nrefs/heads/x " + "2" * 40 + " refs/heads/x " + "3" * 40)


if __name__ == "__main__":
    for name, fn in list(globals().items()):
        if name.startswith("test_"):
            fn()
    print("OK")
