"""verify_tier.py: the tier a path set takes, the checks each tier runs, and the one boot-path list the post-commit
smoke hook, the commit gate's smoke check and the section manifest read (the automation-hardening roadmap,
"Integration checks follow the paths a batch touches")."""
from __future__ import annotations

import json
import os
import time
import re
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts" / "overnight"))
sys.path.insert(0, str(REPO / ".claude" / "hooks"))
import verify_tier as vt  # noqa: E402

_PATH_RE = re.compile(r"(?:scripts|tests|tools|resources)/[A-Za-z0-9_./-]+[A-Za-z0-9_]")


def _named_paths(rel: str) -> set[str]:
    """The repository paths a shell script or Makefile names on its command lines (comments and echo lines
    left out), that exist in the tree."""
    found = set()
    here = str(Path(rel).parent) + "/"
    for line in (REPO / rel).read_text(encoding="utf-8").splitlines():
        body = line.strip()
        if not body or body.startswith("#") or re.match(r"@?echo\b", body):
            continue
        body = body.split(" #", 1)[0]
        for var, to in (("$SCRIPT_DIR/", here), ('$(dirname "$0")/', here), ("$REPO_ROOT/", ""),
                        ("${SCRIPT_DIR}/", here), ("${REPO_ROOT}/", "")):
            body = body.replace(var, to)
        for m in _PATH_RE.findall(body):
            if (REPO / m).exists():
                found.add(m)
    return found


@pytest.mark.parametrize("paths,tier", [
    (["todo/00-infrastructure/TODO-08-automation-hardening.md"], "docs"),
    (["docs/infrastructure/sessions.md", "README.md", "LICENSE"], "docs"),
    (["scripts/review_spawn.py"], "tooling"),
    ([".claude/skills/implement-todo-section/SKILL.md"], "tooling"),
    (["src/apps/notepad/notepad.c"], "product"),
    (["include/desktop/theme_tokens.h", "user/libc/string.c"], "product"),
    (["src/kernel/smp/smp.c"], "boot"),
    (["todo/x.md", "scripts/review_spawn.py", "src/apps/a.c"], "product"),
    (["todo/x.md", "src/apps/a.c", "src/kernel/smp/smp.c"], "boot"),
    ([], "docs"),
])
def test_the_checkpoint_sets_take_their_tier(paths, tier):
    assert vt.classify(paths) == tier


def test_a_path_no_rule_names_is_boot():
    assert vt.tier_of("newtopdir/thing.bin") == "boot"
    assert vt.classify(["todo/a.md", "newtopdir/thing.bin"]) == "boot"


@pytest.mark.parametrize("path", [
    "tools/memmap-check/check.sh", "scripts/build.sh", "scripts/build-eif.py", "scripts/gen-user-abi.py",
    "Makefile", "user/user.ld", "src/libs/lz4/lz4_merge.ld", "resources/icons/src/folder.svg",
    "tests/usermode.manifest", "scripts/test.sh",
])
def test_build_feeding_paths_are_product_or_higher(path):
    assert vt.tier_of(path) in ("product", "boot")


@pytest.mark.parametrize("path", [
    "scripts/uki-pack.sh", "scripts/smoke-double-panic.py", "scripts/test-smoke-matrix.sh",
    "src/boot/linker.ld", "resources/boot/boot.conf", "include/kernel/boot_info.h",
])
def test_what_only_the_matrix_exercises_is_boot(path):
    assert vt.tier_of(path) == "boot"


def test_every_script_build_sh_runs_is_product_or_higher():
    named = {p for p in _named_paths("scripts/build.sh") if p.startswith("scripts/")}
    assert named, "build.sh names no script: the reader is broken"
    low = sorted(p for p in named if vt.tier_of(p) not in ("product", "boot"))
    assert not low, f"build.sh runs these, but they classify below product: {low}"


def test_every_file_the_makefile_installs_from_tests_is_product_or_higher():
    named = {p for p in _named_paths("Makefile") if p.startswith("tests/")}
    assert {"tests/usermode.manifest", "tests/perf-baseline.json"} <= named
    assert all(vt.tier_of(p) in ("product", "boot") for p in named), named


# The CI-parity suite runs these on its own path: ci-container.sh is the separate CI-container tier.
_NOT_ON_THE_PARITY_PATH = {"scripts/ci-container.sh"}


def test_every_script_the_ci_parity_suite_runs_is_product_or_higher():
    named = {p for p in _named_paths("scripts/test.sh") if p.startswith("scripts/")} - _NOT_ON_THE_PARITY_PATH
    assert "scripts/patch-boot-conf.sh" in named and "scripts/utest-frame.py" in named
    low = sorted(p for p in named if vt.tier_of(p) not in ("product", "boot"))
    assert not low, f"test.sh runs these, but they classify below product: {low}"
    assert "ci-parity" in [c["label"] for c in vt.checks(vt.classify(["scripts/pdeathsig.py"]), [])]
    for odd, plain in (("scripts/../src/kernel/test/test_runner.c", "src/kernel/test/test_runner.c"),
                       ("././scripts/overnight/verify_tier.py", "scripts/overnight/verify_tier.py")):
        assert vt.canonical(odd) == plain and vt.tier_of(odd) == vt.tier_of(plain)
        labels = []
        for p in (odd, plain):
            r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/verify_tier.py"), "--json", p],
                               capture_output=True, text=True, cwd=REPO)
            assert r.returncode == 0, r.stderr
            labels.append([c["label"] for c in json.loads(r.stdout)["checks"]])
        assert labels[0] == labels[1], odd
    assert vt.canonical("../x.c") is None and vt.canonical("/etc/passwd") is None and vt.tier_of("../x.c") == "boot"
    r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/verify_tier.py"), "--json", "src/../../x.c"],
                       capture_output=True, text=True, cwd=REPO)
    assert r.returncode == 2 and "not a path inside the repository" in r.stderr
    parity = [c for c in vt.checks(vt.classify(["src/kernel/a.c"]), []) if c["label"] == "ci-parity"][0]
    assert parity["cmd"] == ["env", "CI_PARITY=1", "TIMEOUT=300", "bash", "scripts/test.sh", "QUIET=1"]  # as CI


# The product tier runs build.sh itself, and build.sh runs receipts.py: a change to either gets the build and
# the CI-parity suite, which boot the image, without the matrix.
_RUN_BELOW_BOOT = {"scripts/build.sh", "scripts/overnight/receipts.py"}


def test_every_file_the_smoke_scripts_run_or_read_is_boot():
    named = _named_paths("scripts/test-smoke.sh") | _named_paths("scripts/test-smoke-matrix.sh")
    assert "scripts/uki-pack.sh" in named and "scripts/smoke-double-panic.py" in named
    low = sorted(p for p in named - _RUN_BELOW_BOOT if vt.tier_of(p) != "boot")
    assert not low, f"the smoke scripts run these, but they classify below boot: {low}"
    assert all(vt.tier_of(p) == "product" for p in _RUN_BELOW_BOOT & named)


def _labels(tier, paths=()):
    return [c["label"] for c in vt.checks(tier, list(paths))]


def test_a_tier_runs_every_check_of_the_tiers_below_it(monkeypatch):
    for touched in (False, True):
        monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT, t=touched: t)
        seen: list[str] = []
        for tier in vt.TIERS:
            labels = _labels(tier)
            assert labels[:len(seen)] == seen, (tier, labels, seen)
            seen = labels
        assert ("runner-suite" in seen) is touched
        assert ("runner-suite" in _labels("docs")) is touched     # owed whatever the tier
    monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT: False)
    assert _labels("docs") == ["lint", "site", "plan"]
    assert _labels("boot")[-1] == "smoke-matrix"


def test_every_check_runs_through_run_artifact_and_heavy_ones_through_heavy_sh(monkeypatch):
    monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT: True)
    for c in vt.checks("boot", []):
        assert c["argv"][:4] == ["bash", "scripts/overnight/run-artifact.sh", f"verify-{c['label']}", "--"]
        assert (c["argv"][4:6] == ["bash", "scripts/hooks/heavy.sh"]) is c["heavy"]
    heavy = {c["label"] for c in vt.checks("boot", []) if c["heavy"]}
    assert heavy == {"tooling", "runner-suite", "build", "ci-parity", "smoke-matrix"}


def test_a_checker_classifies_at_the_tier_that_runs_it_or_higher(monkeypatch):
    monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT: True)
    below: set[str] = set()
    for tier in vt.TIERS:
        for c in vt.checks(tier, []):
            if c["label"] in below:
                continue
            below.add(c["label"])
            scripts = [a for a in c["cmd"] if a.startswith("scripts/")]
            assert scripts, c
            for s in scripts:
                assert vt.TIERS.index(vt.tier_of(s)) >= vt.TIERS.index(tier), (tier, s)


def test_the_runner_suite_follows_the_control_plane_manifest():
    assert vt.touches_control_plane(["scripts/overnight/control-plane-manifest.txt"]) is True
    assert vt.touches_control_plane(["docs/index.md"]) is False
    assert vt.touches_control_plane([]) is False


def test_the_tree_module_loader_alone_runs_the_runner_suite():
    paths = [".claude/hooks/_tree_modules.py"]
    assert vt.touches_control_plane(paths)
    assert "runner-suite" in [c["label"] for c in vt.checks(vt.classify(paths), paths)]


def test_a_docs_tier_path_in_the_control_plane_still_runs_its_suite():
    paths = ["scripts/overnight/README.md"]
    assert vt.classify(paths) == "docs" and vt.touches_control_plane(paths)
    assert "runner-suite" in [c["label"] for c in vt.checks("docs", paths)]
    assert "runner-suite" not in [c["label"] for c in vt.checks("docs", ["docs/index.md"])]


def _git(root: Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True, text=True).stdout


def _repo(tmp_path: Path) -> Path:
    _git(tmp_path, "init", "-q")
    _git(tmp_path, "config", "user.email", "t@example.invalid")
    _git(tmp_path, "config", "user.name", "t")
    return tmp_path


def _write(root: Path, rel: str, text: str) -> None:
    (root / rel).parent.mkdir(parents=True, exist_ok=True)
    (root / rel).write_text(text)


def _commit_all(root: Path, msg: str) -> str:
    _git(root, "add", "-A")
    _git(root, "commit", "-qm", msg)
    return _git(root, "rev-parse", "HEAD").strip()


def test_the_run_stops_at_the_first_failing_check(monkeypatch):
    monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT: False)
    calls = []

    def fake(argv, **_kw):
        calls.append(argv[2])
        rc = 1 if argv[2] == "verify-tooling" else 0
        env = {"label": argv[2], "exit": rc, "state": "complete", "artifact": "a.log"}
        return subprocess.CompletedProcess(argv, 0, stdout=json.dumps(env, indent=1) + "\n", stderr="")

    ok, results = vt.run_checks(vt.checks("boot", []), runner=fake)
    assert ok is False
    assert calls == ["verify-lint", "verify-site", "verify-plan", "verify-tooling"]
    assert results[-1]["exit"] == 1 and results[-1]["envelope"]["artifact"] == "a.log"


def test_a_check_past_the_budget_is_stopped_with_its_whole_group(tmp_path):
    pidfile = tmp_path / "child.pid"
    plan = [{"label": "hang", "argv": ["bash", "-c", f'sleep 300 & echo $! > "{pidfile}"; wait']}]
    started = time.monotonic()
    ok, results = vt.run_checks(plan, root=tmp_path, budget=2)
    assert ok is False and results[0]["exit"] == 124 and "budget" in results[0]["problem"]
    assert time.monotonic() - started < 30
    child = int(pidfile.read_text())
    gone = False
    for _ in range(50):
        try:
            os.kill(child, 0)
        except ProcessLookupError:
            gone = True
            break
        time.sleep(0.1)
    assert gone, "the check's background child outlived the budget"
    ok, results = vt.run_checks(plan, root=tmp_path, budget=0)          # nothing starts once it is spent
    assert ok is False and results[0]["exit"] == 124


def test_a_supervisor_gets_the_grace_to_stop_its_own_workers(tmp_path):
    # run_all.py's shape: the leader exits on TERM at once, while a supervisor in its group stops workers
    # that run in sessions of their own from its TERM handler, which takes a moment.
    sup = tmp_path / "sup.py"
    sup.write_text(
        "import signal, subprocess, sys, time\n"
        "w = subprocess.Popen(['sleep', '300'], start_new_session=True)  # LIFECYCLE-WAIVER: test worker\n"
        "def stop(*_):\n"
        "    time.sleep(2)\n"
        "    w.kill(); w.wait(); sys.exit(0)\n"
        "signal.signal(signal.SIGTERM, stop)\n"
        "open(sys.argv[1], 'w').write(str(w.pid))\n"
        "while True:\n"
        "    time.sleep(1)\n")
    pidfile = tmp_path / "worker.pid"
    plan = [{"label": "sup", "argv": ["bash", "-c", f'python3 "{sup}" "{pidfile}" & wait']}]
    ok, results = vt.run_checks(plan, root=tmp_path, budget=4)
    assert ok is False and results[0]["exit"] == 124
    worker = int(pidfile.read_text())
    try:
        os.kill(worker, 0)
        alive = True
    except ProcessLookupError:
        alive = False
    assert not alive, "the supervisor was killed before it stopped its worker"


def test_the_budget_counts_discovery_and_the_plan_is_built_once(monkeypatch):
    calls = []
    got = []

    def slow(paths, root=vt.ROOT):
        calls.append(1)
        time.sleep(1.2)
        return False
    monkeypatch.setattr(vt, "touches_control_plane", slow)
    monkeypatch.setattr(vt, "run_checks", lambda plan, budget=None: (got.append(budget), (True, []))[1])
    assert vt.main(["--run", "--budget", "100", "scripts/x.py"]) == 0
    assert len(calls) == 1 and got and got[0] <= 98.9


def test_only_a_tooling_run_writes_the_changed_path_listing_and_it_is_removed(monkeypatch):
    seen = []

    mine = vt.ROOT / "build" / "verify-tier" / f"changed-paths-{os.getpid()}.txt"
    during = []

    def fake(plan, budget=None):
        during.append(mine.exists())
        for c in plan:
            if c["label"] == "tooling":
                listing = c["cmd"][1].split("=", 1)[1]
                seen.append((listing, os.path.exists(listing)))
        return True, []
    monkeypatch.setattr(vt, "run_checks", fake)
    monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT: False)
    assert vt.main(["--run", "docs/a.md"]) == 0 and seen == [] and during == [False]
    assert vt.main(["--run", "scripts/x.py"]) == 0
    assert len(seen) == 1 and seen[0][1] is True and not os.path.exists(seen[0][0])


def test_lint_skips_the_checks_the_site_and_plan_legs_run():
    lint = vt.checks("docs", [])[0]
    assert lint["label"] == "lint" and lint["cmd"][:3] == ["env", "SKIP_LINT_SITE=1", "SKIP_LINT_TODO_PLAN=1"]
    assert [c["label"] for c in vt.checks("docs", [])][1:3] == ["site", "plan"]


def test_the_real_run_artifact_envelope_is_read_and_a_missing_one_fails(tmp_path):
    wrapper = str(REPO / "scripts" / "overnight" / "run-artifact.sh")
    plan = [{"label": "probe", "argv": ["bash", wrapper, "verify-probe", "--", "false"]}]
    ok, results = vt.run_checks(plan, root=tmp_path)            # every write lands in the fixture tree
    assert ok is False and results[0]["exit"] == 1 and results[0]["problem"] is None
    artifact = results[0]["envelope"]["artifact"]
    assert artifact.endswith("-verify-probe.log") and (tmp_path / artifact).exists()
    silent = [{"label": "probe", "argv": ["true"]}]
    ok, results = vt.run_checks(silent, root=tmp_path)
    assert ok is False and results[0]["envelope"] is None and results[0]["problem"]


def test_a_range_counts_both_names_of_a_rename_and_keeps_unusual_names(tmp_path):
    root = _repo(tmp_path)
    _write(root, "docs/a.md", "x\n" * 20)
    base = _commit_all(root, "a")
    (root / "src" / "kernel").mkdir(parents=True)
    _git(root, "mv", "docs/a.md", "src/kernel/a.md")
    _write(root, "docs/caf\u00e9.md", "y\n")
    _commit_all(root, "b")
    paths = vt.range_paths(f"{base}..HEAD", root)
    assert sorted(paths) == ["docs/a.md", "docs/caf\u00e9.md", "src/kernel/a.md"]
    assert vt.classify(paths) == "boot"
    assert vt.classify(["docs/caf\u00e9.md"]) == "docs"
    with pytest.raises(ValueError):
        vt.range_paths("HEAD", root)


def test_a_range_is_run_only_on_its_own_tip(tmp_path):
    root = _repo(tmp_path)
    _write(root, "src/apps/a.c", "1\n")
    base = _commit_all(root, "a")
    _write(root, "src/apps/a.c", "2\n")
    tip = _commit_all(root, "b")
    assert vt.checkout_problem(f"{base}..{tip}", root) == (tip, None)
    _write(root, "todo/implementation-plan.md", "a local repair the plan check would read\n")
    _, why = vt.checkout_problem(f"{base}..{tip}", root)
    assert why and "todo/implementation-plan.md" in why        # untracked counts
    (root / "todo/implementation-plan.md").unlink()
    _write(root, "src/apps/a.c", "3\n")
    _, why = vt.checkout_problem(f"{base}..{tip}", root)
    assert why and "src/apps/a.c" in why
    _git(root, "checkout", "-q", "--", "src/apps/a.c")
    assert vt.checkout_problem(f"{base}..{tip}", root) == (tip, None)
    _, why = vt.checkout_problem(f"{base}..{base}", root)
    assert why and "not the range's tip" in why


def test_the_post_commit_smoke_hook_reads_the_landed_trees_tiers(tmp_path):
    import post_commit_smoketest_boot as hook
    assert hook._needs_smoke(["src/apps/notepad/notepad.c"]) is True
    assert hook._needs_smoke(["src/kernel/smp/smp.c"]) is True
    assert hook._needs_smoke(["todo/x.md", "scripts/review_spawn.py"]) is False
    assert hook._needs_smoke([]) is False
    assert not hasattr(hook, "_BOOT_PATHS")
    other = tmp_path / "other"
    _write(other, "scripts/overnight/verify_tier.py", "def classify(paths):\n    return 'boot'\n")
    assert hook._needs_smoke(["todo/x.md"], other) is True        # the landed tree's own policy decides
    broken = tmp_path / "broken"
    _write(broken, "scripts/overnight/verify_tier.py", "import a_module_that_is_not_there\n")
    assert hook._needs_smoke(["todo/x.md"], broken) is True       # never the dispatching tree's rules


def test_the_post_commit_smoke_runs_when_git_cannot_list_the_commit(monkeypatch, tmp_path):
    import post_commit_smoketest_boot as hook
    ran = []
    monkeypatch.setattr(hook, "_changed_paths", lambda root, parent=None: None)

    class _Lock:
        def __enter__(self):
            return (False, None)

        def __exit__(self, *exc):
            return False

    monkeypatch.setattr(hook.pclock, "try_acquire", lambda: _Lock())
    monkeypatch.setattr(hook.pclock, "emit_deferred", lambda *a: ran.append(a) or 0)
    hook._for_tree(str(tmp_path))
    assert ran, "an unlistable commit must reach the smoke (here: its deferral), never a silent skip"


def test_the_post_commit_listing_of_a_merge_is_against_its_first_parent(tmp_path):
    import post_commit_smoketest_boot as hook
    root = _repo(tmp_path)
    _write(root, "docs/a.md", "base\n")
    _commit_all(root, "base")
    trunk = _git(root, "rev-parse", "--abbrev-ref", "HEAD").strip()
    _git(root, "checkout", "-q", "-b", "side")
    _write(root, "src/kernel/k.c", "int k;\n")
    _write(root, "docs/a.md", "side\n")
    _commit_all(root, "side")
    _git(root, "checkout", "-q", trunk)
    _write(root, "docs/a.md", "trunk\n")
    _commit_all(root, "trunk")
    subprocess.run(["git", "-C", str(root), "merge", "-q", "--no-ff", "side"], capture_output=True)  # conflicts
    _write(root, "docs/a.md", "resolved\n")
    _git(root, "add", "docs/a.md")
    _git(root, "commit", "-q", "--no-edit")
    changed = hook._changed_paths(str(root))
    assert "src/kernel/k.c" in changed                 # taken unchanged from the second parent
    assert hook._needs_smoke(changed) is True


def test_the_post_commit_listing_keeps_the_boot_side_of_a_rename(tmp_path):
    import post_commit_smoketest_boot as hook
    root = _repo(tmp_path)
    _write(root, "src/kernel/a.c", "int a(void) { return 1; }\n" * 10)
    _commit_all(root, "a")
    (root / "docs").mkdir()
    _git(root, "mv", "src/kernel/a.c", "docs/a.c")
    _commit_all(root, "move")
    changed = hook._changed_paths(str(root))
    assert sorted(changed) == ["docs/a.c", "src/kernel/a.c"]
    assert hook._needs_smoke(changed) is True


def test_the_commit_gate_reads_the_shared_boot_list_and_fails_toward_boot(monkeypatch):
    import section_commit_gate as scg
    assert not hasattr(scg, "_SMOKE_BOOT_PATH_GLOBS")
    staged = ["resources/boot/boot.conf", "src/apps/a.c", "todo/x.md"]
    assert scg._smoke_boot_paths(staged) == ["resources/boot/boot.conf"]
    assert scg._smoke_boot_paths(["src/kernel/fs/vfs.c"]) == ["src/kernel/fs/vfs.c"]
    monkeypatch.setattr(scg, "_tree_module", lambda root, name: None)
    assert scg._smoke_boot_paths(["scripts/uki-pack.sh", "todo/x.md"]) == ["scripts/uki-pack.sh", "todo/x.md"]


def test_a_committed_tree_whose_classifier_fails_to_load_counts_every_path_as_boot(tmp_path):
    import section_commit_gate as scg
    _write(tmp_path, "scripts/overnight/verify_tier.py", "raise ImportError('broken in this commit')\n")
    assert scg._smoke_boot_paths(["todo/x.md", "scripts/review_spawn.py"], tmp_path) == ["todo/x.md",
                                                                                     "scripts/review_spawn.py"]


def _todo(box: str) -> str:
    return ("# T\n\n## Implementation Order\n\n| Star | Order | Section | Deliverable | Depends | Status |\n"
            "| ---- | :---: | :---: | ----------- | ------- | :----: |\n"
            f"| star | 1 | \u00a71 | Boot config | -- | [{box}] |\n\n## 1. Boot config\n\n- [{box}] Set it\n")


def _gate_repo(tmp_path: Path) -> Path:
    """A tree with the classifier and receipt code, a kernel source, a smoke helper, a built kernel and loader,
    and an active implement-todo-section."""
    root = _repo(tmp_path)
    for rel in ("scripts/overnight/verify_tier.py", "scripts/overnight/receipts.py"):
        _write(root, rel, (REPO / rel).read_text(encoding="utf-8"))
    _write(root, "src/kernel/a.c", "int a(void) { return 1; }\n")
    _write(root, "src/kernel/gone.c", "int g(void) { return 1; }\n")
    _write(root, "scripts/uki-pack.sh", "echo pack\n")
    _write(root, "todo/T.md", _todo(" "))
    _write(root, ".gitignore", "build/\n.claude/state/\n")
    _commit_all(root, "init")
    _write(root, "build/kernel.exe", "KERNEL")
    _write(root, "build/tools/BOOTX64.EFI", "LOADER")
    _write(root, ".claude/state/skill-progress.json", '{"implement-todo-section": {"steps": [1]}}')
    return root


def _record_smoke(root: Path) -> None:
    """Build, then smoke, over the current tree, as build.sh and test-smoke.sh record them."""
    for verb in ("record-build", "record-smoke"):
        r = subprocess.run([sys.executable, str(root / "scripts/overnight/receipts.py"), verb, str(root)],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr


def _step16(root: Path):
    import section_commit_gate as scg
    return scg._step16_smoke_check(root, scg._smoke_staged_paths(root), "git commit")


def test_step16_needs_a_receipt_over_the_staged_content_and_covers_deletions(monkeypatch, tmp_path):
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _gate_repo(tmp_path)
    _git(root, "rm", "-q", "src/kernel/gone.c")
    _write(root, "scripts/uki-pack.sh", "echo pack v2\n")
    _git(root, "add", "scripts/uki-pack.sh")
    ok, why = _step16(root)
    assert ok is False and "no smoke receipt" in why
    _record_smoke(root)                                    # a passing smoke of exactly this tree
    assert _step16(root) == (True, "")
    _write(root, "scripts/uki-pack.sh", "echo pack v3\n")     # changed again after staging
    ok, why = _step16(root)
    assert ok is False and "differs between the index and the working tree" in why
    _git(root, "add", "scripts/uki-pack.sh")
    ok, why = _step16(root)
    assert ok is False and "build inputs changed" in why     # the receipt booted v2, not v3
    _record_smoke(root)
    assert _step16(root) == (True, "")
    _write(root, "build/tools/BOOTX64.EFI", "ANOTHER LOADER")
    ok, why = _step16(root)
    assert ok is False and "built image changed" in why


def test_step16_refuses_a_companion_smoke_input_left_unstaged(monkeypatch, tmp_path):
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _gate_repo(tmp_path)
    _write(root, "src/kernel/a.c", "int a(void) { return 2; }\n")
    _git(root, "add", "src/kernel/a.c")
    _write(root, "resources/boot/boot.conf", "needed_by_the_kernel_change=1\n")   # untracked companion
    _record_smoke(root)
    ok, why = _step16(root)
    assert ok is False and "resources/boot/boot.conf" in why
    _git(root, "add", "resources/boot/boot.conf")
    _write(root, "include/kernel/a.h", "#define A 2\n")                             # a second, tracked-later one
    _git(root, "add", "include/kernel/a.h")
    _write(root, "include/kernel/a.h", "#define A 3\n")
    _record_smoke(root)
    ok, why = _step16(root)
    assert ok is False and "include/kernel/a.h" in why
    _git(root, "add", "include/kernel/a.h")
    _record_smoke(root)
    assert _step16(root) == (True, "")


def test_step16_refuses_an_unstaged_generated_abi_header(monkeypatch, tmp_path):
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _gate_repo(tmp_path)
    _write(root, "abi/generated/abi_contract.h", "#define ABI 1\n")
    _commit_all(root, "abi")
    _write(root, "src/kernel/a.c", "int a(void) { return 2; }\n")
    _git(root, "add", "src/kernel/a.c")
    _write(root, "abi/generated/abi_contract.h", "#define ABI 2\n")      # regenerated, left unstaged
    _record_smoke(root)
    ok, why = _step16(root)
    assert ok is False and "abi/generated/abi_contract.h" in why


def test_step16_refuses_an_unstaged_packer_or_installed_manifest(monkeypatch, tmp_path):
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _gate_repo(tmp_path)
    _write(root, "scripts/build-eif.py", "PACK = 1\n")
    _write(root, "tests/usermode.manifest", "a.exe\n")
    _commit_all(root, "image inputs")
    for rel, text in (("scripts/build-eif.py", "PACK = 2\n"), ("tests/usermode.manifest", "b.exe\n")):
        _write(root, "src/kernel/a.c", f"int a(void) {{ return {len(text)}; }}\n")
        _git(root, "add", "src/kernel/a.c")
        _write(root, rel, text)                                          # a companion edit left unstaged
        _record_smoke(root)
        ok, why = _step16(root)
        assert ok is False and rel in why, why
        _git(root, "add", rel)
        _record_smoke(root)
        assert _step16(root) == (True, "")
    _write(root, "scripts/build-eif.py", "PACK = 3\n")                  # and a later edit spoils the receipt
    _git(root, "add", "scripts/build-eif.py")
    ok, why = _step16(root)
    assert ok is False and "build inputs changed" in why, why          # the build reads the packer


def test_step16_accepts_a_smoked_new_source_once_staged(monkeypatch, tmp_path):
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _gate_repo(tmp_path)
    _write(root, "src/kernel/new.c", "int n(void) { return 0; }\n")      # smoke-tested while untracked
    _record_smoke(root)
    _git(root, "add", "src/kernel/new.c")                                 # then staged, same bytes
    assert _step16(root) == (True, "")


def test_an_unclassified_path_is_a_smoke_input():
    import receipts
    assert vt.is_boot(".devcontainer/devcontainer.json")
    assert receipts.smoke_input_member(".devcontainer/devcontainer.json")
    assert receipts.smoke_input_member("src/apps/a.c") and not receipts.smoke_input_member("docs/a.md")


def test_the_build_key_follows_an_unclassified_path(tmp_path):
    import receipts
    root = _repo(tmp_path)
    _write(root, ".devcontainer/devcontainer.json", "{}\n")
    _commit_all(root, "a")
    before = receipts.build_input_key(root)
    _write(root, ".devcontainer/devcontainer.json", '{"image": "other"}\n')
    assert receipts.build_input_key(root) != before


def test_step16_reads_a_staged_boot_config_beside_an_app_source_and_both_names_of_a_move(monkeypatch, tmp_path):
    import section_commit_gate as scg
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _gate_repo(tmp_path)
    _write(root, "resources/boot/boot.conf", "test=1\n")
    _write(root, "src/apps/a.c", "int main(void) { return 0; }\n")
    _git(root, "add", "resources/boot/boot.conf", "src/apps/a.c")
    ok, why = _step16(root)
    assert ok is False and "resources/boot/boot.conf" in why
    _git(root, "reset", "-q", "--", "resources/boot/boot.conf")
    assert _step16(root) == (True, "")
    (root / "src/apps/k").mkdir(parents=True)
    _git(root, "mv", "src/kernel/a.c", "src/apps/k/a.c")
    assert "src/kernel/a.c" in scg._smoke_staged_paths(root)
    assert _step16(root)[0] is False
    gate = (REPO / ".claude" / "hooks" / "section_commit_gate.py").read_text(encoding="utf-8")
    assert "_step16_smoke_check(root, smoke_paths, cmd)" in gate


def test_a_row_flip_whose_change_is_a_boot_config_is_a_section_commit(tmp_path):
    import section_commit_gate as scg
    scg._ensure_crc()
    root = _gate_repo(tmp_path)
    _write(root, "resources/boot/boot.conf", "test=1\n")
    _write(root, "todo/T.md", _todo("x"))
    _git(root, "add", "resources/boot/boot.conf", "todo/T.md")
    state, staged_src, _, _ = scg._detect_signature(root)
    # A section commit whose source evidence set is empty: the pin round receipt binds the index (index_tree).
    assert state == "section" and staged_src == []
    _git(root, "reset", "-q", "--", "resources/boot/boot.conf")
    assert scg._detect_signature(root)[0] != "section"


def test_a_row_flip_that_moves_a_boot_config_out_of_the_tier_is_a_section_commit(tmp_path):
    import section_commit_gate as scg
    scg._ensure_crc()
    root = _gate_repo(tmp_path)
    _write(root, "resources/boot/boot.conf", "test=1\n")
    _commit_all(root, "config")
    (root / "docs").mkdir()
    _git(root, "mv", "resources/boot/boot.conf", "docs/boot-config.conf")
    _write(root, "todo/T.md", _todo("x"))
    _git(root, "add", "todo/T.md")
    assert scg._detect_signature(root)[:2] == ("section", [])


def test_a_section_that_only_deletes_a_boot_config_is_a_section_commit(tmp_path):
    import section_commit_gate as scg
    scg._ensure_crc()
    root = _gate_repo(tmp_path)
    _write(root, "resources/boot/boot.conf", "test=1\n")
    _commit_all(root, "config")
    _git(root, "rm", "-q", "resources/boot/boot.conf")
    _write(root, "todo/T.md", _todo("x"))
    _git(root, "add", "todo/T.md")
    assert scg._detect_signature(root)[:2] == ("section", [])


def test_a_kernel_source_rename_keeps_its_source_evidence_set(tmp_path):
    import section_commit_gate as scg
    scg._ensure_crc()
    root = _gate_repo(tmp_path)
    _git(root, "mv", "src/kernel/a.c", "src/kernel/b.c")
    _write(root, "todo/T.md", _todo("x"))
    _git(root, "add", "todo/T.md")
    state, staged_src, _, _ = scg._detect_signature(root)
    assert state == "section" and staged_src == ["src/kernel/b.c"]   # no deleted name the fallback cannot bind


def test_the_section_manifest_gates_named_boot_paths_that_do_not_exist_yet(tmp_path):
    _write(tmp_path, ".devcontainer/devcontainer.json", "{}\n")
    _write(tmp_path, ".clangd", "CompileFlags: {}\n")
    _write(tmp_path, "todo/T.md", "# T\n\n## 1. S\n\n- [ ] Add `src/kernel/new_thing.c`\n\n## 2. U\n\n"
           "- [ ] Set `resources/boot/boot.conf` keys\n\n## 3. D\n\n- [ ] Update `docs/a.md`\n\n## 4. C\n\n"
           "- [ ] Pin `.devcontainer/devcontainer.json`\n\n## 5. R\n\n- [ ] Tune `.clangd`\n\n## 6. N\n\n"
           "- [ ] Add `firmware/blob.bin`\n\n## 7. K\n\n- [ ] Add `firmware/Kconfig` and `firmware/.config`\n")
    def gates(n):
        r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/section-manifest.py"), "todo/T.md", str(n),
                            "--project", str(tmp_path)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        return json.loads(r.stdout)["required_gates"]
    assert "smoke test (boot-path change)" in gates(1)
    assert "smoke test (boot-path change)" in gates(2)
    assert "smoke test (boot-path change)" not in gates(3)
    assert "smoke test (boot-path change)" in gates(4)
    assert "smoke test (boot-path change)" in gates(5)                # a tracked root file
    assert "smoke test (boot-path change)" in gates(6)                # a file under a new top-level directory
    assert "smoke test (boot-path change)" in gates(7)                # extensionless and dotfile proposals


def test_the_section_manifest_skips_ignored_generated_outputs(tmp_path):
    root = _repo(tmp_path)
    _write(root, ".gitignore", "build/\n")
    _write(root, "todo/T.md", "# T\n\n## 1. G\n\n- [ ] Regenerate `build/todo-cache.json` from `scripts/x.py`\n\n"
           "## 2. K\n\n- [ ] Add `firmware/Kconfig`\n\n## 3. R\n\n- [ ] Rebase `scripts/x.py` onto `origin/main`\n")
    _commit_all(root, "init")
    head = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    subprocess.run(["git", "-C", str(root), "update-ref", "refs/remotes/origin/main", head], check=True)

    def gates(n):
        r = subprocess.run([sys.executable, str(REPO / "scripts/overnight/section-manifest.py"), "todo/T.md", str(n),
                            "--project", str(root)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        return json.loads(r.stdout)["required_gates"]
    assert "smoke test (boot-path change)" not in gates(1)            # an ignored output is not an input
    assert "smoke test (boot-path change)" in gates(2)                # a proposed path no rule ignores
    assert "smoke test (boot-path change)" not in gates(3)            # a git ref is not a proposed file
