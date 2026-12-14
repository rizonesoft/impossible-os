#!/usr/bin/env python3
"""Regression tests for receipt binding, canonical TODO paths,
read-only early plan cap check, failed spend lookup, and copied-checkout manifest readers."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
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
    env_dirs = _init_repo_with_worker(tmp_path)
    primary, worker, state = env_dirs["primary"], env_dirs["worker"], env_dirs["state"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"

    assert _bus(primary, state, "claim-section", "lane-1", "--todo", todo, "--section", "1", "--paths", "src/a.c").returncode == 0
    base = _git(worker, "rev-parse", "HEAD").stdout.strip()
    (worker / "src" / "a.c").write_text("int a(void) { return 2; }\n", encoding="utf-8")
    _git(worker, "add", "src/a.c")
    _git(worker, "commit", "-qm", "worker change")
    head = _git(worker, "rev-parse", "HEAD").stdout.strip()

    reviews = worker / ".claude" / "overnight" / "reviews"
    manifest = reviews / "manifest.jsonl"
    rows = [
        _write_receipt(reviews, name="1-plan.out", todo=todo, section=1, kind="plan",
                       head=base, base=base, body="LENS plan: clean\nHIGHEST: none\n"),
        _write_receipt(reviews, name="2-round.out", todo=todo, section=1, kind="round",
                       head=head, base=base, body="LENS round: clean\nHIGHEST: none\n"),
        _write_receipt(reviews, name="3-perf.out", todo=todo, section=1, kind="performance",
                       head=head, base=base, body="LENS performance: clean\nHIGHEST: none\n"),
        _write_receipt(reviews, name="4-comp.out", todo=todo, section=1, kind="completion",
                       head=head, base=base, body="LENS completion: clean\nHIGHEST: none\n"),
    ]
    manifest.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")

    def boom(*_a, **_kw):
        raise review_pin.Refused("simulated spend read failure")

    monkeypatch.setattr(lane_bus, "_load_review_pin", lambda: review_pin)
    monkeypatch.setattr(review_pin, "spent_passes", boom)
    with pytest.raises(lane_bus.BusRetry) as ei:
        lane_bus._validate_astra_receipts(
            worker, todo, 1, base, head, [r["jobId"] for r in rows], claim_base=base,
        )
    assert ei.value.code == 75
    assert "review spend" in str(ei.value)
    handoffs_file = state / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    if handoffs_file.exists():
        assert json.loads(handoffs_file.read_text(encoding="utf-8")).get("handoffs", {}) == {}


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


# ---------------------------------------------------------------------------- 5. Copied main import retry

def test_copied_main_import_does_not_trust_old_checkout_status(tmp_path: Path, monkeypatch):
    """If main was copied and an already-imported row (or queued broker row) still names old main's path,
    lane_bus._import_locked must consult copied main's status, never old main's."""
    old_main = tmp_path / "old-main"
    new_main = tmp_path / "new-main"
    old_reviews = old_main / review_pin.REVIEWS_TAIL
    new_reviews = new_main / review_pin.REVIEWS_TAIL
    old_reviews.mkdir(parents=True)
    new_reviews.mkdir(parents=True)

    fname = "20261214-020202-1-round-direct.out"
    (old_reviews / fname).write_text("LENS round: clean\nHIGHEST: NONE\n", encoding="utf-8")
    (old_reviews / f"{fname}.done").write_text("0\n", encoding="utf-8")
    (new_reviews / fname).write_text("LENS round: clean\nHIGHEST: NONE\n", encoding="utf-8")
    (new_reviews / f"{fname}.done").write_text("1\n", encoding="utf-8")  # locally invalid!

    monkeypatch.setattr(review_pin, "REPO", new_main)
    main_manifest = new_reviews / "manifest.jsonl"
    main_root = review_pin._checkout_of(main_manifest)
    assert main_root == str(new_main)
    cur = {
        "route": "codex-dispatch.sh",
        "pass_checked": True,
        "rc": 0,
        "head": "a" * 40,
        "done_file": True,
        "logFile": str(old_reviews / fname),
    }
    located = review_pin._located(dict(cur), main_root)
    assert located["logFile"] == str(new_reviews / fname)
    assert review_pin.receipt_complete(located) is False
    # And a queued broker row whose old .done is 0 but copied main has no .done yet resolves to copied main (None).
    qname = "20261214-030303-2-round.out"
    (old_reviews / qname).write_text("running\n", encoding="utf-8")
    (old_reviews / f"{qname}.done").write_text("0\n", encoding="utf-8")
    (new_reviews / qname).write_text("running\n", encoding="utf-8")
    qlog = review_pin.resolve_log(str(old_reviews / qname), main_root, prefer=True)
    assert qlog == str(new_reviews / qname)
    assert review_pin.published_status(qlog + ".done") is None
