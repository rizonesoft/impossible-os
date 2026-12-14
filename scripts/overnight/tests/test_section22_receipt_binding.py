#!/usr/bin/env python3
"""Regression tests for receipt binding, canonical TODO paths,
read-only early plan cap check, failed spend lookup, and copied-checkout manifest readers."""

from __future__ import annotations

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
SCRIPTS = REPO / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

import lane_bus
import review_gates
import review_pin
import review_spawn


def _git(cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    return subprocess.run(
        ["git", *args], cwd=cwd, env=env, capture_output=True, text=True, check=True,
    )


def _init_repo_with_worker(tmp_path: Path) -> dict[str, Path]:
    primary = tmp_path / "primary"
    primary.mkdir()
    _git(primary, "init", "-b", "main")
    _git(primary, "config", "user.email", "t@example.com")
    _git(primary, "config", "user.name", "Test")
    (primary / ".conclave").mkdir()
    (primary / "scripts").mkdir()
    (primary / ".conclave" / "lanes.toml").write_text(
        'stale_secs = 180\ngenerated = ["COUNT.md", "README.md"]\n\n'
        '[lane.main]\nengine = "agy"\nmodel = "gemini-4-neon-medium"\nworktree = "."\n'
        'output = "commits"\npaths = []\nlimits = {}\nrole = "orchestrator"\n\n'
        '[lane.lane-1]\nengine = "agy"\nmodel = "gemini-4-neon-medium"\nworktree = "../worker"\n'
        'output = "commits"\npaths = []\nlimits = {}\nrole = "worker"\n',
        encoding="utf-8",
    )
    (primary / ".conclave" / "reviewers.toml").write_text(
        'version = 1\npass_cap = 2\nclosing_cap = 1\ndeep_pass_cap = 2\n'
        '[reviewers.astra]\nmodel = "gpt-6.3-astra"\nschedule = "four-pass"\n',
        encoding="utf-8",
    )
    todo_dir = primary / "todo" / "02-kernel-core"
    todo_dir.mkdir(parents=True)
    todo_path = todo_dir / "TODO-01-sched.md"
    todo_path.write_text(
        "# TODO-01\n\n## 1. Test section\n\n- [ ] Do thing\n",
        encoding="utf-8",
    )
    (primary / "src").mkdir()
    (primary / "src" / "a.c").write_text("int a(void) { return 1; }\n", encoding="utf-8")
    _git(primary, "add", ".")
    _git(primary, "commit", "-qm", "init")
    worker = tmp_path / "worker"
    _git(primary, "worktree", "add", "-b", "lane/lane-1", str(worker), "HEAD")
    state = tmp_path / "state"
    state.mkdir()
    return {"primary": primary, "worker": worker, "state": state}


def _bus_env(state: Path, primary: Path) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "GIT_"))}
    env["XDG_STATE_HOME"] = str(state)
    env["IMPOSSIBLE_OS_PRIMARY_ROOT"] = str(primary)
    return env


def _bus(primary: Path, state: Path, *args: str, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPTS / "lane_bus.py"), "--repo-root", str(primary), *args],
        cwd=cwd or primary,
        env=_bus_env(state, primary),
        capture_output=True,
        text=True,
        timeout=30,
    )


def _write_receipt(reviews: Path, *, name: str, todo: str, section: int, kind: str,
                   head: str, base: str, body: str, done_rc: str | None = "0",
                   job_id: str | None = None, log_override: str | None = None) -> dict:
    reviews.mkdir(parents=True, exist_ok=True)
    log_path = reviews / name
    header = "# Codex Adversarial Review\n\n" if "# Codex Adversarial Review" not in body else ""
    footer = "Turn completed (rc=0)\n" if "Turn completed" not in body else ""
    log_path.write_text(header + body + footer, encoding="utf-8")
    if done_rc is not None:
        (reviews / f"{name}.done").write_text(f"{done_rc}\n", encoding="utf-8")
    row = {
        "ts": 1700000000,
        "kind": kind,
        "todo": todo,
        "section": section,
        "jobId": job_id or f"job-{name}",
        "head": head,
        "base": base,
        "prompt_sha256": "a" * 64,
        "rc": 0,
        "pass_checked": True,
        "highest": "none" if "HIGHEST: none" in body else "P2",
        "route": "codex-dispatch.sh",
        "done_file": True,
        "logFile": log_override or str(log_path),
    }
    return row


# ---------------------------------------------------------------------------- 1. Canonical TODO spellings

@pytest.mark.parametrize("spelling,ok", [
    ("todo/02-kernel-core/TODO-01-sched.md", True),
    ("todo/a.md", True),
    ("todo/./02-kernel-core/TODO-01-sched.md", False),
    ("./todo/02-kernel-core/TODO-01-sched.md", False),
    ("todo/02-kernel-core//TODO-01-sched.md", False),
    ("todo/02-kernel-core/../02-kernel-core/TODO-01-sched.md", False),
    ("todo/02-kernel-core/TODO-01-sched.md/", False),
    ("todo/a,b.md", False),
    ("todo/a:b.md", False),
])
def test_review_prompt_todo_canonical_validation(spelling: str, ok: bool):
    lib = SCRIPTS / "lib" / "review-prompt.sh"
    line = f"[review-kind: round] {spelling} section 1"
    r = subprocess.run(
        ["bash", "-c", f'. "{lib}"; p="$(review_prompt_todo_path "$1")"; printf "%s\\n" "$p"; review_prompt_todo_is_canonical "$p"', "_", line],
        capture_output=True, text=True,
    )
    assert r.stdout.strip() == spelling
    assert (r.returncode == 0) is ok


def test_malformed_first_todo_does_not_skip_to_second_todo(tmp_path: Path):
    lib = SCRIPTS / "lib" / "review-prompt.sh"
    cases = (
        ("[review-kind: round] todo/a,b.md section 1 compare todo/other.md section 2", "todo/a,b.md"),
        ("[review-kind: round] todo/a b.md section 1 compare todo/other.md section 2", "todo/a"),
        ("[review-kind: round] todo /a.md section 1 compare todo/other.md section 2", "todo"),
        ("[review-kind: round]todo /a.md section 1 compare todo/other.md section 2", "]todo"),
        ("[review-kind: round]todo/x.md section 1", "]todo/x.md"),
    )
    for line, want_tok in cases:
        r = subprocess.run(
            ["bash", "-c", f'. "{lib}"; p="$(review_prompt_todo_path "$1")"; printf "%s\\n" "$p"; review_prompt_todo_is_canonical "$p"', "_", line],
            capture_output=True, text=True,
        )
        assert r.stdout.strip() == want_tok
        assert r.returncode != 0
    # Direct and broker dispatchers must refuse comma-in-path, whitespace-split, and glued-marker TODOs.
    env_dirs = _init_repo_with_worker(tmp_path)
    primary, worker, state = env_dirs["primary"], env_dirs["worker"], env_dirs["state"]
    for prompt in (
        cases[0][0],
        cases[1][0],
        cases[2][0],
        cases[3][0],
        cases[4][0],
        "[review-kind: round] todo/a,b.md section 1",
    ):
        r_direct = subprocess.run(
            ["bash", str(SCRIPTS / "codex-dispatch.sh"), prompt],
            cwd=worker, env=_bus_env(state, primary), capture_output=True, text=True, timeout=30,
        )
        assert r_direct.returncode == 2 and "canonical" in r_direct.stderr
        r_fd, w_fd = os.pipe()
        try:
            env = _bus_env(state, primary)
            env["REVIEW_BROKER_HANDOFF_FD"] = str(w_fd)
            env["BROKER_STAMP"] = "20261214-000001"
            env["BROKER_ID"] = "998"
            env["CODEX_OUTAGE_OVERRIDE"] = "1"
            r_broker = subprocess.run(
                ["bash", str(SCRIPTS / "overnight" / "review-broker-codex-dispatch.sh"), prompt],
                cwd=worker, env=env, pass_fds=(w_fd,), capture_output=True, text=True, timeout=30,
            )
        finally:
            os.close(r_fd)
            os.close(w_fd)
        assert r_broker.returncode == 2 and (
            "canonical" in r_broker.stderr or "first nonblank prompt line" in r_broker.stderr
        ), r_broker.stderr
    assert not (worker / ".claude" / "overnight" / "reviews" / "manifest.jsonl").exists()


def test_noncanonical_todo_rejected_by_review_admit_and_dispatchers(tmp_path: Path):
    env_dirs = _init_repo_with_worker(tmp_path)
    primary, worker, state = env_dirs["primary"], env_dirs["worker"], env_dirs["state"]
    dotted = "todo/./02-kernel-core/TODO-01-sched.md"

    # 1. lane_bus.py review-admit refuses noncanonical spelling with exit 2 (never returns 0).
    r_admit = _bus(primary, state, "review-admit", dotted, "1", cwd=worker)
    assert r_admit.returncode == 2 and "invalid todo path" in r_admit.stderr

    # 2. Direct codex-dispatch.sh refuses before locking/admission/receipts.
    r_direct = subprocess.run(
        ["bash", str(SCRIPTS / "codex-dispatch.sh"), f"[review-kind: round] {dotted} section 1"],
        cwd=worker, env=_bus_env(state, primary), capture_output=True, text=True, timeout=30,
    )
    assert r_direct.returncode == 2 and "canonical" in r_direct.stderr
    assert not (worker / ".claude" / "overnight" / "reviews" / "manifest.jsonl").exists()

    # 3. Broker review-broker-codex-dispatch.sh refuses before registration or .hold lock.
    r_fd, w_fd = os.pipe()
    try:
        env = _bus_env(state, primary)
        env["REVIEW_BROKER_HANDOFF_FD"] = str(w_fd)
        env["BROKER_STAMP"] = "20261214-000000"
        env["BROKER_ID"] = "999"
        env["CODEX_OUTAGE_OVERRIDE"] = "1"
        r_broker = subprocess.run(
            ["bash", str(SCRIPTS / "overnight" / "review-broker-codex-dispatch.sh"),
             f"[review-kind: round] {dotted} section 1"],
            cwd=worker, env=env, pass_fds=(w_fd,), capture_output=True, text=True, timeout=30,
        )
    finally:
        os.close(r_fd)
        os.close(w_fd)
    assert r_broker.returncode == 2 and "canonical" in r_broker.stderr
    assert not (worker / ".claude" / "overnight" / "reviews" / "manifest.jsonl").exists()


# ---------------------------------------------------------------------------- 2. Failed spend lookup on handoff

def test_failed_spend_lookup_raises_bus_retry_and_publishes_no_handoff(tmp_path: Path, monkeypatch):
    """Build a genuinely capped worker with a complete chain (bound to fixture pass_cap=2, closing_cap=1),
    inject a spend read failure through real lane_bus.cmd_handoff, assert BusRetry (exit 75), unchanged claim
    ownership, and no published handoff, then verify the capped control hands off plan-only (review_carry=False)."""
    import lanes as lanes_mod

    env_dirs = _init_repo_with_worker(tmp_path)
    primary, worker, state = env_dirs["primary"], env_dirs["worker"], env_dirs["state"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"

    assert _bus(primary, state, "claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    base = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 2; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "worker change")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()
    head_tree = lane_bus._clean_index_name(worker, head)
    clean_work = review_pin.CLEAN_WORKTREE

    reviews = worker / ".claude" / "overnight" / "reviews"
    manifest = reviews / "manifest.jsonl"
    # 4 completed passes >= fixture pass_cap (2) + closing_cap (1), so the worker is genuinely capped!
    rows = [
        _write_receipt(reviews, name="1-plan.out", todo=todo, section=1, kind="plan",
                       head=base, base=base, body="LENS plan: clean\nHIGHEST: none\n"),
        {**_write_receipt(reviews, name="2-round.out", todo=todo, section=1, kind="round",
                          head=head, base=base, body="LENS round: clean\nHIGHEST: none\n"),
         "index_tree": head_tree, "worktree_sha256": clean_work},
        {**_write_receipt(reviews, name="3-perf.out", todo=todo, section=1, kind="performance",
                          head=head, base=base, body="LENS performance: clean\nHIGHEST: none\n"),
         "index_tree": head_tree, "worktree_sha256": clean_work},
        {**_write_receipt(reviews, name="4-comp.out", todo=todo, section=1, kind="completion",
                          head=head, base=base, body="LENS completion: clean\nHIGHEST: none\n"),
         "index_tree": head_tree, "worktree_sha256": clean_work},
    ]
    manifest.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")

    # Bind review_pin.load_pin to a valid fixture reviewers.toml with pass_cap=2, closing_cap=1.
    real_pin_text = (REPO / ".conclave" / "reviewers.toml").read_text(encoding="utf-8")
    fixture_pin_path = primary / ".conclave" / "reviewers.toml"
    fixture_pin_path.write_text(
        real_pin_text.replace("pass_cap = 20", "pass_cap = 4").replace("closing_cap = 3", "closing_cap = 1"),
        encoding="utf-8",
    )
    orig_load_pin = review_pin.load_pin

    def _bind_env() -> None:
        monkeypatch.chdir(worker)
        for k in list(os.environ):
            # The harness boundary stays: without it the caller walk climbs past the harness to whoever ran the
            # suites (a manual lane's push names that lane, and every worker call is refused as its own).
            if k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_")) and k != lanes_mod.TEST_BOUNDARY_ENV:
                monkeypatch.delenv(k, raising=False)
        monkeypatch.setenv("XDG_STATE_HOME", str(state))
        monkeypatch.setenv("IMPOSSIBLE_OS_PRIMARY_ROOT", str(primary))
        monkeypatch.setattr(lanes_mod, "LIFE_ROOT", primary)
        monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
        monkeypatch.setattr(review_pin, "load_pin", lambda p=fixture_pin_path: orig_load_pin(p))

    _bind_env()
    # Confirm real spend reaches the fixture cap before injecting the spend failure.
    assert review_pin.spent_passes(manifest, todo, 1) >= review_pin.load_pin()["pass_cap"]

    args = lane_bus.build_parser().parse_args([
        "handoff", "lane-1", "--base", base, "--head", head,
        "--astra-receipts", ",".join(r["jobId"] for r in rows),
        "--summary", "capped chain",
    ])

    def boom(*_a, **_kw):
        raise review_pin.Refused("simulated spend read failure")

    # 1. With spend lookup failing -> BusRetry (exit 75), claim stays claimed, no handoff published.
    monkeypatch.setattr(review_pin, "spent_passes_in", boom)
    with pytest.raises(lane_bus.BusRetry) as ei:
        lane_bus.cmd_handoff(args, primary)
    assert ei.value.code == 75
    assert "review spend" in str(ei.value)
    claims_file = state / "impossible-os" / "lanes" / "bus" / "claims.json"
    ckey = f"{todo} \u00a71"
    cinfo = json.loads(claims_file.read_text(encoding="utf-8"))["claims"][ckey]
    assert cinfo["owner"] == "lane-1" and cinfo["state"] == "claimed"
    handoffs_file = state / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    if handoffs_file.exists():
        assert json.loads(handoffs_file.read_text(encoding="utf-8")).get("handoffs", {}) == {}

    # 2. Transient manifest substitution during spent_passes_in (swap to plan-only manifest and restore):
    #    because _spend evaluates the immutable initial section_rows snapshot without reopening manifest,
    #    the capped worker STILL computes its true spend and hands off plan-only (review_carry=False).
    monkeypatch.undo()
    _bind_env()
    manifest_backup = manifest.read_bytes()
    plan_only = (json.dumps(rows[0]) + "\n").encode("utf-8")
    orig_spent_in = review_pin.spent_passes_in

    def swap_during_spend(*a, **kw):
        manifest.write_bytes(plan_only)
        try:
            return orig_spent_in(*a, **kw)
        finally:
            manifest.write_bytes(manifest_backup)

    monkeypatch.setattr(review_pin, "spent_passes_in", swap_during_spend)
    assert lane_bus.cmd_handoff(args, primary) == 0
    ho_all = json.loads(handoffs_file.read_text(encoding="utf-8"))["handoffs"]
    assert len(ho_all) == 1
    ho = next(iter(ho_all.values()))
    assert ho["review_carry"] is False and ho["state"] == "ready"

    # 3. Single-pass receipt selection: if a newer blocking round is present in the initial manifest,
    #    temporarily removing it on disk during newest_receipts_in still sees the frozen blocking round
    #    and refuses carry (never selects the older clean round).
    blocking_row = {
        **_write_receipt(reviews, name="5-blocking-round.out", todo=todo, section=1, kind="round",
                         head=head, base=base,
                         body="- [high] P2: Blocker (src/a.c:1)\n  Recommendation: Fix.\nHIGHEST: P2\n"),
        "index_tree": head_tree, "worktree_sha256": clean_work,
    }
    full_with_blocker = (manifest_backup.decode("utf-8") + json.dumps(blocking_row) + "\n").encode("utf-8")
    manifest.write_bytes(full_with_blocker)
    orig_newest_in = review_pin.newest_receipts_in

    def hide_blocker_on_disk(*a, **kw):
        manifest.write_bytes(manifest_backup)
        try:
            return orig_newest_in(*a, **kw)
        finally:
            manifest.write_bytes(full_with_blocker)

    monkeypatch.setattr(review_pin, "newest_receipts_in", hide_blocker_on_disk)
    # Use uncapped pin (pass_cap=20) so a clean chain WOULD carry, proving the blocking round is enforced!
    monkeypatch.setattr(review_pin, "load_pin", lambda p=REPO / ".conclave" / "reviewers.toml": orig_load_pin(p))
    with pytest.raises(lane_bus.BusError, match="blocking|severity|P2"):
        lane_bus._validate_astra_receipts(
            worker, todo, 1, base, head, [r["jobId"] for r in rows], claim_base=base,
        )


# ---------------------------------------------------------------------------- 3. Exhausted worker plan retry after handoff

def test_exhausted_handed_off_worker_plan_retry_leaves_todo_byte_identical(tmp_path: Path):
    env_dirs = _init_repo_with_worker(tmp_path)
    primary, worker, state = env_dirs["primary"], env_dirs["worker"], env_dirs["state"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"

    assert _bus(primary, state, "claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    base = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 3; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "worker change")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()

    # Populate enough completed passes in worker's manifest to exhaust pass_cap + closing_cap
    # (real repo pin is pass_cap=20, closing_cap=3 -> 24 passes exhausts it), with a P2 finding
    # that file_findings --cap would file into the TODO if it were allowed to run.
    reviews = worker / ".claude" / "overnight" / "reviews"
    manifest = reviews / "manifest.jsonl"
    rows = []
    for i in range(25):
        rows.append(_write_receipt(
            reviews,
            name=f"{i:02d}-round.out",
            todo=todo,
            section=1,
            kind="round",
            head=head,
            base=base,
            body="- [high] P2: Unresolved issue (src/a.c:1)\n  Recommendation: Fix it.\nHIGHEST: P2\n",
        ))
    manifest.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")

    # Mark claim as handed off ('ready') on the bus.
    claims_file = state / "impossible-os" / "lanes" / "bus" / "claims.json"
    cdata = json.loads(claims_file.read_text(encoding="utf-8"))
    ckey = f"{todo} \u00a71"
    cdata["claims"][ckey]["state"] = "ready"
    claims_file.write_text(json.dumps(cdata), encoding="utf-8")

    # Copy the real dispatcher + helpers into primary/scripts so lane_bus.py resolves primary as repo_root.
    (primary / "scripts" / "lib").mkdir(parents=True, exist_ok=True)
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in (
        "scripts/codex-dispatch.sh",
        "scripts/lib/review-prompt.sh",
        "scripts/lib/pass-dir.sh",
        "scripts/lane_bus.py",
        "scripts/lanes.py",
        "scripts/lane_registry.py",
        "scripts/review_pin.py",
        "scripts/review_gates.py",
        "scripts/review_spawn.py",
        "scripts/review_candidate.py",
        "scripts/review_scope.py",
        "scripts/mechanics.py",
        "scripts/overnight/verify_tier.py",
        "scripts/overnight/review_owed.py",
        "scripts/overnight/review_result.py",
        "scripts/overnight/manifest-line.py",
    ):
        shutil.copy(REPO / rel, primary / rel)
    (primary / "scripts" / "codex-dispatch.sh").chmod(0o755)
    # Match real reviewers.toml so review_pin loads cleanly from primary.
    shutil.copy(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    shutil.copy(REPO / ".conclave" / "reviewers.toml", worker / ".conclave" / "reviewers.toml")

    todo_bytes_before = (worker / todo).read_bytes()
    env = _bus_env(state, primary)
    env["CODEX_REVIEWS_DIR"] = str(reviews)
    r = subprocess.run(
        ["bash", str(primary / "scripts" / "codex-dispatch.sh"), f"[review-kind: plan] {todo} section 1"],
        cwd=worker, env=env, capture_output=True, text=True, timeout=60,
    )
    assert r.returncode == 2
    assert "handed off" in (r.stdout + r.stderr)
    assert (worker / todo).read_bytes() == todo_bytes_before


# ---------------------------------------------------------------------------- 4. Copied checkout prefers its own status

def _setup_copied_checkout(tmp_path: Path, *, old_done: str, new_done: str, body: str) -> tuple[Path, Path, Path, str]:
    old_root = tmp_path / "old-checkout"
    new_root = tmp_path / "new-checkout"
    old_reviews = old_root / review_pin.REVIEWS_TAIL
    new_reviews = new_root / review_pin.REVIEWS_TAIL
    old_reviews.mkdir(parents=True)
    new_reviews.mkdir(parents=True)

    fname = "20261214-010101-1-round-direct.out"
    (old_reviews / fname).write_text(body, encoding="utf-8")
    (old_reviews / f"{fname}.done").write_text(f"{old_done}\n", encoding="utf-8")
    (new_reviews / fname).write_text(body, encoding="utf-8")
    (new_reviews / f"{fname}.done").write_text(f"{new_done}\n", encoding="utf-8")

    todo = "todo/02-kernel-core/TODO-01-sched.md"
    row = {
        "ts": 1700000100,
        "kind": "round",
        "todo": todo,
        "section": 1,
        "jobId": "job-copy-1",
        "head": "a" * 40,
        "base": "b" * 40,
        "rc": 0,
        "pass_checked": True,
        "highest": "P2",
        "route": "codex-dispatch.sh",
        "done_file": True,
        "logFile": str(old_reviews / fname),  # still points at old checkout!
    }
    manifest = new_reviews / "manifest.jsonl"
    manifest.write_text(json.dumps(row) + "\n", encoding="utf-8")
    return old_root, new_root, manifest, todo


def test_copied_checkout_prefers_own_status_across_all_readers(tmp_path: Path, monkeypatch):
    body = "- [high] P2: Real finding (src/a.c:1)\n  Recommendation: Fix it.\nHIGHEST: P2\n"

    # Direction A: old failed (1), copied succeeded (0) -> all readers count the copied pass.
    _, new_a, manifest_a, todo = _setup_copied_checkout(tmp_path / "a", old_done="1", new_done="0", body=body)
    monkeypatch.setattr(review_pin, "REPO", new_a)
    review_gates._SECTION_ROWS.clear()

    assert review_pin.spent_passes(manifest_a, todo, 1) == 1
    found_a, clean_a = review_pin.newest_receipts(manifest_a, todo, 1, ("round",), checked=True)
    assert "round" in found_a and clean_a is True
    assert review_pin.section_chain(manifest_a, todo, 1) == (None, 1, "P2")
    # review_spawn._receipts & cap_findings
    spawn_rows = review_spawn._receipts(manifest_a, todo, 1)
    assert len(spawn_rows) == 1 and str(new_a) in spawn_rows[0]["logFile"]
    # review_gates.section_receipts (cache miss + cache hit)
    g1 = review_gates.section_receipts(manifest_a, todo, 1)
    g2 = review_gates.section_receipts(manifest_a, todo, 1)
    assert len(g1) == 1 and g1[0]["_complete"] is True and str(new_a) in g1[0]["logFile"]
    assert len(g2) == 1 and g2[0]["_complete"] is True and str(new_a) in g2[0]["logFile"]

    # Direction B: old succeeded (0), copied failed (1) -> all readers reject the copied pass.
    _, new_b, manifest_b, _ = _setup_copied_checkout(tmp_path / "b", old_done="0", new_done="1", body=body)
    monkeypatch.setattr(review_pin, "REPO", new_b)
    review_gates._SECTION_ROWS.clear()

    assert review_pin.spent_passes(manifest_b, todo, 1) == 0
    found_b, _ = review_pin.newest_receipts(manifest_b, todo, 1, ("round",), checked=True)
    assert "round" not in found_b
    assert review_pin.section_chain(manifest_b, todo, 1) == (None, 0, None)
    assert review_spawn._receipts(manifest_b, todo, 1) == []
    gb1 = review_gates.section_receipts(manifest_b, todo, 1)
    gb2 = review_gates.section_receipts(manifest_b, todo, 1)
    assert len(gb1) == 1 and gb1[0]["_complete"] is False and str(new_b) in gb1[0]["logFile"]
    assert len(gb2) == 1 and gb2[0]["_complete"] is False and str(new_b) in gb2[0]["logFile"]


# ---------------------------------------------------------------------------- 5. Missing local transcript, envelope, outage, legacy gate, and copied main import

def test_missing_local_transcript_never_falls_back_to_old_or_reader_checkout(tmp_path: Path, monkeypatch):
    old_root = tmp_path / "old"
    worker_root = tmp_path / "worker"
    reader_root = tmp_path / "reader"
    old_rev = old_root / review_pin.REVIEWS_TAIL
    worker_rev = worker_root / review_pin.REVIEWS_TAIL
    reader_rev = reader_root / review_pin.REVIEWS_TAIL
    old_rev.mkdir(parents=True)
    worker_rev.mkdir(parents=True)
    reader_rev.mkdir(parents=True)
    fname = "20261214-040404-1-round-direct.out"
    ok_body = "# Codex Adversarial Review\nHIGHEST: none\nTurn completed (rc=0)\n"
    # Both old checkout AND reader REPO have a successful copy, while worker's transcript is absent
    # (and worker's local .done is 1).
    for rev in (old_rev, reader_rev):
        (rev / fname).write_text(ok_body, encoding="utf-8")
        (rev / f"{fname}.done").write_text("0\n", encoding="utf-8")
    (worker_rev / f"{fname}.done").write_text("1\n", encoding="utf-8")
    monkeypatch.setattr(review_pin, "REPO", reader_root)
    manifest = worker_rev / "manifest.jsonl"
    row = {
        "ts": 1700000100, "kind": "round", "todo": "todo/a.md", "section": 1,
        "jobId": "job-missing-local", "head": "a" * 40, "rc": 0, "pass_checked": True,
        "highest": "none", "route": "codex-dispatch.sh", "done_file": True,
        "logFile": str(old_rev / fname),
    }
    manifest.write_text(json.dumps(row) + "\n", encoding="utf-8")
    assert review_pin.resolve_log(str(old_rev / fname), str(worker_root), prefer=True) == str(worker_rev / fname)
    assert review_pin.spent_passes(manifest, "todo/a.md", 1) == 0

    # Creditable legacy receipt (no done_file) with missing worker transcript and matching reader transcript:
    # findings_strict / cap_findings / fix_base must NEVER read the reader checkout's transcript.
    legacy_fname = "20261214-040405-2-round-direct.out"
    (reader_rev / legacy_fname).write_text(
        "# Codex Adversarial Review\n\n- [high] P2: Reader finding (src/r.c:9)\n"
        "  Recommendation: Wrong checkout.\nHIGHEST: P2\nTurn completed (rc=0)\n",
        encoding="utf-8",
    )
    legacy_row = {
        "ts": 1700000200, "kind": "round", "todo": "todo/a.md", "section": 2,
        "jobId": "job-legacy-missing", "head": "b" * 40, "rc": 0, "pass_checked": True,
        "highest": "P2", "route": "codex-dispatch.sh",
        "logFile": str(old_rev / legacy_fname),
    }
    legacy_manifest = worker_rev / "manifest.jsonl"
    legacy_manifest.write_text(json.dumps(legacy_row) + "\n", encoding="utf-8")
    with pytest.raises(review_gates.Indeterminate):
        review_spawn.cap_findings(legacy_manifest, "todo/a.md", 2)
    base_head, base_log = review_pin.fix_base(legacy_manifest, "todo/a.md", 2, "round")
    assert base_log != str(reader_rev / legacy_fname)


def test_review_envelope_and_outage_check_and_legacy_gate_prefer_copied_checkout(tmp_path: Path, monkeypatch):
    # 1. review-envelope.py: pass str(new_root) as positional project arg!
    #    Case A: old succeeded (0), copied failed (1) -> all_clean=False, round crashed with copied logFile.
    old_root = tmp_path / "env-old"
    new_root = tmp_path / "env-new"
    old_rev = old_root / review_pin.REVIEWS_TAIL
    new_rev = new_root / review_pin.REVIEWS_TAIL
    old_rev.mkdir(parents=True)
    new_rev.mkdir(parents=True)
    (new_root / ".conclave").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".conclave" / "reviewers.toml", new_root / ".conclave" / "reviewers.toml")
    fname = "20261214-050505-1-round-direct.out"
    body_ok = "# Codex Adversarial Review\nLENS round: clean\nHIGHEST: none\nTurn completed (rc=0)\n"
    (old_rev / fname).write_text(body_ok, encoding="utf-8")
    (old_rev / f"{fname}.done").write_text("0\n", encoding="utf-8")
    (new_rev / fname).write_text("crashed\nTurn completed (rc=1)\n", encoding="utf-8")
    (new_rev / f"{fname}.done").write_text("1\n", encoding="utf-8")

    manifest = new_rev / "manifest.jsonl"
    now = int(time.time())
    row = {
        "ts": now, "kind": "round", "todo": "todo/a.md", "section": 1,
        "jobId": "job-env-1", "head": "a" * 40, "rc": 0, "pass_checked": True,
        "highest": "none", "route": "codex-dispatch.sh", "done_file": True,
        "logFile": str(old_rev / fname),
    }
    manifest.write_text(json.dumps(row) + "\n", encoding="utf-8")
    r_env = subprocess.run(
        [sys.executable, str(SCRIPTS / "overnight" / "review-envelope.py"),
         str(new_root), "--todo", "todo/a.md", "--section", "1", "--kinds", "round"],
        capture_output=True, text=True, timeout=30,
    )
    data = json.loads(r_env.stdout)
    assert data["all_clean"] is False and "round" in data["crashed"], data
    assert data["kinds"]["round"]["jobId"] == "job-env-1"
    assert str(new_rev / fname) in str(data["kinds"]["round"].get("log", data["kinds"]["round"]))
    #    Case B (inverse): old failed (1), copied succeeded (0) -> all_clean=True!
    (old_rev / fname).write_text("crashed\nTurn completed (rc=1)\n", encoding="utf-8")
    (old_rev / f"{fname}.done").write_text("1\n", encoding="utf-8")
    (new_rev / fname).write_text(body_ok, encoding="utf-8")
    (new_rev / f"{fname}.done").write_text("0\n", encoding="utf-8")
    r_env_ok = subprocess.run(
        [sys.executable, str(SCRIPTS / "overnight" / "review-envelope.py"),
         str(new_root), "--todo", "todo/a.md", "--section", "1", "--kinds", "round"],
        capture_output=True, text=True, timeout=30,
    )
    data_ok = json.loads(r_env_ok.stdout)
    assert data_ok["all_clean"] is True and data_ok["kinds"]["round"]["jobId"] == "job-env-1", data_ok

    # 2. codex-outage-check.py: old has 2 backend outages, copied has 2 clean runs -> allowed (exit 0).
    out_lines = []
    for idx in (1, 2):
        oname = f"20261214-06060{idx}-{idx}-round.out"
        (old_rev / oname).write_text("Codex error: stream disconnected before completion\n", encoding="utf-8")
        (old_rev / f"{oname}.done").write_text("1\n", encoding="utf-8")
        (new_rev / oname).write_text("ok\nTurn completed (rc=0)\n", encoding="utf-8")
        (new_rev / f"{oname}.done").write_text("0\n", encoding="utf-8")
        out_lines.append(json.dumps({"ts": now - 10 + idx, "kind": "round", "logFile": str(old_rev / oname)}))
    out_manifest = new_rev / "manifest.jsonl"
    out_manifest.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
    r_ok = subprocess.run(
        [sys.executable, str(SCRIPTS / "overnight" / "codex-outage-check.py"),
         "--manifest", str(out_manifest), "--now", str(now)],
        capture_output=True, text=True, timeout=30,
    )
    assert r_ok.returncode == 0
    # Inverse: old has 2 clean runs, copied has 2 backend outages -> blocked (exit 75).
    for idx in (1, 2):
        oname = f"20261214-06060{idx}-{idx}-round.out"
        (old_rev / oname).write_text("ok\nTurn completed (rc=0)\n", encoding="utf-8")
        (old_rev / f"{oname}.done").write_text("0\n", encoding="utf-8")
        (new_rev / oname).write_text("Codex error: stream disconnected before completion\n", encoding="utf-8")
        (new_rev / f"{oname}.done").write_text("1\n", encoding="utf-8")
    r_blk = subprocess.run(
        [sys.executable, str(SCRIPTS / "overnight" / "codex-outage-check.py"),
         "--manifest", str(out_manifest), "--now", str(now)],
        capture_output=True, text=True, timeout=30,
    )
    assert r_blk.returncode == 75

    # 3. section_commit_gate._legacy_broker_crashes: old succeeded (0), copied crashed (1) -> flagged!
    (new_root / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    shutil.copy(SCRIPTS / "overnight" / "review-envelope.py", new_root / "scripts" / "overnight" / "review-envelope.py")
    shutil.copy(SCRIPTS / "review_pin.py", new_root / "scripts" / "review_pin.py")
    shutil.copy(SCRIPTS / "overnight" / "review_result.py", new_root / "scripts" / "overnight" / "review_result.py")
    shutil.copy(SCRIPTS / "overnight" / "verify_tier.py", new_root / "scripts" / "overnight" / "verify_tier.py")
    lname = "20261214-070707-1-adversarial.out"
    (old_rev / lname).write_text("# Codex Adversarial Review\nHIGHEST: none\nTurn completed (rc=0)\n", encoding="utf-8")
    (old_rev / f"{lname}.done").write_text("0\n", encoding="utf-8")
    (new_rev / lname).write_text("crashed\nTurn completed (rc=1)\n", encoding="utf-8")
    (new_rev / f"{lname}.done").write_text("1\n", encoding="utf-8")
    (new_rev / "manifest.jsonl").write_text(json.dumps({
        "ts": now, "kind": "adversarial", "todo": "todo/a.md",
        "done_file": True, "logFile": str(old_rev / lname),
    }) + "\n", encoding="utf-8")
    spec = importlib.util.spec_from_file_location("_scg_test", REPO / ".claude" / "hooks" / "section_commit_gate.py")
    scg = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(scg)
    bad = scg._crashed_broker_legs(new_root, "todo/a.md", {"adversarial": now * 1_000_000_000})
    assert any("adversarial" in b and "crashed" in b for b in bad), bad


def test_copied_main_import_repairs_invalid_local_and_retries_unfinished_broker(tmp_path: Path, monkeypatch):
    """Exercise real lane_bus.cmd_integrate_import on copied main:
    1. Already-imported row whose old .done is 0 but local transcript is missing/invalid is repaired (not unchanged).
    2. Queued broker registration whose old .done is 0 but local .done is absent raises BusRetry (exit 75)."""
    import argparse
    import lanes as lanes_mod

    env_dirs = _init_repo_with_worker(tmp_path)
    primary, worker, state = env_dirs["primary"], env_dirs["worker"], env_dirs["state"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"

    assert _bus(primary, state, "claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    base = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 4; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "worker change")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()
    head_tree = lane_bus._clean_index_name(worker, head)
    clean_work = review_pin.CLEAN_WORKTREE

    w_rev = worker / review_pin.REVIEWS_TAIL
    w_rows = [
        _write_receipt(w_rev, name="1-plan.out", todo=todo, section=1, kind="plan",
                       head=base, base=base, body="LENS plan: clean\nHIGHEST: none\n"),
        {**_write_receipt(w_rev, name="2-round.out", todo=todo, section=1, kind="round",
                          head=head, base=base, body="LENS round: clean\nHIGHEST: none\n"),
         "index_tree": head_tree, "worktree_sha256": clean_work},
        {**_write_receipt(w_rev, name="3-perf.out", todo=todo, section=1, kind="performance",
                          head=head, base=base, body="LENS performance: clean\nHIGHEST: none\n"),
         "index_tree": head_tree, "worktree_sha256": clean_work},
        {**_write_receipt(w_rev, name="4-comp.out", todo=todo, section=1, kind="completion",
                          head=head, base=base, body="LENS completion: clean\nHIGHEST: none\n"),
         "index_tree": head_tree, "worktree_sha256": clean_work},
    ]
    (w_rev / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in w_rows) + "\n", encoding="utf-8")

    monkeypatch.chdir(worker)
    for k in list(os.environ):
        if k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_")) and k != lanes_mod.TEST_BOUNDARY_ENV:   # the boundary stays
            monkeypatch.delenv(k, raising=False)
    monkeypatch.setenv("XDG_STATE_HOME", str(state))
    monkeypatch.setenv("IMPOSSIBLE_OS_PRIMARY_ROOT", str(primary))
    monkeypatch.setattr(lanes_mod, "LIFE_ROOT", primary)
    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
    monkeypatch.setattr(review_pin, "REPO", primary)

    ho_args = lane_bus.build_parser().parse_args([
        "handoff", "lane-1", "--base", base, "--head", head,
        "--astra-receipts", ",".join(r["jobId"] for r in w_rows),
        "--summary", "import test",
    ])
    assert lane_bus.cmd_handoff(ho_args, primary) == 0
    monkeypatch.chdir(primary)
    handoffs_file = state / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    hid = next(iter(json.loads(handoffs_file.read_text(encoding="utf-8"))["handoffs"]))

    # Begin integration, cherry-pick onto primary, and record integrated_shas.
    assert _bus(primary, state, "integrate-begin", hid).returncode == 0
    _git(primary, "cherry-pick", head)
    picked = _git(primary, "rev-parse", "HEAD").stdout.strip()
    assert _bus(primary, state, "integrate-record", hid, "--shas", picked).returncode == 0

    # First import succeeds and writes main's manifest + copied transcripts.
    imp_args = lane_bus.build_parser().parse_args(["integrate-import", hid])
    assert lane_bus.cmd_integrate_import(imp_args, primary) == 0
    m_rev = primary / review_pin.REVIEWS_TAIL
    m_manifest = m_rev / "manifest.jsonl"
    m_rows = [json.loads(ln) for ln in m_manifest.read_text(encoding="utf-8").splitlines() if ln.strip()]
    assert len(m_rows) == 4

    # Simulate copied main: rewrite one imported row's logFile to an accessible old-main copy with .done=0,
    # while primary's local copy has .done=1 (corrupted/failed).
    old_main_rev = tmp_path / "old-main" / review_pin.REVIEWS_TAIL
    old_main_rev.mkdir(parents=True)
    target = m_rows[1]
    rel_tail = target["logFile"].split(review_pin.REVIEWS_TAIL, 1)[1]
    old_copy = old_main_rev / rel_tail
    old_copy.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(target["logFile"], old_copy)
    shutil.copy(target["logFile"] + ".done", str(old_copy) + ".done")
    # Break primary's local .done!
    Path(target["logFile"] + ".done").write_text("1\n", encoding="utf-8")
    target["logFile"] = str(old_copy)
    m_manifest.write_text("\n".join(json.dumps(r) for r in m_rows) + "\n", encoding="utf-8")

    # Re-running integrate-import MUST NOT treat it as unchanged; it must repair primary's local transcript/.done!
    assert lane_bus.cmd_integrate_import(imp_args, primary) == 0
    repaired_rows = [json.loads(ln) for ln in m_manifest.read_text(encoding="utf-8").splitlines() if ln.strip()]
    assert len(repaired_rows) > len(m_rows), "import falsely treated locally invalid receipt as unchanged"
    newest_target = [r for r in repaired_rows if r["jobId"] == target["jobId"]][-1]
    assert Path(newest_target["logFile"] + ".done").read_text(encoding="utf-8").strip() == "0"

    # Now add a queued broker row pointing at old-main where old .done=0 but primary has NO .done yet -> BusRetry!
    qname = "20261214-080808-9-round.out"
    (old_main_rev / qname).write_text("ok\n", encoding="utf-8")
    (old_main_rev / f"{qname}.done").write_text("0\n", encoding="utf-8")
    (m_rev / qname).write_text("running\n", encoding="utf-8")
    with open(m_manifest, "a", encoding="utf-8") as fh:
        fh.write(json.dumps({
            "ts": int(time.time()), "kind": "round", "todo": todo, "section": 1,
            "jobId": "detached:codex-rev-round-queued", "head": picked,
            "done_file": True, "logFile": str(old_main_rev / qname),
        }) + "\n")
    with pytest.raises(lane_bus.BusRetry) as q_ei:
        lane_bus.cmd_integrate_import(imp_args, primary)
    assert q_ei.value.code == 75
    assert "queued or running" in str(q_ei.value)

    # 3. Replacing main's manifest with a FIFO must fail promptly with BusError (never hang bus_lock).
    m_manifest.unlink()
    os.mkfifo(m_manifest)
    t0 = time.monotonic()
    with pytest.raises(lane_bus.BusError) as fifo_ei:
        lane_bus.cmd_integrate_import(imp_args, primary)
    assert time.monotonic() - t0 < 2.0
    assert "regular file" in str(fifo_ei.value)
    # Another lane can acquire the bus lock immediately.
    t1 = time.monotonic()
    with lanes_mod.bus_lock():
        pass
    assert time.monotonic() - t1 < 1.0


def test_review_prompt_todo_path_is_linear_on_long_trailing_punctuation():
    lib = SCRIPTS / "lib" / "review-prompt.sh"
    line = "[review-kind: round] todo/a.md" + ("," * 8000) + " section 1"
    t0 = time.monotonic()
    r = subprocess.run(
        ["bash", "-c", f'. "{lib}"; review_prompt_todo_path "$1"', "_", line],
        capture_output=True, text=True, timeout=10,
    )
    elapsed = time.monotonic() - t0
    assert r.returncode == 0 and r.stdout == "todo/a.md" and elapsed < 0.5, (r.stdout, elapsed)


def test_fifo_stop_ledger_fails_promptly_on_read_and_append(tmp_path: Path):
    rev = tmp_path / review_pin.REVIEWS_TAIL
    rev.mkdir(parents=True)
    manifest = rev / "manifest.jsonl"
    manifest.write_text("", encoding="utf-8")
    stops = review_pin.stops_path(manifest)
    os.mkfifo(stops)

    t0 = time.monotonic()
    with pytest.raises(review_pin.Refused, match="not a regular file"):
        review_pin.stop_records(manifest, "todo/a.md", 1)
    assert time.monotonic() - t0 < 1.0

    t1 = time.monotonic()
    with pytest.raises(review_pin.Refused, match="not a regular file"):
        review_pin.append_stop_record(manifest, {"todo": "todo/a.md", "section": 1, "trigger": "plateau"})
    assert time.monotonic() - t1 < 1.0

    # Simulate replacement between read and append inside _import_stops: fails promptly with BusError.
    t2 = time.monotonic()
    with pytest.raises(lane_bus.BusError, match="not a regular file"):
        lane_bus._import_stops(review_pin, manifest, [{"todo": "todo/a.md", "section": 1, "trigger": "plateau"}])
    assert time.monotonic() - t2 < 1.0

    # Worker manifest replaced by a FIFO fails promptly in _section_jobs and cleared_redesigns.
    w_manifest = rev / "worker-manifest.jsonl"
    os.mkfifo(w_manifest)
    t3 = time.monotonic()
    with pytest.raises(lane_bus.BusError, match="not a regular file"):
        lane_bus._section_jobs(w_manifest, "todo/a.md", "1", review_pin)
    assert time.monotonic() - t3 < 1.0
    t4 = time.monotonic()
    assert review_pin.cleared_redesigns(w_manifest, "todo/a.md", 1, review_pin.load_pin()) == {}
    assert time.monotonic() - t4 < 1.0

    # Symlink targeting a valid regular manifest is rejected by _newest_first (spent_passes / newest_receipts).
    real_m = rev / "real-manifest.jsonl"
    real_m.write_text('{"ts": 1, "kind": "round", "todo": "todo/a.md", "section": 1}\n', encoding="utf-8")
    link_m = rev / "link-manifest.jsonl"
    link_m.symlink_to(real_m)
    with pytest.raises(review_pin.Refused):
        review_pin.spent_passes(link_m, "todo/a.md", 1)
    with pytest.raises(review_pin.Refused):
        review_pin.newest_receipts(link_m, "todo/a.md", 1, ("round",))

    # Appending to an unterminated stop ledger preserves the existing record (inserts leading newline).
    unterm_rev = tmp_path / "unterm" / review_pin.REVIEWS_TAIL
    unterm_rev.mkdir(parents=True)
    unterm_m = unterm_rev / "manifest.jsonl"
    unterm_m.write_text("", encoding="utf-8")
    unterm_stops = review_pin.stops_path(unterm_m)
    unterm_stops.write_text('{"todo": "todo/a.md", "section": 1, "trigger": "first"}', encoding="utf-8")
    review_pin.append_stop_record(unterm_m, {"todo": "todo/a.md", "section": 1, "trigger": "second"})
    recs = review_pin.stop_records(unterm_m, "todo/a.md", 1)
    assert [r["trigger"] for r in recs] == ["first", "second"]

    # _section_jobs uses LF-delimited binary splitting (matching _validate_astra_receipts), so a CR-separated
    # historical pair is counted as one torn line, not two separate jobs.
    cr_manifest = unterm_rev / "cr-manifest.jsonl"
    cr_manifest.write_bytes(
        b'{"todo": "todo/a.md", "section": 1, "kind": "round", "jobId": "old-1", "route": "codex-dispatch.sh"}\r'
        b'{"todo": "todo/a.md", "section": 1, "kind": "round", "jobId": "old-2", "route": "codex-dispatch.sh"}\n'
        b'{"todo": "todo/a.md", "section": 1, "kind": "round", "jobId": "good-1", "route": "codex-dispatch.sh"}\n'
    )
    jobs_cr, torn_cr = lane_bus._section_jobs(cr_manifest, "todo/a.md", "1", review_pin)
    assert jobs_cr == ["good-1"] and torn_cr == 1

    # Contended stop-ledger flock fails promptly with BusRetry instead of hanging bus_lock.
    import fcntl
    hold_fd = os.open(str(unterm_stops), os.O_RDWR)
    try:
        fcntl.flock(hold_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        t5 = time.monotonic()
        with pytest.raises(lane_bus.BusRetry, match="locked"):
            lane_bus._import_stops(review_pin, unterm_m, [{"todo": "todo/a.md", "section": 1, "trigger": "third"}])
        assert time.monotonic() - t5 < 2.5
    finally:
        os.close(hold_fd)


def test_lifted_spiral_stop_with_transient_manifest_removal_still_requires_round(tmp_path: Path, monkeypatch):
    """A spiral stop lifted by a cleared redesign plan must not revert to active if the manifest
    temporarily disappears during stop evaluation, so a newer blocking round is still refused."""
    env = _init_repo_with_worker(tmp_path)
    primary, worker = env["primary"], env["worker"]
    # Raise pass_cap so the section is not capped.
    (primary / ".conclave" / "reviewers.toml").write_text(
        'version = 1\npass_cap = 20\nclosing_cap = 3\ndeep_pass_cap = 20\n'
        '[reviewers.astra]\nmodel = "gpt-6.3-astra"\nschedule = "four-pass"\n',
        encoding="utf-8",
    )
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 42; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "work")
    head_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    reviews = worker / review_pin.REVIEWS_TAIL
    plan = _write_receipt(
        reviews, name="plan.out", todo=todo, section=1, kind="plan",
        head=base_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-plan",
    )
    redesign = _write_receipt(
        reviews, name="redesign.out", todo=todo, section=1, kind="plan",
        head=base_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-redesign",
    )
    redesign["redesign_of"] = "plateau-1"
    rnd_bad = _write_receipt(
        reviews, name="round.out", todo=todo, section=1, kind="round",
        head=head_sha, base=base_sha, body="HIGHEST: P2\n", job_id="job-round-bad",
    )
    perf = _write_receipt(
        reviews, name="perf.out", todo=todo, section=1, kind="performance",
        head=head_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-perf",
    )
    comp = _write_receipt(
        reviews, name="comp.out", todo=todo, section=1, kind="completion",
        head=head_sha, base=base_sha, body="HIGHEST: none\nCOMPLETION: complete\n", job_id="job-comp",
    )
    manifest = reviews / "manifest.jsonl"
    manifest.write_text(
        "\n".join(json.dumps(r) for r in (plan, redesign, rnd_bad, perf, comp)) + "\n",
        encoding="utf-8",
    )
    # Record a first stop whose trigger is lifted by `redesign`.
    review_pin.append_stop_record(manifest, {
        "type": "stop", "todo": todo, "section": 1, "trigger": "plateau-1", "follow_up_only": False,
    })

    # Transiently remove the manifest right when stop_records runs during active_stop_in.
    orig_stop_records = review_pin.stop_records
    saved_bytes = manifest.read_bytes()

    def _transient_unlink(m, t, s):
        if Path(m) == manifest and manifest.exists():
            manifest.unlink()
        return orig_stop_records(m, t, s)

    monkeypatch.setattr(review_pin, "stop_records", _transient_unlink)
    monkeypatch.setattr(review_pin, "REPO", primary)
    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
    try:
        with pytest.raises(lane_bus.BusError, match="HIGHEST: P2|blocking|P2"):
            lane_bus._validate_astra_receipts(
                worker, todo, 1, base_sha, head_sha, ["job-redesign", "job-perf", "job-comp"],
            )
        assert not manifest.exists(), "stop_records hook must have transiently removed the manifest"
    finally:
        if not manifest.exists():
            manifest.write_bytes(saved_bytes)


def test_truncated_multi_buffer_manifest_during_capture_raises_bus_retry(tmp_path: Path, monkeypatch):
    """A manifest truncated at a complete record boundary between read buffers during capture
    must raise BusRetry rather than silently validating an older clean history."""
    env = _init_repo_with_worker(tmp_path)
    primary, worker = env["primary"], env["worker"]
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 99; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "work")
    head_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()

    reviews = worker / review_pin.REVIEWS_TAIL
    plan = _write_receipt(
        reviews, name="plan.out", todo=todo, section=1, kind="plan",
        head=base_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-plan",
    )
    rnd_ok = _write_receipt(
        reviews, name="round-ok.out", todo=todo, section=1, kind="round",
        head=head_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-round-ok",
    )
    perf = _write_receipt(
        reviews, name="perf.out", todo=todo, section=1, kind="performance",
        head=head_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-perf",
    )
    comp = _write_receipt(
        reviews, name="comp.out", todo=todo, section=1, kind="completion",
        head=head_sha, base=base_sha, body="HIGHEST: none\nCOMPLETION: complete\n", job_id="job-comp",
    )
    rnd_bad = _write_receipt(
        reviews, name="round-bad.out", todo=todo, section=1, kind="round",
        head=head_sha, base=base_sha, body="HIGHEST: P2\n", job_id="job-round-bad",
    )

    # Pad with unrelated rows so the clean chain + padding exceeds 64 KiB, placing rnd_bad in chunk 2.
    rows = [plan, rnd_ok, perf, comp]
    pad_row = {"ts": 1700000000, "kind": "round", "todo": "todo/other.md", "section": 9, "pad": "x" * 1024}
    while sum(len(json.dumps(r)) + 1 for r in rows) < 70_000:
        rows.append(pad_row)
    prefix_bytes = ("\n".join(json.dumps(r) for r in rows) + "\n").encode("utf-8")
    full_bytes = prefix_bytes + (json.dumps(rnd_bad) + "\n").encode("utf-8")
    manifest = reviews / "manifest.jsonl"
    manifest.write_bytes(full_bytes)

    orig_open = lane_bus._open_regular_read

    class _TruncatingStream:
        def __init__(self, inner, path: Path, cut_at: int):
            self._inner = inner
            self._path = path
            self._cut_at = cut_at
            self._truncated = False

        def fileno(self) -> int:
            return self._inner.fileno()

        def read(self, n: int = -1) -> bytes:
            data = self._inner.read(n)
            if not self._truncated and data:
                self._truncated = True
                # Truncate the underlying file at an earlier complete record boundary so the next read hits EOF.
                os.truncate(self._path, self._cut_at)
            return data

        def close(self) -> None:
            self._inner.close()

        def __enter__(self):
            return self

        def __exit__(self, *args):
            self._inner.close()
            return False

    # Cut right after the clean chain (before 65536), so chunk 1 reads 65536 bytes and chunk 2 hits EOF.
    cut_at = sum(len(json.dumps(r)) + 1 for r in (plan, rnd_ok, perf, comp))
    hit: list[bool] = []

    def _wrapped_open(path: Path, label: str, *, binary: bool = False, buffering: int = -1):
        fh = orig_open(path, label, binary=binary, buffering=buffering)
        if fh is not None and binary and Path(path).resolve() == manifest.resolve():
            hit.append(True)
            return _TruncatingStream(fh, manifest, cut_at)
        return fh

    monkeypatch.setattr(lane_bus, "_open_regular_read", _wrapped_open)
    monkeypatch.setattr(review_pin, "REPO", primary)
    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
    with pytest.raises(lane_bus.BusRetry, match="shrank during capture"):
        lane_bus._validate_astra_receipts(
            worker, todo, 1, base_sha, head_sha, ["job-plan", "job-round-ok", "job-perf", "job-comp"],
        )
    assert hit == [True]


def test_lifted_spiral_stop_carries_filing_obligations_to_main_stamp_gate(tmp_path: Path, monkeypatch):
    """When a cleared redesign lifts a spiral stop and a subsequent clean round completes the chain,
    handoff must still carry the stop records to main so the stamp gate refuses until the finding is filed."""
    env = _init_repo_with_worker(tmp_path)
    primary, worker = env["primary"], env["worker"]
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 77; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "work")
    head_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()
    idx_tree = lane_bus._clean_index_name(worker, head_sha)

    reviews = worker / review_pin.REVIEWS_TAIL
    plan = _write_receipt(
        reviews, name="plan.out", todo=todo, section=1, kind="plan",
        head=base_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-plan",
    )
    redesign = _write_receipt(
        reviews, name="redesign.out", todo=todo, section=1, kind="plan",
        head=base_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-redesign",
    )
    redesign["redesign_of"] = "plateau-1"
    rnd_ok = _write_receipt(
        reviews, name="round.out", todo=todo, section=1, kind="round",
        head=head_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-round-ok",
    )
    perf = _write_receipt(
        reviews, name="perf.out", todo=todo, section=1, kind="performance",
        head=head_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-perf",
    )
    comp = _write_receipt(
        reviews, name="comp.out", todo=todo, section=1, kind="completion",
        head=head_sha, base=base_sha, body="HIGHEST: none\nCOMPLETION: complete\n", job_id="job-comp",
    )
    for row in (rnd_ok, perf, comp):
        row["worktree_sha256"] = lane_bus.CLEAN_WORKTREE
        row["index_tree"] = idx_tree

    manifest = reviews / "manifest.jsonl"
    manifest.write_text(
        "\n".join(json.dumps(r) for r in (plan, redesign, rnd_ok, perf, comp)) + "\n",
        encoding="utf-8",
    )
    unfiled_title = "Unfiled lifted-stop obligation"
    review_pin.append_stop_record(manifest, {
        "type": "stop",
        "todo": todo,
        "section": 1,
        "trigger": "plateau-1",
        "follow_up_only": False,
        "findings": [{"title": unfiled_title, "level": "P2"}],
    })

    monkeypatch.setattr(review_pin, "REPO", primary)
    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
    _, receipt_lines, carry, _, stops = lane_bus._validate_astra_receipts(
        worker, todo, 1, base_sha, head_sha, ["job-redesign", "job-round-ok", "job-perf", "job-comp"],
    )
    assert carry is True
    assert len(stops) == 1 and stops[0]["trigger"] == "plateau-1"
    # Transient _manifest_root must never leak into carried receipt_lines (including the redesign plan).
    assert receipt_lines and all("_manifest_root" not in ln for ln in receipt_lines), receipt_lines
    assert any(ln.get("jobId") == "job-redesign" for ln in receipt_lines)

    # Import those stops into main's review manifest and verify section_commit_gate._stop_filing_issue
    # refuses until the finding is filed in the TODO section.
    main_reviews = primary / review_pin.REVIEWS_TAIL
    main_reviews.mkdir(parents=True, exist_ok=True)
    main_manifest = main_reviews / "manifest.jsonl"
    main_manifest.write_text("", encoding="utf-8")
    lane_bus._import_stops(review_pin, main_manifest, stops)

    # Also verify a copied redesign receipt in main passes receipt_complete (never resolves back to worker).
    copied_redesign = dict(next(ln for ln in receipt_lines if ln.get("jobId") == "job-redesign"))
    dst_dir = main_reviews / "imported" / "h-lifted"
    dst_dir.mkdir(parents=True)
    src_log = Path(copied_redesign["logFile"])
    dst_log = dst_dir / src_log.name
    shutil.copyfile(src_log, dst_log)
    shutil.copyfile(Path(str(src_log) + ".done"), Path(str(dst_log) + ".done"))
    copied_redesign["logFile"] = str(dst_log)
    assert review_pin.receipt_complete(copied_redesign)

    if str(SCRIPTS / "lib") not in sys.path:
        sys.path.insert(0, str(SCRIPTS / "lib"))
    spec = importlib.util.spec_from_file_location(
        "section_commit_gate_s22", REPO / ".claude" / "hooks" / "section_commit_gate.py",
    )
    gate = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gate)

    issues_before = gate._stop_filing_issue(primary, todo, "1")
    assert any(unfiled_title in msg for msg in issues_before), issues_before

    todo_file = primary / todo
    todo_file.write_text(
        todo_file.read_text(encoding="utf-8") + f"- [x] {unfiled_title}\n",
        encoding="utf-8",
    )
    _git(primary, "add", todo)
    gate._STAGED_CACHE.clear()
    issues_after = gate._stop_filing_issue(primary, todo, "1")
    assert issues_after == [], issues_after


def test_capped_handoff_transfers_spiral_stop_obligations_to_main_stamp_gate(tmp_path: Path, monkeypatch):
    """A capped handoff (review_carry=False) must still carry and transfer its spiral-stop
    obligations to main's stop ledger during integrate-import so main refuses to stamp until filed."""
    env = _init_repo_with_worker(tmp_path)
    primary, worker, state = env["primary"], env["worker"], env["state"]
    # Copy the real reviewers.toml schema and write enough round passes to hit pass_cap (20).
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    assert _bus(primary, state, "claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    base = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 88; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "capped work")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()

    reviews = worker / review_pin.REVIEWS_TAIL
    plan = _write_receipt(
        reviews, name="1-plan.out", todo=todo, section=1, kind="plan",
        head=base, base=base, body="HIGHEST: none\n", job_id="job-cap-plan",
    )
    cap_rows = [plan] + [
        _write_receipt(
            reviews, name=f"r-{i}.out", todo=todo, section=1, kind="round",
            head=head, base=base, body="HIGHEST: P2\n", job_id=f"job-cap-r{i}",
        )
        for i in range(1, 21)
    ]
    manifest = reviews / "manifest.jsonl"
    manifest.write_text("\n".join(json.dumps(r) for r in cap_rows) + "\n", encoding="utf-8")
    unfiled_title = "Capped worker spiral-stop obligation"
    review_pin.append_stop_record(manifest, {
        "type": "stop",
        "todo": todo,
        "section": 1,
        "trigger": "plateau-capped",
        "follow_up_only": False,
        "findings": [{"title": unfiled_title, "level": "P2"}],
    })

    ho = _bus(
        primary, state, "handoff", "lane-1",
        "--base", base, "--head", head,
        "--astra-receipts", "job-cap-plan", "--summary", "capped with stop",
        cwd=worker,
    )
    assert ho.returncode == 0, ho.stderr + ho.stdout
    handoffs_file = state / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    hid = next(iter(json.loads(handoffs_file.read_text(encoding="utf-8"))["handoffs"]))

    assert _bus(primary, state, "integrate-begin", hid).returncode == 0
    _git(primary, "cherry-pick", head)
    picked = _git(primary, "rev-parse", "HEAD").stdout.strip()
    assert _bus(primary, state, "integrate-record", hid, "--shas", picked).returncode == 0

    imp = _bus(primary, state, "integrate-import", hid)
    # Chain is still refused (exit 66) because capped handoffs do not carry receipts,
    # but the stop obligations MUST already be transferred to main's stop ledger.
    assert imp.returncode == 66, imp.stderr + imp.stdout

    if str(SCRIPTS / "lib") not in sys.path:
        sys.path.insert(0, str(SCRIPTS / "lib"))
    spec = importlib.util.spec_from_file_location(
        "section_commit_gate_s22_cap", REPO / ".claude" / "hooks" / "section_commit_gate.py",
    )
    gate = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gate)

    issues_before = gate._stop_filing_issue(primary, todo, "1")
    assert any(unfiled_title in msg for msg in issues_before), issues_before

    todo_file = primary / todo
    todo_file.write_text(
        todo_file.read_text(encoding="utf-8") + f"- [x] {unfiled_title}\n",
        encoding="utf-8",
    )
    _git(primary, "add", todo)
    gate._STAGED_CACHE.clear()
    assert gate._stop_filing_issue(primary, todo, "1") == []


def test_oversized_newline_free_manifest_refused_in_linear_time(tmp_path: Path, monkeypatch):
    """A multi-megabyte newline-free damaged manifest line must be refused promptly with bounded
    memory across handoff validation, worker _section_jobs, and main's import scan."""
    env = _init_repo_with_worker(tmp_path)
    primary, worker, state = env["primary"], env["worker"], env["state"]
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", primary / ".conclave" / "reviewers.toml")
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    base_sha = _git(worker, "rev-parse", "HEAD").stdout.strip()
    reviews = worker / review_pin.REVIEWS_TAIL
    reviews.mkdir(parents=True, exist_ok=True)
    manifest = reviews / "manifest.jsonl"
    oversized = b"{" + (b"a" * (8 * 1024 * 1024))
    manifest.write_bytes(oversized)

    monkeypatch.setattr(review_pin, "REPO", primary)
    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
    t0 = time.monotonic()
    with pytest.raises(lane_bus.BusError, match="oversized line"):
        lane_bus._validate_astra_receipts(worker, todo, 1, base_sha, base_sha, ["job-x"])
    assert time.monotonic() - t0 < 0.5

    # Worker manifest scan during import (_section_jobs) also refuses promptly.
    t1 = time.monotonic()
    with pytest.raises(lane_bus.BusError, match="oversized line"):
        lane_bus._section_jobs(manifest, todo, "1", review_pin)
    assert time.monotonic() - t1 < 0.5

    # Main manifest scan during integrate-import refuses promptly with BusManifestDamage (exit 65).
    assert _bus(primary, state, "claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    (worker / "src" / "a.c").write_text("int a(void) { return 55; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "oversized main test")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()
    idx_tree = lane_bus._clean_index_name(worker, head)
    clean_rows = [
        _write_receipt(reviews, name="p.out", todo=todo, section=1, kind="plan",
                       head=base_sha, base=base_sha, body="HIGHEST: none\n", job_id="job-om-p"),
        {**_write_receipt(reviews, name="r.out", todo=todo, section=1, kind="round",
                          head=head, base=base_sha, body="HIGHEST: none\n", job_id="job-om-r"),
         "index_tree": idx_tree, "worktree_sha256": review_pin.CLEAN_WORKTREE},
        {**_write_receipt(reviews, name="f.out", todo=todo, section=1, kind="performance",
                          head=head, base=base_sha, body="HIGHEST: none\n", job_id="job-om-f"),
         "index_tree": idx_tree, "worktree_sha256": review_pin.CLEAN_WORKTREE},
        {**_write_receipt(reviews, name="c.out", todo=todo, section=1, kind="completion",
                          head=head, base=base_sha, body="HIGHEST: none\nCOMPLETION: complete\n", job_id="job-om-c"),
         "index_tree": idx_tree, "worktree_sha256": review_pin.CLEAN_WORKTREE},
    ]
    manifest.write_text("\n".join(json.dumps(r) for r in clean_rows) + "\n", encoding="utf-8")
    ho = _bus(
        primary, state, "handoff", "lane-1", "--base", base_sha, "--head", head,
        "--astra-receipts", ",".join(r["jobId"] for r in clean_rows), "--summary", "om test",
        cwd=worker,
    )
    assert ho.returncode == 0, ho.stderr + ho.stdout
    handoffs_file = state / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    hid = next(iter(json.loads(handoffs_file.read_text(encoding="utf-8"))["handoffs"]))
    assert _bus(primary, state, "integrate-begin", hid).returncode == 0
    _git(primary, "cherry-pick", head)
    picked = _git(primary, "rev-parse", "HEAD").stdout.strip()
    assert _bus(primary, state, "integrate-record", hid, "--shas", picked).returncode == 0
    main_rev = primary / review_pin.REVIEWS_TAIL
    main_rev.mkdir(parents=True, exist_ok=True)
    (main_rev / "manifest.jsonl").write_bytes(oversized)
    t2 = time.monotonic()
    imp = _bus(primary, state, "integrate-import", hid)
    assert imp.returncode == 65 and "oversized line" in (imp.stderr + imp.stdout), imp.stderr + imp.stdout
    assert time.monotonic() - t2 < 2.0
