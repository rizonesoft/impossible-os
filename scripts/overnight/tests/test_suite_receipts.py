"""A push runs the runner test files that its change can reach, over the pushed commit's own files."""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE))
import reach  # noqa: E402

PASS = "def test_x():\n    assert True\n"
TREE = {
    "scripts/tool.py": "import helper_mod\n",
    "scripts/helper_mod.py": "X = 1\n",
    "scripts/starter.sh": "#!/bin/bash\n# other.sh is only named in prose here\npython3 scripts/tool.py\n",
    "scripts/other.sh": "#!/bin/bash\ntrue\n",
    "scripts/data.toml": "a = 1\n",
    f"{reach.HERE}/test_tool.py": "TOOL = 'scripts/tool.py'\n" + PASS,
    f"{reach.HERE}/test_starter.py": "S = 'scripts/starter.sh'\nD = 'data.toml'\n" + PASS,
    f"{reach.HERE}/test_other.py": "S = 'scripts/other.sh'\n" + PASS,
    f"{reach.HERE}/test_lists.py": "import subprocess\nCMD = ['git', 'ls-files']\n" + PASS,
}


def _tree(tmp_path: Path) -> Path:
    root = tmp_path / "repo"
    for rel, text in TREE.items():
        (root / rel).parent.mkdir(parents=True, exist_ok=True)
        (root / rel).write_text(text)
    for name in ("run-all.sh", "run_all.py", "reach.py"):
        shutil.copy(HERE / name, root / reach.HERE / name)
    shutil.copy(HERE.parents[1] / "clean_tmp.py", root / "scripts/clean_tmp.py")
    (root / "build").mkdir()
    (root / "build/todo-cache.json").write_text("{}")
    return root


def _run(root: Path, receipts: Path | None) -> tuple[int, set[str], str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("GIT_", "RUN_ALL_"))}
    if receipts:
        env["RUN_ALL_RECEIPTS"] = str(receipts)
    r = subprocess.run(["bash", str(root / reach.HERE / "run-all.sh")], env=env, capture_output=True, text=True, timeout=120)
    ran = {ln.split()[1] for ln in r.stdout.splitlines() if ln.startswith(("  ok ", "  FAIL "))}
    return r.returncode, ran, r.stdout


def test_only_the_files_a_change_reaches_run_again(tmp_path):
    root, kept = _tree(tmp_path), tmp_path / "state/receipts.json"
    every = {"test_tool.py", "test_starter.py", "test_other.py", "test_lists.py"}
    assert _run(root, kept)[:2] == (0, every)
    rc, ran, out = _run(root, kept)
    assert (rc, ran) == (0, set()) and "4 not run" in out and "same test_tool.py" in out
    (root / "scripts/helper_mod.py").write_text("X = 2\n")       # imported by the tool that two of them reach
    assert _run(root, kept)[:2] == (0, {"test_tool.py", "test_starter.py", "test_lists.py"})
    (root / "scripts/data.toml").write_text("a = 2\n")
    assert _run(root, kept)[:2] == (0, {"test_starter.py", "test_lists.py"})
    (root / reach.HERE / "reach.py").write_text((HERE / "reach.py").read_text() + "# changed\n")
    assert _run(root, kept)[1] == every
    assert _run(root, None)[1] == every                            # by hand, receipts are not asked


def test_a_failure_an_old_receipt_and_an_unreadable_one_skip_nothing(tmp_path):
    root, kept = _tree(tmp_path), tmp_path / "receipts.json"
    (root / reach.HERE / "test_other.py").write_text("def test_x():\n    assert False\n")
    assert _run(root, kept)[0] == 1
    rc, ran, _ = _run(root, kept)
    assert (rc, ran) == (1, {"test_other.py"})                     # the ones that passed stay proven, the failure runs
    rows = json.loads(kept.read_text())
    rows["test_tool.py"]["ts"] = time.time() - reach.MAX_AGE - 1
    kept.write_text(json.dumps(rows))
    assert _run(root, kept)[1] == {"test_other.py", "test_tool.py"}
    kept.write_text("[broken")
    assert len(_run(root, kept)[1]) == 4


def test_the_real_tree_a_change_to_one_script_leaves_unrelated_files_alone():
    r = reach.Reach(ROOT)
    sets = {n: r.of(f"{reach.HERE}/{n}") for n in ("test_mechanics.py", "test_review_spawn.py", "test_ci_wait.py", "test_todo_split.py")
            if (HERE / n).is_file()}
    assert "scripts/mechanics.py" in sets["test_mechanics.py"]
    assert "scripts/mechanics.py" not in sets["test_ci_wait.py"]
    assert all(f"{reach.HERE}/reach.py" in s for s in sets.values())


def test_a_suite_runs_over_the_commit_and_not_the_working_tree(tmp_path):
    repo = tmp_path / "r"
    (repo / ".githooks/lib").mkdir(parents=True)
    (repo / "scripts/hooks").mkdir(parents=True)
    for rel in (".githooks/lib/staged-tree.sh", ".githooks/lib/isolate-git-env.sh", "scripts/hooks/run-at-commit.sh"):
        shutil.copy(ROOT / rel, repo / rel)
    (repo / "suite.sh").write_text('cat value; exit "$1"\n')
    (repo / "value").write_text("committed\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "core.hooksPath=/dev/null"]
    for args in (["init", "-q"], ["add", "-A"], ["commit", "-qm", "one"]):
        subprocess.run([*git, *args], cwd=repo, env=env, check=True)
    (repo / "value").write_text("not committed\n")
    run = ["bash", "scripts/hooks/run-at-commit.sh"]
    r = subprocess.run([*run, "HEAD", "suite.sh", "3"], cwd=repo, env=env, capture_output=True, text=True, timeout=60)
    assert (r.returncode, r.stdout) == (3, "committed\n"), r.stderr
    assert subprocess.run([*run, "0" * 40, "suite.sh", "0"], cwd=repo, env=env, capture_output=True, timeout=60).returncode == 1
    left = subprocess.run(["git", "status", "--short"], cwd=repo, env=env, capture_output=True, text=True, check=True).stdout
    assert left == " M value\n" and not list((repo / ".git").glob("index.run*"))


def test_a_suite_a_test_starts_does_not_see_the_receipts(tmp_path):
    root, kept = _tree(tmp_path), tmp_path / "receipts.json"
    (root / reach.HERE / "test_other.py").write_text(
        "import os\n\n\ndef test_x():\n    assert 'RUN_ALL_RECEIPTS' not in os.environ\n")
    rc, ran, out = _run(root, kept)
    assert rc == 0 and "test_other.py" in ran, out
