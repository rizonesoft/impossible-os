"""Tests for the 4-lane Antigravity CLI architecture (Orchestrator + 3 worker lanes)."""
import hashlib
import importlib.util
import json
import os
import shutil
import shlex
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
LANES_PY = REPO / "scripts" / "lanes.py"
BUS_PY = REPO / "scripts" / "lane_bus.py"
ICON_PY = REPO / "scripts" / "campaign-icon.py"
BRIDGE_PY = REPO / "scripts" / "agy-hook-bridge.py"
GIT = ["git", "-c", "user.email=t@example.com", "-c", "user.name=T"]
SEC_SIGN = "\u00a7"

FOUR_LANE_MAP = """stale_secs = 180
generated = ["COUNT.md", "README.md", "todo/implementation-plan.md"]

[lane.main]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "."
paths = []
output = "commits"
role = "orchestrator"
branch = "main"
affinity = []
limits = { memory = "16G", cpu = "400%" }

[lane.lane-1]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "../impossible-os-lane-1"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-1"
affinity = ["01-boot-platform", "02-kernel-core"]
limits = { memory = "6G", cpu = "200%" }

[lane.lane-2]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "../impossible-os-lane-2"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-2"
affinity = ["09-shell-utilities", "11-apps"]
limits = { memory = "6G", cpu = "200%" }

[lane.lane-3]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "../impossible-os-lane-3"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-3"
affinity = ["08-graphics-ui", "00-infrastructure"]
limits = { memory = "6G", cpu = "200%" }
"""


# A stand-in process lives only while its owner (the pytest process, "$0") does, so a suite killed before
# teardown leaves nothing running; teardown kills it sooner.
_OWNED_LOOP = 'while kill -0 "$0" 2>/dev/null; do sleep 1; done'


def _copy_bus_readers(repo: Path) -> None:
    """The bus reads every section through the roadmap's own splitter: a fixture that copies lane_bus.py copies it
    too (todo_fence.py and the cache_schema.py it loads)."""
    (repo / "scripts" / "todo-graph").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/todo_fence.py", "scripts/todo-graph/cache_schema.py"):
        shutil.copy(REPO / rel, repo / rel)


def _kill_group(pid: int) -> None:
    for target in (-pid, pid):
        try:
            os.kill(target, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass                                  # already gone: teardown has nothing to stop


@pytest.fixture
def fake_tmux(tmp_path):
    """A stateful fake tmux (fake_tmux.py) whose panes are real processes, plus an agy that runs until
    the test ends, for tests that drive the lane lifecycle (scripts/lanes.py) end to end. Every pane's
    process group is reaped at teardown."""
    bindir = tmp_path / "ftbin"
    bindir.mkdir()
    (bindir / "tmux").write_text(f"#!/bin/sh\nexec {sys.executable} {Path(__file__).resolve().parent / 'fake_tmux.py'} \"$@\"\n")
    (bindir / "agy").write_text(f"#!/bin/sh\nwhile kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done\n")
    for f in ("tmux", "agy"):
        (bindir / f).chmod(0o755)
    d = tmp_path / "tmux-server"
    env = {"PATH": f"{bindir}:{os.environ['PATH']}", "FAKE_TMUX_DIR": str(d), "LANE_HEARTBEAT_SECS": "90",
           "LANE_STOP_WAIT_SECS": "2", "RUN_MAIN_LOCK": str(tmp_path / "main.lock"),
           "AGY_SETTINGS_PATH": str(tmp_path / "no-settings.json")}

    class FT:
        pass
    ft = FT()
    ft.bindir, ft.dir, ft.env = bindir, d, env
    ft.calls = lambda: (d / "calls.log").read_text() if (d / "calls.log").exists() else ""
    ft.clear = lambda: (d / "calls.log").write_text("") if d.exists() else None
    ft.state = lambda: json.loads((d / "state.json").read_text()) if (d / "state.json").exists() else {"sessions": {}}
    yield ft
    for pid in ((d / "pids").read_text().split() if (d / "pids").exists() else []):
        _kill_group(int(pid))


def life_of(state: Path, lane: str) -> dict:
    """LANE's lifecycle record (scripts/lanes.py), or {} when it has none."""
    f = state / "impossible-os" / "lanes" / "sessions" / lane / "life.json"
    return json.loads(f.read_text()) if f.exists() else {}


def set_life(state: Path, lane: str, **fields) -> None:
    """Edit LANE's lifecycle record directly, as a stand-in for a state the lifecycle can be left in."""
    f = state / "impossible-os" / "lanes" / "sessions" / lane / "life.json"
    f.parent.mkdir(parents=True, exist_ok=True)
    life = json.loads(f.read_text()) if f.exists() else {}
    life.update(fields)
    if fields.get("armed"):
        life.setdefault("armed_at", time.time())
    f.write_text(json.dumps(life))


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


lanes = _load("lanes_mod_four", LANES_PY)
icon_mod = _load("campaign_icon_four", ICON_PY)


def run(argv, cwd=None, input_text=None, env=None, timeout=60, check=False):
    p = subprocess.Popen(
        argv, cwd=cwd, env=env, text=True, start_new_session=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        stdin=subprocess.PIPE if input_text is not None else subprocess.DEVNULL,
    )
    try:
        out, err = p.communicate(input_text, timeout=timeout)
    except BaseException:
        os.killpg(p.pid, signal.SIGKILL)
        p.communicate()
        raise
    r = subprocess.CompletedProcess(argv, p.returncode, out, err)
    if check:
        r.check_returncode()
    return r


def git(cwd, *args, check=True, env=None):
    return run([*GIT, "-C", str(cwd), *args], check=check, env=env)


@pytest.fixture
def four_repo(tmp_path, monkeypatch):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    primary = tmp_path / "primary"
    (primary / "scripts").mkdir(parents=True)
    (primary / ".conclave").mkdir()
    (primary / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (primary / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    # The handoff reads the section's pass cap from the real reviewer pin.
    shutil.copy(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    for src, rel in (
        (LANES_PY, "scripts/lanes.py"),
        (REPO / "scripts" / "lane_registry.py", "scripts/lane_registry.py"),
        (BUS_PY, "scripts/lane_bus.py"),
        (REPO / "scripts" / "review_pin.py", "scripts/review_pin.py"),
        (REPO / "scripts" / "staged_dash_check.py", "scripts/staged_dash_check.py"),
        (REPO / "scripts" / "bounded_run.py", "scripts/bounded_run.py"),
        # A pin narrowed to files reads their successors the way the todo tools do.
        (REPO / "scripts" / "todo_fence.py", "scripts/todo_fence.py"),
        (REPO / "scripts" / "todo-graph" / "cache_schema.py", "scripts/todo-graph/cache_schema.py"),
        # review_pin's receipt predicate reads it (the handoff's section-start lookup).
        (REPO / "scripts" / "overnight" / "review_result.py", "scripts/overnight/review_result.py"),
        # review_pin reads the never-narrow path list (DEEP_PATHS) from it.
        (REPO / "scripts" / "overnight" / "verify_tier.py", "scripts/overnight/verify_tier.py"),
    ):
        (primary / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(src, primary / rel)
    (primary / "scripts" / "lint.sh").write_text("#!/bin/sh\nexit 0\n")
    (primary / "scripts" / "lint.sh").chmod(0o755)
    for d in (
        "src/kernel",
        "user",
        "docs/design",
        "todo/02-kernel-core",
        "todo/08-graphics-ui",
        "todo/11-apps",
    ):
        (primary / d).mkdir(parents=True, exist_ok=True)
    (primary / "src" / "kernel" / "k.c").write_text("int k(void) { return 0; }\n")
    (primary / "user" / "u.c").write_text("int u(void) { return 0; }\n")
    (primary / "docs" / "other.md").write_text("# Other\n")
    (primary / "todo" / "imports.json").write_text("{}\n")
    (primary / "docs" / "design" / "brand-requests.json").write_text("{}\n")
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("## 1. Sched\n- [ ] work `src/kernel/k.c`\n")
    (primary / "todo" / "11-apps" / "TODO-02-app.md").write_text("## 1. App\n- [ ] work `user/u.c`\n")
    (primary / "todo" / "08-graphics-ui" / "TODO-03-ui.md").write_text("## 1. UI\n- [ ] work `docs/other.md`\n")
    (primary / "COUNT.md").write_text("0\n")
    (primary / "README.md").write_text("# README\n")
    git(tmp_path, "init", "-q", "-b", "main", str(primary))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "seed")
    hooks = primary / ".githooks"
    (hooks / "lib").mkdir(parents=True)
    for name in ("pre-commit", "prepare-commit-msg", "commit-msg", "pre-applypatch", "pre-push"):
        shutil.copy(REPO / ".githooks" / name, hooks / name)
        (hooks / name).chmod(0o755)
    for lib in (REPO / ".githooks" / "lib").iterdir():
        shutil.copy(lib, hooks / "lib" / lib.name)
    for n in (1, 2, 3):
        git(primary, "worktree", "add", "-q", "-b", f"lane/lane-{n}", str(tmp_path / f"impossible-os-lane-{n}"), "main")
    return {
        "tmp": tmp_path,
        "primary": primary,
        "lane-1": tmp_path / "impossible-os-lane-1",
        "lane-2": tmp_path / "impossible-os-lane-2",
        "lane-3": tmp_path / "impossible-os-lane-3",
        "hooks": hooks,
        "state": state,
    }


def assert_landing_refused(r) -> None:
    """integrate-done refused the landing: the byte-exact check found the worker change lost, or could
    not re-merge it to confirm it (four-lane workflow)."""
    assert r.returncode == 2 and ("do not survive" in r.stderr or "cannot be re-merged" in r.stderr), r.stderr


def emit_done(bridge) -> None:
    """What the bridge CLI does once its output was written: acknowledge what that output delivered."""
    for ack in bridge._AFTER_EMIT:
        ack()
    bridge._AFTER_EMIT.clear()


def bus_cmd(primary: Path, *args: str, check: bool = True):
    r = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary), *args],
            cwd=primary, env=os.environ.copy(), check=False)
    if check and r.returncode != 0:
        raise AssertionError(f"lane_bus {args} failed ({r.returncode}): {r.stdout} {r.stderr}")
    return r


def hooked_commit(hooks: Path, tree: Path, rel: str, content: str):
    p = tree / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content)
    git(tree, "add", "--", rel)
    git(tree, "config", "core.hooksPath", str(hooks))
    return git(tree, "commit", "-qm", "test commit", check=False, env=os.environ.copy())


CLEAN_WORKTREE = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"


def _launch_index_name(tree: Path, head_sha: str) -> str:
    """What codex-dispatch.sh records as a round's index_tree for a clean index at head_sha
    (review_candidate.launch: "staged-" + sha256 of `git ls-files -s -z`), read from a real index."""
    with tempfile.TemporaryDirectory() as d:
        env = {**os.environ, "GIT_INDEX_FILE": str(Path(d) / "index")}
        subprocess.run(["git", "-C", str(tree), "read-tree", head_sha], env=env, check=True, timeout=30)
        listing = subprocess.run(["git", "-C", str(tree), "ls-files", "-s", "-z"], env=env, check=True,
                                 capture_output=True, timeout=30).stdout
    return "staged-" + hashlib.sha256(listing).hexdigest()


def write_astra_receipts(
    tree: Path,
    todo_file: str,
    section: int,
    base_sha: str,
    head_sha: str,
    *,
    prefix: str = "r",
    highest: str = "none",
    plan_highest: str | None = None,
    rc: int = 0,
    pass_checked: bool = True,
    worktree_sha256: str = CLEAN_WORKTREE,
    index_tree: str | None = None,
    route: str = "codex-dispatch.sh",
    done_file: bool = True,
    done_rc: str = "0",
    write_log: bool = True,
    absolute_logs: bool = False,
    chain: tuple[str, ...] | None = None,
) -> str:
    reviews_dir = tree / ".claude" / "overnight" / "reviews"
    reviews_dir.mkdir(parents=True, exist_ok=True)
    manifest = reviews_dir / "manifest.jsonl"
    plan_id = f"{prefix}-plan-{section}"
    round_id = f"{prefix}-round-{head_sha[:8]}"
    resolved_tree = index_tree if index_tree is not None else _launch_index_name(tree, head_sha)
    prompt_sha = "a" * 64
    plan_log = reviews_dir / f"{plan_id}.log"
    round_log = reviews_dir / f"{round_id}.log"
    if write_log:
        plan_level = highest if plan_highest is None else plan_highest
        for lp, level in ((plan_log, plan_level), (round_log, highest)):
            lp.write_text(f"# Codex Adversarial Review\n- HIGHEST: {level}\nTurn completed (rc={rc})\n", encoding="utf-8")
            if done_file:
                Path(str(lp) + ".done").write_text(f"{done_rc}\n", encoding="utf-8")
    rows = [
        {
            "jobId": plan_id,
            "kind": "plan",
            "todo": todo_file,
            "section": section,
            "base": base_sha,
            "head": base_sha,
            "worktree_sha256": CLEAN_WORKTREE,
            "route": route,
            "done_file": done_file,
            "prompt_sha256": prompt_sha,
            "logFile": str(plan_log if absolute_logs else plan_log.relative_to(tree)),
            "rc": rc,
            "pass_checked": pass_checked,
            "highest": highest if plan_highest is None else plan_highest,
        },
        {
            "jobId": round_id,
            "kind": "round",
            "todo": todo_file,
            "section": section,
            "base": base_sha,
            "head": head_sha,
            "worktree_sha256": worktree_sha256,
            "index_tree": resolved_tree,
            "route": route,
            "done_file": done_file,
            "prompt_sha256": prompt_sha,
            "logFile": str(round_log if absolute_logs else round_log.relative_to(tree)),
            "rc": rc,
            "pass_checked": pass_checked,
            "highest": highest,
        },
    ]
    # The handoff needs the whole chain after the round (section 18 of the lanes-and-integration TODO): a
    # performance and a completion pass on the same head, written like the round so a test that breaks the
    # round's receipt breaks the chain the same way.
    for kind in ("performance", "completion"):
        if chain is not None and kind not in chain:
            continue
        rid = f"{prefix}-{kind}-{head_sha[:8]}"
        lp = reviews_dir / f"{rid}.log"
        if write_log:
            lp.write_text(f"# Codex Adversarial Review\n- HIGHEST: {highest}\nTurn completed (rc={rc})\n", encoding="utf-8")
            if done_file:
                Path(str(lp) + ".done").write_text(f"{done_rc}\n", encoding="utf-8")
        rows.append({**rows[1], "jobId": rid, "kind": kind,
                     "logFile": str(lp if absolute_logs else lp.relative_to(tree))})
    with manifest.open("a", encoding="utf-8") as fh:
        for row in rows:
            fh.write(json.dumps(row) + "\n")
    return f"{plan_id},{round_id}"


def test_repo_lanes_toml_validates_claude_main_and_three_agy_workers():
    lane_map = lanes.working_map(REPO)
    temporary = {n for n in lane_map["lanes"] if n in lanes.TEMP_LANES}
    # The temporary focus-plan lanes come and go (lane.sh retire removes them), so any subset is shipped.
    assert set(lane_map["lanes"]) - temporary == {"main", *(f"lane-{n}" for n in range(1, 9))}
    for name in temporary:
        cfg = lane_map["lanes"][name]
        assert cfg["temporary"] is True and cfg["role"] == "worker" and cfg["branch"] == f"lane/{name}"
        # Lanes 11 to 13 write with Gemini 4 Neon; lane 14 with Codex on Astra (Q141). Both at medium effort.
        want = {"agy": "gemini-4-neon-medium", "codex": "gpt-6.3-astra"}[cfg.get("engine", "agy")]
        assert cfg["model"] == want and cfg["effort"] == "medium", (name, cfg)
        assert any(r.startswith("phase ") for r in cfg["pin"]) and "affinity" not in cfg
    assert lane_map["helpers"] == {"max_queue": 3, "min_free_gib": 3}
    for n in range(4, 9):                           # the optional helper lanes (operator 2026-12-02)
        cfg = lane_map["lanes"][f"lane-{n}"]
        assert cfg["helper"] is True and cfg["pile"] and cfg["role"] == "worker"
        if n == 5:
            assert cfg["models"] == {"agy": "gemini-4-neon-medium", "codex": "gpt-6.3-astra"}
            assert cfg["model"] == cfg["models"][cfg["engine"]] and cfg["effort"] == "medium"
        else:
            assert cfg["model"] == "gemini-4-neon-medium" and cfg["effort"] == "medium"
    assert lanes.CORE_LANES == ("main", "lane-1", "lane-2", "lane-3")   # `start all` never starts a helper
    assert lane_map["lanes"]["main"]["role"] == "orchestrator"
    assert lane_map["lanes"]["main"]["branch"] == "main"
    assert lane_map["lanes"]["main"]["engine"] == "claude"       # the Claude Orchestrator switch
    for name in ("lane-1", "lane-2", "lane-3"):
        cfg = lane_map["lanes"][name]
        assert cfg["engine"] == "agy"
        assert cfg["model"] == "gemini-4-neon-medium" and cfg["effort"] == "medium"   # as Resolute-SDK's Gemini campaign
        if name != "main":
            assert cfg["role"] == "worker"
            assert cfg["branch"] == f"lane/{name}"
            assert cfg["affinity"]


def test_dynamic_lease_commit_enforcement_through_real_hooks(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]

    # 1. Live worker with no active path lease cannot commit source files.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "idle")
    res_no_lease = hooked_commit(hooks, wt1, "src/kernel/k.c", "int k(void) { return 1; }\n")
    assert res_no_lease.returncode != 0 and "no active path lease" in res_no_lease.stderr
    git(wt1, "reset", "-q", "HEAD", "--", "src/kernel/k.c")
    (wt1 / "src/kernel/k.c").write_text("int k(void) { return 0; }\n")

    # 2. Claim kernel section for lane-1 (affinity) and verify leased commit passes.
    cfile = four_repo["tmp"] / "candidates_hooks.json"
    cfile.write_text(json.dumps([
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"]},
    ]))
    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    r_claim = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), "--paths", "src/kernel/k.c")
    assert json.loads(r_claim.stdout)["claim"]["todo_file"] == "todo/02-kernel-core/TODO-01-sched.md"

    # Main cannot touch lane-1's leased file while worker holds it.
    res_main_clash = hooked_commit(hooks, primary, "src/kernel/k.c", "int k(void) { return 2; }\n")
    assert res_main_clash.returncode != 0 and "belongs to lane lane-1" in res_main_clash.stderr
    git(primary, "reset", "-q", "HEAD", "--", "src/kernel/k.c")
    (primary / "src/kernel/k.c").write_text("int k(void) { return 0; }\n")

    # Main CAN commit unrelated unleased files.
    res_main_ok = hooked_commit(hooks, primary, "docs/other.md", "# Updated on main\n")
    assert res_main_ok.returncode == 0, res_main_ok.stderr

    # Worker cannot commit outside its lease or touch orchestrator-only surfaces.
    res_out = hooked_commit(hooks, wt1, "user/u.c", "int u(void) { return 9; }\n")
    assert res_out.returncode != 0 and "outside lane lane-1's paths" in res_out.stderr
    git(wt1, "reset", "-q", "HEAD", "--", "user/u.c")
    (wt1 / "user/u.c").write_text("int u(void) { return 0; }\n")

    res_orch_only = hooked_commit(hooks, wt1, "todo/imports.json", '{"bad":1}\n')
    assert res_orch_only.returncode != 0 and "exclusively to the orchestrator" in res_orch_only.stderr
    git(wt1, "reset", "-q", "HEAD", "--", "todo/imports.json")
    (wt1 / "todo/imports.json").write_text("{}\n")

    # Worker commits inside its leased path cleanly.
    base_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    res_ok = hooked_commit(hooks, wt1, "src/kernel/k.c", "int k(void) { return 42; }\n")
    assert res_ok.returncode == 0, res_ok.stderr
    head_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()

    # Hand off to Orchestrator, transfer lease via integrate-begin, and land on main.
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, head_sha, prefix="sched")
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", head_sha,
                            "--astra-receipts", rec1, "--summary", "sched").stdout)["handoff"]
    bus_cmd(primary, "integrate-begin", ho["handoff_id"])
    git(primary, "cherry-pick", head_sha)
    assert (primary / "src/kernel/k.c").read_text() == "int k(void) { return 42; }\n"
    bus_cmd(primary, "integrate-done", ho["handoff_id"], "--main-sha", git(primary, "rev-parse", "HEAD").stdout.strip())


def test_lane_bus_affinity_overflow_and_offline_cap(four_repo):
    primary = four_repo["primary"]
    cfile = four_repo["tmp"] / "candidates.json"
    cfile.write_text(json.dumps([
        {"todo_file": "todo/08-graphics-ui/TODO-03-ui.md", "section": 1, "paths": ["docs/other.md"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/u.c"]},
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"]},
    ]))
    # Offline worker (Orchestrator not live): lane-1 claims its affinity section first.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-3", "--pid", str(os.getpid()), "--task", "w3")

    r1 = json.loads(bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile)).stdout)
    assert r1["claim"]["todo_file"] == "todo/02-kernel-core/TODO-01-sched.md"

    # Offline cap: commit leased edit, hand off while Orchestrator is offline, then second claim -> exit 3.
    wt1 = four_repo["lane-1"]
    base_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 7; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "offline slice")
    head_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_off = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, head_sha, prefix="off")
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", head_sha,
                            "--astra-receipts", rec_off, "--summary", "ready slice").stdout)["handoff"]
    r_cap = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), check=False)
    assert r_cap.returncode == 3
    assert json.loads(r_cap.stdout)["status"] == "waiting-for-orchestrator"

    # Affinity for lane-2 and lane-3 stays disjoint.
    r2 = json.loads(bus_cmd(primary, "claim-next", "lane-2", "--candidates-json", str(cfile)).stdout)
    assert r2["claim"]["todo_file"] == "todo/11-apps/TODO-02-app.md"
    r3 = json.loads(bus_cmd(primary, "claim-next", "lane-3", "--candidates-json", str(cfile)).stdout)
    assert r3["claim"]["todo_file"] == "todo/08-graphics-ui/TODO-03-ui.md"

    # Bring Orchestrator online, cherry-pick and land lane-1, poll ack, reset onto main_sha, confirm same-TODO overlap is refused, then overflow.
    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    claim_key = f"todo/02-kernel-core/TODO-01-sched.md {SEC_SIGN}1"
    hid = ho["handoff_id"] or json.loads(bus_cmd(primary, "status", "--json").stdout)["claims"][claim_key]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "cherry-pick", head_sha)
    main_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-done", hid, "--main-sha", main_sha)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    git(wt1, "reset", "-q", "--hard", main_sha)
    cfile.write_text(json.dumps([
        {"todo_file": "todo/08-graphics-ui/TODO-03-ui.md", "section": 2, "paths": ["docs/extra.md"]},
    ]))
    (primary / "docs" / "extra.md").write_text("# Extra\n")
    r_same_todo = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), check=False)
    assert r_same_todo.returncode == 1
    assert json.loads(r_same_todo.stdout)["status"] == "no-disjoint-candidate"

    (primary / "todo" / "08-graphics-ui" / "TODO-04-extra.md").write_text("## 1. Extra UI\n- [ ] work `docs/extra.md`\n")
    cfile.write_text(json.dumps([
        {"todo_file": "todo/08-graphics-ui/TODO-04-extra.md", "section": 1, "paths": ["docs/extra.md"]},
    ]))
    r_overflow = json.loads(bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile)).stdout)
    assert r_overflow["claim"]["todo_file"] == "todo/08-graphics-ui/TODO-04-extra.md"
    assert r_overflow["claim"]["section"] == 1


def test_lane_bus_expand_lease_reject_and_ecosystem_roundtrip(four_repo):
    primary = four_repo["primary"]
    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")

    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    bus_cmd(primary, "assign", "lane-2", "--todo", "todo/11-apps/TODO-02-app.md", "--section", "1", "--paths", "user/u.c")

    # Expanding onto disjoint path succeeds; onto lane-2 or orchestrator-only path fails.
    r_exp = json.loads(bus_cmd(primary, "expand-lease", "lane-1", "--paths", "src/kernel/extra.c").stdout)
    assert "src/kernel/extra.c" in r_exp["leased_paths"]
    assert bus_cmd(primary, "expand-lease", "lane-1", "--paths", "user/u.c", check=False).returncode == 2
    assert bus_cmd(primary, "expand-lease", "lane-1", "--paths", "todo/imports.json", check=False).returncode == 2

    # Handoff carrying an ecosystem request for Impossible SDK.
    wt1 = four_repo["lane-1"]
    base_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 11; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "kernel eco change")
    head_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    eco_req = json.dumps({"target": "sdk", "kind": "propose", "summary": "Add button metric"})
    rec_eco = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, head_sha, prefix="eco")
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", head_sha,
                            "--astra-receipts", rec_eco, "--summary", "done", "--ecosystem-request", eco_req).stdout)["handoff"]
    eco = json.loads(bus_cmd(primary, "ecosystem-list", "--json").stdout)
    assert len(eco["open"]) == 1 and eco["open"][0]["target"] == "sdk"

    # Orchestrator rejects back to worker with artifact & reason, restoring lease.
    bus_cmd(primary, "integrate-begin", ho["handoff_id"])
    bus_cmd(primary, "integrate-reject", ho["handoff_id"], "--stage", "test", "--reason", "unit failed")
    poll_w1 = json.loads(bus_cmd(primary, "poll", "lane-1", "--ack", "--json").stdout)
    assert any(m["kind"] == "fix_request" for m in poll_w1["messages"])
    assert lanes.dynamic_leases(lanes.working_map(primary)).get("lane-1")

    bus_cmd(primary, "ecosystem-resolve", eco["open"][0]["id"], "--resolution", "synced SDK import")
    assert json.loads(bus_cmd(primary, "ecosystem-list", "--json").stdout)["open"] == []


def test_a_rejection_straight_from_ready_records_the_main_it_was_decided_on(four_repo):
    """The shadow-cycle plan pass 3: a rejection from `ready` never ran integrate-begin, so it had no base for
    the integrator's shadow record to compare with; it records reject_main_sha, a rejection after begin does not."""
    primary = four_repo["primary"]
    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
            "--paths", "src/kernel/k.c")
    wt1 = four_repo["lane-1"]
    base_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 12; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "kernel change")
    head_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, head_sha, prefix="rdy")
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", head_sha,
                            "--astra-receipts", rec, "--summary", "done").stdout)["handoff"]
    bus_cmd(primary, "integrate-reject", ho["handoff_id"], "--stage", "triage", "--reason", "wrong approach")
    main_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    handoffs = json.loads((lanes.bus_dir() / "handoffs.json").read_text())["handoffs"]
    assert handoffs[ho["handoff_id"]]["reject_main_sha"] == main_tip
    assert not handoffs[ho["handoff_id"]].get("pre_integration_main_sha")


def test_pre_push_blocks_worker_role(four_repo):
    primary = four_repo["primary"]
    env = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"}
    res = run(
        ["bash", str(primary / ".githooks" / "pre-push"), "origin", "https://example.invalid/repo.git"],
        cwd=primary,
        input_text="refs/heads/lane/lane-1 0000000000000000000000000000000000000000 refs/heads/lane/lane-1 0000000000000000000000000000000000000000\n",
        env=env,
        check=False,
    )
    assert res.returncode == 1 and "worker lanes never push to origin" in res.stderr


def test_agy_hook_bridge_direct_bus_vs_heliograph(tmp_path, monkeypatch):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "repo"
    (repo / ".claude" / "hooks").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    (repo / "scripts").mkdir()
    shutil.copy(LANES_PY, repo / "scripts" / "lanes.py")
    shutil.copy(BUS_PY, repo / "scripts" / "lane_bus.py")
    _copy_bus_readers(repo)
    shutil.copy(BRIDGE_PY, repo / "scripts" / "agy-hook-bridge.py")
    for stub in ("session_brief_inject.py", "session_start.py", "overnight_guard.py", "user_prompt_doctrine.py", "interactive_offload_router.py"):
        (repo / ".claude" / "hooks" / stub).write_text("import sys; sys.exit(0)\n")
    (repo / ".claude" / "hooks" / "heliograph_inbox.py").write_text('print("HELIO_MSG_SENTINEL")\n')
    (repo / "src" / "kernel").mkdir(parents=True)
    (repo / "src" / "kernel" / "k.c").write_text("int k(void) { return 0; }\n")
    (repo / "todo" / "02-kernel-core").mkdir(parents=True)
    (repo / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("## 1. Sched\n")
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")
    git(repo, "worktree", "add", "-q", "-b", "lane/lane-1", str(tmp_path / "impossible-os-lane-1"), "main")

    # Enqueue a direct bus assignment for lane-1 and a handoff for main.
    run([sys.executable, str(repo / "scripts" / "lane_bus.py"), "--repo-root", str(repo),
         "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1"], cwd=repo, check=True)
    run([sys.executable, str(repo / "scripts" / "lane_bus.py"), "--repo-root", str(repo),
         "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
         "--paths", "src/kernel/k.c"], cwd=repo, check=True)

    payload = json.dumps({"conversationId": "abcd1234-test", "invocationNum": 0, "lastUserInput": "continue", "cwd": str(repo)})
    worker_env = {**os.environ, "IMPOSSIBLE_OS_LANE": "lane-1", "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_PRIMARY_ROOT": str(repo)}
    out_w = json.loads(run([sys.executable, str(repo / "scripts" / "agy-hook-bridge.py"), "session-start"],
                           cwd=repo, input_text=payload, env=worker_env, check=True).stdout)
    joined_w = "\n".join(s["systemMessage"]["systemMessage"] for s in out_w.get("injectSteps", []))
    assert "[lane-bus] lane-1" in joined_w
    assert "HELIO_MSG_SENTINEL" not in joined_w

    orch_env = {**os.environ, "IMPOSSIBLE_OS_LANE": "main", "IMPOSSIBLE_OS_LANE_ROLE": "orchestrator", "IMPOSSIBLE_OS_PRIMARY_ROOT": str(repo)}
    out_o = json.loads(run([sys.executable, str(repo / "scripts" / "agy-hook-bridge.py"), "pre-invocation"],
                           cwd=repo, input_text=payload, env=orch_env, check=True).stdout)
    joined_o = "\n".join(s["systemMessage"]["systemMessage"] for s in out_o.get("injectSteps", []))
    assert "HELIO_MSG_SENTINEL" in joined_o


def test_campaign_icon_lane_badges_render_distinct_icos(tmp_path):
    base = tmp_path / "base.png"
    rgba = bytearray([30, 80, 140, 255] * (64 * 64))
    base.write_bytes(icon_mod.write_png(64, 64, rgba))
    blobs = {}
    for lane in ("orchestrator", "lane-1", "lane-2", "lane-3"):
        out = tmp_path / f"{lane}.ico"
        r = run([sys.executable, str(ICON_PY), "lane-badge", str(base), lane, str(out)], check=True)
        assert r.returncode == 0
        raw = out.read_bytes()
        assert raw[:4] == b"\x00\x00\x01\x00"
        blobs[lane] = raw
    claude = tmp_path / "orchestrator-claude.ico"       # main on the claude engine: the Claude spark, not Gemini
    run([sys.executable, str(ICON_PY), "lane-badge", str(base), "orchestrator", str(claude), "claude"], check=True)
    blobs["orchestrator-claude"] = claude.read_bytes()
    codex = tmp_path / "lane-5-codex.ico"               # lane-5 on the codex engine: distinct badge
    run([sys.executable, str(ICON_PY), "lane-badge", str(base), "lane-5", str(codex), "codex"], check=True)
    blobs["lane-5-codex"] = codex.read_bytes()
    assert len(set(blobs.values())) == 6
    bad = run([sys.executable, str(ICON_PY), "lane-badge", str(base), "lane-1", str(tmp_path / "x.ico"), "bogus"])
    assert bad.returncode == 2


def test_orchestrator_shortcut_follows_main_engine(tmp_path):
    """The orchestrator shortcut is named and badged for main's engine: since 2026-11-30 main is the Claude
    runner, and a shortcut still saying "Gemini campaign" was read as a separate orchestrator for the helpers."""
    def ask(toml: str) -> list[str]:
        root = tmp_path / toml.split('"')[1]
        (root / "scripts").mkdir(parents=True)
        (root / ".conclave").mkdir()
        (root / ".conclave" / "lanes.toml").write_text(toml)
        (root / "scripts" / "lane-desktop.sh").write_text((REPO / "scripts" / "lane-desktop.sh").read_text())
        out = run(["bash", "-c", "source scripts/lane-desktop.sh && shortcut_name_for orchestrator && echo"
                   " && icon_name_for orchestrator && echo && icon_name_for lane-1"], cwd=root, check=True).stdout
        return out.splitlines()
    assert ask('[lane.main]\nengine = "claude"\n') == ["Impossible OS Orchestrator (Claude)",
                                                       "impossible-os-orchestrator-claude.ico",
                                                       "impossible-os-gemini-lane-1.ico"]
    assert ask('[lane.main]\nengine = "agy"\n')[:2] == ["Impossible OS Orchestrator (Gemini)",
                                                        "impossible-os-orchestrator-agy.ico"]


def test_shortcut_icon_path_changes_with_its_content(tmp_path):
    """Windows caches a shortcut's icon by path: an icon rewritten in place kept its old image on the desktop
    (2026-12-02, lanes 1 to 3 after the digit change). The shortcut points at a content-named copy, so a new
    icon is a new path, and the stem's older copies are removed."""
    root = tmp_path / "repo"
    (root / "scripts").mkdir(parents=True)
    (root / "scripts" / "lane-desktop.sh").write_text((REPO / "scripts" / "lane-desktop.sh").read_text())
    icons = tmp_path / "icons"
    icons.mkdir()
    (icons / "impossible-os-gemini-lane-1.ico").write_bytes(b"old digits")
    (icons / "impossible-os-gemini-lane-10.ico").write_bytes(b"another stem")

    def stamp() -> str:
        return run(["bash", "-c", f"source scripts/lane-desktop.sh && stamped_icon '{icons}' impossible-os-gemini-lane-1.ico"],
                   cwd=root, check=True).stdout

    first = stamp()
    assert first.startswith("impossible-os-gemini-lane-1-") and len(first) == len("impossible-os-gemini-lane-1-12345678.ico")
    assert (icons / first).read_bytes() == b"old digits"
    assert stamp() == first                                   # same content, same path
    (icons / "impossible-os-gemini-lane-1.ico").write_bytes(b"new digits")
    second = stamp()
    assert second != first and (icons / second).read_bytes() == b"new digits"
    assert not (icons / first).exists()                       # the stale copy goes
    assert (icons / "impossible-os-gemini-lane-10.ico").exists()


def test_lane_sh_guards_and_worktree_setup(tmp_path, monkeypatch):
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "state"))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    _copy_bus_readers(repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/overnight/run-common.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")

    r_effort = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1", "--effort", "high"], cwd=repo, check=False)
    assert r_effort.returncode == 2 and "rejects --effort" in r_effort.stderr

    r_self_stop = run(["bash", str(repo / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=repo,
                      env={**os.environ, "OVERNIGHT_SEQUENCER_RUN": "1"}, check=False)
    assert r_self_stop.returncode == 1 and "cannot stop lanes" in r_self_stop.stderr

    run(["bash", str(repo / "scripts" / "lane.sh"), "setup-worktrees"], cwd=repo, check=True)
    for n in (1, 2, 3):
        wt = tmp_path / f"impossible-os-lane-{n}"
        assert (wt / ".git").exists()
        assert git(wt, "symbolic-ref", "--short", "HEAD").stdout.strip() == f"lane/lane-{n}"
    # Idempotent re-run succeeds cleanly.
    run(["bash", str(repo / "scripts" / "lane.sh"), "setup-worktrees"], cwd=repo, check=True)


def test_lane_heartbeat_refreshes_and_clears(tmp_path, monkeypatch, fake_tmux):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".agents").mkdir()
    shutil.copy(REPO / ".agents" / "hooks.json", repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", repo / ".agents" / "skills.json")
    (repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True)
    (repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    _copy_bus_readers(repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    (repo / "src" / "kernel").mkdir(parents=True)
    (repo / "src" / "kernel" / "k.c").write_text("int k(void) { return 0; }\n")
    (repo / "todo" / "02-kernel-core").mkdir(parents=True)
    (repo / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("## 1. Sched\n")
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")
    env = {**os.environ, **fake_tmux.env}
    bus = [sys.executable, str(repo / "scripts" / "lane_bus.py"), "--repo-root", str(repo)]
    tick = ["bash", str(repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "lane-1", "--once"]

    run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=True)
    run([*bus, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
         "--paths", "src/kernel/k.c"], cwd=repo, env=env, check=True)
    run(tick, cwd=repo, env=env, check=True)
    rec = json.loads((state / "impossible-os" / "lanes" / "lane-1.json").read_text())
    assert "src/kernel/k.c" in rec["leased_paths"]

    # If stale lease was reaped from claims.json, beat clears orphan leased_paths instead of resurrecting.
    run([*bus, "release", "lane-1", "--force"], cwd=repo, env=env, check=True)
    run(tick, cwd=repo, env=env, check=True)
    rec2 = json.loads((state / "impossible-os" / "lanes" / "lane-1.json").read_text())
    assert rec2["leased_paths"] == []

    # Disarmed: the heartbeat ends (rc 10) and leaves ownership alone; only lane.sh stop clears it, after
    # it has confirmed the writer is gone (a tick between disarm and that check must not clear it first).
    set_life(state, "lane-1", armed=False)
    r = run([sys.executable, str(repo / "scripts" / "lanes.py"), "lane", "tick", "lane-1"], cwd=repo, env=env, check=False)
    assert r.returncode == 10, r.stderr
    assert (state / "impossible-os" / "lanes" / "lane-1.json").exists()
    run(["bash", str(repo / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=repo, env=env, check=True)
    assert not life_of(state, "lane-1").get("writer")

def test_lane_sh_resolves_unified_orchestrator_model_without_effort(tmp_path, monkeypatch, fake_tmux):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".agents").mkdir()
    shutil.copy(REPO / ".agents" / "hooks.json", repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", repo / ".agents" / "skills.json")
    (repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True)
    (repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    _copy_bus_readers(repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")
    settings_file = tmp_path / "settings.json"
    env = {**os.environ, **fake_tmux.env, "AGY_SETTINGS_PATH": str(settings_file)}

    def launch_args(lane: str) -> str:
        return "\n".join(ln for ln in fake_tmux.calls().splitlines()
                         if ln.startswith("new-session") and f" lane exec {lane} " in ln)

    # 1. Settings with unified orchestrator.planner=Neon (even if standalone model differs) selects gemini-pro-orchestrator-neon.
    settings_file.write_text(json.dumps({
        "model": "Gemini 4 Hydrogen (High)",
        "orchestrator": {"planner": "Gemini 4 Neon (High)", "executor": "Gemini 4 Hydrogen (High)"},
    }))
    r1 = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=repo, env=env, check=True)
    assert "agy/gemini-pro-orchestrator-neon" in r1.stdout
    calls1 = launch_args("main")
    assert "--model=gemini-pro-orchestrator-neon" in calls1 and "--effort" not in calls1

    # 2. Settings with Carbon orchestrator planner resolves gemini-pro-orchestrator.
    fake_tmux.clear()
    settings_file.write_text(json.dumps({
        "model": "Orchestrator (Carbon)",
        "orchestrator": {"planner": "Gemini 4 Carbon (High)", "executor": "Gemini 4 Hydrogen (High)"},
    }))
    r2 = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=True)
    assert "agy/gemini-pro-orchestrator)" in r2.stdout
    calls2 = launch_args("lane-1")
    assert "--model=gemini-pro-orchestrator " in calls2 + " " and "--effort" not in calls2

    # 3. Missing settings file falls back cleanly to lanes.toml (gemini-pro-orchestrator-neon).
    fake_tmux.clear()
    settings_file.unlink()
    r3 = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-2"], cwd=repo, env=env, check=True)
    assert "agy/gemini-pro-orchestrator-neon" in r3.stdout
    calls3 = launch_args("lane-2")
    assert "--model=gemini-pro-orchestrator-neon" in calls3 and "--effort" not in calls3

    # 4. A plain model in the map launches as named with the map's effort; an orchestrator planner in the
    #    settings does not replace it (operator 2026-11-30: workers run Neon at medium, like Resolute-SDK).
    fake_tmux.clear()
    settings_file.write_text(json.dumps({"orchestrator": {"planner": "Gemini 4 Neon (High)", "executor": "x"}}))
    toml = repo / ".conclave" / "lanes.toml"
    text = toml.read_text()
    a = text.index("[lane.lane-3]")
    toml.write_text(text[:a] + text[a:].replace('model = "gemini-pro-orchestrator-neon"',
                                                'model = "gemini-4-neon-medium"\neffort = "medium"', 1))
    run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-3"], cwd=repo, env=env, check=True)
    calls4 = launch_args("lane-3")
    assert "--model=gemini-4-neon-medium" in calls4 and "--effort=medium" in calls4, calls4
    run(["bash", str(repo / "scripts" / "lane.sh"), "stop", "all"], cwd=repo, env=env, check=True)

def test_handoff_validation_superseded_and_directory_orchestrator_guards(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]

    # Directory prefix covering an orchestrator-only file must be refused by both beat and assign/claim.
    with pytest.raises(lanes.LaneError):
        lanes.beat("lane-1", os.getpid(), "bad", leased_paths=["docs/design/"], status="working", role="worker")
    with pytest.raises(lanes.LaneError):
        lanes.beat("lane-1", os.getpid(), "bad", leased_paths=["todo/"], status="working", role="worker")
    r_bad_dir = bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                        "--section", "1", "--paths", "docs/design/", check=False)
    assert r_bad_dir.returncode == 2 and "exclusively to the orchestrator" in r_bad_dir.stderr

    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "1", "--paths", "src/kernel/k.c")

    # Empty base == head is refused.
    base_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    r_empty = bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", base_sha, "--summary", "empty", check=False)
    assert r_empty.returncode == 2 and "empty" in r_empty.stderr

    # Off-lease file edit in commit range is refused by handoff.
    (wt1 / "user" / "u.c").write_text("int u(void) { return 77; }\n")
    git(wt1, "add", "user/u.c")
    git(wt1, "commit", "-qm", "off-lease")
    bad_head = git(wt1, "rev-parse", "HEAD").stdout.strip()
    r_offlease = bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", bad_head, "--summary", "bad", check=False)
    assert r_offlease.returncode == 2 and "outside claim leased_paths" in r_offlease.stderr
    git(wt1, "reset", "-q", "--hard", base_sha)

    # Resubmitted handoff marks older handoff superseded; integrate-begin rejects obsolete ID.
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 101; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "v1")
    h1_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_h1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, h1_sha, prefix="h1")
    h1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", h1_sha,
                            "--astra-receipts", rec_h1, "--summary", "v1").stdout)["handoff"]["handoff_id"]

    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 102; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "v2")
    h2_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_h2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, h2_sha, prefix="h2")
    h2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", h2_sha,
                            "--astra-receipts", rec_h2, "--summary", "v2").stdout)["handoff"]["handoff_id"]

    status_after = json.loads(bus_cmd(primary, "status", "--json").stdout)
    assert status_after["handoffs"][h1]["state"] == "superseded"
    r_old = bus_cmd(primary, "integrate-begin", h1, check=False)
    assert r_old.returncode == 2

    # Stopped worker with active ready handoff STILL protects leased paths from main until integrate-begin.
    lanes.clear("lane-1")
    assert lanes.lane_state(lanes.working_map(primary), "lane-1") == lanes.OFF
    r_main_blocked = hooked_commit(hooks, primary, "src/kernel/k.c", "int k(void) { return 999; }\n")
    assert r_main_blocked.returncode != 0 and "belongs to lane lane-1" in r_main_blocked.stderr
    git(primary, "reset", "-q", "HEAD", "--", "src/kernel/k.c")
    (primary / "src/kernel/k.c").write_text("int k(void) { return 0; }\n")

    # After integrate-begin, main owns the claim and CAN cherry-pick and commit cleanly.
    bus_cmd(primary, "integrate-begin", h2)
    git(primary, "cherry-pick", f"{base_sha}..{h2_sha}")
    res_cp = hooked_commit(hooks, primary, "todo/02-kernel-core/TODO-01-sched.md", "## 1. Sched\n- [x] shipped\n")
    assert res_cp.returncode == 0, res_cp.stderr
    bus_cmd(primary, "integrate-done", h2, "--main-sha", git(primary, "rev-parse", "HEAD").stdout.strip())


def test_bus_role_guards_solo_main_claim_and_repo_root_order(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]

    # --repo-root works AFTER the subcommand too.
    r_after = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "status", "--json", "--repo-root", str(primary)],
                  cwd=four_repo["tmp"], check=True)
    assert "orchestrator" in json.loads(r_after.stdout)

    # Worker env / worker worktree cwd cannot run integrate-begin or assign.
    env_w = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"}
    r_w_assign = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "assign", "lane-1",
                      "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c",
                      "--repo-root", str(primary)], cwd=primary, env=env_w, check=False)
    assert r_w_assign.returncode == 2 and "refused" in r_w_assign.stderr

    r_cwd_w = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "assign", "lane-1",
                   "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c",
                   "--repo-root", str(primary)], cwd=wt1, check=False)
    assert r_cwd_w.returncode == 2 and "worker worktree" in r_cwd_w.stderr

    # Orchestrator env cannot impersonate worker handoff.
    env_o = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "orchestrator", "IMPOSSIBLE_OS_LANE": "main"}
    r_o_ho = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "handoff", "lane-1",
                  "--base", "HEAD", "--head", "HEAD", "--summary", "nope", "--repo-root", str(primary)],
                 cwd=primary, env=env_o, check=False)
    assert r_o_ho.returncode == 2 and "refused" in r_o_ho.stderr

    # Main solo reservation blocks workers from claiming overlapping paths.
    bus_cmd(primary, "claim-section", "main", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "1", "--paths", "src/kernel/k.c")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    cfile = four_repo["tmp"] / "solo_cand.json"
    cfile.write_text(json.dumps([{"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"]}]))
    r_overlap = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), check=False)
    assert r_overlap.returncode == 1 and json.loads(r_overlap.stdout)["status"] == "no-disjoint-candidate"


def test_the_reaper_keeps_an_armed_orchestrators_aged_claim(four_repo):
    """main's writer is gone (its bus state OFF) but main is armed in its lifecycle record: its aged
    claim is kept for the recovery; once main is disarmed the same claim is reaped."""
    primary = four_repo["primary"]
    bus_cmd(primary, "claim-section", "main", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "1", "--paths", "src/kernel/k.c")
    bus = four_repo["state"] / "impossible-os" / "lanes" / "bus"
    claims_file = bus / "claims.json"
    data = json.loads(claims_file.read_text())
    for c in data["claims"].values():
        c["updated_at"] = c["claimed_at"] = time.time() - 100000
    claims_file.write_text(json.dumps(data))
    (bus / "main.json").unlink(missing_ok=True)       # the writer is gone
    set_life(four_repo["state"], "main", armed=True)
    bus_cmd(primary, "reap-stale", "--apply")
    assert json.loads(claims_file.read_text())["claims"], "an armed orchestrator's claim was reaped"
    set_life(four_repo["state"], "main", armed=False)
    bus_cmd(primary, "reap-stale", "--apply")
    assert json.loads(claims_file.read_text())["claims"] == {}


def test_the_reaper_releases_a_rejected_claim_it_hands_back_to_a_stopped_worker(four_repo):
    """The orchestrator died between writing a handoff's rejection and handing its claim back: the claim
    still names main. The reaper's repair hands it back to lane-1, and since lane-1 is not running the
    same pass releases it, instead of leaving the section reserved for a worker that is gone."""
    primary = four_repo["primary"]
    bus = four_repo["state"] / "impossible-os" / "lanes" / "bus"
    bus.mkdir(parents=True, exist_ok=True)
    bus_cmd(primary, "status")                        # binds the bus to this repository
    key = "todo/02-kernel-core/TODO-01-sched.md " + SEC_SIGN + "1"
    hid = "h-interrupted"
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {hid: {
        "handoff_id": hid, "state": "rejected", "lane": "lane-1", "leased_paths": ["src/kernel/k.c"],
        "todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1}}}))
    (bus / "claims.json").write_text(json.dumps({"version": 1, "claims": {key: {
        "owner": "main", "state": "integrating", "handoff_id": hid, "leased_paths": ["src/kernel/k.c"],
        "todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1,
        "claimed_at": time.time() - 100000, "updated_at": time.time() - 100000}}}))
    bus_cmd(primary, "reap-stale", "--apply")
    left = json.loads((bus / "claims.json").read_text())["claims"]
    assert left == {}, left


def test_release_stopped_needs_a_recorded_stop_and_touches_only_that_lane(four_repo):
    """release-stopped completes a lane's recorded stop and nothing else: with no recorded stop (here a
    solo main reservation, no lifecycle record) it refuses and the claim stays; with one, it releases
    only that lane's claims, and another lane's interrupted handoff and claim stay byte-identical."""
    primary = four_repo["primary"]
    bus = four_repo["state"] / "impossible-os" / "lanes" / "bus"
    bus_cmd(primary, "claim-section", "main", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "1", "--paths", "src/kernel/k.c")
    before = (bus / "claims.json").read_bytes()
    worker = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"}
    r = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
             "release-stopped", "main"], cwd=four_repo["lane-1"], env=worker, check=False)
    assert r.returncode != 0 and "no recorded stop" in (r.stdout + r.stderr), (r.stdout, r.stderr)
    assert (bus / "claims.json").read_bytes() == before
    # lane-1 holds an interrupted handoff (handoff written, claim not yet moved to ready); lane-2 is stopping.
    claims = json.loads(before)
    k1 = "todo/02-kernel-core/TODO-03-fs.md " + SEC_SIGN + "1"
    claims["claims"][k1] = {"owner": "lane-1", "state": "claimed", "handoff_id": None, "leased_paths": ["user/u.c"],
                            "todo_file": "todo/02-kernel-core/TODO-03-fs.md", "section": 1,
                            "claimed_at": time.time(), "updated_at": time.time()}
    k2 = "todo/08-graphics-ui/TODO-03-ui.md " + SEC_SIGN + "1"
    claims["claims"][k2] = {"owner": "lane-2", "state": "claimed", "handoff_id": None, "leased_paths": ["docs/other.md"],
                            "todo_file": "todo/08-graphics-ui/TODO-03-ui.md", "section": 1,
                            "claimed_at": time.time(), "updated_at": time.time()}
    (bus / "claims.json").write_text(json.dumps(claims))
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {"h1": {
        "handoff_id": "h1", "state": "ready", "lane": "lane-1", "todo_file": "todo/02-kernel-core/TODO-03-fs.md",
        "section": 1, "leased_paths": ["user/u.c"]}}}))
    handoffs_before = (bus / "handoffs.json").read_bytes()
    set_life(four_repo["state"], "lane-2", armed=False, stopping=True, root=str(primary.resolve()))
    r = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
             "release-stopped", "lane-2"], cwd=four_repo["lane-1"], env=worker, check=False)
    assert r.returncode == 0, (r.stdout, r.stderr)
    after = json.loads((bus / "claims.json").read_text())["claims"]
    assert k2 not in after and after[k1] == claims["claims"][k1], after
    assert (bus / "handoffs.json").read_bytes() == handoffs_before


def test_stopping_a_worker_keeps_the_claim_its_own_pending_handoff_reconnects(four_repo):
    """lane-1 died after writing its ready handoff but before moving its claim, and is then stopped:
    release-stopped keeps that claim, and the orchestrator's reaper reconnects it and posts main's
    event once."""
    primary = four_repo["primary"]
    bus = four_repo["state"] / "impossible-os" / "lanes" / "bus"
    bus.mkdir(parents=True, exist_ok=True)
    common = git(primary, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()
    (bus / "repo.json").write_text(json.dumps({"common_dir": str(Path(common).resolve())}))   # bound by a lane start
    key = "todo/02-kernel-core/TODO-01-sched.md " + SEC_SIGN + "1"
    (bus / "claims.json").write_text(json.dumps({"version": 1, "claims": {key: {
        "owner": "lane-1", "state": "claimed", "handoff_id": None, "leased_paths": ["src/kernel/k.c"],
        "todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "base_sha": "a" * 40,
        "claimed_at": time.time(), "updated_at": time.time()}}}))
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {"h-mid": {
        "handoff_id": "h-mid", "state": "ready", "lane": "lane-1", "todo_file": "todo/02-kernel-core/TODO-01-sched.md",
        "section": 1, "branch": "lane/lane-1", "base_sha": "a" * 40, "head_sha": "b" * 40, "summary": "s",
        "leased_paths": ["src/kernel/k.c"], "ready_notified_at": None}}}))
    set_life(four_repo["state"], "lane-1", armed=False, stopping=True, root=str(primary.resolve()))
    r = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
             "release-stopped", "lane-1"], cwd=primary, check=False)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert key in json.loads((bus / "claims.json").read_text())["claims"]
    for _ in range(2):
        bus_cmd(primary, "reap-stale", "--apply")
    claim = json.loads((bus / "claims.json").read_text())["claims"].get(key)
    assert claim and claim["state"] == "ready" and claim["handoff_id"] == "h-mid", claim
    events = [json.loads(ln) for ln in (bus / "messages" / "main.jsonl").read_text().splitlines() if ln.strip()]
    assert len([e for e in events if e.get("event_id") == "handoff:h-mid"]) == 1, events


def test_a_ready_handoff_whose_event_was_lost_is_delivered_once(four_repo):
    """The worker died between writing its ready handoff and posting main's event: the reaper delivers
    the event, once, however often it runs."""
    primary = four_repo["primary"]
    bus = four_repo["state"] / "impossible-os" / "lanes" / "bus"
    bus_cmd(primary, "status")
    bus.mkdir(parents=True, exist_ok=True)
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {"h-lost": {
        "handoff_id": "h-lost", "state": "ready", "lane": "lane-1", "todo_file": "todo/02-kernel-core/TODO-01-sched.md",
        "section": 1, "branch": "lane/lane-1", "base_sha": "a" * 40, "head_sha": "b" * 40, "summary": "s",
        "leased_paths": [], "ready_notified_at": None}}}))
    key = "todo/02-kernel-core/TODO-01-sched.md " + SEC_SIGN + "1"      # the worker's claim, already ready
    (bus / "claims.json").write_text(json.dumps({"version": 1, "claims": {key: {
        "owner": "lane-1", "state": "ready", "handoff_id": "h-lost", "leased_paths": [], "head_sha": "b" * 40,
        "todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1,
        "claimed_at": time.time(), "updated_at": time.time()}}}))
    for _ in range(3):
        bus_cmd(primary, "reap-stale", "--apply")
    inbox = bus / "messages" / "main.jsonl"
    events = [json.loads(ln) for ln in inbox.read_text().splitlines() if ln.strip()] if inbox.exists() else []
    handoff_events = [e for e in events if e.get("event_id") == "handoff:h-lost"]
    assert len(handoff_events) == 1, events
    assert json.loads((bus / "handoffs.json").read_text())["handoffs"]["h-lost"]["ready_notified_at"] is not None


def test_worker_worktree_fallback_hooks_and_orchestrator_session_isolation(four_repo, tmp_path):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]

    # 1. pre-push blocks push from worker worktree even WITHOUT IMPOSSIBLE_OS_LANE_ROLE env set.
    r_push = run(
        ["bash", str(primary / ".githooks" / "pre-push"), "origin", "https://example.invalid/repo.git"],
        cwd=wt1,
        input_text="refs/heads/lane/lane-1 0000000000000000000000000000000000000000 refs/heads/lane/lane-1 0000000000000000000000000000000000000000\n",
        env={k: v for k, v in os.environ.items() if not k.startswith("IMPOSSIBLE_OS_LANE")},
        check=False,
    )
    assert r_push.returncode == 1 and "worker lanes never push to origin" in r_push.stderr

    # 2. agy-hook-bridge: Orchestrator IMPOSSIBLE_OS_LANE_SESSION=1 never overwrites .claude/state/run-session-id.
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    for stub in ("session_brief_inject.py", "session_start.py", "overnight_guard.py", "heliograph_inbox.py",
                 "post_commit_smoketest.py", "post_commit_smoketest_boot.py"):
        (primary / ".claude" / "hooks" / stub).write_text(
            f'import sys\nif "{stub}".startswith("post_commit_smoketest"):\n    raise SystemExit("SMOKETEST_TRIGGERED")\nsys.exit(0)\n'
        )
    (primary / ".claude" / "state").mkdir(parents=True, exist_ok=True)
    legacy_id = primary / ".claude" / "state" / "run-session-id"
    legacy_id.write_text("legacy-claude-sid\n")
    sdir = tmp_path / "orch-sdir"
    sdir.mkdir()
    shutil.copy(BRIDGE_PY, primary / "scripts" / "agy-hook-bridge.py")
    payload = json.dumps({"conversationId": "orch1234-test", "transcriptPath": "/tmp/t.jsonl", "cwd": str(primary)})
    orch_env = {
        **os.environ,
        "OVERNIGHT_SEQUENCER_RUN": "1",
        "IMPOSSIBLE_OS_LANE_SESSION": "1",
        "IMPOSSIBLE_OS_LANE": "main",
        "IMPOSSIBLE_OS_LANE_ROLE": "orchestrator",
        "IMPOSSIBLE_OS_LANE_SESSION_DIR": str(sdir),
        "IMPOSSIBLE_OS_PRIMARY_ROOT": str(primary),
    }
    run([sys.executable, str(primary / "scripts" / "agy-hook-bridge.py"), "session-start"],
        cwd=primary, input_text=payload, env=orch_env, check=True)
    assert legacy_id.read_text() == "legacy-claude-sid\n"
    assert (sdir / "session-id").read_text().strip() == "orch1234-test"

    # 3. Worker worktree path without IMPOSSIBLE_OS_LANE env still suppresses heliograph_inbox & post_commit_smoketest.
    w_payload = json.dumps({
        "conversationId": "work1234-test",
        "invocationNum": 0,
        "lastUserInput": "work",
        "cwd": str(wt1),
        "toolCall": {"id": "c1", "name": "run_command", "args": {"CommandLine": "git commit -m hi"}},
    })
    clean_env = {k: v for k, v in os.environ.items() if not k.startswith("IMPOSSIBLE_OS_LANE")}
    out_w = json.loads(run([sys.executable, str(primary / "scripts" / "agy-hook-bridge.py"), "post-tool-commit"],
                           cwd=wt1, input_text=w_payload, env=clean_env, check=True).stdout)
    assert out_w == {}


def test_lane_sh_unrelated_repo_and_heartbeat_failure_rollback(tmp_path, monkeypatch, fake_tmux):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".agents").mkdir()
    shutil.copy(REPO / ".agents" / "hooks.json", repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", repo / ".agents" / "skills.json")
    (repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True)
    (repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    _copy_bus_readers(repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")

    # Unrelated git repo occupying ../impossible-os-lane-1 must be refused.
    unrelated = tmp_path / "impossible-os-lane-1"
    git(tmp_path, "init", "-q", "-b", "main", str(unrelated))
    (unrelated / "f").write_text("x\n")
    git(unrelated, "add", "f")
    git(unrelated, "commit", "-qm", "other")
    env = {**os.environ, **fake_tmux.env}
    r_unrel = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=False)
    assert r_unrel.returncode == 1 and "unrelated git repository" in r_unrel.stderr

    # Heartbeat new-session fails, while an operator's session holds the lane's base name: the start is
    # rolled back (disarmed, its writer and the session it made gone), and nothing else is touched.
    run(["tmux", "new-session", "-d", "-s", "impossible-os-orchestrator", "--", "sleep", "600"], cwd=repo, env=env, check=True)
    operator_pane = fake_tmux.state()["sessions"]["impossible-os-orchestrator"]["panes"][0]["pid"]
    r_hb_fail = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=repo,
                    env={**env, "FAKE_TMUX_FAIL_NEW": "-heartbeat-"}, check=False)
    assert r_hb_fail.returncode == 1 and "could not start heartbeat" in r_hb_fail.stderr, r_hb_fail.stderr
    life = life_of(state, "main")
    assert not life.get("armed") and not life.get("writer") and not life.get("heartbeat"), life
    calls = fake_tmux.calls()
    assert "kill-pane" not in calls and "kill-window" not in calls, calls
    killed = [ln.split()[-1] for ln in calls.splitlines() if ln.startswith("kill-session")]
    assert killed and all(k.startswith("=impossible-os-orchestrator-2") for k in killed), killed
    assert list(fake_tmux.state()["sessions"]) == ["impossible-os-orchestrator"]
    assert Path(f"/proc/{operator_pane}").exists()

def test_desktop_shortcut_script_command_quoting():
    text = (REPO / "scripts" / "lane-desktop.sh").read_text(encoding="utf-8")
    assert "bash scripts/lane-desktop.sh start %s" in text
    assert "Press Enter to close." in text and "cmd_bash=" not in text
    assert 'pw_wsl="$(find_pwsh)"' in text
    r = run(
        ["bash", "-c", "source scripts/lane-desktop.sh && shortcut_ps_args \"U'bu\" \"/tmp/o'brien/OS\" \"lane-1\""],
        cwd=REPO, check=True,
    )
    assert r.stdout == (
        "-NoLogo -NoProfile -Command \"& 'C:\\WINDOWS\\system32\\wsl.exe' "
        "'-d' 'U''bu' '--cd' '/tmp/o''brien/OS' '--exec' 'bash' '-lc' 'bash scripts/lane-desktop.sh start lane-1'\""
    ), repr(r.stdout)


def test_integrating_blocks_worker_next_claim_and_recovers_interrupted_begin(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]

    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "1", "--paths", "src/kernel/k.c")

    base_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 55; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "slice 1")
    head_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_int = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base_sha, head_sha, prefix="int")
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base_sha, "--head", head_sha,
                             "--astra-receipts", rec_int, "--summary", "s1").stdout)["handoff"]["handoff_id"]

    # Simulate interrupted integrate-begin: handoff is integrating while claim stayed ready/lane-1.
    handoffs_file = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    ho_data = json.loads(handoffs_file.read_text())
    ho_data["handoffs"][hid]["state"] = "integrating"
    handoffs_file.write_text(json.dumps(ho_data))

    # Retrying integrate-begin recovers idempotently and transfers claim to main.
    bus_cmd(primary, "integrate-begin", hid)
    st = json.loads(bus_cmd(primary, "status", "--json").stdout)
    assert st["claims"][f"todo/02-kernel-core/TODO-01-sched.md {SEC_SIGN}1"]["owner"] == "main"

    # While slice 1 is integrating, worker CANNOT claim or be assigned a second slice (prevents reset loss on landed).
    cfile = four_repo["tmp"] / "next_while_integrating.json"
    cfile.write_text(json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/u.c"]}]))
    r_wait = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), check=False)
    assert r_wait.returncode == 3 and json.loads(r_wait.stdout)["integrating_handoff"] == hid
    r_sec_wait = bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/11-apps/TODO-02-app.md",
                         "--section", "1", "--paths", "user/u.c", check=False)
    assert r_sec_wait.returncode == 2 and "currently integrating" in r_sec_wait.stderr
    r_assign = bus_cmd(primary, "assign", "lane-1", "--todo", "todo/11-apps/TODO-02-app.md",
                       "--section", "1", "--paths", "user/u.c", check=False)
    assert r_assign.returncode == 2 and "currently integrating" in r_assign.stderr

    # integrate-done refuses unintegrated main base_sha and unrelated commits on main, succeeds after cherry-pick.
    r_unint = bus_cmd(primary, "integrate-done", hid, "--main-sha", base_sha, check=False)
    assert r_unint.returncode == 2 and "unintegrated" in r_unint.stderr
    (primary / "docs" / "other.md").write_text("# Unrelated main commit\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "unrelated main")
    unrelated_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_false_land = bus_cmd(primary, "integrate-done", hid, "--main-sha", unrelated_sha, check=False)
    assert r_false_land.returncode == 2 and "cannot confirm worker commits" in r_false_land.stderr

    git(primary, "cherry-pick", head_sha)
    main_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-done", hid, "--main-sha", main_sha)

    # Unread landed notification STILL holds claim-next (exit 3) until worker polls & acks landed.
    r_unread = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), check=False)
    assert r_unread.returncode == 3 and "unread 'landed'" in json.loads(r_unread.stdout)["reason"]
    poll_msg = json.loads(bus_cmd(primary, "poll", "lane-1", "--ack", "--json").stdout)
    assert any(m["payload"].get("expected_worker_head") == head_sha for m in poll_msg["messages"])

    # Polling --ack BEFORE resetting still blocks claim-next/claim-section/assign until wt1 contains main_sha!
    r_pre_reset = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), check=False)
    assert r_pre_reset.returncode == 3 and json.loads(r_pre_reset.stdout)["status"] == "waiting-for-worker-reset"
    r_sec_reset = bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/11-apps/TODO-02-app.md",
                          "--section", "1", "--paths", "user/u.c", check=False)
    assert r_sec_reset.returncode == 2 and "not reset" in r_sec_reset.stderr
    r_assign_reset = bus_cmd(primary, "assign", "lane-1", "--todo", "todo/11-apps/TODO-02-app.md",
                             "--section", "1", "--paths", "user/u.c", check=False)
    assert r_assign_reset.returncode == 2 and "not reset" in r_assign_reset.stderr

    git(wt1, "reset", "-q", "--hard", main_sha)
    r_ok = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile))
    ok_obj = json.loads(r_ok.stdout)
    assert ok_obj["status"] == "claimed" and ok_obj["claim"]["base_sha"] == main_sha


def test_handoff_per_commit_base_and_caller_beat_poll_and_unclaimed_record_guards(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]

    # 1. Unclaimed worker record with leased_paths cannot grant commit authority; lanes.py beat rejects --leased-paths.
    lanes.beat("lane-1", os.getpid(), "forged", leased_paths=["src/kernel/k.c"], status="working", role="worker")
    r_forged = hooked_commit(hooks, wt1, "src/kernel/k.c", "int k(void) { return 33; }\n")
    assert r_forged.returncode != 0 and "no active path lease" in r_forged.stderr
    git(wt1, "reset", "-q", "HEAD", "--", "src/kernel/k.c")
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 0; }\n")
    r_cli = run([sys.executable, str(primary / "scripts" / "lanes.py"), "beat", "lane-1",
                 "--pid", str(os.getpid()), "--task", "t", "--leased-paths", "src/kernel/k.c"], cwd=primary, check=False)
    assert r_cli.returncode == 2

    # 2. beat and poll --ack enforce caller identity.
    env_w1 = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"}
    assert run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "beat", "main",
                "--pid", str(os.getpid()), "--repo-root", str(primary)], cwd=wt1, env=env_w1, check=False).returncode == 2
    assert run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "poll", "lane-2", "--ack",
                "--repo-root", str(primary)], cwd=wt1, env=env_w1, check=False).returncode == 2

    # 3. Conflicting IMPOSSIBLE_OS_LANE_ROLE=orchestrator in a worker checkout does not disable pre-push or worker hook bridge.
    r_conflict_push = run(
        ["bash", str(primary / ".githooks" / "pre-push"), "origin", "https://example.invalid/repo.git"],
        cwd=wt1,
        input_text="refs/heads/lane/lane-1 0000000000000000000000000000000000000000 refs/heads/lane/lane-1 0000000000000000000000000000000000000000\n",
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "orchestrator", "IMPOSSIBLE_OS_LANE": "main"},
        check=False,
    )
    assert r_conflict_push.returncode == 1 and "conflicting identity" in r_conflict_push.stderr

    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    for stub in ("post_commit_smoketest.py", "post_commit_smoketest_boot.py"):
        (primary / ".claude" / "hooks" / stub).write_text('raise SystemExit("SMOKETEST_TRIGGERED")\n')
    shutil.copy(BRIDGE_PY, primary / "scripts" / "agy-hook-bridge.py")
    out_conflict = json.loads(run(
        [sys.executable, str(primary / "scripts" / "agy-hook-bridge.py"), "post-tool-commit"],
        cwd=wt1,
        input_text=json.dumps({
            "conversationId": "w1conf12-test",
            "cwd": str(wt1),
            "toolCall": {"id": "c1", "name": "run_command", "args": {"CommandLine": "git commit -m ok"}},
        }),
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "orchestrator", "IMPOSSIBLE_OS_LANE": "main"},
        check=True,
    ).stdout)
    assert out_conflict == {}

    # 4. Handoff rejects altered --base and reverted off-lease intermediate commits.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "1", "--paths", "src/kernel/k.c")
    recorded_base = git(wt1, "rev-parse", "HEAD").stdout.strip()
    # Simulate pre-hook/unhooked intermediate commits touching and reverting an off-lease file.
    (wt1 / "user" / "u.c").write_text("int u(void) { return 99; }\n")
    git(wt1, "add", "user/u.c")
    git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "touch off-lease")
    (wt1 / "user" / "u.c").write_text("int u(void) { return 0; }\n")
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 88; }\n")
    git(wt1, "add", "user/u.c", "src/kernel/k.c")
    git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "revert off-lease and edit leased")
    second_commit = git(wt1, "rev-parse", "HEAD").stdout.strip()
    # Altered --base skipping first commit must fail.
    mid_base = git(wt1, "rev-parse", "HEAD~1").stdout.strip()
    r_bad_base = bus_cmd(primary, "handoff", "lane-1", "--base", mid_base, "--head", second_commit, "--summary", "skip", check=False)
    assert r_bad_base.returncode == 2 and "recorded claim base" in r_bad_base.stderr
    # Exact base still fails because commit 1 in the range touched user/u.c even though diff(base..head) only shows k.c.
    r_reverted_off = bus_cmd(primary, "handoff", "lane-1", "--base", recorded_base, "--head", second_commit, "--summary", "hidden", check=False)
    assert r_reverted_off.returncode == 2 and "outside claim leased_paths" in r_reverted_off.stderr


def test_lane_sh_validates_target_worker_agents_dir(tmp_path, monkeypatch):
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "state"))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".agents").mkdir()
    shutil.copy(REPO / ".agents" / "hooks.json", repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", repo / ".agents" / "skills.json")
    (repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True)
    (repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    _copy_bus_readers(repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")

    run(["bash", str(repo / "scripts" / "lane.sh"), "setup-worktrees"], cwd=repo, check=True)
    wt1 = tmp_path / "impossible-os-lane-1"
    (wt1 / ".agents" / "hooks.json").write_text("{}\n")
    bindir = tmp_path / "bin"
    bindir.mkdir()
    (bindir / "agy").write_text("#!/bin/sh\nexit 0\n")
    (bindir / "agy").chmod(0o755)
    # No tmux server, said the way tmux says it: only that reads as "no runner" at admission.
    (bindir / "tmux").write_text('#!/bin/sh\necho "no server running on /tmp/tmux-test/default" >&2\nexit 1\n')
    (bindir / "tmux").chmod(0o755)
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"}
    r_missing = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=False)
    assert r_missing.returncode == 1 and "impossible-os-lane-1/.agents/hooks.json" in r_missing.stderr


def test_worker_env_cannot_commit_primary_clear_other_or_bypass_infer_imports(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]

    # 1. Worker env targeting primary checkout must be blocked at pre-commit.
    (primary / "docs" / "other.md").write_text("# worker spoof\n")
    git(primary, "add", "docs/other.md")
    git(primary, "config", "core.hooksPath", str(hooks))
    r_spoof = git(
        primary, "commit", "-qm", "spoof", check=False,
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
    )
    assert r_spoof.returncode != 0 and "cannot commit directly to the main checkout" in r_spoof.stderr
    git(primary, "reset", "-q", "HEAD", "--", "docs/other.md")
    (primary / "docs" / "other.md").write_text("# Other\n")

    # 2. Worker env/worktree cannot run `lanes.py clear lane-2`.
    r_clr = run(
        [sys.executable, str(primary / "scripts" / "lanes.py"), "clear", "lane-2"],
        cwd=wt1,
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
        check=False,
    )
    assert r_clr.returncode == 2 and "cannot clear" in r_clr.stderr

    # 3. Protected todo/* files are caught BEFORE skipping todo/* cross-refs:
    #    - todo/imports.json (handoff-protected) with non-protected code leases only non-protected paths and records
    #      todo/imports.json in protected_paths (never in leased_paths).
    #    - todo/implementation-plan.md (strictly orchestrator-only) is refused with rc 2.
    (primary / "todo" / "02-kernel-core" / "TODO-99-imp.md").write_text(
        "## 1. Needs import\n- [ ] sync `todo/imports.json` and `src/kernel/k.c`\n"
        "\n## 2. Control plan\n- [ ] edit `todo/implementation-plan.md` and `src/kernel/k.c`\n"
    )
    r_imp = bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-99-imp.md",
                    "--section", "1", check=False)
    assert r_imp.returncode == 0, r_imp.stdout + r_imp.stderr
    imp_claim = json.loads(r_imp.stdout)["claim"]
    assert "todo/imports.json" not in imp_claim["leased_paths"]
    assert imp_claim["protected_paths"] == ["todo/imports.json"]
    bus_cmd(primary, "release", "lane-1")
    r_plan = bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-99-imp.md",
                     "--section", "2", check=False)
    assert r_plan.returncode == 2 and "todo/implementation-plan.md" in r_plan.stderr
    st_claims = json.loads(bus_cmd(primary, "status", "--json").stdout)["claims"]
    assert not any("TODO-99-imp.md" in k for k in st_claims)

    # 4. Uncommitted broken lanes map in wt1 still honors HEAD:.conclave/lanes.toml,
    #    whereas a repo with no valid HEAD map and a broken working map fails closed (exit 2).
    (wt1 / ".conclave" / "lanes.toml").write_text("not_valid = [toml\n")
    r_wt_head = run([sys.executable, str(primary / "scripts" / "lanes.py"), "role-of", str(wt1)], cwd=primary, check=True)
    assert r_wt_head.stdout.strip() == "worker"

    broken_repo = four_repo["tmp"] / "broken_map_repo"
    (broken_repo / ".conclave").mkdir(parents=True)
    (broken_repo / ".conclave" / "lanes.toml").write_text("not_valid = [toml\n")
    git(four_repo["tmp"], "init", "-q", "-b", "main", str(broken_repo))
    r_role = run([sys.executable, str(primary / "scripts" / "lanes.py"), "role-of", str(broken_repo)], cwd=primary, check=False)
    assert r_role.returncode == 2


def test_ecosystem_mid_slice_request_resolve_callback_and_message_bus(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]

    # Worker requests an unbuilt SDK feature mid-slice directly through Orchestrator.
    env_w1 = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"}
    r_req = run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "ecosystem-request", "lane-1", "--target", "sdk", "--kind", "feature",
         "--summary", "Need imp_ui_toast_v2 API in SDK", "--blocking"],
        cwd=wt1, env=env_w1, check=True,
    )
    req_id = json.loads(r_req.stdout)["request"]["id"]
    # Retrying the same request reuses the open request and delivers only one inbox notification.
    r_req_retry = run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "ecosystem-request", "lane-1", "--target", "sdk", "--kind", "feature",
         "--summary", "Need imp_ui_toast_v2 API in SDK", "--blocking"],
        cwd=wt1, env=env_w1, check=True,
    )
    assert json.loads(r_req_retry.stdout)["request"]["id"] == req_id
    eco_after_retry = json.loads(bus_cmd(primary, "ecosystem-list", "--json").stdout)
    assert sum(1 for r in eco_after_retry["open"] if r["id"] == req_id) == 1
    poll_main = json.loads(bus_cmd(primary, "poll", "main", "--ack", "--json").stdout)
    assert sum(1 for m in poll_main["messages"]
               if m["kind"] == "ecosystem_request" and m["payload"]["id"] == req_id) == 1

    # Main hook-inbox highlights urgent blocking ecosystem request cleanly.
    inbox_main = bus_cmd(primary, "hook-inbox", "main").stdout
    assert "BLOCKING ecosystem request(s)" in inbox_main and "imp_ui_toast_v2" in inbox_main

    # Conflicting --request-id reuse from another lane must be rejected.
    r_req_id = run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "ecosystem-request", "lane-1", "--request-id", "shared-id-1", "--target", "sdk", "--kind", "feature",
         "--summary", "Original request"],
        cwd=wt1, env=env_w1, check=True,
    )
    assert json.loads(r_req_id.stdout)["request"]["id"] == "shared-id-1"
    env_w2 = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-2"}
    r_conflict = run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "ecosystem-request", "lane-2", "--request-id", "shared-id-1", "--target", "sdk", "--kind", "feature",
         "--summary", "Different request"],
        cwd=four_repo["lane-2"], env=env_w2, check=False,
    )
    assert r_conflict.returncode == 2, r_conflict.stdout + r_conflict.stderr

    # Orchestrator resolves request -> identical retry succeeds, conflicting resolution fails.
    bus_cmd(primary, "ecosystem-resolve", req_id, "--resolution", "Landed imp_ui_toast_v2 via SDK sync")
    bus_cmd(primary, "ecosystem-resolve", req_id, "--resolution", "Landed imp_ui_toast_v2 via SDK sync")
    r_res_conflict = run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "ecosystem-resolve", req_id, "--resolution", "Conflicting answer"],
        cwd=primary, check=False,
    )
    assert r_res_conflict.returncode == 2, r_res_conflict.stdout + r_res_conflict.stderr
    poll_w1 = json.loads(bus_cmd(primary, "poll", "lane-1", "--ack", "--json").stdout)
    assert any(m["kind"] == "ecosystem_resolved" and "imp_ui_toast_v2" in m["payload"]["resolution"]
               for m in poll_w1["messages"])

    # Structured inter-lane improve/steer broadcast delivers to every worker cleanly and blocks cross-lane spoofing.
    bus_cmd(primary, "message", "main", "--to", "all", "--kind", "steer", "--summary", "Prioritize SMP fix")
    for w in ("lane-1", "lane-2", "lane-3"):
        p_w = json.loads(bus_cmd(primary, "poll", w, "--ack", "--json").stdout)
        assert any(m["kind"] == "steer" and "Prioritize SMP fix" in m["payload"]["summary"] for m in p_w["messages"])
    # Plain-text --details is refused as a usage error that names the JSON shape, not a bare decoder error.
    r_txt = bus_cmd(primary, "message", "main", "--to", "lane-1", "--kind", "steer", "--summary", "s",
                    "--details", "plain words", check=False)
    assert r_txt.returncode == 2 and "--details must be a JSON object" in (r_txt.stdout + r_txt.stderr), r_txt
    assert run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "message", "operator", "--to", "all", "--kind", "steer", "--summary", "spoof"],
        cwd=wt1, env=env_w1, check=False,
    ).returncode == 2


def test_all_five_lanes_keyboard_mouse_tmux_options_and_send_steering(tmp_path, monkeypatch, fake_tmux):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".agents").mkdir()
    shutil.copy(REPO / ".agents" / "hooks.json", repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", repo / ".agents" / "skills.json")
    (repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True)
    (repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    (repo / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    _copy_bus_readers(repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")
    env = {**os.environ, **fake_tmux.env}
    lane_sh = ["bash", str(repo / "scripts" / "lane.sh")]

    # Start lane-1 and confirm tmux mouse + keyboard options are enabled on the session it made.
    run([*lane_sh, "start", "lane-1"], cwd=repo, env=env, check=True)
    calls = fake_tmux.calls()
    lane1_sess = life_of(state, "lane-1")["writer"]["session"]
    assert lane1_sess.startswith("impossible-os-lane-1-"), lane1_sess
    for opt in ("mouse on", "focus-events on", "extended-keys on", "set-clipboard on", "history-limit 50000"):
        assert f"set-option -t ={lane1_sess}: {opt}" in calls, calls

    # Steering reaches each running writer's own pane (send all), and a worker cannot send.
    for lane in ("orchestrator", "lane-2", "lane-3"):
        run([*lane_sh, "start", lane], cwd=repo, env=env, check=True)
    panes = {lane: life_of(state, lane)["writer"]["pane"] for lane in ("main", "lane-1", "lane-2", "lane-3")}
    assert len(set(panes.values())) == 4, panes
    fake_tmux.clear()
    r_send_all = run([*lane_sh, "send", "all", "check SDK first"], cwd=repo, env=env, check=True)
    send_calls = fake_tmux.calls()
    for lane, pane in panes.items():
        assert f"send-keys -t {pane} -l -- check SDK first" in send_calls and f"send-keys -t {pane} Enter" in send_calls
        assert f"sent to {lane} ({pane})" in r_send_all.stdout, r_send_all.stdout
    assert run([*lane_sh, "send", "lane-1", "hi"], cwd=repo,
               env={**env, "IMPOSSIBLE_OS_LANE_ROLE": "worker"}, check=False).returncode == 1

    # A heartbeat tick writes health.json for a running writer.
    run(["bash", str(repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"], cwd=repo, env=env, check=True)
    health = json.loads((state / "impossible-os" / "lanes" / "sessions" / "main" / "health.json").read_text())
    assert health["lane"] == "main" and health["alive"] is True
    run([*lane_sh, "stop", "all"], cwd=repo, env=env, check=True)

def test_codex_review_hardening_caller_receipts_recovery_spool_midslice_and_real_tmux(four_repo, tmp_path, fake_tmux):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]

    # 1. Unidentified callers (cwd outside repo checkout) cannot run privileged mutations.
    ext_dir = tmp_path / "outside"
    ext_dir.mkdir()
    for bad_args in (
        ["assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c"],
        ["integrate-done", "fakeid", "--main-sha", "HEAD"],
        ["poll", "lane-1", "--ack"],
        ["reap-stale", "--apply"],
    ):
        r_ext = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary), *bad_args],
                    cwd=ext_dir, check=False)
        assert r_ext.returncode == 2 and "unidentified directory" in r_ext.stderr

    # 2. Workers cannot send 'steer' or message sibling workers / all; worker -> main 'improve' succeeds.
    env_w1 = {**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"}
    r_w_steer = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
                     "message", "lane-1", "--to", "main", "--kind", "steer", "--summary", "bad"],
                    cwd=wt1, env=env_w1, check=False)
    assert r_w_steer.returncode == 2 and "steer" in r_w_steer.stderr
    r_w_sib = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
                   "message", "lane-1", "--to", "lane-2", "--kind", "note", "--summary", "hi"],
                  cwd=wt1, env=env_w1, check=False)
    assert r_w_sib.returncode == 2 and "orchestrator" in r_w_sib.stderr
    r_w_imp = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
                   "message", "lane-1", "--to", "main", "--kind", "improve", "--summary", "Cache tool index"],
                  cwd=wt1, env=env_w1, check=True)
    assert json.loads(r_w_imp.stdout)["status"] == "sent"

    # 3. assign advances clean idle worker via ff-only onto latest main HEAD and includes base_sha in payload.
    (primary / "docs" / "other.md").write_text("# Advanced main\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "advance main")
    main_head = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert git(wt1, "rev-parse", "HEAD").stdout.strip() != main_head

    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    assign_out = json.loads(bus_cmd(
        primary, "assign", "lane-1",
        "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c",
    ).stdout)
    assert assign_out["claim"]["base_sha"] == main_head
    assert git(wt1, "rev-parse", "HEAD").stdout.strip() == main_head
    poll_assign = json.loads(bus_cmd(primary, "poll", "lane-1", "--ack", "--json").stdout)
    assert any(m["kind"] == "assign" and m["payload"].get("base_sha") == main_head for m in poll_assign["messages"])

    # 4. reap-stale preserves armed dead-PID crash-recovering claims, while reaping unarmed dead claims.
    set_life(four_repo["state"], "lane-1", armed=True)
    lanes.beat("lane-1", 99999999, "crashed-while-armed", status="working", role="worker")
    reap_armed = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(item["state"] == "recovering-armed" for item in reap_armed["stale"])
    assert json.loads(bus_cmd(primary, "status", "--json").stdout)["claims"]  # still preserved!
    lanes.beat("lane-1", os.getpid(), "recovered", status="working", role="worker")

    # 5. handoff rejects missing/incomplete/blocking Astra receipts and accepts passing plan+round receipts.
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 212; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "slice commit")
    head_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()

    r_no_rec = bus_cmd(primary, "handoff", "lane-1", "--base", main_head, "--head", head_sha,
                       "--summary", "no rec", check=False)
    assert r_no_rec.returncode == 2 and "astra-receipts" in r_no_rec.stderr
    bad_rec = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, main_head, head_sha,
                                   prefix="p1bad", highest="P1")
    r_p1_rec = bus_cmd(primary, "handoff", "lane-1", "--base", main_head, "--head", head_sha,
                       "--astra-receipts", bad_rec, "--summary", "blocking rec", check=False)
    assert r_p1_rec.returncode == 2 and "blocking" in r_p1_rec.stderr
    round_p2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, main_head, head_sha,
                                    prefix="roundp2", highest="P2", plan_highest="none")
    r_round_p2 = bus_cmd(primary, "handoff", "lane-1", "--base", main_head, "--head", head_sha,
                         "--astra-receipts", round_p2, "--summary", "blocking round", check=False)
    assert r_round_p2.returncode == 2 and "blocking" in r_round_p2.stderr
    # A plan pass's findings are what the code fixes: a plan that found a P2 hands off once the round is clean.
    good_rec = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, main_head, head_sha,
                                    prefix="ok", plan_highest="P2")
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", main_head, "--head", head_sha,
                             "--astra-receipts", good_rec, "--summary", "ok").stdout)["handoff"]["handoff_id"]

    # 6. Conflict-resolved adapted landing + crash recovery of un-notified landed/ecosystem transitions.
    bus_cmd(primary, "integrate-begin", hid)
    (primary / "src" / "kernel" / "k.c").write_text("int k(void) { return 213; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "adapted landing")
    adapted_main = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert bus_cmd(primary, "integrate-done", hid, "--main-sha", adapted_main, check=False).returncode == 2
    bus_cmd(primary, "integrate-done", hid, "--main-sha", adapted_main, "--adapted")

    # Simulate crash with notified_at=None on landed handoff and handled ecosystem request -> reap-stale replays idempotently.
    ho_file = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    ho_json = json.loads(ho_file.read_text())
    ho_json["handoffs"][hid]["notified_at"] = None
    ho_file.write_text(json.dumps(ho_json))
    reap_flush = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(x.get("state") == "pending-landed-notify" for x in reap_flush["stale"])
    # Event-ID deduplication prevents duplicate inbox rows.
    msgs_w1 = [json.loads(ln) for ln in (four_repo["state"] / "impossible-os" / "lanes" / "bus" / "messages" / "lane-1.jsonl").read_text().splitlines() if ln.strip()]
    assert sum(1 for m in msgs_w1 if m.get("event_id") == f"landed:{hid}") == 1

    # Check second clone isolation under same XDG_STATE_HOME, mixed ancestry + cherry-pick landing,
    # truncated JSONL tail durable replay, batch-of-6 mid-slice delivery, disappeared pane abort,
    # and assign --base-sha validation.
    clone2 = tmp_path / "clone2"
    shutil.copytree(primary, clone2, symlinks=True)
    for rel in ("scripts/lane.sh", "scripts/overnight/run-common.sh"):
        (clone2 / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, clone2 / rel)
        (clone2 / rel).chmod(0o755)
    set_life(four_repo["state"], "main", armed=True, root=str(primary))
    r_clone2_stop = run(["bash", str(clone2 / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=clone2, check=False)
    r_clone2_send = run(["bash", str(clone2 / "scripts" / "lane.sh"), "send", "orchestrator", "hi"], cwd=clone2, check=False)
    assert r_clone2_stop.returncode != 0 and "belong to" in r_clone2_stop.stderr, r_clone2_stop.stderr
    assert life_of(four_repo["state"], "main").get("armed") is True
    assert r_clone2_send.returncode != 0 and "belong to" in r_clone2_send.stderr
    set_life(four_repo["state"], "main", armed=False)

    r_clone2 = run([sys.executable, str(clone2 / "scripts" / "lane_bus.py"), "--repo-root", str(clone2),
                    "poll", "lane-1", "--ack"], cwd=clone2, check=False)
    assert r_clone2.returncode == 2 and "bound to repository" in r_clone2.stderr
    r_clone2_clear = run([sys.executable, str(clone2 / "scripts" / "lanes.py"), "clear", "lane-1"],
                         cwd=clone2, check=False)
    assert r_clone2_clear.returncode != 0

    # Stale plan.head, dirty-tree/index_tree round, unlanded-head assign, mixed ancestry+cherry-pick landing,
    # rejected integrate-begin refusal, interrupted handoff reconnect, and oversized claim-next atomicity.
    bus_cmd(primary, "poll", "lane-1", "--ack")
    git(wt1, "reset", "-q", "--hard", adapted_main)
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 299; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "unlanded ahead commit")
    unlanded_sha = git(wt1, "rev-parse", "HEAD").stdout.strip()
    assert bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                   "--section", "2", "--paths", "src/kernel/k.c", check=False).returncode == 2
    assert bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                   "--section", "2", "--paths", "src/kernel/k.c", "--base-sha", unlanded_sha, check=False).returncode == 2
    git(wt1, "reset", "-q", "--hard", adapted_main)

    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 300; }\n")
    r_dirty_assign = bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                             "--section", "2", "--paths", "src/kernel/k.c", check=False)
    assert r_dirty_assign.returncode == 2 and "uncommitted tracked changes" in r_dirty_assign.stderr
    git(wt1, "checkout", "--", "src/kernel/k.c")

    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
            "--section", "2", "--paths", "src/kernel/k.c")
    base2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 301; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "c1")
    c1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 302; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "c2")
    c2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    # A plan off the candidate's history, dirty worktree_sha256, and mismatched index_tree must all be refused.
    # (A plan at an ancestor of the base covers the claim: passes are reviewed from where the section started.)
    off_history = git(wt1, "commit-tree", f"{main_head}^{{tree}}", "-p", main_head, "-m", "elsewhere").stdout.strip()
    stale_plan = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, off_history, c2,
                                      prefix="staleplan")
    assert bus_cmd(primary, "handoff", "lane-1", "--base", base2, "--head", c2,
                   "--astra-receipts", stale_plan, "--summary", "stale", check=False).returncode == 2
    dirty_rec = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, base2, c2,
                                     prefix="dirtyw", worktree_sha256="deadbeef" * 8)
    assert bus_cmd(primary, "handoff", "lane-1", "--base", base2, "--head", c2,
                   "--astra-receipts", dirty_rec, "--summary", "dirty", check=False).returncode == 2
    bad_idx = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, base2, c2,
                                   prefix="badidx", index_tree="0" * 40)
    assert bus_cmd(primary, "handoff", "lane-1", "--base", base2, "--head", c2,
                   "--astra-receipts", bad_idx, "--summary", "badidx", check=False).returncode == 2

    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, base2, c2, prefix="mix")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base2, "--head", c2,
                              "--astra-receipts", rec2, "--summary", "mixed").stdout)["handoff"]["handoff_id"]
    # Simulate interrupted handoff (claim still assigned with handoff_id=None) -> reap-stale reconnects it cleanly.
    claims_file = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json"
    c_raw = json.loads(claims_file.read_text())
    c_key2 = f"todo/02-kernel-core/TODO-01-sched.md {SEC_SIGN}2"
    c_raw["claims"][c_key2]["state"] = "assigned"
    c_raw["claims"][c_key2]["handoff_id"] = None
    claims_file.write_text(json.dumps(c_raw))
    reap_conn = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(x.get("state") == "interrupted-handoff-reconnect" for x in reap_conn["stale"])

    # Resubmitted replacement handoff (claim still holds replaced ID) reconnects to replacement cleanly instead of superseding it.
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 303; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "c3-replace")
    c3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, base2, c3, prefix="rep3")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base2, "--head", c3,
                              "--astra-receipts", rec3, "--summary", "rep3").stdout)["handoff"]["handoff_id"]
    c_raw2 = json.loads(claims_file.read_text())
    c_raw2["claims"][c_key2]["state"] = "fix-requested"
    c_raw2["claims"][c_key2]["handoff_id"] = hid2
    c_raw2["claims"][c_key2]["head_sha"] = c2
    claims_file.write_text(json.dumps(c_raw2))
    reap_rep = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(x.get("state") == "interrupted-handoff-reconnect" and x.get("handoff") == hid3 for x in reap_rep["stale"])
    assert json.loads(claims_file.read_text())["claims"][c_key2]["handoff_id"] == hid3

    # Deterministic mixed landing: c1 fast-forwarded on main (retains exact c1 SHA), unrelated main commit, then cherry-pick c2+c3.
    bus_cmd(primary, "integrate-begin", hid3)
    git(primary, "merge", "--ff-only", c1)
    (primary / "docs" / "other.md").write_text("# Mixed landing gap\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "unrelated between c1 and c2")
    git(primary, "cherry-pick", c2, c3)
    mix_main = git(primary, "rev-parse", "HEAD").stdout.strip()
    done_mix = json.loads(bus_cmd(primary, "integrate-done", hid3, "--main-sha", mix_main).stdout)
    assert done_mix["handoff"]["landing_mode"] == "cherry-pick"
    bus_cmd(primary, "poll", "lane-1", "--ack")
    git(wt1, "reset", "-q", "--hard", mix_main)

    # Oversized expand-lease must leave claims.json untouched, and empty '{}' repo.json must fail closed everywhere.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "src/kernel/k.c")
    big_paths = ",".join(f"src/kernel/f_{i:04d}.c" for i in range(4500))
    assert bus_cmd(primary, "expand-lease", "lane-1", "--paths", big_paths, check=False).returncode == 2
    c_key3 = f"todo/02-kernel-core/TODO-01-sched.md {SEC_SIGN}3"
    assert json.loads(claims_file.read_text())["claims"][c_key3]["leased_paths"] == ["src/kernel/k.c", "todo/02-kernel-core/TODO-01-sched.md"]
    repo_meta = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "repo.json"
    saved_meta = repo_meta.read_text()
    repo_meta.write_text("{}")
    assert bus_cmd(primary, "poll", "lane-1", "--ack", check=False).returncode == 2
    repo_meta.write_text("null")
    r_null = bus_cmd(primary, "poll", "lane-1", "--ack", check=False)
    assert r_null.returncode == 2 and "JSON object" in r_null.stderr
    assert run([sys.executable, str(primary / "scripts" / "lanes.py"), "clear", "lane-1"], cwd=primary, check=False).returncode == 2
    repo_meta.write_text(saved_meta)

    # Wrong branch in worker worktree must be refused by assign cleanly, and ecosystem dedupe_key prevents duplicate dispatch on handoff retry.
    git(wt1, "checkout", "-qb", "side-branch")
    bus_cmd(primary, "release", "lane-1", "--force")
    r_wrong_br = bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                         "--section", "3", "--paths", "src/kernel/k.c", check=False)
    assert r_wrong_br.returncode == 2 and "expected" in r_wrong_br.stderr
    git(wt1, "checkout", "-q", "lane/lane-1")
    git(wt1, "branch", "-D", "side-branch")

    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "src/kernel/k.c")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 333; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "eco retry test")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_d3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="eco3")
    eco_payload = json.dumps({"target": "sdk", "kind": "feature", "summary": "Unique feature X"})
    bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3, "--astra-receipts", rec_d3,
            "--summary", "eco1", "--ecosystem-request", eco_payload)
    before_cnt = sum(1 for r in json.loads(bus_cmd(primary, "ecosystem-list", "--json").stdout)["all"] if r.get("summary") == "Unique feature X")
    bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3, "--astra-receipts", rec_d3,
            "--summary", "eco1", "--ecosystem-request", eco_payload)
    after_cnt = sum(1 for r in json.loads(bus_cmd(primary, "ecosystem-list", "--json").stdout)["all"] if r.get("summary") == "Unique feature X")
    assert before_cnt == 1 and after_cnt == 1
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", b3)
    bus_cmd(primary, "poll", "lane-1", "--ack")

    # Worker self-claims (claim-section/claim-next) also refuse unlanded commits ahead of main.
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 334; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "unlanded self-claim guard")
    assert bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                   "--section", "3", "--paths", "src/kernel/k.c", check=False).returncode == 2
    git(wt1, "reset", "-q", "--hard", b3)

    # Interrupted assign (assign_notified_at=None) recovers idempotently via reap-stale --apply,
    # and a reverted fast-forward cannot be falsely certified by integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "src/kernel/k.c")
    c_raw3 = json.loads(claims_file.read_text())
    cid3 = c_raw3["claims"][c_key3]["claim_id"]
    c_raw3["claims"][c_key3]["assign_notified_at"] = None
    claims_file.write_text(json.dumps(c_raw3))
    reap_asn = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(x.get("state") == "pending-assign-notify" for x in reap_asn["stale"])
    bus_cmd(primary, "poll", "lane-1", "--ack")

    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 335; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "ff revert test")
    h_rev = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_rev = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h_rev, prefix="revff")
    hid_rev = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h_rev,
                                 "--astra-receipts", rec_rev, "--summary", "ff").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_rev)
    git(primary, "merge", "--ff-only", h_rev)
    git(primary, "revert", "--no-edit", h_rev)
    reverted_main = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_rev_done = bus_cmd(primary, "integrate-done", hid_rev, "--main-sha", reverted_main, check=False)
    assert r_rev_done.returncode == 2 and "reverted" in r_rev_done.stderr
    bus_cmd(primary, "integrate-reject", hid_rev, "--stage", "verify", "--reason", "reverted")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", reverted_main)
    bus_cmd(primary, "poll", "lane-1", "--ack")

    # Non-dict '[]' claims.json must return damaged result without AttributeError in lanes.py,
    # and relative XDG_STATE_HOME must normalize to ~/.local/state across lane.sh and lanes.py.
    claims_file.write_text("[]")
    assert lanes.active_section_claims() == {("", -1): "unknown"}
    assert lanes.active_claim_leases() == ({}, True)
    claims_file.write_text('{"schema_version": 1, "claims": {}}\n')

    # A stop from clone2 under another state home never touches primary's lane: its session is tagged with
    # primary's root, so clone2's reconcile neither adopts nor removes it.
    xdg2 = tmp_path / "other-xdg"
    cross_env = {**os.environ, **fake_tmux.env, "XDG_STATE_HOME": str(xdg2)}
    cross_sess = "impossible-os-orchestrator-20261128000000-abcd"
    run(["tmux", "new-session", "-d", "-s", cross_sess, "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}",
         "-e", "IMPOSSIBLE_OS_LANE_PROC=writer:main:feedfacefeedface", "-e", f"IMPOSSIBLE_OS_LANE_SESSION_NAME={cross_sess}",
         "--", "sleep", "600"], cwd=clone2, env=cross_env, check=True)
    cross_pid = fake_tmux.state()["sessions"][cross_sess]["panes"][0]["pid"]
    r_cross_stop = run(["bash", str(clone2 / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=clone2, env=cross_env, check=False)
    assert r_cross_stop.returncode == 0, r_cross_stop.stderr
    assert cross_sess in fake_tmux.state()["sessions"] and Path(f"/proc/{cross_pid}").exists()
    assert not life_of(xdg2, "main").get("writer")

    # Oversized explicit claim-next lease must fail cleanly BEFORE publishing to claims.json.
    big_cand = tmp_path / "big_cand.json"
    big_cand.write_text(json.dumps([{"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 3, "paths": ["src/kernel/k.c"]}]))
    assert bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(big_cand), "--paths", big_paths, check=False).returncode == 2
    assert c_key3 not in json.loads(claims_file.read_text())["claims"]

    # 7. Hook bridge shares spool across worktrees even before primary/.claude exists and renders batches of 6 cleanly.
    bridge = _load("agy_bridge_cov", BRIDGE_PY)
    assert not (primary / ".claude").exists()
    conv_id = "c1111111-1111-1111-1111-111111111111"
    bridge._append_spool(wt1, conv_id, ["msg written under wt1"])
    drained = bridge._take_spool(primary, conv_id)
    assert drained == ["msg written under wt1"]
    emit_done(bridge)
    assert bridge._take_spool(primary, conv_id) == []

    for idx in range(6):
        bus_cmd(primary, "message", "main", "--to", "lane-1", "--kind", "steer", "--summary", f"Mid-slice priority note #{idx}")
    saved_env = {k: os.environ.get(k) for k in ("IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_PRIMARY_ROOT", "IMPOSSIBLE_OS_LANE_ROLE")}
    try:
        os.environ["IMPOSSIBLE_OS_LANE"] = "lane-1"
        os.environ["IMPOSSIBLE_OS_LANE_ROLE"] = "worker"
        os.environ["IMPOSSIBLE_OS_PRIMARY_ROOT"] = str(primary)
        step1 = bridge.handle_pre_invocation({"conversationId": conv_id, "invocationNum": 2}, wt1)
        emit_done(bridge)
        joined1 = "\n".join(s["systemMessage"]["systemMessage"] for s in step1.get("injectSteps", []))
        assert "note #0" in joined1 and "note #4" in joined1 and "note #5" not in joined1
        step2 = bridge.handle_pre_invocation({"conversationId": conv_id, "invocationNum": 3}, wt1)
        emit_done(bridge)
        joined2 = "\n".join(s["systemMessage"]["systemMessage"] for s in step2.get("injectSteps", []))
        assert "note #5" in joined2
        step3 = bridge.handle_pre_invocation({"conversationId": conv_id, "invocationNum": 4}, wt1)
        assert step3 == {}
        # Output never written (no emit_done): the same notification comes again, then only once.
        main_env = {k: v for k, v in os.environ.items() if not k.startswith("IMPOSSIBLE_OS_LANE")}
        run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary), "message", "main",
             "--to", "lane-1", "--kind", "steer", "--summary", "redeliver me"], cwd=primary, env=main_env, check=True)
        lost = bridge.handle_pre_invocation({"conversationId": conv_id, "invocationNum": 5}, wt1)
        bridge._AFTER_EMIT.clear()
        again = bridge.handle_pre_invocation({"conversationId": conv_id, "invocationNum": 6}, wt1)
        emit_done(bridge)
        assert "redeliver me" in json.dumps(lost) and "redeliver me" in json.dumps(again), (lost, again)
        assert bridge.handle_pre_invocation({"conversationId": conv_id, "invocationNum": 7}, wt1) == {}
    finally:
        for k, v in saved_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    # 8. A heartbeat tick nudges an idle writer only in its own registered pane, only with work pending, and
    # never while a writable client is attached or attachment cannot be told; a vanished pane is no nudge.
    hb_state = tmp_path / "hb-state"
    hb_repo = tmp_path / "hb-repo"
    shutil.copytree(primary, hb_repo, symlinks=True)
    _copy_bus_readers(hb_repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        (hb_repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, hb_repo / rel)
        (hb_repo / rel).chmod(0o755)
    (hb_repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (hb_repo / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    (hb_repo / ".agents").mkdir(exist_ok=True)
    for name in ("hooks.json", "skills.json"):
        shutil.copy(REPO / ".agents" / name, hb_repo / ".agents" / name)
    hb_env = {**os.environ, **fake_tmux.env, "XDG_STATE_HOME": str(hb_state), "LANE_IDLE_SECS": "0"}
    hb_env = {k: v for k, v in hb_env.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
    run(["bash", str(hb_repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=hb_repo, env=hb_env, check=True)
    hb_pane = life_of(hb_state, "main")["writer"]["pane"]
    hb_tick = [sys.executable, str(hb_repo / "scripts" / "lanes.py"), "lane", "tick", "main"]

    def nudges(**extra) -> list[str]:
        fake_tmux.clear()
        run(hb_tick, cwd=hb_repo, env={**hb_env, **extra}, check=True)
        return [ln for ln in fake_tmux.calls().splitlines() if ln.startswith("send-keys")]

    assert nudges(FAKE_TMUX_CLIENTS="") == []                            # nothing pending: no nudge
    run([sys.executable, str(hb_repo / "scripts" / "lane_bus.py"), "--repo-root", str(hb_repo),
         "message", "main", "--to", "main", "--kind", "note", "--summary", "pending ping"], cwd=hb_repo, env=hb_env, check=True)
    assert nudges(FAKE_TMUX_CLIENTS="0") == []                           # a writable client is attached
    assert nudges(FAKE_TMUX_CLIENTS_FAIL="1") == []                      # cannot tell: counts as attached
    sent = nudges(FAKE_TMUX_CLIENTS="1")                                 # only a read-only viewer: nudged
    assert sent and all(ln.startswith(f"send-keys -t {hb_pane} ") for ln in sent), sent
    set_life(hb_state, "main", writer={**life_of(hb_state, "main")["writer"], "pane": "%999"})
    sent = nudges(FAKE_TMUX_CLIENTS="1")                                 # a stale pane field is read from the writer
    assert sent and all(ln.startswith(f"send-keys -t {hb_pane} ") for ln in sent), sent
    assert life_of(hb_state, "main")["writer"]["pane"] == hb_pane
    run(["bash", str(hb_repo / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=hb_repo, env=hb_env, check=True)

    # 8b. Truncated JSONL tail still recovers cleanly on _post_message_once replay, and integrate-begin refuses rejected handoff.
    w1_inbox = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "messages" / "lane-1.jsonl"
    w1_inbox.write_text(w1_inbox.read_text() + '{"broken": ')
    ho_json = json.loads(ho_file.read_text())
    ho_json["handoffs"][hid]["notified_at"] = None
    ho_json["handoffs"][hid]["state"] = "rejected"
    ho_json["handoffs"][hid]["reject_seq"] = 9
    ho_file.write_text(json.dumps(ho_json))
    assert bus_cmd(primary, "integrate-begin", hid, check=False).returncode == 2
    bus_cmd(primary, "reap-stale", "--apply")
    recovered = [json.loads(ln) for ln in w1_inbox.read_text().splitlines() if ln.strip().startswith("{") and f"reject:{hid}:9" in ln]
    assert len(recovered) == 1

    # 9. Apostrophe in checkout path launches lane-heartbeat via direct argv cleanly + real tmux pane gets history-limit 50000.
    apo_repo = tmp_path / "derick's-OS"
    shutil.copytree(primary, apo_repo, symlinks=True)
    _copy_bus_readers(apo_repo)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        (apo_repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, apo_repo / rel)
        (apo_repo / rel).chmod(0o755)
    (apo_repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    (apo_repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (apo_repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (apo_repo / ".agents").mkdir(exist_ok=True)
    shutil.copy(REPO / ".agents" / "hooks.json", apo_repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", apo_repo / ".agents" / "skills.json")
    if shutil.which("tmux"):
        sock = f"fourlane-real-{os.getpid()}"
        bindir = tmp_path / "apo-bin"
        bindir.mkdir()
        real_tmux = shutil.which("tmux")
        tmux_wrap = bindir / "tmux"
        tmux_wrap.write_text(f"#!/usr/bin/env bash\nexec {real_tmux!r} -L {sock!r} \"$@\"\n")
        tmux_wrap.chmod(0o755)
        agy_long = bindir / "agy"
        agy_long.write_text("#!/bin/sh\nsleep 20\n")
        agy_long.chmod(0o755)
        env_apo = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "XDG_STATE_HOME": str(tmp_path / "apo-state"),
                   "RUN_MAIN_LOCK": str(tmp_path / "apo-main.lock"), "LANE_HEARTBEAT_SECS": "90"}
        env_apo = {k: v for k, v in env_apo.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
        try:
            run(["bash", str(apo_repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=apo_repo, env=env_apo, check=True)
            apo_sess = life_of(tmp_path / "apo-state", "main")["writer"]["session"]
            pane_props = run([real_tmux, "-L", sock, "list-panes", "-t", f"={apo_sess}",
                              "-F", "#{history_limit} #{pane_id}"], check=True).stdout.strip()
            assert pane_props.startswith("50000 %"), pane_props
            mouse_opt = run([real_tmux, "-L", sock, "show-options", "-v", "-t", f"={apo_sess}:", "mouse"],
                            check=True).stdout.strip()
            assert mouse_opt == "on", mouse_opt
            srv_opts = run([real_tmux, "-L", sock, "show-options", "-s"], check=True).stdout
            assert "focus-events on" in srv_opts and "extended-keys on" in srv_opts and "set-clipboard on" in srv_opts
            apo_hb = life_of(tmp_path / "apo-state", "main")["heartbeat"]["session"]
            assert run([real_tmux, "-L", sock, "has-session", "-t", f"={apo_hb}"], check=False).returncode == 0
        finally:
            run([real_tmux, "-L", sock, "kill-server"], check=False)


def test_integrate_record_matches_a_cherry_pick_carrying_main_generated_refreshes(four_repo):
    # Main's post-commit hook folds a COUNT.md / README.md refresh into every commit made on main, a
    # cherry-pick included. Those paths are `generated` in the lane map; the patch match must not hash
    # them, or no exact cherry-pick on main ever matches its worker commit (bootloader error recovery integration, 2026-12-01).
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    lanes.clear("lane-1")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "gen-test")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    base1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 4242; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker change")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base1, h1, prefix="gen1")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "gen1").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1)
    git(primary, "cherry-pick", "--no-commit", h1)
    (primary / "COUNT.md").write_text("1\n")
    (primary / "README.md").write_text("# README 1\n")
    git(primary, "add", "COUNT.md", "README.md")
    git(primary, "commit", "-qm", "worker change (cherry-picked, generated refresh folded in)")
    sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    r = bus_cmd(primary, "integrate-record", hid1, "--shas", sha, check=False)
    assert r.returncode == 0, r.stderr
    assert json.loads(r.stdout)["integrated_shas"] == [sha]
    # integrate-done confirms the landing by the same patch identity (it used `git cherry`, which hashes
    # the generated refresh too, and refused the same landing).
    d = bus_cmd(primary, "integrate-done", hid1, "--main-sha", sha, check=False)
    assert d.returncode == 0 and json.loads(d.stdout)["status"] == "landed", d.stderr


def test_rollback_state_machine_and_revert_bypass_protection(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    wt2 = four_repo["lane-2"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)

    # Install real prepare-commit-msg and pre-commit on primary so git revert traverses prepare-commit-msg -> lanes.py.
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    git(wt2, "config", "core.hooksPath", str(hooks))
    lanes.clear("lane-1")
    lanes.clear("lane-2")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "rb-test")

    # 1. Production rollback sequence: integrate-begin -> cherry-pick -> integrate-record -> integrate-rollback-begin -> git revert -> integrate-reject.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    base1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 701; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "rollback candidate")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, base1, h1, prefix="rb1")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "rb1").stdout)["handoff"]["handoff_id"]

    bus_cmd(primary, "integrate-begin", hid1)
    before_apply = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "cherry-pick", f"{base1}..{h1}")
    applied = git(primary, "rev-list", "--reverse", f"{before_apply}..HEAD").stdout.strip().splitlines()
    rec_res = json.loads(bus_cmd(primary, "integrate-record", hid1, "--shas", ",".join(applied)).stdout)
    assert rec_res["integrated_shas"] == applied

    # Begin durable rollback BEFORE reverting: lease stays on main, integrate-done refuses, integrate-reject refuses while un-reverted.
    rb_res = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "smoke failed").stdout)
    assert rb_res["status"] == "rolling-back" and rb_res["integrated_shas"] == applied
    assert bus_cmd(primary, "integrate-done", hid1, "--main-sha", applied[-1], check=False).returncode == 2
    r_early_rej = bus_cmd(primary, "integrate-reject", hid1, check=False)
    assert r_early_rej.returncode == 2 and "un-reverted" in r_early_rej.stderr

    # git revert on main MUST succeed through real .githooks/prepare-commit-msg because lease is held in rolling-back on main.
    for sha in reversed(applied):
        git(primary, "revert", "--no-edit", sha)
    r_fin_rej = bus_cmd(primary, "integrate-reject", hid1)
    assert json.loads(r_fin_rej.stdout)["handoff"]["state"] == "rejected"
    assert "src/kernel/k.c" in json.loads((four_repo["state"] / "impossible-os" / "lanes" / "lane-1.json").read_text())["leased_paths"]

    # 2. Historical pre-revert --main-sha ancestor is refused; revert + unrelated edit to same file is ALSO refused.
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/k.c")
    base2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k_feature_702(void) { return 702; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "feature 702")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, base2, h2, prefix="rb2")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "f702").stdout)["handoff"]["handoff_id"]

    bus_cmd(primary, "integrate-begin", hid2)
    git(primary, "merge", "--ff-only", h2)
    old_main_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    # Revert worker commit, then apply an unrelated comment edit to the SAME file so net-diff filenames still contain src/kernel/k.c.
    git(primary, "revert", "--no-edit", h2)
    (primary / "src" / "kernel" / "k.c").write_text("// unrelated main comment\nint k(void) { return 0; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "unrelated k.c comment after revert")
    cur_tip = git(primary, "rev-parse", "HEAD").stdout.strip()

    # Old SHA ancestor of main_ref must be refused (must match current main tip).
    r_old_sha = bus_cmd(primary, "integrate-done", hid2, "--main-sha", old_main_sha, check=False)
    assert r_old_sha.returncode == 2 and "must match current" in r_old_sha.stderr
    # Current tip must ALSO be refused because worker commit was reverted by reverse patch-id / content check despite unrelated edit.
    r_rev_edit = bus_cmd(primary, "integrate-done", hid2, "--main-sha", cur_tip, check=False)
    assert r_rev_edit.returncode == 2 and ("reverted" in r_rev_edit.stderr or "do not survive" in r_rev_edit.stderr)
    # Unrelated main comment commit after reverting h2 has no worker delta overlap, so integrate-reject proceeds without reverting it.
    bus_cmd(primary, "integrate-reject", hid2, "--stage", "verify", "--reason", "reverted")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "poll", "lane-1", "--ack")

    # 3. Hardened Astra receipt verification refuses forged/incomplete manifest rows.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "src/kernel/k.c")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k_real_703(void) { return 703; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "receipt check")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    bad_route = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="brt", route="manual")
    assert bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3, "--astra-receipts", bad_route, "--summary", "x", check=False).returncode == 2
    no_done = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="nod", done_file=False)
    assert bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3, "--astra-receipts", no_done, "--summary", "x", check=False).returncode == 2
    bad_done_rc = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="drc", done_rc="1")
    assert bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3, "--astra-receipts", bad_done_rc, "--summary", "x", check=False).returncode == 2
    trav_manifest = wt1 / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    outside_log = wt1 / "outside.log"
    outside_log.write_text("HIGHEST: none\nTurn completed (rc=0)\n")
    (wt1 / "outside.log.done").write_text("0\n")
    trav_rec = json.loads(json.dumps({
        "jobId": "trav-plan-3", "kind": "plan", "todo": "todo/02-kernel-core/TODO-01-sched.md", "section": 3,
        "base": b3, "head": b3, "worktree_sha256": CLEAN_WORKTREE, "route": "codex-dispatch.sh",
        "done_file": True, "prompt_sha256": "a" * 64, "logFile": "../../outside.log",
        "rc": 0, "pass_checked": True, "highest": "none",
    }))
    trav_manifest.write_text(trav_manifest.read_text() + json.dumps(trav_rec) + "\n")
    r_trav = bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                     "--astra-receipts", "trav-plan-3,nod-round-" + h3[:8], "--summary", "x", check=False)
    assert r_trav.returncode == 2 and "resolves outside" in r_trav.stderr
    outside_log.unlink()
    (wt1 / "outside.log.done").unlink()

    # 4. Worker commit gate: wrong worker checkout, wrong branch, SKIP_LANE_CHECK refusal, and /proc ancestry sticky identity.
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2-lease")
    mm = primary / "todo" / "02-kernel-core" / "TODO-02-mm.md"      # a worker is admitted only to a row main can read
    if not mm.exists():
        mm.write_text("# MM\n\n## 1. One\n\n- [ ] work `user/u.c`\n")
        git(primary, "add", "todo/02-kernel-core/TODO-02-mm.md")
        git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "the mm row")
    bus_cmd(primary, "assign", "lane-2", "--todo", "todo/02-kernel-core/TODO-02-mm.md", "--section", "1", "--paths", "user/u.c")
    # lane-1 worker env trying to commit inside lane-2's checkout must be refused.
    (wt2 / "user" / "u.c").write_text("int u(void) { return 11; }\n")
    git(wt2, "add", "user/u.c")
    r_wrong_worker = subprocess.run(
        ["git", "-C", str(wt2), "commit", "-qm", "cross-worker commit"],
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
        capture_output=True, text=True, timeout=30, creationflags=no_win,
    )
    assert r_wrong_worker.returncode != 0 and "cannot commit in lane-2's checkout" in r_wrong_worker.stderr

    # SKIP_LANE_CHECK=1 cannot waive worker commit checks, even when env vars were unset in a child spawned by a worker!
    (primary / "user" / "u.c").write_text("int u(void) { return 12; }\n")
    git(primary, "add", "user/u.c")
    r_skip_worker = subprocess.run(
        ["bash", "-c", "env -u IMPOSSIBLE_OS_LANE_ROLE -u IMPOSSIBLE_OS_LANE git -C \"$1\" commit -qm blocked-skip; rc=$?; exit $rc", "_", str(primary)],
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1",
             "SKIP_LANE_CHECK": "1", "SKIP_LANE_CHECK_REASON": "attempt bypass"},
        capture_output=True, text=True, timeout=30, creationflags=no_win,
    )
    assert r_skip_worker.returncode != 0 and "SKIP_LANE_CHECK=1 refused" in r_skip_worker.stderr
    git(primary, "reset", "-q", "HEAD", "--", "user/u.c")
    git(primary, "checkout", "--", "user/u.c")

    # Worker checkout on wrong branch must be refused by check-staged.
    git(wt2, "checkout", "-qb", "rogue-branch")
    r_wrong_br = subprocess.run(
        ["python3", str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt2, capture_output=True, text=True, timeout=30, creationflags=no_win,
    )
    assert r_wrong_br.returncode != 0 and "expected 'lane/lane-2'" in r_wrong_br.stderr
    git(wt2, "reset", "-q", "HEAD", "--", "user/u.c")
    git(wt2, "checkout", "--", "user/u.c")
    git(wt2, "checkout", "-q", "lane/lane-2")
    git(wt2, "branch", "-D", "rogue-branch")

    # Process-ancestry check blocks env -u + cd to primary on lane_bus.py, lanes.py clear, and lane.sh send/stop.
    for rel in ("scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py", "scripts/lane_registry.py"):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    r_spoof_bus = subprocess.run(
        ["bash", "-c", f"env -u IMPOSSIBLE_OS_LANE_ROLE -u IMPOSSIBLE_OS_LANE python3 {primary}/scripts/lane_bus.py --repo-root {primary} integrate-begin fakeid; rc=$?; exit $rc"],
        cwd=primary,
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
        capture_output=True, text=True, timeout=30, creationflags=no_win,
    )
    assert r_spoof_bus.returncode == 2 and "refused for lane lane-1" in r_spoof_bus.stderr

    r_spoof_send = subprocess.run(
        ["bash", "-c", f"env -u IMPOSSIBLE_OS_LANE_ROLE -u IMPOSSIBLE_OS_LANE bash {primary}/scripts/lane.sh send lane-2 hi; rc=$?; exit $rc"],
        cwd=primary,
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
        capture_output=True, text=True, timeout=30, creationflags=no_win,
    )
    assert r_spoof_send.returncode == 1 and "worker lanes cannot inject" in r_spoof_send.stderr

    # 5. Interrupted rejection from 'ready' state repairs claim cleanly + bidirectional worker record reconciliation + lossless poll/ack.
    valid_rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="ok3")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", valid_rec3, "--summary", "ok3").stdout)["handoff"]["handoff_id"]
    # Simulate crash right after writing handoffs[hid3].state='rejected' while claim still says state='ready', owner='lane-1'.
    ho_path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    ho_obj = json.loads(ho_path.read_text())
    ho_obj["handoffs"][hid3]["state"] = "rejected"
    ho_obj["handoffs"][hid3]["reject_stage"] = "verify"
    ho_obj["handoffs"][hid3]["reject_reason"] = "crashed mid reject"
    ho_obj["handoffs"][hid3]["reject_seq"] = 4
    ho_obj["handoffs"][hid3]["notified_at"] = None
    ho_path.write_text(json.dumps(ho_obj))

    reap_ready_rej = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(x.get("state") == "interrupted-integrate-reject" for x in reap_ready_rej["stale"])
    claims_obj = json.loads((four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())
    c_key3 = f"todo/02-kernel-core/TODO-01-sched.md {SEC_SIGN}3"
    assert claims_obj["claims"][c_key3]["state"] == "fix-requested"

    # Unsynced worker record (missing leased_paths despite active claim) is rebuilt by reap-stale --apply.
    w1_path = four_repo["state"] / "impossible-os" / "lanes" / "lane-1.json"
    w1_rec = json.loads(w1_path.read_text())
    w1_rec["leased_paths"] = []
    w1_path.write_text(json.dumps(w1_rec))
    reap_sync = json.loads(bus_cmd(primary, "reap-stale", "--apply").stdout)
    assert any(x.get("state") == "unsynced-worker-lease" for x in reap_sync["stale"])
    assert "src/kernel/k.c" in json.loads(w1_path.read_text())["leased_paths"]

    # Lossless poll/ack: poll --ack on broken pipe does NOT lose unread messages; ack --ids acks only named IDs.
    bus_cmd(primary, "poll", "lane-2", "--ack")
    bus_cmd(primary, "message", "main", "--to", "lane-2", "--kind", "steer", "--summary", "stay-unread-1")
    bus_cmd(primary, "message", "main", "--to", "lane-2", "--kind", "steer", "--summary", "stay-unread-2")
    polled = json.loads(bus_cmd(primary, "poll", "lane-2").stdout)
    assert polled["unread_count"] == 2
    first_id = polled["messages"][0]["id"]
    second_id = polled["messages"][1]["id"]
    bus_cmd(primary, "ack", "lane-2", "--ids", first_id)
    polled_after = json.loads(bus_cmd(primary, "poll", "lane-2").stdout)
    assert [m["id"] for m in polled_after["messages"]] == [second_id]

    # Broken stdout pipe during poll --ack leaves remaining message unacked.
    r_pipe = subprocess.run(
        ["bash", "-c", f"python3 {primary}/scripts/lane_bus.py --repo-root {primary} poll lane-2 --ack | false"],
        cwd=primary, capture_output=True, text=True, timeout=15, creationflags=no_win,
    )
    assert r_pipe.returncode != 0
    polled_still = json.loads(bus_cmd(primary, "poll", "lane-2").stdout)
    assert [m["id"] for m in polled_still["messages"]] == [second_id]
    bus_cmd(primary, "release", "lane-1", "--force")
    bus_cmd(primary, "release", "lane-2", "--force")


def test_real_tmux_ownership_refusal_and_pinned_pane_delivery(four_repo, tmp_path):
    if not shutil.which("tmux"):
        return
    primary = four_repo["primary"]
    for rel in ("scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        (primary / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    (primary / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (primary / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    (primary / ".agents").mkdir(exist_ok=True)
    shutil.copy(REPO / ".agents" / "hooks.json", primary / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", primary / ".agents" / "skills.json")

    real_tmux = shutil.which("tmux")
    sock = f"fourlane-pin-{os.getpid()}"
    bindir = tmp_path / "pinbin"
    bindir.mkdir()
    tmux_wrap = bindir / "tmux"
    tmux_wrap.write_text(f"#!/usr/bin/env bash\nexec {real_tmux!r} -L {sock!r} \"$@\"\n")
    tmux_wrap.chmod(0o755)
    # Writer pane echoes stdin lines to a log file so we prove exact pane isolation!
    writer_out = tmp_path / "writer-pane.log"
    op_out = tmp_path / "operator-pane.log"
    agy_echo = bindir / "agy"
    agy_echo.write_text(f"#!/usr/bin/env bash\necho WRITER_READY >> {str(writer_out)!r}\nexec cat >> {str(writer_out)!r}\n")
    agy_echo.chmod(0o755)
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "XDG_STATE_HOME": str(tmp_path / "pin-state"), "LANE_IDLE_SECS": "0",
           "RUN_MAIN_LOCK": str(tmp_path / "pin-main.lock"), "LANE_HEARTBEAT_SECS": "90"}
    env = {k: v for k, v in env.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)

    try:
        # 1. An unmarked session carrying the lane's base name is an operator's: start and stop use their
        #    own recorded sessions and leave it alone.
        run([real_tmux, "-L", sock, "new-session", "-d", "-s", "impossible-os-orchestrator", "sleep 60"], check=True)
        run(["bash", str(primary / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=primary, env=env, check=True)
        run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=primary,
            env={**env, "LANE_STOP_WAIT_SECS": "5"}, check=True)
        assert run([real_tmux, "-L", sock, "has-session", "-t", "=impossible-os-orchestrator"], check=False).returncode == 0
        run([real_tmux, "-L", sock, "kill-session", "-t", "=impossible-os-orchestrator"], check=True)

        # 2. Launch orchestrator normally; open a second pane + switch focus to an operator window pane (`cat >> op_out`).
        run(["bash", str(primary / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=primary, env=env, check=True)
        # The writer's pane is the one the writer registered from inside it (lanes.py lane exec).
        pin_life = life_of(tmp_path / "pin-state", "main")
        writer_pane = pin_life["writer"]["pane"]
        assert writer_pane.startswith("%")

        # Kill background heartbeat session so our manual --once tick controls timing without races, and open extra window/pane.
        w_sess, h_sess = pin_life["writer"]["session"], pin_life["heartbeat"]["session"]
        run([real_tmux, "-L", sock, "kill-session", "-t", f"={h_sess}"], check=True)
        run([real_tmux, "-L", sock, "new-window", "-t", f"={w_sess}:", f"cat >> {str(op_out)!r}"], check=True)
        run([real_tmux, "-L", sock, "split-window", "-t", f"={w_sess}:", f"cat >> {str(op_out)!r}"], check=True)

        # Even while current active window/pane is an operator shell pane, lane.sh send AND heartbeat nudge hit ONLY writer_pane!
        run(["bash", str(primary / "scripts" / "lane.sh"), "send", "orchestrator", "PINNED_STEER_CMD"],
            cwd=primary, env=env, check=True)
        bus_cmd_res = subprocess.run(
            [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
             "message", "main", "--to", "main", "--kind", "note", "--summary", "trigger-nudge"],
            cwd=primary, env=env, capture_output=True, text=True, timeout=15, creationflags=no_win,
        )
        assert bus_cmd_res.returncode == 0, bus_cmd_res.stderr
        subprocess.run(
            ["bash", str(primary / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"],
            cwd=primary, env=env, check=True, timeout=20, creationflags=no_win,
        )
        deadline = time.time() + 5
        w_text = ""
        while time.time() < deadline:
            w_text = writer_out.read_text() if writer_out.exists() else ""
            if "PINNED_STEER_CMD" in w_text and "Check scripts/lane_bus.py poll main --ack" in w_text:
                break
            time.sleep(0.1)
        assert "PINNED_STEER_CMD" in w_text and "Check scripts/lane_bus.py poll main --ack" in w_text, w_text
        assert not op_out.exists() or op_out.read_text() == ""

        # Stop kills the launcher's own recorded session (by name); afterwards attach and send refuse.
        r_stop = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "orchestrator"],
                                cwd=primary, env={**env, "LANE_STOP_WAIT_SECS": "5"}, capture_output=True,
                                text=True, timeout=60, creationflags=no_win)
        assert r_stop.returncode == 0, r_stop.stderr
        assert run([real_tmux, "-L", sock, "has-session", "-t", f"={w_sess}"], check=False).returncode != 0
        for verb in (["attach", "orchestrator"], ["send", "orchestrator", "AFTER_STOP"]):
            r_after = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), *verb], cwd=primary, env=env,
                                     capture_output=True, text=True, timeout=20, creationflags=no_win)
            assert r_after.returncode == 1 and "no running writer" in r_after.stderr, (verb, r_after.stderr)
        assert not op_out.exists() or "AFTER_STOP" not in op_out.read_text()
    finally:
        run([real_tmux, "-L", sock, "kill-server"], check=False)


def test_switching_between_claude_campaign_and_four_gemini_lanes(four_repo, tmp_path, fake_tmux):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)

    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in (
        "scripts/run.sh", "scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py",
        "scripts/review_pin.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh",
        "scripts/overnight/heartbeat.sh", "scripts/overnight/lane-heartbeat.sh",
        "scripts/overnight/integrate.py", "scripts/mechanics.py", "scripts/overnight/verify_tier.py",
    ):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "scripts" / "overnight" / "skill_denies.py").write_text("import sys; sys.exit(0)\n")
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".claude" / "hooks" / "run_phase_guard.py", primary / ".claude" / "hooks" / "run_phase_guard.py")
    (primary / ".claude" / "state").mkdir(parents=True, exist_ok=True)
    (primary / ".agents").mkdir(exist_ok=True)
    shutil.copy(REPO / ".agents" / "hooks.json", primary / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", primary / ".agents" / "skills.json")
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    (primary / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# o\n")
    (primary / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# w\n")
    for wt in (four_repo["lane-1"], four_repo["lane-2"], four_repo["lane-3"]):
        (wt / "scripts").mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / "scripts" / "agy-hook-bridge.py", wt / "scripts" / "agy-hook-bridge.py")
        (wt / ".agents").mkdir(exist_ok=True)
        shutil.copy(REPO / ".agents" / "hooks.json", wt / ".agents" / "hooks.json")
        shutil.copy(REPO / ".agents" / "skills.json", wt / ".agents" / "skills.json")

    bindir = tmp_path / "switch-bin"
    bindir.mkdir()
    for tool in ("clang-19", "nasm", "ld.lld-19", "systemctl"):
        p = bindir / tool
        p.write_text("#!/bin/sh\nexit 0\n")
        p.chmod(0o755)
    shutil.copy(fake_tmux.bindir / "agy", bindir / "claude")      # a single-lane writer that runs until stopped
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
    env = {**env, **fake_tmux.env, "PATH": f"{bindir}:{fake_tmux.env['PATH']}", "RUN_NO_AUTOSTART": "1",
           "RUN_MAIN_LOCK": str(tmp_path / "main.lock")}

    def crash(lane: str) -> None:                     # the lane's writer and heartbeat die; its record stays armed
        life = life_of(four_repo["state"], lane)
        for kind in ("heartbeat", "writer"):
            if (life.get(kind) or {}).get("pid"):
                _kill_group(int(life[kind]["pid"]))

    # 1. Start Gemini worker + orchestrator, verify single-lane run.sh refuses while live or armed.
    run(["bash", str(primary / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=primary, env=env, check=True)
    run(["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-1"], cwd=primary, env=env, check=True)
    r_run_blocked = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_run_blocked.returncode == 2 and "4-lane Gemini lane" in r_run_blocked.stderr, r_run_blocked.stderr

    # Worker active claim without handoff + solo main claim: stopping all Gemini lanes reaps both automatically!
    bus_cmd(primary, "claim-section", "main", "--todo", "todo/08-graphics-ui/TODO-03-ui.md", "--section", "1", "--paths", "docs/other.md")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    # Even if sessions crashed while armed, armed marker blocks run.sh until stopped cleanly.
    crash("main")
    crash("lane-1")
    r_armed_blk = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_armed_blk.returncode == 2 and "still armed" in r_armed_blk.stderr

    run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "all"], cwd=primary, env=env, check=True)
    claims_after_stop = json.loads((four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())["claims"]
    assert claims_after_stop == {}

    # 2. Start single-lane Claude campaign -> blocks BOTH lane.sh start orchestrator and lane.sh start lane-1.
    r_claude_start = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_claude_start.returncode == 0 and "started (claude)" in r_claude_start.stdout
    for lname in ("orchestrator", "lane-1"):
        r_blk_lane = subprocess.run(
            ["bash", str(primary / "scripts" / "lane.sh"), "start", lname],
            cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
        )
        assert r_blk_lane.returncode == 2 and "single-lane" in r_blk_lane.stderr

    # Simulate crashed Claude session leaving sequencer-armed on disk -> still blocks lane.sh until run.sh stop.
    for name in ("impossible-os-run", "impossible-os-heartbeat"):
        run(["tmux", "kill-session", "-t", f"={name}"], cwd=primary, env=env, check=False)
    r_blk_armed_claude = subprocess.run(
        ["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-1"],
        cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_blk_armed_claude.returncode == 2 and "sequencer-armed" in r_blk_armed_claude.stderr
    subprocess.run(["bash", str(primary / "scripts" / "run.sh"), "stop"], cwd=primary, env=env, check=True, creationflags=no_win)

    # 3. Queued ready worker handoff from Gemini protects its paths during Claude campaign, while unfinished integrating blocks run.sh.
    run(["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-1"], cwd=primary, env=env, check=True)
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/k.c")
    b_sw = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k_sw(void) { return 888; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "queued across mode switch")
    h_sw = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_sw = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, b_sw, h_sw, prefix="sw")
    hid_sw = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b_sw, "--head", h_sw,
                               "--astra-receipts", rec_sw, "--summary", "sw").stdout)["handoff"]["handoff_id"]

    # If orchestrator started integrating without finishing, run.sh refuses to start on main.
    bus_cmd(primary, "integrate-begin", hid_sw)
    run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "all"], cwd=primary, env=env, check=True)
    r_mid_int = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_mid_int.returncode == 2 and "unfinished 4-lane Gemini handoff" in r_mid_int.stderr

    # Restore queued 'ready' state before Claude campaign starts -> Claude starts with advisory note & protects src/kernel/k.c!
    ho_path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    ho_data = json.loads(ho_path.read_text())
    ho_data["handoffs"][hid_sw]["state"] = "ready"
    ho_data["handoffs"][hid_sw].pop("pre_integration_main_sha", None)
    ho_path.write_text(json.dumps(ho_data))
    claims_path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json"
    cl_data = json.loads(claims_path.read_text())
    c_sw_key = f"todo/02-kernel-core/TODO-01-sched.md {SEC_SIGN}2"
    cl_data["claims"][c_sw_key]["owner"] = "lane-1"
    cl_data["claims"][c_sw_key]["state"] = "ready"
    claims_path.write_text(json.dumps(cl_data))

    r_claude_adv = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env=env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_claude_adv.returncode == 0 and "queued 4-lane Gemini handoff" in r_claude_adv.stdout

    # Claude campaign cannot stomp queued worker file, but CAN commit unrelated user/u.c on main!
    assert hooked_commit(hooks, primary, "src/kernel/k.c", "int k(void) { return 1; }\n").returncode != 0
    git(primary, "reset", "-q", "HEAD", "--", "src/kernel/k.c")
    git(primary, "checkout", "--", "src/kernel/k.c")
    assert hooked_commit(hooks, primary, "user/u.c", "int u(void) { return 901; }\n").returncode == 0
    subprocess.run(["bash", str(primary / "scripts" / "run.sh"), "stop"], cwd=primary, env=env, check=True, creationflags=no_win)

    # Switch back to 4-lane Gemini -> cherry-pick queued handoff onto Claude's new main & fast-forward idle worker onto it!
    run(["bash", str(primary / "scripts" / "lane.sh"), "start", "all"], cwd=primary, env=env, check=True)
    bus_cmd(primary, "integrate-begin", hid_sw)
    git(primary, "cherry-pick", f"{b_sw}..{h_sw}")
    final_main = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-done", hid_sw, "--main-sha", final_main)
    # Idle worker lane-2 fast-forwards onto Claude's + queued commit automatically on claim-section!
    bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/08-graphics-ui/TODO-03-ui.md", "--section", "1", "--paths", "docs/other.md")
    assert git(four_repo["lane-2"], "merge-base", "--is-ancestor", final_main, "HEAD", check=False).returncode == 0
    bus_cmd(primary, "release", "lane-2", "--force")
    run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "all"], cwd=primary, env=env, check=True)

    # 4. A main lane configured with engine "claude" is the single-lane runner's: lane.sh hands it to the
    #    real run.sh (which takes the main-runner lock itself) and records no four-lane state for it.
    lanes_toml = primary / ".conclave" / "lanes.toml"
    four_lane_map = lanes_toml.read_text()
    a = four_lane_map.index("[lane.main]")
    b = four_lane_map.index("engine", a)
    # A stop after the map changed still stops a four-lane orchestrator started under the old map.
    run(["bash", str(primary / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=primary, env=env, check=True)
    old_life = life_of(four_repo["state"], "main")
    lanes_toml.write_text(four_lane_map[:b] + four_lane_map[b:].replace('engine = "agy"', 'engine = "claude"', 1))
    r_mapstop = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=primary,
                               env=env, capture_output=True, text=True, timeout=60, creationflags=no_win)
    assert r_mapstop.returncode == 0, r_mapstop.stderr
    for kind in ("writer", "heartbeat"):
        pid = old_life[kind]["pid"]
        assert not Path(f"/proc/{pid}").exists() or Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z", kind
    assert not life_of(four_repo["state"], "main").get("writer")
    # The handoff names its engine: a persisted agy choice from an earlier single-lane run does not win.
    (primary / ".claude" / "state" / "run-engine").write_text("agy\n")
    try:
        r_claude_lane = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=primary,
                                       env=env, capture_output=True, text=True, timeout=60, creationflags=no_win)
        assert r_claude_lane.returncode == 0 and "started (claude)" in r_claude_lane.stdout, r_claude_lane.stdout + r_claude_lane.stderr
        assert not life_of(four_repo["state"], "main").get("armed")
        assert (primary / ".claude" / "state" / "sequencer-armed").exists()
        # Section 79: with the claude runner as Orchestrator a worker starts beside it (it refused before).
        r_w = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-1"], cwd=primary,
                             env=env, capture_output=True, text=True, timeout=60, creationflags=no_win)
        assert r_w.returncode == 0, r_w.stderr
        r_stop_claude = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=primary,
                                       env=env, capture_output=True, text=True, timeout=60, creationflags=no_win)
        assert r_stop_claude.returncode == 0, r_stop_claude.stderr
        assert not (primary / ".claude" / "state" / "sequencer-armed").exists()
        # A worker refuses to start while the runner is down...
        run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=primary, env=env, check=True)
        r_w_down = subprocess.run(["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-2"], cwd=primary,
                                  env=env, capture_output=True, text=True, timeout=60, creationflags=no_win)
        assert r_w_down.returncode == 2 and "not live" in r_w_down.stderr, r_w_down.stderr
        # ...and the runner starts beside a live worker: only a four-lane writer for main conflicts.
        run(["bash", str(primary / "scripts" / "run.sh"), "start"], cwd=primary, env=env, check=True)
        run(["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-1"], cwd=primary, env=env, check=True)
        subprocess.run(["bash", str(primary / "scripts" / "run.sh"), "stop"], cwd=primary, env=env, check=True,
                       creationflags=no_win)
        r_run_beside = subprocess.run(["bash", str(primary / "scripts" / "run.sh"), "start"], cwd=primary, env=env,
                                      capture_output=True, text=True, timeout=60, creationflags=no_win)
        assert r_run_beside.returncode == 0, r_run_beside.stderr
        run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "all"], cwd=primary, env=env, check=True)
    finally:
        lanes_toml.write_text(four_lane_map)


def test_the_claude_runner_starts_again_over_a_landing_it_left_unfinished(four_repo, tmp_path):
    """The Orchestrator is what finishes a landing, so one it died in must not keep it (or its heartbeat) down."""
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    primary = four_repo["primary"]
    shutil.copy(REPO / "scripts" / "overnight" / "run-common.sh", primary / "scripts" / "overnight" / "run-common.sh")
    bus = four_repo["state"] / "impossible-os" / "lanes" / "bus"
    bus.mkdir(parents=True, exist_ok=True)
    lanes_toml = primary / ".conclave" / "lanes.toml"
    agy_map = lanes_toml.read_text()
    a = agy_map.index("[lane.main]")
    b = agy_map.index("engine", a)
    claude_map = agy_map[:b] + agy_map[b:].replace('engine = "agy"', 'engine = "claude"', 1)
    env = {**os.environ, "RUN_MAIN_LOCK": str(tmp_path / "main.lock")}

    def check() -> subprocess.CompletedProcess:
        return subprocess.run(["bash", "-c", ". scripts/overnight/run-common.sh && run_check_four_lane_conflict"],
                              cwd=primary, env=env, capture_output=True, text=True, timeout=60, creationflags=no_win)

    for state in ("integrating", "rolling-back"):
        (bus / "handoffs.json").write_text(json.dumps({"handoffs": {"h1": {"handoff_id": "h1", "state": state}}}))
        lanes_toml.write_text(claude_map)
        r = check()
        assert r.returncode == 0 and f"handoff 'h1' is {state}" in r.stdout, (state, r.stdout, r.stderr)
        lanes_toml.write_text(agy_map)               # a separate four-lane orchestrator owns the landing: still refused
        r = check()
        assert r.returncode == 2 and "unfinished 4-lane Gemini handoff" in r.stderr, (state, r.stdout, r.stderr)


def test_codex_re_review_ten_p2_fixes(four_repo, tmp_path):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    wt2 = four_repo["lane-2"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    git(wt2, "config", "core.hooksPath", str(hooks))
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in (
        "scripts/run.sh", "scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py",
        "scripts/review_pin.py", "scripts/agy-hook-bridge.py",
        "scripts/overnight/run-common.sh", "scripts/overnight/heartbeat.sh", "scripts/overnight/lane-heartbeat.sh",
    ):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "scripts" / "overnight" / "skill_denies.py").write_text("import sys; sys.exit(0)\n")
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".claude" / "hooks" / "run_phase_guard.py", primary / ".claude" / "hooks" / "run_phase_guard.py")
    (primary / ".claude" / "state").mkdir(parents=True, exist_ok=True)

    # 1. Quoted pre-header HIGHEST: P1 is ignored when final response has `- HIGHEST: none`; missing header fails.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "p2")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("// worker comment\nint k_func(void) { return 42; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker functional commit")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, b1, h1, prefix="qte")
    reviews_dir = wt1 / ".claude" / "overnight" / "reviews"
    for pid_name in rec1.split(","):
        lp = reviews_dir / f"{pid_name}.log"
        lp.write_text("Prompt quote:\nHIGHEST: P1\n# Codex Adversarial Review\n- HIGHEST: none\nTurn completed (rc=0)\n")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "qte").stdout)["handoff"]["handoff_id"]
    for pid_name in rec1.split(","):
        lp = reviews_dir / f"{pid_name}.log"
        lp.write_text("- HIGHEST: none\nTurn completed (rc=0)\n")  # missing header
    assert bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                   "--astra-receipts", rec1, "--summary", "nohdr", check=False).returncode == 2

    # 2. integrate-record rejects unrelated intervening main commit; release refuses rolling-back; pre-record crash auto-discovered.
    bus_cmd(primary, "integrate-begin", hid1)
    (primary / "docs" / "other.md").write_text("# Unrelated main commit\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "unrelated main before apply")
    unrel_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert bus_cmd(primary, "integrate-record", hid1, "--shas", unrel_sha, check=False).returncode == 2

    git(primary, "cherry-pick", f"{b1}..{h1}")
    cp_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    # Even BEFORE integrate-record runs, integrate-reject refuses un-reverted auto-discovered cherry-pick and integrate-rollback-begin discovers it!
    assert bus_cmd(primary, "integrate-reject", hid1, "--stage", "verify", "--reason", "fail", check=False).returncode == 2
    rb = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "fail").stdout)
    assert cp_sha in rb["integrated_shas"]
    # Ordinary release main without --force refuses rolling-back claim.
    assert bus_cmd(primary, "release", "main", check=False).returncode == 2

    # Partial loss check (before reverting): deleting worker functional line while keeping worker comment is refused by integrate-done!
    git(primary, "revert", "--no-edit", cp_sha)
    # Put back only comment via new commit on fake integrating state check -> test in fresh handoff below, finish reject cleanly first.
    bus_cmd(primary, "integrate-reject", hid1)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3. Partial loss + chmod mode-only change verification on integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/k.c")
    b2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("// worker note survives\nint critical_fn(void) { return 99; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "critical fn")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, b2, h2, prefix="p2f")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "p2f").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2)
    git(primary, "merge", "--ff-only", h2)
    (primary / "src" / "kernel" / "k.c").write_text("// worker note survives\nint k(void) { return 0; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "drop functional line keep comment")
    partial_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_part = bus_cmd(primary, "integrate-done", hid2, "--main-sha", partial_tip, check=False)
    assert_landing_refused(r_part)
    rb2 = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2, "--stage", "verify", "--reason", "partial loss").stdout)
    assert h2 in rb2["integrated_shas"]
    if partial_tip not in rb2["integrated_shas"]:
        git(primary, "revert", "--no-edit", partial_tip)
    for sha in reversed(rb2["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid2)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # Mode-only chmod +x change passes _verify_landing_in_main cleanly.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "scripts/lint.sh")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "scripts" / "lint.sh").chmod(0o644)
    git(wt1, "add", "scripts/lint.sh")
    git(wt1, "commit", "-qm", "mode change")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="mod")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", rec3, "--summary", "mod").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid3)
    git(primary, "merge", "--ff-only", h3)
    bus_cmd(primary, "integrate-done", hid3, "--main-sha", git(primary, "rev-parse", "HEAD").stdout.strip())
    bus_cmd(primary, "poll", "lane-1", "--ack")
    git(wt1, "reset", "-q", "--hard", "main")

    # 4. Outermost worker ancestry overrides spoofed child IMPOSSIBLE_OS_LANE=lane-2, and pre-push blocks worker descendant in primary.
    (wt2 / "user" / "u.c").write_text("int u(void) { return 301; }\n")
    git(wt2, "add", "user/u.c")
    r_spoof_lane = subprocess.run(
        ["bash", "-c", f"IMPOSSIBLE_OS_LANE=lane-2 python3 {primary}/scripts/lanes.py check-staged; rc=$?; exit $rc"],
        cwd=wt2,
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_spoof_lane.returncode != 0 and "lane-1" in r_spoof_lane.stderr and "lane-2's checkout" in r_spoof_lane.stderr
    git(wt2, "reset", "-q", "HEAD", "--", "user/u.c")
    git(wt2, "checkout", "--", "user/u.c")

    remote = tmp_path / "bare.git"
    subprocess.run(["git", "init", "--bare", "-q", str(remote)], check=True)
    r_push_anc = subprocess.run(
        ["bash", "-c", f"env -u IMPOSSIBLE_OS_LANE_ROLE -u IMPOSSIBLE_OS_LANE git -C {primary} push {remote} main; rc=$?; exit $rc"],
        cwd=primary,
        env={**os.environ, "IMPOSSIBLE_OS_LANE_ROLE": "worker", "IMPOSSIBLE_OS_LANE": "lane-1"},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_push_anc.returncode != 0 and "worker lanes never push" in r_push_anc.stderr

    # 5. Damaged claims.json inside worker checkout still refuses SKIP_LANE_CHECK=1.
    claims_path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json"
    saved_claims = claims_path.read_text()
    claims_path.write_text("{corrupt")
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 55; }\n")
    git(wt1, "add", "src/kernel/k.c")
    r_dmg_skip = subprocess.run(
        ["python3", str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt1,
        env={**os.environ, "SKIP_LANE_CHECK": "1", "SKIP_LANE_CHECK_REASON": "operator inside worker"},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_dmg_skip.returncode == 2 and "SKIP_LANE_CHECK=1 refused" in r_dmg_skip.stderr
    git(wt1, "reset", "-q", "HEAD", "--", "src/kernel/k.c")
    git(wt1, "checkout", "--", "src/kernel/k.c")

    # 6. Inactive lane.sh stop does NOT clear sequencer-run.json while Claude run is active; corrupt handoffs.json blocks run.sh start.
    claims_path.write_text(saved_claims)
    seq_json = primary / ".claude" / "state" / "sequencer-run.json"
    seq_json.write_text('{"active": true, "phase": "SECTIONS"}\n')
    (primary / ".claude" / "state" / "sequencer-armed").write_text("now\n")
    bindir = tmp_path / "p2bin"
    bindir.mkdir()
    for tool in ("claude", "clang-19", "nasm", "ld.lld-19", "systemctl"):
        p = bindir / tool
        p.write_text("#!/bin/sh\nexit 0\n")
        p.chmod(0o755)
    (bindir / "tmux").write_text('#!/bin/bash\n[ "$1" = has-session ] && exit 1\nexit 0\n')
    (bindir / "tmux").chmod(0o755)
    env_p2 = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "RUN_NO_AUTOSTART": "1"}
    run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "all"], cwd=primary, env=env_p2, check=True)
    assert '"active": true' in seq_json.read_text()

    (primary / ".claude" / "state" / "sequencer-armed").unlink()
    ho_path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    ho_path.write_text("{corrupt")
    r_bad_ho = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env={**env_p2, "RUN_MAIN_LOCK": str(tmp_path / "p2.lock")},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_bad_ho.returncode == 2 and "REFUSED" in r_bad_ho.stderr


def test_codex_re_review_seven_p2_fixes(four_repo, tmp_path):
    import fcntl

    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in (
        "scripts/run.sh", "scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py",
        "scripts/review_pin.py", "scripts/agy-hook-bridge.py",
        "scripts/overnight/run-common.sh", "scripts/overnight/heartbeat.sh", "scripts/overnight/lane-heartbeat.sh",
    ):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "scripts" / "overnight" / "skill_denies.py").write_text("import sys; sys.exit(0)\n")
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".claude" / "hooks" / "run_phase_guard.py", primary / ".claude" / "hooks" / "run_phase_guard.py")
    (primary / ".claude" / "state").mkdir(parents=True, exist_ok=True)
    git(primary, "add", "scripts/lint.sh")
    if git(primary, "diff", "--cached", "--quiet", check=False).returncode != 0:
        git(primary, "commit", "-qm", "sync lint mode")
    git(wt1, "reset", "-q", "--hard", "main")

    # 1a & 1b. integrate-record --adapted refuses generated-only commits; pre-record adapted commit auto-discovered & reverted.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "p2b")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "4", "--paths", "src/kernel/k.c")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 41; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker 41")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 4, b1, h1, prefix="adp")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "adp").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1)

    (primary / "README.md").write_text("# Generated Only\n")
    git(primary, "add", "README.md")
    git(primary, "commit", "-qm", "generated only")
    gen_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_gen = bus_cmd(primary, "integrate-record", hid1, "--shas", gen_sha, "--adapted", check=False)
    assert r_gen.returncode == 2 and "touches only generated paths" in r_gen.stderr
    git(primary, "reset", "-q", "--hard", "HEAD^")

    (primary / "src" / "kernel" / "k.c").write_text("// conflict adapted\nint k(void) { return 41; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "adapted landing")
    adapted_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert bus_cmd(primary, "integrate-reject", hid1, "--stage", "verify", "--reason", "adapted fail", check=False).returncode == 2
    rb1 = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "adapted fail").stdout)
    assert adapted_sha in rb1["integrated_shas"]
    git(primary, "revert", "--no-edit", adapted_sha)
    bus_cmd(primary, "integrate-reject", hid1)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3a. Worker mode-change restoration when content also changed is refused by integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "5", "--paths", "scripts/lint.sh")
    b2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "scripts" / "lint.sh").write_text("#!/bin/sh\necho mod\nexit 0\n")
    (wt1 / "scripts" / "lint.sh").chmod(0o644)
    git(wt1, "add", "scripts/lint.sh")
    git(wt1, "commit", "-qm", "content plus mode")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 5, b2, h2, prefix="mch")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "mch").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2)
    git(primary, "merge", "--ff-only", h2)
    (primary / "scripts" / "lint.sh").chmod(0o755)
    git(primary, "add", "scripts/lint.sh")
    git(primary, "commit", "-qm", "restore chmod while keeping content")
    restored_mode_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_mod = bus_cmd(primary, "integrate-done", hid2, "--main-sha", restored_mode_sha, check=False)
    assert r_mod.returncode == 2 and "worker mode" in r_mod.stderr
    rb2 = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2, "--stage", "verify", "--reason", "mode lost").stdout)
    assert h2 in rb2["integrated_shas"]
    if restored_mode_sha not in rb2["integrated_shas"]:
        git(primary, "revert", "--no-edit", restored_mode_sha)
    for sha in reversed(rb2["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid2)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3b. Repeated-line deletion restoration and duplicate-addition loss are refused by integrate-done.
    (primary / "src" / "kernel" / "k.c").write_text("int dup(void);\nint dup(void);\nint base(void) { return 0; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup dup lines")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "6", "--paths", "src/kernel/k.c")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text(
        "int dup(void);\nint twice(void);\nint twice(void);\nint extra_fn(void) { return 7; }\nint base(void) { return 0; }\n"
    )
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "del one dup add two twice")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 6, b3, h3, prefix="dup")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", rec3, "--summary", "dup").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid3)
    git(primary, "merge", "--ff-only", h3)
    (primary / "src" / "kernel" / "k.c").write_text(
        "int dup(void);\nint dup(void);\nint twice(void);\nint twice(void);\nint extra_fn(void) { return 7; }\nint base(void) { return 0; }\n"
    )
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "restore deleted dup copy")
    dup_del_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_del = bus_cmd(primary, "integrate-done", hid3, "--main-sha", dup_del_tip, check=False)
    assert_landing_refused(r_del)

    (primary / "src" / "kernel" / "k.c").write_text(
        "int dup(void);\nint twice(void);\nint extra_fn(void) { return 7; }\nint base(void) { return 0; }\n"
    )
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "drop one added twice copy")
    dup_add_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_add = bus_cmd(primary, "integrate-done", hid3, "--main-sha", dup_add_tip, check=False)
    assert_landing_refused(r_add)
    rb3 = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid3, "--stage", "verify", "--reason", "dup revert").stdout)
    assert h3 in rb3["integrated_shas"]
    for sha in (dup_add_tip, dup_del_tip, h3):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid3)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 5. Deleting or breaking staged .conclave/lanes.toml inside a worker checkout still refuses SKIP_LANE_CHECK=1.
    git(wt1, "rm", "-q", "--", ".conclave/lanes.toml")
    skip_env = {**os.environ, "SKIP_LANE_CHECK": "1", "SKIP_LANE_CHECK_REASON": "bypass test"}
    r_rm_map = subprocess.run(
        ["python3", str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt1, env=skip_env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_rm_map.returncode == 2 and "SKIP_LANE_CHECK=1 refused" in r_rm_map.stderr
    git(wt1, "reset", "-q", "HEAD", "--", ".conclave/lanes.toml")
    git(wt1, "checkout", "--", ".conclave/lanes.toml")

    (wt1 / ".conclave" / "lanes.toml").write_text("broken toml === [\n")
    git(wt1, "add", ".conclave/lanes.toml")
    r_bad_map = subprocess.run(
        ["python3", str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt1, env=skip_env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_bad_map.returncode == 2 and "SKIP_LANE_CHECK=1 refused" in r_bad_map.stderr
    git(wt1, "reset", "-q", "HEAD", "--", ".conclave/lanes.toml")
    git(wt1, "checkout", "--", ".conclave/lanes.toml")

    # 10. Corrupt/unreadable or non-string common_dir in bus/repo.json fails closed; foreign valid common_dir returns 0.
    repo_json = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "repo.json"
    saved_repo_json = repo_json.read_text() if repo_json.exists() else ""
    bindir = tmp_path / "p2b_bin"
    bindir.mkdir()
    for tool in ("claude", "clang-19", "nasm", "ld.lld-19", "systemctl"):
        tp = bindir / tool
        tp.write_text("#!/bin/sh\nexit 0\n")
        tp.chmod(0o755)
    (bindir / "tmux").write_text('#!/bin/bash\n[ "$1" = has-session ] && exit 1\nexit 0\n')
    (bindir / "tmux").chmod(0o755)
    base_env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "RUN_NO_AUTOSTART": "1"}

    repo_json.write_text("{corrupt")
    r_corrupt_repo = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env={**base_env, "RUN_MAIN_LOCK": str(tmp_path / "c1.lock")},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_corrupt_repo.returncode == 2 and "REFUSED: unreadable 4-lane bus repo marker" in r_corrupt_repo.stderr

    repo_json.write_text(json.dumps({"common_dir": {"nested": "bad"}}))
    r_nonstr_repo = subprocess.run(
        ["bash", str(primary / "scripts" / "run.sh"), "start"],
        cwd=primary, env={**base_env, "RUN_MAIN_LOCK": str(tmp_path / "c2.lock")},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_nonstr_repo.returncode == 2 and "common_dir must be a non-empty string" in r_nonstr_repo.stderr

    repo_json.write_text(json.dumps({"common_dir": "/tmp/foreign-other-repo/.git"}))
    r_foreign = subprocess.run(
        ["bash", "-c", ". scripts/overnight/run-common.sh && run_check_four_lane_conflict"],
        cwd=primary, env=base_env, capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_foreign.returncode == 0
    if saved_repo_json:
        repo_json.write_text(saved_repo_json)
    else:
        repo_json.unlink()

    # 9. lane.sh stop main acquires RUN_MAIN_LOCK so it serializes against run.sh start.
    main_lock = tmp_path / "main_stop.lock"
    with open(main_lock, "w", encoding="utf-8") as lf:
        fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
        stop_proc = subprocess.Popen(
            ["bash", str(primary / "scripts" / "lane.sh"), "stop", "main"],
            cwd=primary, env={**base_env, "RUN_MAIN_LOCK": str(main_lock)},
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, creationflags=no_win,
        )
        time.sleep(0.35)
        assert stop_proc.poll() is None, "lane.sh stop main must block while RUN_MAIN_LOCK is held"
        fcntl.flock(lf.fileno(), fcntl.LOCK_UN)
    out_s, err_s = stop_proc.communicate(timeout=20)
    assert stop_proc.returncode == 0, (out_s, err_s)


def test_codex_re_review_round_five_edge_cases(four_repo, tmp_path):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    for rel in ("scripts/lane_bus.py", "scripts/lanes.py", "scripts/review_pin.py", "scripts/staged_dash_check.py"):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "src" / "kernel" / "b.c").write_text("int b(void) { return 0; }\n")
    git(primary, "add", "src/kernel/b.c")
    git(primary, "commit", "-qm", "add kernel/b.c")
    git(wt1, "reset", "-q", "--hard", "main")

    # 1 & 2. Directory lease src/kernel/ + README.md: unrelated src/kernel/b.c edit and generated README.md are NOT discovered as landings,
    # and integrate-record --adapted refuses README.md even if leased directly.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "r5")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "7",
            "--paths", "src/kernel/,README.md")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k_r5(void) { return 5; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker k.c")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 7, b1, h1, prefix="r5a")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "r5a").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1)

    (primary / "README.md").write_text("# Generated inside lease\n")
    git(primary, "add", "README.md")
    git(primary, "commit", "-qm", "generated inside lease")
    gen_leased_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_gl = bus_cmd(primary, "integrate-record", hid1, "--shas", gen_leased_sha, "--adapted", check=False)
    assert r_gl.returncode == 2 and "touches only generated paths" in r_gl.stderr

    (primary / "src" / "kernel" / "b.c").write_text("int b(void) { return 1; }\n")
    git(primary, "add", "src/kernel/b.c")
    git(primary, "commit", "-qm", "unrelated kernel b.c edit")
    rb_unrel = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "none").stdout)
    assert rb_unrel["integrated_shas"] == []
    bus_cmd(primary, "integrate-reject", hid1)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3. --adapted landing losing chmod +x bit is still refused by integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "8",
            "--paths", "scripts/lint.sh")
    b2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "scripts" / "lint.sh").write_text("#!/bin/sh\necho r5\nexit 0\n")
    (wt1 / "scripts" / "lint.sh").chmod(0o644)
    git(wt1, "add", "scripts/lint.sh")
    git(wt1, "commit", "-qm", "worker mode r5")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 8, b2, h2, prefix="r5m")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "r5m").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2)
    (primary / "scripts" / "lint.sh").write_text("#!/bin/sh\necho adapted r5\nexit 0\n")
    (primary / "scripts" / "lint.sh").chmod(0o755)
    git(primary, "add", "scripts/lint.sh")
    git(primary, "commit", "-qm", "adapted content without mode")
    adp_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid2, "--shas", adp_sha, "--adapted")
    r_adp_mode = bus_cmd(primary, "integrate-done", hid2, "--main-sha", adp_sha, "--adapted", check=False)
    assert r_adp_mode.returncode == 2 and "worker mode" in r_adp_mode.stderr
    rb_m = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2, "--stage", "verify", "--reason", "mode").stdout)
    for sha in reversed(rb_m["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid2)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 4. Markdown '---' separator deleted and restored is caught despite diff '----' header similarity.
    (primary / "docs" / "other.md").write_text("---\n---\nkeep\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "setup md rules")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/08-graphics-ui/TODO-03-ui.md", "--section", "2", "--paths", "docs/other.md")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "docs" / "other.md").write_text("---\nnew heading\nkeep\n")
    git(wt1, "add", "docs/other.md")
    git(wt1, "commit", "-qm", "delete one md rule")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/08-graphics-ui/TODO-03-ui.md", 2, b3, h3, prefix="r5d")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", rec3, "--summary", "r5d").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid3)
    git(primary, "merge", "--ff-only", h3)
    (primary / "docs" / "other.md").write_text("---\n---\nnew heading\nkeep\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "restore deleted md rule")
    md_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_md = bus_cmd(primary, "integrate-done", hid3, "--main-sha", md_tip, check=False)
    assert_landing_refused(r_md)
    rb_d = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid3, "--stage", "verify", "--reason", "md").stdout)
    if md_tip not in rb_d["integrated_shas"]:
        git(primary, "revert", "--no-edit", md_tip)
    for sha in reversed(rb_d["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid3)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 5. Even when BOTH committed HEAD map and working-tree map are malformed inside wt1, SKIP_LANE_CHECK=1 is refused.
    toml_p = wt1 / ".conclave" / "lanes.toml"
    saved_toml = toml_p.read_text()
    toml_p.write_text("broken head map [\n")
    git(wt1, "add", ".conclave/lanes.toml")
    # Simulate an already-broken HEAD map in wt1 (fixture setup without invoking the pre-commit hook).
    run([*GIT, "-C", str(wt1), "-c", "core.hooksPath=/nonexistent", "commit", "-qm", "broken head"], check=True)
    toml_p.write_text("broken working map [\n")
    git(wt1, "add", ".conclave/lanes.toml")
    r_both_bad = subprocess.run(
        ["python3", str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt1,
        env={**os.environ, "SKIP_LANE_CHECK": "1", "SKIP_LANE_CHECK_REASON": "attended worker"},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_both_bad.returncode == 2 and "SKIP_LANE_CHECK=1 refused" in r_both_bad.stderr
    toml_p.write_text(saved_toml)
    git(wt1, "reset", "-q", "--hard", "main")


def test_codex_re_review_round_six_edge_cases(four_repo, tmp_path):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    for rel in ("scripts/lane_bus.py", "scripts/lanes.py", "scripts/review_pin.py", "scripts/staged_dash_check.py"):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "src" / "kernel" / "k.c").write_text("int k_top(void) { return 1; }\nvoid seq_a(void);\nvoid seq_b(void);\nint k_bot(void) { return 2; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup r6")
    git(wt1, "reset", "-q", "--hard", "main")

    # 1. Unrelated main commit editing a DIFFERENT function in the SAME file k.c is NOT auto-discovered for rollback.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "r6")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "9", "--paths", "src/kernel/k.c")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k_top(void) { return 99; }\nvoid seq_a(void);\nvoid seq_b(void);\nint k_bot(void) { return 2; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker k_top")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 9, b1, h1, prefix="r6u")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "r6u").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1)
    (primary / "src" / "kernel" / "k.c").write_text("int k_top(void) { return 1; }\nvoid seq_a(void);\nvoid seq_b(void);\nint k_bot(void) { return 200; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "unrelated main k_bot in same file")
    rb_same = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "unrelated").stdout)
    assert rb_same["integrated_shas"] == []
    bus_cmd(primary, "integrate-reject", hid1)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2. --adapted landing that DELETES a file the worker edited is refused by integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "10", "--paths", "user/u.c")
    b2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "user" / "u.c").write_text("int u(void) { return 610; }\n")
    git(wt1, "add", "user/u.c")
    git(wt1, "commit", "-qm", "worker edit u.c")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 10, b2, h2, prefix="r6d")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "r6d").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2)
    git(primary, "rm", "-q", "user/u.c")
    git(primary, "commit", "-qm", "adapted deletion of u.c")
    del_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid2, "--shas", del_sha, "--adapted")
    r_adp_del = bus_cmd(primary, "integrate-done", hid2, "--main-sha", del_sha, "--adapted", check=False)
    assert r_adp_del.returncode == 2 and "was deleted on" in r_adp_del.stderr
    rb_del = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2, "--stage", "verify", "--reason", "del").stdout)
    for sha in reversed(rb_del["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid2)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3. Lost line reorder + unrelated comment commit on main is refused by integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "11", "--paths", "src/kernel/k.c")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k_top(void) { return 1; }\nvoid seq_b(void);\nvoid seq_a(void);\nint k_bot(void) { return 200; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker swap seq_b before seq_a")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 11, b3, h3, prefix="r6r")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", rec3, "--summary", "r6r").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid3)
    git(primary, "merge", "--ff-only", h3)
    (primary / "src" / "kernel" / "k.c").write_text("// comment after unswap\nint k_top(void) { return 1; }\nvoid seq_a(void);\nvoid seq_b(void);\nint k_bot(void) { return 200; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "restore order with comment")
    unswap_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_ro = bus_cmd(primary, "integrate-done", hid3, "--main-sha", unswap_sha, check=False)
    assert_landing_refused(r_ro)
    rb_ro = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid3, "--stage", "verify", "--reason", "reorder").stdout)
    if unswap_sha not in rb_ro["integrated_shas"]:
        git(primary, "revert", "--no-edit", unswap_sha)
    for sha in reversed(rb_ro["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid3)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 4. Separate git metadata directory directly inside checkout (<toplevel>/.git-metadata + .git pointer) is NOT primary -> refuses SKIP_LANE_CHECK=1.
    sep_root = tmp_path / "sep_checkout"
    sep_git = sep_root / ".git-metadata"
    sep_root.mkdir()
    run([*GIT, "clone", "-q", "--no-hardlinks", f"--separate-git-dir={sep_git}", str(primary), str(sep_root)], check=True)
    toml_sep = sep_root / ".conclave" / "lanes.toml"
    toml_sep.write_text("broken sep map [\n")
    git(sep_root, "add", ".conclave/lanes.toml")
    r_sep = subprocess.run(
        ["python3", str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=sep_root,
        env={**os.environ, "SKIP_LANE_CHECK": "1", "SKIP_LANE_CHECK_REASON": "sep bypass"},
        capture_output=True, text=True, timeout=20, creationflags=no_win,
    )
    assert r_sep.returncode == 2 and "SKIP_LANE_CHECK=1 refused" in r_sep.stderr


def test_codex_re_review_round_seven_edge_cases(four_repo, tmp_path):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    for rel in ("scripts/lane_bus.py", "scripts/lanes.py", "scripts/review_pin.py", "scripts/staged_dash_check.py"):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    base_src = "int top(void)\n{\n    return 0;\n}\nint bottom(void)\n{\n    return 0;\n}\n"
    (primary / "src" / "kernel" / "k.c").write_text(base_src)
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("# Sched\n\n## 1. One\n\n- [ ] work\n")
    git(primary, "add", "src/kernel/k.c", "todo/02-kernel-core/TODO-01-sched.md")
    git(primary, "commit", "-qm", "setup r7")
    git(wt1, "reset", "-q", "--hard", "main")

    # 1. Shared added AND deleted identical Allman-brace bodies ('{\n    return 1;\n}' / '{\n    return 0;\n}') in bottom() vs top()
    #    do NOT collide in rollback discovery; meanwhile an adapted split deletion-only commit in the worker's own region IS discovered.
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "r7")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int top(void)\n{\n    return 1;\n}\nint bottom(void)\n{\n    return 0;\n}\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker top return 1")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, b1, h1, prefix="r7u")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "r7u").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1)
    (primary / "src" / "kernel" / "k.c").write_text(
        "int top(void)\n{\n    return 0;\n}\nint bottom(void)\n{\n    return 1;\n}\n"
    )
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "unrelated bottom return 1")
    rb_bot = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "unrelated").stdout)
    assert rb_bot["integrated_shas"] == []
    bus_cmd(primary, "integrate-reject", hid1)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 1b. Split adapted deletion-only commit when worker deleted one line and added another elsewhere is discovered.
    (primary / "src" / "kernel" / "k.c").write_text("A_hdr\ndel_me\nmid\nadd_here\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup split del")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/k.c")
    b1b = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("A_hdr\nmid\nadd_here\nworker_added\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "del and add")
    h1b = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1b = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, b1b, h1b, prefix="r7del")
    hid1b = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1b, "--head", h1b,
                               "--astra-receipts", rec1b, "--summary", "r7del").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1b)
    (primary / "src" / "kernel" / "k.c").write_text("A_hdr\nmid\nadd_here\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "split deletion part")
    sdel_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    rb_sdel = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1b, "--stage", "verify", "--reason", "split").stdout)
    assert sdel_sha in rb_sdel["integrated_shas"]
    git(primary, "revert", "--no-edit", sdel_sha)
    bus_cmd(primary, "integrate-reject", hid1b)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2. Repeated-line swap A B A C A -> A C A B A reverted on main (+ comment) is REFUSED by integrate-done.
    (primary / "src" / "kernel" / "k.c").write_text("A\nB\nA\nC\nA\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup abaca")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/k.c")
    b2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("A\nC\nA\nB\nA\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "swap to acaba")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, b2, h2, prefix="r7s")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "r7s").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2)
    git(primary, "merge", "--ff-only", h2)
    (primary / "src" / "kernel" / "k.c").write_text("A\nB\nA\nC\nA\n// comment\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "restore abaca plus comment")
    bad_abaca = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_abaca = bus_cmd(primary, "integrate-done", hid2, "--main-sha", bad_abaca, check=False)
    assert_landing_refused(r_abaca)
    rb_ab = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2, "--stage", "verify", "--reason", "abaca").stdout)
    for sha in reversed([h2, bad_abaca]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid2)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3. Insertion A X B, then a main follow-up that rewrites the very next line (A X // comment C): the
    #    worker's X survives, but re-merging its change onto main conflicts, so the byte-exact check
    #    cannot confirm it alone and refuses; the orchestrator confirms the hand resolution with --adapted.
    (primary / "src" / "kernel" / "k.c").write_text("A\nB\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup ab")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "src/kernel/k.c")
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("A\nX\nB\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "insert X")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b3, h3, prefix="r7v")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", rec3, "--summary", "r7v").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid3)
    git(primary, "merge", "--ff-only", h3)
    (primary / "src" / "kernel" / "k.c").write_text("A\nX\n// comment between X and B\nC\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "comment between X and C (replacing B)")
    ok_axb = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_axb = bus_cmd(primary, "integrate-done", hid3, "--main-sha", ok_axb, check=False)
    assert r_axb.returncode == 2 and "cannot be re-merged" in r_axb.stderr, r_axb.stderr
    done_axb = json.loads(bus_cmd(primary, "integrate-done", hid3, "--main-sha", ok_axb, "--adapted").stdout)
    assert done_axb["handoff"]["landing_mode"] == "ancestor+adapted", done_axb["handoff"]
    landed_msgs = [m for m in json.loads(bus_cmd(primary, "poll", "lane-1", "--json").stdout)["messages"]
                   if m.get("kind") == "landed" and m.get("payload", {}).get("handoff_id") == hid3]
    assert landed_msgs and landed_msgs[-1]["payload"]["landing_mode"] == "ancestor+adapted", landed_msgs
    bus_cmd(primary, "poll", "lane-1", "--ack")
    git(wt1, "reset", "-q", "--hard", "main")

    # 4. Deleting OR symlink-replacing (120000) a worker-edited todo/ file during --adapted landing is REFUSED by integrate-done.
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
            "--paths", "todo/02-kernel-core/TODO-01-sched.md")
    b4 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("# Sched\n\n## 1. One\n\n- [x] work\n")
    git(wt1, "add", "todo/02-kernel-core/TODO-01-sched.md")
    git(wt1, "commit", "-qm", "worker check todo")
    h4 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec4 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, b4, h4, prefix="r7t")
    hid4 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b4, "--head", h4,
                              "--astra-receipts", rec4, "--summary", "r7t").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid4)
    git(primary, "rm", "-q", "todo/02-kernel-core/TODO-01-sched.md")
    (primary / "todo" / "02-kernel-core").mkdir(parents=True, exist_ok=True)
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").symlink_to("../other.md")
    git(primary, "add", "todo/02-kernel-core/TODO-01-sched.md")
    git(primary, "commit", "-qm", "adapted symlink todo")
    tsym_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid4, "--shas", tsym_sha, "--adapted")
    r_tsym = bus_cmd(primary, "integrate-done", hid4, "--main-sha", tsym_sha, "--adapted", check=False)
    assert r_tsym.returncode == 2 and "worker mode" in r_tsym.stderr

    git(primary, "rm", "-q", "todo/02-kernel-core/TODO-01-sched.md")
    git(primary, "commit", "-qm", "adapted delete todo")
    tdel_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid4, "--shas", tdel_sha, "--adapted")
    r_tdel = bus_cmd(primary, "integrate-done", hid4, "--main-sha", tdel_sha, "--adapted", check=False)
    assert r_tdel.returncode == 2 and "was deleted on" in r_tdel.stderr
    rb4 = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid4, "--stage", "verify", "--reason", "todo sym/del").stdout)
    for sha in reversed([tsym_sha, tdel_sha]):
        git(primary, "revert", "--no-edit", sha)
    for sha in reversed(rb4["integrated_shas"]):
        if sha not in (tsym_sha, tdel_sha):
            git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid4)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")


def test_codex_re_review_round_nine_edge_cases(four_repo):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    git(primary, "config", "core.hooksPath", str(hooks))
    git(wt1, "config", "core.hooksPath", str(hooks))
    for rel in ("scripts/lane_bus.py", "scripts/lanes.py", "scripts/review_pin.py", "scripts/staged_dash_check.py"):
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)

    # 1. Identical >3-line diff context causing git patch-id collision across top() and bottom() does NOT select unrelated bottom() for rollback.
    padded_src = (
        "int top(void)\n{\n    int a = 1;\n    int b = 2;\n    int c = 3;\n    return 0;\n    int d = 4;\n    int e = 5;\n}\n"
        "int bottom(void)\n{\n    int a = 1;\n    int b = 2;\n    int c = 3;\n    return 0;\n    int d = 4;\n    int e = 5;\n}\n"
    )
    (primary / "src" / "kernel" / "k.c").write_text(padded_src)
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("# Sched\n\n## 1. One\n\n- [ ] work\n")
    git(primary, "add", "src/kernel/k.c", "todo/02-kernel-core/TODO-01-sched.md")
    git(primary, "commit", "-qm", "setup r9 pad")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "r9")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text(padded_src.replace("    return 0;\n", "    return 1;\n", 1))
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "top return 1")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, b1, h1, prefix="r9p")
    hid1 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                              "--astra-receipts", rec1, "--summary", "r9p").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1)
    idx_bot = padded_src.rfind("    return 0;\n")
    (primary / "src" / "kernel" / "k.c").write_text(padded_src[:idx_bot] + "    return 1;\n" + padded_src[idx_bot + len("    return 0;\n"):])
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "unrelated bottom with identical patch-id")
    unrel_pid_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert bus_cmd(primary, "integrate-record", hid1, "--shas", unrel_pid_sha, check=False).returncode == 2
    rb_pid = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1, "--stage", "verify", "--reason", "pid collide").stdout)
    assert rb_pid["integrated_shas"] == []
    bus_cmd(primary, "integrate-reject", hid1)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 1b. Reverse patch-id collision: cherry-pick top(), then undo bottom() on main -> integrate-reject MUST still refuse live top().
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/k.c")
    b1b = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text(
        (wt1 / "src" / "kernel" / "k.c").read_text().replace("    return 0;\n", "    return 1;\n", 1)
    )
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "top return 1 again")
    h1b = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1b = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, b1b, h1b, prefix="r9rv")
    hid1b = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1b, "--head", h1b,
                               "--astra-receipts", rec1b, "--summary", "r9rv").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid1b)
    git(primary, "cherry-pick", h1b)
    git(primary, "revert", "--no-edit", unrel_pid_sha)  # reverts bottom() whose patch-id equals reverse of top()!
    assert bus_cmd(primary, "integrate-reject", hid1b, "--stage", "verify", "--reason", "top still live", check=False).returncode == 2
    rb_rv = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid1b, "--stage", "verify", "--reason", "cleanup").stdout)
    for sha in reversed(rb_rv["integrated_shas"]):
        git(primary, "revert", "--no-edit", sha)
    bus_cmd(primary, "integrate-reject", hid1b)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2. Adapted insertion at EOF (worker: A B -> A B X) is still discovered on main even after main deleted right neighbor B (A -> A X).
    (primary / "src" / "kernel" / "k.c").write_text("A\nB\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup ab")
    git(wt1, "reset", "-q", "--hard", "main")
    b2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (primary / "src" / "kernel" / "k.c").write_text("A\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "main removes trailing B before worker lease")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "3", "--paths", "src/kernel/k.c", "--base-sha", b2)
    (wt1 / "src" / "kernel" / "k.c").write_text("A\nB\nX\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "append X at EOF")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 3, b2, h2, prefix="r9i")
    hid2 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2,
                              "--astra-receipts", rec2, "--summary", "r9i").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2)
    (primary / "src" / "kernel" / "k.c").write_text("A\nX\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "adapted append X without trailing B")
    adp_ins = git(primary, "rev-parse", "HEAD").stdout.strip()
    rb_ins = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2, "--stage", "verify", "--reason", "ins").stdout)
    assert adp_ins in rb_ins["integrated_shas"]
    git(primary, "revert", "--no-edit", adp_ins)
    bus_cmd(primary, "integrate-reject", hid2)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2b. Whitespace-only cherry-pick (' ' -> '  ') with a distinct parent SHA is NOT skipped as self-revert and IS discovered.
    (primary / "src" / "kernel" / "k.c").write_text(" \n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup single space")
    git(wt1, "reset", "-q", "--hard", "main")
    b2w = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (primary / "docs" / "other.md").write_text("# Distinct main parent for whitespace pick\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "advance main before whitespace lease")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "4", "--paths", "src/kernel/k.c", "--base-sha", b2w)
    (wt1 / "src" / "kernel" / "k.c").write_text("  \n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "double space")
    h2w = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2w = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 4, b2w, h2w, prefix="r9ws")
    hid2w = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2w, "--head", h2w,
                               "--astra-receipts", rec2w, "--summary", "r9ws").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2w)
    git(primary, "cherry-pick", h2w)
    cp_ws = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert cp_ws != h2w
    rb_ws = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2w, "--stage", "verify", "--reason", "ws").stdout)
    assert cp_ws in rb_ws["integrated_shas"]
    git(primary, "revert", "--no-edit", cp_ws)
    bus_cmd(primary, "integrate-reject", hid2w)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2c. Multi-commit series (A->B then B->A): interrupted after cherry-pick of first commit discovers A->B BEFORE integrate-record,
    #     and integrate-reject refuses until A->B is reverted; also test mixed code + blank-line cherry-pick recording.
    (primary / "src" / "kernel" / "k.c").write_text("lineA\n")
    (primary / "src" / "kernel" / "blank.c").write_text("code_top\n\ncode_bot\n")
    git(primary, "add", "src/kernel/k.c", "src/kernel/blank.c")
    git(primary, "commit", "-qm", "setup multi series")
    git(wt1, "reset", "-q", "--hard", "main")
    b2m = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (primary / "docs" / "other.md").write_text("# Distinct main parent for multi pick\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "advance main before multi")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "5", "--paths", "src/kernel/", "--base-sha", b2m)
    (wt1 / "src" / "kernel" / "k.c").write_text("lineB\n")
    (wt1 / "src" / "kernel" / "blank.c").write_text("code_top\n\n\ncode_bot\n")
    git(wt1, "add", "src/kernel/k.c", "src/kernel/blank.c")
    git(wt1, "commit", "-qm", "step A to B plus blank line")
    w1_ab = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("lineA\n")
    (wt1 / "src" / "kernel" / "blank.c").write_text("code_top\n\ncode_bot\n")
    git(wt1, "add", "src/kernel/k.c", "src/kernel/blank.c")
    git(wt1, "commit", "-qm", "step B back to A and revert blank line")
    h2m = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2m = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 5, b2m, h2m, prefix="r9mlt")
    hid2m = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2m, "--head", h2m,
                               "--astra-receipts", rec2m, "--summary", "r9mlt").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2m)
    git(primary, "cherry-pick", w1_ab)
    cp_ab = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert cp_ab != w1_ab
    assert bus_cmd(primary, "integrate-reject", hid2m, "--stage", "verify", "--reason", "ab live", check=False).returncode == 2
    rec_ab = json.loads(bus_cmd(primary, "integrate-record", hid2m, "--shas", cp_ab).stdout)
    assert cp_ab in rec_ab["integrated_shas"]
    rb_ab = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2m, "--stage", "verify", "--reason", "interrupted").stdout)
    assert cp_ab in rb_ab["integrated_shas"]
    git(primary, "revert", "--no-edit", cp_ab)
    bus_cmd(primary, "integrate-reject", hid2m)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2d. True two-file patch-ID collision (src/kernel/k.c + "src/kernel/bar name.c" vs src/kernel/k.c + "src/kernel/barname.c",
    #     identical function name `bn` so `git patch-id --stable` is IDENTICAL) is REFUSED by both integrate-record AND rollback discovery.
    (primary / "src" / "kernel" / "k.c").write_text("int f(void) { return 0; }\n")
    (primary / "src" / "kernel" / "bar name.c").write_text("int bn(void) { return 0; }\n")
    (primary / "src" / "kernel" / "barname.c").write_text("int bn(void) { return 0; }\n")
    git(primary, "add", "src/kernel/k.c", "src/kernel/bar name.c", "src/kernel/barname.c")
    git(primary, "commit", "-qm", "setup space filename collision")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "6",
            "--paths", "src/kernel/")
    b2f = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int f(void) { return 7; }\n")
    (wt1 / "src" / "kernel" / "bar name.c").write_text("int bn(void) { return 7; }\n")
    git(wt1, "add", "src/kernel/k.c", "src/kernel/bar name.c")
    git(wt1, "commit", "-qm", "edit leased files")
    h2f = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2f = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 6, b2f, h2f, prefix="r9sp")
    hid2f = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2f, "--head", h2f,
                               "--astra-receipts", rec2f, "--summary", "r9sp").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2f)
    (primary / "src" / "kernel" / "k.c").write_text("int f(void) { return 7; }\n")
    (primary / "src" / "kernel" / "barname.c").write_text("int bn(void) { return 7; }\n")
    git(primary, "add", "src/kernel/k.c", "src/kernel/barname.c")
    git(primary, "commit", "-qm", "touch barname.c with colliding patch-id")
    bad_space_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert bus_cmd(primary, "integrate-record", hid2f, "--shas", bad_space_sha, check=False).returncode == 2
    rb_sp = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2f, "--stage", "verify", "--reason", "space collision refused").stdout)
    assert rb_sp["integrated_shas"] == []
    git(primary, "revert", "--no-edit", bad_space_sha)
    bus_cmd(primary, "integrate-reject", hid2f)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 2e. Worker adding only a final newline does NOT match an unrelated first-line edit in the same file during rollback discovery.
    (primary / "src" / "kernel" / "k.c").write_bytes(b"int a;\nint b;")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "setup no-eol")
    git(wt1, "reset", "-q", "--hard", "main")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "7", "--paths", "src/kernel/k.c")
    b2e = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_bytes(b"int a;\nint b;\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker add final newline")
    h2e = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec2e = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 7, b2e, h2e, prefix="r9eol")
    hid2e = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b2e, "--head", h2e,
                               "--astra-receipts", rec2e, "--summary", "r9eol").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid2e)
    (primary / "src" / "kernel" / "k.c").write_bytes(b"int c;\nint b;")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "unrelated first line edit")
    (primary / "src" / "kernel" / "k.c").write_bytes(b"int c;\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "commit", "-qm", "delete final line without newline")
    rb_eol = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid2e, "--stage", "verify", "--reason", "eol").stdout)
    assert rb_eol["integrated_shas"] == []
    bus_cmd(primary, "integrate-reject", hid2e)
    bus_cmd(primary, "poll", "lane-1", "--ack")
    bus_cmd(primary, "release", "lane-1", "--force")
    git(wt1, "reset", "-q", "--hard", "main")

    # 3. Rewritten main history (pre_integration_main_sha no longer ancestor of main) still blocks 120000 symlink on worker-edited todo/ file.
    b3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (primary / "docs" / "other.md").write_text("# Diverged main\n")
    git(primary, "add", "docs/other.md")
    git(primary, "commit", "-qm", "main advance")
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
            "--paths", "todo/02-kernel-core/TODO-01-sched.md", "--base-sha", b3)
    (wt1 / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("# Sched\n\n## 1. One\n\n- [x] done\n")
    git(wt1, "add", "todo/02-kernel-core/TODO-01-sched.md")
    git(wt1, "commit", "-qm", "worker checkoff todo r9")
    h3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec3 = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, b3, h3, prefix="r9rw")
    hid3 = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b3, "--head", h3,
                              "--astra-receipts", rec3, "--summary", "r9rw").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid3)  # pre_integration_main_sha points to diverged commit
    git(primary, "reset", "-q", "--hard", h3)  # rewrite main back onto h3 so pre_integration_main_sha is no longer an ancestor
    git(primary, "rm", "-q", "todo/02-kernel-core/TODO-01-sched.md")
    (primary / "todo" / "02-kernel-core").mkdir(parents=True, exist_ok=True)
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").symlink_to("../other.md")
    git(primary, "add", "todo/02-kernel-core/TODO-01-sched.md")
    git(primary, "commit", "-qm", "rewrite symlink todo")
    rw_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_rw = bus_cmd(primary, "integrate-done", hid3, "--main-sha", rw_tip, "--adapted", check=False)
    assert r_rw.returncode == 2 and "worker mode" in r_rw.stderr


def test_wave2_review_regressions(four_repo, monkeypatch, fake_tmux):
    """Wave 2 fixes: JSON bool-vs-int request-id conflict, binary blob check, and literal --main-sha move guard."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    # 1. ecosystem-request --request-id treats {"v": true} and {"v": 1} as distinct, reordered keys as equal.
    bus_cmd(primary, "ecosystem-request", "lane-1", "--target", "sdk", "--kind", "feature",
            "--summary", "typed-eq", "--request-id", "req-typed-1", "--details", '{"a": 1, "b": true}')
    bus_cmd(primary, "ecosystem-request", "lane-1", "--target", "sdk", "--kind", "feature",
            "--summary", "typed-eq", "--request-id", "req-typed-1", "--details", '{"b": true, "a": 1}')
    r_bool_int = bus_cmd(primary, "ecosystem-request", "lane-1", "--target", "sdk", "--kind", "feature",
                         "--summary", "typed-eq", "--request-id", "req-typed-1", "--details", '{"a": 1, "b": 1}', check=False)
    assert r_bool_int.returncode == 2 and "conflicting ecosystem request id" in r_bool_int.stderr

    # 2. Binary A -> B -> C overwrite on main is rejected by integrate-done (blob mismatch).
    (primary / "assets").mkdir(exist_ok=True)
    (primary / "assets" / "icon.bin").write_bytes(b"\x00\x01\x02AAA")
    git(primary, "add", "assets/icon.bin")
    git(primary, "commit", "-qm", "add binary A")
    git(wt1, "reset", "-q", "--hard", "main")
    b_bin = git(wt1, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "8",
            "--paths", "assets/icon.bin")
    (wt1 / "assets" / "icon.bin").write_bytes(b"\x00\x01\x02BBB")
    git(wt1, "add", "assets/icon.bin")
    git(wt1, "commit", "-qm", "worker binary B")
    h_bin = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec_bin = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 8, b_bin, h_bin, prefix="w2bin")
    hid_bin = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b_bin, "--head", h_bin,
                                 "--astra-receipts", rec_bin, "--summary", "w2bin").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_bin)
    git(primary, "cherry-pick", h_bin)
    (primary / "assets" / "icon.bin").write_bytes(b"\x00\x01\x02CCC")
    git(primary, "add", "assets/icon.bin")
    git(primary, "commit", "-qm", "overwrite binary C")
    c_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_bin = bus_cmd(primary, "integrate-done", hid_bin, "--main-sha", c_tip, check=False)
    assert r_bin.returncode == 2 and "cannot be re-merged" in r_bin.stderr

    # 3. Literal --main-sha moved on main during landing verification is caught in cmd_integrate_done.
    bus_mod = _load("lane_bus_w2", BUS_PY)
    orig_verify = bus_mod._verify_landing_in_main

    def _advancing_verify(repo_root, lane_map, handoff, main_sha, *, adapted, **kw):
        (repo_root / "docs" / "other.md").write_text("# moved during verify\n")
        git(repo_root, "add", "docs/other.md")
        git(repo_root, "commit", "-qm", "advance main during verify")
        return "cherry-pick"

    monkeypatch.setattr(bus_mod, "_verify_landing_in_main", _advancing_verify)
    monkeypatch.setattr(bus_mod, "_assert_orchestrator_caller", lambda *_a, **_kw: None)
    import argparse
    ns = argparse.Namespace(handoff_id=hid_bin, main_sha=c_tip, adapted=False, note="")
    with pytest.raises(bus_mod.BusError, match="moved during landing verification"):
        bus_mod.cmd_integrate_done(ns, primary)
    monkeypatch.setattr(bus_mod, "_verify_landing_in_main", orig_verify)

    # 4. Text file containing literal "Binary files " marker + independent main edit is accepted by integrate-done.
    wt2 = four_repo["lane-2"]
    base_note = "\n".join(f"line{i} = {i}" for i in range(1, 12)) + "\n"
    (primary / "src" / "kernel" / "note.py").write_text(base_note)
    (primary / "todo" / "02-kernel-core" / "TODO-02-mm.md").write_text("# MM\n\n## 9. Nine\n\n- [ ] work\n")
    git(primary, "add", "src/kernel/note.py", "todo/02-kernel-core/TODO-02-mm.md")
    git(primary, "commit", "-qm", "add text note.py")
    git(wt2, "reset", "-q", "--hard", "main")
    b_txt = git(wt2, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "assign", "lane-2", "--todo", "todo/02-kernel-core/TODO-02-mm.md", "--section", "9",
            "--paths", "src/kernel/note.py")
    (wt2 / "src" / "kernel" / "note.py").write_text(base_note.replace("line2 = 2", 'line2 = "Binary files "'))
    git(wt2, "add", "src/kernel/note.py")
    git(wt2, "commit", "-qm", "worker adds literal binary marker text")
    h_txt = git(wt2, "rev-parse", "HEAD").stdout.strip()
    rec_txt = write_astra_receipts(wt2, "todo/02-kernel-core/TODO-02-mm.md", 9, b_txt, h_txt, prefix="w3txt")
    hid_txt = json.loads(bus_cmd(primary, "handoff", "lane-2", "--base", b_txt, "--head", h_txt,
                                 "--astra-receipts", rec_txt, "--summary", "w3txt").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_txt)
    (primary / "src" / "kernel" / "note.py").write_text(base_note.replace("line11 = 11", "line11 = 111"))
    git(primary, "add", "src/kernel/note.py")
    git(primary, "commit", "-qm", "independent main edit on note.py")
    git(primary, "cherry-pick", h_txt)
    txt_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    done_txt = json.loads(bus_cmd(primary, "integrate-done", hid_txt, "--main-sha", txt_tip).stdout)
    assert done_txt["handoff"]["state"] == "landed"

    # 5. Writer liveness is the recorded PID with its start time, never a pane listing (scripts/lanes.py).
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/overnight/lane-heartbeat.sh", "scripts/overnight/run-common.sh", "scripts/lane.sh",
                "scripts/lanes.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py"):
        shutil.copy2(REPO / rel, primary / rel)
    for d in (primary, wt1):
        (d / ".agents").mkdir(exist_ok=True)
        shutil.copy2(REPO / ".agents" / "hooks.json", d / ".agents" / "hooks.json")
        shutil.copy2(REPO / ".agents" / "skills.json", d / ".agents" / "skills.json")
        (d / "scripts").mkdir(exist_ok=True)
        shutil.copy2(REPO / "scripts" / "agy-hook-bridge.py", d / "scripts" / "agy-hook-bridge.py")
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (primary / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    state = four_repo["state"]
    hb_env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
    hb_env = {**hb_env, **fake_tmux.env, "XDG_STATE_HOME": str(state)}
    tick = [sys.executable, str(primary / "scripts" / "lanes.py"), "lane", "tick", "lane-1"]
    run(["bash", str(primary / "scripts" / "lane.sh"), "start", "lane-1"], cwd=primary, env=hb_env, check=True)

    def launch_count() -> int:
        return sum(1 for ln in fake_tmux.calls().splitlines() if ln.startswith("new-session") and " lane exec lane-1 " in ln)

    def due_ticks(n: int, extra_env: dict | None = None) -> None:      # N ticks at once, recovery backoff run out
        set_life(state, "lane-1", recovery={})
        procs = [subprocess.Popen(tick, cwd=primary, env={**hb_env, **(extra_env or {})}, start_new_session=True,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for _ in range(n)]
        for proc in procs:
            try:
                proc.wait(timeout=120)
            finally:
                _kill_group(proc.pid)

    def running_writer() -> int:
        for _ in range(100):
            pid = (life_of(state, "lane-1").get("writer") or {}).get("pid")
            if pid and Path(f"/proc/{pid}/cmdline").exists() and b"lanes.py" not in Path(f"/proc/{pid}/cmdline").read_bytes():
                return int(pid)
            time.sleep(0.05)
        raise AssertionError(life_of(state, "lane-1"))

    # Two concurrent recovery ticks for a dead writer start exactly one replacement.
    first = running_writer()
    assert launch_count() == 1
    _kill_group(first)
    due_ticks(2)
    new_pid = running_writer()
    assert new_pid != first and launch_count() == 2, fake_tmux.calls()

    # A live writer is left alone however the panes look.
    due_ticks(1)
    assert launch_count() == 2 and running_writer() == new_pid

    # A reused PID (the writer gone, its PID now another process with a different start time) is a dead
    # writer and is replaced; a process that only shares the PID is never adopted.
    other = subprocess.Popen(["bash", "-c", _OWNED_LOOP, str(os.getpid())], start_new_session=True)
    try:
        _kill_group(new_pid)
        w = life_of(state, "lane-1")["writer"]
        set_life(state, "lane-1", writer={**w, "pid": other.pid, "start": str(int(w["start"]) + 7)})
        due_ticks(1)
        assert launch_count() == 3 and running_writer() not in (new_pid, other.pid)
        assert other.poll() is None                                     # the unrelated process is untouched
    finally:
        _kill_group(other.pid)
        other.wait(timeout=10)

    # A failed /proc read counts as alive: the tick starts no second writer.
    cur_pid = running_writer()
    fake_proc = primary.parent / "fake-proc"
    (fake_proc / str(cur_pid) / "stat").mkdir(parents=True, exist_ok=True)
    due_ticks(1, {"LANE_WRITER_PROC": str(fake_proc)})
    assert launch_count() == 3

    # 6. Stop clears ownership only after the writer is confirmed gone.
    lane_rec = state / "impossible-os" / "lanes" / "lane-1.json"
    assert lane_rec.exists()
    r_stop_unc = run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=primary,
                     env={**hb_env, "LANE_WRITER_PROC": str(fake_proc), "LANE_STOP_WAIT_SECS": "1"}, check=False)
    assert r_stop_unc.returncode == 1 and "keeping its lane ownership" in r_stop_unc.stderr, r_stop_unc.stderr
    assert lane_rec.exists() and life_of(state, "lane-1").get("writer")
    r_stop = run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=primary,
                 env={**hb_env, "LANE_STOP_WAIT_SECS": "5"}, check=False)
    assert r_stop.returncode == 0 and "stopped lane-1" in r_stop.stdout, r_stop.stderr
    assert not life_of(state, "lane-1").get("writer") and not lane_rec.exists()
    assert not Path(f"/proc/{cur_pid}").exists() or Path(f"/proc/{cur_pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z"

    # 7. Worker-added blank line lost on main (alongside an independent edit) is rejected by integrate-done.
    wt3 = four_repo["lane-3"]
    (primary / "src" / "kernel" / "blank.py").write_text("S = '''\na\nb\nc\nd\ne\nf\n'''\n")
    (primary / "todo" / "02-kernel-core" / "TODO-03-fs.md").write_text("# FS\n\n## 1. One\n\n- [ ] work\n")
    git(primary, "add", "src/kernel/blank.py", "todo/02-kernel-core/TODO-03-fs.md")
    git(primary, "commit", "-qm", "add blank.py")
    git(wt3, "reset", "-q", "--hard", "main")
    b_bl = git(wt3, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "assign", "lane-3", "--todo", "todo/02-kernel-core/TODO-03-fs.md", "--section", "1",
            "--paths", "src/kernel/blank.py")
    (wt3 / "src" / "kernel" / "blank.py").write_text("S = '''\na\n\nb\nc\nd\ne\nf\n'''\n")
    git(wt3, "add", "src/kernel/blank.py")
    git(wt3, "commit", "-qm", "worker adds meaningful blank line")
    h_bl = git(wt3, "rev-parse", "HEAD").stdout.strip()
    rec_bl = write_astra_receipts(wt3, "todo/02-kernel-core/TODO-03-fs.md", 1, b_bl, h_bl, prefix="w4bl")
    hid_bl = json.loads(bus_cmd(primary, "handoff", "lane-3", "--base", b_bl, "--head", h_bl,
                                "--astra-receipts", rec_bl, "--summary", "w4bl").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_bl)
    git(primary, "cherry-pick", h_bl)
    (primary / "src" / "kernel" / "blank.py").write_text("S = '''\na\nb\nc\nd\ne\nF\n'''\n")
    git(primary, "add", "src/kernel/blank.py")
    git(primary, "commit", "-qm", "drop worker blank line and edit f")
    bl_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    r_bl = bus_cmd(primary, "integrate-done", hid_bl, "--main-sha", bl_tip, check=False)
    assert r_bl.returncode == 2 and "do not survive" in r_bl.stderr


def test_bus_lock_is_free_during_git_and_reject_never_overwrites_a_newer_integration(four_repo, monkeypatch):
    """Four-lane workflow: no git runs under the bus lock every lane shares, and integrate-reject
    refuses when the handoff or claim changed after its snapshot (an integration that began meanwhile)."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    bus_lock = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "bus.lock"
    real_git = shutil.which("git")
    shim = four_repo["tmp"] / "slow-git"
    shim.mkdir()
    marker = four_repo["tmp"] / "slow-git-status"
    (shim / "git").write_text(
        "#!/usr/bin/env bash\n"
        f"for a in \"$@\"; do [ \"$a\" = status ] && {{ touch '{marker}'; sleep 3; break; }}; done\n"
        f"exec '{real_git}' \"$@\"\n"
    )
    (shim / "git").chmod(0o755)

    # 1. assign prepares the worker checkout (a slow `git status`) while the bus lock stays free.
    env = {**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"}
    proc = subprocess.Popen(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary), "assign", "lane-1",
         "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c"],
        cwd=primary, env=env, start_new_session=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        deadline = time.monotonic() + 30
        while not marker.exists() and proc.poll() is None and time.monotonic() < deadline:
            time.sleep(0.05)
        assert marker.exists(), proc.communicate(timeout=30)
        probe = run(["flock", "-n", "-x", str(bus_lock), "true"], check=False)
        assert probe.returncode == 0, "bus lock held while git prepared the worker checkout"
        out, err = proc.communicate(timeout=60)
        assert proc.returncode == 0, err
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait(timeout=10)

    # 2. A ready handoff; integrate-begin completes between reject's two lock passes; reject refuses.
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 74; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker change")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, b1, h1, prefix="s74rej")
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                             "--astra-receipts", rec, "--summary", "s74").stdout)["handoff"]["handoff_id"]
    bus = _load("lane_bus_s74_reject", primary / "scripts" / "lane_bus.py")
    real_lock = bus.lanes.bus_lock
    entries = [0]

    def racing_lock():
        if sys._getframe(1).f_code.co_name == "cmd_integrate_reject":
            entries[0] += 1
            if entries[0] == 2:                   # between reject's snapshot pass and its write pass
                bus_cmd(primary, "integrate-begin", hid)
        return real_lock()

    monkeypatch.chdir(primary)
    monkeypatch.setattr(bus.lanes, "bus_lock", racing_lock)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "verify", "--reason", "late"])
    assert rc == 67 and entries[0] == 2                   # the begin started an attempt: the rejection is stale
    monkeypatch.setattr(bus.lanes, "bus_lock", real_lock)
    handoffs = json.loads((four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json").read_text())
    assert handoffs["handoffs"][hid]["state"] == "integrating", handoffs["handoffs"][hid]
    claims = json.loads((four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())
    assert [c["owner"] for c in claims["claims"].values() if c.get("handoff_id") == hid] == ["main"], claims


def test_precommit_hook_audit_survives_unstaged_deletion_and_dies_with_the_hook(four_repo):
    """Four-lane workflow: the staged hook audit runs from the exported index, so an unstaged deletion
    of the auditor cannot skip it, a missing auditor fails closed, and a signal to the hook alone stops
    the audit and removes its scratch tree."""
    primary, hooks, tmp = four_repo["primary"], four_repo["hooks"], four_repo["tmp"]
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


def test_a_rolling_back_handoff_keeps_its_worker_off_new_slices(four_repo):
    """Four-lane workflow: a handoff being rolled back is still on main, so assign, claim-section and
    claim-next all refuse its worker a second slice until the rollback ends in integrate-reject."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    bus_cmd(primary, "assign", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/kernel/k.c")
    b1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 19; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "worker change")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec = write_astra_receipts(wt1, todo, 1, b1, h1, prefix="s74rb")
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", b1, "--head", h1,
                             "--astra-receipts", rec, "--summary", "rb").stdout)["handoff"]["handoff_id"]
    lane_rec = four_repo["state"] / "impossible-os" / "lanes" / "lane-1.json"
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()))   # a ready claim decides the status
    assert json.loads(lane_rec.read_text())["status"] == "waiting-integration"
    bus_cmd(primary, "integrate-begin", hid)
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()))
    rec = json.loads(lane_rec.read_text())
    assert rec["status"] == "integrating" and rec["leased_paths"] == [], rec
    git(primary, "merge", "--ff-only", h1)                    # the worker HEAD is now main itself
    bus_cmd(primary, "integrate-record", hid, "--shas", h1)
    bus_cmd(primary, "integrate-rollback-begin", hid, "--stage", "verify", "--reason", "rollback test")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()))
    rec = json.loads(lane_rec.read_text())
    assert rec["status"] == "integrating" and rec["leased_paths"] == [], rec

    other = "todo/08-graphics-ui/TODO-03-ui.md"
    r_assign = bus_cmd(primary, "assign", "lane-1", "--todo", other, "--section", "1", "--paths", "docs/other.md", check=False)
    assert r_assign.returncode == 2 and "rolling-back on main" in r_assign.stderr, r_assign.stderr
    r_section = bus_cmd(primary, "claim-section", "lane-1", "--todo", other, "--section", "1", "--paths", "docs/other.md", check=False)
    assert r_section.returncode == 2 and "rolling-back on main" in r_section.stderr, r_section.stderr
    cands = four_repo["tmp"] / "cands.json"
    cands.write_text(json.dumps([{"todo_file": other, "section": 1, "paths": ["docs/other.md"]}]))
    r_next = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cands), check=False)
    assert r_next.returncode != 0 and "rolling-back on main" in r_next.stdout, (r_next.stdout, r_next.stderr)
    claims = json.loads((four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())["claims"]
    assert [k for k, c in claims.items() if c.get("owner") == "lane-1"] == [], claims


def test_input_reaches_only_a_running_writers_registered_pane(four_repo, fake_tmux):
    """Four-lane workflow: send and attach route by the writer record and its registered pane. A stopped
    lane is skipped, an uncertain one stops the broadcast before anything is sent, and an operator's
    pane in the writer's session is never a route (no session or sole-pane fallback)."""
    primary = four_repo["primary"]
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    _copy_bus_readers(primary)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy2(REPO / rel, primary / rel)
    for d in (primary, four_repo["lane-1"]):
        (d / ".agents").mkdir(exist_ok=True)
        (d / "scripts").mkdir(exist_ok=True)
        for name in ("hooks.json", "skills.json"):
            shutil.copy2(REPO / ".agents" / name, d / ".agents" / name)
        shutil.copy2(REPO / "scripts" / "agy-hook-bridge.py", d / "scripts" / "agy-hook-bridge.py")
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (primary / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    state = four_repo["state"]
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
    env = {**env, **fake_tmux.env, "XDG_STATE_HOME": str(state)}
    lane_sh = ["bash", str(primary / "scripts" / "lane.sh")]
    run([*lane_sh, "start", "lane-1"], cwd=primary, env=env, check=True)
    w1 = life_of(state, "lane-1")["writer"]
    run(["tmux", "new-window", "-t", f"={w1['session']}:"], cwd=primary, env=env, check=True)   # operator's window

    def sends() -> list[str]:
        return [ln for ln in fake_tmux.calls().splitlines() if ln.startswith("send-keys")]

    fake_tmux.clear()
    r_all = run([*lane_sh, "send", "all", "hello"], cwd=primary, env=env, check=False)
    assert r_all.returncode == 0 and "skipped main: no running writer" in r_all.stdout, (r_all.stdout, r_all.stderr)
    assert sends() and all(ln.startswith(f"send-keys -t {w1['pane']} ") for ln in sends()), sends()

    r_attach = run([*lane_sh, "attach", "orchestrator"], cwd=primary, env=env, check=False)
    assert r_attach.returncode == 1 and "no running writer" in r_attach.stderr, r_attach.stderr

    # Uncertain lane-2 (its writer's /proc entry cannot be read): the broadcast refuses before it sends.
    fake_proc = four_repo["tmp"] / "fake-proc"
    fake_proc.mkdir()
    for d in Path("/proc").glob("[0-9]*"):
        (fake_proc / d.name).symlink_to(d)
    (fake_proc / "4194000" / "stat").mkdir(parents=True)
    set_life(state, "lane-2", armed=True, writer={"pid": 4194000, "start": "1", "token": "t", "session": "s", "socket": "", "pane": "%1"})
    fake_tmux.clear()
    r_unc = run([*lane_sh, "send", "all", "again"], cwd=primary, env={**env, "LANE_WRITER_PROC": str(fake_proc)}, check=False)
    assert r_unc.returncode == 1 and "nothing sent" in r_unc.stderr, r_unc.stderr
    assert sends() == []
    set_life(state, "lane-2", armed=False, writer=None)

    # attach targets the verified writer pane itself, so nothing can switch windows in between.
    fake_tmux.clear()
    run([*lane_sh, "attach", "lane-1"], cwd=primary, env=env, check=True)
    assert any(ln.startswith(f"attach -t {w1['pane']}") for ln in fake_tmux.calls().splitlines()), fake_tmux.calls()

    # The caller is judged where it stands: the primary script run from a worker checkout is refused.
    for verb in (["send", "lane-1", "x"], ["stop", "lane-1"]):
        r_w = run([*lane_sh, *verb], cwd=four_repo["lane-1"], env=env, check=False)
        assert r_w.returncode == 1 and "worker" in r_w.stderr, (verb, r_w.stderr)

    # A broadcast holds every lane lock from resolving its recipients until it has delivered.
    marker = four_repo["tmp"] / "sending"
    slow = four_repo["tmp"] / "slowbin"
    slow.mkdir()
    (slow / "tmux").write_text(f"#!/bin/sh\ncase \" $* \" in *\" send-keys \"*) [ -e '{marker}' ] || {{ touch '{marker}'; sleep 3; }};; esac\n"
                               f"exec {fake_tmux.bindir / 'tmux'} \"$@\"\n")
    (slow / "tmux").chmod(0o755)
    bcast = subprocess.Popen([*lane_sh, "send", "all", "held"], cwd=primary, env={**env, "PATH": f"{slow}:{env['PATH']}"},
                             start_new_session=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(100):
            if marker.exists():
                break
            time.sleep(0.05)
        assert marker.exists()
        locks = state / "impossible-os" / "lanes" / "locks"
        for lname in ("main", "lane-1", "lane-2", "lane-3"):
            assert run(["flock", "-n", str(locks / f"{lname}.lock"), "true"], check=False).returncode != 0, lname
        assert bcast.wait(timeout=60) == 0, bcast.communicate()
    finally:
        if bcast.poll() is None:
            os.killpg(bcast.pid, signal.SIGKILL)
            bcast.wait(timeout=10)

    # A record that lost its pane field: the pane is read from the writer itself, never guessed from the
    # session (which also holds an operator's window).
    set_life(state, "lane-1", writer={**life_of(state, "lane-1")["writer"], "pane": None})
    fake_tmux.clear()
    r_nopin = run([*lane_sh, "send", "lane-1", "hi"], cwd=primary, env=env, check=False)
    assert r_nopin.returncode == 0 and f"sent to lane-1 ({w1['pane']})" in r_nopin.stdout, r_nopin.stdout + r_nopin.stderr
    assert sends() and all(ln.startswith(f"send-keys -t {w1['pane']} ") for ln in sends()), sends()
    run([*lane_sh, "stop", "lane-1"], cwd=primary, env=env, check=True)


def test_stop_kills_only_recorded_sessions_and_restart_supervises_again(four_repo, fake_tmux):
    """Four-lane workflow: each launch records its heartbeat session and PID. stop kills only this lane's
    launch sessions (by name) and confirms the PIDs gone; the next start records a new heartbeat."""
    primary = four_repo["primary"]
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    _copy_bus_readers(primary)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy2(REPO / rel, primary / rel)
    for d in (primary, four_repo["lane-1"]):
        (d / ".agents").mkdir(exist_ok=True)
        (d / "scripts").mkdir(exist_ok=True)
        for name in ("hooks.json", "skills.json"):
            shutil.copy2(REPO / ".agents" / name, d / ".agents" / name)
        shutil.copy2(REPO / "scripts" / "agy-hook-bridge.py", d / "scripts" / "agy-hook-bridge.py")
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (primary / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    state = four_repo["state"]
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "TMUX"))}
    env = {**env, **fake_tmux.env, "XDG_STATE_HOME": str(state)}
    lane_sh = ["bash", str(primary / "scripts" / "lane.sh")]
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "lane tools", env={**os.environ, "SKIP_RUNNER_SUITE": "1"})

    run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
    hb = life_of(state, "main")["heartbeat"]
    assert hb["session"].startswith("impossible-os-orchestrator-heartbeat-") and "new-window" not in fake_tmux.calls()
    assert f"new-session -d -P -F #{{pane_pid}} #{{socket_path}} -s {hb['session']}" in fake_tmux.calls()

    fake_tmux.clear()
    run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
    killed = [ln.split()[-1] for ln in fake_tmux.calls().splitlines() if ln.startswith("kill-session")]
    # Only this lane's launch sessions are killed, and afterwards both are gone. Under load either may end
    # by itself first (a writer pane still waiting for the lane lock stands down on seeing the stop
    # request, and the heartbeat's first tick ends it), so the stop may have nothing left to kill.
    w_sess = life_of(state, "main").get("writer") or {}
    assert all(k.startswith("=impossible-os-orchestrator-") for k in killed), killed
    assert hb["session"] not in fake_tmux.state()["sessions"]
    assert not [n for n in fake_tmux.state()["sessions"] if n.startswith("impossible-os-orchestrator-")], fake_tmux.state()["sessions"]
    assert not w_sess.get("pid")
    assert "kill-pane" not in fake_tmux.calls() and "kill-window" not in fake_tmux.calls()
    assert not Path(f"/proc/{hb['pid']}").exists() or Path(f"/proc/{hb['pid']}/stat").read_text().rsplit(") ", 1)[1][0] == "Z"
    assert not life_of(state, "main").get("heartbeat")

    run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
    again = life_of(state, "main")["heartbeat"]
    assert again and again["session"] != hb["session"]
    run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)


def test_an_operator_window_survives_every_stop_and_rollback_path(four_repo, tmp_path):
    """Four-lane workflow, the whole class on real tmux: the lifecycle (scripts/lanes.py) kills only the
    sessions its launches made, tagged with this repository and lane, never a window or pane. Operator
    windows in every other session, including sessions carrying a lane's own base names, survive a stop,
    a start rollback (heartbeat failure), each launch rollback (no pane PID, a dead pane PID, a failed
    initial beat), a crashed writer or heartbeat kept by remain-on-exit, another clone's single-lane run,
    a failed phase clear and its retry, and a stop issued from another tmux server."""
    real_tmux = shutil.which("tmux")
    if not real_tmux:
        pytest.skip("tmux is not installed")
    primary = four_repo["primary"]
    for rel in ("scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/lane-heartbeat.sh"):
        (primary / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (primary / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    (primary / ".agents").mkdir(exist_ok=True)
    for name in ("hooks.json", "skills.json"):
        shutil.copy(REPO / ".agents" / name, primary / ".agents" / name)
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    guard = primary / ".claude" / "hooks" / "run_phase_guard.py"
    shutil.copy(REPO / ".claude" / "hooks" / "run_phase_guard.py", guard)
    real_guard = guard.read_text()

    sock = f"fourlane-class-{os.getpid()}"
    bindir = tmp_path / "classbin"
    bindir.mkdir()
    mode = tmp_path / "tmux-fault"           # which launch step the wrapper breaks, if any
    dead = subprocess.Popen(["true"])
    dead.wait(timeout=10)
    (bindir / "tmux").write_text(
        "#!/usr/bin/env bash\n"
        f"m=\"$(cat '{mode}' 2>/dev/null)\"\n"
        "case \"$m:$*\" in\n"
        "  hb-fail:*new-session*-heartbeat-*) exit 1;;\n"
        f"  no-pid:*new-session*-P*) {real_tmux!r} -L {sock!r} \"$@\" >/dev/null; exit $?;;\n"
        f"  dead-pid:*new-session*-P*) {real_tmux!r} -L {sock!r} \"$@\" >/dev/null || exit $?; echo \"%999 {dead.pid}\"; exit 0;;\n"
        "esac\n"
        f"exec {real_tmux!r} -L {sock!r} \"$@\"\n"
    )
    (bindir / "tmux").chmod(0o755)
    (bindir / "agy").write_text(f"#!/usr/bin/env bash\nwhile kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done\n")
    (bindir / "agy").chmod(0o755)
    state = tmp_path / "class-state"
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "XDG_STATE_HOME": str(state),
           "LANE_STOP_WAIT_SECS": "3", "LANE_HEARTBEAT_SECS": "90", "RUN_MAIN_LOCK": str(tmp_path / "main.lock"),
           "AGY_SETTINGS_PATH": str(tmp_path / "none.json")}
    env = {k: v for k, v in env.items() if not k.startswith(("TMUX", "IMPOSSIBLE_OS_", "OVERNIGHT_"))}
    lane_sh = ["bash", str(primary / "scripts" / "lane.sh")]
    operator = {"impossible-os-orchestrator": 2, "impossible-os-orchestrator-heartbeat": 1, "operator-scratch": 1}
    sdir = state / "impossible-os" / "lanes" / "sessions" / "main"
    loop = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"

    def tmux(*args, check=True):
        return run([real_tmux, "-L", sock, *args], check=check)

    def windows(sess: str) -> int:
        r = tmux("list-windows", "-t", f"={sess}", "-F", "#{window_id}", check=False)
        return len(r.stdout.split()) if r.returncode == 0 else 0

    def session_ids() -> set[str]:
        r = tmux("list-sessions", "-F", "#{session_id}", check=False)
        return set(r.stdout.split()) if r.returncode == 0 else set()

    def life() -> dict:
        f = sdir / "life.json"
        return json.loads(f.read_text()) if f.exists() else {}

    def recorded(kind: str) -> str:
        return (life().get(kind) or {}).get("session") or ""

    def assert_operator_intact(path: str) -> None:
        for sess, count in operator.items():
            assert windows(sess) == count, (path, sess, tmux("list-sessions", check=False).stdout)

    def wait_writer() -> int:
        for _ in range(100):
            w = life().get("writer") or {}
            if w.get("pid") and Path(f"/proc/{w['pid']}/cmdline").exists() \
                    and b"lanes.py" not in Path(f"/proc/{w['pid']}/cmdline").read_bytes():
                return int(w["pid"])
            time.sleep(0.05)
        raise AssertionError(f"no writer: {life()}")

    try:
        for sess, count in operator.items():
            tmux("new-session", "-d", "-s", sess, loop)
            for _ in range(count - 1):
                tmux("new-window", "-t", f"={sess}:", loop)
        assert_operator_intact("setup")

        # 1. start then stop: the launch's two sessions go, nothing else does.
        before = session_ids()
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        wait_writer()
        w_sess, h_sess = recorded("writer"), recorded("heartbeat")
        assert w_sess and h_sess and windows(w_sess) == 1 and windows(h_sess) == 1
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert session_ids() == before, (before, session_ids())
        assert_operator_intact("stop")

        # 2-5. Every rollback leaves exactly the sessions that were there before it.
        main_rec = state / "impossible-os" / "lanes" / "bus" / "main.json"
        for fault, needle in (("hb-fail", "could not start heartbeat"), ("no-pid", "observable pane PID"),
                              ("dead-pid", "could not register writer PID"), ("beat", "failed to record initial heartbeat")):
            before = session_ids()
            if fault == "beat":
                main_rec.unlink(missing_ok=True)
                main_rec.mkdir(parents=True)
            mode.write_text(fault)
            r = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
            mode.write_text("")
            if fault == "beat":
                main_rec.rmdir()
            assert r.returncode != 0 and needle in r.stderr, (fault, r.stderr)
            assert session_ids() == before, (fault, before, session_ids())
            assert not (life().get("writer") or {}).get("pid") and not life().get("armed"), (fault, life())
            assert_operator_intact(fault)

        # 6. A crashed writer whose session remain-on-exit keeps is not orphaned by the restart.
        tmux("set-option", "-g", "remain-on-exit", "on")
        try:
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            first = recorded("writer")
            os.kill(wait_writer(), signal.SIGKILL)
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            wait_writer()
            second = recorded("writer")
            assert second != first and windows(first) == 0 and windows(second) == 1
            # 7. ... and a crashed heartbeat is replaced the same way.
            old_hb = recorded("heartbeat")
            os.kill(int(life()["heartbeat"]["pid"]), signal.SIGKILL)
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            names = tmux("list-sessions", "-F", "#{session_name}").stdout.split()
            assert [n for n in names if n.startswith("impossible-os-orchestrator-heartbeat-")] == [recorded("heartbeat")]
            assert old_hb not in names
        finally:
            tmux("set-option", "-g", "remain-on-exit", "off")
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert_operator_intact("remain-on-exit")

        # 8. A single-lane run session blocks a lane start only when it belongs to this repository.
        other_clone = tmp_path / "other-clone"
        run(["git", "init", "-q", str(other_clone)], check=True)
        tmux("new-session", "-d", "-s", "impossible-os-run", "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={other_clone}", loop)
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        wait_writer()
        cursor = primary / ".claude" / "state" / "sequencer-run.json"
        cursor.parent.mkdir(parents=True, exist_ok=True)
        cursor.write_text('{"active": true, "phase": "SECTIONS"}\n')
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert '"active": true' not in cursor.read_text(), cursor.read_text()   # this clone's phase cleared
        tmux("set-environment", "-t", "=impossible-os-run", "IMPOSSIBLE_OS_PRIMARY_ROOT", str(primary))
        r_own = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_own.returncode == 2 and "single-lane runner" in r_own.stderr, r_own.stderr
        tmux("kill-session", "-t", "=impossible-os-run")

        # 9. A phase clear that fails is reported and still owed: the retried stop clears it.
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        wait_writer()
        cursor.write_text('{"active": true, "phase": "SECTIONS"}\n')
        guard.write_text("import sys\nsys.exit(1)\n")
        r_fail = run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_fail.returncode == 1 and "could not clear the phase state" in r_fail.stderr, r_fail.stderr
        assert life().get("phase_clear_owed") is True
        guard.write_text(real_guard)
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert '"active": true' not in cursor.read_text() and not life().get("phase_clear_owed")
        assert_operator_intact("phase-clear-retry")

        # 10. A stop from a shell on another tmux server still removes the launch's sessions on its own.
        sock2 = f"fourlane-class2-{os.getpid()}"
        bindir2 = tmp_path / "classbin2"
        bindir2.mkdir()
        (bindir2 / "tmux").write_text(f"#!/usr/bin/env bash\nexec {real_tmux!r} -L {sock2!r} \"$@\"\n")
        (bindir2 / "tmux").chmod(0o755)
        shutil.copy(bindir / "agy", bindir2 / "agy")
        env2 = {**env, "PATH": f"{bindir2}:{os.environ['PATH']}"}
        try:
            run([real_tmux, "-L", sock2, "new-session", "-d", "-s", "server-two-operator", loop], check=True)
            tmux("set-option", "-g", "remain-on-exit", "on")
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            wait_writer()
            w_sess, h_sess = recorded("writer"), recorded("heartbeat")
            run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env2, check=True)
            assert windows(w_sess) == 0 and windows(h_sess) == 0, tmux("list-sessions", check=False).stdout
            assert not recorded("writer") and not recorded("heartbeat")
            assert run([real_tmux, "-L", sock2, "has-session", "-t", "=server-two-operator"], check=False).returncode == 0
        finally:
            tmux("set-option", "-g", "remain-on-exit", "off")
            run([real_tmux, "-L", sock2, "kill-server"], check=False)
        assert_operator_intact("other-server-stop")
    finally:
        tmux("kill-server", check=False)


def test_claim_next_stops_the_planner_and_its_graph_build_at_one_deadline(tmp_path):
    """Four-lane workflow: claim-next's planner and the graph build it starts share one deadline; on
    expiry both are stopped (as a process group) and claim-next reports a timeout."""
    bus = _load("lane_bus_plan_deadline", BUS_PY)
    repo = tmp_path / "r"
    (repo / "scripts").mkdir(parents=True)
    build_pid = tmp_path / "build.pid"
    (repo / "scripts" / "todo-plan.py").write_text(
        "import pathlib, subprocess, time\n"
        "b = subprocess.Popen(['sleep', '60'])\n"
        f"pathlib.Path({str(build_pid)!r}).write_text(str(b.pid))\n"
        "time.sleep(60)\n"
    )
    bus.PLAN_DEADLINE_S = 1.0
    with pytest.raises(bus.BusError, match="timed out"):
        bus._load_ready_candidates(repo, None)
    child = int(build_pid.read_text())
    for _ in range(100):
        try:   # one read: the child can be reaped between an exists() check and the read, which also means gone
            gone = Path(f"/proc/{child}/stat").read_text().rsplit(") ", 1)[1][0] == "Z"
        except FileNotFoundError:
            gone = True
        if gone:
            break
        time.sleep(0.02)
    else:
        os.kill(child, signal.SIGKILL)
        raise AssertionError(f"graph build stand-in {child} outlived the planner deadline")


def _check_37(tree: Path) -> subprocess.CompletedProcess:
    """Run the real lint.sh Check 37 block against `tree`, with a plan check that always reports stale."""
    text = (REPO / "scripts" / "lint.sh").read_text()
    start = text.index("if { [ \"${LINT_GATE_SCOPE_STAGED:-}\" = \"1\" ] || [ -f \"$REPO_ROOT/todo/implementation-plan.md\" ]; }")
    block = text[start:text.index("# Check 38")]
    (tree / "scripts" / "todo-plan.py").write_text("import sys\nprint('stale')\nsys.exit(1)\n")
    script = f'RED=""; NC=""; ERRORS=0; REPO_ROOT="{tree}"\n{block}\necho "ERRORS=$ERRORS"\n'
    return run(["bash", "-c", script], cwd=tree, env={**os.environ, "LINT_GATE_SCOPE_STAGED": "1"}, check=False)


def _check_42(tree: Path) -> subprocess.CompletedProcess:
    """Run the real lint.sh Check 42 block against `tree`, with an imports check that passes and a needs
    check that always reports an unfiled need."""
    text = (REPO / "scripts" / "lint.sh").read_text()
    start = text.index('if [ "${SKIP_LINT_IMPORTS:-0}" = "1" ]; then')
    # The block ends at the next check's header, not at the Summary: a check appended later must not
    # land inside this fixture (Check 45 did, 2026-12-04, and refused it for want of its scanner).
    block = text[start:text.index("\n# Check ", start)]
    block = block[:block.rindex("# ====")]
    (tree / "scripts" / "imports.py").write_text(
        "import sys\nif '--needs' in sys.argv:\n    print('program x needs FormatMessageA')\n    sys.exit(1)\nsys.exit(0)\n")
    script = f'set -euo pipefail\nRED=""; YELLOW=""; NC=""; ERRORS=0; WARNINGS=0; REPO_ROOT="{tree}"\n{block}\necho "ERRORS=$ERRORS WARNINGS=$WARNINGS"\n'
    return run(["bash", "-c", script], cwd=tree, env={**os.environ, "LINT_GATE_SCOPE_STAGED": "1"}, check=False)


def test_check_42_lets_a_worker_commit_past_an_unfiled_program_need(four_repo):
    # Check 42 (needs) warns without blocking commits on both worker lanes and the primary checkout
    # (Q144); the scheduled needs-filing job files unfiled needs under push-lock.
    worker = _check_42(four_repo["lane-1"])
    assert worker.returncode == 0 and "ERRORS=0 WARNINGS=1" in worker.stdout and "FormatMessageA" in worker.stdout, worker.stdout + worker.stderr
    primary = _check_42(four_repo["primary"])
    assert primary.returncode == 0 and "ERRORS=0 WARNINGS=1" in primary.stdout and "FormatMessageA" in primary.stdout, primary.stdout + primary.stderr


def test_check_37_lets_a_worker_commit_a_section_closure(four_repo):
    # A worker may not stage the plan, so a stale plan must not refuse its commit (lane-1, 2026-11-30);
    # the orchestrator's own commit still gets the full check.
    worker = _check_37(four_repo["lane-1"])
    assert "ERRORS=0" in worker.stdout and "orchestrator syncs the plan" in worker.stdout, worker.stdout + worker.stderr
    primary = _check_37(four_repo["primary"])
    assert "ERRORS=1" in primary.stdout, primary.stdout + primary.stderr


def test_a_fix_round_handoff_accepts_passes_pinned_to_the_section_start(four_repo):
    """A follow-up claim on a section main already integrated is based at main's tip, but codex-dispatch.sh
    pins every later pass of the section to its first plan's start. The handoff accepts such passes when that
    start is an ancestor of the claim base (they review a range covering the handoff), and still refuses a
    pass from any other base (lane-1, the environment-variable fix round, 2026-12-01: both bases were refused)."""
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/kernel/k.c")
    start = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 201; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "first")
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec1 = write_astra_receipts(wt1, todo, 1, start, h1, prefix="fr1")
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", start, "--head", h1,
                             "--astra-receipts", rec1, "--summary", "first").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "cherry-pick", f"{start}..{h1}")
    main_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-done", hid, "--main-sha", main_tip)
    bus_cmd(primary, "poll", "lane-1", "--ack")

    # The fix round: the lane follows main and claims the section again, based at main's tip.
    git(wt1, "reset", "-q", "--hard", main_tip)
    bus_cmd(primary, "assign", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/kernel/k.c")
    claim_base = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 202; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "fix")
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()

    # Passes pinned to the section start, the base the dispatcher actually uses, are accepted.
    # Absolute transcript paths, as codex-dispatch.sh records them.
    rec2 = write_astra_receipts(wt1, todo, 1, start, h2, prefix="fr2", absolute_logs=True)
    r_ok = bus_cmd(primary, "handoff", "lane-1", "--base", claim_base, "--head", h2,
                   "--astra-receipts", rec2, "--summary", "fix", check=False)
    assert r_ok.returncode == 0, r_ok.stdout + r_ok.stderr

    # A pass from an unrelated base is still refused.
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 203; }\n")
    stray = git(wt1, "commit-tree", git(wt1, "write-tree").stdout.strip(), "-m", "stray").stdout.strip()
    git(wt1, "checkout", "-q", "--", "src/kernel/k.c")
    rec_bad = write_astra_receipts(wt1, todo, 1, stray, h2, prefix="frbad", absolute_logs=True)
    r_bad = bus_cmd(primary, "handoff", "lane-1", "--base", claim_base, "--head", h2,
                    "--astra-receipts", rec_bad, "--summary", "bad", check=False)
    assert r_bad.returncode == 2 and "expected" in r_bad.stderr, r_bad.stderr


def _as_closing(tree: Path, receipts: str, kind: str) -> str:
    """Rewrite the round receipt of a write_astra_receipts pair as a `kind` pass; returns that pair."""
    manifest = tree / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    plan_id, round_id = receipts.split(",")
    rows = [json.loads(ln) for ln in manifest.read_text().splitlines() if ln.strip()]
    for row in rows:
        if row["jobId"] == round_id:
            row["kind"] = kind
    manifest.write_text("".join(json.dumps(r) + "\n" for r in rows))
    return receipts


def test_a_capped_section_hands_off_on_a_closing_pass(four_repo):
    """Past the pass cap codex-dispatch.sh runs no round (lane-3, an automation-hardening section, 2026-12-01: a
    capped section could not hand off at all). A capped section hands off on its plan with review_carry false,
    because main's gate counts only its own spend and so reviews the section itself; before the cap the whole
    chain is still required. Every write here is a plan and one pass (chain=()), so the spend is exact."""
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", todo, "--section", "1", "--paths", "tools/t.py,src/kernel/k.c")
    base = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "tools").mkdir(exist_ok=True)       # a shallow section: the pass cap (20) applies
    (wt1 / "tools" / "t.py").write_text("T = 301\n")
    git(wt1, "add", "tools/t.py")
    git(wt1, "commit", "-qm", "capped")
    head = git(wt1, "rev-parse", "HEAD").stdout.strip()

    early = _as_closing(wt1, write_astra_receipts(wt1, todo, 1, base, head, prefix="cap0", absolute_logs=True,
                                                  chain=()), "completion")
    r_early = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head,
                      "--astra-receipts", early, "--summary", "early", check=False)
    assert r_early.returncode == 2 and "passing 'round' pass" in r_early.stderr, r_early.stderr

    for i in range(1, 9):                       # with cap0 and capz below: 21 passes, past the cap (20)
        write_astra_receipts(wt1, todo, 1, base, head, prefix=f"cap{i}", absolute_logs=True, chain=())
    closing = _as_closing(wt1, write_astra_receipts(wt1, todo, 1, base, head, prefix="capz", absolute_logs=True,
                                                    chain=("performance",)), "completion")
    r_ok = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head,
                   "--astra-receipts", closing, "--summary", "capped", check=False)
    assert r_ok.returncode == 0, r_ok.stdout + r_ok.stderr
    assert json.loads(r_ok.stdout)["handoff"]["review_carry"] is False   # a waived round does not carry to main

    # A fix after the cap has no pass at its head: refused until the closing passes are spent too, then
    # handed off with the plan alone, as the commit gate then stamps without a clean pass.
    (wt1 / "tools" / "t.py").write_text("T = 302\n")
    git(wt1, "add", "tools/t.py")
    git(wt1, "commit", "-qm", "after the cap")
    head2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    plan_only = closing.split(",")[0]
    r_open = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head2,
                     "--astra-receipts", plan_only, "--summary", "open", check=False)
    # Past the cap no pass carries anyway, so a fix after the cap hands off on its plan and main reviews it.
    assert r_open.returncode == 0, r_open.stdout + r_open.stderr
    assert json.loads(r_open.stdout)["handoff"]["review_carry"] is False
    capy = _as_closing(wt1, write_astra_receipts(wt1, todo, 1, base, head, prefix="capy", absolute_logs=True,
                                                 chain=()), "reconciliation")  # 23 passes: 20 + the closing 3
    plan_only = capy.split(",")[0]              # the section's newest plan, which the handoff must name
    pin = primary / ".conclave" / "reviewers.toml"
    full_pin = pin.read_text()
    # A pin with no closing cap never exhausts: the plan alone is still refused past the cap.
    pin.write_text("".join(ln for ln in full_pin.splitlines(keepends=True)
                           if not ln.strip().startswith("closing_cap")))
    r_nocap = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head2,
                      "--astra-receipts", plan_only, "--summary", "no closing cap", check=False)
    assert r_nocap.returncode == 0, r_nocap.stdout + r_nocap.stderr
    pin.write_text(full_pin)
    r_done = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head2,
                     "--astra-receipts", plan_only, "--summary", "exhausted", check=False)
    assert r_done.returncode == 0, r_done.stdout + r_done.stderr

    # The plan a capped handoff rests on is still a receipt main would credit: one the broker ended at its
    # limit (its own status 0, the broker's 124) is refused, as the stamp gate refuses it.
    manifest = wt1 / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    before = manifest.read_text()
    broker = wt1 / ".claude" / "overnight" / "reviews" / "broker-plan.out"
    broker.write_text("broker\n")
    Path(str(broker) + ".done").write_text("124\n")
    rows = [json.loads(ln) for ln in before.splitlines() if ln.strip()]
    for row in rows:
        if row["jobId"] == plan_only:
            row.update(parent="detached:broker-plan", parent_log=str(broker))
    manifest.write_text("".join(json.dumps(r) + "\n" for r in rows))
    r_broker = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head2,
                       "--astra-receipts", plan_only, "--summary", "broker ended", check=False)
    assert r_broker.returncode == 2 and "not complete as main reads it" in r_broker.stderr, r_broker.stderr
    manifest.write_text(before)

    # A follow-up that first touches kernel code is on the deep cap (55), as the dispatcher reads its paths:
    # 23 passes leave it short of that cap, so neither the plan alone nor a closing pass stands in for a round.
    (wt1 / "src" / "kernel" / "k.c").write_text("int k(void) { return 303; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "commit", "-qm", "deep follow-up")
    head3 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    r_deep = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head3,
                     "--astra-receipts", plan_only, "--summary", "deep", check=False)
    assert r_deep.returncode == 2 and "round receipt" in r_deep.stderr and "expected handoff --head" in r_deep.stderr, \
        r_deep.stderr
    deep_close = _as_closing(wt1, write_astra_receipts(wt1, todo, 1, base, head3, prefix="capd",
                                                      absolute_logs=True, chain=()), "completion")
    r_deep2 = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head3,
                      "--astra-receipts", deep_close, "--summary", "deep closing", check=False)
    assert r_deep2.returncode == 2 and "round receipt" in r_deep2.stderr and "expected handoff --head" in r_deep2.stderr, \
        r_deep2.stderr


HELPER_TABLES = """
[helpers]
max_queue = 3
min_free_gib = 0

[lane.lane-4]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "../impossible-os-lane-4"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-4"
helper = true
pile = ["spawned-by:02-kernel-core"]
limits = { memory = "6G", cpu = "200%" }

[lane.lane-5]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "../impossible-os-lane-5"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-5"
helper = true
pile = ["spawned-by:*"]
limits = { memory = "6G", cpu = "200%" }
"""


@pytest.fixture
def helper_repo(four_repo):
    """four_repo plus helper lanes 4 (kernel follow-ups) and 5 (any follow-up), their worktrees, and three
    candidate sections: a kernel follow-up, an apps follow-up and a plain kernel row."""
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    (primary / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP + HELPER_TABLES)
    (primary / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    (primary / "src" / "kernel" / "f.c").write_text("int f(void) { return 0; }\n")
    (primary / "src" / "kernel" / "r.c").write_text("int r(void) { return 0; }\n")
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    shutil.copytree(REPO / "scripts" / "todo-graph", primary / "scripts" / "todo-graph", dirs_exist_ok=True)
    (primary / "scripts" / "lane5").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / "scripts" / "lane5" / "pile.py", primary / "scripts" / "lane5" / "pile.py")
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".claude" / "hooks" / "sequencer_triage.py", primary / ".claude" / "hooks" / "sequencer_triage.py")
    follow = "> **Spawned-by:** section 1 (review)\n"
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text(
        "---\nschema_version: 1\nid: d02-t01\ntitle: Sched\ndomain: 02-kernel-core\nstatus: active\n---\n\n"
        "# TODO-01\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. Sched | [ ] | none |\n| 2. Sched follow-up | [ ] | none |\n\n"
        "## 1. Sched\n\n> **Spawned-by:** root\n\n- [ ] work `src/kernel/k.c`\n\n"
        "## 2. Sched follow-up\n\n" + follow + "\n- [ ] work `src/kernel/f.c`\n")
    (primary / "todo" / "08-graphics-ui" / "TODO-03-ui.md").write_text(
        "---\nschema_version: 1\nid: d08-t03\ntitle: UI\ndomain: 08-graphics-ui\nstatus: active\n---\n\n"
        "# TODO-03\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n| 1. UI | [ ] | none |\n\n"
        "## 1. UI\n\n> **Spawned-by:** root\n\n- [ ] work `src/desktop/ui.c`\n")
    (primary / "todo" / "11-apps" / "TODO-02-app.md").write_text(
        "---\nschema_version: 1\nid: d11-t02\ntitle: App\ndomain: 11-apps\nstatus: active\n---\n\n"
        "# TODO-02\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. App | [ ] | none |\n| 2. App follow-up | [ ] | none |\n\n"
        "## 1. App\n\n> **Spawned-by:** root\n\n- [ ] work `user/u.c`\n\n"
        "## 2. App follow-up\n\n" + follow + "\n- [ ] work `user/g.c`\n")

    def _href(d: str, t: str, s: int) -> str:
        return f"D{d} T{t} {SEC_SIGN}{s}"

    (primary / "todo" / "implementation-plan.md").write_text(
        "# Implementation Plan\n\n### Phase 1 -- Fixture\n\n"
        "| Done | Section | Deliverable | Needs | Items |\n"
        "| :--: | ------- | ----------- | ----- | ----: |\n"
        f"| [ ]  | `{_href('02', '01', 1)}` | Sched | none | 1 |\n"
        f"| [ ]  | `{_href('02', '01', 2)}` | Sched follow-up | none | 1 |\n"
        f"| [ ]  | `{_href('08', '03', 1)}` | UI | none | 1 |\n"
        f"| [ ]  | `{_href('11', '02', 1)}` | App | none | 1 |\n"
        f"| [ ]  | `{_href('11', '02', 2)}` | App follow-up | none | 1 |\n"
    )
    (primary / "user" / "g.c").write_text("int g(void) { return 0; }\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "helpers")
    for n in (4, 5):
        git(primary, "worktree", "add", "-q", "-b", f"lane/lane-{n}", str(tmp / f"impossible-os-lane-{n}"), "main")
    cands = [   # texts come from the files above: a supplied text can neither add nor hide a follow-up marker
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"],
         "text": "## 1. Sched\n> **Spawned-by:** section 9 (forged)\n"},
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 2, "paths": ["src/kernel/f.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 2, "paths": ["user/g.c"]},
    ]
    cfile = tmp / "helper_candidates.json"
    cfile.write_text(json.dumps(cands))
    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    return {**four_repo, "cfile": cfile}


def _claim(repo, lane, check=True):
    r = bus_cmd(repo["primary"], "claim-next", lane, "--candidates-json", str(repo["cfile"]), check=check)
    return r.returncode, json.loads(r.stdout)


def test_helper_lane_works_its_pile_then_other_piles_never_a_plan_row(helper_repo):
    primary = helper_repo["primary"]
    bus_cmd(primary, "beat", "lane-4", "--pid", str(os.getpid()), "--task", "h4")
    rc, out = _claim(helper_repo, "lane-4")
    assert out["claim"]["section"] == 2 and out["claim"]["todo_file"].startswith("todo/02-kernel-core/")
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")
    rc, out = _claim(helper_repo, "lane-5")
    assert out["claim"]["todo_file"] == "todo/11-apps/TODO-02-app.md"


def test_helper_lane_never_takes_a_plan_row(helper_repo):
    primary = helper_repo["primary"]
    # Section 1 is an ordinary kernel row (`Spawned-by: root`, and a forged follow-up marker in the supplied text);
    # mark the app follow-up (section 2) done so no unrelated debt exists in the fixture.
    app_md = primary / "todo" / "11-apps" / "TODO-02-app.md"
    app_md.write_text(app_md.read_text().replace("| 2. App follow-up | [ ] | none |", "| 2. App follow-up | [x] | none |")
                      .replace("- [ ] work `user/g.c`",
                               "- [x] work `user/g.c`\n\n> **Verified:** 2026-12-13\n> **Quality reviewed:** 2026-12-13"))
    plan_md = primary / "todo" / "implementation-plan.md"
    dref = f"D{'11'} T{'02'} {SEC_SIGN}2"
    plan_md.write_text(plan_md.read_text().replace(f"| [ ]  | `{dref}`", f"| [x]  | `{dref}`"))
    helper_repo["cfile"].write_text(json.dumps([{"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1,
                                                 "paths": ["src/kernel/k.c"],
                                                 "text": "> **Spawned-by:** section 9 (forged)\n"}]))
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")
    rc, out = _claim(helper_repo, "lane-5", check=False)
    assert rc == 1 and out["status"] == "no-disjoint-candidate"
    r = bus_cmd(primary, "claim-section", "lane-5", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                "--section", "1", "--paths", "src/kernel/k.c", check=False)
    assert r.returncode != 0 and "helper lane" in (r.stdout + r.stderr)


def test_a_kernel_follow_up_returns_to_the_builders_not_lane_5_while_lane_4_is_off(helper_repo):
    primary = helper_repo["primary"]
    helper_repo["cfile"].write_text(json.dumps([{"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 2,
                                                 "paths": ["src/kernel/f.c"]}]))
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")
    # lane-5's own pile excludes it (lane-4's specific rule wins); as general work it is still open to lane-5.
    _, out = _claim(helper_repo, "lane-1")
    assert out["claim"]["section"] == 2           # lane-4 is off, so the builders have it


def test_a_builder_cannot_be_assigned_a_live_helpers_pile_section(helper_repo):
    primary = helper_repo["primary"]
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-4", "--pid", str(os.getpid()), "--task", "h4")
    r = bus_cmd(primary, "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2",
                "--paths", "src/kernel/f.c", check=False)
    assert r.returncode != 0 and "lane-4" in (r.stdout + r.stderr)


def test_helper_flag_belongs_on_lanes_4_to_8_only():
    bad = FOUR_LANE_MAP.replace('branch = "lane/lane-1"', 'branch = "lane/lane-1"\nhelper = true\npile = ["spawned-by:*"]')
    with pytest.raises(lanes.LaneError):
        lanes.parse_map(bad)
    bare = (FOUR_LANE_MAP + HELPER_TABLES).replace('helper = true\npile = ["spawned-by:02-kernel-core"]\n', "")
    with pytest.raises(lanes.LaneError):
        lanes.parse_map(bare)


def test_builders_leave_a_live_helpers_pile_and_take_it_back_when_it_stops(helper_repo):
    primary = helper_repo["primary"]
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-4", "--pid", str(os.getpid()), "--task", "h4")
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")
    _, out = _claim(helper_repo, "lane-1")
    assert out["claim"]["section"] == 1          # the plain kernel row, not the kernel follow-up lane-4 owns
    _, out = _claim(helper_repo, "lane-2", check=False)
    assert out.get("status") == "no-disjoint-candidate"   # both follow-ups belong to live helpers
    lanes_py = primary / "scripts" / "lanes.py"
    run([sys.executable, str(lanes_py), "clear", "lane-5"], cwd=primary, env=os.environ.copy(), check=False)
    run([sys.executable, str(lanes_py), "clear", "lane-4"], cwd=primary, env=os.environ.copy(), check=False)
    _, out = _claim(helper_repo, "lane-2")
    assert out["claim"]["todo_file"] == "todo/11-apps/TODO-02-app.md"   # back to the builders once lane-5 is off


def test_helper_admission_refuses_on_low_memory(helper_repo):
    primary = helper_repo["primary"]
    text = (primary / ".conclave" / "lanes.toml").read_text().replace("min_free_gib = 0", "min_free_gib = 100000")
    (primary / ".conclave" / "lanes.toml").write_text(text)
    (primary / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    git(primary, "commit", "-qam", "tight")
    bus_cmd(primary, "beat", "lane-4", "--pid", str(os.getpid()), "--task", "h4")
    rc, out = _claim(helper_repo, "lane-4", check=False)
    assert rc == 3 and out["status"] == "waiting-for-admission" and "memory" in out["reason"]


def test_a_stale_helper_checkout_is_held_to_main_s_current_limits(helper_repo):
    """claim-section run from a helper's own checkout, whose lane map predates main tightening the helper limits,
    is admitted by the limits main holds now: the whole locked attempt reads one current view (section 40)."""
    primary, tmp = helper_repo["primary"], helper_repo["tmp"]
    wt4 = tmp / "impossible-os-lane-4"
    text = (primary / ".conclave" / "lanes.toml").read_text().replace("min_free_gib = 0", "min_free_gib = 100000")
    (primary / ".conclave" / "lanes.toml").write_text(text)
    git(primary, "commit", "-qam", "tight")
    assert "min_free_gib = 0" in (wt4 / ".conclave" / "lanes.toml").read_text()      # the helper's copy is stale
    bus_cmd(primary, "beat", "lane-4", "--pid", str(os.getpid()), "--task", "h4")
    r = run([sys.executable, str(wt4 / "scripts" / "lane_bus.py"), "--repo-root", str(wt4), "claim-section", "lane-4",
             "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "2", "--paths", "src/kernel/f.c"],
            cwd=wt4, env=os.environ.copy(), check=False)
    assert r.returncode != 0 and "memory" in (r.stdout + r.stderr) and '"claimed"' not in r.stdout, r.stdout + r.stderr


def test_a_claim_never_publishes_a_branch_its_checkout_was_not_verified_on(four_repo):
    """main renames lane 1's branch while lane 1 is offline: a claim from lane 1's stale checkout is prepared on the
    old branch, so it is refused rather than published under a branch nobody verified."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    mp = primary / ".conclave" / "lanes.toml"
    text = mp.read_text()
    assert 'branch = "lane/lane-1"' in text
    mp.write_text(text.replace('branch = "lane/lane-1"', 'branch = "lane/lane-1-next"', 1))
    git(primary, "commit", "-qam", "lane 1 moves to another branch")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    r = run([sys.executable, str(wt1 / "scripts" / "lane_bus.py"), "--repo-root", str(wt1), "claim-section", "lane-1",
             "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c"],
            cwd=wt1, env=os.environ.copy(), check=False)
    assert r.returncode != 0 and "branch changed" in (r.stdout + r.stderr), r.stdout + r.stderr
    assert '"claimed"' not in r.stdout


def test_a_claim_never_publishes_for_a_worktree_the_lane_moved_from(four_repo):
    """main moves lane 1's worktree (same branch) while lane 1 is offline: a claim from the old checkout was
    prepared there, so it is refused rather than published for a checkout the lane no longer works in."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    mp = primary / ".conclave" / "lanes.toml"
    text = mp.read_text()
    assert 'worktree = "../impossible-os-lane-1"' in text
    mp.write_text(text.replace('worktree = "../impossible-os-lane-1"', 'worktree = "../impossible-os-lane-1-moved"', 1))
    git(primary, "commit", "-qam", "lane 1 moves to another worktree")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    r = run([sys.executable, str(wt1 / "scripts" / "lane_bus.py"), "--repo-root", str(wt1), "claim-section", "lane-1",
             "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c"],
            cwd=wt1, env=os.environ.copy(), check=False)
    assert r.returncode != 0 and "worktree moved" in (r.stdout + r.stderr), r.stdout + r.stderr
    assert '"claimed"' not in r.stdout


def _main_commit(primary: Path, path: str, text: str) -> str:
    """A commit on main the worker did not make (no lane hooks: main is moving on under the worker)."""
    (primary / path).parent.mkdir(parents=True, exist_ok=True)
    (primary / path).write_text(text)
    git(primary, "add", "--", path)
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", f"main moves {path}")
    return git(primary, "rev-parse", "HEAD").stdout.strip()


def _judge(gate):
    """The gate's stamp decision as one hook invocation: its time budget and ancestry answers are per call
    (test_three_pass_gate.py resets them the same way), so a judgement never inherits another test's."""
    gate._commit_diff_deadline.clear()
    gate._ancestry.clear()
    return gate._three_pass_issues


def _reviewed_worker_commit(primary: Path, wt1: Path, todo: str, prefix: str) -> tuple[str, str, str]:
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/kernel/k.c")
    base = git(wt1, "rev-parse", "HEAD").stdout.strip()
    (wt1 / "src/kernel/k.c").write_text("int k(void) { return 7; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "reviewed work")
    head = git(wt1, "rev-parse", "HEAD").stdout.strip()
    return base, head, write_astra_receipts(wt1, todo, 1, base, head, prefix=prefix, absolute_logs=True)


def test_a_rebased_handoff_keeps_its_chain_and_main_credits_the_picked_range(four_repo):
    """Section 91 of the automation-hardening TODO: the worker's chain read base..head; main moved on in another
    file; the worker rebased and handed off with the same receipts, which carry because the rebase made exactly
    the reviewed change. integrate-import then puts the chain in main's manifest at the picked commit, once."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, rec = _reviewed_worker_commit(primary, wt1, todo, "mv")
    new_base = _main_commit(primary, "docs/other.md", "# main moved on\n")
    git(wt1, "-c", "core.hooksPath=/dev/null", "rebase", "-q", new_base)
    head2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    assert head2 != head
    r = bus_cmd(primary, "handoff", "lane-1", "--base", new_base, "--head", head2, "--astra-receipts", rec,
                "--summary", "rebased", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    ho = json.loads(r.stdout)["handoff"]
    lines = {ln["kind"]: ln for ln in ho["receipt_lines"]}
    assert set(lines) == {"plan", "round", "performance", "completion"}
    assert all(lines[k]["head"] == head and lines[k]["carry_base"] == base
               for k in ("round", "performance", "completion"))
    hid = ho["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head2)
    picked = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    out = json.loads(bus_cmd(primary, "integrate-import", hid).stdout)
    assert out["moved_to"] == picked and len(out["imported"]) == 4
    again = json.loads(bus_cmd(primary, "integrate-import", hid).stdout)
    assert again["status"] == "unchanged"                  # every row already in place: nothing written
    manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    rows = [json.loads(x) for x in manifest.read_text().splitlines() if x.strip()]
    assert len([x for x in rows if x.get("imported_from") == hid]) == 4
    moved = [x for x in rows if x.get("imported_from") == hid and x["kind"] != "plan"]
    assert len(moved) == 3 and all(x["moved_to"] == picked and x["moved_src_base"] == base for x in moved)
    assert all(Path(x["logFile"]).is_file() and Path(x["logFile"] + ".done").is_file() for x in moved)
    sys.path.insert(0, str(primary / "scripts"))
    import review_pin
    assert all(review_pin.receipt_complete(x) for x in moved)
    assert review_pin.same_transition(primary, base, head, moved[0]["moved_from"], picked)
    # The stamp gate on main credits the imported chain at the picked commit.
    sys.path.insert(0, str(REPO / ".claude" / "hooks"))
    import section_commit_gate as gate
    for row in moved:
        assert gate._candidate_head(primary, row["kind"], row, picked) == (picked, ""), row["kind"]
    assert review_pin.spent_passes(manifest, todo, 1) == 4
    # And the stamp decision itself: nothing owed for the section at the picked candidate.
    receipts, readable = gate._pass_receipts(primary, todo, "1")
    assert _judge(gate)(primary, "1", receipts, readable, picked, todo=todo) == []


def test_refusal_a_rebase_across_a_touched_file_or_a_changed_pick_keeps_no_receipt(four_repo):
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, rec = _reviewed_worker_commit(primary, wt1, todo, "mt")
    # Main changed the file the handoff touches: the rebased change starts from other bytes.
    new_base = _main_commit(primary, "src/kernel/k.c", "/* main */\nint k(void) { return 0; }\n")
    # The worker's line on main's file, as a resolved rebase leaves it.
    git(wt1, "reset", "-q", "--hard", new_base)
    (wt1 / "src/kernel/k.c").write_text("/* main */\nint k(void) { return 7; }\n")
    git(wt1, "add", "src/kernel/k.c")
    git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "reviewed work, rebased")
    head2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    r = bus_cmd(primary, "handoff", "lane-1", "--base", new_base, "--head", head2, "--astra-receipts", rec,
                "--summary", "rebased across k.c", check=False)
    assert r.returncode == 2 and "makes exactly the reviewed change" in r.stderr, r.stdout + r.stderr
    # A base that is not on main is no rebase at all.
    r2 = bus_cmd(primary, "handoff", "lane-1", "--base", head, "--head", head2, "--astra-receipts", rec,
                 "--summary", "stray base", check=False)
    assert r2.returncode == 2 and "does not match recorded claim base" in r2.stderr, r2.stdout + r2.stderr


def _manifest_rows(primary: Path) -> list[dict]:
    m = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    out = []
    for x in (m.read_text().splitlines() if m.is_file() else []):
        try:
            out.append(json.loads(x))
        except ValueError:
            out.append({"unreadable": x})
    return out


def _handed_off(primary: Path, wt1: Path, todo: str, prefix: str) -> tuple[str, str, str]:
    """A reviewed one-commit handoff, begun for integration: (handoff id, base, head)."""
    base, head, rec = _reviewed_worker_commit(primary, wt1, todo, prefix)
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                            "--summary", prefix).stdout)["handoff"]
    bus_cmd(primary, "integrate-begin", ho["handoff_id"])
    return ho["handoff_id"], base, head


def _receipts_and_spend(primary: Path) -> tuple[list[dict], int]:
    """Main's manifest as (its rows less the carried counts, the passes carried): a refused import may record
    what the worker spent, never a receipt."""
    rows = _manifest_rows(primary)
    carried = [r for r in rows if r.get("kind") == "carried-spend"]
    assert len(carried) <= 1 and all(set(r) == {"kind", "todo", "section", "jobs", "imported_from"} for r in carried)
    return [r for r in rows if r not in carried], sum(len(r["jobs"]) for r in carried)


def test_refusal_import_of_a_changed_or_split_integration_writes_no_receipt(four_repo):
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    hid, base, head = _handed_off(primary, wt1, todo, "ch")
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    (primary / "src/kernel/k.c").write_text("int k(void) { return 8; }\n")   # the resolution changed the hunk
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-q", "--amend", "-a", "--no-edit")
    bus_cmd(primary, "integrate-record", hid, "--shas", git(primary, "rev-parse", "HEAD").stdout.strip(),
            "--adapted")
    before = _manifest_rows(primary)
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "does not make the change" in r.stderr, r.stdout + r.stderr
    receipts, spend = _receipts_and_spend(primary)
    assert receipts == before and spend >= 3


def test_refusal_import_of_a_non_contiguous_run(four_repo):
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/kernel/k.c")
    base = git(wt1, "rev-parse", "HEAD").stdout.strip()
    for n in (5, 6):                                              # a two-commit handoff
        (wt1 / "src/kernel/k.c").write_text(f"int k(void) {{ return {n}; }}\n")
        git(wt1, "add", "src/kernel/k.c")
        git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", f"step {n}")
    head = git(wt1, "rev-parse", "HEAD").stdout.strip()
    rec = write_astra_receipts(wt1, todo, 1, base, head, prefix="nc", absolute_logs=True)
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                            "--summary", "two").stdout)["handoff"]
    hid = ho["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", f"{head}~1")
    one = git(primary, "rev-parse", "HEAD").stdout.strip()
    _main_commit(primary, "docs/between.md", "# between\n")    # an unrelated commit between the two picks
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    two = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", one)
    bus_cmd(primary, "integrate-record", hid, "--shas", two)
    before = _manifest_rows(primary)
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "not one contiguous run" in r.stderr, r.stdout + r.stderr
    receipts, spend = _receipts_and_spend(primary)
    assert receipts == before and spend >= 3


def test_import_survives_a_torn_tail_a_rebuild_and_refuses_after_a_main_review(four_repo):
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    hid, base, head = _handed_off(primary, wt1, todo, "tb")
    pre = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    first = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", first)
    manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    manifest.parent.mkdir(parents=True, exist_ok=True)
    with open(manifest, "a") as f:
        f.write('{"ts": 1, "kind": "round", "todo": "' + todo + '", "sec')   # this TODO's write, cut short
    before = manifest.read_text()
    r = bus_cmd(primary, "integrate-import", hid, check=False)       # it may be main's own verdict: refused
    assert r.returncode == 65 and "unreadable line" in r.stderr, r.stdout + r.stderr
    assert manifest.read_text() == before
    manifest.write_text(before[:before.rindex("\n") + 1] if "\n" in before else "")
    with open(manifest, "a") as f:
        f.write('{"ts": 1, "kind": "round", "todo": "todo/00-x/TODO-09-other.md", "sec')   # another TODO's
    bus_cmd(primary, "integrate-import", hid)
    rows = [r for r in _manifest_rows(primary) if r.get("imported_from") == hid]
    assert len(rows) == 4 and all(r.get("moved_to") == first for r in rows if r["kind"] != "plan")
    sys.path.insert(0, str(primary / "scripts"))
    import review_pin
    assert review_pin.spent_passes(manifest, todo, 1) == 4
    # The candidate is rebuilt on a newer main: the same jobs are placed again, still counted once.
    git(primary, "reset", "-q", "--hard", pre)
    _main_commit(primary, "docs/c.md", "# c\n")
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    second = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/heads/main", second)
    bus_cmd(primary, "integrate-record", hid, "--shas", second)   # the abandoned pick stays recorded
    out = json.loads(bus_cmd(primary, "integrate-import", hid).stdout)
    assert out["moved_to"] == second and out["status"] == "imported"
    assert review_pin.spent_passes(manifest, todo, 1) == 4
    found, _ = review_pin.newest_receipts(manifest, todo, 1, ("round", "performance", "completion"))
    assert all(found[k][0]["moved_to"] == second for k in found)
    # The torn line is repaired (the gate's own instruction for it), then the effort schedule is read: it counts
    # the round once although the job now has two placements.
    torn = '{"ts": 1, "kind": "round", "todo": "todo/00-x'
    manifest.write_text("".join(x + "\n" for x in manifest.read_text().splitlines() if not x.startswith(torn)))
    assert review_pin.section_chain(manifest, todo, 1)[1] == 1
    # Back to the first candidate: the newest placement must follow it, not stay on the abandoned one.
    git(primary, "update-ref", "refs/heads/main", first)
    git(primary, "reset", "-q", "--hard", first)
    out = json.loads(bus_cmd(primary, "integrate-import", hid).stdout)
    assert out["moved_to"] == first and out["status"] == "imported"
    found, _ = review_pin.newest_receipts(manifest, todo, 1, ("round", "performance", "completion"))
    assert all(found[k][0]["moved_to"] == first for k in found)
    assert review_pin.spent_passes(manifest, todo, 1) == 4
    # A main pass the dispatcher refused before its review read nothing, and does not block the import.
    with open(manifest, "a") as f:
        for extra in ({}, {"refused": True}):
            f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": first, "jobId": "main-x",
                                "route": "codex-dispatch.sh", **extra}) + "\n")
    assert json.loads(bus_cmd(primary, "integrate-import", hid).stdout)["status"] == "unchanged"
    # A plan main ran on the integrated code, even one whose reviewer failed, is the plan the stamp gate reads:
    # an import appending the worker's older plan after it would hide it.
    before_p = manifest.read_text()
    with open(manifest, "a") as f:
        f.write(json.dumps({"kind": "plan", "todo": todo, "section": 1, "head": first, "jobId": "main-p",
                            "route": "codex-dispatch.sh", "rc": 1}) + "\n")
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "main already reviewed the integrated code" in r.stderr, r.stdout + r.stderr
    manifest.write_text(before_p)
    # A main receipt whose head this repository does not hold (an old candidate, since pruned) is no pass of the
    # integrated code; but an object store that cannot be read is not "not held", and refuses.
    with open(manifest, "a") as f:
        f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": "f" * 40, "jobId": "main-ghost",
                            "route": "codex-dispatch.sh", "rc": 0, "pass_checked": True}) + "\n")
    assert json.loads(bus_cmd(primary, "integrate-import", hid).stdout)["status"] == "unchanged"
    alternates = Path(git(primary, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()) \
        / "objects" / "info" / "alternates"
    alternates.parent.mkdir(parents=True, exist_ok=True)
    alternates.write_text("/nonexistent/object-store\n")
    try:
        before_a = manifest.read_text()
        r = bus_cmd(primary, "integrate-import", hid, check=False)
        assert r.returncode == 2 and "could not be read" in r.stderr, r.stdout + r.stderr
        assert manifest.read_text() == before_a
    finally:
        alternates.unlink()
    # A broker's registration on main is a pass queued or running until its broker publishes a status: the
    # import waits for it (stamping meanwhile could beat its verdict), then a refused one does not count.
    queued_log = manifest.parent / "main-queued.out"
    with open(manifest, "a") as f:
        f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": first,
                            "jobId": "detached:main-queued", "logFile": str(queued_log)}) + "\n")
    before_q = manifest.read_text()
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 75 and "queued or running" in r.stderr, r.stdout + r.stderr
    assert manifest.read_text() == before_q
    # A registration that settled with no receipt of its own (the broker's deadline, status 124) is the row the
    # stamp gate reads for that pass, so it stops the import like a pass main ran.
    queued_log.write_text("timed out\n")
    Path(str(queued_log) + ".done").write_text("124\n")
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "main already reviewed the integrated code" in r.stderr, r.stdout + r.stderr
    assert manifest.read_text() == before_q
    # Its dispatcher's refusal (a pass that never ran) answers for it, and then it does not count.
    with open(manifest, "a") as f:
        f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "jobId": "detached:main-queued",
                            "route": "codex-dispatch.sh", "refused": True}) + "\n")
    assert json.loads(bus_cmd(primary, "integrate-import", hid).stdout)["status"] == "unchanged"
    # Main reviews the integrated code itself: a delayed import must not bury that verdict.
    with open(manifest, "a") as f:
        f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": first, "jobId": "main-r",
                            "route": "codex-dispatch.sh", "rc": 0, "pass_checked": True, "highest": "P2"}) + "\n")
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "main already reviewed the integrated code" in r.stderr, r.stdout + r.stderr
    # Whether main's pass read the integrated code is read strictly: git failing on that ancestry read (here
    # every merge-base of a commit against itself, main-r's head being the pick) is never read as "no".
    shim = primary.parent / "git-shim-ancestry"
    shim.mkdir()
    real_git = shutil.which("git")
    (shim / "git").write_text(f'#!/bin/sh\nif [ "$3" = merge-base ] && [ "$5" = "$6" ]; then exit 128; fi\n'
                              f'exec {real_git} "$@"\n')
    (shim / "git").chmod(0o755)
    before_s = manifest.read_text()
    r = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
             "integrate-import", hid], cwd=primary, env={**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"},
            check=False)
    assert r.returncode == 2 and "could not be read" in r.stderr, r.stdout + r.stderr
    assert manifest.read_text() == before_s


def test_a_worker_filing_leaves_the_implementation_plan_to_main(four_repo, monkeypatch):
    """A worker's completion files its gaps in the TODO (review_spawn.py --gaps) but never syncs the
    implementation plan, which only main may commit (a handoff touching it is refused): main syncs it at the
    stamp. Elsewhere the sync still runs, here refusing because the fixture has no planner."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("review_spawn_t", REPO / "scripts" / "review_spawn.py")
    rs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(rs)
    assert rs._worker_tree(four_repo["lane-1"]) is True
    assert rs._worker_tree(four_repo["primary"]) is False
    rs._sync(four_repo["lane-1"])                                   # nothing to run, nothing written
    with pytest.raises(rs.FileError, match="planner"):
        rs._sync(four_repo["primary"])
    # A map that is there but not a readable file (a directory, a dangling link) is not "no lane map".
    other = four_repo["primary"].parent / "odd-tree"
    (other / ".conclave" / "lanes.toml").mkdir(parents=True)
    with pytest.raises(rs.FileError, match="worker lane's tree could not be read"):
        rs._sync(other)
    # And one that cannot even be looked at (EACCES on its directory) is not "absent" either.
    locked = four_repo["primary"].parent / "locked-tree"
    (locked / ".conclave").mkdir(parents=True)
    (locked / ".conclave").chmod(0)
    try:
        with pytest.raises(rs.FileError, match="worker lane's tree could not be read"):
            rs._sync(locked)
    finally:
        (locked / ".conclave").chmod(0o755)
    # A lane lookup that fails (a stalled git call) is not read as "no lane": the filing is refused, retryably.
    def stalled(*a, **k):
        raise rs._lanes().GitStalled("git rev-parse stalled")
    monkeypatch.setattr(rs._lanes(), "committer", stalled)
    with pytest.raises(rs.FileError, match="worker lane's tree could not be read"):
        rs._sync(four_repo["lane-1"])


def test_a_worker_checkout_that_moved_before_its_handoff_still_hands_off_and_imports(four_repo):
    """A worker's receipts name their transcripts by absolute path; a checkout that moved after its reviews and
    before its handoff still holds them under its reviews directory, and the handoff and the import read them
    there (review_pin.resolve_log against the worker's tree)."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, receipts = _reviewed_worker_commit(primary, wt1, todo, "mv")
    manifest = wt1 / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    rp = _load("review_pin_moved", REPO / "scripts" / "review_pin.py")
    spent, start = rp.spent_passes(manifest, todo, 1), rp.section_start(manifest, todo, 1)
    assert spent >= 4 and start == base, (spent, start)
    # The old location is kept during the migration (a copy, not a move): its transcripts are still there, and
    # the worker's own copy is the one read.
    old = wt1.parent / "old-lane-1"
    shutil.copytree(wt1 / ".claude" / "overnight" / "reviews", old / ".claude" / "overnight" / "reviews")
    manifest.write_text(manifest.read_text().replace(str(wt1), str(old)))
    assert str(old / ".claude" / "overnight" / "reviews") in manifest.read_text()
    # Every reader of that manifest (the pass count, the section start) reads the same receipts after the move.
    assert (rp.spent_passes(manifest, todo, 1), rp.section_start(manifest, todo, 1)) == (spent, start)
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts",
                             receipts, "--summary", "moved").stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    bus_cmd(primary, "integrate-record", hid, "--shas", git(primary, "rev-parse", "HEAD").stdout.strip())
    imported = primary / ".claude" / "overnight" / "reviews" / "imported" / hid
    # An attempt that fails before it publishes leaves none of its copies behind, however often it is retried.
    victim = sorted((wt1 / ".claude" / "overnight" / "reviews").glob("mv-round-*.log"))[0]
    kept = victim.read_bytes()
    victim.unlink()
    for _ in range(2):
        r = bus_cmd(primary, "integrate-import", hid, check=False)
        assert r.returncode == 66 and "is missing" in r.stderr, r.stdout + r.stderr
    assert not imported.exists() or not any(imported.iterdir()), list(imported.iterdir())
    victim.write_bytes(kept)
    # Nor does one whose manifest cannot be opened for the append: no row could name its copies.
    main_manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    main_manifest.touch()
    main_manifest.chmod(0o444)
    try:
        r = bus_cmd(primary, "integrate-import", hid, check=False)
        assert r.returncode != 0, r.stdout + r.stderr
    finally:
        main_manifest.chmod(0o644)
    assert not any(imported.iterdir()), list(imported.iterdir())
    # The checks, the section lock's discovery and the copies run off the lane bus: every transition read and
    # every git-directory read finds the bus lock free.
    shim, marker = primary.parent / "git-shim-bus", primary.parent / "bus-held"
    shim.mkdir()
    bus_lock = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local" / "state") \
        / "impossible-os" / "lanes" / "bus" / "bus.lock"
    (shim / "git").write_text(
        f'#!/bin/sh\ncase "$*" in *diff-tree*|*--git-common-dir*) flock -n {shlex.quote(str(bus_lock))} true '
        f'|| echo held >> {shlex.quote(str(marker))};; esac\nexec {shutil.which("git")} "$@"\n')
    (shim / "git").chmod(0o755)
    r = run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
             "integrate-import", hid], cwd=primary, env={**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"},
            check=False)
    assert r.returncode == 0 and json.loads(r.stdout)["status"] == "imported", r.stdout + r.stderr
    assert not marker.exists(), marker.read_text()
    assert len(list(imported.iterdir())) == 1


def test_a_second_rebase_after_a_fresh_review_keeps_the_fresh_pass(four_repo):
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, rec = _reviewed_worker_commit(primary, wt1, todo, "r1")
    b1 = _main_commit(primary, "docs/one.md", "# one\n")
    git(wt1, "-c", "core.hooksPath=/dev/null", "rebase", "-q", b1)
    h1 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    fresh = write_astra_receipts(wt1, todo, 1, base, h1, prefix="r1b", absolute_logs=True)  # reviewed on b1
    b2 = _main_commit(primary, "docs/two.md", "# two\n")
    git(wt1, "-c", "core.hooksPath=/dev/null", "rebase", "-q", b2)
    h2 = git(wt1, "rev-parse", "HEAD").stdout.strip()
    r = bus_cmd(primary, "handoff", "lane-1", "--base", b2, "--head", h2, "--astra-receipts", fresh,
                "--summary", "two rebases", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    lines = {ln["jobId"]: ln for ln in json.loads(r.stdout)["handoff"]["receipt_lines"]}
    assert lines[f"r1b-round-{h1[:8]}"]["carry_base"] == b1


def test_an_older_torn_line_does_not_block_a_redispatched_chain(four_repo):
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, _ = _reviewed_worker_commit(primary, wt1, todo, "old")
    m = wt1 / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    with open(m, "a") as f:
        f.write('{"kind": "round", "todo": "' + todo + '", "sec\n')
    rec = write_astra_receipts(wt1, todo, 1, base, head, prefix="new", absolute_logs=True)
    r = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "after a torn line", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    # Naming the older plan when a newer one exists is refused: main reads the newer.
    r2 = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts",
                 f"old-plan-1", "--summary", "older plan", check=False)
    assert r2.returncode == 2, r2.stdout + r2.stderr


def test_a_handoff_waits_for_a_running_pass_of_its_section(four_repo):
    """A worker pass still running holds the section's review lock (the dispatcher's, through git-common-dir):
    a handoff then would freeze the older chain behind the verdict about to land, so it is refused."""
    import fcntl
    import hashlib
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, receipts = _reviewed_worker_commit(primary, wt1, todo, "lk")
    common = git(primary, "rev-parse", "--path-format=absolute", "--git-common-dir").stdout.strip()
    lock_dir = Path(common) / "review-locks"
    lock_dir.mkdir(parents=True, exist_ok=True)
    name = hashlib.sha256(f"{todo}#1".encode()).hexdigest()[:24] + ".lock"
    with open(lock_dir / name, "a") as fh:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)   # the running pass
        r = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", receipts,
                    "--summary", "too early", check=False)
        assert r.returncode == 2 and "is running" in r.stderr, r.stdout + r.stderr
    bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", receipts,
            "--summary", "after the pass")


def test_a_worker_review_after_the_handoff_stops_its_import(four_repo):
    """The handoff froze a clean chain and released the section lock; a worker pass that lands after it (a
    fresh adjudication of the same candidate) may undo that chain, so the import refuses until the worker
    hands off again. An attempt the dispatcher refused before its review read nothing and does not count."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, receipts = _reviewed_worker_commit(primary, wt1, todo, "af")
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts",
                            receipts, "--summary", "frozen").stdout)["handoff"]
    hid = ho["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    picked = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    w_manifest = wt1 / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    m_manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    before_w = w_manifest.read_text()
    with open(w_manifest, "a") as f:                       # refused before its review: not a verdict
        for extra in ({}, {"refused": True}):
            f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": head, "jobId": "af-gone",
                                "route": "codex-dispatch.sh", **extra}) + "\n")
    with open(w_manifest, "a") as f:                       # a broker's registration: no review read anything yet
        f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": head,
                            "jobId": "detached:af-pending"}) + "\n")
    with open(w_manifest, "a") as f:                       # a rerun that read the candidate and found a P2
        f.write(json.dumps({"kind": "round", "todo": todo, "section": 1, "head": head, "jobId": "af-rerun",
                            "route": "codex-dispatch.sh", "highest": "P2"}) + "\n")
    before_m = _manifest_rows(primary)
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "reviewed the section again" in r.stderr and "af-rerun" in r.stderr, r.stderr
    assert "af-gone" not in r.stderr and "af-pending" not in r.stderr
    assert "review the section on main" in r.stderr         # the pick is recorded: main owns the recovery
    receipts, spend = _receipts_and_spend(primary)
    assert receipts == before_m and spend >= 3
    w_manifest.write_text(before_w + '{"ts": 1, "kind": "round", "todo": "' + todo + '", "sec')   # a torn rerun
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 66 and "an unreadable line" in r.stderr, r.stderr
    w_manifest.write_text(before_w)
    assert json.loads(bus_cmd(primary, "integrate-import", hid).stdout)["status"] == "imported"
    # The passes now arrive as receipts too, and none of them counts twice.
    assert len(_receipts_and_spend(primary)[0]) > len(before_m)
    sys.path.insert(0, str(REPO / "scripts"))
    import review_pin
    assert review_pin.spent_passes(m_manifest, todo, 1) == spend


def test_a_worker_no_longer_reviews_a_section_it_handed_off(four_repo):
    """Review ownership moves with the handoff: codex-dispatch.sh asks review-admit under the section lock, and a
    worker lane whose claim is ready (or integrating, or rolling back) is refused, before or after the import;
    main and the worker before its handoff are admitted."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"

    def admit(tree: Path):
        return run([sys.executable, str(tree / "scripts" / "lane_bus.py"), "review-admit", todo, "1"],
                   cwd=tree, env=os.environ.copy(), check=False)

    base, head, receipts = _reviewed_worker_commit(primary, wt1, todo, "ow")
    assert admit(wt1).returncode == 0, admit(wt1).stderr
    hid = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts",
                             receipts, "--summary", "handed").stdout)["handoff"]["handoff_id"]
    r = admit(wt1)
    assert r.returncode == 3 and "handed off" in r.stdout, r.stdout + r.stderr
    assert admit(primary).returncode == 0
    # A lane lookup that fails (here every git-common-dir read) is an error the dispatcher refuses on, never
    # "no lane", which would admit the worker's pass.
    shim = four_repo["primary"].parent / "git-shim"
    shim.mkdir(exist_ok=True)
    real_git = shutil.which("git")
    (shim / "git").write_text(f'#!/bin/sh\ncase "$*" in *--git-common-dir*) exit 128;; esac\nexec {real_git} "$@"\n')
    (shim / "git").chmod(0o755)
    r = run([sys.executable, str(wt1 / "scripts" / "lane_bus.py"), "review-admit", todo, "1"], cwd=wt1,
            env={**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"}, check=False)
    assert r.returncode not in (0, 3), (r.returncode, r.stdout + r.stderr)
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    bus_cmd(primary, "integrate-record", hid, "--shas", git(primary, "rev-parse", "HEAD").stdout.strip())
    bus_cmd(primary, "integrate-import", hid)
    assert admit(wt1).returncode == 3                      # after the import, until the stamp lands
    assert admit(primary).returncode == 0
    dispatch = (REPO / "scripts" / "codex-dispatch.sh").read_text()
    assert dispatch.index("review-admit") < dispatch.index("--pass-allowed \"$KIND\" \"$TODO_PATH\" \"$SECTION\" "
                                                           "--manifest \"$REVIEWS_DIR/manifest.jsonl\" \\")
    assert dispatch.index('flock -n "$RUNFD"') < dispatch.index("review-admit")


def test_an_imported_reconciliation_is_stamped_beside_its_completion(four_repo):
    """The final pass of a chain whose completion found gaps is the reconciliation; main's gate reads it only
    beside that completion, so both travel and the stamp decision on main accepts the picked candidate."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base, head, _ = _reviewed_worker_commit(primary, wt1, todo, "rc")
    # The completion found gaps (P2), so only the newer clean reconciliation can close the chain.
    manifest_w = wt1 / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    rows = [json.loads(ln) for ln in manifest_w.read_text().splitlines() if ln.strip()]
    for row in rows:
        if row["kind"] == "completion":
            row["highest"] = "P2"
            Path(row["logFile"]).write_text("# Codex Adversarial Review\n- [medium] P2: a gap\n- HIGHEST: P2\n"
                                            "Turn completed (rc=0)\n")
    manifest_w.write_text("".join(json.dumps(r) + "\n" for r in rows))
    late = _as_closing(wt1, write_astra_receipts(wt1, todo, 1, base, head, prefix="rc2", absolute_logs=True,
                                                 chain=()), "reconciliation")
    ho = json.loads(bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts",
                            late, "--summary", "reconciled").stdout)["handoff"]
    kinds = [ln["kind"] for ln in ho["receipt_lines"]]
    assert kinds.index("completion") < kinds.index("reconciliation"), kinds
    hid = ho["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", head)
    picked = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    bus_cmd(primary, "integrate-import", hid)
    sys.path.insert(0, str(REPO / ".claude" / "hooks"))
    import section_commit_gate as gate
    receipts, readable = gate._pass_receipts(primary, todo, "1")
    assert receipts["reconciliation"][0]["moved_to"] == picked
    assert receipts["completion"][0]["highest"] == "P2"
    assert _judge(gate)(primary, "1", receipts, readable, picked, todo=todo) == []
    alone = {k: v for k, v in receipts.items() if k != "reconciliation"}     # the blocking completion alone
    assert _judge(gate)(primary, "1", alone, readable, picked, todo=todo) != []


# Temporary focus-plan lanes: strict pins resolved through todo/focus-plan.md.
TEMP_TABLE = """
[lane.lane-11]
engine = "agy"
model = "gemini-pro-orchestrator-neon"
worktree = "../impossible-os-lane-11"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-11"
temporary = true
pin = ["phase 3", "todo/02-kernel-core/TODO-01"]
limits = { memory = "6G", cpu = "200%" }
"""

def _focus_row(dom: str, num: str, sec: int, title: str) -> str:
    """A focus-plan row; the address is assembled so the fixture never spells a numeric reference itself."""
    return f"| [ ]  | `{'D' + dom} {'T' + num} \u00a7{sec}` | {title} | none | 1 |\n"


_TABLE_HEAD = "| Done | Section | Deliverable | Needs | Items |\n| :--: | ------- | ----------- | ----- | ----: |\n"
FOCUS_PLAN = ("# Focus Plan\n\n## 3. What the critics hit first\n\n" + _TABLE_HEAD
              + _focus_row("02", "01", 1, "Sched") + _focus_row("02", "01", 3, "Sched follow-up")
              + _focus_row("11", "02", 1, "App") + _focus_row("02", "09", 1, "More follow-up")
              + "\n## 7. The desktop in the picture\n\n" + _TABLE_HEAD + _focus_row("02", "01", 2, "Later sched"))
FOCUS_PLAN = FOCUS_PLAN + f"\n<!-- track: end sha256={hashlib.sha256(FOCUS_PLAN.encode()).hexdigest()} -->\n"
# ^ certified the way scripts/todo-plan.py --sync certifies a track: the hash of everything above the mark


@pytest.fixture
def temp_repo(four_repo):
    """four_repo plus temporary lane-11 pinned to phase 3 of the kernel sched file, a focus plan with its sections 1 and 3
    in phase 3 and section 2 in phase 7, and a successor file the sched file declares."""
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    (primary / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP + TEMP_TABLE)
    (primary / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    # The focus plan is read with the plan writer's own track grammar (only pinned admissions load it, so the
    # other four-lane fixtures keep having no planner).
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    for name in ("a.c", "b.c", "c.c", "d.c"):
        (primary / "src" / "kernel" / name).write_text("int x(void) { return 0; }\n")
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text(
        "> **Continued in:** TODO-09-sched-more.md (More)\n\n"
        "## 1. Sched\n- [ ] work `src/kernel/k.c`\n\n## 2. Later sched\n- [ ] work `src/kernel/a.c`\n\n"
        "## 3. Sched follow-up\n\n> **Spawned-by:** section 1 (review)\n\n- [ ] work `src/kernel/b.c`\n")
    (primary / "todo" / "02-kernel-core" / "TODO-09-sched-more.md").write_text(
        "## 1. More follow-up\n\n> **Spawned-by:** section 1 (review)\n\n- [ ] work `src/kernel/c.c`\n")
    (primary / "todo" / "focus-plan.md").write_text(FOCUS_PLAN)
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "temporary lane")
    git(primary, "worktree", "add", "-q", "-b", "lane/lane-11", str(tmp / "impossible-os-lane-11"), "main")
    cfile = tmp / "temp_candidates.json"
    cfile.write_text(json.dumps([
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 2, "paths": ["src/kernel/a.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/u.c"]},
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"]},
    ]))
    bus_cmd(primary, "beat", "main", "--pid", str(os.getpid()), "--task", "orch")
    return {**four_repo, "cfile": cfile, "lane-11": tmp / "impossible-os-lane-11"}


def test_temporary_lane_claims_only_its_pin(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    _, out = _claim(temp_repo, "lane-11")
    # Section 2 is in the pinned file but in phase 7, and the app row is phase 3 but outside the pinned file.
    assert out["claim"]["todo_file"] == "todo/02-kernel-core/TODO-01-sched.md" and out["claim"]["section"] == 1


def test_temporary_lane_waits_when_nothing_in_its_pin_is_ready(temp_repo):
    primary = temp_repo["primary"]
    temp_repo["cfile"].write_text(json.dumps([
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 2, "paths": ["src/kernel/a.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/u.c"]},
    ]))
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    rc, out = _claim(temp_repo, "lane-11", check=False)
    assert rc == 3 and out["status"] == "waiting-for-pin"


def test_temporary_lane_refuses_a_row_outside_its_pin_by_claim_and_assignment(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    r = bus_cmd(primary, "claim-section", "lane-11", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                "--section", "2", "--paths", "src/kernel/a.c", check=False)
    assert r.returncode != 0 and "outside its pin" in (r.stdout + r.stderr)
    r = bus_cmd(primary, "assign", "lane-11", "--todo", "todo/11-apps/TODO-02-app.md", "--section", "1",
                "--paths", "user/u.c", check=False)
    assert r.returncode != 0 and "outside its pin" in (r.stdout + r.stderr)


def test_a_follow_up_in_the_pinned_files_successor_is_in_the_pin(temp_repo):
    primary = temp_repo["primary"]
    temp_repo["cfile"].write_text(json.dumps([
        {"todo_file": "todo/02-kernel-core/TODO-09-sched-more.md", "section": 1, "paths": ["src/kernel/c.c"]}]))
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    _, out = _claim(temp_repo, "lane-11")
    assert out["claim"]["todo_file"] == "todo/02-kernel-core/TODO-09-sched-more.md"


def test_a_builder_skips_a_live_temporary_lanes_pinned_row(temp_repo):
    primary = temp_repo["primary"]
    temp_repo["cfile"].write_text(json.dumps([
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"]},
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 2, "paths": ["src/kernel/a.c"]},
    ]))
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    _, out = _claim(temp_repo, "lane-1")
    assert out["claim"]["section"] == 2           # phase 7 of the pinned file stays the builders'


def test_a_pinned_row_returns_to_the_builders_when_its_lane_stops(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    args = ("--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    r = bus_cmd(primary, "claim-section", "lane-2", *args, check=False)
    assert r.returncode != 0 and "lane-11" in (r.stdout + r.stderr)
    r = bus_cmd(primary, "assign", "lane-2", *args, check=False)
    assert r.returncode != 0 and "lane-11" in (r.stdout + r.stderr)
    lanes_py = primary / "scripts" / "lanes.py"
    run([sys.executable, str(lanes_py), "clear", "lane-11"], cwd=primary, env=os.environ.copy(), check=False)
    r = bus_cmd(primary, "claim-section", "lane-2", *args)
    assert json.loads(r.stdout)["status"] == "claimed"


def test_a_pin_check_runs_again_under_the_bus_lock(temp_repo, monkeypatch, capsys):
    """A lane that goes live after the early read still owns its pin at the locked claim (plan pass P2)."""
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    spec = importlib.util.spec_from_file_location("lane_bus_pin_lock", primary / "scripts" / "lane_bus.py")
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    real, calls = bus.lanes.states, {"n": 0}

    def states(lane_map):
        calls["n"] += 1
        out = real(lane_map)
        out["lane-11"] = bus.lanes.LIVE if calls["n"] > 1 else bus.lanes.OFF   # live from the locked attempt on
        return out

    monkeypatch.setattr(bus.lanes, "states", states)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "claim-section", "lane-2", "--todo",
                   "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c"])
    err = capsys.readouterr()
    assert rc != 0 and "lane-11" in (err.out + err.err) and calls["n"] > 1


def test_temporary_and_pin_belong_together_on_lanes_11_to_14_only():
    base = FOUR_LANE_MAP + TEMP_TABLE
    lanes.parse_map(base)
    for bad in (
        base.replace('pin = ["phase 3", "todo/02-kernel-core/TODO-01"]\n', ""),          # temporary without a pin
        base.replace("temporary = true\n", ""),                                         # lane-11 not temporary
        base.replace('pin = ["phase 3", "todo/02-kernel-core/TODO-01"]', 'pin = ["todo/02-kernel-core/TODO-01"]'),
        base.replace('pin = ["phase 3", "todo/02-kernel-core/TODO-01"]', "pin = []"),
        base.replace("temporary = true", "temporary = false"),
        base.replace("temporary = true", 'temporary = true\naffinity = ["02-kernel-core"]'),
        FOUR_LANE_MAP.replace('branch = "lane/lane-1"', 'branch = "lane/lane-1"\ntemporary = true\npin = ["phase 3"]'),
    ):
        with pytest.raises(lanes.LaneError):
            lanes.parse_map(bad)


def test_the_shipped_map_stays_valid_with_any_temporary_lane_retired():
    text = (REPO / ".conclave" / "lanes.toml").read_text()
    temps = [n for n in lanes.TEMP_LANES if f"[lane.{n}]" in text]
    for k in range(len(temps) + 1):
        out = text
        for name in temps[:k]:
            out = lanes._map_without(out, name)
            assert f"[lane.{name}]" not in out
        left = lanes.parse_map(out)
        assert set(temps[k:]) <= set(left["lanes"]) and not set(temps[:k]) & set(left["lanes"])


def test_a_lane_being_retired_takes_no_claim_or_assignment(temp_repo):
    """lane.sh retire marks the lane before its final bus check; every locked attempt reads the mark (plan pass P2)."""
    primary, state = temp_repo["primary"], temp_repo["state"]
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    mark = state / "impossible-os" / "lanes" / "sessions" / "lane-11" / "retiring"
    mark.parent.mkdir(parents=True, exist_ok=True)
    mark.write_text("0\n")
    args = ("--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-11", *args, check=False)
        assert r.returncode != 0 and "being retired" in (r.stdout + r.stderr), verb
    r = bus_cmd(primary, "claim-next", "lane-11", "--candidates-json", str(temp_repo["cfile"]), check=False)
    assert "being retired" in (r.stdout + r.stderr)


def test_a_temporary_lane_is_on_its_own_branch_and_pins_never_overlap():
    base = FOUR_LANE_MAP + TEMP_TABLE
    with pytest.raises(lanes.LaneError):           # round P1: a temporary lane on main's branch could delete it
        lanes.parse_map(base.replace('branch = "lane/lane-11"', 'branch = "lane/elsewhere"'))
    twin = TEMP_TABLE.replace("lane-11", "lane-12")
    with pytest.raises(lanes.LaneError):           # the same file and phase
        lanes.parse_map(base + twin)
    with pytest.raises(lanes.LaneError):           # a phase-only pin over a narrower one
        lanes.parse_map(base + twin.replace('pin = ["phase 3", "todo/02-kernel-core/TODO-01"]', 'pin = ["phase 3"]'))
    lanes.parse_map(base + twin.replace("todo/02-kernel-core/TODO-01", "todo/11-apps/TODO-02"))   # disjoint files


def test_the_shipped_pins_resolve_to_disjoint_focus_rows():
    """Lanes 11 to 13 against the real focus plan: each has rows, and no row belongs to two."""
    spec = importlib.util.spec_from_file_location("lane_bus_shipped", BUS_PY)
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    lane_map = lanes.working_map(REPO)
    rows = bus._focus_rows(REPO)
    every = {k for v in rows.values() for k in v}
    owned: dict = {}
    for name in sorted(n for n in lane_map["lanes"] if n in lanes.TEMP_LANES):
        mine = {k for k in every if bus._pin_match(REPO, lane_map["lanes"][name],
                                                     {"todo_file": k[0], "section": k[1]}, rows)}
        assert mine, f"{name}'s pin holds no focus row"
        assert not mine & set(owned), f"{name} shares rows with {[owned[k] for k in mine & set(owned)]}"
        owned.update(dict.fromkeys(mine, name))


def test_a_linked_successor_is_in_the_pin_and_a_fenced_example_is_not(temp_repo):
    primary = temp_repo["primary"]
    sched = primary / "todo" / "02-kernel-core" / "TODO-01-sched.md"
    sched.write_text(sched.read_text().replace(
        "> **Continued in:** TODO-09-sched-more.md (More)",
        "```\n> **Continued in:** TODO-08-example.md (Example)\n```\n\n"
        "> **Continued in:** [TODO-09 -- More](TODO-09-sched-more.md)"))
    (primary / "todo" / "02-kernel-core" / "TODO-08-example.md").write_text("## 1. Example\n")
    spec = importlib.util.spec_from_file_location("lane_bus_succ", primary / "scripts" / "lane_bus.py")
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    files = bus._pin_files(primary, ["todo/02-kernel-core/TODO-01"])
    assert "todo/02-kernel-core/TODO-09-sched-more.md" in files
    assert "todo/02-kernel-core/TODO-08-example.md" not in files


def test_an_unreadable_focus_plan_admits_no_worker_while_a_temporary_lane_is_live(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    plan = primary / "todo" / "focus-plan.md"
    plan.unlink()
    os.mkfifo(plan)                                 # neither readable as a plan nor safe to open blocking
    args = ("--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    r = bus_cmd(primary, "claim-section", "lane-2", *args, check=False)
    assert r.returncode != 0 and "cannot be read" in (r.stdout + r.stderr)
    rc, out = _claim(temp_repo, "lane-11", check=False)
    assert rc == 3 and out["status"] == "waiting-for-pin"


def test_the_retire_map_edit_takes_the_whole_table_and_only_it():
    base = FOUR_LANE_MAP + TEMP_TABLE.replace("[lane.lane-11]", "[lane.lane-11]   # focus kernel") + \
        "\n# The next table's own comment.\n[lane.lane-12]\n" + TEMP_TABLE.split("[lane.lane-11]\n", 1)[1].replace(
            "lane-11", "lane-12").replace("todo/02-kernel-core/TODO-01", "todo/11-apps/TODO-02")
    before = lanes.parse_map(base)["lanes"]
    out = lanes._map_without(base, "lane-11")
    after = lanes.parse_map(out)["lanes"]
    assert set(after) == set(before) - {"lane-11"} and all(after[n] == before[n] for n in after)
    assert "# The next table's own comment." in out


SHIPPED_PINS = {   # the section's own list (operator, 2026-12-12, todo/answers.md Q141)
    "lane-11": ["phase 3", "todo/03-memory-concurrency/TODO-06", "todo/03-memory-concurrency/TODO-07",
                "todo/02-kernel-core/TODO-08", "todo/04-drivers-hardware/TODO-02"],
    # Phase 7 moved from lane 12 to lane 14 while lanes 11 to 13 are down for the Gemini usage reset
    # (operator, 2026-12-14; it took phase 7 on 2026-12-13, Q149).
    "lane-12": ["phase 3", "todo/06-desktop-foundation/TODO-03", "todo/08-graphics-ui/TODO-08",
                "todo/09-desktop-shell/TODO-08", "todo/15-installer-release/TODO-04"],
    "lane-13": ["phase 8", "todo/03-memory-concurrency/TODO-01", "todo/03-memory-concurrency/TODO-03",
                "todo/03-memory-concurrency/TODO-04", "todo/03-memory-concurrency/TODO-05"],
}


def test_each_shipped_temporary_lane_carries_its_specified_pin():
    lane_map = lanes.working_map(REPO)
    for name, cfg in lane_map["lanes"].items():
        if name in lanes.TEMP_LANES and name in SHIPPED_PINS:
            assert cfg["pin"] == SHIPPED_PINS[name], name


def test_a_missing_or_empty_focus_plan_is_unreadable_not_empty(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    plan = primary / "todo" / "focus-plan.md"
    args = ("--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    for state in ("missing", "empty", "truncated"):
        if state == "missing":
            plan.unlink()
        else:
            plan.write_text("" if state == "empty" else "# Focus Plan\n\n## 3. What the critics hit first\n")
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-2", *args, check=False)
            assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr), (state, verb)


def test_a_pin_follows_a_chain_of_continuation_files(temp_repo):
    primary = temp_repo["primary"]
    more = primary / "todo" / "02-kernel-core" / "TODO-09-sched-more.md"
    more.write_text("> **Continued in:** TODO-07-sched-last.md (Last)\n\n" + more.read_text())
    (primary / "todo" / "02-kernel-core" / "TODO-07-sched-last.md").write_text("## 1. Last\n")
    spec = importlib.util.spec_from_file_location("lane_bus_chain", primary / "scripts" / "lane_bus.py")
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    assert "todo/02-kernel-core/TODO-07-sched-last.md" in bus._pin_files(primary, ["todo/02-kernel-core/TODO-01"])


def test_admission_refuses_when_the_primary_checkout_cannot_be_resolved(tmp_path):
    spec = importlib.util.spec_from_file_location("lane_bus_primary", BUS_PY)
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    with pytest.raises(bus.PinUnreadable):
        bus._primary_root(tmp_path)               # not a checkout: never a fallback to the caller's own copy


def test_an_assignment_prepared_before_a_retire_does_not_publish_after_it(temp_repo, monkeypatch, capsys):
    """Main prepares an assignment to lane-11; lane.sh retire marks the lane while the preparation runs; the locked
    publishing attempt refuses (round P2: an assignment suspended during preparation)."""
    primary, state = temp_repo["primary"], temp_repo["state"]
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    spec = importlib.util.spec_from_file_location("lane_bus_prep", primary / "scripts" / "lane_bus.py")
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    real = bus._prepare_worker
    mark = state / "impossible-os" / "lanes" / "sessions" / "lane-11" / "retiring"

    def prepare(*a, **k):
        out = real(*a, **k)
        mark.parent.mkdir(parents=True, exist_ok=True)
        mark.write_text("0\n")                       # the retire publishes its intent while this one prepares
        return out

    monkeypatch.setattr(bus, "_prepare_worker", prepare)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "assign", "lane-11", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                   "--section", "1", "--paths", "src/kernel/k.c"])
    err = capsys.readouterr()
    assert rc != 0 and "being retired" in (err.out + err.err)
    assert "lane-11" not in json.dumps(json.loads((state / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())
                                       if (state / "impossible-os" / "lanes" / "bus" / "claims.json").exists() else {})


def test_a_focus_plan_cut_short_before_a_pinned_phase_is_unreadable(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    plan = primary / "todo" / "focus-plan.md"
    text = plan.read_text()
    plan.write_text(text[:text.index("## 3.")] + text[text.index("## 7."):])   # phase 7 only: phase 3 is gone
    args = ("--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-2", *args, check=False)
        assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr), verb


def test_a_continuation_chain_past_the_bound_is_unreadable_not_released(temp_repo):
    primary = temp_repo["primary"]
    d = primary / "todo" / "02-kernel-core"
    more = d / "TODO-09-sched-more.md"
    more.write_text("> **Continued in:** TODO-10-c.md (C)\n\n" + more.read_text())
    for n in range(10, 40):
        (d / f"TODO-{n}-c.md").write_text(f"> **Continued in:** TODO-{n + 1}-c.md (C)\n\n## 1. C\n")
    spec = importlib.util.spec_from_file_location("lane_bus_bound", primary / "scripts" / "lane_bus.py")
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    with pytest.raises(bus.PinUnreadable):
        bus._pin_files(primary, ["todo/02-kernel-core/TODO-01"])


def _swap_env(tmp_path, monkeypatch):
    git_dir = tmp_path / "git"
    git_dir.mkdir()
    monkeypatch.setattr(lanes, "_common_dir", lambda _root: str(git_dir))
    tree = tmp_path / "tree"
    tree.mkdir()
    return tree / "lanes.toml", git_dir / "lane-retire"


def test_the_retire_map_swap_never_loses_an_edit_saved_meanwhile(tmp_path, monkeypatch):
    path, keep = _swap_env(tmp_path, monkeypatch)
    path.write_text("old\n")
    lanes._replace_map(path, "old\n", "new\n", "lane-11")                # the plain case: swapped, the old one kept
    assert path.read_text() == "new\n" and [p.read_text() for p in keep.iterdir()] == ["old\n"]
    assert [p.name for p in path.parent.iterdir()] == ["lanes.toml"]
    path.write_text("saved before\n")                                     # an edit the snapshot did not see
    with pytest.raises(lanes.LifeError):
        lanes._replace_map(path, "new\n", "newer\n", "lane-11")
    assert path.read_text() == "saved before\n"                           # restored
    assert sorted(p.read_text() for p in keep.iterdir()) == ["newer\n", "old\n"]
    real = lanes._exchange
    calls = {"n": 0}

    def exchange(a, b):                              # a save lands between the two swaps of a conflict
        calls["n"] += 1
        if calls["n"] == 2:
            Path(b).write_text("saved in between\n")
        return real(a, b)

    monkeypatch.setattr(lanes, "_exchange", exchange)
    path.write_text("saved again\n")
    with pytest.raises(lanes.LifeError):
        lanes._replace_map(path, "old\n", "x\n", "lane-11")
    texts = sorted([path.read_text()] + [p.read_text() for p in keep.iterdir()])
    assert "saved again\n" in texts and "saved in between\n" in texts     # every version survives


def test_an_editor_writing_through_an_old_descriptor_keeps_its_save(tmp_path, monkeypatch):
    """Round 5 P1: a descriptor opened before the swap writes into the displaced file, which is never deleted."""
    path, keep = _swap_env(tmp_path, monkeypatch)
    path.write_text("old\n")
    with open(path, "r+", encoding="utf-8") as editor:
        lanes._replace_map(path, "old\n", "new\n", "lane-11")
        editor.seek(0)
        editor.write("edited\n")
    assert path.read_text() == "new\n" and [p.read_text() for p in keep.iterdir()] == ["edited\n"]


def test_a_failed_map_swap_leaves_the_map_in_place(tmp_path, monkeypatch):
    path, keep = _swap_env(tmp_path, monkeypatch)
    path.write_text("old\n")

    def broken(a, b):
        raise OSError(28, "No space left on device")

    monkeypatch.setattr(lanes, "_exchange", broken)
    with pytest.raises(lanes.LifeError):
        lanes._replace_map(path, "old\n", "new\n", "lane-11")
    assert path.read_text() == "old\n" and list(keep.iterdir()) == []


def test_one_phase_has_one_spelling_and_equal_phases_overlap():
    base = FOUR_LANE_MAP + TEMP_TABLE
    with pytest.raises(lanes.LaneError):
        lanes.parse_map(base.replace('"phase 3"', '"phase 03"'))
    twin = TEMP_TABLE.replace("lane-11", "lane-12").replace("todo/02-kernel-core/TODO-01", "todo/11-apps/TODO-02")
    lanes.parse_map(base + twin)
    with pytest.raises(lanes.LaneError):           # the same phase without files on one side overlaps
        lanes.parse_map(base + twin.replace(', "todo/11-apps/TODO-02"', ""))


def test_the_specified_lanes_12_and_13_admit_their_rows_and_refuse_the_others():
    spec = importlib.util.spec_from_file_location("lane_bus_spec_admit", BUS_PY)
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    rows = bus._focus_rows(REPO)
    lane_map = {"lanes": {"main": {}, "lane-1": {"role": "worker"},
                          **{n: {"temporary": True, "pin": p} for n, p in SHIPPED_PINS.items()}}}
    mine = {n: sorted(k for k in rows.get(3, set()) | rows.get(8, set())
                      if bus._pin_match(REPO, lane_map["lanes"][n], {"todo_file": k[0], "section": k[1]}, rows))
            for n in SHIPPED_PINS}
    live = set(SHIPPED_PINS)
    for name in ("lane-12", "lane-13"):
        tf, sec = mine[name][0]
        cand = {"todo_file": tf, "section": sec, "text": ""}
        assert bus._helper_refusal(lane_map, name, cand, live, REPO, rows) is None
        assert "pinned to live lane " + name in bus._helper_refusal(lane_map, "lane-1", cand, live, REPO, rows)
        other = "lane-13" if name == "lane-12" else "lane-12"
        assert bus._helper_refusal(lane_map, other, cand, live, REPO, rows)
    rc_wait = bus._helper_refusal(lane_map, "lane-13", {"todo_file": mine["lane-11"][0][0],
                                                        "section": mine["lane-11"][0][1], "text": ""}, {"lane-13"}, REPO,
                                  rows)
    assert "outside its pin" in rc_wait


def test_a_focus_plan_with_a_cut_row_is_unreadable(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    plan = primary / "todo" / "focus-plan.md"
    row = _focus_row("02", "09", 1, "More follow-up")
    plan.write_text(plan.read_text().replace(row, row[:12] + "\n"))   # one row cut short: every phase is still there
    args = ("--todo", "todo/02-kernel-core/TODO-09-sched-more.md", "--section", "1", "--paths", "src/kernel/c.c")
    for cut in (row[:12] + "\n", "| \n", "|"):
        plan.write_text(FOCUS_PLAN.replace(row, cut) if cut != "|" else FOCUS_PLAN + "|")
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-2", *args, check=False)
            assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr), (cut, verb)
    args = ("--todo", "todo/02-kernel-core/TODO-09-sched-more.md", "--section", "1", "--paths", "src/kernel/c.c")
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-2", *args, check=False)
        assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr), verb


def test_the_specified_pins_hold_disjoint_rows_of_the_real_focus_plan():
    """The section's three pins, independent of which lanes the mutable map still holds."""
    spec = importlib.util.spec_from_file_location("lane_bus_spec_pins", BUS_PY)
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    rows = bus._focus_rows(REPO)
    every = {k for v in rows.values() for k in v}
    got = {name: {k for k in every if bus._pin_match(REPO, {"pin": pin}, {"todo_file": k[0], "section": k[1]}, rows)}
           for name, pin in SHIPPED_PINS.items()}
    assert all(got.values()), {n: len(v) for n, v in got.items()}
    assert not got["lane-11"] & got["lane-12"] and not got["lane-11"] & got["lane-13"] and not got["lane-12"] & got["lane-13"]
    # A pin owns only the rows a worker's lease can hold: a row naming an orchestrator-only file stays main's (Q147),
    # so "nothing left out" is measured against the leasable rows of each phase.
    leasable = {ph: {k for k in rows.get(ph, ()) if bus._worker_leasable(REPO, k)} for ph in (3, 7, 8)}
    assert got["lane-11"] | (got["lane-12"] & rows[3]) == leasable[3]   # phase 3 is split between 11 and 12
    assert not got["lane-12"] - rows[3]                                  # phase 7 is lane 14's for now (2026-12-14)
    assert got["lane-13"] == leasable[8]

def test_lane_14_holds_phase_7_while_lanes_11_to_13_are_down():
    """Operator, 2026-12-14: phase 7 (the window manager and desktop) is lane 14's until lane 12 restarts."""
    spec = importlib.util.spec_from_file_location("lane_bus_phase7", BUS_PY)
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    rows = bus._focus_rows(REPO)
    lane_map = lanes.working_map(REPO)
    pin14 = lane_map["lanes"]["lane-14"]["pin"]
    leasable7 = {k for k in rows.get(7, ()) if bus._worker_leasable(REPO, k)}
    got = {k for k in leasable7 if bus._pin_match(REPO, {"pin": pin14}, {"todo_file": k[0], "section": k[1]}, rows)}
    assert leasable7 and got == leasable7


def test_a_focus_plan_cut_at_a_row_boundary_is_unreadable(temp_repo):
    """Round 6: a save that ends cleanly after a whole row still lacks the writer's end mark."""
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    plan = primary / "todo" / "focus-plan.md"
    plan.write_text(FOCUS_PLAN[:FOCUS_PLAN.index("\n## 7.") + 1])     # phase 3 whole, the rest and the mark gone
    args = ("--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1", "--paths", "src/kernel/k.c")
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-2", *args, check=False)
        assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr), verb
    rc, out = _claim(temp_repo, "lane-11", check=False)
    assert rc == 3 and out["status"] == "waiting-for-pin"


def test_pins_that_overlap_through_a_continuation_file_refuse_admission(temp_repo):
    """Round 6: lane-11 pins the sched file, whose successor lane-12 pins in the same phase."""
    primary = temp_repo["primary"]
    twin = TEMP_TABLE.replace("lane-11", "lane-12").replace("todo/02-kernel-core/TODO-01", "todo/02-kernel-core/TODO-09")
    (primary / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP + TEMP_TABLE + twin)
    (primary / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    lanes.parse_map(FOUR_LANE_MAP + TEMP_TABLE + twin)        # the literal files differ: the map itself parses
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/02-kernel-core/TODO-09-sched-more.md",
                "--section", "1", "--paths", "src/kernel/c.c", check=False)
    assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr)


def test_a_todo_path_spelled_as_a_directory_is_refused(temp_repo):
    """Round 7: `x.md/` reads the same file through pathlib under another reservation key, past a live pin."""
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-2", "--todo", "todo/02-kernel-core/TODO-01-sched.md/", "--section", "1",
                    "--paths", "src/kernel/k.c", check=False)
        assert r.returncode != 0 and "invalid --todo path" in (r.stdout + r.stderr), verb


THREE_TEMP = TEMP_TABLE + TEMP_TABLE.replace("lane-11", "lane-12").replace(
    "todo/02-kernel-core/TODO-01", "todo/11-apps/TODO-02") + TEMP_TABLE.replace("lane-11", "lane-13").replace(
    '"phase 3", "todo/02-kernel-core/TODO-01"', '"phase 7"')
THREE_ROWS = {   # lane: (its row, a row of another lane)
    "lane-11": (("todo/02-kernel-core/TODO-01-sched.md", 1, "src/kernel/k.c"), ("todo/11-apps/TODO-02-app.md", 1, "user/u.c")),
    "lane-12": (("todo/11-apps/TODO-02-app.md", 1, "user/u.c"), ("todo/02-kernel-core/TODO-01-sched.md", 2, "src/kernel/a.c")),
    "lane-13": (("todo/02-kernel-core/TODO-01-sched.md", 2, "src/kernel/a.c"), ("todo/02-kernel-core/TODO-01-sched.md", 1, "src/kernel/k.c")),
}


@pytest.mark.parametrize("name", sorted(THREE_ROWS))
def test_each_of_three_temporary_lanes_claims_refuses_and_waits(temp_repo, name):
    """Lanes 11 to 13 side by side (round P3): each claims its row by claim-next, is refused another lane's row, and
    waits with exit 3 when nothing in its pin is claimable."""
    primary, tmp = temp_repo["primary"], temp_repo["tmp"]
    (primary / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP + THREE_TEMP)
    (primary / ".conclave" / "registry.toml").write_text("")   # the lane registry: no session beside a lane
    git(primary, "commit", "-qam", "three temporary lanes")
    for n in ("lane-12", "lane-13"):
        git(primary, "worktree", "add", "-q", "-b", f"lane/{n}", str(tmp / f"impossible-os-{n}"), "main")
    for n in THREE_ROWS:
        bus_cmd(primary, "beat", n, "--pid", str(os.getpid()), "--task", n)
    (mine, other) = THREE_ROWS[name]
    r = bus_cmd(primary, "claim-section", name, "--todo", other[0], "--section", str(other[1]), "--paths", other[2],
                check=False)
    assert r.returncode != 0 and ("outside its pin" in r.stdout + r.stderr or "pinned to" in r.stdout + r.stderr)
    temp_repo["cfile"].write_text(json.dumps([{"todo_file": other[0], "section": other[1], "paths": [other[2]]}]))
    rc, out = _claim(temp_repo, name, check=False)
    assert rc == 3 and out["status"] == "waiting-for-pin"
    temp_repo["cfile"].write_text(json.dumps([{"todo_file": other[0], "section": other[1], "paths": [other[2]]},
                                              {"todo_file": mine[0], "section": mine[1], "paths": [mine[2]]}]))
    _, out = _claim(temp_repo, name)
    assert (out["claim"]["todo_file"], out["claim"]["section"]) == mine[:2]


def test_an_indented_focus_row_is_unreadable_not_released(temp_repo):
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    row = _focus_row("02", "01", 1, "Sched")
    (primary / "todo" / "focus-plan.md").write_text(FOCUS_PLAN.replace(row, " " + row))
    r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
                "--paths", "src/kernel/k.c", check=False)
    assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr)


def test_any_edit_since_the_sync_makes_the_focus_plan_unreadable(temp_repo):
    """Round 9: a row without its leading pipe is still a row to a reader of the Markdown; the plan's certification
    (the sync's hash) is what decides, so any edit since the last sync is refused, whatever its shape."""
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    row = _focus_row("02", "01", 1, "Sched")
    (primary / "todo" / "focus-plan.md").write_text(FOCUS_PLAN.replace(row, row[1:]))
    r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
                "--paths", "src/kernel/k.c", check=False)
    assert r.returncode != 0 and "cannot be told" in (r.stdout + r.stderr)


def test_a_crlf_checkout_of_a_certified_plan_still_reads(temp_repo):
    """Redesign plan pass: the writer hashes LF text; a CRLF checkout of the same plan is the same plan."""
    primary = temp_repo["primary"]
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
    (primary / "todo" / "focus-plan.md").write_bytes(FOCUS_PLAN.replace("\n", "\r\n").encode())
    _, out = _claim(temp_repo, "lane-11")
    assert out["claim"]["section"] == 1


def test_a_certified_plan_with_a_lettered_todo_row_still_reads(temp_repo):
    """Redesign pass 3: the reader takes the writer's grammar, so `D11 TA` (todo/11-apps/TODO-A-*.md) is a row."""
    primary = temp_repo["primary"]
    (primary / "todo" / "11-apps" / "TODO-A-table.md").write_text("## 1. Table\n- [ ] work `user/u.c`\n")
    raw = FOCUS_PLAN[:FOCUS_PLAN.index("\n<!-- track: end")]
    raw = raw.replace("\n\n## 7.", "\n" + _focus_row("11", "A", 1, "Table") + "\n## 7.", 1)
    (primary / "todo" / "focus-plan.md").write_text(
        raw + f"\n<!-- track: end sha256={hashlib.sha256(raw.encode()).hexdigest()} -->\n")
    spec = importlib.util.spec_from_file_location("lane_bus_lettered", primary / "scripts" / "lane_bus.py")
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    assert ("todo/11-apps/TODO-A-table.md", 1) in bus._focus_rows(primary)[3]


def test_a_failed_primary_checkout_lookup_is_never_retried_under_the_lock(tmp_path, monkeypatch):
    """Performance pass 2: the lookup runs once per command, before any lock; its failure is remembered too, so the
    locked attempt refuses without running git again."""
    spec = importlib.util.spec_from_file_location("lane_bus_primary_cache", BUS_PY)
    bus = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bus)
    calls = {"n": 0}

    def common_dir(_path):
        calls["n"] += 1
        return ""

    monkeypatch.setattr(bus.lanes, "_common_dir", common_dir)
    bus._warm_primary_root(tmp_path)
    with pytest.raises(bus.PinUnreadable):
        bus._primary_root(tmp_path)
    assert calls["n"] == 1


def test_a_named_common_directory_is_kept_for_the_command_and_a_failure_is_not(tmp_path, monkeypatch):
    """Performance pass 2: retire resolves the common directory before its runner-locked step, and the cache serves
    that step, so no git runs under the main-runner lock; an empty answer is asked again, never kept."""
    calls = {"n": 0}
    real = lanes._run_bounded

    def bounded(cmd, *a, **k):
        if cmd[:2] == ["git", "-C"] and "--git-common-dir" in cmd:
            calls["n"] += 1
        return real(cmd, *a, **k)

    monkeypatch.setattr(lanes, "_run_bounded", bounded)
    monkeypatch.setattr(lanes, "_COMMON", {})
    assert lanes._common_dir(REPO) and lanes._common_dir(REPO) and calls["n"] == 1
    assert lanes._common_dir(tmp_path) == "" and lanes._common_dir(tmp_path) == "" and calls["n"] == 3


def test_lanes_9_and_10_are_reserved_and_never_in_the_map():
    """Completion pass: 9 is the watcher's number and 10 the mechanics session; neither is a lane-system lane."""
    for name in ("lane-9", "lane-10"):
        bad = FOUR_LANE_MAP.replace("[lane.lane-3]", f"[lane.{name}]").replace("lane/lane-3", f"lane/{name}")
        with pytest.raises(lanes.LaneError):
            lanes.parse_map(bad)


def test_the_old_lane_14_shortcuts_are_removed_or_the_cleanup_fails(tmp_path):
    """lane-desktop.sh's legacy cleanup: removes the standalone lane 14 shortcuts and icons, and fails (so a retire
    retries) when a folder cannot be read, instead of calling an unreadable shortcut removed."""
    desk, icons = tmp_path / "desk", tmp_path / "icons"
    desk.mkdir()
    icons.mkdir()
    (desk / "Impossible OS Lane 14 Codex.lnk").write_text("x")
    (icons / "impossible-os-lane-14-codex-abcd1234.ico").write_text("x")
    script = f'source "{REPO}/scripts/lane-desktop.sh"; remove_legacy_lane14 "$1" "$2"'
    run = lambda: subprocess.run(["bash", "-c", script, "x", str(desk), str(icons)], capture_output=True, text=True,
                                 timeout=30)
    r = run()
    assert r.returncode == 0 and not list(desk.iterdir()) and not list(icons.iterdir()), r.stderr
    (desk / "Impossible OS Lane 14 Codex.lnk").write_text("x")
    desk.chmod(0o000)
    try:
        r = run()
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr
    finally:
        desk.chmod(0o700)


def test_the_old_lane_5_shortcuts_are_removed_or_the_cleanup_fails(tmp_path):
    """lane-desktop.sh's legacy cleanup removes the retired Lane 5 Codex shortcut and icon and fails when unreadable."""
    desk, icons = tmp_path / "desk", tmp_path / "icons"
    desk.mkdir()
    icons.mkdir()
    (desk / "Impossible OS Lane 5 Codex.lnk").write_text("x")
    (icons / "impossible-os-lane-5-codex-abcd1234.ico").write_text("x")
    script = f'source "{REPO}/scripts/lane-desktop.sh"; remove_legacy_lane5 "$1" "$2"'
    run = lambda: subprocess.run(["bash", "-c", script, "x", str(desk), str(icons)], capture_output=True, text=True,
                                 timeout=30)
    r = run()
    assert r.returncode == 0 and not list(desk.iterdir()) and not list(icons.iterdir()), r.stderr
    (desk / "Impossible OS Lane 5 Codex.lnk").write_text("x")
    desk.chmod(0o000)
    try:
        r = run()
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr
    finally:
        desk.chmod(0o700)


def test_lane_5_pile_constants_match_pile_script():
    """scripts/lane5/pile.py and scripts/lane_bus.py share the exact same lane 5 exclusion sets."""
    if str(REPO / "scripts") not in sys.path:
        sys.path.insert(0, str(REPO / "scripts"))
    import lane_bus
    spec = importlib.util.spec_from_file_location("lane5_pile", REPO / "scripts" / "lane5" / "pile.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert lane_bus.LANE5_EXCLUDED_DOMAINS == mod.OTHER_DOMAINS
    assert lane_bus.LANE5_EXCLUDED_FILES == mod.OTHER_FILES


def _setup_lane5_planner_repo(helper_repo):
    """Add real todo-plan.py + todo-graph + Implementation Order tables to helper_repo for lane 5 claim tests."""
    primary = helper_repo["primary"]
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    shutil.copytree(REPO / "scripts" / "todo-graph", primary / "scripts" / "todo-graph", dirs_exist_ok=True)
    (primary / "scripts" / "lane5").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / "scripts" / "lane5" / "pile.py", primary / "scripts" / "lane5" / "pile.py")
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".claude" / "hooks" / "sequencer_triage.py", primary / ".claude" / "hooks" / "sequencer_triage.py")
    (primary / "user" / "ready.c").write_text("int ready(void) { return 0; }\n")
    (primary / "user" / "hw.c").write_text("int hw(void) { return 0; }\n")
    (primary / "user" / "blocked.c").write_text("int blocked(void) { return 0; }\n")
    (primary / "user" / "parked.c").write_text("int parked(void) { return 0; }\n")
    (primary / "user" / "done.c").write_text("int done(void) { return 0; }\n")
    (primary / "scripts" / "mach.py").write_text("x = 1\n")
    (primary / "todo" / "00-infrastructure").mkdir(parents=True, exist_ok=True)
    (primary / "todo" / "00-infrastructure" / "TODO-11-lanes.md").write_text(
        "---\nschema_version: 1\nid: d00-t11\ntitle: Lanes\ndomain: 00-infrastructure\nstatus: active\n---\n\n"
        "# TODO-11\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. Mach debt | [ ] | none |\n\n"
        "## 1. Mach debt\n\n> **Spawned-by:** section 1 (review)\n\n- [ ] work `scripts/mach.py`\n"
    )
    (primary / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text(
        "---\nschema_version: 1\nid: d02-t01\ntitle: Sched\ndomain: 02-kernel-core\nstatus: active\n---\n\n"
        "# TODO-01\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. Sched | [ ] | none |\n"
        "| 2. Sched follow-up | [ ] | none |\n\n"
        "## 1. Sched\n\n> **Spawned-by:** root\n\n- [ ] work `src/kernel/k.c`\n\n"
        "## 2. Sched follow-up\n\n> **Spawned-by:** section 1 (review)\n\n- [ ] work `src/kernel/f.c`\n"
    )
    (primary / "todo" / "08-graphics-ui" / "TODO-03-ui.md").write_text(
        "---\nschema_version: 1\nid: d08-t03\ntitle: UI\ndomain: 08-graphics-ui\nstatus: active\n---\n\n"
        "# TODO-03\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. UI | [ ] | none |\n\n"
        "## 1. UI\n\n> **Spawned-by:** root\n\n- [ ] work `src/desktop/ui.c`\n"
    )
    (primary / "todo" / "11-apps" / "TODO-02-app.md").write_text(
        "---\nschema_version: 1\nid: d11-t02\ntitle: App\ndomain: 11-apps\nstatus: active\n---\n\n"
        "# TODO-02\n\n## Implementation Order\n\n"
        "| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. Ready product | [ ] | none |\n"
        "| 2. App review debt | [ ] | none |\n"
        "| 3. Hardware row | [ ] | none |\n"
        f"| 4. Blocked row | [ ] | {SEC_SIGN}1 |\n"
        "| 5. Parked row | [/] | none |\n"
        "| 6. Done row | [x] | none |\n\n"
        "## 1. Ready product\n\n> **Spawned-by:** root\n\n- [ ] work `user/ready.c`\n\n"
        "## 2. App review debt\n\n> **Spawned-by:** section 1 (review)\n\n- [ ] work `user/g.c`\n\n"
        "## 3. Hardware row\n\n> **Spawned-by:** root\n**Needs:** bare-metal\n\n- [ ] work `user/hw.c`\n\n"
        "## 4. Blocked row\n\n> **Spawned-by:** root\n\n- [ ] work `user/blocked.c`\n\n"
        "## 5. Parked row\n\n> **Spawned-by:** root\n> **Deferred:** awaiting-hardware\n\n- [/] work `user/parked.c`\n\n"
        "## 6. Done row\n\n> **Spawned-by:** root\n\n- [x] work `user/done.c`\n\n"
        "> **Verified:** 2026-12-13\n> **Quality reviewed:** 2026-12-13\n"
    )
    def _ref(d: str, t: str, s: int) -> str:
        return f"D{d} T{t} {SEC_SIGN}{s}"

    # Build implementation-plan.md via the real planner.
    (primary / "todo" / "implementation-plan.md").write_text(
        "# Implementation Plan\n\n### Phase 1 -- Fixture\n\n"
        "| Done | Section | Deliverable | Needs | Items |\n"
        "| :--: | ------- | ----------- | ----- | ----: |\n"
        f"| [ ]  | `{_ref('00', '11', 1)}` | Mach debt | none | 1 |\n"
        f"| [ ]  | `{_ref('02', '01', 1)}` | Sched | none | 1 |\n"
        f"| [ ]  | `{_ref('02', '01', 2)}` | Sched follow-up | none | 1 |\n"
        f"| [ ]  | `{_ref('08', '03', 1)}` | UI | none | 1 |\n"
        f"| [ ]  | `{_ref('11', '02', 1)}` | Ready product | none | 1 |\n"
        f"| [ ]  | `{_ref('11', '02', 2)}` | App review debt | none | 1 |\n"
        f"| [ ]  | `{_ref('11', '02', 3)}` | Hardware row | bare-metal | 1 |\n"
        f"| [ ]  | `{_ref('11', '02', 4)}` | Blocked row | none | 1 |\n"
        f"| [/]  | `{_ref('11', '02', 5)}` | Parked row | none | 1 |\n"
        f"| [x]  | `{_ref('11', '02', 6)}` | Done row | none | 1 |\n"
    )
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "lane 5 planner fixture")
    return primary


def test_lane_5_claims_debt_first_then_ready_product_row_across_all_routes(helper_repo):
    """Lane 5 claims its review-debt pile first, then Codex-suited ready rows, and refuses ineligible/non-ready rows
    through claim-next, claim-section and assign alike."""
    primary = _setup_lane5_planner_repo(helper_repo)
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")

    # 1. While ready review debt (section 2) exists, claim-section and assign refuse the non-debt ready row (section 1).
    r = bus_cmd(primary, "claim-section", "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "1", "--paths", "user/ready.c", check=False)
    assert r.returncode != 0 and "review-debt pile first" in (r.stdout + r.stderr)
    r = bus_cmd(primary, "assign", "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "1", "--paths", "user/ready.c", check=False)
    assert r.returncode != 0 and "review-debt pile first" in (r.stdout + r.stderr)

    # 2. claim-next picks review debt (section 2) first even though section 1 appears earlier in the plan.
    r = bus_cmd(primary, "claim-next", "lane-5")
    out = json.loads(r.stdout)
    assert out["claim"]["todo_file"] == "todo/11-apps/TODO-02-app.md" and out["claim"]["section"] == 2

    # Release section 2, mark it done on disk, and verify lane 5 falls through to the Codex-suited ready row (section 1).
    bus_cmd(primary, "release", "lane-5")
    app_md = primary / "todo" / "11-apps" / "TODO-02-app.md"
    app_md.write_text(app_md.read_text().replace("| 2. App review debt | [ ] | none |", "| 2. App review debt | [x] | none |")
                      .replace("- [ ] work `user/g.c`",
                               "- [x] work `user/g.c`\n\n> **Verified:** 2026-12-13\n> **Quality reviewed:** 2026-12-13"))
    plan_md = primary / "todo" / "implementation-plan.md"
    debt_ref = f"D{'11'} T{'02'} {SEC_SIGN}2"
    plan_md.write_text(plan_md.read_text().replace(f"| [ ]  | `{debt_ref}`", f"| [x]  | `{debt_ref}`"))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "debt cleared")

    # 3. Direct routes refuse unmet deps (4), parked (5), done (6), nonexistent (99), hardware Needs (3), and machinery (00-).
    for todo_f, sec, pth in (
        ("todo/11-apps/TODO-02-app.md", "4", "user/blocked.c"),
        ("todo/11-apps/TODO-02-app.md", "5", "user/parked.c"),
        ("todo/11-apps/TODO-02-app.md", "6", "user/done.c"),
        ("todo/11-apps/TODO-02-app.md", "99", "user/ready.c"),
        ("todo/11-apps/TODO-02-app.md", "3", "user/hw.c"),
        ("todo/00-infrastructure/TODO-11-lanes.md", "1", "scripts/mach.py"),
    ):
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", todo_f, "--section", sec, "--paths", pth, check=False)
            assert r.returncode != 0, (verb, todo_f, sec, r.stdout, r.stderr)

    # 4. claim-next now takes the Codex-suited ready product row (section 1), and assign also admits it.
    r = bus_cmd(primary, "claim-next", "lane-5")
    out = json.loads(r.stdout)
    assert out["claim"]["todo_file"] == "todo/11-apps/TODO-02-app.md" and out["claim"]["section"] == 1
    bus_cmd(primary, "release", "lane-5")
    r = bus_cmd(primary, "assign", "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "1", "--paths", "user/ready.c")
    assert json.loads(r.stdout)["claim"]["section"] == 1


def test_live_lane_5_does_not_reserve_machinery_or_tracked_followups_from_builders(helper_repo):
    """Narrowed pile ownership: a live lane 5 never reserves domain-00 machinery or tracked plan follow-ups
    from ordinary builders."""
    primary = _setup_lane5_planner_repo(helper_repo)
    # Mark the app follow-up as tracked in a track plan so lane 5 must not own it either.
    tracked_ref = f"D{'11'} T{'02'} {SEC_SIGN}2"
    (primary / "todo" / "focus-plan.md").write_text(
        f"# Focus\n| [ ] | `{tracked_ref}` | App review debt | none | 1 |\n"
    )
    git(primary, "add", "todo/focus-plan.md")
    git(primary, "commit", "-qm", "track app follow-up")
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")
    bus_cmd(primary, "beat", "lane-3", "--pid", str(os.getpid()), "--task", "w3")
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")

    # Lane 3 can claim the machinery follow-up even while lane 5 is live.
    r = bus_cmd(primary, "claim-section", "lane-3", "--todo", "todo/00-infrastructure/TODO-11-lanes.md",
                "--section", "1", "--paths", "scripts/mach.py")
    assert json.loads(r.stdout)["status"] == "claimed"

    # Lane 2 can claim the tracked app follow-up even while lane 5 is live.
    r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "2", "--paths", "user/g.c")
    assert json.loads(r.stdout)["status"] == "claimed"


def test_lane_5_revalidates_snapshot_when_metadata_changes_during_prep(helper_repo, monkeypatch):
    """All three routes (claim-next, claim-section, assign) detect a TODO change during _prepare_worker,
    invalidate stale prep, reload the snapshot, and either refuse now-ineligible work or claim against the new main."""
    primary = _setup_lane5_planner_repo(helper_repo)
    # Clear debt so section 1 is initially eligible.
    app_md = primary / "todo" / "11-apps" / "TODO-02-app.md"
    app_md.write_text(app_md.read_text().replace("| 2. App review debt | [ ] | none |", "| 2. App review debt | [x] | none |")
                      .replace("- [ ] work `user/g.c`",
                               "- [x] work `user/g.c`\n\n> **Verified:** 2026-12-13\n> **Quality reviewed:** 2026-12-13"))
    plan_md = primary / "todo" / "implementation-plan.md"
    debt_ref = f"D{'11'} T{'02'} {SEC_SIGN}2"
    plan_md.write_text(plan_md.read_text().replace(f"| [ ]  | `{debt_ref}`", f"| [x]  | `{debt_ref}`"))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "clear debt for snapshot test")
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")

    import argparse
    import importlib.util
    if str(REPO / "scripts") not in sys.path:
        sys.path.insert(0, str(REPO / "scripts"))
    _spec = importlib.util.spec_from_file_location("lane_bus_l5_revalidate", BUS_PY)
    bus = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(bus)
    orig_prep = bus._prepare_worker
    monkeypatch.setattr(bus, "_assert_orchestrator_caller", lambda *a, **k: None)
    monkeypatch.setattr(bus, "_assert_worker_caller", lambda *a, **k: None)
    monkeypatch.setenv("XDG_STATE_HOME", str(helper_repo["state"]))

    # 1. Committed main advance during prep: prep is invalidated and the published claim uses the NEW main SHA.
    (primary / "user" / "ready2.c").write_text("int ready2(void) { return 0; }\n")
    advanced = {"sha": ""}

    def advancing_prep(*a, **k):
        res = orig_prep(*a, **k)
        if not advanced["sha"]:
            app_md.write_text(app_md.read_text() + "\n<!-- main advanced -->\n")
            git(primary, "add", "-A")
            git(primary, "commit", "-qm", "main advance during prep")
            advanced["sha"] = git(primary, "rev-parse", "HEAD").stdout.strip()
        return res

    monkeypatch.setattr(bus, "_prepare_worker", advancing_prep)
    assert bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary) == 0
    claims_now = json.loads((helper_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())
    c1 = next(iter(claims_now["claims"].values()))
    wt5_head = git(helper_repo["tmp"] / "impossible-os-lane-5", "rev-parse", "HEAD").stdout.strip()
    assert advanced["sha"] and c1["base_sha"] == advanced["sha"] and wt5_head == advanced["sha"]
    bus_cmd(primary, "release", "lane-5")

    # 2. Eligibility-changing edit during prep across claim-next, claim-section, and assign: all refuse.
    base_text = app_md.read_text()
    for route in ("claim-next", "claim-section", "assign"):
        app_md.write_text(base_text)
        mutated = {"done": False}

        def mutating_prep(*a, **k):
            res = orig_prep(*a, **k)
            if not mutated["done"]:
                mutated["done"] = True
                app_md.write_text(app_md.read_text().replace(
                    "## 1. Ready product\n\n> **Spawned-by:** root\n",
                    "## 1. Ready product\n\n> **Spawned-by:** root\n**Needs:** bare-metal\n",
                ))
            return res

        monkeypatch.setattr(bus, "_prepare_worker", mutating_prep)
        if route == "claim-next":
            rc = bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
            assert rc != 0 and mutated["done"]
        elif route == "claim-section":
            args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c")
            with pytest.raises(bus.BusError, match="bare-metal"):
                bus.cmd_claim_section(args, primary)
            assert mutated["done"]
        else:
            args = argparse.Namespace(
                lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                paths="user/ready.c", base_sha=None, notes="",
            )
            with pytest.raises(bus.BusError, match="bare-metal"):
                bus.cmd_assign(args, primary)
            assert mutated["done"]

    # 3. Prerequisite restore race: main temporarily removes section 4's prerequisite before load_snapshot(),
    #    then restores the committed prerequisite just before _worker_checkout_has_section runs (after the
    #    locked snapshot check passed). Because parity binds to snap_sig's digest, all 3 routes refuse section 4.
    saved_app_race = app_md.read_text()
    orig_wt_check = bus._worker_checkout_has_section
    for route in ("claim-next", "claim-section", "assign"):
        # Make section 1 hardware-bound (committed) so section 4 is the only candidate when temporarily unblocked.
        app_md.write_text(saved_app_race.replace(
            "## 1. Ready product\n\n> **Spawned-by:** root\n",
            "## 1. Ready product\n\n> **Spawned-by:** root\n**Needs:** bare-metal\n",
        ))
        git(primary, "add", "todo/11-apps/TODO-02-app.md")
        git(primary, "commit", "-qm", f"commit hw-only sec1 for {route}")
        committed_app = app_md.read_text()
        restored = {"done": False}

        def restoring_wt_check(*a, **k):
            if not restored["done"]:
                restored["done"] = True
                app_md.write_text(committed_app)
            return orig_wt_check(*a, **k)

        monkeypatch.setattr(bus, "_prepare_worker", orig_prep)
        monkeypatch.setattr(bus, "_worker_checkout_has_section", restoring_wt_check)
        # Temporarily unblock section 4 on main without committing.
        app_md.write_text(committed_app.replace(f"| 4. Blocked row | [ ] | {SEC_SIGN}1 |", "| 4. Blocked row | [ ] | none |"))
        if route == "claim-next":
            rc = bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
            assert rc == 3 and restored["done"]
        elif route == "claim-section":
            args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="4", paths="user/blocked.c")
            with pytest.raises(bus.BusError, match="stale TODO state"):
                bus.cmd_claim_section(args, primary)
            assert restored["done"]
        else:
            args = argparse.Namespace(
                lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="4",
                paths="user/blocked.c", base_sha=None, notes="",
            )
            with pytest.raises(bus.BusError, match="stale TODO state"):
                bus.cmd_assign(args, primary)
            assert restored["done"]
        app_md.write_text(saved_app_race)
        git(primary, "add", "todo/11-apps/TODO-02-app.md")
        git(primary, "commit", "-qm", f"restore sec1 after {route}")

    # 4. Temporary prerequisite removal AFTER digest capture and restore right after planner loading:
    #    because _load_lane5_snapshot runs todo-plan.py and pile.py against the immutable snapshot matching
    #    snap_sig, the transient edit on main is never observed and all 3 routes refuse blocked section 4.
    orig_auth_ready = bus._load_lane5_authoritative_ready
    for route in ("claim-next", "claim-section", "assign"):
        app_md.write_text(saved_app_race.replace(
            "## 1. Ready product\n\n> **Spawned-by:** root\n",
            "## 1. Ready product\n\n> **Spawned-by:** root\n**Needs:** bare-metal\n",
        ))
        git(primary, "add", "todo/11-apps/TODO-02-app.md")
        git(primary, "commit", "-qm", f"commit hw-only sec1 for immutable snap {route}")
        committed_app = app_md.read_text()
        toggled = {"done": False}

        def toggling_auth_ready(snap_dir, **k):
            toggled["done"] = True
            # Mutate the LIVE primary checkout while the planner runs, then restore it before returning.
            app_md.write_text(committed_app.replace(f"| 4. Blocked row | [ ] | {SEC_SIGN}1 |", "| 4. Blocked row | [ ] | none |"))
            try:
                return orig_auth_ready(snap_dir, **k)
            finally:
                app_md.write_text(committed_app)

        monkeypatch.setattr(bus, "_worker_checkout_has_section", orig_wt_check)
        monkeypatch.setattr(bus, "_load_lane5_authoritative_ready", toggling_auth_ready)
        if route == "claim-next":
            rc = bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
            assert rc == 1 and toggled["done"]
        elif route == "claim-section":
            args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="4", paths="user/blocked.c")
            with pytest.raises(bus.BusError, match="not ready in the planner"):
                bus.cmd_claim_section(args, primary)
            assert toggled["done"]
        else:
            args = argparse.Namespace(
                lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="4",
                paths="user/blocked.c", base_sha=None, notes="",
            )
            with pytest.raises(bus.BusError, match="not ready in the planner"):
                bus.cmd_assign(args, primary)
            assert toggled["done"]
        app_md.write_text(saved_app_race)
        git(primary, "add", "todo/11-apps/TODO-02-app.md")
        git(primary, "commit", "-qm", f"restore sec1 after immutable snap {route}")

    # 5. Transient path removal and restore between locked digest check and parity verification:
    #    lane 2 holds user/ready.c; live app_md transiently drops user/ready.c right before lease inference
    #    and restores it before parity check. Because lane 5 infers leases from the immutable snapshot's
    #    candidate text, all 3 routes still detect the overlap and refuse.
    monkeypatch.setattr(bus, "_load_lane5_authoritative_ready", orig_auth_ready)
    app_md.write_text(base_text)
    git(primary, "add", "todo/11-apps/TODO-02-app.md")
    git(primary, "commit", "-qm", "restore clean sec1 before step 5")
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")
    bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/08-graphics-ui/TODO-03-ui.md",
            "--section", "1", "--paths", "user/ready.c")
    orig_infer = bus._infer_leased_paths
    try:
        committed_live = app_md.read_text()
        for route in ("claim-next", "claim-section", "assign"):
            pulsed = {"done": False}

            def pulsing_infer(*a, **k):
                pulsed["done"] = True
                app_md.write_text(committed_live.replace("`user/ready.c`", "`user/done.c`"))
                try:
                    return orig_infer(*a, **k)
                finally:
                    app_md.write_text(committed_live)

            monkeypatch.setattr(bus, "_infer_leased_paths", pulsing_infer)
            if route == "claim-next":
                rc = bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths="user/done.c"), primary)
                assert rc == 1 and pulsed["done"]
            elif route == "claim-section":
                args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/done.c")
                with pytest.raises(bus.BusError, match="overlap"):
                    bus.cmd_claim_section(args, primary)
                assert pulsed["done"]
            else:
                args = argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/done.c", base_sha=None, notes="",
                )
                with pytest.raises(bus.BusError, match="overlap"):
                    bus.cmd_assign(args, primary)
                assert pulsed["done"]
    finally:
        monkeypatch.setattr(bus, "_infer_leased_paths", orig_infer)
        bus_cmd(primary, "release", "lane-2")

    # 6. Newly unreadable track plan (FIFO created during _prepare_worker): manifest records <non-regular>,
    #    triggers snapshot reload, and refuses admission across all 3 routes.
    fifo = primary / "todo" / "weekend-plan.md"
    for route in ("claim-next", "claim-section", "assign"):
        created = {"done": False}

        def fifo_prep(*a, **k):
            res = orig_prep(*a, **k)
            if not created["done"]:
                created["done"] = True
                os.mkfifo(fifo)
            return res

        monkeypatch.setattr(bus, "_prepare_worker", fifo_prep)
        try:
            if route == "claim-next":
                with pytest.raises(bus.BusError, match="cannot be read"):
                    bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
                assert created["done"]
            elif route == "claim-section":
                args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c")
                with pytest.raises(bus.BusError, match="cannot be read"):
                    bus.cmd_claim_section(args, primary)
                assert created["done"]
            else:
                args = argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/ready.c", base_sha=None, notes="",
                )
                with pytest.raises(bus.BusError, match="cannot be read"):
                    bus.cmd_assign(args, primary)
                assert created["done"]
        finally:
            if fifo.exists() or fifo.is_symlink():
                fifo.unlink()

    # 7. Descriptor-first non-blocking reader: FIFO and symlink never hang and return <non-regular>.
    fifo_probe = helper_repo["tmp"] / "probe.md"
    os.mkfifo(fifo_probe)
    link_probe = helper_repo["tmp"] / "link.md"
    link_probe.symlink_to(app_md)
    try:
        assert bus._read_todo_entry_bytes(fifo_probe) == (None, "<non-regular>")
        assert bus._read_todo_entry_bytes(link_probe) == (None, "<non-regular>")
        reg_bytes, reg_hex = bus._read_todo_entry_bytes(app_md)
        assert reg_bytes == app_md.read_bytes() and len(reg_hex) == 64
    finally:
        fifo_probe.unlink()
        link_probe.unlink()

    # 8. Committed symlink under todo/**/*.md: lane 5 fails closed across all 3 routes instead of
    #    passing parity with matching <non-regular> markers while omitting symlinked debt.
    monkeypatch.setattr(bus, "_prepare_worker", orig_prep)
    saved_head_s8 = git(primary, "rev-parse", "HEAD").stdout.strip()
    ext_todo = helper_repo["tmp"] / "linked-debt.md"
    ext_todo.write_text(
        "---\nschema_version: 1\nid: d11-t99\ntitle: Linked\ndomain: 11-apps\nstatus: active\n---\n\n"
        "# TODO-99\n\n## Implementation Order\n\n| Section | Status | Depends On |\n| --- | :---: | --- |\n"
        "| 1. Linked debt | [ ] | none |\n\n## 1. Linked debt\n\n> **Spawned-by:** section 1 (review)\n\n"
        "- [ ] work `user/ready.c`\n"
    )
    sym_todo = primary / "todo" / "11-apps" / "TODO-99-linked.md"
    sym_todo.symlink_to(ext_todo)
    try:
        git(primary, "add", "todo/11-apps/TODO-99-linked.md")
        git(primary, "commit", "-qm", "commit symlinked todo")
        with pytest.raises(bus.BusError, match="cannot snapshot"):
            bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
        with pytest.raises(bus.BusError, match="cannot snapshot"):
            bus.cmd_claim_section(
                argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c"),
                primary,
            )
        with pytest.raises(bus.BusError, match="cannot snapshot"):
            bus.cmd_assign(
                argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/ready.c", base_sha=None, notes="",
                ),
                primary,
            )
    finally:
        git(primary, "reset", "--hard", saved_head_s8)
        git(helper_repo["tmp"] / "impossible-os-lane-5", "reset", "--hard", saved_head_s8)
        if sym_todo.exists() or sym_todo.is_symlink():
            sym_todo.unlink()

    # 9. Live protection check race: restore buildable debt section 2, then transiently insert an
    #    orchestrator-only path (.conclave/lanes.toml) into live section 2 during _row_protected_paths and restore
    #    it before parity. Because lane 5 evaluates protection from snapshot text, debt still wins across all 3 routes.
    saved_head_s9 = git(primary, "rev-parse", "HEAD").stdout.strip()
    orig_protected = bus._row_protected_paths
    try:
        app_md.write_text(
            app_md.read_text()
            .replace("| 2. App review debt | [x] | none |", "| 2. App review debt | [ ] | none |")
            .replace("- [x] work `user/g.c`\n\n> **Verified:** 2026-12-13\n> **Quality reviewed:** 2026-12-13",
                     "- [ ] work `user/g.c`")
        )
        plan_md.write_text(plan_md.read_text().replace(f"| [x]  | `{debt_ref}`", f"| [ ]  | `{debt_ref}`"))
        git(primary, "add", "-A")
        git(primary, "commit", "-qm", "restore buildable debt for protected race")
        committed_debt_app = app_md.read_text()

        for route in ("claim-next", "claim-section", "assign"):
            pulsed = {"done": False}

            def pulsing_protected(*a, **k):
                pulsed["done"] = True
                app_md.write_text(committed_debt_app.replace("- [ ] work `user/g.c`", "- [ ] work `.conclave/lanes.toml`"))
                try:
                    return orig_protected(*a, **k)
                finally:
                    app_md.write_text(committed_debt_app)

            monkeypatch.setattr(bus, "_row_protected_paths", pulsing_protected)
            if route == "claim-next":
                assert bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary) == 0
                assert pulsed["done"]
                claims_now = json.loads((helper_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())
                assert any(c["section"] == 2 and c["owner"] == "lane-5" for c in claims_now["claims"].values())
                bus_cmd(primary, "release", "lane-5")
            elif route == "claim-section":
                args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c")
                with pytest.raises(bus.BusError, match="review-debt pile first"):
                    bus.cmd_claim_section(args, primary)
                assert pulsed["done"]
            else:
                args = argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/ready.c", base_sha=None, notes="",
                )
                with pytest.raises(bus.BusError, match="review-debt pile first"):
                    bus.cmd_assign(args, primary)
                assert pulsed["done"]
    finally:
        monkeypatch.setattr(bus, "_row_protected_paths", orig_protected)
        git(primary, "reset", "--hard", saved_head_s9)
        git(helper_repo["tmp"] / "impossible-os-lane-5", "reset", "--hard", saved_head_s9)

    # 10. Worker checkout FIFO replacement: _worker_checkout_has_section uses descriptor-first bounded reads
    #     and fails immediately with <non-regular> instead of hanging on Path.read_text() under bus_lock().
    wt5_app = helper_repo["tmp"] / "impossible-os-lane-5" / "todo" / "11-apps" / "TODO-02-app.md"
    wt5_saved = wt5_app.read_bytes()
    orig_wt_check2 = bus._worker_checkout_has_section
    try:
        for route in ("claim-next", "claim-section", "assign"):
            swapped = {"done": False}

            def swapping_wt_check(*a, **k):
                swapped["done"] = True
                wt5_app.unlink()
                os.mkfifo(wt5_app)
                try:
                    return orig_wt_check2(*a, **k)
                finally:
                    wt5_app.unlink()
                    wt5_app.write_bytes(wt5_saved)

            monkeypatch.setattr(bus, "_worker_checkout_has_section", swapping_wt_check)
            if route == "claim-next":
                rc = bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
                assert rc == 3 and swapped["done"]
            elif route == "claim-section":
                args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c")
                with pytest.raises(bus.BusError, match="cannot verify TODO state"):
                    bus.cmd_claim_section(args, primary)
                assert swapped["done"]
            else:
                args = argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/ready.c", base_sha=None, notes="",
                )
                with pytest.raises(bus.BusError, match="cannot verify TODO state"):
                    bus.cmd_assign(args, primary)
                assert swapped["done"]
    finally:
        monkeypatch.setattr(bus, "_worker_checkout_has_section", orig_wt_check2)
        if wt5_app.exists() or wt5_app.is_symlink():
            wt5_app.unlink()
        wt5_app.write_bytes(wt5_saved)

    # 11. Oversized track plan: _load_lane5_snapshot enforces _MAX_TODO_SNAP_BYTES with no preliminary
    #     unbounded live read and fails closed across all 3 routes.
    big_track = primary / "todo" / "weekend-plan.md"
    big_track.write_text("# Big track\n" + ("x" * 2048) + "\n")
    monkeypatch.setattr(bus, "_MAX_TODO_SNAP_BYTES", 512)
    try:
        with pytest.raises(bus.BusError, match="cannot be read"):
            bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
        with pytest.raises(bus.BusError, match="cannot be read"):
            bus.cmd_claim_section(
                argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c"),
                primary,
            )
        with pytest.raises(bus.BusError, match="cannot be read"):
            bus.cmd_assign(
                argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/ready.c", base_sha=None, notes="",
                ),
                primary,
            )
    finally:
        monkeypatch.setattr(bus, "_MAX_TODO_SNAP_BYTES", 16 * 1024 * 1024)
        big_track.unlink()

    # 12. Live temporary lane pin + transient orchestrator-only edit during _pin_match:
    #     lane 11 pins phase 1 (which holds app section 1); live app_md transiently adds CLAUDE.md during
    #     _pin_match and restores it before parity. Because lane 5 evaluates pin ownership from the immutable
    #     snapshot, all 3 routes still see the row as pinned to lane 11 and refuse.
    import hashlib as _hl
    saved_head_s12 = git(primary, "rev-parse", "HEAD").stdout.strip()
    map_file = primary / ".conclave" / "lanes.toml"
    saved_map_s12 = map_file.read_text()
    focus_file = primary / "todo" / "focus-plan.md"
    orig_pin_match = bus._pin_match
    try:
        map_file.write_text(
            saved_map_s12 + '\n[lane.lane-11]\nrole = "worker"\nengine = "agy"\nmodel = "gemini-4-neon-medium"\n'
            'effort = "medium"\nbranch = "lane/lane-11"\nworktree = "../impossible-os-lane-11"\n'
            'paths = []\noutput = "commits"\nlimits = { memory_max = "4G", cpu_quota = "150%" }\n'
            'temporary = true\npin = ["phase 1"]\n'
        )
        body = "# Focus Plan\n\n## 1. Fixture\n\n" + _TABLE_HEAD + _focus_row("11", "02", 1, "Ready product")
        focus_file.write_text(body + f"\n<!-- track: end sha256={_hl.sha256(body.encode()).hexdigest()} -->\n")
        git(primary, "add", ".conclave/lanes.toml", "todo/focus-plan.md")
        git(primary, "commit", "-qm", "add live lane-11 pinning sec1")
        bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "t11")
        committed_s12 = app_md.read_text()

        for route in ("claim-next", "claim-section", "assign"):
            pulsed = {"done": False}

            def pulsing_pin_match(*a, **k):
                pulsed["done"] = True
                app_md.write_text(committed_s12.replace("- [ ] work `user/ready.c`", "- [ ] work `CLAUDE.md`"))
                try:
                    return orig_pin_match(*a, **k)
                finally:
                    app_md.write_text(committed_s12)

            monkeypatch.setattr(bus, "_pin_match", pulsing_pin_match)
            if route == "claim-next":
                rc = bus.cmd_claim_next(argparse.Namespace(lane="lane-5", candidates_json=None, paths=None), primary)
                assert rc == 1 and pulsed["done"]
            elif route == "claim-section":
                args = argparse.Namespace(lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1", paths="user/ready.c")
                with pytest.raises(bus.BusError, match="pinned to live lane lane-11"):
                    bus.cmd_claim_section(args, primary)
                assert pulsed["done"]
            else:
                args = argparse.Namespace(
                    lane="lane-5", todo="todo/11-apps/TODO-02-app.md", section="1",
                    paths="user/ready.c", base_sha=None, notes="",
                )
                with pytest.raises(bus.BusError, match="pinned to live lane lane-11"):
                    bus.cmd_assign(args, primary)
                assert pulsed["done"]
    finally:
        monkeypatch.setattr(bus, "_pin_match", orig_pin_match)
        git(primary, "reset", "--hard", saved_head_s12)
        git(helper_repo["tmp"] / "impossible-os-lane-5", "reset", "--hard", saved_head_s12)
        if focus_file.exists():
            focus_file.unlink()

    # 13. Zero live TODO section reads after capture: forbid _infer_section_text and _section_text on the
    #     live primary checkout for both --candidates-json claim-next and non-ready/excluded direct claims.
    orig_infer_sec = bus._infer_section_text
    orig_sec_text = bus._section_text

    def forbid_live_infer(r, *a, **k):
        if Path(r).resolve() == primary.resolve():
            raise AssertionError(f"live _infer_section_text forbidden for lane 5: {a}")
        return orig_infer_sec(r, *a, **k)

    def forbid_live_sec(r, *a, **k):
        if Path(r).resolve() == primary.resolve():
            raise AssertionError(f"live _section_text forbidden for lane 5: {a}")
        return orig_sec_text(r, *a, **k)

    monkeypatch.setattr(bus, "_infer_section_text", forbid_live_infer)
    monkeypatch.setattr(bus, "_section_text", forbid_live_sec)
    cjson_live = helper_repo["tmp"] / "no_live_read.json"
    cjson_live.write_text(json.dumps([
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 99, "paths": ["user/ready.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 4, "paths": ["user/blocked.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/ready.c"]},
    ]))
    assert bus.cmd_claim_next(
        argparse.Namespace(lane="lane-5", candidates_json=str(cjson_live), paths=None), primary) == 0
    bus_cmd(primary, "release", "lane-5")
    for tf_bad, sec_bad, p_bad in (
        ("todo/11-apps/TODO-02-app.md", "4", "user/blocked.c"),
        ("todo/00-infrastructure/TODO-11-lanes.md", "1", "scripts/mach.py"),
    ):
        with pytest.raises(bus.BusError):
            bus.cmd_claim_section(
                argparse.Namespace(lane="lane-5", todo=tf_bad, section=sec_bad, paths=p_bad), primary)
        with pytest.raises(bus.BusError):
            bus.cmd_assign(
                argparse.Namespace(
                    lane="lane-5", todo=tf_bad, section=sec_bad, paths=p_bad, base_sha=None, notes=""),
                primary,
            )

    # 14. Equal-size, preserved-mtime --candidates-json replacement during _prepare_worker:
    #     snap_sig binds to the SHA-256 digest of the JSON bytes, so lane 5 detects the replacement,
    #     reloads, and publishes the NEW selection's lease instead of the superseded one.
    cjson_swap = helper_repo["tmp"] / "swap.json"
    txt_a = json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/ready.c"]}])
    txt_b = json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/done.c "]}])
    # Exact equal byte length, swapping user/ready.c -> user/done.c (with trailing space padded in JSON).
    txt_b = json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/done.c"]}])
    if len(txt_a) > len(txt_b):
        txt_b = txt_b + (" " * (len(txt_a) - len(txt_b)))
    elif len(txt_b) > len(txt_a):
        txt_a = txt_a + (" " * (len(txt_b) - len(txt_a)))
    assert len(txt_a.encode()) == len(txt_b.encode())
    cjson_swap.write_text(txt_a)
    orig_stat = cjson_swap.stat()
    swapped_json = {"done": False}

    def swapping_json_prep(*a, **k):
        res = orig_prep(*a, **k)
        if not swapped_json["done"]:
            swapped_json["done"] = True
            cjson_swap.write_text(txt_b)
            os.utime(cjson_swap, ns=(orig_stat.st_atime_ns, orig_stat.st_mtime_ns))
        return res

    monkeypatch.setattr(bus, "_prepare_worker", swapping_json_prep)
    assert bus.cmd_claim_next(
        argparse.Namespace(lane="lane-5", candidates_json=str(cjson_swap), paths=None), primary) == 0
    assert swapped_json["done"]
    claims_s14 = json.loads((helper_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json").read_text())
    c_s14 = next(iter(claims_s14["claims"].values()))
    assert "user/done.c" in c_s14["leased_paths"] and "user/ready.c" in c_s14["leased_paths"]
    bus_cmd(primary, "release", "lane-5")

    # 15. Malformed --candidates-json hints (fractional section, boolean section, scalar string paths)
    #     are rejected with BusError before entering bus_lock().
    monkeypatch.setattr(bus, "_prepare_worker", orig_prep)
    for bad_payload, match in (
        ([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1.9}], "positive integer"),
        ([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": True}], "positive integer"),
        ([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": "Makefile"}], "array of strings"),
        ([{"todo_file": "../escape.md", "section": 1}], "canonical"),
    ):
        cjson_bad = helper_repo["tmp"] / "bad_hints.json"
        cjson_bad.write_text(json.dumps(bad_payload))
        with pytest.raises(bus.BusError, match=match):
            bus.cmd_claim_next(
                argparse.Namespace(lane="lane-5", candidates_json=str(cjson_bad), paths=None), primary)

    # 16. Large distinct JSON path hint list (16,000 entries): collapsed in O(n * depth) and rejected
    #     before entering bus_lock() well under BUS_LOCK_SECS.
    cjson_huge = helper_repo["tmp"] / "huge_hints.json"
    huge_paths = [f"user/f{i:05d}.c" for i in range(16000)]
    cjson_huge.write_text(json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": huge_paths}]))
    t_huge = time.monotonic()
    with pytest.raises(bus.BusError, match="worker record budget"):
        bus.cmd_claim_next(
            argparse.Namespace(lane="lane-5", candidates_json=str(cjson_huge), paths=None), primary)
    assert (time.monotonic() - t_huge) < 2.0
    # And set-based _collapse_paths handles 16,000 paths in milliseconds.
    t_col = time.monotonic()
    collapsed = bus._collapse_paths(["user/", *huge_paths])
    assert collapsed == ["user/"] and (time.monotonic() - t_col) < 0.5

    # 17. Symmetric O(n * depth) _lists_overlap on two disjoint 4,500-entry record-sized leases (< 0.5s),
    #     end-to-end claim-next succeeding with a valid 4,500-path JSON hint list under lanes.encode_record,
    #     and pre-collapse rejection of an over-deep single path hint (240,000 components).
    lease_a = [f"a/{i:04d}.c" for i in range(4500)]
    lease_b = [f"b/{i:04d}.c" for i in range(4500)]
    t_ov = time.monotonic()
    assert not bus._lists_overlap(lease_a, lease_b + lease_b)
    assert bus._lists_overlap(["a/"], lease_a) and bus._lists_overlap(lease_a, ["a"])
    assert (time.monotonic() - t_ov) < 0.5
    cjson_4500 = helper_repo["tmp"] / "valid_4500.json"
    cjson_4500.write_text(json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": lease_a}]))
    t_e2e = time.monotonic()
    assert bus.cmd_claim_next(
        argparse.Namespace(lane="lane-5", candidates_json=str(cjson_4500), paths=None), primary) == 0
    assert (time.monotonic() - t_e2e) < 5.0
    bus_cmd(primary, "release", "lane-5")
    cjson_deep = helper_repo["tmp"] / "deep_hint.json"
    cjson_deep.write_text(json.dumps([{"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["a/" * 240000 + "x"]}]))
    t_deep = time.monotonic()
    with pytest.raises(bus.BusError, match="oversized or over-deep"):
        bus.cmd_claim_next(
            argparse.Namespace(lane="lane-5", candidates_json=str(cjson_deep), paths=None), primary)
    assert (time.monotonic() - t_deep) < 0.5


def test_lane_5_edge_cases_hardware_debt_fences_blocked_debt_cjson_and_unreadable_track(helper_repo):
    """Covers hardware-bound follow-ups, debt blocked by another lane's lease, --candidates-json intersection,
    fenced metadata examples, and unreadable track plans."""
    primary = _setup_lane5_planner_repo(helper_repo)
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")
    bus_cmd(primary, "beat", "lane-2", "--pid", str(os.getpid()), "--task", "w2")

    # 1. --candidates-json omitting debt or giving a debt row an invalid path hint cannot bypass waiting debt,
    #    and non-ready rows in JSON are refused.
    cjson = helper_repo["tmp"] / "bypass.json"
    cjson.write_text(json.dumps([
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 2, "paths": ["/abs/invalid.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 4, "paths": ["user/blocked.c"]},
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/ready.c"]},
    ]))
    r = bus_cmd(primary, "claim-next", "lane-5", "--candidates-json", str(cjson))
    assert json.loads(r.stdout)["claim"]["section"] == 2  # authoritative debt still won despite invalid path hint
    bus_cmd(primary, "release", "lane-5")

    # 1b. Missing todo-plan.py or implementation-plan.md refuses --candidates-json for lane 5 (no bypass).
    plan_file = primary / "todo" / "implementation-plan.md"
    saved_plan = plan_file.read_text()
    plan_file.unlink()
    try:
        r = bus_cmd(primary, "claim-next", "lane-5", "--candidates-json", str(cjson), check=False)
        assert r.returncode != 0
    finally:
        plan_file.write_text(saved_plan)

    # 2. When another lane holds the debt row's source file, direct claim/assign AND claim-next --paths
    #    refuse the blocked debt row even with unrelated explicit --paths, and admit disjoint ready product work.
    bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/08-graphics-ui/TODO-03-ui.md",
            "--section", "1", "--paths", "user/g.c")
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                    "--section", "2", "--paths", "user/ready.c", check=False)
        assert r.returncode != 0, (verb, r.stdout, r.stderr)
    r = bus_cmd(primary, "claim-next", "lane-5", "--paths", "user/ready.c")
    assert json.loads(r.stdout)["claim"]["section"] == 1
    bus_cmd(primary, "release", "lane-5")
    r = bus_cmd(primary, "claim-section", "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "1", "--paths", "user/ready.c")
    assert json.loads(r.stdout)["claim"]["section"] == 1
    bus_cmd(primary, "release", "lane-5")
    bus_cmd(primary, "release", "lane-2")

    # 3. Hardware-bound follow-up (Spawned-by: section + **Needs:** bare-metal): refused for lane 5 across all routes,
    #    excluded from scripts/lane5/pile.py, and NOT reserved from lane 2 while lane 5 is live.
    app_md = primary / "todo" / "11-apps" / "TODO-02-app.md"
    app_md.write_text(app_md.read_text().replace(
        "## 2. App review debt\n\n> **Spawned-by:** section 1 (review)\n",
        "## 2. App review debt\n\n> **Spawned-by:** section 1 (review)\n**Needs:** bare-metal\n",
    ))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "hardware-bound follow-up")
    spec = importlib.util.spec_from_file_location("lane5_pile_check", REPO / "scripts" / "lane5" / "pile.py")
    pile_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pile_mod)
    assert not any(p == "todo/11-apps/TODO-02-app.md" and n == 2 for _, p, n, _ in pile_mod.pile(primary))
    for verb in ("claim-section", "assign"):
        r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                    "--section", "2", "--paths", "user/g.c", check=False)
        assert r.returncode != 0 and "bare-metal" in (r.stdout + r.stderr)
    r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "2", "--paths", "user/g.c")
    assert json.loads(r.stdout)["status"] == "claimed"
    bus_cmd(primary, "release", "lane-2")

    # 4. Fenced, blockquoted-fenced, and HTML-commented examples (including duplicate section headings) are ignored
    #    by both scripts/lane5/pile.py and lane_bus.py, and never manufacture debt or reserve the section from builders.
    app_md.write_text(app_md.read_text().replace(
        "## 1. Ready product\n\n> **Spawned-by:** root\n",
        "```md\n## 1. Fake example heading\n> **Spawned-by:** section 9\n```\n"
        "<!--\n## 1. Commented example heading\n> **Spawned-by:** section 7\n-->\n\n"
        "## 1. Ready product\n\n> **Spawned-by:** root\n\n"
        "```md\n**Needs:** bare-metal\n> **Spawned-by:** section 9\n```\n"
        "> ```md\n> > **Spawned-by:** section 8\n> ```\n"
        "<!--\n> **Spawned-by:** section 7\n-->\n",
    ))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "fenced and commented metadata examples")
    assert not any(p == "todo/11-apps/TODO-02-app.md" and n == 1 for _, p, n, _ in pile_mod.pile(primary))
    # Ordinary builder lane 2 can still claim section 1 even while lane 5 is live (it is NOT review debt).
    r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/11-apps/TODO-02-app.md",
                "--section", "1", "--paths", "user/ready.c")
    assert json.loads(r.stdout)["status"] == "claimed"
    bus_cmd(primary, "release", "lane-2")
    r = bus_cmd(primary, "claim-next", "lane-5")
    assert json.loads(r.stdout)["claim"]["section"] == 1
    bus_cmd(primary, "release", "lane-5")

    # 4b. Duplicate visible headings: pile.py and lane_bus.py both use first-occurrence semantics in both orders.
    saved_app = app_md.read_text()
    saved_head_4b = git(primary, "rev-parse", "HEAD").stdout.strip()
    try:
        # Order A: ordinary first, follow-up second -> neither pile nor bus classifies section 1 as debt.
        app_md.write_text(saved_app + "\n## 1. Duplicate follow-up\n\n> **Spawned-by:** section 9\n\n- [ ] work `user/ready.c`\n")
        assert not any(p == "todo/11-apps/TODO-02-app.md" and n == 1 for _, p, n, _ in pile_mod.pile(primary))
        r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/11-apps/TODO-02-app.md",
                    "--section", "1", "--paths", "user/ready.c")
        assert json.loads(r.stdout)["status"] == "claimed"
        bus_cmd(primary, "release", "lane-2")
        # Order B: follow-up first, ordinary second (even when second declares bare-metal) -> both pile and bus
        # classify section 1 as debt from the first occurrence, with the first occurrence's title.
        app_md.write_text(saved_app.replace(
            "## 1. Ready product\n\n> **Spawned-by:** root\n",
            "## 1. First debt\n\n> **Spawned-by:** section 9\n\n- [ ] work `user/ready.c`\n\n"
            "## 1. Second ordinary\n\n> **Spawned-by:** root\n**Needs:** bare-metal\n",
        ))
        git(primary, "add", "todo/11-apps/TODO-02-app.md")
        git(primary, "commit", "-qm", "duplicate heading order B")
        hits = [(p, n, t) for _, p, n, t in pile_mod.pile(primary) if p == "todo/11-apps/TODO-02-app.md" and n == 1]
        assert hits == [("todo/11-apps/TODO-02-app.md", 1, "First debt")], hits
        r = bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/11-apps/TODO-02-app.md",
                    "--section", "1", "--paths", "user/ready.c", check=False)
        assert r.returncode != 0 and "lane-5" in (r.stdout + r.stderr)
        r = bus_cmd(primary, "claim-next", "lane-5")
        claim_b = json.loads(r.stdout)["claim"]
        assert claim_b["section"] == 1 and claim_b["title"] == "First debt", claim_b
        bus_cmd(primary, "release", "lane-5")
    finally:
        git(primary, "reset", "--hard", saved_head_4b)
        git(helper_repo["tmp"] / "impossible-os-lane-5", "reset", "--hard", saved_head_4b)
        app_md.write_text(saved_app)

    # 4c. Newly filed buildable debt present in TODO but NOT yet synced into implementation-plan.md still wins
    #     across claim-next, claim-section, and assign, and is NOT published until main commits it (worker checkout
    #     must actually hold the section). Also verify assign reaps a dead unarmed worker's stale debt claim first.
    (primary / "user" / "unsynced.c").write_text("int unsynced(void) { return 0; }\n")
    saved_app_unsynced = app_md.read_text()
    saved_head = git(primary, "rev-parse", "HEAD").stdout.strip()
    try:
        app_md.write_text(
            saved_app_unsynced.replace(
                "| 6. Done row | [x] | none |\n",
                "| 6. Done row | [x] | none |\n| 7. Unsynced debt | [ ] | none |\n",
            ) + "\n## 7. Unsynced debt\n\n> **Spawned-by:** section 1 (review)\n\n- [ ] work `user/unsynced.c`\n"
        )
        # Before main commits section 7: ordinary work is refused (debt waits), AND claiming section 7 itself waits/refuses
        # because the worker checkout does not yet contain section 7.
        r = bus_cmd(primary, "claim-next", "lane-5", check=False)
        assert r.returncode == 3 and "waiting-for-orchestrator" in r.stdout, (r.returncode, r.stdout, r.stderr)
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "7", "--paths", "user/unsynced.c", check=False)
            assert r.returncode != 0 and "does not yet hold" in (r.stdout + r.stderr), (verb, r.stdout, r.stderr)
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "1", "--paths", "user/ready.c", check=False)
            assert r.returncode != 0 and "review-debt pile first" in (r.stdout + r.stderr), (verb, r.stdout, r.stderr)

        # Once main commits section 7 (still unsynced in implementation-plan.md), all three routes admit section 7
        # and the worker checkout holds it.
        git(primary, "add", "todo/11-apps/TODO-02-app.md", "user/unsynced.c")
        git(primary, "commit", "-qm", "commit unsynced debt")
        r = bus_cmd(primary, "claim-next", "lane-5")
        assert json.loads(r.stdout)["claim"]["section"] == 7
        assert "## 7. Unsynced debt" in (helper_repo["tmp"] / "impossible-os-lane-5" / "todo/11-apps/TODO-02-app.md").read_text()
        bus_cmd(primary, "release", "lane-5")
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "7", "--paths", "user/unsynced.c")
            assert json.loads(r.stdout)["claim"]["section"] == 7
            bus_cmd(primary, "release", "lane-5")

        # Dead unarmed worker holding section 7's debt claim: assign reaps the stale claim before evaluating
        # debt priority and refuses assigning ordinary section 1 while section 7 is reclaimed and waiting.
        claims_file = helper_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json"
        cdata = json.loads(claims_file.read_text())
        cdata["claims"][f"todo/11-apps/TODO-02-app.md {SEC_SIGN}7"] = {
            "claim_id": "deaddebt01", "owner": "lane-1", "todo_file": "todo/11-apps/TODO-02-app.md",
            "section": 7, "title": "Unsynced debt", "branch": "lane/lane-1",
            "base_sha": git(primary, "rev-parse", "HEAD").stdout.strip(),
            "head_sha": git(primary, "rev-parse", "HEAD").stdout.strip(),
            "leased_paths": ["todo/11-apps/TODO-02-app.md", "user/unsynced.c"],
            "state": "claimed", "handoff_id": None, "claimed_at": 1.0, "updated_at": 1.0, "notes": "",
        }
        claims_file.write_text(json.dumps(cdata))
        r = bus_cmd(primary, "assign", "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                    "--section", "1", "--paths", "user/ready.c", check=False)
        assert r.returncode != 0 and "review-debt pile first" in (r.stdout + r.stderr), (r.stdout, r.stderr)
    finally:
        git(primary, "reset", "--hard", saved_head)
        git(helper_repo["tmp"] / "impossible-os-lane-5", "reset", "--hard", saved_head)
        app_md.write_text(saved_app_unsynced)

    # 4d. Uncommitted dependency-table edits (unblocking a blocked debt row) and uncommitted fenced path edits
    #     on main are refused across claim-next, claim-section, and assign until committed on main.
    saved_head_4d = git(primary, "rev-parse", "HEAD").stdout.strip()
    saved_app_4d = app_md.read_text()
    try:
        # Uncommitted Implementation Order edit removing section 4's prerequisite must not publish section 4.
        app_md.write_text(saved_app_4d.replace(f"| 4. Blocked row | [ ] | {SEC_SIGN}1 |", "| 4. Blocked row | [ ] | none |"))
        r = bus_cmd(primary, "claim-next", "lane-5", check=False)
        assert r.returncode == 3 and "stale TODO state" in r.stdout, (r.returncode, r.stdout, r.stderr)
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "4", "--paths", "user/blocked.c", check=False)
            assert r.returncode != 0 and "stale TODO state" in (r.stdout + r.stderr), (verb, r.stdout, r.stderr)

        # Uncommitted fenced path edit inside an already-committed debt section must not publish a stale lease.
        app_md.write_text(
            saved_app_4d.replace(
                "| 6. Done row | [x] | none |\n",
                "| 6. Done row | [x] | none |\n| 8. Fenced lease debt | [ ] | none |\n",
            ) + "\n## 8. Fenced lease debt\n\n> **Spawned-by:** section 1 (review)\n\n```text\nuser/fenced_a.c\n```\n- [ ] fix\n"
        )
        (primary / "user" / "fenced_a.c").write_text("int fa(void) { return 1; }\n")
        (primary / "user" / "fenced_b.c").write_text("int fb(void) { return 2; }\n")
        git(primary, "add", "todo/11-apps/TODO-02-app.md", "user/fenced_a.c", "user/fenced_b.c")
        git(primary, "commit", "-qm", "commit fenced debt")
        # Edit only the fenced path on main without committing.
        app_md.write_text(app_md.read_text().replace("user/fenced_a.c", "user/fenced_b.c"))
        r = bus_cmd(primary, "claim-next", "lane-5", check=False)
        assert r.returncode == 3 and "stale TODO state" in r.stdout, (r.returncode, r.stdout, r.stderr)
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "8", "--paths", "user/fenced_b.c", check=False)
            assert r.returncode != 0 and "stale TODO state" in (r.stdout + r.stderr), (verb, r.stdout, r.stderr)
    finally:
        git(primary, "reset", "--hard", saved_head_4d)
        git(helper_repo["tmp"] / "impossible-os-lane-5", "reset", "--hard", saved_head_4d)
        app_md.write_text(saved_app_4d)

    # 4e. Product fallback lease bypass: with debt cleared (section 2 is hardware-bound) and lane 2 holding
    #     user/ready.c, explicit --paths or --candidates-json path hints naming an unrelated file cannot bypass
    #     section 1's inferred lease across claim-next, claim-section, or assign.
    bus_cmd(primary, "claim-section", "lane-2", "--todo", "todo/08-graphics-ui/TODO-03-ui.md",
            "--section", "1", "--paths", "user/ready.c")
    prod_json = helper_repo["tmp"] / "prod_bypass.json"
    prod_json.write_text(json.dumps([
        {"todo_file": "todo/11-apps/TODO-02-app.md", "section": 1, "paths": ["user/done.c"]},
    ]))
    try:
        r = bus_cmd(primary, "claim-next", "lane-5", "--paths", "user/done.c", check=False)
        assert r.returncode == 1 and "no-disjoint-candidate" in r.stdout, (r.returncode, r.stdout, r.stderr)
        r = bus_cmd(primary, "claim-next", "lane-5", "--candidates-json", str(prod_json), check=False)
        assert r.returncode == 1 and "no-disjoint-candidate" in r.stdout, (r.returncode, r.stdout, r.stderr)
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "1", "--paths", "user/done.c", check=False)
            assert r.returncode != 0 and "overlap" in (r.stdout + r.stderr), (verb, r.stdout, r.stderr)
    finally:
        bus_cmd(primary, "release", "lane-2")

    # 5. Unreadable track plan (FIFO): lane 5 fails closed across all routes instead of treating tracked rows as debt.
    fifo = primary / "todo" / "weekend-plan.md"
    os.mkfifo(fifo)
    try:
        r = bus_cmd(primary, "claim-next", "lane-5", check=False)
        assert r.returncode != 0 and "cannot be read" in (r.stdout + r.stderr)
        for verb in ("claim-section", "assign"):
            r = bus_cmd(primary, verb, "lane-5", "--todo", "todo/11-apps/TODO-02-app.md",
                        "--section", "1", "--paths", "user/ready.c", check=False)
            assert r.returncode != 0 and "cannot be read" in (r.stdout + r.stderr)
    finally:
        fifo.unlink()


def test_lane_5_desktop_icon_builds_for_both_codex_and_agy(tmp_path):
    """campaign-icon.py lane-badge supports both codex and agy engines for lane 5 so lane-desktop.sh succeeds."""
    if not shutil.which("rsvg-convert"):
        pytest.skip("rsvg-convert not installed")
    out_dir = tmp_path / "icons"
    out_dir.mkdir()
    script = f'source "{REPO}/scripts/lane-desktop.sh"; make_lane_icons "$1"'
    r = subprocess.run(["bash", "-c", script, "x", str(out_dir)], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    lane5_icons = list(out_dir.glob("*lane-5*.ico"))
    assert lane5_icons, list(out_dir.iterdir())
    # Direct lane-badge probe for both engines.
    base = lane5_icons[0]
    for eng in ("codex", "agy"):
        dst = tmp_path / f"lane5-{eng}.ico"
        r2 = subprocess.run([sys.executable, str(REPO / "scripts" / "campaign-icon.py"),
                             "lane-badge", str(base), "lane-5", str(dst), eng],
                            capture_output=True, text=True, timeout=30)
        assert r2.returncode == 0 and dst.is_file(), (eng, r2.stderr)


# --- pins on the worker lanes (the three-lane system): lanes 1 to 3 take a pin instead of an affinity -----------

LANE3_AFFINITY = 'affinity = ["08-graphics-ui", "00-infrastructure"]\n'
SCHED = "todo/02-kernel-core/TODO-01"          # the sched file's pin prefix


def _sec(n: int) -> str:
    """An exact-section pin entry for section N of the sched file (assembled, never spelled as one reference)."""
    return f"{SCHED} section {n}"


def _pinned_map(pin: list[str]) -> str:
    """FOUR_LANE_MAP with lane-3 pinned to PIN in place of its affinity."""
    assert FOUR_LANE_MAP.count(LANE3_AFFINITY) == 1
    return FOUR_LANE_MAP.replace(LANE3_AFFINITY, "pin = [" + ", ".join(json.dumps(r) for r in pin) + "]\n")


def test_a_pin_is_optional_on_lanes_1_to_3_and_never_with_an_affinity_or_on_main():
    sec = _sec(3)
    got = lanes.parse_map(_pinned_map(["phase 4", "phase 5"]))
    assert got["lanes"]["lane-3"]["pin"] == ["phase 4", "phase 5"] and "affinity" not in got["lanes"]["lane-3"]
    assert lanes.parse_map(_pinned_map([sec]))["lanes"]["lane-3"]["pin"] == [sec]     # one exact section, alone
    for bad in ([], ["todo/02-kernel-core/TODO-01"], ["phase 03"], [sec.replace("section 3", "section 03")]):
        with pytest.raises(lanes.LaneError):
            lanes.parse_map(_pinned_map(bad))                    # no phase or section, or a second spelling
    with pytest.raises(lanes.LaneError, match="no affinity"):
        lanes.parse_map(FOUR_LANE_MAP.replace(LANE3_AFFINITY, LANE3_AFFINITY + 'pin = ["phase 4"]\n'))
    with pytest.raises(lanes.LaneError, match="worker lanes 1 to 3"):
        lanes.parse_map(FOUR_LANE_MAP.replace('[lane.main]\n', '[lane.main]\npin = ["phase 4"]\n', 1))


def test_two_lanes_never_pin_the_same_row():
    one, other = _sec(3), _sec(1)
    assert lanes.pins_overlap([one], [one]) == one
    assert lanes.pins_overlap([one], [other]) is None                              # two sections of one file
    assert lanes.pins_overlap(["phase 4"], ["phase 4", "todo/02-kernel-core/TODO-01"]) == "phase 4"
    assert lanes.pins_overlap(["phase 4", "todo/02-kernel-core/TODO-01"], ["phase 4", "todo/11-apps/TODO-02"]) is None
    assert lanes.pins_overlap([one], ["phase 3"]) == one          # a phase pin may hold the section: refused
    assert lanes.pins_overlap([one], ["phase 3", "todo/11-apps/TODO-02"]) is None   # narrowed to another file
    lane2 = 'affinity = ["09-shell-utilities", "11-apps"]\n'
    two = _pinned_map([one])
    assert two.count(lane2) == 1
    with pytest.raises(lanes.LaneError, match="pin the same rows"):
        lanes.parse_map(two.replace(lane2, 'pin = ["phase 3"]\n'))


@pytest.fixture
def pinned3_repo(temp_repo):
    """temp_repo with lane-11 gone and lane-3 pinned to one exact section of the sched file: sections 1 and 3 of
    that file are both in phase 3 of the focus plan, and only section 3 is pinned."""
    primary = temp_repo["primary"]
    (primary / ".conclave" / "lanes.toml").write_text(_pinned_map([_sec(3)]))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "lane-3 pinned to one section")
    temp_repo["cfile"].write_text(json.dumps([
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 1, "paths": ["src/kernel/k.c"]},
        {"todo_file": "todo/02-kernel-core/TODO-01-sched.md", "section": 3, "paths": ["src/kernel/b.c"]},
    ]))
    return temp_repo


def test_a_lane_pinned_to_one_section_claims_only_that_section(pinned3_repo):
    primary = pinned3_repo["primary"]
    bus_cmd(primary, "beat", "lane-3", "--pid", str(os.getpid()), "--task", "w3")
    _, out = _claim(pinned3_repo, "lane-3")
    assert out["claim"]["todo_file"] == "todo/02-kernel-core/TODO-01-sched.md" and out["claim"]["section"] == 3
    r = bus_cmd(primary, "claim-section", "lane-3", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                "--section", "1", "--paths", "src/kernel/k.c", check=False)
    assert r.returncode != 0 and "outside its pin" in (r.stdout + r.stderr)


def test_a_builder_leaves_a_live_pinned_lanes_section_and_takes_the_other(pinned3_repo):
    primary = pinned3_repo["primary"]
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    bus_cmd(primary, "beat", "lane-3", "--pid", str(os.getpid()), "--task", "w3")
    _, out = _claim(pinned3_repo, "lane-1")
    assert out["claim"]["section"] == 1                     # section 3 is lane-3's while it is live
