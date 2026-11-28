#!/usr/bin/env python3
"""Landing verification compares exact bytes (four-lane workflow).

`integrate-done` decides whether a worker handoff reached main. It once compared line lists, so an edit
that only added or removed a final newline, or a blank line, looked unchanged and a lost edit could be
marked landed. The check now re-merges the worker's change onto main's blob and requires the result to
equal that blob byte for byte (`git cat-file blob`). These cases cover the whole class: final-newline
changes, blank-line changes and binary content, each lost and each kept.
"""
import importlib
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
bus = importlib.import_module("lane_bus")

GIT = ["git", "-c", "user.email=t@example.com", "-c", "user.name=T", "-c", "commit.gpgsign=false"]
LANE_MAP = {"lanes": {"main": {"branch": "main"}}}


def git(repo: Path, *args: str) -> str:
    return subprocess.run([*GIT, "-C", str(repo), *args], check=True, capture_output=True, text=True,
                          timeout=30).stdout.strip()


def commit(repo: Path, data: bytes, msg: str, path: str = "f.txt") -> str:
    (repo / path).write_bytes(data)
    git(repo, "add", path)
    git(repo, "commit", "-qm", msg)
    return git(repo, "rev-parse", "HEAD")


def land(tmp_path: Path, base: bytes, worker: bytes, after: list[bytes], path: str = "f.txt") -> str:
    """Worker edits base->worker on a branch, main cherry-picks it, then main commits each of `after`.

    Returns the integrate-done verdict: the landing mode, or the BusError text.
    """
    repo = tmp_path / "r"
    repo.mkdir()
    git(repo, "init", "-q", "-b", "main")
    commit(repo, b"other\n", "unrelated", path="o.txt")
    (repo / path).parent.mkdir(parents=True, exist_ok=True)
    base_sha = commit(repo, base, "base", path=path)
    git(repo, "checkout", "-q", "-b", "lane/lane-1")
    head_sha = commit(repo, worker, "worker", path=path)
    git(repo, "checkout", "-q", "main")
    commit(repo, b"other2\n", "main moves", path="o.txt")
    pre = git(repo, "rev-parse", "HEAD")
    git(repo, "cherry-pick", head_sha)
    for i, data in enumerate(after):
        commit(repo, data, f"main follow-up {i}", path=path)
    tip = git(repo, "rev-parse", "HEAD")
    handoff = {"base_sha": base_sha, "head_sha": head_sha, "commits": [head_sha], "pre_integration_main_sha": pre}
    try:
        return bus._verify_landing_in_main(repo, LANE_MAP, handoff, tip, adapted=False)
    except bus.BusError as exc:
        return f"refused: {exc}"


@pytest.mark.parametrize("name, base, worker, after, landed", [
    # Final newline: the worker adds one; main later edits another line and drops it again.
    ("eol-added-then-lost", b"a\nb\nc\nd\ne", b"a\nb\nc\nd\ne\n", [b"A\nb\nc\nd\ne"], False),
    ("eol-added-kept", b"a\nb\nc\nd\ne", b"a\nb\nc\nd\ne\n", [b"A\nb\nc\nd\ne\n"], True),
    ("eol-removed-then-restored", b"a\nb\nc\nd\ne\n", b"a\nb\nc\nd\ne", [b"A\nb\nc\nd\ne\n"], False),
    # Blank lines: a meaningful blank inside a string; an unrelated blank removed elsewhere is fine.
    ("blank-added-then-lost", b"s='''\na\nb\nc\nd\ne\nf\n'''\n", b"s='''\na\n\nb\nc\nd\ne\nf\n'''\n",
     [b"s='''\na\nb\nc\nd\ne\nF\n'''\n"], False),
    ("blank-added-unrelated-blank-removed", b"x\n\ny\nz\nw\nv\nu\nt\n", b"x\n\ny\nz\nw\nv\nu\n\nt\n",
     [b"x\ny\nz\nw\nv\nu\n\nt\n"], True),
    ("crlf-only-change-lost", b"a\nb\nc\nd\n", b"a\r\nb\nc\nd\n", [b"a\nb\nc\nD\n"], False),
    # Binary: an exact landed blob is accepted; a later rewrite cannot be confirmed and is refused.
    ("binary-kept", b"\x00\x01\x02", b"\x00\x01\x03", [], True),
    ("binary-rewritten", b"\x00\x01\x02", b"\x00\x01\x03", [b"\x00\x09\x09"], False),
])
def test_landing_compares_exact_bytes(tmp_path, name, base, worker, after, landed):
    verdict = land(tmp_path, base, worker, after)
    if landed:
        assert verdict in ("cherry-pick", "ancestor"), (name, verdict)
    else:
        assert verdict.startswith("refused:"), (name, verdict)


TODO_BASE = b"# T\n\n## 1. One\n\n- [ ] a\n- [ ] b\n\n## 2. Two\n\n- [ ] c\n"
TODO_WORKER = TODO_BASE.replace(b"- [ ] a", b"- [x] a")


@pytest.mark.parametrize("name, after, landed", [
    # main stamps another section and keeps the worker's edit: landed
    ("todo-kept", [TODO_WORKER.replace(b"- [ ] c", b"- [x] c")], True),
    # main stamps another section and undoes the worker's edit in the same commit: lost
    ("todo-reverted", [TODO_BASE.replace(b"- [ ] c", b"- [x] c")], False),
])
def test_todo_files_get_the_same_byte_check(tmp_path, name, after, landed):
    verdict = land(tmp_path, TODO_BASE, TODO_WORKER, after, path="todo/T.md")
    assert verdict.startswith("refused:") != landed, (name, verdict)


def test_file_replaced_by_a_directory_lands(tmp_path):
    """A worker that turns file p into directory p/ lands: p is a tree, checked through its leaves."""
    repo = tmp_path / "r"
    repo.mkdir()
    git(repo, "init", "-q", "-b", "main")
    base_sha = commit(repo, b"was a file\n", "base", path="p")
    git(repo, "checkout", "-q", "-b", "lane/lane-1")
    (repo / "p").unlink()
    (repo / "p").mkdir()
    head_sha = commit(repo, b"now a child\n", "worker", path="p/child")
    git(repo, "checkout", "-q", "main")
    commit(repo, b"other\n", "main moves", path="o.txt")
    pre = git(repo, "rev-parse", "HEAD")
    git(repo, "cherry-pick", head_sha)
    tip = git(repo, "rev-parse", "HEAD")
    handoff = {"base_sha": base_sha, "head_sha": head_sha, "commits": [head_sha], "pre_integration_main_sha": pre}
    assert bus._verify_landing_in_main(repo, LANE_MAP, handoff, tip, adapted=False) == "cherry-pick"


def _mode_landing(tmp_path: Path, worker_chmod: bool, main_chmod: bool) -> str:
    repo = tmp_path / "r"
    repo.mkdir()
    git(repo, "init", "-q", "-b", "main")
    base_sha = commit(repo, b"a\nb\nc\nd\n", "base", path="run.sh")
    git(repo, "checkout", "-q", "-b", "lane/lane-1")
    (repo / "run.sh").write_bytes(b"a\nb\nc\nD\n")
    if worker_chmod:
        (repo / "run.sh").chmod(0o755)
    git(repo, "add", "run.sh")
    git(repo, "commit", "-qm", "worker")
    head_sha = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "-q", "main")
    pre = git(repo, "rev-parse", "HEAD")
    git(repo, "cherry-pick", head_sha)
    (repo / "run.sh").chmod(0o755 if main_chmod else 0o644)
    git(repo, "add", "run.sh")
    git(repo, "commit", "-qm", "main changes the mode")
    tip = git(repo, "rev-parse", "HEAD")
    handoff = {"base_sha": base_sha, "head_sha": head_sha, "commits": [head_sha], "pre_integration_main_sha": pre}
    try:
        return bus._verify_landing_in_main(repo, LANE_MAP, handoff, tip, adapted=False)
    except bus.BusError as exc:
        return f"refused: {exc}"


def test_an_independent_chmod_on_main_does_not_block_a_content_landing(tmp_path):
    assert _mode_landing(tmp_path, worker_chmod=False, main_chmod=True) in ("cherry-pick", "ancestor")


def test_a_worker_mode_change_that_main_undid_is_refused(tmp_path):
    assert _mode_landing(tmp_path, worker_chmod=True, main_chmod=False).startswith("refused:")


def test_reapply_is_byte_exact():
    """The helper itself: a change already present is a no-op; a lost one comes back with its bytes."""
    assert bus._reapply_worker_change(b"x\ny\n", b"x\ny", b"x\ny\n") == b"x\ny\n"
    assert bus._reapply_worker_change(b"x\ny", b"x\ny", b"x\ny\n") == b"x\ny\n"
    assert bus._reapply_worker_change(b"\x00\x01", b"\x00\x02", b"\x00\x03") is None



def test_an_identical_landing_reads_no_blob_bytes(tmp_path, monkeypatch):
    """Equal object IDs already prove byte equality: a clean landing reads no blobs and merges nothing."""
    reads = []
    real = bus._git_blob
    monkeypatch.setattr(bus, "_git_blob", lambda *a: reads.append(a) or real(*a))
    monkeypatch.setattr(bus, "_reapply_worker_change", lambda *a: pytest.fail("re-merged an identical blob"))
    assert land(tmp_path, b"a\nb\n", b"a\nB\n", []) in ("cherry-pick", "ancestor")
    assert reads == [], reads


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))
