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
              "CLAUDE_CODE_SESSION_ID", "ANTIGRAVITY_CONVERSATION_ID"):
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

    cyc = integrate.Cycle(primary, wt, state, sandbox=[], runner=_fake_runner)
    cyc.plan = lambda paths, pfile: [{"label": "lint", "argv": ["true"], "heavy": False}]
    made = cyc.run([h_good, h_bad])
    by_id = {o["handoff"]: o for o in made}
    assert by_id["H-BAD"]["verdict"] == "fail"
    assert by_id["H-GOOD"]["verdict"] == "land"


def test_shadow_plan_skips_derived_plan_check_for_todo_edits_while_live_keeps_it(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
):
    """Unstamped shadow cycles skip the derived `plan` check when a worker handoff edits a TODO
    file (since workers cannot edit protected plan files), keep `plan` for non-TODO paths, and
    `Live` (which runs `todo-plan.py --sync` during stamp) always keeps `plan`."""
    env = _init_bus_repo(tmp_path, monkeypatch)
    primary = env["primary"]
    wt = tmp_path / "integrator-wt"
    state = integrate.state_dir()
    state.mkdir(parents=True, exist_ok=True)
    integrate.ensure_worktree(primary, wt, _git(primary, "rev-parse", "HEAD").stdout.strip())

    cyc = integrate.Cycle(primary, wt, state, sandbox=[])
    todo_labels = [c["label"] for c in cyc.plan(["todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md"])]
    assert "plan" not in todo_labels
    assert "lint" in todo_labels and "site" in todo_labels

    docs_labels = [c["label"] for c in cyc.plan(["docs/a.md"])]
    assert "plan" in docs_labels

    live = integrate.Live(primary, wt, state, sandbox=[])
    live_labels = [c["label"] for c in live.plan(["todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md"])]
    assert "plan" in live_labels
