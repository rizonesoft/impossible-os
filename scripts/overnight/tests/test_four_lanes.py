"""Tests for the 4-lane Antigravity CLI architecture (Orchestrator + 3 worker lanes)."""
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
LANES_PY = REPO / "scripts" / "lanes.py"
BUS_PY = REPO / "scripts" / "lane_bus.py"
ICON_PY = REPO / "scripts" / "campaign-icon.py"
BRIDGE_PY = REPO / "scripts" / "agy-hook-bridge.py"
GIT = ["git", "-c", "user.email=t@example.com", "-c", "user.name=T"]
SEC_SIGN = "\u00a7"

FOUR_LANE_MAP = """stale_secs = 180
generated = ["COUNT.md", "README.md"]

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


# A lane writer stand-in for tmux fakes: a real process with its own session, so lane-writer.sh can
# record its PID and start time and lane.sh stop can signal it. Never the pytest process itself. A
# fake asks for one when it runs (fake_writer_sh), so a writer an earlier stop killed is replaced.
_FAKE_WRITERS: list[subprocess.Popen] = []
_FAKE_WRITER_DIR: list[Path] = []
# A stand-in lives only while its owner (the pytest process) does, so a suite killed before teardown
# leaves nothing running; teardown kills it sooner.
_OWNED_LOOP = 'while kill -0 "$0" 2>/dev/null; do sleep 1; done'
_FAKE_WRITER_SH = """#!/usr/bin/env bash
d="$1"; owner="$2"; p="$(cat "$d/current" 2>/dev/null)"
if [ -n "$p" ] && [ -r "/proc/$p/stat" ] && [ "$(cut -d' ' -f3 "/proc/$p/stat")" != Z ]; then echo "$p"; exit 0; fi
setsid bash -c '""" + _OWNED_LOOP + """' "$owner" >/dev/null 2>&1 </dev/null 8>&- 9>&- &   # never holds a lane lock
p=$!; echo "$p" > "$d/current"; echo "$p" >> "$d/all"; echo "$p"
"""


def fake_writer_pid() -> int:
    live = [w for w in _FAKE_WRITERS if w.poll() is None]
    if live:
        return live[-1].pid
    w = subprocess.Popen(["bash", "-c", _OWNED_LOOP, str(os.getpid())], start_new_session=True,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _FAKE_WRITERS.append(w)
    return w.pid


def fake_writer_sh() -> str:
    """A shell expression for a fake tmux: prints the PID of a live fake writer, starting one if needed."""
    d = _FAKE_WRITER_DIR[-1]
    return f"$(bash '{d}/fake-writer.sh' '{d}' '{os.getpid()}')"


def record_fake_writer(sdir: Path) -> int:
    """Record a live fake writer as the lane's writer, as lane.sh does at launch (lane-writer.sh)."""
    pid = fake_writer_pid()
    start = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]
    sdir.mkdir(parents=True, exist_ok=True)
    (sdir / "writer").write_text(f"{pid} {start}\n")
    return pid


def _kill_group(pid: int) -> None:
    for target in (-pid, pid):
        try:
            os.kill(target, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass                                  # already gone: teardown has nothing to stop


@pytest.fixture(autouse=True)
def _reap_fake_writers(tmp_path):
    d = tmp_path / "fake-writers"
    d.mkdir(exist_ok=True)
    (d / "fake-writer.sh").write_text(_FAKE_WRITER_SH)
    _FAKE_WRITER_DIR.append(d)
    yield
    _FAKE_WRITER_DIR.remove(d)
    while _FAKE_WRITERS:
        w = _FAKE_WRITERS.pop()
        _kill_group(w.pid)
        w.wait(timeout=10)
    if (d / "all").exists():
        for line in (d / "all").read_text().split():
            _kill_group(int(line))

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
    for src, rel in (
        (LANES_PY, "scripts/lanes.py"),
        (BUS_PY, "scripts/lane_bus.py"),
        (REPO / "scripts" / "review_pin.py", "scripts/review_pin.py"),
        (REPO / "scripts" / "staged_dash_check.py", "scripts/staged_dash_check.py"),
        (REPO / "scripts" / "bounded_run.py", "scripts/bounded_run.py"),
    ):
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


def write_astra_receipts(
    tree: Path,
    todo_file: str,
    section: int,
    base_sha: str,
    head_sha: str,
    *,
    prefix: str = "r",
    highest: str = "none",
    rc: int = 0,
    pass_checked: bool = True,
    worktree_sha256: str = CLEAN_WORKTREE,
    index_tree: str | None = None,
    route: str = "codex-dispatch.sh",
    done_file: bool = True,
    done_rc: str = "0",
    write_log: bool = True,
) -> str:
    reviews_dir = tree / ".claude" / "overnight" / "reviews"
    reviews_dir.mkdir(parents=True, exist_ok=True)
    manifest = reviews_dir / "manifest.jsonl"
    plan_id = f"{prefix}-plan-{section}"
    round_id = f"{prefix}-round-{head_sha[:8]}"
    resolved_tree = index_tree if index_tree is not None else git(tree, "rev-parse", f"{head_sha}^{{tree}}").stdout.strip()
    prompt_sha = "a" * 64
    plan_log = reviews_dir / f"{plan_id}.log"
    round_log = reviews_dir / f"{round_id}.log"
    if write_log:
        for lp in (plan_log, round_log):
            lp.write_text(f"# Codex Adversarial Review\n- HIGHEST: {highest}\nTurn completed (rc={rc})\n", encoding="utf-8")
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
            "logFile": str(plan_log.relative_to(tree)),
            "rc": rc,
            "pass_checked": pass_checked,
            "highest": highest,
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
            "logFile": str(round_log.relative_to(tree)),
            "rc": rc,
            "pass_checked": pass_checked,
            "highest": highest,
        },
    ]
    with manifest.open("a", encoding="utf-8") as fh:
        for row in rows:
            fh.write(json.dumps(row) + "\n")
    return f"{plan_id},{round_id}"


def test_repo_lanes_toml_validates_four_agy_lanes():
    lane_map = lanes.working_map(REPO)
    assert set(lane_map["lanes"]) == {"main", "lane-1", "lane-2", "lane-3"}
    assert lane_map["lanes"]["main"]["role"] == "orchestrator"
    assert lane_map["lanes"]["main"]["branch"] == "main"
    for name in ("main", "lane-1", "lane-2", "lane-3"):
        cfg = lane_map["lanes"][name]
        assert cfg["engine"] == "agy"
        assert cfg["model"] == "gemini-pro-orchestrator-neon"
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
    (repo / "scripts").mkdir()
    shutil.copy(LANES_PY, repo / "scripts" / "lanes.py")
    shutil.copy(BUS_PY, repo / "scripts" / "lane_bus.py")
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
    assert len(set(blobs.values())) == 4


def test_lane_sh_guards_and_worktree_setup(tmp_path, monkeypatch):
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "state"))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_bus.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")

    r_effort = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1", "--effort", "high"], cwd=repo, check=False)
    assert r_effort.returncode == 2 and "rejects --effort" in r_effort.stderr

    r_self_stop = run(["bash", str(repo / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=repo,
                      env={**os.environ, "OVERNIGHT_SEQUENCER_RUN": "1"}, check=False)
    assert r_self_stop.returncode == 1 and "cannot stop itself" in r_self_stop.stderr

    run(["bash", str(repo / "scripts" / "lane.sh"), "setup-worktrees"], cwd=repo, check=True)
    for n in (1, 2, 3):
        wt = tmp_path / f"impossible-os-lane-{n}"
        assert (wt / ".git").exists()
        assert git(wt, "symbolic-ref", "--short", "HEAD").stdout.strip() == f"lane/lane-{n}"
    # Idempotent re-run succeeds cleanly.
    run(["bash", str(repo / "scripts" / "lane.sh"), "setup-worktrees"], cwd=repo, check=True)


def test_lane_heartbeat_refreshes_and_clears(tmp_path, monkeypatch):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    for rel in (
        "scripts/overnight/lane-heartbeat.sh",
        "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh",
        "scripts/lane.sh",
        "scripts/lanes.py",
        "scripts/lane_bus.py",
    ):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    (repo / "src" / "kernel").mkdir(parents=True)
    (repo / "src" / "kernel" / "k.c").write_text("int k(void) { return 0; }\n")
    (repo / "todo" / "02-kernel-core").mkdir(parents=True)
    (repo / "todo" / "02-kernel-core" / "TODO-01-sched.md").write_text("## 1. Sched\n")
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")
    git(repo, "worktree", "add", "-q", "-b", "lane/lane-1", str(tmp_path / "impossible-os-lane-1"), "main")

    sdir = state / "impossible-os" / "lanes" / "sessions" / "lane-1"
    sdir.mkdir(parents=True)
    (sdir / "armed").write_text("now\n")
    run([sys.executable, str(repo / "scripts" / "lane_bus.py"), "--repo-root", str(repo),
         "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1"], cwd=repo, check=True)
    run([sys.executable, str(repo / "scripts" / "lane_bus.py"), "--repo-root", str(repo),
         "assign", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md", "--section", "1",
         "--paths", "src/kernel/k.c"], cwd=repo, check=True)

    bindir = tmp_path / "bin"
    bindir.mkdir()
    tmux_stub = bindir / "tmux"
    tmux_stub.write_text(f"#!/bin/sh\ncase \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n  has-session) exit 0;;\n  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={repo}\";;\n  list-panes) echo \"%42 {fake_writer_sh()}\";;\n  list-clients) echo 0;;\nesac\nexit 0\n")
    tmux_stub.chmod(0o755)
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"}

    run(["bash", str(repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "lane-1", "--once"], cwd=repo, env=env, check=True)
    rec = json.loads((state / "impossible-os" / "lanes" / "lane-1.json").read_text())
    assert "src/kernel/k.c" in rec["leased_paths"]

    # If stale lease was reaped from claims.json, beat clears orphan leased_paths instead of resurrecting.
    run([sys.executable, str(repo / "scripts" / "lane_bus.py"), "--repo-root", str(repo),
         "release", "lane-1", "--force"], cwd=repo, check=True)
    run(["bash", str(repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "lane-1", "--once"], cwd=repo, env=env, check=True)
    rec2 = json.loads((state / "impossible-os" / "lanes" / "lane-1.json").read_text())
    assert rec2["leased_paths"] == []

    # Disarmed: the heartbeat exits and leaves ownership alone; only lane.sh stop clears it, after it
    # has confirmed the writer is gone (a tick between disarm and that check must not clear it first).
    (sdir / "armed").unlink()
    run(["bash", str(repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "lane-1", "--once"], cwd=repo, env=env, check=True)
    assert (state / "impossible-os" / "lanes" / "lane-1.json").exists()


def test_lane_sh_resolves_unified_orchestrator_model_without_effort(tmp_path, monkeypatch):
    state = tmp_path / "state"
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    repo = tmp_path / "OS"
    (repo / "scripts" / "overnight").mkdir(parents=True)
    (repo / ".conclave").mkdir()
    (repo / ".agents").mkdir()
    shutil.copy(REPO / ".agents" / "hooks.json", repo / ".agents" / "hooks.json")
    shutil.copy(REPO / ".agents" / "skills.json", repo / ".agents" / "skills.json")
    (repo / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True)
    (repo / "docs" / "infrastructure" / "lane-prompts" / "orchestrator.md").write_text("# orch\n")
    (repo / "docs" / "infrastructure" / "lane-prompts" / "worker.md").write_text("# worker\n")
    (repo / ".conclave" / "lanes.toml").write_text(FOUR_LANE_MAP)
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")

    bindir = tmp_path / "bin"
    bindir.mkdir()
    log = tmp_path / "calls.log"
    tmux_stub = bindir / "tmux"
    tmux_stub.write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{log}\"\n"
        f"case \" $* \" in *-heartbeat*\" -P \"*) echo \"{fake_writer_sh()}\"; exit 0;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) exit 1;;\n"
        f"  list-sessions) exit 1;;\n"
        f"  list-panes) echo {fake_writer_sh()};;\n"
        f"esac\n"
        f"exit 0\n"
    )
    tmux_stub.chmod(0o755)
    agy_stub = bindir / "agy"
    agy_stub.write_text("#!/bin/sh\nexit 0\n")
    agy_stub.chmod(0o755)

    settings_file = tmp_path / "settings.json"
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "AGY_SETTINGS_PATH": str(settings_file)}

    # 1. Settings with unified orchestrator.planner=Neon (even if standalone model differs) selects gemini-pro-orchestrator-neon.
    settings_file.write_text(json.dumps({
        "model": "Gemini 4 Hydrogen (High)",
        "orchestrator": {"planner": "Gemini 4 Neon (High)", "executor": "Gemini 4 Hydrogen (High)"},
    }))
    r1 = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=repo, env=env, check=True)
    assert "agy/gemini-pro-orchestrator-neon" in r1.stdout
    calls1 = log.read_text()
    assert "--model=gemini-pro-orchestrator-neon" in calls1 and "--effort" not in calls1

    # 2. Settings with Carbon orchestrator planner resolves gemini-pro-orchestrator.
    log.write_text("")
    settings_file.write_text(json.dumps({
        "model": "Orchestrator (Carbon)",
        "orchestrator": {"planner": "Gemini 4 Carbon (High)", "executor": "Gemini 4 Hydrogen (High)"},
    }))
    r2 = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=True)
    assert "agy/gemini-pro-orchestrator)" in r2.stdout
    calls2 = log.read_text()
    assert "--model=gemini-pro-orchestrator" in calls2 and "--effort" not in calls2

    # 3. Missing settings file falls back cleanly to lanes.toml (gemini-pro-orchestrator-neon).
    log.write_text("")
    settings_file.unlink()
    r3 = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-2"], cwd=repo, env=env, check=True)
    assert "agy/gemini-pro-orchestrator-neon" in r3.stdout
    calls3 = log.read_text()
    assert "--model=gemini-pro-orchestrator-neon" in calls3 and "--effort" not in calls3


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


def test_lane_sh_unrelated_repo_and_heartbeat_failure_rollback(tmp_path, monkeypatch):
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
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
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
    bindir = tmp_path / "bin"
    bindir.mkdir()
    (bindir / "agy").write_text("#!/bin/sh\nexit 0\n")
    (bindir / "agy").chmod(0o755)
    tmux_fail_hb = bindir / "tmux"
    tmux_fail_hb.write_text(
        f"#!/usr/bin/env bash\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) exit 1;;\n"
        f"  list-sessions) exit 1;;\n"
        f"  list-panes) echo {fake_writer_sh()};;\n"
        f"  new-session) if [[ \"$*\" == *\"-heartbeat\"* ]]; then exit 1; fi; exit 0;;\n"
        f"esac\nexit 0\n"
    )
    tmux_fail_hb.chmod(0o755)
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"}

    r_unrel = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=False)
    assert r_unrel.returncode == 1 and "unrelated git repository" in r_unrel.stderr

    # If heartbeat new-session fails when starting orchestrator, armed marker is rolled back.
    r_hb_fail = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=repo, env=env, check=False)
    assert r_hb_fail.returncode == 1 and "could not start heartbeat" in r_hb_fail.stderr
    assert not (tmp_path / "state" / "impossible-os" / "lanes" / "sessions" / "main" / "armed").exists()

    # Heartbeat failure while an operator's session holds the lane's base name: the launch makes its
    # own recorded session, and rollback kills only that one, never a window or the operator's session.
    tmux_log = tmp_path / "tmux-rollback.log"
    tmux_fail_hb.write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{tmux_log}\"\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; [[ \"$*\" == *-heartbeat* ]] && exit 1; exit 0;;\n"
        f"  show-environment) [[ \"$*\" == *IMPOSSIBLE_OS_PRIMARY_ROOT* ]] && echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={repo}\" && exit 0; exit 1;;\n"
        f"  list-sessions) exit 1;;\n"
        f"  new-window) echo \"%7 {fake_writer_sh()}\";;\n"
        f"  new-session) [[ \"$*\" == *-heartbeat* ]] && exit 1; exit 0;;\n"
        f"esac\nexit 0\n"
    )
    r_keep = run(["bash", str(repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=repo,
                 env={**env, "LANE_STOP_WAIT_SECS": "2"}, check=False)
    assert r_keep.returncode == 1 and "could not start heartbeat" in r_keep.stderr, r_keep.stderr
    calls = tmux_log.read_text()
    assert "new-window" not in calls and "kill-pane" not in calls and "kill-window" not in calls, calls
    killed = [ln.split()[-1] for ln in calls.splitlines() if ln.startswith("kill-session")]
    assert killed and all(k.startswith("=impossible-os-orchestrator-2") for k in killed), killed
    rolled_back = int((tmp_path / "fake-writers" / "current").read_text())
    assert not (tmp_path / "state" / "impossible-os" / "lanes" / "sessions" / "main" / "writer").exists()
    for _ in range(50):
        if not Path(f"/proc/{rolled_back}").exists() or Path(f"/proc/{rolled_back}/stat").read_text().rsplit(") ", 1)[1][0] == "Z":
            break
        time.sleep(0.1)
    else:
        raise AssertionError(f"rolled-back writer {rolled_back} still running")

    # A fresh session's writer is the pane new-session -P reported, even when a session-wide listing
    # would put an operator's pane first.
    operator_pid = fake_writer_pid()
    tmux_fail_hb.write_text(
        f"#!/usr/bin/env bash\n"
        f"case \" $* \" in *\" new-session \"*\" -P \"*) echo \"%9 {fake_writer_sh()}\"; exit 0;; esac\n"
        f"case \"$1\" in\n"
        f"  has-session|list-sessions) exit 1;;\n"
        f"  list-panes) echo \"%1 {operator_pid}\";;\n"
        f"esac\nexit 0\n"
    )
    run(["bash", str(repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=repo, env=env, check=True)
    main_sdir = tmp_path / "state" / "impossible-os" / "lanes" / "sessions" / "main"
    writer_pid = int((main_sdir / "writer").read_text().split()[0])
    assert writer_pid != operator_pid and (main_sdir / "pane-id").read_text().strip() == "%9"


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
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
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
    (bindir / "tmux").write_text("#!/bin/sh\nexit 1\n")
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

    # 3. _infer_leased_paths catches todo/imports.json in section text BEFORE skipping todo/* cross-refs.
    (primary / "todo" / "02-kernel-core" / "TODO-99-imp.md").write_text(
        "## 1. Needs import\n- [ ] sync `todo/imports.json` and `src/kernel/k.c`\n"
    )
    r_imp = bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-99-imp.md",
                    "--section", "1", check=False)
    assert r_imp.returncode == 2 and "todo/imports.json" in r_imp.stderr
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
    assert run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "message", "operator", "--to", "all", "--kind", "steer", "--summary", "spoof"],
        cwd=wt1, env=env_w1, check=False,
    ).returncode == 2


def test_all_five_lanes_keyboard_mouse_tmux_options_and_send_steering(tmp_path, monkeypatch):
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
    for rel in ("scripts/lane.sh", "scripts/lanes.py", "scripts/lane_bus.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
        shutil.copy(REPO / rel, repo / rel)
        (repo / rel).chmod(0o755)
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "add", "-A")
    git(repo, "commit", "-qm", "seed")

    bindir = tmp_path / "bin"
    bindir.mkdir()
    log = tmp_path / "tmux.log"
    tmux_stub = bindir / "tmux"
    tmux_stub.write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{log}\"\n"
        f"case \" $* \" in *-heartbeat*\" -P \"*) echo \"{fake_writer_sh()}\"; exit 0;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) if [[ \"$*\" == *\"impossible-os-run\"* ]]; then exit 1; fi; exit \"${{SESS_RC:-1}}\";;\n"
        f"  list-sessions) exit 1;;\n"
        f"  show-environment) if [[ \"$*\" == *\"IMPOSSIBLE_OS_WRITER_PANE\"* ]]; then echo \"IMPOSSIBLE_OS_WRITER_PANE=%42\"; else echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={repo}\"; fi;;\n"
        f"  list-panes) if [[ \"$*\" == *\"#{{pane_pid}}\"* ]]; then echo \"%42 {fake_writer_sh()}\"; else echo \"%42\"; fi;;\n"
        f"esac\nexit 0\n"
    )
    tmux_stub.chmod(0o755)
    agy_stub = bindir / "agy"
    agy_stub.write_text("#!/bin/sh\nexit 0\n")
    agy_stub.chmod(0o755)
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"}

    # Start lane-1 and confirm tmux mouse + keyboard options are enabled.
    run(["bash", str(repo / "scripts" / "lane.sh"), "start", "lane-1"], cwd=repo, env=env, check=True)
    calls = log.read_text()
    lane1_sess = (state / "impossible-os" / "lanes" / "sessions" / "lane-1" / "tmux-session").read_text().strip()
    assert lane1_sess.startswith("impossible-os-lane-1-"), lane1_sess
    for opt in ("mouse on", "focus-events on", "extended-keys on", "set-clipboard on", "history-limit 50000"):
        assert f"set-option -t ={lane1_sess}: {opt}" in calls, calls

    # Broadcast direct steering instruction via lane.sh send all and verify send-keys payload targets pinned pane; worker self-send refused.
    # Every lane gets a running writer registered in pane %42, as `start all` would leave them.
    for other in ("main", "lane-2", "lane-3"):
        sdir_o = state / "impossible-os" / "lanes" / "sessions" / other
        record_fake_writer(sdir_o)
        (sdir_o / "pane-id").write_text("%42\n")
        (sdir_o / "tmux-session").write_text(("impossible-os-orchestrator" if other == "main" else f"impossible-os-{other}") + "\n")
    log.write_text("")
    r_send_all = run(["bash", str(repo / "scripts" / "lane.sh"), "send", "all", "check SDK first"],
                     cwd=repo, env={**env, "SESS_RC": "0"}, check=True)
    send_calls = log.read_text()
    assert "send-keys -t %42 -l -- check SDK first" in send_calls
    assert "send-keys -t %42 Enter" in send_calls
    assert "sent to main (impossible-os-orchestrator:%42)" in r_send_all.stdout
    assert "sent to lane-3 (impossible-os-lane-3:%42)" in r_send_all.stdout
    assert run(["bash", str(repo / "scripts" / "lane.sh"), "send", "lane-1", "hi"],
               cwd=repo, env={**env, "IMPOSSIBLE_OS_LANE_ROLE": "worker"}, check=False).returncode == 1

    # Heartbeat writes health.json and main tick triggers reap-stale cleanly.
    sdir = state / "impossible-os" / "lanes" / "sessions" / "main"
    sdir.mkdir(parents=True, exist_ok=True)
    (sdir / "armed").write_text("now\n")
    record_fake_writer(sdir)
    shutil.copy(REPO / "scripts" / "overnight" / "lane-heartbeat.sh", repo / "scripts" / "overnight" / "lane-heartbeat.sh")
    run(["bash", str(repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"],
        cwd=repo, env={**env, "SESS_RC": "0"}, check=True)
    health = json.loads((sdir / "health.json").read_text())
    assert health["lane"] == "main" and health["alive"] is True


def test_codex_review_hardening_caller_receipts_recovery_spool_midslice_and_real_tmux(four_repo, tmp_path):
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
    sdir_w1 = four_repo["state"] / "impossible-os" / "lanes" / "sessions" / "lane-1"
    sdir_w1.mkdir(parents=True, exist_ok=True)
    (sdir_w1 / "armed").write_text("armed\n")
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
    good_rec = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 1, main_head, head_sha,
                                    prefix="ok")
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
    for rel in ("scripts/lane.sh", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
        (clone2 / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, clone2 / rel)
        (clone2 / rel).chmod(0o755)
    main_sdir = four_repo["state"] / "impossible-os" / "lanes" / "sessions" / "main"
    main_sdir.mkdir(parents=True, exist_ok=True)
    (main_sdir / "armed").write_text("active\n")
    r_clone2_stop = run(["bash", str(clone2 / "scripts" / "lane.sh"), "stop", "orchestrator"], cwd=clone2, check=False)
    r_clone2_send = run(["bash", str(clone2 / "scripts" / "lane.sh"), "send", "orchestrator", "hi"], cwd=clone2, check=False)
    assert r_clone2_stop.returncode != 0 and "belong to" in r_clone2_stop.stderr and (main_sdir / "armed").exists()
    assert r_clone2_send.returncode != 0 and "belong to" in r_clone2_send.stderr
    (main_sdir / "armed").unlink()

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
    # Stale plan.head, dirty worktree_sha256, and mismatched index_tree must all be refused.
    stale_plan = write_astra_receipts(wt1, "todo/02-kernel-core/TODO-01-sched.md", 2, main_head, c2, prefix="staleplan")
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

    # Cross-XDG-state-home stop from clone2 must refuse when tmux session reports primary's IMPOSSIBLE_OS_PRIMARY_ROOT.
    xdg2 = tmp_path / "other-xdg"
    cross_bin = tmp_path / "cross-bin"
    cross_bin.mkdir()
    cross_tmux = cross_bin / "tmux"
    cross_tmux.write_text(
        f"#!/usr/bin/env bash\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; grep -qxF -- \"$3\" \"$0.killed\" 2>/dev/null && exit 1; exit 0;;\n"
        f"  kill-session) echo \"$3\" >> \"$0.killed\";;\n"
        f"  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}\";;\n"
        f"esac\nexit 0\n"
    )
    cross_tmux.chmod(0o755)
    r_cross_stop = run(["bash", str(clone2 / "scripts" / "lane.sh"), "stop", "orchestrator"],
                       cwd=clone2, env={**os.environ, "XDG_STATE_HOME": str(xdg2), "PATH": f"{cross_bin}:{os.environ['PATH']}"}, check=False)
    assert r_cross_stop.returncode != 0 and "belongs to" in r_cross_stop.stderr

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

    # 8. lane-heartbeat pins exact pane ID, aborts if pane vanished, and rechecks attachment right before nudge.
    hb_state = tmp_path / "hb-state"
    hb_sdir = hb_state / "impossible-os" / "lanes" / "sessions" / "main"
    hb_sdir.mkdir(parents=True, exist_ok=True)
    (hb_sdir / "armed").write_text("now\n")
    record_fake_writer(hb_sdir)
    (hb_sdir / "pane-id").write_text("%42\n")
    (hb_sdir / "tmux-session").write_text("impossible-os-orchestrator\n")
    hb_log = tmp_path / "hb-tmux.log"
    hb_bin = tmp_path / "hb-bin"
    hb_bin.mkdir()
    hb_attach_cnt = tmp_path / "hb-attach-count"
    hb_attach_cnt.write_text("0")
    hb_tmux = hb_bin / "tmux"
    hb_repo = tmp_path / "hb-repo"
    shutil.copytree(primary, hb_repo, symlinks=True)
    (hb_repo / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh", "scripts/overnight/lane-heartbeat.sh",
                "scripts/lane.sh"):
        shutil.copy(REPO / rel, hb_repo / rel)
        (hb_repo / rel).chmod(0o755)
    hb_tmux.write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{hb_log}\"\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; grep -qxF -- \"$3\" \"$0.killed\" 2>/dev/null && exit 1; exit 0;;\n"
        f"  kill-session) echo \"$3\" >> \"$0.killed\";;\n"
        f"  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={hb_repo}\";;\n"
        f"  list-panes) if [[ \"$*\" == *\"#{{pane_pid}}\"* ]]; then echo \"%42 {fake_writer_sh()}\"; else echo \"%42\"; fi;;\n"
        f"  list-clients) c=$(cat \"{hb_attach_cnt}\"); c=$((c + 1)); echo \"$c\" > \"{hb_attach_cnt}\"; "
        f"if [ \"$c\" -ge 3 ]; then echo 0; fi;;\n"
        f"esac\nexit 0\n"
    )
    hb_tmux.chmod(0o755)
    hb_env = {**os.environ, "PATH": f"{hb_bin}:{os.environ['PATH']}", "XDG_STATE_HOME": str(hb_state), "LANE_IDLE_SECS": "0"}
    run([sys.executable, str(hb_repo / "scripts" / "lane_bus.py"), "--repo-root", str(hb_repo),
         "message", "main", "--to", "main", "--kind", "note", "--summary", "pending ping"], cwd=hb_repo, env=hb_env, check=True)
    run(["bash", str(hb_repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"],
        cwd=hb_repo, env=hb_env, check=True)
    # 3rd list-clients call (immediately before nudge) returned attached=0 -> nudge aborted!
    assert "send-keys" not in hb_log.read_text() and int(hb_attach_cnt.read_text().strip()) >= 3

    # Also test disappeared pane (%42 -> %99 while unattached) aborts idle nudge cleanly without falling back to session target.
    hb_log.write_text("")
    hb_pane_cnt = tmp_path / "hb-pane-count"
    hb_pane_cnt.write_text("0")
    hb_tmux.write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{hb_log}\"\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; grep -qxF -- \"$3\" \"$0.killed\" 2>/dev/null && exit 1; exit 0;;\n"
        f"  kill-session) echo \"$3\" >> \"$0.killed\";;\n"
        f"  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={hb_repo}\";;\n"
        f"  list-panes) p=$(cat \"{hb_pane_cnt}\"); p=$((p + 1)); echo \"$p\" > \"{hb_pane_cnt}\"; "
        f"if [ \"$p\" -eq 1 ]; then echo \"%42 {fake_writer_sh()}\"; else echo \"%99 {fake_writer_sh()}\"; fi;;\n"
        f"  list-clients) exit 0;;\n"
        f"esac\nexit 0\n"
    )
    run(["bash", str(hb_repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"],
        cwd=hb_repo, env=hb_env, check=True)
    assert "send-keys" not in hb_log.read_text() and "writer pane %42 is not in session" in (hb_sdir / "heartbeat.log").read_text()

    # Empty initial list-panes capture also never nudges session-wide target, and unowned session fails closed.
    hb_log.write_text("")
    hb_tmux.write_text(
        f"#!/usr/bin/env bash\necho \"$*\" >> \"{hb_log}\"\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\ncase \"$1\" in\n  has-session) exit 0;;\n  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={hb_repo}\";;\nesac\nexit 0\n"
    )
    hb_tmux.chmod(0o755)
    run(["bash", str(hb_repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"],
        cwd=hb_repo, env=hb_env, check=True)
    assert "send-keys" not in hb_log.read_text()
    hb_tmux.write_text("#!/usr/bin/env bash\n[ \"$1\" = has-session ] && exit 0\nexit 0\n")
    hb_tmux.chmod(0o755)
    assert run(["bash", str(hb_repo / "scripts" / "overnight" / "lane-heartbeat.sh"), "main", "--once"],
               cwd=hb_repo, env=hb_env, check=False).returncode != 0
    assert "session ownership check failed" in (hb_sdir / "heartbeat.log").read_text()
    (hb_sdir / "armed").unlink()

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
    for rel in ("scripts/lane.sh", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh", "scripts/overnight/lane-heartbeat.sh"):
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
        env_apo = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "XDG_STATE_HOME": str(tmp_path / "apo-state")}
        try:
            run(["bash", str(apo_repo / "scripts" / "lane.sh"), "start", "orchestrator"], cwd=apo_repo, env=env_apo, check=True)
            apo_sess = (tmp_path / "apo-state" / "impossible-os" / "lanes" / "sessions" / "main" / "tmux-session").read_text().strip()
            pane_props = run([real_tmux, "-L", sock, "list-panes", "-t", f"={apo_sess}",
                              "-F", "#{history_limit} #{pane_id}"], check=True).stdout.strip()
            assert pane_props.startswith("50000 %"), pane_props
            mouse_opt = run([real_tmux, "-L", sock, "show-options", "-v", "-t", f"={apo_sess}:", "mouse"],
                            check=True).stdout.strip()
            assert mouse_opt == "on", mouse_opt
            srv_opts = run([real_tmux, "-L", sock, "show-options", "-s"], check=True).stdout
            assert "focus-events on" in srv_opts and "extended-keys on" in srv_opts and "set-clipboard on" in srv_opts
            apo_hb = (tmp_path / "apo-state" / "impossible-os" / "lanes" / "sessions" / "main" / "heartbeat-session").read_text().strip()
            assert run([real_tmux, "-L", sock, "has-session", "-t", f"={apo_hb}"], check=False).returncode == 0
        finally:
            run([real_tmux, "-L", sock, "kill-server"], check=False)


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
    for rel in ("scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py"):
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
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh", "scripts/overnight/lane-heartbeat.sh"):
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
    env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}", "XDG_STATE_HOME": str(tmp_path / "pin-state"), "LANE_IDLE_SECS": "0"}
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
        # The writer's pane is the one registered with its PID (lane-writer.sh), not a session variable.
        writer_pane = (tmp_path / "pin-state" / "impossible-os" / "lanes" / "sessions" / "main" / "pane-id").read_text().strip()
        assert writer_pane.startswith("%")

        # Kill background heartbeat session so our manual --once tick controls timing without races, and open extra window/pane.
        w_sess = (tmp_path / "pin-state" / "impossible-os" / "lanes" / "sessions" / "main" / "tmux-session").read_text().strip()
        h_sess = (tmp_path / "pin-state" / "impossible-os" / "lanes" / "sessions" / "main" / "heartbeat-session").read_text().strip()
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


def test_switching_between_claude_campaign_and_four_gemini_lanes(four_repo, tmp_path):
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    hooks = four_repo["hooks"]
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)

    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in (
        "scripts/run.sh", "scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py",
        "scripts/review_pin.py", "scripts/agy-hook-bridge.py", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh",
        "scripts/overnight/heartbeat.sh", "scripts/overnight/lane-heartbeat.sh",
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
    for tool in ("claude", "agy", "clang-19", "nasm", "ld.lld-19", "systemctl"):
        p = bindir / tool
        p.write_text("#!/bin/sh\nexit 0\n")
        p.chmod(0o755)
    live_sess_file = tmp_path / "live-sessions.txt"
    live_sess_file.write_text("")
    tmux_sw = bindir / "tmux"
    tmux_sw.write_text(
        f"#!/usr/bin/env bash\n"
        f"case \"$1\" in\n"
        f"  list-sessions) cat {str(live_sess_file)!r};;\n"
        f"  new-window) echo \"%42 {fake_writer_sh()}\";;\n"
        f"  has-session) shift; [ \"$1\" = -t ] && t=\"${{2#=}}\" || t=\"\"; t=\"${{t%:}}\"; grep -qx \"$t\" {str(live_sess_file)!r}; exit $?;;\n"
        f"  list-panes) if [[ \"$*\" == *\"#{{pane_pid}}\"* ]]; then echo \"%42 {fake_writer_sh()}\"; else echo \"%42\"; fi;;\n"
        f"  show-environment) if [[ \"$*\" == *\"IMPOSSIBLE_OS_WRITER_PANE\"* ]]; then echo \"IMPOSSIBLE_OS_WRITER_PANE=%42\"; else echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}\"; fi;;\n"
        f"  kill-session) shift; [ \"$1\" = -t ] && t=\"${{2#=}}\" || t=\"\"; "
        f"grep -vx \"$t\" {str(live_sess_file)!r} > {str(live_sess_file)!r}.tmp || true; "
        f"mv {str(live_sess_file)!r}.tmp {str(live_sess_file)!r};;\n"
        f"  *)\n"
        f"    if [[ \"$*\" == *\"new-session\"* ]]; then\n"
        f"      s=\"\"; next_s=0; for arg in \"$@\"; do [ \"$next_s\" -eq 1 ] && {{ s=\"$arg\"; break; }}; [ \"$arg\" = -s ] && next_s=1; done\n"
        f"      [ -n \"$s\" ] && echo \"$s\" >> {str(live_sess_file)!r}\n"
        f"      [[ \" $* \" == *\" -P \"* ]] && echo \"%42 {fake_writer_sh()}\"\n"
        f"    fi;;\n"
        f"esac\nexit 0\n"
    )
    tmux_sw.chmod(0o755)
    env = {
        **os.environ,
        "PATH": f"{bindir}:{os.environ['PATH']}",
        "RUN_NO_AUTOSTART": "1",
        "RUN_MAIN_LOCK": str(tmp_path / "main.lock"),
    }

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
    live_sess_file.write_text("")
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
    live_sess_file.write_text("")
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
        "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh", "scripts/overnight/heartbeat.sh", "scripts/overnight/lane-heartbeat.sh",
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
        "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh", "scripts/overnight/heartbeat.sh", "scripts/overnight/lane-heartbeat.sh",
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


def test_wave2_review_regressions(four_repo, monkeypatch):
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

    def _advancing_verify(repo_root, lane_map, handoff, main_sha, *, adapted):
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

    # 5. Writer liveness is the recorded PID with its start time, never a pane listing (lane-writer.sh).
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/overnight/lane-heartbeat.sh", "scripts/overnight/run-common.sh",
                "scripts/overnight/lane-writer.sh", "scripts/lane.sh"):
        shutil.copy2(REPO / rel, primary / rel)
    (wt1 / ".agents").mkdir(exist_ok=True)
    shutil.copy2(REPO / ".agents" / "hooks.json", wt1 / ".agents" / "hooks.json")
    shutil.copy2(REPO / ".agents" / "skills.json", wt1 / ".agents" / "skills.json")
    (wt1 / "scripts").mkdir(exist_ok=True)
    shutil.copy2(REPO / "scripts" / "agy-hook-bridge.py", wt1 / "scripts" / "agy-hook-bridge.py")
    sdir = four_repo["state"] / "impossible-os" / "lanes" / "sessions" / "lane-1"
    sdir.mkdir(parents=True, exist_ok=True)
    (sdir / "armed").write_text("1\n")
    fake_bin = four_repo["primary"].parent / "fake-hb-bin"
    fake_bin.mkdir(exist_ok=True)
    launches = four_repo["primary"].parent / "fake-hb-launches.log"
    # The fake tmux reports panes that never match the writer: liveness must not read them. A launch's
    # new-session -P starts a real writer process (slowly, to widen any race) and logs each launch.
    fake_tmux = fake_bin / "tmux"
    fake_tmux.write_text(
        f"#!/usr/bin/env bash\n"
        f"case \" $* \" in *-heartbeat*) ;; *\" new-session \"*\" -P \"*) sleep 1; w={fake_writer_sh()}; "
        f"echo \"launched $w\" >> \"{launches}\"; echo \"%3 $w\"; exit 0;; esac\ncase \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; grep -qxF -- \"$3\" \"$0.killed\" 2>/dev/null && exit 1; exit 0;;\n"
        f"  kill-session) echo \"$3\" >> \"$0.killed\";;\n"
        f"  show-environment)\n"
        f"    if [[ \"$*\" == *IMPOSSIBLE_OS_PRIMARY_ROOT* ]]; then echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}\"; exit 0; fi\n"
        f"    exit 1;;\n"
        f"  list-panes) echo \"%2 99999 1\"; exit 0;;\n"
        f"esac\nexit 0\n"
    )
    fake_tmux.chmod(0o755)
    hb_env = {**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}", "XDG_STATE_HOME": str(four_repo["state"])}

    def heartbeat_tick(extra_env: dict | None = None):
        return subprocess.Popen(
            ["bash", str(primary / "scripts" / "overnight" / "lane-heartbeat.sh"), "lane-1", "--once"],
            cwd=primary, env={**hb_env, **(extra_env or {})}, start_new_session=True,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

    def finish(procs):
        for proc in procs:
            try:
                proc.wait(timeout=120)
            finally:
                _kill_group(proc.pid)

    def launch_count() -> int:
        return len(launches.read_text().splitlines()) if launches.exists() else 0

    # Two concurrent recovery ticks for a dead writer start exactly one replacement.
    dead = subprocess.Popen(["bash", "-c", _OWNED_LOOP, str(os.getpid())], start_new_session=True)
    dead_start = Path(f"/proc/{dead.pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]
    _kill_group(dead.pid)
    dead.wait(timeout=10)
    (sdir / "writer").write_text(f"{dead.pid} {dead_start}\n")
    finish([heartbeat_tick(), heartbeat_tick()])
    assert launch_count() == 1, (launches.read_text(), (sdir / "heartbeat.log").read_text())
    new_pid = int((sdir / "writer").read_text().split()[0])
    assert f"launched {new_pid}" in launches.read_text() and (sdir / "pane-id").read_text().strip() == "%3"

    # A live writer is left alone however the panes look, by the tick and by a direct _restart.
    (sdir / "heartbeat-state").unlink(missing_ok=True)
    finish([heartbeat_tick()])
    r_live = run(["bash", str(primary / "scripts" / "lane.sh"), "_restart", "lane-1"], cwd=primary, env=hb_env, check=False)
    assert r_live.returncode == 0 and launch_count() == 1

    # A reused PID (same PID, different start time) is a dead writer and is replaced.
    (sdir / "writer").write_text(f"{new_pid} {int(Path(f'/proc/{new_pid}/stat').read_text().rsplit(') ', 1)[1].split()[19]) + 7}\n")
    (sdir / "heartbeat-state").unlink(missing_ok=True)
    finish([heartbeat_tick()])
    assert launch_count() == 2

    # A failed /proc read counts as alive: neither the tick nor _restart starts a second writer.
    fake_proc = four_repo["primary"].parent / "fake-proc"
    (fake_proc / "self").mkdir(parents=True, exist_ok=True)
    cur_pid = (sdir / "writer").read_text().split()[0]
    (fake_proc / cur_pid / "stat").mkdir(parents=True, exist_ok=True)
    (sdir / "heartbeat-state").unlink(missing_ok=True)
    finish([heartbeat_tick({"LANE_WRITER_PROC": str(fake_proc)})])
    r_unc = run(["bash", str(primary / "scripts" / "lane.sh"), "_restart", "lane-1"], cwd=primary,
                env={**hb_env, "LANE_WRITER_PROC": str(fake_proc)}, check=False)
    assert r_unc.returncode == 0 and "uncertain" in r_unc.stderr and launch_count() == 2

    # 6. Stop clears ownership only after the writer is confirmed gone.
    run([sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "beat", "lane-1", "--pid", cur_pid, "--task", "stop-test"], cwd=primary, env=hb_env, check=True)
    lane_rec = four_repo["state"] / "impossible-os" / "lanes" / "lane-1.json"
    assert lane_rec.exists()
    (sdir / "armed").write_text("1\n")
    r_stop_unc = run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=primary,
                     env={**hb_env, "LANE_WRITER_PROC": str(fake_proc), "LANE_STOP_WAIT_SECS": "1"}, check=False)
    assert r_stop_unc.returncode == 1 and "keeping its lane ownership" in r_stop_unc.stderr, r_stop_unc.stderr
    assert lane_rec.exists() and (sdir / "writer").exists() and Path(f"/proc/{cur_pid}").exists()
    r_stop = run(["bash", str(primary / "scripts" / "lane.sh"), "stop", "lane-1"], cwd=primary,
                 env={**hb_env, "LANE_STOP_WAIT_SECS": "5"}, check=False)
    assert r_stop.returncode == 0 and "stopped lane-1" in r_stop.stdout, r_stop.stderr
    assert not (sdir / "writer").exists() and not lane_rec.exists()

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
    assert rc == 2 and entries[0] == 2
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


def test_input_reaches_only_a_running_writers_registered_pane(four_repo):
    """Four-lane workflow: send and attach route by the writer record and its registered pane. A stopped
    lane is skipped, an uncertain one stops the broadcast before anything is sent, and an operator's
    pane in a surviving session is never a route (no session or sole-pane fallback)."""
    primary = four_repo["primary"]
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/lane.sh", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh"):
        shutil.copy2(REPO / rel, primary / rel)
    sessions = four_repo["state"] / "impossible-os" / "lanes" / "sessions"
    record_fake_writer(sessions / "lane-1")
    (sessions / "lane-1" / "pane-id").write_text("%11\n")
    (sessions / "lane-1" / "tmux-session").write_text("impossible-os-lane-1\n")
    (sessions / "main").mkdir(parents=True, exist_ok=True)            # main was stopped: no writer record
    log = four_repo["tmp"] / "route-tmux.log"
    fake_bin = four_repo["tmp"] / "route-bin"
    fake_bin.mkdir()
    (fake_bin / "tmux").write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{log}\"\n"
        f"case \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; grep -qxF -- \"$3\" \"$0.killed\" 2>/dev/null && exit 1; exit 0;;\n"
        f"  kill-session) echo \"$3\" >> \"$0.killed\";;\n"
        f"  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}\";;\n"
        f"  list-panes) [[ \"$*\" == *lane-1* ]] && echo %11; echo %99;;\n"
        f"esac\nexit 0\n"
    )
    (fake_bin / "tmux").chmod(0o755)
    env = {**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}"}
    lane_sh = ["bash", str(primary / "scripts" / "lane.sh")]

    r_all = run([*lane_sh, "send", "all", "hello"], cwd=primary, env=env, check=False)
    assert r_all.returncode == 0 and "skipped main: no running writer" in r_all.stdout, (r_all.stdout, r_all.stderr)
    sends = [ln for ln in log.read_text().splitlines() if ln.startswith("send-keys")]
    assert sends and all(" -t %11 " in f" {ln} " for ln in sends), sends

    r_attach = run([*lane_sh, "attach", "orchestrator"], cwd=primary, env=env, check=False)
    assert r_attach.returncode == 1 and "no running writer" in r_attach.stderr, r_attach.stderr

    # Uncertain lane-2: the broadcast refuses before it sends anything.
    log.write_text("")
    (sessions / "lane-2").mkdir(parents=True, exist_ok=True)
    (sessions / "lane-2" / "writer").write_text("garbage\n")
    r_unc = run([*lane_sh, "send", "all", "again"], cwd=primary, env=env, check=False)
    assert r_unc.returncode == 1 and "nothing sent" in r_unc.stderr, r_unc.stderr
    assert "send-keys" not in log.read_text()
    (sessions / "lane-2" / "writer").unlink()

    # attach targets the verified writer pane itself, so nothing can switch windows in between.
    log.write_text("")
    run([*lane_sh, "attach", "lane-1"], cwd=primary, env=env, check=True)
    assert any(ln.startswith("attach -t %11") for ln in log.read_text().splitlines()), log.read_text()

    # The caller is judged where it stands: the primary script run from a worker checkout is refused.
    worker_env = {k: v for k, v in env.items() if not k.startswith(("IMPOSSIBLE_OS_LANE", "OVERNIGHT_"))}
    for verb in (["send", "lane-1", "x"], ["stop", "lane-1"]):
        r_w = run([*lane_sh, *verb], cwd=four_repo["lane-1"], env=worker_env, check=False)
        assert r_w.returncode == 1 and "worker" in r_w.stderr, (verb, r_w.stderr)

    # A broadcast holds every lane lock from resolving its recipients until it has delivered.
    marker = four_repo["tmp"] / "sending"
    (fake_bin / "tmux").write_text(
        (fake_bin / "tmux").read_text().replace(
            'case "$1" in\n', f'case "$1" in\n  send-keys) [ -e "{marker}" ] || {{ touch "{marker}"; sleep 3; }};;\n', 1)
    )
    bcast = subprocess.Popen([*lane_sh, "send", "all", "held"], cwd=primary, env=env, start_new_session=True,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(100):
            if marker.exists():
                break
            time.sleep(0.05)
        locks = four_repo["state"] / "impossible-os" / "lanes" / "locks"
        for lname in ("main", "lane-1", "lane-2", "lane-3"):
            assert run(["flock", "-n", str(locks / f"{lname}.lock"), "true"], check=False).returncode != 0, lname
        assert bcast.wait(timeout=60) == 0, bcast.communicate()
    finally:
        if bcast.poll() is None:
            os.killpg(bcast.pid, signal.SIGKILL)
            bcast.wait(timeout=10)

    # The idle nudge never sends when the client listing fails.
    log.write_text("")
    (fake_bin / "tmux").write_text((fake_bin / "tmux").read_text().replace('case "$1" in\n', 'case "$1" in\n  list-clients) exit 1;;\n', 1))
    r_n = run([*lane_sh, "_nudge", "lane-1", "nudge me"], cwd=primary, env=env, check=False)
    assert r_n.returncode != 0 and "could not tell" in r_n.stderr and "send-keys" not in log.read_text(), r_n.stderr

    # No registered pane: refused even when the session holds a single pane.
    (sessions / "lane-1" / "pane-id").unlink()
    r_nopin = run([*lane_sh, "send", "lane-1", "hi"], cwd=primary, env=env, check=False)
    assert r_nopin.returncode == 1 and "no registered pane" in r_nopin.stderr, r_nopin.stderr



def test_stop_kills_only_recorded_sessions_and_restart_supervises_again(four_repo):
    """Four-lane workflow: each launch records its heartbeat session and PID. stop kills only that
    recorded session (by name) and confirms the PID gone; the next start records a new heartbeat."""
    primary = four_repo["primary"]
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/lane.sh", "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh",
                "scripts/overnight/lane-heartbeat.sh"):
        shutil.copy2(REPO / rel, primary / rel)
    (primary / ".agents").mkdir(exist_ok=True)
    for name in ("hooks.json", "skills.json"):
        shutil.copy2(REPO / ".agents" / name, primary / ".agents" / name)
    shutil.copy2(REPO / "scripts" / "agy-hook-bridge.py", primary / "scripts" / "agy-hook-bridge.py")
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (primary / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    sdir = four_repo["state"] / "impossible-os" / "lanes" / "sessions" / "main"
    log = four_repo["tmp"] / "hb-tmux.log"
    fake_bin = four_repo["tmp"] / "hb-bin"
    fake_bin.mkdir()
    (fake_bin / "agy").write_text("#!/bin/sh\nexit 0\n")
    (fake_bin / "agy").chmod(0o755)
    (fake_bin / "tmux").write_text(
        f"#!/usr/bin/env bash\n"
        f"echo \"$*\" >> \"{log}\"\n"
        f"case \" $* \" in *\" -P \"*) echo \"%42 {fake_writer_sh()}\"; exit 0;; esac\n"
        f"case \"$1\" in\n"
        f"  has-session) [[ \"$*\" == *=impossible-os-run* || \"$*\" == *=impossible-os-heartbeat* ]] && exit 1; grep -qxF -- \"$3\" \"$0.killed\" 2>/dev/null && exit 1; exit 0;;\n"
        f"  kill-session) echo \"$3\" >> \"$0.killed\";;\n"
        f"  list-sessions) exit 1;;\n"
        f"  show-environment) echo \"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}\";;\n"
        f"esac\nexit 0\n"
    )
    (fake_bin / "tmux").chmod(0o755)
    env = {**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}", "LANE_STOP_WAIT_SECS": "3"}
    lane_sh = ["bash", str(primary / "scripts" / "lane.sh")]
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "lane tools", env={**os.environ, "SKIP_RUNNER_SUITE": "1"})

    r_start = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
    assert r_start.returncode == 0, r_start.stderr
    hb_pid = int((sdir / "heartbeat").read_text().split()[0])
    hb_sess = (sdir / "heartbeat-session").read_text().strip()
    assert hb_sess.startswith("impossible-os-orchestrator-heartbeat-") and "new-window" not in log.read_text()
    assert f"new-session -d -P -F #{{pane_pid}} -s {hb_sess}" in log.read_text()

    log.write_text("")
    r_stop = run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=False)
    assert r_stop.returncode == 0, r_stop.stderr
    killed = [ln.split()[-1] for ln in log.read_text().splitlines() if ln.startswith("kill-session")]
    assert f"={hb_sess}" in killed and all(k.startswith("=impossible-os-orchestrator-") and k[-5] == "-" for k in killed), killed
    assert "kill-pane" not in log.read_text() and "kill-window" not in log.read_text(), log.read_text()
    for _ in range(50):
        if not Path(f"/proc/{hb_pid}").exists() or Path(f"/proc/{hb_pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z":
            break
        time.sleep(0.1)
    else:
        raise AssertionError("heartbeat still running after stop")
    assert not (sdir / "heartbeat").exists()

    r_again = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
    assert r_again.returncode == 0, r_again.stderr
    assert (sdir / "heartbeat").exists()


def test_an_operator_window_survives_every_stop_and_rollback_path(four_repo, tmp_path):
    """Four-lane workflow, the whole class on real tmux: lane.sh kills only the writer and heartbeat
    sessions it created and recorded for a launch, by name, never a window or pane. Operator windows
    in every other session, including sessions carrying a lane's own base names, survive a stop, a
    start rollback (heartbeat failure), and each launch rollback (no pane PID, failed registration,
    failed initial beat)."""
    real_tmux = shutil.which("tmux")
    if not real_tmux:
        pytest.skip("tmux is not installed")
    primary = four_repo["primary"]
    for rel in ("scripts/lane.sh", "scripts/lane_bus.py", "scripts/lanes.py", "scripts/agy-hook-bridge.py",
                "scripts/overnight/run-common.sh", "scripts/overnight/lane-writer.sh", "scripts/overnight/lane-heartbeat.sh"):
        (primary / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, primary / rel)
        (primary / rel).chmod(0o755)
    (primary / "docs" / "infrastructure" / "lane-prompts").mkdir(parents=True, exist_ok=True)
    for name in ("orchestrator.md", "worker.md"):
        (primary / "docs" / "infrastructure" / "lane-prompts" / name).write_text("# p\n")
    (primary / ".agents").mkdir(exist_ok=True)
    for name in ("hooks.json", "skills.json"):
        shutil.copy(REPO / ".agents" / name, primary / ".agents" / name)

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
        "  hb-nokill:kill-session*-heartbeat-*) exit 0;;\n"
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
           "LANE_STOP_WAIT_SECS": "3"}
    lane_sh = ["bash", str(primary / "scripts" / "lane.sh")]
    operator = {"impossible-os-orchestrator": 2, "impossible-os-orchestrator-heartbeat": 1, "operator-scratch": 1}

    def tmux(*args, check=True):
        return run([real_tmux, "-L", sock, *args], check=check)

    def windows(sess: str) -> int:
        r = tmux("list-windows", "-t", f"={sess}", "-F", "#{window_id}", check=False)
        return len(r.stdout.split()) if r.returncode == 0 else 0

    def assert_operator_intact(path: str) -> None:
        for sess, count in operator.items():
            assert windows(sess) == count, (path, sess, tmux("list-sessions", check=False).stdout)

    def recorded(kind: str) -> str:
        f = state / "impossible-os" / "lanes" / "sessions" / "main" / kind
        return f.read_text().strip() if f.exists() else ""

    def session_ids() -> set[str]:
        r = tmux("list-sessions", "-F", "#{session_id}", check=False)
        return set(r.stdout.split()) if r.returncode == 0 else set()

    try:
        for sess, count in operator.items():
            tmux("new-session", "-d", "-s", sess, f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done")
            for _ in range(count - 1):
                tmux("new-window", "-t", f"={sess}:", f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done")
        assert_operator_intact("setup")

        # 1. A normal start then stop: the launcher's two recorded sessions go, nothing else does.
        before = session_ids()
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        w_sess, h_sess = recorded("tmux-session"), recorded("heartbeat-session")
        assert w_sess and h_sess and windows(w_sess) == 1 and windows(h_sess) == 1
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert session_ids() == before, (before, session_ids())
        assert_operator_intact("stop")

        # 2-4. Each rollback path kills only the session that launch recorded.
        for fault, needle in (("hb-fail", "could not start heartbeat"), ("no-pid", "observable pane PID"),
                              ("dead-pid", "could not register writer PID")):
            before = session_ids()
            mode.write_text(fault)
            r = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
            mode.write_text("")
            assert r.returncode != 0 and needle in r.stderr, (fault, r.stderr)
            assert session_ids() == before, (fault, before, session_ids())     # nothing leaked, nothing lost
            assert not recorded("tmux-session"), fault                          # and the record is gone too
            assert_operator_intact(fault)

        # 5. Initial beat failure: the main record path cannot be written.
        main_rec = state / "impossible-os" / "lanes" / "bus" / "main.json"
        main_rec.unlink(missing_ok=True)
        main_rec.mkdir(parents=True)
        before = session_ids()
        r = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
        main_rec.rmdir()
        assert r.returncode != 0 and "failed to record initial heartbeat" in r.stderr, r.stderr
        assert session_ids() == before and not recorded("tmux-session"), (before, session_ids())
        assert_operator_intact("beat-fail")

        # 6. An interrupted heartbeat launch (its session recorded, no PID recorded) is reconciled on the
        #    retry: exactly one heartbeat supervises the lane afterwards.
        stale = "impossible-os-orchestrator-heartbeat-20000101000000-0001"
        tmux("new-session", "-d", "-s", stale, "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}",
             f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done")   # as a real launch makes it
        sdir = state / "impossible-os" / "lanes" / "sessions" / "main"
        (sdir / "heartbeat-session").write_text(stale + "\n")
        (sdir / "heartbeat").unlink(missing_ok=True)
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        names = tmux("list-sessions", "-F", "#{session_name}").stdout.split()
        heartbeats = [n for n in names if n.startswith("impossible-os-orchestrator-heartbeat-")]
        assert heartbeats == [recorded("heartbeat-session")] and stale not in names, names
        for _ in range(100):                     # the heartbeat registers its own PID under the lane lock
            hb = sdir / "heartbeat"
            if hb.exists() and Path(f"/proc/{hb.read_text().split()[0]}").exists():
                break
            time.sleep(0.05)
        hb_pid = (sdir / "heartbeat").read_text().split()[0]
        assert tmux("list-panes", "-t", f"={heartbeats[0]}", "-F", "#{pane_pid}").stdout.split() == [hb_pid]
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert_operator_intact("heartbeat-reconcile")

        # 7. An unreadable heartbeat record stops start before it launches a writer it could not supervise;
        #    stop then reconciles it (its recorded session is gone), and the retry starts cleanly.
        (sdir / "heartbeat").write_text("garbage\n")
        r_unc = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_unc.returncode == 1 and "cannot tell whether main's heartbeat" in r_unc.stderr, r_unc.stderr
        assert not recorded("tmux-session")
        (sdir / "heartbeat-session").write_text("impossible-os-orchestrator-heartbeat-20000101000000-0002\n")
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert not (sdir / "heartbeat").exists()
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert_operator_intact("unreadable-heartbeat")

        # 8. A single-lane run session blocks a lane start only when it belongs to this repository.
        other_clone = tmp_path / "other-clone"
        run(["git", "init", "-q", str(other_clone)], check=True)
        tmux("new-session", "-d", "-s", "impossible-os-run", "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={other_clone}",
             f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done")
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)     # another clone's run
        cursor = primary / ".claude" / "state" / "sequencer-run.json"
        cursor.parent.mkdir(parents=True, exist_ok=True)
        (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / ".claude" / "hooks" / "run_phase_guard.py", primary / ".claude" / "hooks" / "run_phase_guard.py")
        cursor.write_text('{"active": true, "phase": "SECTIONS"}\n')
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert '"active": true' not in cursor.read_text(), cursor.read_text()        # this clone's state cleared
        assert tmux("has-session", "-t", "=impossible-os-run", check=False).returncode == 0   # theirs untouched
        tmux("set-environment", "-t", "=impossible-os-run", "IMPOSSIBLE_OS_PRIMARY_ROOT", str(primary))
        r_own = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_own.returncode == 2 and "single-lane runner" in r_own.stderr, r_own.stderr
        tmux("kill-session", "-t", "=impossible-os-run")

        # 9. A leftover heartbeat session that cannot be removed stops start before any writer launches.
        stuck = "impossible-os-orchestrator-heartbeat-20000101000000-0003"
        tmux("new-session", "-d", "-s", stuck, "-e", f"IMPOSSIBLE_OS_PRIMARY_ROOT={primary}",
             f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done")
        (sdir / "heartbeat-session").write_text(stuck + "\n")
        (sdir / "heartbeat").unlink(missing_ok=True)
        mode.write_text("hb-nokill")
        r_stuck = run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=False)
        mode.write_text("")
        assert r_stuck.returncode == 1 and "could not kill" in r_stuck.stderr, r_stuck.stderr
        assert not recorded("tmux-session") and not (sdir / "writer").exists()
        assert not (sdir / "armed").exists()
        tmux("kill-session", "-t", f"={stuck}")

        # 10. A crashed writer whose session survives it (remain-on-exit) is not orphaned by the relaunch:
        #     the launch removes the recorded session first, so one writer session remains.
        tmux("set-option", "-g", "remain-on-exit", "on")
        try:
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            first = recorded("tmux-session")
            writer_pid = int((sdir / "writer").read_text().split()[0])
            os.kill(writer_pid, signal.SIGKILL)
            for _ in range(100):
                if tmux("list-panes", "-t", f"={first}", "-F", "#{pane_dead}", check=False).stdout.strip() == "1":
                    break
                time.sleep(0.05)
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            second = recorded("tmux-session")
            assert second != first and windows(first) == 0 and windows(second) == 1
            writers = [n for n in tmux("list-sessions", "-F", "#{session_name}").stdout.split()
                       if n.startswith("impossible-os-orchestrator-2")]
            assert writers == [second], writers
        finally:
            tmux("set-option", "-g", "remain-on-exit", "off")
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert_operator_intact("remain-on-exit")

        # 11. A phase clear that fails is reported and still owed: the retried stop clears it.
        guard = primary / ".claude" / "hooks" / "run_phase_guard.py"
        real_guard = guard.read_text()
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        cursor.write_text('{"active": true, "phase": "SECTIONS"}\n')
        guard.write_text("import sys\nsys.exit(1)\n")
        r_fail = run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_fail.returncode == 1 and "could not clear the phase state" in r_fail.stderr, r_fail.stderr
        guard.write_text(real_guard)
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert '"active": true' not in cursor.read_text(), cursor.read_text()
        assert_operator_intact("phase-clear-retry")

        # 12. A heartbeat that died with its session kept (remain-on-exit) is replaced without orphaning
        #     that session: writing the new record removes the session the old one named.
        tmux("set-option", "-g", "remain-on-exit", "on")
        try:
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
            old_hb = recorded("heartbeat-session")
            for _ in range(100):
                hb = sdir / "heartbeat"
                if hb.exists() and hb.read_text().split()[0].isdigit():
                    break
                time.sleep(0.05)
            os.kill(int((sdir / "heartbeat").read_text().split()[0]), signal.SIGKILL)
            for _ in range(100):
                if tmux("list-panes", "-t", f"={old_hb}", "-F", "#{pane_dead}", check=False).stdout.strip() == "1":
                    break
                time.sleep(0.05)
            run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)     # writer alive: re-supervise
            names = tmux("list-sessions", "-F", "#{session_name}").stdout.split()
            heartbeats = [n for n in names if n.startswith("impossible-os-orchestrator-heartbeat-")]
            assert heartbeats == [recorded("heartbeat-session")] and old_hb not in names, names
        finally:
            tmux("set-option", "-g", "remain-on-exit", "off")
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert_operator_intact("heartbeat-replaced")

        # 13. A stop that cannot record the owed phase clear stops nothing; the retry clears the phase.
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        cursor.write_text('{"active": true, "phase": "SECTIONS"}\n')
        (sdir / "phase-clear-owed").mkdir()
        r_marker = run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_marker.returncode == 1 and "nothing was stopped" in r_marker.stderr, r_marker.stderr
        assert (sdir / "armed").exists() and windows(recorded("tmux-session")) == 1
        (sdir / "phase-clear-owed").rmdir()
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert '"active": true' not in cursor.read_text(), cursor.read_text()

        # 14. A missing phase guard is a failed clear: the marker stays and the retry clears the phase.
        run([*lane_sh, "start", "orchestrator"], cwd=primary, env=env, check=True)
        cursor.write_text('{"active": true, "phase": "SECTIONS"}\n')
        guard.unlink()
        r_guard = run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=False)
        assert r_guard.returncode == 1 and (sdir / "phase-clear-owed").exists(), r_guard.stderr
        guard.write_text(real_guard)
        run([*lane_sh, "stop", "orchestrator"], cwd=primary, env=env, check=True)
        assert '"active": true' not in cursor.read_text() and not (sdir / "phase-clear-owed").exists()
        assert_operator_intact("guard-missing")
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
        if not Path(f"/proc/{child}").exists() or Path(f"/proc/{child}/stat").read_text().rsplit(") ", 1)[1][0] == "Z":
            break
        time.sleep(0.02)
    else:
        os.kill(child, signal.SIGKILL)
        raise AssertionError(f"graph build stand-in {child} outlived the planner deadline")
