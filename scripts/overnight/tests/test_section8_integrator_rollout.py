"""Regression tests for the integrator trial and rollout:
1. Linked-worktree bus authorization (`integrate.bus` resolves primary root).
2. Base-mismatch shadow replay (`Cycle.replay_on_base` clears `unresolved` disagreements).
3. Live integrator routing on `integrate-reject` for `ready` handoffs (ordinary refused, `route: main` allowed).
4. Staged multi-member red batch culprit identification on a green base with independent solo confirmation.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(REPO / "scripts" / "overnight"))

import integrate
import lane_bus
import lanes
import mechanics


def _git(cwd: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", "-C", str(cwd), "-c", "user.name=t", "-c", "user.email=t@x.invalid",
         "-c", "core.hooksPath=/dev/null", *args],
        check=check, capture_output=True, text=True, timeout=60,
    )


def _init_bus_repo(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> dict[str, Path]:
    """Create a bare origin + primary checkout + linked mechanics-style worktree + isolated XDG state."""
    xdg = tmp_path / "xdg"
    xdg.mkdir()
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    for k in ("IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_LANE_ROLE", "IMPOSSIBLE_OS_LANE_SESSION",
              "CLAUDE_CODE_SESSION_ID", "ANTIGRAVITY_CONVERSATION_ID", "CONCLAVE_JUDGE"):
        monkeypatch.delenv(k, raising=False)

    origin = tmp_path / "origin.git"
    _git(tmp_path, "init", "--bare", "-q", "-b", "main", str(origin))
    primary = tmp_path / "primary"
    _git(tmp_path, "clone", "-q", str(origin), str(primary))
    (primary / "docs").mkdir()
    (primary / "docs" / "a.md").write_text("base\n", encoding="utf-8")
    (primary / "docs" / "b.md").write_text("base\n", encoding="utf-8")
    (primary / ".conclave").mkdir()
    (primary / ".conclave" / "lanes.toml").write_text(
        (REPO / ".conclave" / "lanes.toml").read_text(encoding="utf-8"),
        encoding="utf-8",
    )
    (primary / "scripts").mkdir()
    # Symlink real scripts so lane_bus.py and integrate.py run directly.
    for name in ("lane_bus.py", "lanes.py", "review_pin.py", "lane_registry.py", "lib"):
        src = REPO / "scripts" / name
        if src.exists():
            (primary / "scripts" / name).symlink_to(src)
    _git(primary, "add", "docs", ".conclave")
    _git(primary, "commit", "-qm", "init")
    _git(primary, "push", "-q", "origin", "main")

    linked = tmp_path / "mechanics-wt"
    _git(primary, "worktree", "add", "--detach", "-q", str(linked), "HEAD")
    (linked / "scripts").mkdir(exist_ok=True)
    for name in ("lane_bus.py", "lanes.py", "review_pin.py", "lane_registry.py", "lib"):
        src = REPO / "scripts" / name
        if src.exists() and not (linked / "scripts" / name).exists():
            (linked / "scripts" / name).symlink_to(src)

    return {"origin": origin, "primary": primary, "linked": linked, "xdg": xdg}


def _seed_ready_handoff(
    primary: Path,
    hid: str,
    *,
    base_sha: str,
    head_sha: str,
    route: str | None = None,
    lane: str = "lane-1",
    todo_file: str = "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
    section: int = 99,
) -> dict:
    bdir = lanes.bus_dir()
    bdir.mkdir(parents=True, exist_ok=True)
    # Bind bus owner to primary.
    common = _git(primary, "rev-parse", "--git-common-dir").stdout.strip()
    common_abs = str((primary / common).resolve()) if not os.path.isabs(common) else str(Path(common).resolve())
    (bdir / "bus-meta.json").write_text(json.dumps({
        "common_dir": common_abs,
        "repo_root": str(primary.resolve()),
        "bound_at": time.time(),
    }), encoding="utf-8")
    ho = {
        "id": hid,
        "lane": lane,
        "state": "ready",
        "base_sha": base_sha,
        "head_sha": head_sha,
        "commits": [head_sha],
        "todo_file": todo_file,
        "section": section,
        "created_at": time.time(),
        "leased_paths": ["docs/a.md"],
        "summary": "test handoff",
    }
    if route is not None:
        ho["route"] = route
    ho_path = bdir / "handoffs.json"
    existing = json.loads(ho_path.read_text(encoding="utf-8")) if ho_path.is_file() else {"handoffs": {}}
    existing["handoffs"][hid] = ho
    ho_path.write_text(json.dumps(existing, indent=2), encoding="utf-8")

    cl_path = bdir / "claims.json"
    claims = json.loads(cl_path.read_text(encoding="utf-8")) if cl_path.is_file() else {"claims": {}}
    key = f"{todo_file} \u00a7{section}"
    claims["claims"][key] = {
        "claim_id": f"c-{hid}",
        "owner": lane,
        "state": "ready",
        "handoff_id": hid,
        "todo_file": todo_file,
        "section": section,
        "leased_paths": ["docs/a.md"],
        "base_sha": base_sha,
        "head_sha": head_sha,
    }
    cl_path.write_text(json.dumps(claims, indent=2), encoding="utf-8")
    return ho


def test_linked_worktree_bus_authorizes_live_integrate_begin(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Running `integrate.bus(linked_wt, ...)` from a linked worktree resolves the primary checkout
    for `cwd` and `--repo-root` so live `integrate-begin` succeeds instead of failing with
    `orchestrator operation cannot be invoked from unidentified directory`."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary, linked = env["primary"], env["linked"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()

    # Create a worker commit off base_sha.
    worker = tmp_path / "lane-1"
    _git(primary, "worktree", "add", "-q", "-b", "lane/lane-1", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("worker change\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "worker commit")
    head_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    _seed_ready_handoff(primary, "h-linked-1", base_sha=base_sha, head_sha=head_sha)

    # Prepare an integrator-marked worktree so --tree is accepted.
    int_wt = tmp_path / "integrator-wt"
    integrate.ensure_worktree(linked, int_wt, base_sha)
    attempt = "20261214T120000Z-deadbeef"

    res = integrate.bus(
        linked,
        "integrate-begin", "h-linked-1",
        "--tree", str(int_wt),
        "--attempt", attempt,
        "--base", base_sha,
    )
    assert res.get("handoff", {}).get("state") == "integrating"
    assert res.get("handoff", {}).get("attempt") == attempt


def test_live_integrator_blocks_main_ready_reject_but_allows_route_main_and_integrator(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """While the integrator holds a live lease (`live.json`), `main` cannot directly reject an
    ordinary `ready` handoff (`route != 'main'`), CAN reject a `route: main` `ready` handoff,
    and the integrator itself CAN reject via `--tree`."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()

    _seed_ready_handoff(primary, "h-ord", base_sha=base_sha, head_sha=base_sha, section=101)
    _seed_ready_handoff(primary, "h-main", base_sha=base_sha, head_sha=base_sha, route="main", section=102)
    _seed_ready_handoff(primary, "h-int", base_sha=base_sha, head_sha=base_sha, section=103)

    state = integrate.state_dir()
    int_wt = tmp_path / "integrator-wt"
    integrate.ensure_worktree(primary, int_wt, base_sha)

    with integrate.lease(state) as held:
        held.set(True)
        assert lanes.integrator_live() is True

        # 1) Main calling integrate-reject directly on ordinary ready handoff is refused.
        with pytest.raises(integrate.BusRefused) as excinfo:
            integrate.bus(primary, "integrate-reject", "h-ord", "--stage", "verify", "--reason", "manual")
        assert "routed to main" in excinfo.value.text

        # 2) Main calling integrate-reject on a route: main ready handoff succeeds.
        r_main = integrate.bus(primary, "integrate-reject", "h-main", "--stage", "verify", "--reason", "deferred fail")
        assert r_main.get("handoff", {}).get("state") == "rejected"

        # 3) Integrator itself begins with --tree/--attempt and rejects cleanly on ordinary handoff.
        attempt = "20261214T120001Z-cafebabe"
        b_int = integrate.bus(
            primary, "integrate-begin", "h-int",
            "--tree", str(int_wt), "--attempt", attempt, "--base", base_sha,
        )
        assert b_int.get("handoff", {}).get("state") == "integrating"
        r_int = integrate.bus(
            primary, "integrate-reject", "h-int",
            "--tree", str(int_wt), "--attempt", attempt,
            "--stage", "verify", "--reason", "integrator reject",
        )
        assert r_int.get("handoff", {}).get("state") == "rejected"


def test_shadow_replay_on_decision_base_clears_unresolved_disagreement(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """When shadow observed a handoff `land` on base B1, and `main` later rejected it on a
    different base B2, `compare()` marks it `unresolved`. `Cycle.replay_on_base()` replays it solo
    on B2 so `compare()` resolves to `agree` and clears the disagreement."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    b1 = _git(primary, "rev-parse", "HEAD").stdout.strip()

    # Worker edits docs/a.md based on b1.
    worker = tmp_path / "lane-1"
    _git(primary, "worktree", "add", "-q", "-b", "lane/lane-1", str(worker), b1)
    (worker / "docs" / "a.md").write_text("worker-v1\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "worker change")
    h_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    # Main advances to b2 with a conflicting edit to docs/a.md.
    (primary / "docs" / "a.md").write_text("main-conflicting-v2\n", encoding="utf-8")
    _git(primary, "add", "docs/a.md")
    _git(primary, "commit", "-qm", "main advance b2")
    b2 = _git(primary, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    h = {
        "id": "h-mismatch",
        "state": "rejected",
        "base_sha": b1,
        "head_sha": h_sha,
        "commits": [h_sha],
        "reject_main_sha": b2,
        "todo_file": "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
        "section": 99,
        "created_at": 1.0,
    }
    # Record earlier shadow observation on b1 predicting "land" via Cycle.record.
    cyc = integrate.Cycle(primary, wt, state, sandbox=[])
    cyc.base = b1
    cyc.record(h, "land", "checks green", [h], tier="docs")
    obs_b1 = cyc.observations()

    # Before replay: compare() marks it unresolved (blocking promotion permanently).
    before = integrate.compare(obs_b1, {"h-mismatch": h})
    assert len(before["disagreements"]) == 1
    assert before["disagreements"][0]["result"] == "unresolved"

    # Replay on decision base b2: cherry-pick conflicts on b2 -> verdict "reject" ("conflict").
    replayed = cyc.replay_on_base(h, b2)
    assert len(replayed) == 1
    assert replayed[0]["base"] == b2 and replayed[0]["verdict"] == "reject"

    # After replay: compare() clears the disagreement and counts the handoff as agree.
    after = integrate.compare(cyc.observations(), {"h-mismatch": h})
    assert after["disagreements"] == []
    assert after["counted"] == 1


def test_staged_red_batch_names_culprit_and_confirms_good_member(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """A staged 2-member batch (`good` + `bad`) on a green base catches the red batch, names `bad`
    as the culprit (`verdict == 'fail'`) after independent solo verification, and confirms `good`
    as `land`."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()

    # Handoff 1 (good): edits docs/a.md cleanly.
    w1 = tmp_path / "w-good"
    _git(primary, "worktree", "add", "--detach", "-q", str(w1), base_sha)
    (w1 / "docs" / "a.md").write_text("clean content\n", encoding="utf-8")
    _git(w1, "add", "docs/a.md")
    _git(w1, "commit", "-qm", "good edit")
    good_sha = _git(w1, "rev-parse", "HEAD").stdout.strip()

    # Handoff 2 (bad): introduces POISON marker in docs/b.md.
    w2 = tmp_path / "w-bad"
    _git(primary, "worktree", "add", "--detach", "-q", str(w2), base_sha)
    (w2 / "docs" / "b.md").write_text("POISON_FAIL\n", encoding="utf-8")
    _git(w2, "add", "docs/b.md")
    _git(w2, "commit", "-qm", "bad edit")
    bad_sha = _git(w2, "rev-parse", "HEAD").stdout.strip()

    h_good = {
        "id": "H-GOOD", "state": "ready", "base_sha": base_sha, "head_sha": good_sha,
        "commits": [good_sha], "todo_file": "t", "section": 1, "created_at": 1.0,
    }
    h_bad = {
        "id": "H-BAD", "state": "ready", "base_sha": base_sha, "head_sha": bad_sha,
        "commits": [bad_sha], "todo_file": "t", "section": 2, "created_at": 2.0,
    }

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"

    def _fake_runner(argv, cwd, timeout=60, env=None, pass_fds=()):
        bad_present = "POISON_FAIL" in (Path(cwd) / "docs" / "b.md").read_text(encoding="utf-8")
        rc = 1 if bad_present else 0
        payload = json.dumps({"exit": rc, "label": "verify-lint", "state": "complete"})
        return subprocess.CompletedProcess(argv, rc, payload + "\n", "")

    # 1) Judge-assisted path: stubbed judge names H-BAD, solo + green base independently confirm it.
    judge_calls: list[str] = []
    monkeypatch.setattr(
        mechanics, "ask",
        lambda kind, question, evidence, schema, root=None, accept=None, **kw: (
            (judge_calls.append(kind) or {"culprit": "H-BAD", "reason": "poison marker"})
            if kind == "culprit" else None
        ),
    )
    monkeypatch.setattr(mechanics, "decide", lambda *a, **kw: True)

    cyc = integrate.Cycle(primary, wt, state, sandbox=[], runner=_fake_runner)
    cyc.plan = lambda paths, pfile: [{"label": "lint", "argv": ["true"], "heavy": False}]
    made = cyc.run([h_good, h_bad])
    by_id = {o["handoff"]: o for o in made}
    assert judge_calls == ["culprit"]
    assert by_id["H-BAD"]["verdict"] == "fail" and by_id["H-BAD"]["solo"] is True
    assert by_id["H-GOOD"]["verdict"] == "land"

    # 2) Unavailable-judge fallback: judge returns None -> binary-search halving isolates H-BAD.
    state2 = tmp_path / "state-fallback"
    state2.mkdir()
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: None)
    cyc2 = integrate.Cycle(primary, wt, state2, sandbox=[], runner=_fake_runner)
    cyc2.plan = lambda paths, pfile: [{"label": "lint", "argv": ["true"], "heavy": False}]
    made2 = cyc2.run([h_good, h_bad])
    by_id2 = {o["handoff"]: o for o in made2}
    assert by_id2["H-BAD"]["verdict"] == "fail" and by_id2["H-BAD"]["solo"] is True
    assert by_id2["H-GOOD"]["verdict"] == "land"


def test_shadow_plan_uses_ignore_freshness_for_todo_edits_while_live_keeps_full_check(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Unstamped shadow cycles keep the `plan` check with `--ignore-freshness` when a worker
    handoff edits a TODO file (preserving semantic checks while ignoring stale derived plans),
    keep plain `--check` for non-TODO paths, and `Live` always keeps full `--check`."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    wt = tmp_path / "integrator-wt"
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    integrate.ensure_worktree(primary, wt, _git(primary, "rev-parse", "HEAD").stdout.strip())

    cyc = integrate.Cycle(primary, wt, state, sandbox=[])
    todo_plan = {c["label"]: c for c in cyc.plan(["todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md"])}
    assert "plan" in todo_plan
    assert "--ignore-freshness" in todo_plan["plan"]["cmd"]
    assert "--ignore-freshness" in todo_plan["plan"]["argv"]

    docs_plan = {c["label"]: c for c in cyc.plan(["docs/a.md"])}
    assert "plan" in docs_plan
    assert "--ignore-freshness" not in docs_plan["plan"]["cmd"]

    live = integrate.Live(primary, wt, state, sandbox=[])
    live_plan = {c["label"]: c for c in live.plan(["todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md"])}
    assert "plan" in live_plan
    assert "--ignore-freshness" not in live_plan["plan"]["cmd"]


def test_todo_plan_ignore_freshness_allows_stale_plan_but_catches_semantic_cycle(tmp_path: Path):
    """`scripts/todo-plan.py --check --ignore-freshness` passes when derived plan files are stale
    after a valid TODO edit, and fails when a TODO edit introduces a semantic dependency cycle."""
    repo = tmp_path / "plan-repo"
    todo_dir = repo / "todo" / "00-infrastructure"
    todo_dir.mkdir(parents=True)
    todo_file = todo_dir / "TODO-01-sample.md"
    sec = "\u00a7"
    todo_file.write_text(
        "---\n"
        "schema_version: 1\n"
        "id: sample\n"
        "domain: 00-infrastructure\n"
        "status: active\n"
        'title: "TODO-01 -- Sample"\n'
        "---\n\n"
        "# TODO-01: Sample\n\n"
        "## Implementation Order\n\n"
        "| # | Section | Status | Depends On |\n"
        "|---|---------|--------|------------|\n"
        "| 1 | Alpha | [ ] | - |\n"
        f"| 2 | Beta | [ ] | {sec}1 |\n\n"
        "## 1. Alpha\n\n- [ ] Item A1\n- [ ] Item A2\n\n"
        "## 2. Beta\n\n- [ ] Item B\n",
        encoding="utf-8",
    )
    seed = subprocess.run(
        [sys.executable, str(REPO / "scripts" / "todo-plan.py"), "--repo-root", str(repo), "--seed"],
        capture_output=True, text=True, timeout=60,
    )
    assert seed.returncode == 0, seed.stderr

    # Valid edit to TODO (adds a new item and marks section in progress) without syncing plan -> stale.
    todo_file.write_text(
        todo_file.read_text(encoding="utf-8")
        .replace("| 1 | Alpha | [ ] | - |", "| 1 | Alpha | [/] | - |")
        .replace("- [ ] Item A1", "- [x] Item A1"),
        encoding="utf-8",
    )
    plain = subprocess.run(
        [sys.executable, str(REPO / "scripts" / "todo-plan.py"), "--repo-root", str(repo), "--check"],
        capture_output=True, text=True, timeout=60,
    )
    assert plain.returncode == 1 and "is stale" in plain.stderr

    sem_ok = subprocess.run(
        [sys.executable, str(REPO / "scripts" / "todo-plan.py"), "--repo-root", str(repo),
         "--check", "--ignore-freshness"],
        capture_output=True, text=True, timeout=60,
    )
    assert sem_ok.returncode == 0, sem_ok.stderr

    # Semantic error: dependency cycle between Alpha and Beta -> MUST still fail under --ignore-freshness.
    todo_file.write_text(
        todo_file.read_text(encoding="utf-8").replace("| 1 | Alpha | [/] | - |", f"| 1 | Alpha | [/] | {sec}2 |"),
        encoding="utf-8",
    )
    sem_bad = subprocess.run(
        [sys.executable, str(REPO / "scripts" / "todo-plan.py"), "--repo-root", str(repo),
         "--check", "--ignore-freshness"],
        capture_output=True, text=True, timeout=60,
    )
    assert sem_bad.returncode == 1 and "cycle" in sem_bad.stderr.lower()


def test_integrate_reject_rechecks_live_lease_in_final_lock_toctou(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """If the integrator publishes its live lease between the first snapshot lock and the final
    mutation lock in `cmd_integrate_reject`, direct `main` rejection of an ordinary ready handoff
    must still be refused."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()

    bus_dir = lanes.bus_dir()
    bus_dir.mkdir(parents=True, exist_ok=True)
    (bus_dir / "claims.json").write_text(json.dumps({"claims": {}}), encoding="utf-8")
    (bus_dir / "handoffs.json").write_text(json.dumps({"handoffs": {
        "h-race": {
            "id": "h-race", "state": "ready", "route": None, "lane": "lane-1",
            "todo_file": "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
            "section": 99, "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "created_at": 1.0,
        },
    }}), encoding="utf-8")

    # Initially NO live lease: first bus_lock check passes. When _main_tip runs outside the lock,
    # simulate the integrator publishing its live lease right before the second bus_lock!
    orig_main_tip = lane_bus._main_tip
    lease_dir = integrate.state_dir()
    lease_dir.mkdir(parents=True, exist_ok=True)

    def _racing_main_tip(repo_root, lane_map, pinned):
        integrate.publish_lease(lease_dir)
        return orig_main_tip(repo_root, lane_map, pinned)

    monkeypatch.setattr(lane_bus, "_main_tip", _racing_main_tip)
    monkeypatch.chdir(primary)

    args = type("Args", (), {
        "handoff_id": "h-race", "tree": None, "attempt": None,
        "stage": "verify", "reason": "main reject", "rolled_back": None,
        "batch_base": None, "batch_tip": None, "artifact": None,
        "repo_root": str(primary),
    })()
    with pytest.raises(lane_bus.BusError, match="ready for the live integrator"):
        lane_bus.cmd_integrate_reject(args, primary)
    # Handoff must remain untouched in ready state.
    after = json.loads((bus_dir / "handoffs.json").read_text(encoding="utf-8"))
    assert after["handoffs"]["h-race"]["state"] == "ready"


def test_step_replay_fairness_and_historical_plan_reevaluation(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """`_step()` fairly schedules unmatched rows across steps so 6 persistently inconclusive rows
    cannot starve row 7, and re-evaluates historical rev-1 `plan` failure disagreements while
    preserving the original ledger record."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()

    # Worker branch with a clean docs edit on base_sha.
    worker = tmp_path / "lane-clean"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("clean-v2\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "clean docs edit")
    clean_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"

    # Build 7 unmatched landed handoffs: first 6 point at nonexistent bases (persistently inconclusive),
    # 7th points at real base_sha; plus 1 historical rev-1 `plan` failure on base_sha.
    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    for i in range(1, 7):
        hid = f"h-bad-{i}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": clean_sha,
            "commits": [clean_sha], "pre_integration_main_sha": f"{i:040x}",
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": clean_sha, "base": "a" * 40,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
    handoffs["h-good-7"] = {
        "id": "h-good-7", "state": "landed", "base_sha": base_sha, "head_sha": clean_sha,
        "commits": [clean_sha], "pre_integration_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 7, "created_at": 7.0,
    }
    records.append({
        "at": 107.0, "handoff": "h-good-7", "head_sha": clean_sha, "base": "a" * 40,
        "members": ["h-good-7"], "solo": True, "verdict": "land", "reason": "checks green",
    })
    handoffs["h-hist-plan"] = {
        "id": "h-hist-plan", "state": "landed", "base_sha": base_sha, "head_sha": clean_sha,
        "commits": [clean_sha], "pre_integration_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 8, "created_at": 8.0,
    }
    records.append({
        "at": 108.0, "handoff": "h-hist-plan", "head_sha": clean_sha, "base": base_sha,
        "members": ["h-hist-plan"], "solo": True, "verdict": "fail", "reason": "check",
        "label": "plan",
    })
    integrate.write_ledger(state, records)

    # Stub bus/recheck/runner so _step runs deterministically with empty ready queue.
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        verify_tier_mod := integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    ns = type("Args", (), {"worktree": wt})()
    # Step 1: takes first 6 (h-bad-1..6), all record inconclusive and enter backoff.
    assert integrate._step(ns, state, primary) == 0
    out1 = json.loads(capsys.readouterr().out)
    assert len(out1["observations"]) == 6
    assert all(o["verdict"] == "inconclusive" for o in out1["observations"])

    # Step 2: h-bad-1..6 are in backoff, so h-good-7 and h-hist-plan MUST run without starvation!
    assert integrate._step(ns, state, primary) == 0
    out2 = json.loads(capsys.readouterr().out)
    assert "replay_backoff" in out2 and len(out2["replay_backoff"]) == 6
    by_h = {o["handoff"]: o for o in out2["observations"]}
    assert by_h["h-good-7"]["verdict"] == "land" and by_h["h-good-7"]["base"] == base_sha
    assert by_h["h-hist-plan"]["verdict"] == "land"
    assert by_h["h-hist-plan"]["verifier_rev"] == integrate.SHADOW_VERIFIER_REV
    assert by_h["h-hist-plan"]["supersedes"] == 108.0

    # Original rev-1 plan failure is preserved in the ledger, and compare() now agrees on both!
    all_obs, _ = integrate.read_ledger(state)
    hist_entries = [o for o in all_obs if o["handoff"] == "h-hist-plan"]
    assert len(hist_entries) == 2 and hist_entries[0]["verdict"] == "fail" and hist_entries[1]["verdict"] == "land"
    final_cmp = integrate.compare(all_obs, handoffs)
    final_rows = {r["handoff"]: r for r in final_cmp["rows"]}
    assert final_rows["h-good-7"]["result"] == "agree"
    assert final_rows["h-hist-plan"]["result"] == "agree"


def test_step_backoff_does_not_overflow_at_1025_inconclusive_attempts(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """1,025 inconclusive observations for one handoff must cap cooldown cleanly without
    OverflowError and still schedule an unrelated eligible handoff."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    worker = tmp_path / "lane-ok"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("ok-1025\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "ok edit")
    ok_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    now = time.time()
    bad_base = "f" * 40
    handoffs = {
        "h-spin": {
            "id": "h-spin", "state": "landed", "base_sha": base_sha, "head_sha": ok_sha,
            "commits": [ok_sha], "pre_integration_main_sha": bad_base,
            "todo_file": "todo/t.md", "section": 1, "created_at": 1.0,
        },
        "h-elig": {
            "id": "h-elig", "state": "landed", "base_sha": base_sha, "head_sha": ok_sha,
            "commits": [ok_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": 2, "created_at": 2.0,
        },
    }
    records = [
        {"at": 100.0, "handoff": "h-spin", "head_sha": ok_sha, "base": "a" * 40,
         "members": ["h-spin"], "solo": True, "verdict": "land", "reason": "checks green"},
        {"at": 101.0, "handoff": "h-elig", "head_sha": ok_sha, "base": "a" * 40,
         "members": ["h-elig"], "solo": True, "verdict": "land", "reason": "checks green"},
    ]
    records.extend(
        {"at": now - 5.0, "handoff": "h-spin", "head_sha": ok_sha, "base": bad_base,
         "members": ["h-spin"], "solo": True, "verdict": "inconclusive", "reason": "missing",
         "replay": True, "verifier_rev": integrate.SHADOW_VERIFIER_REV}
        for _ in range(1025)
    )
    integrate.write_ledger(state, records)

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    ns = type("Args", (), {"worktree": wt})()
    assert integrate._step(ns, state, primary) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["replay_backoff"]["h-spin"]["attempts"] == 1025
    assert out["replay_backoff"]["h-spin"]["status"] == "exhausted"
    assert len(out["observations"]) == 1 and out["observations"][0]["handoff"] == "h-elig"
    assert out["observations"][0]["verdict"] == "land"


def test_historical_todo_replay_uses_host_planner_when_candidate_lacks_flag(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """When replaying a TODO handoff on a historical pre-fix base whose candidate `scripts/todo-plan.py`
    rejects `--ignore-freshness`, `Cycle.plan()` executes the host's updated planner with
    `--repo-root . --check --ignore-freshness`, allowing stale derived plans while still catching
    semantic cycles."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    # Point host repo's scripts/todo-plan.py and scripts/todo-graph at the real updated planner.
    for name in ("todo-plan.py", "todo-graph"):
        dst = primary / "scripts" / name
        if not dst.exists():
            dst.symlink_to(REPO / "scripts" / name)

    # Create a candidate worktree whose own scripts/todo-plan.py rejects --ignore-freshness.
    wt = tmp_path / "hist-wt"
    todo_dir = wt / "todo" / "00-infrastructure"
    todo_dir.mkdir(parents=True)
    (wt / "scripts").mkdir(parents=True)
    (wt / "scripts" / "todo-plan.py").write_text(
        "import sys; sys.stderr.write('unrecognized arguments: --ignore-freshness\\n'); sys.exit(2)\n",
        encoding="utf-8",
    )
    sec = "\u00a7"
    todo_file = todo_dir / "TODO-01-hist.md"
    todo_file.write_text(
        "---\nschema_version: 1\nid: hist\ndomain: 00-infrastructure\nstatus: active\n"
        'title: "TODO-01 -- Hist"\n---\n\n# TODO-01: Hist\n\n'
        "## Implementation Order\n\n"
        "| # | Section | Status | Depends On |\n|---|---------|--------|------------|\n"
        f"| 1 | Alpha | [ ] | - |\n| 2 | Beta | [ ] | {sec}1 |\n\n"
        "## 1. Alpha\n\n- [ ] Item A\n\n## 2. Beta\n\n- [ ] Item B\n",
        encoding="utf-8",
    )
    assert subprocess.run(
        [sys.executable, str(REPO / "scripts" / "todo-plan.py"), "--repo-root", str(wt), "--seed"],
        capture_output=True, text=True, timeout=60,
    ).returncode == 0
    # Make derived plan stale on valid TODO edit.
    todo_file.write_text(
        todo_file.read_text(encoding="utf-8").replace("| 1 | Alpha | [ ] | - |", "| 1 | Alpha | [/] | - |"),
        encoding="utf-8",
    )

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    cyc = integrate.Cycle(primary, wt, state, sandbox=[])
    monkeypatch.setattr(cyc, "manifest", lambda: None)
    plan_entry = next(c for c in cyc.plan(["todo/00-infrastructure/TODO-01-hist.md"]) if c["label"] == "plan")
    assert "--repo-root" in plan_entry["cmd"] and "--ignore-freshness" in plan_entry["cmd"]

    r_ok = subprocess.run(plan_entry["cmd"], cwd=wt, capture_output=True, text=True, timeout=60)
    assert r_ok.returncode == 0, r_ok.stderr

    # Introduce semantic cycle -> host planner against candidate root MUST fail.
    todo_file.write_text(
        todo_file.read_text(encoding="utf-8").replace("| 1 | Alpha | [/] | - |", f"| 1 | Alpha | [/] | {sec}2 |"),
        encoding="utf-8",
    )
    r_bad = subprocess.run(plan_entry["cmd"], cwd=wt, capture_output=True, text=True, timeout=60)
    assert r_bad.returncode == 1 and "cycle" in r_bad.stderr.lower()


def test_publish_lease_serializes_with_bus_lock_against_integrate_reject(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """`publish_lease()` acquires `lanes.bus_lock()`, so a concurrent live-lease publication cannot
    interleave inside `cmd_integrate_reject`'s final critical section after its `integrator_live()`
    check."""
    import threading

    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_dir = lanes.bus_dir()
    bus_dir.mkdir(parents=True, exist_ok=True)
    (bus_dir / "claims.json").write_text(json.dumps({"claims": {}}), encoding="utf-8")
    (bus_dir / "handoffs.json").write_text(json.dumps({"handoffs": {
        "h-ser": {
            "id": "h-ser", "state": "ready", "route": None, "lane": "lane-1", "branch": "lane/lane-1",
            "todo_file": "todo/00-infrastructure/TODO-11-lanes-and-integration.md",
            "section": 99, "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "created_at": 1.0,
        },
    }}), encoding="utf-8")

    lease_dir = integrate.state_dir()
    lease_dir.mkdir(parents=True, exist_ok=True)
    pub_started = threading.Event()
    pub_finished = threading.Event()
    events: list[str] = []

    def _publisher():
        pub_started.set()
        integrate.publish_lease(lease_dir)
        events.append("lease_published")
        pub_finished.set()

    # Hook _atomic_write_json (runs inside cmd_integrate_reject's second bus_lock, AFTER integrator_live)
    # to spawn publish_lease and verify publish_lease blocks until the bus lock is released.
    orig_write = lane_bus._atomic_write_json
    fired = False

    def _hooked_write(path, data):
        nonlocal fired
        if not fired and Path(path).name == "handoffs.json":
            fired = True
            t = threading.Thread(target=_publisher)
            t.start()
            pub_started.wait(timeout=5.0)
            # Give publisher a brief slice; because bus_lock is held, it MUST still be blocked!
            assert not pub_finished.wait(timeout=0.15)
            events.append("reject_saved")
        return orig_write(path, data)

    monkeypatch.setattr(lane_bus, "_atomic_write_json", _hooked_write)
    monkeypatch.chdir(primary)
    args = type("Args", (), {
        "handoff_id": "h-ser", "tree": None, "attempt": None,
        "stage": "verify", "reason": "main reject", "rolled_back": None,
        "batch_base": None, "batch_tip": None, "artifact": None,
        "repo_root": str(primary),
    })()
    lane_bus.cmd_integrate_reject(args, primary)
    assert pub_finished.wait(timeout=5.0)
    assert events == ["reject_saved", "lease_published"]


def test_step_rejected_handoff_red_replay_admits_live_and_contradiction_blocks(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """`_step()` replays an unmatched rejected handoff with a red candidate on a green base,
    reaches 10/10 counted agreements, and promotes to `live` on the next step; if a replay
    contradicts `main`, the disagreement is retained and admission stays `shadow`."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()

    worker = tmp_path / "lane-red"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "b.md").write_text("RED_MARKER\n", encoding="utf-8")
    _git(worker, "add", "docs/b.md")
    _git(worker, "commit", "-qm", "red docs edit")
    red_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"

    # Seed 9 already-counted agreements + 1 unmatched rejected handoff (h-rej-10).
    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    for i in range(1, 10):
        hid = f"h-ok-{i}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": base_sha, "base": base_sha,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
            "integration_read": {"verdict": "fit", "category": "none", "reason": "", "evidence": "ok"},
        })
    handoffs["h-rej-10"] = {
        "id": "h-rej-10", "state": "rejected", "base_sha": base_sha, "head_sha": red_sha,
        "commits": [red_sha], "reject_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 10, "created_at": 10.0,
    }
    records.append({
        "at": 110.0, "handoff": "h-rej-10", "head_sha": red_sha, "base": "a" * 40,
        "members": ["h-rej-10"], "solo": True, "verdict": "land", "reason": "checks green",
    })
    # Add a 10th landed observation with integration_read so joint switchover sample (10 landed reads) is met.
    handoffs["h-ok-10"] = {
        "id": "h-ok-10", "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
        "commits": [base_sha], "pre_integration_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 11, "created_at": 11.0,
    }
    records.append({
        "at": 111.0, "handoff": "h-ok-10", "head_sha": base_sha, "base": base_sha,
        "members": ["h-ok-10"], "solo": True, "verdict": "land", "reason": "checks green",
        "integration_read": {"verdict": "fit", "category": "none", "reason": "", "evidence": "ok"},
    })
    integrate.write_ledger(state, records)

    def _red_on_marker(argv, cwd, timeout=60, env=None, pass_fds=()):
        bad = "RED_MARKER" in (Path(cwd) / "docs" / "b.md").read_text(encoding="utf-8")
        rc = 1 if bad else 0
        payload = json.dumps({"exit": rc, "label": "verify-lint", "state": "complete"})
        return subprocess.CompletedProcess(argv, rc, payload + "\n", "")

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(integrate.verify_tier, "_run_group", _red_on_marker)
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )
    live_called: list[str] = []
    monkeypatch.setattr(
        integrate, "_land_locked",
        lambda st, r, w, held, **kw: live_called.append("live") or {"landed": []},
    )

    ns = type("Args", (), {"worktree": wt})()
    # Step 1: replays h-rej-10 on base_sha -> red candidate on green base -> verdict "fail" -> 10/10 agree!
    assert integrate._step(ns, state, primary) == 0
    out1 = json.loads(capsys.readouterr().out)
    assert out1["mode"] == "shadow"
    assert len(out1["observations"]) == 1 and out1["observations"][0]["verdict"] == "fail"

    # Step 2: record now passes (10/10, 0 disagreements) -> enters live mode!
    assert integrate._step(ns, state, primary) == 0
    out2 = json.loads(capsys.readouterr().out)
    assert out2["mode"] == "live" and live_called == ["live"]

    # Contradiction case: if main landed h-rej-10 while replay proved fail, disagreement is retained.
    handoffs["h-rej-10"]["state"] = "landed"
    handoffs["h-rej-10"]["pre_integration_main_sha"] = base_sha
    cmp_contra = integrate.compare(integrate.read_ledger(state)[0], handoffs)
    assert cmp_contra["passes"] is False
    assert any(d["handoff"] == "h-rej-10" and d["result"] == "disagree" for d in cmp_contra["disagreements"])


def test_clear_lease_succeeds_immediately_under_bus_lock_contention_and_preserves_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """If a live call fails after publishing its lease while `lanes.bus_lock()` is contended,
    `lease()` finalization must still unlink `live.json` immediately and propagate the original
    exception rather than masking it with `BusContention`."""
    _init_bus_repo(tmp_path, monkeypatch)
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)

    orig_bus_lock = lanes.bus_lock
    contended = False

    def _maybe_contended_lock(*a, **kw):
        if contended:
            raise lanes.BusContention("simulated bus lock timeout during cleanup")
        return orig_bus_lock(*a, **kw)

    monkeypatch.setattr(lanes, "bus_lock", _maybe_contended_lock)
    with pytest.raises(RuntimeError, match="original live failure"):
        with integrate.lease(state) as held:
            held.set(True)
            assert lanes.integrator_live() is True
            contended = True
            raise RuntimeError("original live failure")
    assert not (state / lanes.INTEGRATOR_LEASE).exists()
    assert lanes.integrator_live() is False


def test_check_env_disables_python_bytecode_writes():
    """`check_env()` sets `PYTHONDONTWRITEBYTECODE=1` so Python checks inside the candidate
    worktree never create `__pycache__` directories that fail `tree_dirty()`."""
    assert "PYTHONDONTWRITEBYTECODE=1" in integrate.check_env({})


def test_replay_lookup_timeout_records_inconclusive_without_aborting(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """If `git rev-parse` for a replay's decision base times out, `replay_on_base()` records an
    inconclusive observation (advancing backoff) instead of raising and aborting the step."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    cyc = integrate.Cycle(primary, wt, state, sandbox=[])
    h = {
        "id": "h-to", "state": "landed", "base_sha": "a" * 40, "head_sha": "b" * 40,
        "commits": ["b" * 40], "pre_integration_main_sha": "c" * 40,
        "todo_file": "todo/t.md", "section": 1, "created_at": 1.0,
    }

    def _timeout_git(*a, **kw):
        raise subprocess.TimeoutExpired(cmd=["git", "rev-parse"], timeout=1.0)

    monkeypatch.setattr(integrate, "git", _timeout_git)
    obs = cyc.replay_on_base(h, "c" * 40)
    assert len(obs) == 1
    assert obs[0]["verdict"] == "inconclusive"
    assert "timed out" in obs[0]["reason"]


def test_exhausted_replay_recovers_on_dependency_return_and_operator_retry_marker(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """After 5 inconclusive attempts, a replay recovers automatically when a missing decision-base
    commit becomes available, and any other exhausted failure resumes when `state/replay-retry`
    is touched (without changing the handoff or verifier revision)."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    worker = tmp_path / "lane-rec"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("recovered\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "recovered edit")
    rec_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    now = time.time()

    handoffs = {
        "h-commit-back": {
            "id": "h-commit-back", "state": "landed", "base_sha": base_sha, "head_sha": rec_sha,
            "commits": [rec_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": 1, "created_at": 1.0,
        },
        "h-budget-ex": {
            "id": "h-budget-ex", "state": "landed", "base_sha": base_sha, "head_sha": rec_sha,
            "commits": [rec_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": 2, "created_at": 2.0,
        },
    }
    records = [
        {"at": 100.0, "handoff": "h-commit-back", "head_sha": rec_sha, "base": "a" * 40,
         "members": ["h-commit-back"], "solo": True, "verdict": "land", "reason": "checks green"},
        {"at": 101.0, "handoff": "h-budget-ex", "head_sha": rec_sha, "base": "a" * 40,
         "members": ["h-budget-ex"], "solo": True, "verdict": "land", "reason": "checks green"},
    ]
    for _ in range(integrate.REPLAY_MAX_ATTEMPTS):
        records.append({
            "at": now - 10.0, "handoff": "h-commit-back", "head_sha": rec_sha, "base": base_sha,
            "members": ["h-commit-back"], "solo": True, "verdict": "inconclusive", "replay": True,
            "reason": "decision base commit not found", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
        })
        records.append({
            "at": now - 10.0, "handoff": "h-budget-ex", "head_sha": rec_sha, "base": base_sha,
            "members": ["h-budget-ex"], "solo": True, "verdict": "inconclusive", "replay": True,
            "reason": "the check budget ran out", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
        })
    integrate.write_ledger(state, records)

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    ns = type("Args", (), {"worktree": wt})()
    # Step 1: h-commit-back recovers automatically (base_sha now exists); h-budget-ex stays exhausted.
    assert integrate._step(ns, state, primary) == 0
    out1 = json.loads(capsys.readouterr().out)
    assert out1["replay_backoff"]["h-budget-ex"]["status"] == "exhausted"
    assert [o["handoff"] for o in out1["observations"]] == ["h-commit-back"]
    assert out1["observations"][0]["verdict"] == "land"

    # Touch state/replay-retry -> h-budget-ex resumes and succeeds!
    (state / "replay-retry").write_text("retry\n", encoding="utf-8")
    assert integrate._step(ns, state, primary) == 0
    out2 = json.loads(capsys.readouterr().out)
    assert [o["handoff"] for o in out2["observations"]] == ["h-budget-ex"]
    assert out2["observations"][0]["verdict"] == "land"


def test_inconclusive_append_reuses_compare_cache_while_conclusive_invalidates(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Appending an inconclusive observation must not invalidate `compare-cache.json` (avoiding
    repeated `landing_outcomes` scans), whereas appending a conclusive observation must invalidate it."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    handoffs = {
        "h1": {
            "id": "h1", "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": 1, "created_at": 1.0,
        },
    }
    base_rec = {
        "at": 100.0, "handoff": "h1", "head_sha": base_sha, "base": base_sha,
        "members": ["h1"], "solo": True, "verdict": "land", "reason": "checks green",
    }
    integrate.write_ledger(state, [base_rec])

    scan_calls = 0

    def _fake_outcomes(repo, hs, ids, tip=None, deadline=None):
        nonlocal scan_calls
        scan_calls += 1
        return set(), {}

    monkeypatch.setattr(integrate, "landing_outcomes", _fake_outcomes)
    monkeypatch.setattr(integrate, "published_tip", lambda r: base_sha)

    # First compare populates cache.
    integrate._compare(state, primary, locked=True, handoffs=handoffs)
    assert scan_calls == 1

    # Append inconclusive observation -> cache MUST be reused (scan_calls stays 1).
    integrate.write_ledger(state, [base_rec, {
        "at": 101.0, "handoff": "h1", "head_sha": base_sha, "base": "f" * 40,
        "members": ["h1"], "solo": True, "verdict": "inconclusive", "reason": "missing",
    }])
    integrate._compare(state, primary, locked=True, handoffs=handoffs)
    assert scan_calls == 1

    # Append conclusive observation -> cache MUST be invalidated (scan_calls becomes 2).
    integrate.write_ledger(state, [base_rec, {
        "at": 102.0, "handoff": "h1", "head_sha": base_sha, "base": base_sha,
        "members": ["h1"], "solo": True, "verdict": "land", "reason": "re-verified",
    }])
    integrate._compare(state, primary, locked=True, handoffs=handoffs)
    assert scan_calls == 2


def test_exhausted_probes_deduplicate_and_cooldown_across_polls_with_ready_work(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """12 exhausted handoffs sharing one missing base must trigger at most 1 probe on poll 1 and
    0 probes on poll 2 within cooldown, while still running ready work."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    now = time.time()
    missing_base = "e" * 40

    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    for i in range(1, 13):
        hid = f"h-ex-{i}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": missing_base,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": base_sha, "base": "a" * 40,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
        for _ in range(integrate.REPLAY_MAX_ATTEMPTS):
            records.append({
                "at": now - 10.0, "handoff": hid, "head_sha": base_sha, "base": missing_base,
                "members": [hid], "solo": True, "verdict": "inconclusive", "replay": True,
                "reason": "decision base lookup timed out", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            })
    handoffs["h-ready"] = {
        "id": "h-ready", "state": "ready", "base_sha": base_sha, "head_sha": base_sha,
        "commits": [base_sha], "todo_file": "todo/t.md", "section": 99, "created_at": 99.0,
    }
    integrate.write_ledger(state, records)

    probe_calls = 0
    orig_git = integrate.git

    def _counting_git(repo, *args, **kw):
        nonlocal probe_calls
        if args and args[0] == "cat-file":
            probe_calls += 1
            raise subprocess.TimeoutExpired(cmd=["git", "cat-file"], timeout=1.0)
        return orig_git(repo, *args, **kw)

    ready_runs: list[int] = []
    monkeypatch.setattr(integrate, "git", _counting_git)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate.Cycle, "run", lambda self, rdy: ready_runs.append(len(rdy)) or [])

    ns = type("Args", (), {"worktree": wt})()
    assert integrate._step(ns, state, primary) == 0
    capsys.readouterr()
    assert probe_calls == 1 and ready_runs == [1]

    # Second poll within cooldown: 0 probes, ready work still runs immediately!
    assert integrate._step(ns, state, primary) == 0
    capsys.readouterr()
    assert probe_calls == 1 and ready_runs == [1, 1]


def test_successful_recovery_probes_cached_and_rotate_past_batch_max(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """With 7 exhausted recovered bases and competing fresh replays occupying BATCH_MAX, poll 1
    probes bases 1..6 and caches found=True; poll 2 probes base 7 without re-probing 1..6."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    now = time.time()

    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    # 7 exhausted bases (distinct SHAs) + 12 fresh 0-attempt replays that occupy BATCH_MAX.
    for i in range(1, 8):
        hid = f"h-rec-{i}"
        bsha = f"{i:040x}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": bsha,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": base_sha, "base": "a" * 40,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
        for _ in range(integrate.REPLAY_MAX_ATTEMPTS):
            records.append({
                "at": now - 10.0, "handoff": hid, "head_sha": base_sha, "base": bsha,
                "members": [hid], "solo": True, "verdict": "inconclusive", "replay": True,
                "reason": "decision base commit not found", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            })
    for j in range(1, 13):
        hid = f"h-fresh-{j:02d}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": 50 + j, "created_at": 50.0 + j,
        }
        records.append({
            "at": 200.0 + j, "handoff": hid, "head_sha": base_sha, "base": "a" * 40,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
    integrate.write_ledger(state, records)

    probed_polls: list[list[str]] = []
    current_poll: list[str] = []
    orig_git = integrate.git

    def _recording_git(repo, *args, **kw):
        if args and args[0] == "cat-file":
            current_poll.append(args[2].split("^")[0])
            return subprocess.CompletedProcess(["git", *args], 0, "", "")
        return orig_git(repo, *args, **kw)

    monkeypatch.setattr(integrate, "git", _recording_git)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate.Cycle, "replay_on_base", lambda self, h, b, **kw: [])

    ns = type("Args", (), {"worktree": wt})()
    current_poll = []
    assert integrate._step(ns, state, primary) == 0
    capsys.readouterr()
    probed_polls.append(list(current_poll))

    current_poll = []
    assert integrate._step(ns, state, primary) == 0
    capsys.readouterr()
    probed_polls.append(list(current_poll))

    assert len(probed_polls[0]) == integrate.BATCH_MAX
    assert probed_polls[1] == [f"{7:040x}"]


def test_stale_successful_probe_invalidated_by_subsequent_replay_lookup_failure(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """If a cached recovery probe succeeded (found=True) and the subsequent replay_on_base fails
    with a lookup timeout, the cache entry must be invalidated to found=False so the next poll
    enforces cooldown instead of retrying replay on every poll."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    now = time.time()
    flaky_base = "d" * 40

    handoffs = {}
    records = []
    for i in range(1, 7):
        hid = f"h-flaky-{i}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": flaky_base,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": base_sha, "base": "a" * 40,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
        for _ in range(integrate.REPLAY_MAX_ATTEMPTS):
            records.append({
                "at": now - 10.0, "handoff": hid, "head_sha": base_sha, "base": flaky_base,
                "members": [hid], "solo": True, "verdict": "inconclusive", "replay": True,
                "reason": "decision base lookup timed out", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            })
    integrate.write_ledger(state, records)

    orig_git = integrate.git
    replay_timeouts = 0

    def _flaky_git(repo, *args, **kw):
        nonlocal replay_timeouts
        if args and args[0] == "cat-file":
            return subprocess.CompletedProcess(["git", *args], 0, "", "")
        if args and args[0] == "rev-parse" and flaky_base in " ".join(args):
            replay_timeouts += 1
            raise subprocess.TimeoutExpired(cmd=["git", "rev-parse"], timeout=1.0)
        return orig_git(repo, *args, **kw)

    monkeypatch.setattr(integrate, "git", _flaky_git)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )

    ns = type("Args", (), {"worktree": wt})()
    # Poll 1: cat-file succeeds -> replay_on_base runs and times out -> cache invalidated to found=False.
    assert integrate._step(ns, state, primary) == 0
    capsys.readouterr()
    assert replay_timeouts == 1

    # Poll 2 (within cooldown): MUST NOT run replay_on_base again!
    assert integrate._step(ns, state, primary) == 0
    out2 = json.loads(capsys.readouterr().out)
    assert replay_timeouts == 1
    assert out2["replay_backoff"]["h-flaky-1"]["status"] == "exhausted"


def test_skipped_failed_base_replays_do_not_consume_batch_capacity(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """When 11 fresh handoffs share a missing base followed by 1 healthy handoff, skipping the
    remaining 10 failed-base handoffs must not consume BATCH_MAX capacity, so the healthy handoff
    replays in the very same poll."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    worker = tmp_path / "lane-healthy"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("healthy\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "healthy edit")
    healthy_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    missing_base = "c" * 40

    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    for i in range(1, 12):
        hid = f"h-miss-{i:02d}"
        handoffs[hid] = {
            "id": hid, "state": "rejected", "base_sha": base_sha, "head_sha": healthy_sha,
            "commits": [healthy_sha], "reject_main_sha": missing_base,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": healthy_sha, "base": "a" * 40,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
    handoffs["h-z-healthy"] = {
        "id": "h-z-healthy", "state": "landed", "base_sha": base_sha, "head_sha": healthy_sha,
        "commits": [healthy_sha], "pre_integration_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 99, "created_at": 99.0,
    }
    records.append({
        "at": 200.0, "handoff": "h-z-healthy", "head_sha": healthy_sha, "base": "a" * 40,
        "members": ["h-z-healthy"], "solo": True, "verdict": "land", "reason": "checks green",
    })
    integrate.write_ledger(state, records)

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    ns = type("Args", (), {"worktree": wt})()
    assert integrate._step(ns, state, primary) == 0
    out = json.loads(capsys.readouterr().out)
    by_h = {o["handoff"]: o for o in out["observations"]}
    assert "h-z-healthy" in by_h and by_h["h-z-healthy"]["verdict"] == "land"
    assert len(out["observations"]) == 2  # 1 failed-base lookup + 1 healthy replay


def test_obsolete_plan_failure_on_rejected_handoff_cannot_authorize_live_promotion(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """9 valid agreements plus 1 rejected handoff whose only on-base observation is a rev-1 `plan`
    failure must NOT pass admission; compare() marks it unresolved and _step() re-evaluates it."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    worker = tmp_path / "lane-obs"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("clean-obs\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "clean edit")
    clean_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"

    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    for i in range(1, 10):
        hid = f"h-ok-{i}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": base_sha, "base": base_sha,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
    handoffs["h-obs-rej"] = {
        "id": "h-obs-rej", "state": "rejected", "base_sha": base_sha, "head_sha": clean_sha,
        "commits": [clean_sha], "reject_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 10, "created_at": 10.0,
    }
    records.append({
        "at": 110.0, "handoff": "h-obs-rej", "head_sha": clean_sha, "base": base_sha,
        "members": ["h-obs-rej"], "solo": True, "verdict": "fail", "reason": "check",
        "label": "plan",
    })
    integrate.write_ledger(state, records)

    before = integrate.compare(records, handoffs)
    assert before["passes"] is False
    assert any(d["handoff"] == "h-obs-rej" and d["result"] == "unresolved" for d in before["disagreements"])

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    ns = type("Args", (), {"worktree": wt})()
    assert integrate._step(ns, state, primary) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["mode"] == "shadow"
    assert len(out["observations"]) == 1
    assert out["observations"][0]["handoff"] == "h-obs-rej"
    assert out["observations"][0]["verdict"] == "land"
    assert out["observations"][0]["supersedes"] == 110.0
    # Corrected verifier landed while runner rejected -> real disagreement, still blocks live promotion!
    after = integrate.compare(integrate.read_ledger(state)[0], handoffs)
    assert after["passes"] is False
    assert any(d["handoff"] == "h-obs-rej" and d["result"] == "disagree" for d in after["disagreements"])


def test_ordinary_shadow_inconclusive_batch_does_not_exhaust_terminal_replay(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """5 inconclusive ready-batch observations (without `replay: True`) on base B must not exhaust
    REPLAY_MAX_ATTEMPTS when the handoff later becomes terminal on base B."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    worker = tmp_path / "lane-ord"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("ord-clean\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "ord edit")
    ord_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"
    now = time.time()

    handoffs = {
        "h-ord": {
            "id": "h-ord", "state": "rejected", "base_sha": base_sha, "head_sha": ord_sha,
            "commits": [ord_sha], "reject_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": 1, "created_at": 1.0,
        },
    }
    records = [
        {"at": 100.0, "handoff": "h-ord", "head_sha": ord_sha, "base": "a" * 40,
         "members": ["h-ord"], "solo": True, "verdict": "land", "reason": "checks green"},
    ]
    for i in range(integrate.REPLAY_MAX_ATTEMPTS):
        records.append({
            "at": now - 5.0 + i * 0.1, "handoff": "h-ord", "head_sha": ord_sha, "base": base_sha,
            "members": ["h-ord", "h-other"], "solo": False, "verdict": "inconclusive",
            "reason": "the check budget ran out", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
        })
    integrate.write_ledger(state, records)

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(
        integrate, "_compare",
        lambda st, r, locked=True, handoffs=None: integrate.compare(integrate.read_ledger(st)[0], handoffs or {}),
    )
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    ns = type("Args", (), {"worktree": wt})()
    assert integrate._step(ns, state, primary) == 0
    out = json.loads(capsys.readouterr().out)
    assert "replay_backoff" not in out
    assert len(out["observations"]) == 1 and out["observations"][0]["handoff"] == "h-ord"
    assert out["observations"][0]["replay"] is True


def test_final_lease_renewal_contention_clears_lease_and_propagates_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """If a live call succeeds after initial lease publication, and the final `publish_lease()`
    renewal raises `BusContention`, `lease()` must clear `live.json` immediately and propagate
    `BusContention` rather than leaving ownership active."""
    _init_bus_repo(tmp_path, monkeypatch)
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)

    orig_bus_lock = lanes.bus_lock
    contend_next = False

    def _contend_on_renewal(*a, **kw):
        if contend_next:
            raise lanes.BusContention("simulated bus lock timeout on final renewal")
        return orig_bus_lock(*a, **kw)

    monkeypatch.setattr(lanes, "bus_lock", _contend_on_renewal)
    with pytest.raises(lanes.BusContention, match="final renewal"):
        with integrate.lease(state) as held:
            held.set(True)
            assert lanes.integrator_live() is True
            contend_next = True
    assert not (state / lanes.INTEGRATOR_LEASE).exists()
    assert lanes.integrator_live() is False


def test_pre_repair_compare_cache_invalidated_by_verifier_rev_in_key(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture,
):
    """A compare-cache.json written under the old key (without verifier_rev) claiming passes=True
    for 9 agreements + 1 rev-1 plan failure must be invalidated by the real `_compare()` and
    `_step()` paths, keeping shadow mode and scheduling forced re-evaluation."""
    import hashlib

    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    base_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    worker = tmp_path / "lane-upg"
    _git(primary, "worktree", "add", "--detach", "-q", str(worker), base_sha)
    (worker / "docs" / "a.md").write_text("upg-clean\n", encoding="utf-8")
    _git(worker, "add", "docs/a.md")
    _git(worker, "commit", "-qm", "upg edit")
    upg_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    wt = tmp_path / "integrator-wt"

    handoffs: dict[str, dict] = {}
    records: list[dict] = []
    for i in range(1, 10):
        hid = f"h-ok-{i}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "base_sha": base_sha, "head_sha": base_sha,
            "commits": [base_sha], "pre_integration_main_sha": base_sha,
            "todo_file": "todo/t.md", "section": i, "created_at": float(i),
        }
        records.append({
            "at": 100.0 + i, "handoff": hid, "head_sha": base_sha, "base": base_sha,
            "members": [hid], "solo": True, "verdict": "land", "reason": "checks green",
        })
    handoffs["h-obs-rej"] = {
        "id": "h-obs-rej", "state": "rejected", "base_sha": base_sha, "head_sha": upg_sha,
        "commits": [upg_sha], "reject_main_sha": base_sha,
        "todo_file": "todo/t.md", "section": 10, "created_at": 10.0,
    }
    records.append({
        "at": 110.0, "handoff": "h-obs-rej", "head_sha": upg_sha, "base": base_sha,
        "members": ["h-obs-rej"], "solo": True, "verdict": "fail", "reason": "check",
        "label": "plan",
    })
    integrate.write_ledger(state, records)

    # Seed pre-repair compare-cache.json using the OLD key (no verifier_rev) claiming passes=True.
    old_key = hashlib.sha256(
        json.dumps({"obs": records, "bad": 0, "handoffs": handoffs, "tip": base_sha},
                   sort_keys=True, default=str).encode("utf-8")
    ).hexdigest()
    (state / "compare-cache.json").write_text(
        json.dumps({"key": old_key, "rec": {"passes": True, "counted": 10, "needed": 10,
                                            "disagreements": [], "rows": []}}),
        encoding="utf-8",
    )

    monkeypatch.setattr(integrate, "read_handoffs", lambda r: handoffs)
    monkeypatch.setattr(integrate.Lander, "recheck", lambda self: [])
    # Joint switchover requires integration-read replay approval in .conclave/mechanics.json.
    ev_ir = primary / "scripts" / "overnight" / "replay" / "mechanics" / "integration-read@anthropic-claude-sonnet-5-5.json"
    ev_ir.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_ir, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=primary, pair="anthropic/claude-sonnet-5-5",
    )
    monkeypatch.setattr(integrate, "published_tip", lambda r: base_sha)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda *a, **kw: (set(), {}))
    monkeypatch.setattr(integrate, "sandbox_argv", lambda *a, **kw: [])
    monkeypatch.setattr(
        integrate.verify_tier, "_run_group",
        lambda argv, cwd, timeout=60, env=None, pass_fds=(): subprocess.CompletedProcess(
            argv, 0, json.dumps({"exit": 0, "label": "verify-lint", "state": "complete"}) + "\n", "",
        ),
    )
    monkeypatch.setattr(
        integrate.Cycle, "plan",
        lambda self, paths, pfile="<p>": [{"label": "lint", "argv": ["true"], "heavy": False}],
    )

    # Real _compare() and real _step() MUST invalidate the stale pre-repair cache, stay in shadow,
    # and run forced re-evaluation for h-obs-rej!
    ns = type("Args", (), {"worktree": wt})()
    assert integrate._step(ns, state, primary) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["mode"] == "shadow"
    assert len(out["observations"]) == 1
    assert out["observations"][0]["handoff"] == "h-obs-rej"
    assert out["observations"][0]["supersedes"] == 110.0


def test_restore_generated_check_outputs_cleans_coverage_and_reports_real_dirt(tmp_path: Path):
    """Passing checks (e.g. scripts/test.sh -> test-coverage.sh) rewrite docs/test-coverage/coverage.{md,json};
    _restore_generated_check_outputs restores those pure generated files cleanly while non-generated edits and
    unexpected ignored files still fail tree_dirty with exact path diagnostics."""
    repo = tmp_path / "repo"
    repo.mkdir()
    _git(repo, "init", "-b", "main")
    _git(repo, "config", "user.email", "test@example.com")
    _git(repo, "config", "user.name", "Test")
    (repo / ".gitignore").write_text(".claude/state/*\n.claude/overnight/\nsrc/stray.c\n", encoding="utf-8")
    (repo / "docs" / "test-coverage").mkdir(parents=True)
    (repo / "docs" / "test-coverage" / "coverage.json").write_text('{"n": 1}\n', encoding="utf-8")
    (repo / "docs" / "test-coverage" / "coverage.md").write_text("# cov 1\n", encoding="utf-8")
    (repo / "src").mkdir()
    (repo / "src" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
    _git(repo, "add", ".")
    _git(repo, "commit", "-qm", "init")
    head = _git(repo, "rev-parse", "HEAD").stdout.strip()

    # 1) Pure generated coverage files rewritten during a check -> restored cleanly.
    (repo / "docs" / "test-coverage" / "coverage.json").write_text('{"n": 2}\n', encoding="utf-8")
    (repo / "docs" / "test-coverage" / "coverage.md").write_text("# cov 2\n", encoding="utf-8")
    assert integrate.tree_dirty(repo, head) is True
    integrate._restore_generated_check_outputs(repo, head)
    assert integrate.tree_dirty_detail(repo, head) == ""
    assert (repo / "docs" / "test-coverage" / "coverage.json").read_text(encoding="utf-8") == '{"n": 1}\n'

    # 2) Non-generated tracked change is NOT restored and reports the exact modified path.
    (repo / "src" / "a.c").write_text("int a = 2;\n", encoding="utf-8")
    integrate._restore_generated_check_outputs(repo, head)
    detail = integrate.tree_dirty_detail(repo, head)
    assert "src/a.c" in detail
    _git(repo, "checkout", "HEAD", "--", "src/a.c")

    # 3) Git-ignored harness hook state under .claude/state/ and .claude/overnight/ is allowed.
    (repo / ".claude" / "state").mkdir(parents=True)
    (repo / ".claude" / "overnight").mkdir(parents=True)
    (repo / ".claude" / "state" / "session.json").write_text("{}\n", encoding="utf-8")
    (repo / ".claude" / "state" / "advisory-budget.json").write_text("{}\n", encoding="utf-8")
    (repo / ".claude" / "state" / "offload-events.jsonl").write_text("{}\n", encoding="utf-8")
    (repo / ".claude" / "overnight" / "trace.log").write_text("ok\n", encoding="utf-8")
    assert integrate.tree_dirty_detail(repo, head) == ""

    # 4) Unexpected ignored source file under src/ still triggers tree_dirty with its exact path.
    (repo / "src" / "stray.c").write_text("int stray = 1;\n", encoding="utf-8")
    ign_detail = integrate.tree_dirty_detail(repo, head)
    assert "src/stray.c" in ign_detail
