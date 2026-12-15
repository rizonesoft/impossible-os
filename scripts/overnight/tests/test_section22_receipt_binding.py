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

import review_gates
import review_pin
import review_spawn


def _git(cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    return subprocess.run(
        ["git", *args], cwd=cwd, env=env, capture_output=True, text=True, check=True,
    )


def _init_repo(tmp_path: Path) -> dict[str, Path]:
    primary = tmp_path / "primary"
    primary.mkdir()
    _git(primary, "init", "-b", "main")
    _git(primary, "config", "user.email", "t@example.com")
    _git(primary, "config", "user.name", "Test")
    (primary / ".conclave").mkdir()
    (primary / "scripts").mkdir()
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
    state = tmp_path / "state"
    state.mkdir()
    return {"repo": primary, "state": state}


def _env(state: Path) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IMPOSSIBLE_OS_", "OVERNIGHT_", "GIT_"))}
    env["XDG_STATE_HOME"] = str(state)
    return env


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
    env_dirs = _init_repo(tmp_path)
    repo, state = env_dirs["repo"], env_dirs["state"]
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
            cwd=repo, env=_env(state), capture_output=True, text=True, timeout=30,
        )
        assert r_direct.returncode == 2 and "canonical" in r_direct.stderr
        r_fd, w_fd = os.pipe()
        try:
            env = _env(state)
            env["REVIEW_BROKER_HANDOFF_FD"] = str(w_fd)
            env["BROKER_STAMP"] = "20261214-000001"
            env["BROKER_ID"] = "998"
            env["CODEX_OUTAGE_OVERRIDE"] = "1"
            r_broker = subprocess.run(
                ["bash", str(SCRIPTS / "overnight" / "review-broker-codex-dispatch.sh"), prompt],
                cwd=repo, env=env, pass_fds=(w_fd,), capture_output=True, text=True, timeout=30,
            )
        finally:
            os.close(r_fd)
            os.close(w_fd)
        assert r_broker.returncode == 2 and (
            "canonical" in r_broker.stderr or "first nonblank prompt line" in r_broker.stderr
        ), r_broker.stderr
    assert not (repo / ".claude" / "overnight" / "reviews" / "manifest.jsonl").exists()


def test_noncanonical_todo_rejected_by_both_dispatchers(tmp_path: Path):
    env_dirs = _init_repo(tmp_path)
    repo, state = env_dirs["repo"], env_dirs["state"]
    dotted = "todo/./02-kernel-core/TODO-01-sched.md"

    # 1. Direct codex-dispatch.sh refuses before locking or a receipt.
    r_direct = subprocess.run(
        ["bash", str(SCRIPTS / "codex-dispatch.sh"), f"[review-kind: round] {dotted} section 1"],
        cwd=repo, env=_env(state), capture_output=True, text=True, timeout=30,
    )
    assert r_direct.returncode == 2 and "canonical" in r_direct.stderr
    assert not (repo / ".claude" / "overnight" / "reviews" / "manifest.jsonl").exists()

    # 2. The broker refuses before registration.
    r_fd, w_fd = os.pipe()
    try:
        env = _env(state)
        env["REVIEW_BROKER_HANDOFF_FD"] = str(w_fd)
        env["BROKER_STAMP"] = "20261214-000000"
        env["BROKER_ID"] = "999"
        env["CODEX_OUTAGE_OVERRIDE"] = "1"
        r_broker = subprocess.run(
            ["bash", str(SCRIPTS / "overnight" / "review-broker-codex-dispatch.sh"),
             f"[review-kind: round] {dotted} section 1"],
            cwd=repo, env=env, pass_fds=(w_fd,), capture_output=True, text=True, timeout=30,
        )
    finally:
        os.close(r_fd)
        os.close(w_fd)
    assert r_broker.returncode == 2 and "canonical" in r_broker.stderr
    assert not (repo / ".claude" / "overnight" / "reviews" / "manifest.jsonl").exists()


# ---------------------------------------------------------------------------- 2. Failed spend lookup on handoff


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


def test_a_spiral_stops_findings_hold_the_stamp_until_they_are_filed(tmp_path: Path):
    """The stamp gate refuses a section whose recorded review stop names a finding its TODO does not carry."""
    repo = _init_repo(tmp_path)["repo"]
    todo = "todo/02-kernel-core/TODO-01-sched.md"
    shutil.copy2(REPO / ".conclave" / "reviewers.toml", repo / ".conclave" / "reviewers.toml")
    reviews = repo / review_pin.REVIEWS_TAIL
    reviews.mkdir(parents=True)
    title = "An obligation the stop recorded"
    review_pin.append_stop_record(reviews / "manifest.jsonl", {
        "type": "stop", "todo": todo, "section": 1, "trigger": "plateau-capped", "follow_up_only": False,
        "findings": [{"title": title, "level": "P2"}]})
    if str(SCRIPTS / "lib") not in sys.path:
        sys.path.insert(0, str(SCRIPTS / "lib"))
    spec = importlib.util.spec_from_file_location(
        "section_commit_gate_s22_cap", REPO / ".claude" / "hooks" / "section_commit_gate.py")
    gate = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gate)
    issues = gate._stop_filing_issue(repo, todo, "1")
    assert any(title in msg for msg in issues), issues
    with (repo / todo).open("a", encoding="utf-8") as fh:
        fh.write(f"- [x] {title}\n")
    _git(repo, "add", todo)
    gate._STAGED_CACHE.clear()
    assert gate._stop_filing_issue(repo, todo, "1") == []

