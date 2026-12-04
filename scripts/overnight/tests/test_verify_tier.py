"""verify_tier.py: the tier a path set takes, the checks each tier runs, and the one boot-path list the post-commit
smoke hook, the commit gate's smoke check and the section manifest read (the automation-hardening roadmap,
"Integration checks follow the paths a batch touches")."""
from __future__ import annotations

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
    (["docs/infrastructure/parallel-lanes.md", "README.md", "LICENSE"], "docs"),
    (["scripts/lane_bus.py"], "tooling"),
    ([".claude/skills/implement-todo-section/SKILL.md"], "tooling"),
    (["src/apps/notepad/notepad.c"], "product"),
    (["include/desktop/theme_tokens.h", "user/libc/string.c"], "product"),
    (["src/kernel/smp/smp.c"], "boot"),
    (["todo/x.md", "scripts/lane_bus.py", "src/apps/a.c"], "product"),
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


def test_the_run_stops_at_the_first_failing_check(monkeypatch):
    monkeypatch.setattr(vt, "touches_control_plane", lambda paths, root=vt.ROOT: False)
    calls = []

    def fake(argv, **_kw):
        calls.append(argv[2])
        rc = 1 if argv[2] == "verify-tooling" else 0
        return subprocess.CompletedProcess(argv, rc, stdout=f'{{"label": "{argv[2]}", "exit": {rc}}}\n', stderr="")

    ok, results = vt.run_checks(vt.checks("boot", []), runner=fake)
    assert ok is False
    assert calls == ["verify-lint", "verify-site", "verify-plan", "verify-tooling"]
    assert results[-1] == {"label": "tooling", "exit": 1, "envelope": {"label": "verify-tooling", "exit": 1}}


def test_a_range_counts_both_names_of_a_rename(tmp_path):
    def git(*a):
        return subprocess.run(["git", "-C", str(tmp_path), *a], check=True, capture_output=True, text=True)
    git("init", "-q")
    git("config", "user.email", "t@example.invalid")
    git("config", "user.name", "t")
    (tmp_path / "docs").mkdir()
    (tmp_path / "docs" / "a.md").write_text("x\n" * 20)
    git("add", "-A")
    git("commit", "-qm", "a")
    base = git("rev-parse", "HEAD").stdout.strip()
    (tmp_path / "src" / "kernel").mkdir(parents=True)
    git("mv", "docs/a.md", "src/kernel/a.md")
    git("commit", "-qm", "b")
    paths = vt.range_paths(f"{base}..HEAD", tmp_path)
    assert sorted(paths) == ["docs/a.md", "src/kernel/a.md"]
    assert vt.classify(paths) == "boot"
    with pytest.raises(ValueError):
        vt.range_paths("HEAD", tmp_path)


def test_the_post_commit_smoke_hook_reads_the_shared_tiers():
    import post_commit_smoketest_boot as hook
    assert hook._needs_smoke(["src/apps/notepad/notepad.c"]) is True
    assert hook._needs_smoke(["src/kernel/smp/smp.c"]) is True
    assert hook._needs_smoke(["todo/x.md", "scripts/lane_bus.py"]) is False
    assert hook._needs_smoke([]) is False
    assert not hasattr(hook, "_BOOT_PATHS")


def test_the_commit_gate_reads_the_shared_boot_list_from_every_staged_path(monkeypatch):
    import section_commit_gate as scg
    assert not hasattr(scg, "_SMOKE_BOOT_PATH_GLOBS")
    staged = ["resources/boot/boot.conf", "src/apps/a.c", "todo/x.md"]
    assert scg._smoke_boot_paths(staged) == ["resources/boot/boot.conf"]
    assert scg._smoke_boot_paths(["src/kernel/fs/vfs.c"]) == ["src/kernel/fs/vfs.c"]


def test_a_smoke_receipt_covers_a_deleted_source_only_inside_its_inputs(monkeypatch, tmp_path):
    import receipts
    import section_commit_gate as scg
    monkeypatch.setattr(receipts, "check_smoke", lambda root: (True, "green"))
    assert scg._smoke_receipt_covers(tmp_path, ["src/kernel/gone.c"]) is True
    assert scg._smoke_receipt_covers(tmp_path, ["keys/MOK.cer"]) is False
    monkeypatch.setattr(receipts, "check_smoke", lambda root: (False, "build inputs changed"))
    assert scg._smoke_receipt_covers(tmp_path, ["src/kernel/gone.c"]) is False


def test_the_section_manifest_reads_the_shared_boot_list():
    text = (REPO / "scripts" / "overnight" / "section-manifest.py").read_text(encoding="utf-8")
    assert "from verify_tier import is_boot" in text and "BOOT_PATHS = (" not in text


def _step16_root(tmp_path: Path) -> Path:
    state = tmp_path / ".claude" / "state"
    state.mkdir(parents=True)
    (state / "skill-progress.json").write_text('{"implement-todo-section": {"steps": [1]}}')
    return tmp_path


def test_step16_refuses_a_boot_config_staged_beside_an_app_source_without_a_smoke_log(monkeypatch, tmp_path):
    import section_commit_gate as scg
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _step16_root(tmp_path)
    ok, why = scg._step16_smoke_check(root, ["resources/boot/boot.conf", "src/apps/a.c", "todo/x.md"], "git commit")
    assert ok is False and "resources/boot/boot.conf" in why
    assert scg._step16_smoke_check(root, ["src/apps/a.c", "todo/x.md"], "git commit") == (True, "")
    gate = (REPO / ".claude" / "hooks" / "section_commit_gate.py").read_text(encoding="utf-8")
    assert "_step16_smoke_check(root, _staged_paths(root), cmd)" in gate   # every staged path, not sources only


def test_step16_accepts_a_green_receipt_for_a_deleted_kernel_source(monkeypatch, tmp_path):
    import receipts
    import section_commit_gate as scg
    monkeypatch.delenv("SKIP_SMOKE_GATE", raising=False)
    root = _step16_root(tmp_path)
    (root / "build").mkdir()
    (root / "build" / "smoke-test.stripped.log").write_text("Boot complete in 2s\nC:\\>\n")
    monkeypatch.setattr(receipts, "check_smoke", lambda r: (False, "build inputs changed"))
    ok, why = scg._step16_smoke_check(root, ["src/kernel/gone.c"], "git commit")
    assert ok is False and "not present" in why
    monkeypatch.setattr(receipts, "check_smoke", lambda r: (True, "green"))
    assert scg._step16_smoke_check(root, ["src/kernel/gone.c"], "git commit") == (True, "")
