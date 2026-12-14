"""Tests for the integrator's batch integration-read judge use."""
from __future__ import annotations

import json
import subprocess
import sys
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts" / "overnight"))
sys.path.insert(0, str(ROOT / "scripts" / "overnight" / "replay" / "mechanics"))

import integrate
import lanes
import mechanics
import replay as mechanics_replay


def _git(cwd: Path, *args: str) -> str:
    r = subprocess.run(["git", "-C", str(cwd), *args], capture_output=True, text=True, check=True)
    return r.stdout.strip()


def _init_repo(tmp_path: Path) -> Path:
    repo = tmp_path / "repo"
    repo.mkdir(parents=True, exist_ok=True)
    _git(repo, "init", "-b", "main")
    _git(repo, "config", "user.email", "test@example.com")
    _git(repo, "config", "user.name", "Test User")
    (repo / "README.md").write_text("line1\nline2\nline3\nline4\n", encoding="utf-8")
    _git(repo, "add", "README.md")
    _git(repo, "commit", "-m", "init")
    _git(repo, "update-ref", "refs/remotes/origin/main", "HEAD")
    return repo


def _commit(repo: Path, files: dict[str, str | bytes | None], msg: str) -> str:
    for rel, content in files.items():
        p = repo / rel
        if content is None:
            if p.exists():
                p.unlink()
            _git(repo, "rm", "-f", rel)
        else:
            p.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(content, bytes):
                p.write_bytes(content)
            else:
                p.write_text(content, encoding="utf-8")
            _git(repo, "add", rel)
    _git(repo, "commit", "-m", msg)
    return _git(repo, "rev-parse", "HEAD")


def _enable_integration_read_pair(repo: Path, pair: str = "anthropic/claude-sonnet-5-5") -> None:
    """Activate integration-read in .conclave/mechanics.json through mechanics.settle_replay."""
    ev_path = repo / "scripts" / "overnight" / "replay" / "mechanics" / f"integration-read@{pair.replace('/', '-')}.json"
    ev_path.parent.mkdir(parents=True, exist_ok=True)
    mechanics.settle_replay(
        "integration-read", True, ev_path, '{"use":"integration-read","replay":"passed"}\n',
        "2026-12-14", root=repo, pair=pair,
    )


def test_integration_read_route_and_shared_contract_classifier(tmp_path):
    """integration-read is registered under integrator, stays report-only by default, and classifies every
    canonical orchestrator-only and ABI/plan path (including dot-prefixed .conclave/ paths)."""
    assert "integration-read" in mechanics.USES
    key, order = mechanics.route("integration-read")
    assert key == "integrator"
    assert order == (
        ("google", "gemini-4-neon"),
        ("openai", "gpt-6.3-astra"),
        ("anthropic", "claude-sonnet-5-5"),
    )
    assert mechanics.approved_pairs("integration-read", tmp_path) == set()
    assert not mechanics.may_act("integration-read", tmp_path)
    for p in lanes.ORCHESTRATOR_ONLY_PATHS:
        assert integrate.is_shared_contract_path(p), f"missed orchestrator-only path {p}"
        assert integrate.is_shared_contract_path("./" + p), f"missed ./ prefixed {p}"
    assert integrate.is_shared_contract_path(".conclave/lanes.toml")
    assert integrate.is_shared_contract_path("include/kernel/smp.h")
    assert integrate.is_shared_contract_path("todo/lane-test-plan.md")
    assert not integrate.is_shared_contract_path("docs/notes.md")


def test_validate_integration_read_answer_strict():
    """accept() enforces exact 1:1 coverage, non-empty evidence on BOTH fit and reject, compatible categories,
    and safe bounded UTF-8 strings (no NUL or lone surrogates)."""
    mids = {"h1", "h2"}
    good = {
        "verdicts": [
            {"handoff": "h1", "verdict": "fit", "category": "none", "reason": "",
             "evidence": "src/desktop/a.c stays inside lease and matches main"},
            {"handoff": "h2", "verdict": "reject", "category": "out-of-scope",
             "reason": "edits fat32 outside scheduler lease", "evidence": "src/kernel/fs/fat32/fat32_dir.c:102"},
        ]
    }
    assert integrate.validate_integration_read_answer(good, mids)

    # Fit with blank evidence or non-"none" category must be rejected
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [{**good["verdicts"][0], "evidence": "   "}, good["verdicts"][1]]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [{**good["verdicts"][0], "category": "conflict"}, good["verdicts"][1]]}, mids)
    # Missing, duplicate, unknown handoff
    assert not integrate.validate_integration_read_answer({"verdicts": [good["verdicts"][0]]}, mids)
    assert not integrate.validate_integration_read_answer({"verdicts": [good["verdicts"][0], good["verdicts"][0]]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "handoff": "h99"}]}, mids)
    # Reject missing reason, evidence, or category=="none"
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "reason": "   "}]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "evidence": ""}]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "category": "none"}]}, mids)
    # Embedded NUL, lone surrogate, oversized reason/evidence
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "reason": "bad\x00reason"}]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "reason": "bad\ud800surrogate"}]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "reason": "x" * 501}]}, mids)
    assert not integrate.validate_integration_read_answer(
        {"verdicts": [good["verdicts"][0], {**good["verdicts"][1], "evidence": "y" * 4001}]}, mids)

    compact = integrate.compact_integration_reason("conflict", "line one\n\tline two\r\n" + "a" * 400)
    assert "\n" not in compact and "\x00" not in compact and len(compact) <= integrate.INTEGRATION_READ_REASON_MAX


def test_whole_file_restriction_for_3line_edit_deletion_quoted_path_and_missing_blob():
    """Complete-file coverage via context lines (3-line file middle edit), deletions, C-quoted paths, and missing
    blobs are all omitted so no whole repository file reaches the judge."""
    # 1. 3-line file with middle line changed (context + replacement covers all 3 lines!)
    diff_3line = (
        "diff --git a/src/tiny.c b/src/tiny.c\n"
        "@@ -1,3 +1,3 @@\n"
        " int a = 1;\n"
        "-int b = 2;\n"
        "+int b = 3;\n"
        " int c = 4;\n"
    )
    ev1 = integrate._bounded_diff_excerpts(
        "d", diff_3line,
        {"src/tiny.c": "int a = 1;\nint b = 2;\nint c = 4;\n"},
        {"src/tiny.c": "int a = 1;\nint b = 3;\nint c = 4;\n"},
        max_excerpts=2,
    )
    assert ev1 and "omitted complete-file diff for src/tiny.c" in ev1[0]["text"]
    assert "int b = 3;" not in ev1[0]["text"]

    # 2. Deletion from main (no new blob, old blob fully covered by removed lines)
    diff_del = (
        "diff --git a/src/gone.c b/src/gone.c\n"
        "@@ -1,2 +0,0 @@\n"
        "-line one\n"
        "-line two\n"
    )
    ev2 = integrate._bounded_diff_excerpts(
        "d", diff_del, {"src/gone.c": "line one\nline two\n"}, {}, max_excerpts=2,
    )
    assert ev2 and "omitted complete-file diff for src/gone.c" in ev2[0]["text"]
    assert "line one" not in ev2[0]["text"]

    # 3. Quoted Git path with space + missing blob fails closed
    diff_quoted = (
        'diff --git "a/dir/my file.c" "b/dir/my file.c"\n'
        "@@ -1,2 +1,2 @@\n"
        "-secret old\n"
        "+secret new\n"
    )
    ev3 = integrate._bounded_diff_excerpts("d", diff_quoted, {}, {}, max_excerpts=2)
    assert ev3 and "omitted diff for dir/my file.c" in ev3[0]["text"]
    assert "secret new" not in ev3[0]["text"]

    # 4. Form-feed (\x0c) and Unicode line separator (\u2028) inside a 1-line replacement cannot bypass whole-file check
    for sep, label in (("\x0c", "ff"), ("\u2028", "ls")):
        old_txt = f"partA{sep}partB\n"
        new_txt = f"partA{sep}partC\n"
        diff_sep = f"diff --git a/src/{label}.c b/src/{label}.c\n@@ -1 +1 @@\n-{old_txt}+{new_txt}"
        ev_sep = integrate._bounded_diff_excerpts(
            "d", diff_sep, {f"src/{label}.c": old_txt}, {f"src/{label}.c": new_txt}, max_excerpts=2,
        )
        assert ev_sep and f"omitted complete-file diff for src/{label}.c" in ev_sep[0]["text"]
        assert "partC" not in ev_sep[0]["text"]


def test_main_contract_changes_same_base_second_member_and_single_large_deep_file(tmp_path):
    """Main-side shared contract changes (include/kernel/smp.h) appear in main:diff even when workers only touch
    slab.c; a second member sharing the same base gets its main changes too; and a single large DEEP_PATHS file
    keeps later hunks beyond the first 6000-char excerpt."""
    repo = _init_repo(tmp_path)
    slab_lines = [f"/* slab line {i} */" for i in range(1, 220)]
    branch_base = _commit(repo, {
        "include/kernel/smp.h": "\n".join(f"/* smp {i} */" for i in range(1, 25)) + "\nint smp_cpu_id(void);\n",
        "docs/second.md": "\n".join(f"doc line {i}" for i in range(1, 25)) + "\n",
        "src/kernel/mm/slab.c": "\n".join(slab_lines) + "\n",
    }, "branch base")

    # Worker 1 modifies one large DEEP_PATHS file with a hunk near line 5 (large padding) and a locking hunk near line 200
    _git(repo, "checkout", "-b", "w1", branch_base)
    slab_mod = list(slab_lines)
    slab_mod[5] = "// " + ("A" * 5800)
    slab_mod[200] = "/* LATE_LOCKING_HUNK: missing preempt_disable() around smp_cpu_id() */"
    h1_head = _commit(repo, {"src/kernel/mm/slab.c": "\n".join(slab_mod) + "\n"}, "w1: slab")

    # Worker 2 shares the SAME branch_base and modifies docs/second.md
    _git(repo, "checkout", "-b", "w2", branch_base)
    h2_head = _commit(repo, {
        "docs/second.md": "\n".join(f"doc line {i}" for i in range(1, 25)) + "\nworker2 edit\n",
    }, "w2: docs")

    # Meanwhile main changes BOTH include/kernel/smp.h (main-only contract!) AND docs/second.md (member 2's file!)
    _git(repo, "checkout", "main")
    new_main = _commit(repo, {
        "include/kernel/smp.h": (
            "\n".join(f"/* smp {i} */" for i in range(1, 25))
            + "\n/* MAIN_SMP_CONTRACT: callers must hold preempt_disable() */\nint smp_cpu_id(void);\n"
        ),
        "docs/second.md": "MAIN_SECOND_CHANGE\n" + "\n".join(f"doc line {i}" for i in range(1, 25)) + "\n",
    }, "main: smp contract and second doc")

    state = tmp_path / "state"
    state.mkdir()
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = new_main
    members = [
        {"id": "h1", "lane": "lane-13", "base_sha": branch_base, "head_sha": h1_head,
         "todo_file": "todo/03-memory-concurrency/TODO-03-advanced-allocator.md", "section": 2,
         "leased_paths": ["src/kernel/mm/slab.c"], "paths": ["src/kernel/mm/slab.c"], "summary": "slab"},
        {"id": "h2", "lane": "lane-11", "base_sha": branch_base, "head_sha": h2_head,
         "todo_file": "todo/00-infrastructure/TODO-14-worker-hosts.md", "section": 9,
         "leased_paths": ["docs/second.md"], "paths": ["docs/second.md"], "summary": "second"},
    ]
    ev, deep_ids = c._integration_read_evidence(members, deadline=time.monotonic() + 30)
    assert deep_ids == {"h1"}
    main_diff_text = "\n".join(e["text"] for e in ev if e["source"].startswith("main:diff"))
    assert "MAIN_SMP_CONTRACT" in main_diff_text
    assert "MAIN_SECOND_CHANGE" in main_diff_text
    h1_diffs = [e for e in ev if e["source"].startswith("handoff:h1:diff")]
    assert len(h1_diffs) >= 2
    assert any("LATE_LOCKING_HUNK" in e["text"] for e in h1_diffs)


def test_large_roadmap_fenced_heading_and_binary_asset_in_mixed_batch(tmp_path):
    """Late section past 131 KB with a fenced fake heading is located via todo_fence, and a binary asset in the
    batch does not raise UnicodeDecodeError or suppress kernel evidence."""
    repo = _init_repo(tmp_path)
    # Build >145 KB TODO file with a fenced fake `## 31. Fake` before the real `## 31. Real`
    filler = "\n".join(f"- [x] filler item {i}: " + ("x" * 120) for i in range(1100))
    big_todo = (
        "# Big Roadmap\n\n## 1. Intro\n```markdown\n## 31. Fake Fenced Heading\n```\n"
        + filler
        + "\n\n## 31. Real Late Section\nSee docs/specs/late-spec.md for details.\n- [ ] real item\n"
    )
    assert len(big_todo.encode("utf-8")) > 140_000
    base = _commit(repo, {
        "todo/00-infrastructure/TODO-99-big.md": big_todo,
        "docs/specs/late-spec.md": "\n".join(f"late spec line {i}" for i in range(1, 20)) + "\n",
        "src/kernel/k.c": "\n".join(f"/* k {i} */" for i in range(1, 25)) + "\n",
    }, "base big todo and kernel")
    head = _commit(repo, {
        "assets/icon.png": b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR\xff\xfe\xfd",
        "src/kernel/k.c": "\n".join(f"/* k {i} */" for i in range(1, 25)) + "\nint k_added = 1;\n",
    }, "mixed binary + kernel")

    state = tmp_path / "state"
    state.mkdir()
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = base
    members = [{
        "id": "h-mix", "lane": "lane-14", "base_sha": base, "head_sha": head,
        "todo_file": "todo/00-infrastructure/TODO-99-big.md", "section": 31,
        "leased_paths": ["assets/icon.png", "src/kernel/k.c"],
        "paths": ["assets/icon.png", "src/kernel/k.c"], "summary": "mixed binary and kernel",
    }]
    ev, deep_ids = c._integration_read_evidence(members, deadline=time.monotonic() + 30)
    assert deep_ids == {"h-mix"}
    todo_evs = [e for e in ev if e["source"] == "todo/00-infrastructure/TODO-99-big.md"]
    assert todo_evs and "Real Late Section" in todo_evs[0]["text"] and "Fake Fenced Heading" not in todo_evs[0]["text"]
    assert any(e["source"] == "docs/specs/late-spec.md" for e in ev)
    assert any("k_added" in e["text"] for e in ev if e["source"].startswith("handoff:h-mix:diff"))


def test_nonzero_git_exit_fails_open_without_calling_judge(tmp_path, monkeypatch):
    """A required git command returning non-zero fails open to mechanical gates without calling mechanics.ask."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = _git(repo, "rev-parse", "HEAD")

    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))
    # Bogus head_sha makes `git diff --name-only` return non-zero
    res = c._integration_read([{"id": "h-bad", "base_sha": c.base, "head_sha": "deadbeef" * 5}])
    assert res == {}
    assert asked == []


def _make_live_stub(tmp_path: Path, members: list[dict], monkeypatch):
    repo = tmp_path / "repo"
    wt = tmp_path / "wt"
    state = tmp_path / "state"
    repo.mkdir(parents=True, exist_ok=True)
    wt.mkdir(parents=True, exist_ok=True)
    state.mkdir(parents=True, exist_ok=True)
    bus_calls: list[list[str]] = []
    check_calls: list[list[str]] = []

    monkeypatch.setattr(integrate, "fetch_base", lambda r, w: "a" * 40)
    monkeypatch.setattr(integrate, "ensure_worktree", lambda r, w, b: None)
    monkeypatch.setattr(integrate, "reset", lambda r, w, rev: None)
    monkeypatch.setattr(integrate, "bus", lambda r, *args, **kw: bus_calls.append(list(args)) or "{}")

    class StubLive(integrate.Live):
        def reconcile(self):
            return None

        def select(self, ready):
            return list(ready)

        def _assemble_by(self, batch, deadline):
            return list(batch)

        def _head(self):
            return "b" * 40

        def check(self, rem, assembled=False, deadline=None):
            check_calls.append([h["id"] for h in rem])
            return {"status": "green"}

        def _integration_read_evidence(self, rem, deadline=None, **kw):
            deep_ids = {h["id"] for h in rem if any(integrate.verify_tier.is_deep(p) for p in h.get("paths") or [])}
            return [mechanics.excerpt("batch:summary", "summary for " + ",".join(h["id"] for h in rem))], deep_ids

    lv = StubLive(repo, wt, state, sandbox=["true"], budget=120.0)
    return lv, repo, state, bus_calls, check_calls


def test_report_only_logs_decision_and_lands_on_mechanical_gates(tmp_path, monkeypatch):
    """Without an approved pair in .conclave/mechanics.json, a judge reject only reports and the batch lands."""
    members = [{"id": "h1", "head_sha": "1" * 40, "paths": ["docs/a.md"]}]
    lv, repo, _, bus_calls, _ = _make_live_stub(tmp_path, members, monkeypatch)

    def fake_ask(use, q, ev, schema, **kw):
        ans = mechanics.Answer({
            "verdicts": [{"handoff": "h1", "verdict": "reject", "category": "out-of-scope",
                          "reason": "would reject", "evidence": "docs/a.md:1"}]
        }, served="anthropic/claude-sonnet-5-5", shape="report")
        assert kw["accept"](ans)
        return ans

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    res = lv.build(members)
    assert res["members"] == ["h1"] and res["candidate"] == "b" * 40
    assert not any(c[0] == "integrate-reject" for c in bus_calls)
    recs = [json.loads(ln) for ln in (repo / mechanics.REPORT_LOG).read_text(encoding="utf-8").splitlines()]
    assert any(r.get("use") == "integration-read" and r.get("acted") is False for r in recs)


def test_acting_partial_reject_and_one_call_per_candidate(tmp_path, monkeypatch):
    """Acted partial reject disposes rejected handoff via integrate-reject --stage integration-read, re-verifies kept
    subset cleanly, and invokes the judge exactly ONCE per build."""
    members = [
        {"id": "h1", "head_sha": "1" * 40, "paths": ["src/kernel/sched.c"]},
        {"id": "h2", "head_sha": "2" * 40, "paths": ["docs/ok.md"]},
    ]
    lv, repo, _, bus_calls, check_calls = _make_live_stub(tmp_path, members, monkeypatch)
    _enable_integration_read_pair(repo)
    ask_calls = []

    def fake_ask(use, q, ev, schema, **kw):
        ask_calls.append(q)
        ans = mechanics.Answer({
            "verdicts": [
                {"handoff": "h1", "verdict": "reject", "category": "conflict",
                 "reason": "conflicts with SMP lock change on main", "evidence": "src/kernel/sched.c:44"},
                {"handoff": "h2", "verdict": "fit", "category": "none", "reason": "",
                 "evidence": "docs/ok.md matches lease"},
            ]
        }, served="anthropic/claude-sonnet-5-5", shape="approved")
        assert kw["accept"](ans)
        return ans

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    res = lv.build(members)
    assert len(ask_calls) == 1 and "DEEP_PATHS" in ask_calls[0]
    assert check_calls == [["h1", "h2"], ["h2"]]
    assert res["members"] == ["h2"] and res["candidate"] == "b" * 40
    rej = [c for c in bus_calls if c[0] == "integrate-reject"]
    assert len(rej) == 1 and rej[0][1] == "h1"
    assert rej[0][rej[0].index("--stage") + 1] == "integration-read"


def test_crash_during_artifact_write_and_real_reconcile_delivers_all_rejections(tmp_path, monkeypatch):
    """Interrupting during the FIRST artifact write still leaves both rejections in the journal; restarting with
    the REAL Live.reconcile() materializes the missing artifacts, delivers both integrate-reject calls, and clears
    the journal."""
    members = [
        {"id": "h1", "head_sha": "1" * 40, "paths": ["docs/a.md"]},
        {"id": "h2", "head_sha": "2" * 40, "paths": ["docs/b.md"]},
    ]
    lv, repo, state, bus_calls, _ = _make_live_stub(tmp_path, members, monkeypatch)
    _enable_integration_read_pair(repo)

    orig_write_art = integrate._write_artifact_atomic

    def fail_on_artifact_write(path, text):
        raise OSError("simulated disk error during first artifact write")

    def fake_ask(use, q, ev, schema, **kw):
        return mechanics.Answer({
            "verdicts": [
                {"handoff": "h1", "verdict": "reject", "category": "out-of-scope",
                 "reason": "bad h1", "evidence": "docs/a.md:1"},
                {"handoff": "h2", "verdict": "reject", "category": "shared-contract",
                 "reason": "bad h2", "evidence": "docs/b.md:2"},
            ]
        }, served="anthropic/claude-sonnet-5-5", shape="approved")

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    monkeypatch.setattr(integrate, "_write_artifact_atomic", fail_on_artifact_write)
    with pytest.raises(OSError, match="simulated disk error"):
        lv.build(members)
    monkeypatch.setattr(integrate, "_write_artifact_atomic", orig_write_art)

    # Journal holds both pending rejections BEFORE any bus call ran
    assert bus_calls == []
    j = integrate.read_journal(state)
    assert j is not None and all("dispose" in m for m in j["members"])
    attempt = j["attempt"]

    # Now run REAL Live.reconcile() against representative integrating bus records
    reconcile_bus: list[list[str]] = []
    monkeypatch.setattr(integrate, "bus", lambda r, *args, **kw: reconcile_bus.append(list(args)) or "{}")
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: {
        "h1": {"id": "h1", "state": "integrating", "attempt": attempt, "head_sha": "1" * 40},
        "h2": {"id": "h2", "state": "integrating", "attempt": attempt, "head_sha": "2" * 40},
    })
    real_live = integrate.Live(repo, tmp_path / "wt", state, sandbox=["true"])
    real_live.reconcile()

    # Both integrate-reject calls delivered, both artifacts created, journal cleared
    assert integrate.read_journal(state) is None
    assert len(reconcile_bus) == 2
    assert {c[1] for c in reconcile_bus} == {"h1", "h2"}
    for c in reconcile_bus:
        assert c[0] == "integrate-reject"
        assert c[c.index("--stage") + 1] == "integration-read"
        art = Path(c[c.index("--artifact") + 1])
        assert art.is_file() and "stage: integration-read" in art.read_text(encoding="utf-8")


def test_shadow_cycle_shares_deadline_and_logs_acted_false_even_when_approved(tmp_path, monkeypatch):
    """Shadow Cycle.run shares the candidate's remaining deadline with integration-read, logs acted=false via
    mechanics.report_only even when a pair is approved, keeps verdict 'land', and surfaces integration_read in
    compare()."""
    repo = _init_repo(tmp_path)
    base = _git(repo, "rev-parse", "HEAD")
    head = _commit(repo, {"docs/shadow.md": "\n".join(f"s{i}" for i in range(10)) + "\n"}, "shadow handoff")
    _enable_integration_read_pair(repo)
    state = tmp_path / "state"
    state.mkdir()

    monkeypatch.setattr(integrate, "fetch_base", lambda r, w: base)
    monkeypatch.setattr(integrate, "ensure_worktree", lambda r, w, b: None)
    monkeypatch.setattr(integrate, "reset", lambda r, w, rev: None)

    seen_deadlines: list[float | None] = []

    class StubCycle(integrate.Cycle):
        def picks(self, ready):
            return list(ready)

        def assemble(self, batch):
            return list(batch), []

        def check(self, rem, assembled=False, deadline=None):
            seen_deadlines.append(deadline)
            return {"status": "green", "paths": ["docs/shadow.md"]}

    def fake_ask(use, q, ev, schema, **kw):
        seen_deadlines.append(kw.get("deadline"))
        ans = mechanics.Answer({
            "verdicts": [{"handoff": "h-shadow", "verdict": "reject", "category": "spec-drift",
                          "reason": "shadow report-only flag", "evidence": "docs/shadow.md:1"}]
        }, served="anthropic/claude-sonnet-5-5", shape="approved")
        assert kw["accept"](ans)
        return ans

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    c = StubCycle(repo, repo, state, sandbox=["true"], budget=60.0)
    h = {"id": "h-shadow", "lane": "lane-11", "base_sha": base, "head_sha": head,
         "todo_file": "todo/00-infrastructure/TODO-14-worker-hosts.md", "section": 9,
         "leased_paths": ["docs/shadow.md"], "paths": ["docs/shadow.md"], "summary": "shadow doc"}
    obs = c.run([h])
    # Check and integration-read received the EXACT same candidate deadline (no fresh budget!)
    assert len(seen_deadlines) == 2 and seen_deadlines[0] == seen_deadlines[1]
    assert len(obs) == 1 and obs[0]["verdict"] == "land"
    assert obs[0]["integration_read"]["verdict"] == "reject"
    # Decision log must record acted=False even though the pair is approved!
    recs = [json.loads(ln) for ln in (repo / mechanics.REPORT_LOG).read_text(encoding="utf-8").splitlines()]
    assert any(r.get("use") == "integration-read" and r.get("acted") is False for r in recs)
    assert not any(r.get("use") == "integration-read" and r.get("acted") is True for r in recs)
    comp = integrate.compare(obs, {
        "h-shadow": {"state": "landed", "head_sha": head, "pre_integration_main_sha": base, "landing_mode": "verified"}
    })
    assert comp["counted"] == 1 and comp["landed_with_read"] == 0 and len(comp["read_disagreements"]) == 1
    assert comp["disagreements"] == []
    assert comp["rows"][0]["integration_read"]["verdict"] == "reject"
    # Even if 10 mechanical agreements exist, a shadow reject against a main landing blocks live admission!
    assert integrate.admits_new_batch(state, {**comp, "passes": True, "landed_with_read": 10}, repo) is False


def test_joint_switchover_blocks_live_admission_until_integration_read_approved(tmp_path):
    """admits_new_batch(state, rec, repo) refuses live promotion until BOTH an approved replay pair exists in
    .conclave/mechanics.json AND at least `needed` landed handoffs carry fit integration_read verdicts with zero
    read_disagreements."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    passing_with_reads = {
        "passes": True, "counted": 10, "needed": 10, "disagreements": [],
        "landed_with_read": 10, "read_disagreements": [],
        "compare_rev": integrate.COMPARE_CACHE_REV,
    }
    passing_no_reads = {**passing_with_reads, "landed_with_read": 0}
    passing_with_reject = {**passing_with_reads, "read_disagreements": [{"handoff": "h1"}]}
    assert integrate.admits_new_batch(state, passing_with_reads, repo) is False
    _enable_integration_read_pair(repo)
    assert integrate.admits_new_batch(state, passing_no_reads, repo) is False
    assert integrate.admits_new_batch(state, passing_with_reject, repo) is False
    assert integrate.admits_new_batch(state, passing_with_reads, repo) is True


def test_replay_integration_read_refuses_unpinned_and_ignores_checkout_head(tmp_path, monkeypatch):
    """replay_integration_read refuses missing/unpinned/unchanged-candidate/fabricated-outcome/incomplete-sample
    datasets before asking the judge, requires recorded bus provenance and the full 10-landed + rejected sample,
    and moving the replay checkout's HEAD never alters historical evidence extracted at pinned candidate_rev."""
    assert "integration-read" in mechanics_replay.REPLAYS
    ok_missing, info_missing = mechanics_replay.replay_integration_read(cases_path=tmp_path / "absent.json", repo=tmp_path)
    assert ok_missing is False and info_missing["cases"] == 0

    repo = _init_repo(tmp_path)
    handoffs_file = tmp_path / "handoffs.json"
    handoffs_file.write_text(json.dumps({"handoffs": {}}), encoding="utf-8")

    # Unpinned fake dataset with "not-a-commit" must fail BEFORE asking the judge
    bad_ds = tmp_path / "unpinned.json"
    bad_ds.write_text(json.dumps({
        "cases": [
            {"name": "fake1", "decision_base": "not-a-commit", "candidate_rev": "not-a-commit",
             "historical_outcome": "landed", "expected": {"h1": "fit"}, "members": [{"id": "h1"}]},
            {"name": "fake2", "decision_base": "not-a-commit", "candidate_rev": "not-a-commit",
             "historical_outcome": "rejected", "expected": {"h2": "reject"}, "members": [{"id": "h2"}]},
        ]
    }), encoding="utf-8")
    asked_bad = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked_bad.append(a))
    ok_bad, _ = mechanics_replay.replay_integration_read(cases_path=bad_ds, repo=repo, handoffs_path=handoffs_file)
    assert ok_bad is False and asked_bad == []

    # Build 10 distinct landed handoffs + 1 rejected handoff, each with real commits and distinct candidate_rev
    base = _commit(repo, {
        **{f"docs/f{i}.md": "\n".join(f"a{i}_{j}" for j in range(10)) + "\n" for i in range(10)},
        "docs/bad.md": "\n".join(f"b{j}" for j in range(10)) + "\n",
    }, "base")
    recorded_bus: dict[str, dict] = {}
    full_cases: list[dict] = []
    for i in range(10):
        hid = f"h-land-{i}"
        _git(repo, "checkout", "-b", f"land-{i}", base)
        hsha = _commit(repo, {f"docs/f{i}.md": "\n".join(f"a{i}_{j}" for j in range(10)) + f"\nok {i}\n"}, f"land {i}")
        recorded_bus[hid] = {
            "id": hid, "state": "landed", "base_sha": base, "head_sha": hsha,
            "pre_integration_main_sha": base, "landing_mode": "verified",
        }
        full_cases.append({
            "name": f"hist-fit-{i}", "decision_base": base, "candidate_rev": hsha, "historical_outcome": "landed",
            "expected": {hid: "fit"},
            "members": [{"id": hid, "lane": "lane-11", "base_sha": base, "head_sha": hsha,
                         "todo_file": "t", "section": i + 1, "leased_paths": [f"docs/f{i}.md"], "summary": "ok"}],
        })
    _git(repo, "checkout", "-b", "rej-0", base)
    h_bad = _commit(repo, {"docs/bad.md": "\n".join(f"b{j}" for j in range(10)) + "\nscope creep\n"}, "bad")
    _git(repo, "checkout", "main")
    recorded_bus["h-rej"] = {
        "id": "h-rej", "state": "rejected", "base_sha": base, "head_sha": h_bad, "reject_main_sha": base,
    }
    rej_case = {
        "name": "hist-reject", "decision_base": base, "candidate_rev": h_bad, "historical_outcome": "rejected",
        "expected": {"h-rej": "reject"},
        "members": [{"id": "h-rej", "lane": "lane-12", "base_sha": base, "head_sha": h_bad,
                     "todo_file": "t", "section": 99, "leased_paths": ["docs/other.md"], "summary": "bad"}],
    }
    full_cases.append(rej_case)
    handoffs_file.write_text(json.dumps({"handoffs": recorded_bus}), encoding="utf-8")
    shadow_state = tmp_path / "shadow_state"
    shadow_state.mkdir()

    # Negative 0: 10 genuine bus landings that were NEVER shadowed (no shadow ledger) MUST be refused!
    ds = tmp_path / "cases.json"
    ds.write_text(json.dumps({"cases": full_cases}), encoding="utf-8")
    ok_unobs, info_unobs = mechanics_replay.replay_integration_read(
        cases_path=ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert ok_unobs is False and "shadow ledger" in info_unobs["reason"] and asked_bad == []

    # Seed the qualifying shadow ledger with observations for all 10 shadow landings
    shadow_obs = [
        {
            "handoff": f"h-land-{i}", "head_sha": recorded_bus[f"h-land-{i}"]["head_sha"],
            "base": base, "verdict": "land", "members": [f"h-land-{i}"], "solo": True, "reason": "ok",
            "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            "integration_read": {"verdict": "fit", "category": "none"},
        }
        for i in range(10)
    ]
    (shadow_state / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(shadow_obs), "sha256": integrate.ledger_hash(shadow_obs),
                    "records": shadow_obs}),
        encoding="utf-8",
    )

    # Negative 1: unchanged candidate (candidate_rev == decision_base) refused BEFORE asking judge
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    unchanged_ds = tmp_path / "unchanged.json"
    unchanged_cases = [dict(full_cases[0], candidate_rev=base)] + full_cases[1:]
    unchanged_ds.write_text(json.dumps({"cases": unchanged_cases}), encoding="utf-8")
    ok_unch, _ = mechanics_replay.replay_integration_read(
        cases_path=unchanged_ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert ok_unch is False and asked_bad == []

    # Negative 2: incomplete shadow sample (< 10 landed handoffs) refused BEFORE asking judge
    short_ds = tmp_path / "short.json"
    short_ds.write_text(json.dumps({"cases": [full_cases[0], rej_case]}), encoding="utf-8")
    ok_short, info_short = mechanics_replay.replay_integration_read(
        cases_path=short_ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert ok_short is False and "shadow sample" in info_short["reason"] and asked_bad == []

    # Negative 3: fabricated outcome label (h-rej labelled landed in dataset, bus says rejected) refused!
    fab_ds = tmp_path / "fabricated.json"
    fab_cases = full_cases[:-1] + [dict(rej_case, historical_outcome="landed", expected={"h-rej": "fit"}),
                                    dict(full_cases[0], name="fake-rej", historical_outcome="rejected",
                                         expected={"h-land-0": "reject"})]
    fab_ds.write_text(json.dumps({"cases": fab_cases}), encoding="utf-8")
    ok_fab, _ = mechanics_replay.replay_integration_read(
        cases_path=fab_ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert ok_fab is False and asked_bad == []

    # Negative 4: substituted candidate touching same filename docs/f0.md with unrelated content refused!
    _git(repo, "checkout", "-b", "unrelated-f0", base)
    h_unrel = _commit(repo, {"docs/f0.md": "\n".join(f"a0_{j}" for j in range(10)) + "\nTOTALLY UNRELATED\n"}, "unrel")
    _git(repo, "checkout", "main")
    sub_ds = tmp_path / "substituted.json"
    sub_cases = [dict(full_cases[0], candidate_rev=h_unrel)] + full_cases[1:]
    sub_ds.write_text(json.dumps({"cases": sub_cases}), encoding="utf-8")
    ok_sub, info_sub = mechanics_replay.replay_integration_read(
        cases_path=sub_ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert ok_sub is False and "batch reconstruction" in info_sub["reason"] and asked_bad == []

    # Positive: full 10-landed + 1-rejected pinned dataset matching bus + shadow ledger passes
    captured_ev: list[list[dict]] = []

    def fake_ask(use, q, ev, schema, **kw):
        captured_ev.append(ev)
        text = "\n".join(e["text"] for e in ev)
        if "handoff h-rej " in text:
            verdicts = [{"handoff": "h-rej", "verdict": "reject", "category": "out-of-scope",
                         "reason": "outside lease", "evidence": "docs/bad.md not in docs/other.md"}]
        else:
            hid = next(f"h-land-{i}" for i in range(10) if f"handoff h-land-{i} " in text)
            verdicts = [{"handoff": hid, "verdict": "fit", "category": "none", "reason": "", "evidence": "fits"}]
        ans = mechanics.Answer({"verdicts": verdicts}, served="anthropic/claude-sonnet-5-5", shape="pinned")
        assert kw["accept"](ans)
        return ans

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    passed1, detail1 = mechanics_replay.replay_integration_read(
        cases_path=ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert passed1 is True and detail1["hits"] == detail1["cases"] == 11
    ev_before = list(captured_ev)
    captured_ev.clear()

    # Advance checkout HEAD on main: historical replay evidence MUST remain byte-identical!
    _commit(repo, {"docs/f0.md": "unrelated future main edit\n"}, "later main move")
    passed2, _ = mechanics_replay.replay_integration_read(
        cases_path=ds, repo=repo, handoffs_path=handoffs_file, state_dir=shadow_state,
    )
    assert passed2 is True and captured_ev == ev_before


def test_reconcile_repairs_empty_and_truncated_rejection_artifacts(tmp_path, monkeypatch):
    """If an empty or truncated artifact file exists on disk before restart, Live.reconcile() atomically restores
    the exact journaled artifact text before replaying integrate-reject."""
    repo = tmp_path / "repo"
    wt = tmp_path / "wt"
    state = tmp_path / "state"
    repo.mkdir()
    wt.mkdir()
    state.mkdir()
    art1 = state / "artifacts" / "h1-integration-read-att1.log"
    art2 = state / "artifacts" / "h2-integration-read-att1.log"
    art1.parent.mkdir(parents=True)
    art1.write_text("", encoding="utf-8")            # empty file
    art2.write_text("stage: integrat", encoding="utf-8")  # truncated file
    full1 = "stage: integration-read\nhandoff: h1\nevidence: complete 1\n"
    full2 = "stage: integration-read\nhandoff: h2\nevidence: complete 2\n"
    integrate.write_journal(state, {
        "attempt": "att1", "base": "a" * 40, "phase": "building",
        "members": [
            {"id": "h1", "head_sha": "1" * 40, "dispose": {
                "args": ["integrate-reject", "h1", "--stage", "integration-read", "--reason", "r1",
                         "--artifact", str(art1), "--attempt", "att1", "--tree", str(wt)],
                "head_sha": "1" * 40, "artifact_path": str(art1), "artifact_text": full1,
            }},
            {"id": "h2", "head_sha": "2" * 40, "dispose": {
                "args": ["integrate-reject", "h2", "--stage", "integration-read", "--reason", "r2",
                         "--artifact", str(art2), "--attempt", "att1", "--tree", str(wt)],
                "head_sha": "2" * 40, "artifact_path": str(art2), "artifact_text": full2,
            }},
        ],
    })
    sent: list[list[str]] = []
    monkeypatch.setattr(integrate, "bus", lambda r, *args, **kw: sent.append(list(args)) or "{}")
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: {
        "h1": {"id": "h1", "state": "integrating", "attempt": "att1", "head_sha": "1" * 40},
        "h2": {"id": "h2", "state": "integrating", "attempt": "att1", "head_sha": "2" * 40},
    })
    integrate.Live(repo, wt, state, sandbox=["true"]).reconcile()
    assert len(sent) == 2
    assert art1.read_text(encoding="utf-8") == full1
    assert art2.read_text(encoding="utf-8") == full2


def test_many_worker_paths_and_large_earlier_header_do_not_crowd_out_main_shared_contract(tmp_path):
    """65 alphabetically-early unchanged worker paths AND a huge earlier-sorting kernel header (>12 KB diff)
    never crowd out include/kernel/smp.h in main:diff thanks to round-robin slice allocation."""
    repo = _init_repo(tmp_path)
    init_files = {f"a{i:02d}.txt": "\n".join(f"line {j}" for j in range(10)) + "\n" for i in range(65)}
    init_files["include/kernel/aaa_big.h"] = "\n".join(f"/* aaa {j} */" for j in range(60)) + "\n"
    init_files["include/kernel/smp.h"] = "\n".join(f"/* smp {j} */" for j in range(15)) + "\nint old_smp(void);\n"
    base = _commit(repo, init_files, "base 65 files")
    _git(repo, "checkout", "-b", "w65", base)
    w_edits = {f"a{i:02d}.txt": "\n".join(f"line {j}" for j in range(10)) + f"\nw {i}\n" for i in range(65)}
    w_head = _commit(repo, w_edits, "worker edits 65 early files")
    _git(repo, "checkout", "main")
    big_hdr = "\n".join(f"/* aaa {j} */" for j in range(60)) + "\n" + "\n".join(f"// {k:03d} " + ("X" * 500) for k in range(30)) + "\n"
    new_main = _commit(repo, {
        "include/kernel/aaa_big.h": big_hdr,
        "include/kernel/smp.h": "\n".join(f"/* smp {j} */" for j in range(15)) + "\nint NEW_SMP_CONTRACT(void);\n",
    }, "main updates huge header and smp contract")

    state = tmp_path / "state"
    state.mkdir()
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = new_main
    ev, _ = c._integration_read_evidence([{
        "id": "h65", "lane": "lane-11", "base_sha": base, "head_sha": w_head,
        "todo_file": "t", "section": 1, "leased_paths": [], "summary": "65 files",
    }], deadline=time.monotonic() + 30)
    main_diff = "\n".join(e["text"] for e in ev if e["source"].startswith("main:diff"))
    assert "NEW_SMP_CONTRACT" in main_diff


def test_atomic_artifact_write_handles_short_os_write_and_fails_on_zero_write(tmp_path, monkeypatch):
    """_write_artifact_atomic loops until all bytes are written on short os.write, and aborts without replacing
    the destination if os.write returns 0."""
    import os as _os

    target = tmp_path / "art.log"
    payload = "complete artifact payload " * 20
    real_write = _os.write

    def short_write(fd, data):
        return real_write(fd, bytes(data)[:7])

    monkeypatch.setattr(_os, "write", short_write)
    integrate._write_artifact_atomic(target, payload)
    assert target.read_text(encoding="utf-8") == payload

    target2 = tmp_path / "art2.log"
    monkeypatch.setattr(_os, "write", lambda fd, data: 0)
    with pytest.raises(OSError, match="short write"):
        integrate._write_artifact_atomic(target2, payload)
    assert not target2.exists()


def test_push_rebuild_bounds_integration_read_via_real_lander_push_and_restart(tmp_path, monkeypatch):
    """Drive moved-main push refusals through the real Lander.push() -> _return() -> _rebuild() controller with
    real persisted rebuilds.json retry accounting and a simulated process restart mid-sequence, verifying
    integration-read runs once per distinct candidate (1 initial + PUSH_TRIES rebuilds) through exhaustion."""
    import contextlib

    members = [{"id": "h1", "head_sha": "1" * 40, "paths": ["docs/a.md"]}]
    repo = tmp_path / "repo"
    wt = tmp_path / "wt"
    state = tmp_path / "state"
    repo.mkdir()
    wt.mkdir()
    state.mkdir()
    _enable_integration_read_pair(repo)
    bases = [f"{i:040x}" for i in range(1, integrate.PUSH_TRIES + 5)]
    base_idx = [0]
    ask_calls: list[tuple[str, str]] = []
    bus_state = {"h1": {"id": "h1", "state": "ready", "head_sha": "1" * 40, "paths": ["docs/a.md"]}}

    def fake_bus(r, *args, **kw):
        verb = args[0] if args else ""
        if verb == "integrate-begin":
            bus_state["h1"]["state"] = "integrating"
            bus_state["h1"]["attempt"] = args[args.index("--attempt") + 1]
        elif verb == "integrate-requeue":
            bus_state["h1"]["state"] = "ready"
            bus_state["h1"].pop("attempt", None)
        return "{}"

    monkeypatch.setattr(integrate, "fetch_base", lambda r, w: bases[base_idx[0]])
    monkeypatch.setattr(integrate, "fetch_published", lambda r: bases[base_idx[0]])
    monkeypatch.setattr(integrate, "_ancestor", lambda r, a, b: False)
    monkeypatch.setattr(integrate, "ensure_worktree", lambda r, w, b: None)
    monkeypatch.setattr(integrate, "reset", lambda r, w, rev: None)
    monkeypatch.setattr(integrate, "bus", fake_bus)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: {k: dict(v) for k, v in bus_state.items()})
    monkeypatch.setattr(integrate, "push_lock", lambda: contextlib.nullcontext())

    def fake_ask(use, q, ev, schema, **kw):
        ask_calls.append((bases[base_idx[0]], f"c{base_idx[0]:039x}"))
        return mechanics.Answer({
            "verdicts": [{"handoff": "h1", "verdict": "fit", "category": "none", "reason": "", "evidence": "fits main"}]
        }, served="anthropic/claude-sonnet-5-5", shape="approved")

    monkeypatch.setattr(mechanics, "ask", fake_ask)

    class StubLander(integrate.Lander):
        def reconcile(self):
            return None

        def select(self, ready):
            return list(ready)

        def _assemble_by(self, batch, deadline):
            for h in batch:
                bus_state[h["id"]]["state"] = "integrating"
                bus_state[h["id"]]["attempt"] = self.attempt
            return list(batch)

        def _head(self):
            return f"c{base_idx[0]:039x}"

        def check(self, rem, assembled=False, deadline=None):
            return {"status": "green"}

        def _integration_read_evidence(self, rem, deadline=None, **kw):
            return [mechanics.excerpt("batch:summary", f"base={self.base}")], set()

        def _pre_push(self, cand, tip):
            return None

        def _push(self, cand):
            # Advance main and simulate non-fast-forward rejection on every push attempt
            base_idx[0] += 1
            raise integrate.PushRejected("non-fast-forward")

    # Phase 1: build initial candidate, then interrupt after first push refusal writes returning journal
    lander1 = StubLander(repo, wt, state, sandbox=["true"], budget=120.0)
    lander1.admit = lambda: True
    built = lander1.build(members, pushes=0)
    assert built["members"] == ["h1"] and len(ask_calls) == 1
    j0 = integrate.read_journal(state)
    assert j0 is not None
    # Simulate crash right after _return journals the first rebuild request
    crash_j = dict(j0, phase="returning", returning={"kind": "rebuild", "why": "push rejected"})
    integrate.write_journal(state, crash_j)

    # Phase 2: fresh StubLander restarts from persisted journal via real land() -> resume() -> _return() -> _rebuild()
    # -> build() -> push() using real rebuilds.json persistence until PUSH_TRIES is exhausted!
    base_idx[0] += 1
    lander2 = StubLander(repo, wt, state, sandbox=["true"], budget=120.0)
    lander2.admit = lambda: True
    res = lander2.land(lambda: [dict(bus_state["h1"])])
    assert "gave_up" in res
    assert len(ask_calls) == 1 + integrate.PUSH_TRIES
    assert len(set(ask_calls)) == 1 + integrate.PUSH_TRIES


def test_disagreement_correction_requires_three_subsequent_shadow_landings(tmp_path):
    """Q152: an unresolved read disagreement makes compare()['passes'] False; correcting that disagreement
    still withholds passes and admits_new_batch until 3 subsequent distinct shadow landings with fit reads."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    base = "b" * 40
    handoffs = {}
    obs = []
    for i in range(10):
        hid = f"h{i}"
        hsha = f"{i:040x}"
        handoffs[hid] = {"state": "landed", "head_sha": hsha, "pre_integration_main_sha": base, "landing_mode": "verified"}
        ir = {"verdict": "reject" if i == 9 else "fit", "category": "conflict" if i == 9 else "none"}
        obs.append({"handoff": hid, "head_sha": hsha, "base": base, "verdict": "land",
                    "solo": True, "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": ir})

    # Unresolved read disagreement: passes MUST be False and admission refused
    rec_dis = integrate.compare(obs, handoffs)
    assert len(rec_dis["read_disagreements"]) == 1
    assert rec_dis["passes"] is False
    assert integrate.admits_new_batch(state, rec_dis, repo) is False

    # Correct h9 with a later fit observation on the same base: still needs 3 MORE distinct shadow landings!
    obs.append({"handoff": "h9", "head_sha": f"{9:040x}", "base": base, "verdict": "land",
                "solo": True, "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                "integration_read": {"verdict": "fit", "category": "none"}})
    rec_corr = integrate.compare(obs, handoffs)
    assert rec_corr["read_disagreements"] == []
    assert rec_corr["post_correction_needed"] == 3 and rec_corr["post_correction_counted"] == 0
    assert rec_corr["passes"] is False
    assert integrate.admits_new_batch(state, rec_corr, repo) is False

    # Add 2 subsequent distinct shadow landings -> still not enough
    for j in range(10, 12):
        hid = f"h{j}"
        hsha = f"{j:040x}"
        handoffs[hid] = {"state": "landed", "head_sha": hsha, "pre_integration_main_sha": base, "landing_mode": "verified"}
        obs.append({"handoff": hid, "head_sha": hsha, "base": base, "verdict": "land",
                    "solo": True, "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                    "integration_read": {"verdict": "fit", "category": "none"}})
    rec_two = integrate.compare(obs, handoffs)
    assert rec_two["post_correction_counted"] == 2 and rec_two["passes"] is False
    assert integrate.admits_new_batch(state, rec_two, repo) is False

    # Add the 3rd subsequent distinct shadow landing with fit read -> passes and admission succeed!
    hid = "h12"
    hsha = f"{12:040x}"
    handoffs[hid] = {"state": "landed", "head_sha": hsha, "pre_integration_main_sha": base, "landing_mode": "verified"}
    obs.append({"handoff": hid, "head_sha": hsha, "base": base, "verdict": "land",
                "solo": True, "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                "integration_read": {"verdict": "fit", "category": "none"}})
    rec_three = integrate.compare(obs, handoffs)
    assert rec_three["post_correction_counted"] == 3 and rec_three["post_correction_landed_with_read"] == 3
    assert rec_three["passes"] is True
    assert integrate.admits_new_batch(state, rec_three, repo) is True


def test_compare_cache_upgrade_invalidates_previous_passing_record_with_rejected_read(tmp_path, monkeypatch):
    """An upgrade from the previous compare-cache format (no compare_rev / read_disagreements) cannot reuse an
    old passing cache record when observations contain a rejected integration-read."""
    import hashlib

    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    base = _git(repo, "rev-parse", "HEAD")

    # Old-format record passed directly to admits_new_batch must be refused
    old_rec = {"passes": True, "counted": 10, "needed": 10, "disagreements": [], "landed_with_read": 10}
    assert integrate.admits_new_batch(state, old_rec, repo) is False

    # Seed observations.json with 10 landed handoffs where one has integration_read.verdict == "reject"
    handoffs = {}
    obs = []
    for i in range(10):
        hid = f"h{i}"
        hsha = f"{i:040x}"
        handoffs[hid] = {"state": "landed", "head_sha": hsha, "pre_integration_main_sha": base, "landing_mode": "verified"}
        obs.append({
            "handoff": hid, "head_sha": hsha, "base": base, "verdict": "land",
            "members": [hid], "solo": True, "reason": "ok",
            "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            "integration_read": {"verdict": "reject" if i == 0 else "fit"},
        })
    (state / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )

    # Write a previous-format compare-cache.json keyed without compare_rev claiming passes=True
    old_key = hashlib.sha256(
        json.dumps({"obs": obs, "bad": 0, "handoffs": handoffs, "tip": base,
                    "verifier_rev": integrate.SHADOW_VERIFIER_REV}, sort_keys=True, default=str).encode("utf-8")
    ).hexdigest()
    (state / "compare-cache.json").write_text(json.dumps({"key": old_key, "rec": old_rec}), encoding="utf-8")

    monkeypatch.setattr(integrate, "published_tip", lambda r: base)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    fresh = integrate._compare(state, repo, locked=True, handoffs=handoffs)
    assert fresh["compare_rev"] == integrate.COMPARE_CACHE_REV
    assert len(fresh["read_disagreements"]) == 1
    assert fresh["passes"] is False
    assert integrate.admits_new_batch(state, fresh, repo) is False


def test_three_competing_large_headers_covered_and_omitted_essential_fails_open(tmp_path, monkeypatch):
    """Three competing large shared-contract headers on main all get covered (including include/kernel/smp.h);
    when MAX_EXCERPTS cannot fit all essential contracts, _integration_read fails open without issuing an acted verdict."""
    repo = _init_repo(tmp_path)
    filler = [f"/* pad line {i:03d}: " + ("x" * 70) + " */" for i in range(120)]
    base = _commit(repo, {
        "include/kernel/a.h": "\n".join(filler) + "\n",
        "include/kernel/b.h": "\n".join(filler) + "\n",
        "include/kernel/smp.h": "\n".join(filler) + "\n",
        "docs/work.md": "\n".join(f"w{i}" for i in range(10)) + "\n",
    }, "base")
    _git(repo, "checkout", "-b", "w1", base)
    h1 = _commit(repo, {"docs/work.md": "\n".join(f"w{i}" for i in range(10)) + "\nworker change\n"}, "w1")
    _git(repo, "checkout", "main")
    mod_a = list(filler)
    mod_b = list(filler)
    mod_s = list(filler)
    for k in range(0, 120, 6):
        mod_a[k] = f"int a_sym_{k}(void); /* " + ("a" * 60) + " */"
        mod_b[k] = f"int b_sym_{k}(void); /* " + ("b" * 60) + " */"
    mod_s[50] = "void smp_new_barrier_contract(uint64_t flags);"
    main_tip = _commit(repo, {
        "include/kernel/a.h": "\n".join(mod_a) + "\n",
        "include/kernel/b.h": "\n".join(mod_b) + "\n",
        "include/kernel/smp.h": "\n".join(mod_s) + "\n",
    }, "three large main headers")

    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = main_tip
    members = [{"id": "h1", "lane": "lane-11", "base_sha": base, "head_sha": h1,
                "todo_file": "todo/x.md", "section": 1, "leased_paths": ["docs/work.md"], "summary": "work"}]

    omitted: list[str] = []
    ev, _ = c._integration_read_evidence(members, omitted_essential_out=omitted)
    main_diff_text = "\n".join(e["text"] for e in ev if e["source"].startswith("main:diff"))
    assert omitted == []
    assert "include/kernel/a.h" in main_diff_text
    assert "include/kernel/b.h" in main_diff_text
    assert "include/kernel/smp.h" in main_diff_text
    assert "smp_new_barrier_contract" in main_diff_text

    # When MAX_EXCERPTS is tight enough to omit essential contracts, _integration_read fails open without calling ask()
    asked = []
    monkeypatch.setattr(mechanics, "MAX_EXCERPTS", 3)
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))
    res = c._integration_read(members)
    assert res == {} and asked == []


def test_omitted_new_header_complete_edit_and_unavailable_blob_fail_open(tmp_path, monkeypatch):
    """Newly added essential header, complete-file edit, or unavailable blob cannot count as substantive
    contract coverage: omitted_essential records the path and _integration_read fails open without acting."""
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"include/kernel/full.h": "int old_a;\nint old_b;\n"}, "base")
    _git(repo, "checkout", "-b", "new-hdr", base)
    h_new = _commit(repo, {"include/kernel/new.h": "void new_api(void);\n"}, "add new header")
    _git(repo, "checkout", "-b", "full-edit", base)
    h_full = _commit(repo, {"include/kernel/full.h": "int new_a;\nint new_b;\n"}, "complete edit")
    _git(repo, "checkout", "main")

    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = base
    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))

    # 1. Newly added include/kernel/new.h -> omitted notice must NOT count as coverage
    om1: list[str] = []
    c._integration_read_evidence([{"id": "h-new", "base_sha": base, "head_sha": h_new}], omitted_essential_out=om1)
    assert "include/kernel/new.h" in om1
    assert c._integration_read([{"id": "h-new", "base_sha": base, "head_sha": h_new}]) == {}

    # 2. Complete-file edit of include/kernel/full.h -> omitted notice must NOT count as coverage
    om2: list[str] = []
    c._integration_read_evidence([{"id": "h-full", "base_sha": base, "head_sha": h_full}], omitted_essential_out=om2)
    assert "include/kernel/full.h" in om2
    assert c._integration_read([{"id": "h-full", "base_sha": base, "head_sha": h_full}]) == {}

    # 3. Unavailable blob during diff check -> omitted notice must NOT count as coverage
    om3: list[str] = []
    diff_txt = "diff --git a/include/kernel/x.h b/include/kernel/x.h\n@@ -1,1 +1,1 @@\n-old\n+new\n"
    integrate._bounded_diff_excerpts("handoff:h:diff", diff_txt, {"include/kernel/x.h": None},
                                     {"include/kernel/x.h": "new\n"}, max_excerpts=2, omitted_out=om3)
    assert "include/kernel/x.h" in om3
    assert asked == []


def test_multi_member_budget_exhaustion_accounts_for_all_members_and_fails_open(tmp_path, monkeypatch):
    """When member 0 edits 38 large kernel headers and member 1 is also deep, member 0 cannot silently starve
    member 1: member 1 still gets metadata, omitted essential paths are recorded, and _integration_read fails open."""
    repo = _init_repo(tmp_path)
    filler = [f"/* pad {i:03d}: " + ("p" * 70) + " */" for i in range(60)]
    base_files = {f"include/kernel/h{k:02d}.h": "\n".join(filler) + "\n" for k in range(38)}
    base_files["include/kernel/m2_deep.h"] = "\n".join(filler) + "\n"
    base = _commit(repo, base_files, "base 39 headers")

    _git(repo, "checkout", "-b", "m1", base)
    m1_files = {}
    for k in range(38):
        mod = list(filler)
        for j in range(0, 60, 5):
            mod[j] = f"int m1_h{k}_{j}(void); /* " + ("a" * 55) + " */"
        m1_files[f"include/kernel/h{k:02d}.h"] = "\n".join(mod) + "\n"
    h1 = _commit(repo, m1_files, "m1 38 headers")

    _git(repo, "checkout", "-b", "m2", base)
    mod2 = list(filler)
    mod2[20] = "void m2_critical_contract(uint64_t x);"
    h2 = _commit(repo, {"include/kernel/m2_deep.h": "\n".join(mod2) + "\n"}, "m2 deep header")
    _git(repo, "checkout", "main")

    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    c.base = base
    members = [
        {"id": "h1", "base_sha": base, "head_sha": h1, "todo_file": "t", "section": 1},
        {"id": "h2", "base_sha": base, "head_sha": h2, "todo_file": "t", "section": 2},
    ]
    omitted: list[str] = []
    ev, deep_ids = c._integration_read_evidence(members, omitted_essential_out=omitted)
    assert deep_ids == {"h1", "h2"}
    # Member 2 MUST still receive its metadata excerpt (not starved by member 1)
    assert any(e["source"] == "handoff:h2:meta" for e in ev)
    # Omitted essential headers MUST be recorded and cause _integration_read to fail open without calling ask()
    assert len(omitted) > 0
    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))
    assert c._integration_read(members) == {} and asked == []


def test_step_correction_replay_clears_read_disagreement_and_requires_three_landings(tmp_path, monkeypatch):
    """Production correction path through _step(): touching replay-retry schedules replay_on_base(force_reeval=True)
    for an unresolved integration-read disagreement, preserves the original observation, and still requires 3
    subsequent distinct shadow landings before passes/admission become True."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    base = _git(repo, "rev-parse", "HEAD")

    handoffs = {}
    obs = []
    for i in range(10):
        hid = f"h{i}"
        hsha = f"{i:040x}"
        handoffs[hid] = {
            "id": hid, "state": "landed", "head_sha": hsha,
            "pre_integration_main_sha": base, "landing_mode": "verified",
        }
        obs.append({
            "handoff": hid, "head_sha": hsha, "base": base, "verdict": "land",
            "members": [hid], "solo": True, "reason": "ok", "at": 1700000000.0 + i,
            "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            "integration_read": {"verdict": "reject" if i == 9 else "fit"},
        })
    (state / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )
    # Touch replay-retry with a timestamp AFTER the rejected observation (simulating operator fix)
    retry_marker = state / "replay-retry"
    retry_marker.write_text("retry reads\n", encoding="utf-8")

    replayed: list[tuple[str, str, bool]] = []

    class StubCycle(integrate.Cycle):
        def replay_on_base(
            self, h, ubase, *, force_reeval=False, supersedes=None, require_read=False, batch_members=None,
        ):
            replayed.append((h["id"], ubase, force_reeval, require_read))
            # Append corrected observation preserving original observation
            cur_obs, _ = integrate.read_ledger(self.state)
            corrected = {
                "handoff": h["id"], "head_sha": h["head_sha"], "base": ubase, "verdict": "land",
                "members": [h["id"]], "solo": True, "reason": "ok", "at": time.time() + 5.0,
                "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                "integration_read": {"verdict": "fit", "category": "none"},
            }
            new_obs = cur_obs + [corrected]
            (self.state / integrate.LEDGER).write_text(
                json.dumps({"schema": 1, "count": len(new_obs), "sha256": integrate.ledger_hash(new_obs),
                            "records": new_obs}),
                encoding="utf-8",
            )
            return [corrected]

    monkeypatch.setattr(integrate, "Cycle", StubCycle)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: dict(handoffs))
    monkeypatch.setattr(integrate, "published_tip", lambda r: base)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    ns = type("Args", (), {"worktree": tmp_path / "wt"})()
    assert integrate._step(ns, state, repo) == 0

    # Production _step() scheduled the correction replay with require_read=True on h9's exact decision base
    assert replayed == [("h9", base, True, True)]
    # Original observation preserved; compare() now sees 0 unresolved read disagreements,
    # but STILL requires 3 subsequent distinct shadow landings before passes/admission!
    after_obs, _ = integrate.read_ledger(state)
    assert len(after_obs) == 11
    rec_after = integrate.compare(after_obs, handoffs)
    assert rec_after["read_disagreements"] == []
    assert rec_after["post_correction_needed"] == 3 and rec_after["post_correction_counted"] == 0
    assert rec_after["passes"] is False
    assert integrate.admits_new_batch(state, rec_after, repo) is False


def test_failed_correction_read_never_clears_disagreement(tmp_path, monkeypatch):
    """If a correction replay's judge times out or returns None, replay_on_base(require_read=True) records
    inconclusive, and even if a later observation lacks integration_read, compare() keeps the prior reject."""
    repo = _init_repo(tmp_path)
    base = _git(repo, "rev-parse", "HEAD")
    head = _commit(repo, {"docs/f.md": "\n".join(f"l{i}" for i in range(10)) + "\n"}, "h0")
    state = tmp_path / "state"
    state.mkdir()

    # 1) compare(): a subsequent land observation without integration_read CANNOT clear a prior reject!
    handoffs = {
        "h0": {"state": "landed", "head_sha": head, "pre_integration_main_sha": base, "landing_mode": "verified"},
    }
    obs = [
        {"handoff": "h0", "head_sha": head, "base": base, "verdict": "land", "members": ["h0"], "solo": True,
         "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "conflict"}},
        {"handoff": "h0", "head_sha": head, "base": base, "verdict": "land", "members": ["h0"], "solo": True,
         "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV},
    ]
    rec = integrate.compare(obs, handoffs)
    assert len(rec["read_disagreements"]) == 1 and rec["passes"] is False

    # 2) replay_on_base(require_read=True) when judge returns None records inconclusive, not land!
    class StubReplayCycle(integrate.Cycle):
        def assemble(self, batch):
            return list(batch), []

        def check(self, rem, assembled=False, deadline=None):
            return {"status": "green", "paths": ["docs/f.md"]}

    monkeypatch.setattr(integrate, "ensure_worktree", lambda r, w, b: None)
    monkeypatch.setattr(integrate, "reset", lambda r, w, rev: None)
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: None)
    cyc = StubReplayCycle(repo, repo, state, sandbox=["true"])
    made = cyc.replay_on_base(
        {"id": "h0", "head_sha": head, "base_sha": base, "paths": ["docs/f.md"]},
        base, force_reeval=True, require_read=True,
    )
    assert len(made) == 1 and made[0]["verdict"] == "inconclusive"
    assert made[0]["reason"] == "correction integration-read unavailable"


def test_replay_rejects_conflicting_replacement_partial_multifile_and_unqualified_ledgers(tmp_path, monkeypatch):
    """replay_integration_read rejects: (a) conflicting replacement sharing the same removed line, (b) partial
    multi-file incorporation, (c) mechanical-only shadow ledger without integration_read, (d) shadow ledger with
    rejected reads; and accepts a mixed ledger with older mechanical-only rows alongside 10 fitting-read rows."""
    repo = _init_repo(tmp_path)
    base = _commit(repo, {
        **{f"docs/f{i}.md": "\n".join(f"a{i}_{j}" for j in range(10)) + "\nval = 1\n" for i in range(10)},
        "docs/extra.md": "\n".join(f"e{j}" for j in range(10)) + "\n",
        "docs/bad.md": "\n".join(f"b{j}" for j in range(10)) + "\n",
        "docs/old.md": "\n".join(f"o{j}" for j in range(10)) + "\n",
    }, "base")
    recorded_bus: dict[str, dict] = {}
    full_cases: list[dict] = []
    for i in range(10):
        hid = f"h-land-{i}"
        _git(repo, "checkout", "-b", f"land-{i}", base)
        files = {f"docs/f{i}.md": "\n".join(f"a{i}_{j}" for j in range(10)) + f"\nval = 2_{i}\n"}
        if i == 1:
            files["docs/extra.md"] = "\n".join(f"e{j}" for j in range(10)) + "\nextra line\n"
        hsha = _commit(repo, files, f"land {i}")
        recorded_bus[hid] = {
            "id": hid, "state": "landed", "base_sha": base, "head_sha": hsha,
            "pre_integration_main_sha": base, "landing_mode": "verified",
        }
        full_cases.append({
            "name": f"fit-{i}", "decision_base": base, "candidate_rev": hsha, "historical_outcome": "landed",
            "expected": {hid: "fit"},
            "members": [{"id": hid, "lane": "lane-11", "base_sha": base, "head_sha": hsha,
                         "todo_file": "t", "section": i + 1, "leased_paths": list(files), "summary": "ok"}],
        })
    _git(repo, "checkout", "-b", "rej", base)
    h_bad = _commit(repo, {"docs/bad.md": "\n".join(f"b{j}" for j in range(10)) + "\nbad\n"}, "bad")
    # Older mechanical-only landed handoff (never had integration_read)
    _git(repo, "checkout", "-b", "old-mech", base)
    h_old = _commit(repo, {"docs/old.md": "\n".join(f"o{j}" for j in range(10)) + "\nold\n"}, "old")
    # Conflicting replacement for h-land-0: removes `val = 1` too, but adds `val = 999` instead of `val = 2_0`
    _git(repo, "checkout", "-b", "conflict-0", base)
    h_conf0 = _commit(repo, {"docs/f0.md": "\n".join(f"a0_{j}" for j in range(10)) + "\nval = 999\n"}, "conf0")
    # Partial multi-file candidate for h-land-1: includes docs/f1.md but omits docs/extra.md
    _git(repo, "checkout", "-b", "partial-1", base)
    h_part1 = _commit(repo, {"docs/f1.md": "\n".join(f"a1_{j}" for j in range(10)) + "\nval = 2_1\n"}, "part1")
    _git(repo, "checkout", "main")

    recorded_bus["h-rej"] = {"id": "h-rej", "state": "rejected", "base_sha": base, "head_sha": h_bad, "reject_main_sha": base}
    recorded_bus["h-old"] = {"id": "h-old", "state": "landed", "base_sha": base, "head_sha": h_old,
                             "pre_integration_main_sha": base, "landing_mode": "verified"}
    full_cases.append({
        "name": "rej", "decision_base": base, "candidate_rev": h_bad, "historical_outcome": "rejected",
        "expected": {"h-rej": "reject"},
        "members": [{"id": "h-rej", "lane": "lane-12", "base_sha": base, "head_sha": h_bad,
                     "todo_file": "t", "section": 99, "leased_paths": ["docs/other.md"], "summary": "bad"}],
    })
    handoffs_file = tmp_path / "handoffs.json"
    handoffs_file.write_text(json.dumps({"handoffs": recorded_bus}), encoding="utf-8")
    ds = tmp_path / "cases.json"
    ds.write_text(json.dumps({"cases": full_cases}), encoding="utf-8")
    st = tmp_path / "st"
    st.mkdir()

    def _write_obs(records):
        (st / integrate.LEDGER).write_text(
            json.dumps({"schema": 1, "count": len(records), "sha256": integrate.ledger_hash(records),
                        "records": records}),
            encoding="utf-8",
        )

    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))

    # (c) 10 mechanical-only observations (zero integration_read) -> refused before asking judge!
    _write_obs([
        {"handoff": f"h-land-{i}", "head_sha": recorded_bus[f"h-land-{i}"]["head_sha"], "base": base,
         "verdict": "land", "members": [f"h-land-{i}"], "solo": True, "reason": "ok",
         "verifier_rev": integrate.SHADOW_VERIFIER_REV}
        for i in range(10)
    ])
    ok_mech, _ = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=handoffs_file, state_dir=st)
    assert ok_mech is False and asked == []

    # (d) 10 observations with rejected integration_read -> refused before asking judge!
    _write_obs([
        {"handoff": f"h-land-{i}", "head_sha": recorded_bus[f"h-land-{i}"]["head_sha"], "base": base,
         "verdict": "land", "members": [f"h-land-{i}"], "solo": True, "reason": "ok",
         "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": {"verdict": "reject"}}
        for i in range(10)
    ])
    ok_rej_obs, _ = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=handoffs_file, state_dir=st)
    assert ok_rej_obs is False and asked == []

    # Now seed a mixed historical ledger: 1 older mechanical-only row + 10 fitting-read rows
    _write_obs(
        [{"handoff": "h-old", "head_sha": h_old, "base": base, "verdict": "land", "members": ["h-old"],
          "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV}]
        + [{"handoff": f"h-land-{i}", "head_sha": recorded_bus[f"h-land-{i}"]["head_sha"], "base": base,
            "verdict": "land", "members": [f"h-land-{i}"], "solo": True, "reason": "ok",
            "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": {"verdict": "fit"}}
           for i in range(10)]
    )

    # (a) Conflicting replacement (same removal, different addition) -> refused!
    conf_ds = tmp_path / "conf.json"
    conf_ds.write_text(json.dumps({"cases": [dict(full_cases[0], candidate_rev=h_conf0)] + full_cases[1:]}), encoding="utf-8")
    ok_conf, _ = mechanics_replay.replay_integration_read(cases_path=conf_ds, repo=repo, handoffs_path=handoffs_file, state_dir=st)
    assert ok_conf is False and asked == []

    # (b) Partial multi-file incorporation (omits docs/extra.md) -> refused!
    part_ds = tmp_path / "part.json"
    part_ds.write_text(json.dumps({"cases": [full_cases[0], dict(full_cases[1], candidate_rev=h_part1)] + full_cases[2:]}), encoding="utf-8")
    ok_part, _ = mechanics_replay.replay_integration_read(cases_path=part_ds, repo=repo, handoffs_path=handoffs_file, state_dir=st)
    assert ok_part is False and asked == []

    # Mixed ledger positive: older mechanical-only row h-old is NOT required in dataset; replay passes!
    def fake_ask(use, q, ev, schema, **kw):
        text = "\n".join(e["text"] for e in ev)
        if "handoff h-rej " in text:
            verdicts = [{"handoff": "h-rej", "verdict": "reject", "category": "out-of-scope",
                         "reason": "bad", "evidence": "docs/bad.md"}]
        else:
            hid = next(f"h-land-{i}" for i in range(10) if f"handoff h-land-{i} " in text)
            verdicts = [{"handoff": hid, "verdict": "fit", "category": "none", "reason": "", "evidence": "ok"}]
        return mechanics.Answer({"verdicts": verdicts}, served="anthropic/claude-sonnet-5-5", shape="ok")

    monkeypatch.setattr(mechanics, "ask", fake_ask)
    ok_mix, detail_mix = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=handoffs_file, state_dir=st)
    assert ok_mix is True and detail_mix["hits"] == 11


def test_context_only_first_slice_prioritizes_changed_lines_and_tracks_missing_changes():
    """With a long leading context line and a 1-slot budget, _bounded_diff_excerpts prioritizes changed (+/-)
    lines so slice 0 contains substantive contract edits; if no changed lines fit, the path is marked omitted."""
    long_ctx = " " + ("c" * 3500)
    old_blob = "\n".join(["top", long_ctx[1:], "int old_sig(void);", "tail1", "tail2", "tail3"]) + "\n"
    new_blob = "\n".join(["top", long_ctx[1:], "int new_sig(uint64_t);", "tail1", "tail2", "tail3"]) + "\n"
    diff_text = (
        "diff --git a/include/kernel/ctx.h b/include/kernel/ctx.h\n"
        "--- a/include/kernel/ctx.h\n"
        "+++ b/include/kernel/ctx.h\n"
        "@@ -2,3 +2,3 @@\n"
        f"{long_ctx}\n"
        "-int old_sig(void);\n"
        "+int new_sig(uint64_t);\n"
        " tail1\n"
    )
    omitted: list[str] = []
    excerpts = integrate._bounded_diff_excerpts(
        "handoff:h1:diff", diff_text,
        {"include/kernel/ctx.h": old_blob}, {"include/kernel/ctx.h": new_blob},
        max_excerpts=1, omitted_out=omitted,
    )
    assert len(excerpts) == 1
    assert "-int old_sig(void);" in excerpts[0]["text"]
    assert "+int new_sig(uint64_t);" in excerpts[0]["text"]
    assert omitted == []

    # If a diff block has no changed (+/-) lines in any emitted slice (e.g. mode-only / header-only),
    # it MUST NOT count as substantive coverage and must be recorded in omitted_out!
    header_only = "diff --git a/include/kernel/mode.h b/include/kernel/mode.h\nold mode 100644\nnew mode 100755\n"
    omitted2: list[str] = []
    integrate._bounded_diff_excerpts(
        "handoff:h1:diff", header_only,
        {"include/kernel/mode.h": "a\nb\nc\n"}, {"include/kernel/mode.h": "a\nb\nc\n"},
        max_excerpts=1, omitted_out=omitted2,
    )
    assert "include/kernel/mode.h" in omitted2


def test_bounded_diff_stream_cap_and_duplicate_replay_batch_rejected(tmp_path, monkeypatch):
    """_git_read_bounded_diff terminates oversized patches at max_bytes without buffering, and
    replay_integration_read rejects duplicate historical batch identities before calling the judge."""
    repo = _init_repo(tmp_path)
    base = _commit(repo, {"include/kernel/big.h": "int start;\n"}, "base")
    big = "\n".join(f"int sym_{i} = {i}; /* " + ("x" * 60) + " */" for i in range(600)) + "\n"
    head = _commit(repo, {"include/kernel/big.h": big}, "big patch")
    state = tmp_path / "state"
    state.mkdir()
    c = integrate.Cycle(repo, repo, state, sandbox=None)
    # With a tiny 4 KiB cap, the ~50 KiB patch returns None cleanly without buffering
    assert c._git_read_bounded_diff("diff", "-U2", "--no-renames", base, head,
                                    deadline=time.monotonic() + 10.0, max_bytes=4096) is None
    # With a generous cap, it returns the diff text
    full = c._git_read_bounded_diff("diff", "-U2", "--no-renames", base, head,
                                    deadline=time.monotonic() + 10.0, max_bytes=512 * 1024)
    assert full is not None and "include/kernel/big.h" in full

    # Duplicate batch case in replay_integration_read is rejected before calling the judge
    handoffs = {
        f"h{i}": {"id": f"h{i}", "state": "landed", "base_sha": base, "head_sha": head,
                  "pre_integration_main_sha": base, "landing_mode": "verified"}
        for i in range(10)
    }
    handoffs["h-rej"] = {"id": "h-rej", "state": "rejected", "base_sha": base, "head_sha": head, "reject_main_sha": base}
    hf = tmp_path / "handoffs.json"
    hf.write_text(json.dumps({"handoffs": handoffs}), encoding="utf-8")
    obs = [
        {"handoff": f"h{i}", "head_sha": head, "base": base, "verdict": "land", "members": [f"h{i}"],
         "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}}
        for i in range(10)
    ]
    (state / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )
    dup_cases = [
        {"name": "c0", "decision_base": base, "candidate_rev": head, "historical_outcome": "landed",
         "expected": {"h0": "fit"}, "members": [{"id": "h0", "base_sha": base, "head_sha": head}]},
        {"name": "c0-dup", "decision_base": base, "candidate_rev": head, "historical_outcome": "landed",
         "expected": {"h0": "fit"}, "members": [{"id": "h0", "base_sha": base, "head_sha": head}]},
        {"name": "cr", "decision_base": base, "candidate_rev": head, "historical_outcome": "rejected",
         "expected": {"h-rej": "reject"}, "members": [{"id": "h-rej", "base_sha": base, "head_sha": head}]},
    ]
    ds = tmp_path / "dup.json"
    ds.write_text(json.dumps({"cases": dup_cases}), encoding="utf-8")
    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    ok, info = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=hf, state_dir=state)
    assert ok is False and "duplicate historical batch" in info["reason"] and asked == []


def test_adapted_batch_read_rejection_blocks_admission(tmp_path):
    """An adapted multi-member landing (mechanically uncounted) with an explicit integration-read rejection
    still populates read_disagreements and blocks passes and admits_new_batch."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    _enable_integration_read_pair(repo)
    base = "b" * 40
    handoffs = {}
    obs = []
    for i in range(10):
        hid = f"h{i}"
        hsha = f"{i:040x}"
        handoffs[hid] = {"state": "landed", "head_sha": hsha, "pre_integration_main_sha": base, "landing_mode": "verified"}
        obs.append({"handoff": hid, "head_sha": hsha, "base": base, "verdict": "land", "members": [hid],
                    "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                    "integration_read": {"verdict": "fit"}})
    # 11th handoff: multi-member batch land against an adapted landing -> mechanically uncounted, but read rejected!
    handoffs["h-adapt"] = {"state": "landed", "head_sha": "a" * 40, "pre_integration_main_sha": base, "landing_mode": "adapted"}
    obs.append({"handoff": "h-adapt", "head_sha": "a" * 40, "base": base, "verdict": "land",
                "members": ["h-adapt", "h-other"], "solo": False, "reason": "ok",
                "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                "integration_read": {"verdict": "reject", "category": "conflict"}})
    rec = integrate.compare(obs, handoffs)
    assert rec["landed_with_read"] == 10
    assert len(rec["read_disagreements"]) == 1 and rec["read_disagreements"][0]["handoff"] == "h-adapt"
    assert rec["passes"] is False
    assert integrate.admits_new_batch(state, rec, repo) is False


def test_replay_rejects_wrong_location_edit_reverted_landing_and_altered_scope(tmp_path, monkeypatch):
    """replay_integration_read rejects: (1) candidate applying an identical statement change in the wrong
    function (deterministic tree mismatch), (2) a handoff reverted by authoritative landing_outcomes, and
    (3) a cases file altering leased_paths/section relative to the authoritative bus record."""
    repo = _init_repo(tmp_path)
    src_base = "int fn_a(void) {\n    int x = 1;\n    return x;\n}\n\nint fn_b(void) {\n    int x = 1;\n    return x;\n}\n"
    base = _commit(repo, {
        "src/dup.c": src_base,
        **{f"docs/f{i}.md": f"line {i}\n" for i in range(10)},
        "docs/bad.md": "bad0\n",
    }, "base")
    # Worker edits fn_a's `int x = 1;` -> `int x = 2;`
    _git(repo, "checkout", "-b", "w-fna", base)
    h_fna = _commit(repo, {"src/dup.c": src_base.replace("fn_a(void) {\n    int x = 1;", "fn_a(void) {\n    int x = 2;", 1)}, "edit fn_a")
    # Wrong-location candidate edits fn_b's `int x = 1;` -> `int x = 2;` (identical +/- line sets, different tree!)
    _git(repo, "checkout", "-b", "w-fnb", base)
    h_fnb = _commit(repo, {"src/dup.c": src_base.replace("fn_b(void) {\n    int x = 1;", "fn_b(void) {\n    int x = 2;", 1)}, "edit fn_b")

    recorded_bus: dict[str, dict] = {}
    cases: list[dict] = []
    for i in range(10):
        hid = f"h{i}"
        if i == 0:
            hsha = h_fna
            leased = ["src/dup.c"]
        else:
            _git(repo, "checkout", "-b", f"b{i}", base)
            hsha = _commit(repo, {f"docs/f{i}.md": f"line {i}\nok\n"}, f"h{i}")
            leased = [f"docs/f{i}.md"]
        recorded_bus[hid] = {
            "id": hid, "state": "landed", "base_sha": base, "head_sha": hsha,
            "pre_integration_main_sha": base, "landing_mode": "verified",
            "todo_file": "todo/x.md", "section": i + 1, "leased_paths": leased, "summary": f"s{i}",
        }
        cases.append({
            "name": f"c{i}", "decision_base": base, "candidate_rev": hsha, "historical_outcome": "landed",
            "expected": {hid: "fit"},
            "members": [{"id": hid, "base_sha": base, "head_sha": hsha,
                         "todo_file": "todo/x.md", "section": i + 1, "leased_paths": leased, "summary": f"s{i}"}],
        })
    _git(repo, "checkout", "-b", "brej", base)
    h_rej = _commit(repo, {"docs/bad.md": "bad0\ncreep\n"}, "rej")
    _git(repo, "checkout", "main")
    recorded_bus["h-rej"] = {
        "id": "h-rej", "state": "rejected", "base_sha": base, "head_sha": h_rej, "reject_main_sha": base,
        "todo_file": "todo/x.md", "section": 99, "leased_paths": ["docs/other.md"], "summary": "rej",
    }
    cases.append({
        "name": "crej", "decision_base": base, "candidate_rev": h_rej, "historical_outcome": "rejected",
        "expected": {"h-rej": "reject"},
        "members": [{"id": "h-rej", "base_sha": base, "head_sha": h_rej,
                     "todo_file": "todo/x.md", "section": 99, "leased_paths": ["docs/other.md"], "summary": "rej"}],
    })
    hf = tmp_path / "handoffs.json"
    hf.write_text(json.dumps({"handoffs": recorded_bus}), encoding="utf-8")
    st = tmp_path / "st"
    st.mkdir()
    obs = [
        {"handoff": f"h{i}", "head_sha": recorded_bus[f"h{i}"]["head_sha"], "base": base, "verdict": "land",
         "members": [f"h{i}"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}}
        for i in range(10)
    ]
    (st / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )
    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))

    # (1) Wrong-location candidate (fn_b instead of fn_a) -> rejected by deterministic tree reconstruction!
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    wrong_loc_ds = tmp_path / "wrong_loc.json"
    wrong_loc_ds.write_text(json.dumps({"cases": [dict(cases[0], candidate_rev=h_fnb)] + cases[1:]}), encoding="utf-8")
    ok1, info1 = mechanics_replay.replay_integration_read(cases_path=wrong_loc_ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok1 is False and "batch reconstruction" in info1["reason"] and asked == []

    # (2) Altered leased_paths in cases file -> rejected against authoritative bus record!
    alt_member = dict(cases[0]["members"][0], leased_paths=["docs/fake_lease.md"])
    alt_ds = tmp_path / "alt_scope.json"
    alt_ds.write_text(json.dumps({"cases": [dict(cases[0], members=[alt_member])] + cases[1:]}), encoding="utf-8")
    ok2, info2 = mechanics_replay.replay_integration_read(cases_path=alt_ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok2 is False and "disagrees with recorded bus handoff" in info2["reason"] and asked == []

    # (3) Reverted landing reported by authoritative landing_outcomes -> rejected before asking judge!
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset({"h0"}), {}))
    good_ds = tmp_path / "good.json"
    good_ds.write_text(json.dumps({"cases": cases}), encoding="utf-8")
    ok3, info3 = mechanics_replay.replay_integration_read(cases_path=good_ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok3 is False and "does not pass Q152" in info3["reason"] and asked == []

    # (4) Repeated member IDs [A, A] after [A] -> rejected before asking judge!
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    dup_member_case = dict(cases[0], name="c0-dup", members=[cases[0]["members"][0], cases[0]["members"][0]])
    dup_ds = tmp_path / "dup_member.json"
    dup_ds.write_text(json.dumps({"cases": cases + [dup_member_case]}), encoding="utf-8")
    ok4, info4 = mechanics_replay.replay_integration_read(cases_path=dup_ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok4 is False and "duplicate" in info4["reason"] and asked == []


def test_bounded_diff_reader_enforces_deadline_on_stalled_child_and_drains_stderr(tmp_path, monkeypatch):
    """_git_read_bounded_diff enforces deadline even when the child produces no stdout (silent stall) and
    drains >128 KiB of stderr concurrently without deadlocking."""
    import subprocess as _sp

    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    c = integrate.Cycle(repo, repo, state, sandbox=None)

    orig_popen = _sp.Popen

    # 1) Silent stalled child must time out promptly at deadline
    def silent_popen(argv, **kw):
        return orig_popen(["python3", "-c", "import time; time.sleep(5)"], **kw)

    monkeypatch.setattr(_sp, "Popen", silent_popen)
    t0 = time.monotonic()
    with pytest.raises(_sp.TimeoutExpired):
        c._git_read_bounded_diff("diff", deadline=t0 + 0.15, cap=1.0)
    assert (time.monotonic() - t0) < 1.5

    # 2) Child flooding >128 KiB to stderr while writing stdout must complete without pipe deadlock
    def flood_stderr_popen(argv, **kw):
        return orig_popen(
            ["python3", "-c", "import sys; sys.stderr.write('E' * 200000); sys.stderr.flush(); sys.stdout.write('ok\\n')"],
            **kw,
        )

    monkeypatch.setattr(_sp, "Popen", flood_stderr_popen)
    out = c._git_read_bounded_diff("diff", deadline=time.monotonic() + 5.0, cap=5.0)
    assert out == "ok\n"


def test_q152_post_correction_rejects_replays_solo_masking_and_zero_read_passes(tmp_path):
    """Q152 completion invariants:
    (1) compare() returns passes=False when landed_with_read=0 despite 10 mechanical agreements.
    (2) Historical replays (replay=True) or older landings (updated_at <= correction_at) NEVER count
        as the 3 post-correction landings.
    (3) A solo retry [h0] CANNOT supersede a multi-member [h0, h1] read rejection, while a matching
        batch retry [h0, h1] with matching member_heads DOES."""
    base = "a" * 40
    handoffs = {
        f"h{i}": {"state": "landed", "head_sha": f"{i:040x}", "pre_integration_main_sha": base,
                  "landing_mode": "verified", "updated_at": 100.0 + i}
        for i in range(13)
    }

    # (1) 10 mechanical agreements with zero integration_read -> passes MUST be False
    mech_only = [
        {"at": 100.0 + i, "handoff": f"h{i}", "head_sha": f"{i:040x}", "base": base,
         "verdict": "land", "members": [f"h{i}"], "solo": True, "reason": "ok",
         "verifier_rev": integrate.SHADOW_VERIFIER_REV}
        for i in range(10)
    ]
    rec_zero = integrate.compare(mech_only, {f"h{i}": handoffs[f"h{i}"] for i in range(10)})
    assert rec_zero["counted"] == 10 and rec_zero["landed_with_read"] == 0 and rec_zero["passes"] is False

    # (2) Batch [h0, h1] reject CANNOT be cleared by solo [h0] fit!
    obs = [
        {"at": 200.0, "handoff": "h0", "head_sha": f"{0:040x}", "base": base, "verdict": "land",
         "members": ["h0", "h1"], "member_heads": {"h0": f"{0:040x}", "h1": f"{1:040x}"},
         "solo": False, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "cross-conflict", "reason": "h0 vs h1"}},
        {"at": 210.0, "handoff": "h0", "head_sha": f"{0:040x}", "base": base, "verdict": "land",
         "members": ["h0"], "member_heads": {"h0": f"{0:040x}"}, "replay": True,
         "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}},
    ]
    for i in range(1, 10):
        obs.append({"at": 201.0 + i, "handoff": f"h{i}", "head_sha": f"{i:040x}", "base": base,
                    "verdict": "land", "members": [f"h{i}"], "solo": True, "reason": "ok",
                    "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": {"verdict": "fit"}})
    rec_solo_mask = integrate.compare(obs, {f"h{i}": handoffs[f"h{i}"] for i in range(10)})
    assert len(rec_solo_mask["read_disagreements"]) == 1 and rec_solo_mask["passes"] is False

    # Matching batch [h0, h1] fit DOES supersede the batch reject and sets correction boundary at 250.0.
    obs.append({
        "at": 250.0, "handoff": "h0", "head_sha": f"{0:040x}", "base": base, "verdict": "land",
        "members": ["h0", "h1"], "member_heads": {"h0": f"{0:040x}", "h1": f"{1:040x}"}, "replay": True,
        "solo": False, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
        "integration_read": {"verdict": "fit"},
    })
    # (3) 3 historical replays (replay=True) after the correction MUST NOT count as post-correction landings!
    for j in (10, 11, 12):
        obs.append({
            "at": 260.0 + j, "handoff": f"h{j}", "head_sha": f"{j:040x}", "base": base,
            "verdict": "land", "members": [f"h{j}"], "solo": True, "replay": True, "reason": "ok",
            "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": {"verdict": "fit"},
        })
    rec_replayed = integrate.compare(obs, handoffs)
    assert rec_replayed["post_correction_needed"] == 3
    assert rec_replayed["post_correction_counted"] == 0
    assert rec_replayed["post_correction_landed_with_read"] == 0
    assert rec_replayed["passes"] is False

    # 3 real new landings (non-replay AND updated_at > 250.0) DO satisfy post-correction requirement!
    obs_new = list(obs[:-3])
    for j in (10, 11, 12):
        handoffs[f"h{j}"]["updated_at"] = 300.0 + j
        obs_new.append({
            "at": 300.0 + j, "handoff": f"h{j}", "head_sha": f"{j:040x}", "base": base,
            "verdict": "land", "members": [f"h{j}"], "solo": True, "reason": "ok",
            "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": {"verdict": "fit"},
        })
    rec_ok = integrate.compare(obs_new, handoffs)
    assert rec_ok["post_correction_landed_with_read"] == 3 and rec_ok["passes"] is True


def test_replay_rejects_fit_label_for_historically_rejected_member(tmp_path, monkeypatch):
    """A rejected multi-member case containing two historically rejected handoffs MUST NOT allow
    labelling one of them 'fit'."""
    repo = _init_repo(tmp_path)
    base = _git(repo, "rev-parse", "HEAD")
    recorded_bus = {}
    cases = []
    for i in range(10):
        _git(repo, "checkout", "-b", f"l{i}", base)
        hsha = _commit(repo, {f"docs/l{i}.md": f"l{i}\n"}, f"l{i}")
        _git(repo, "checkout", "main")
        hid = f"hl{i}"
        recorded_bus[hid] = {
            "id": hid, "state": "landed", "base_sha": base, "head_sha": hsha,
            "pre_integration_main_sha": base, "landing_mode": "verified",
            "todo_file": "todo/x.md", "section": i + 1, "leased_paths": [f"docs/l{i}.md"], "summary": f"s{i}",
        }
        cases.append({
            "name": f"c{i}", "decision_base": base, "candidate_rev": hsha, "historical_outcome": "landed",
            "expected": {hid: "fit"},
            "members": [{"id": hid, "base_sha": base, "head_sha": hsha}],
        })
    _git(repo, "checkout", "-b", "r1", base)
    hr1 = _commit(repo, {"docs/r1.md": "r1\n"}, "r1")
    _git(repo, "checkout", "-b", "r2", base)
    hr2 = _commit(repo, {"docs/r2.md": "r2\n"}, "r2")
    _git(repo, "checkout", "-b", "rboth", base)
    hcand = _commit(repo, {"docs/r1.md": "r1\n", "docs/r2.md": "r2\n"}, "rboth")
    _git(repo, "checkout", "main")
    for hid, hsha in (("hr1", hr1), ("hr2", hr2)):
        recorded_bus[hid] = {
            "id": hid, "state": "rejected", "base_sha": base, "head_sha": hsha, "reject_main_sha": base,
            "todo_file": "todo/x.md", "section": 99, "leased_paths": ["docs/other.md"], "summary": hid,
        }
    cases.append({
        "name": "two-rej-mislabeled", "decision_base": base, "candidate_rev": hcand,
        "historical_outcome": "rejected",
        "expected": {"hr1": "reject", "hr2": "fit"},  # INVALID: hr2 was rejected!
        "members": [{"id": "hr1", "base_sha": base, "head_sha": hr1},
                    {"id": "hr2", "base_sha": base, "head_sha": hr2}],
    })
    hf = tmp_path / "handoffs.json"
    hf.write_text(json.dumps({"handoffs": recorded_bus}), encoding="utf-8")
    ds = tmp_path / "cases.json"
    ds.write_text(json.dumps({"cases": cases}), encoding="utf-8")
    st = tmp_path / "st"
    st.mkdir()
    obs = [
        {"handoff": f"hl{i}", "head_sha": recorded_bus[f"hl{i}"]["head_sha"], "base": base, "verdict": "land",
         "members": [f"hl{i}"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}}
        for i in range(10)
    ]
    (st / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )
    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    ok, info = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok is False and "must expect reject" in info["reason"] and asked == []


def test_batch_reject_origin_survives_solo_retry_and_step_reconstructs_batch(tmp_path, monkeypatch):
    """A solo reject->fit sequence CANNOT clear an unresolved [h0, h1] batch reject, and _step()
    reconstructs retries from read_reject_origin ([h0, h1]) even after a solo fit is logged."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    base = _git(repo, "rev-parse", "HEAD")
    h0 = {"id": "h0", "state": "landed", "head_sha": "1" * 40, "pre_integration_main_sha": base, "landing_mode": "verified"}
    h1 = {"id": "h1", "state": "landed", "head_sha": "2" * 40, "pre_integration_main_sha": base, "landing_mode": "verified"}
    handoffs = {"h0": h0, "h1": h1}
    obs = [
        {"at": 100.0, "handoff": "h0", "head_sha": h0["head_sha"], "base": base, "verdict": "land",
         "members": ["h0", "h1"], "member_heads": {"h0": h0["head_sha"], "h1": h1["head_sha"]},
         "solo": False, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "cross-conflict", "reason": "batch conflict"}},
        # Solo reject then solo fit MUST NOT clear the [h0, h1] batch reject!
        {"at": 110.0, "handoff": "h0", "head_sha": h0["head_sha"], "base": base, "verdict": "land",
         "members": ["h0"], "member_heads": {"h0": h0["head_sha"]}, "replay": True,
         "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "scope", "reason": "solo"}},
        {"at": 120.0, "handoff": "h0", "head_sha": h0["head_sha"], "base": base, "verdict": "land",
         "members": ["h0"], "member_heads": {"h0": h0["head_sha"]}, "replay": True,
         "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}},
    ]
    rec = integrate.compare(obs, handoffs)
    assert len(rec["read_disagreements"]) == 1
    assert rec["read_disagreements"][0]["read_reject_origin"]["members"] == ["h0", "h1"]

    # Now exercise _step() with replay-retry: it MUST pass batch_members=[h0, h1], NOT solo [h0]!
    (state / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )
    (state / "replay-retry").write_text("retry\n", encoding="utf-8")
    seen_batches: list[list[str]] = []

    class CaptureCycle(integrate.Cycle):
        def replay_on_base(self, h, ubase, *, force_reeval=False, supersedes=None, require_read=False, batch_members=None):
            seen_batches.append([m["id"] for m in (batch_members or [h])])
            return []

    monkeypatch.setattr(integrate, "Cycle", CaptureCycle)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: dict(handoffs))
    monkeypatch.setattr(integrate, "published_tip", lambda r: base)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    ns = type("Args", (), {"worktree": tmp_path / "wt"})()
    assert integrate._step(ns, state, repo) == 0
    assert seen_batches == [["h0", "h1"]]


def test_replay_scans_extra_case_members_for_reversion_and_abi_is_shared_contract(tmp_path, monkeypatch):
    """(1) is_shared_contract_path classifies abi/generated/abi_contract.h, user/include/abi_numbers.h,
    and scripts/gen-user-abi.py as shared contracts.
    (2) replay_integration_read passes extra historical case members (outside shadow_obs) to
    landing_outcomes() and rejects reverted or undecided extra members before calling the judge."""
    assert integrate.is_shared_contract_path("abi/generated/abi_contract.h") is True
    assert integrate.is_shared_contract_path("user/include/abi_numbers.h") is True
    assert integrate.is_shared_contract_path("scripts/gen-user-abi.py") is True

    repo = _init_repo(tmp_path)
    base = _git(repo, "rev-parse", "HEAD")
    recorded_bus = {}
    cases = []
    for i in range(10):
        _git(repo, "checkout", "-b", f"k{i}", base)
        hsha = _commit(repo, {f"docs/k{i}.md": f"k{i}\n"}, f"k{i}")
        _git(repo, "checkout", "main")
        hid = f"hk{i}"
        recorded_bus[hid] = {
            "id": hid, "state": "landed", "base_sha": base, "head_sha": hsha,
            "pre_integration_main_sha": base, "landing_mode": "verified",
            "todo_file": "todo/x.md", "section": i + 1, "leased_paths": [f"docs/k{i}.md"], "summary": f"s{i}",
        }
        cases.append({
            "name": f"c{i}", "decision_base": base, "candidate_rev": hsha, "historical_outcome": "landed",
            "expected": {hid: "fit"}, "members": [{"id": hid, "base_sha": base, "head_sha": hsha}],
        })
    # Extra landed member outside shadow_obs, which main actually reverted!
    _git(repo, "checkout", "-b", "kextra", base)
    hextra = _commit(repo, {"docs/kextra.md": "extra\n"}, "kextra")
    _git(repo, "checkout", "main")
    recorded_bus["h-extra"] = {
        "id": "h-extra", "state": "landed", "base_sha": base, "head_sha": hextra,
        "pre_integration_main_sha": base, "landing_mode": "verified",
        "todo_file": "todo/x.md", "section": 50, "leased_paths": ["docs/kextra.md"], "summary": "extra",
    }
    cases.append({
        "name": "cextra", "decision_base": base, "candidate_rev": hextra, "historical_outcome": "landed",
        "expected": {"h-extra": "fit"}, "members": [{"id": "h-extra", "base_sha": base, "head_sha": hextra}],
    })
    _git(repo, "checkout", "-b", "krej", base)
    hkrej = _commit(repo, {"docs/krej.md": "rej\n"}, "krej")
    _git(repo, "checkout", "main")
    recorded_bus["h-krej"] = {
        "id": "h-krej", "state": "rejected", "base_sha": base, "head_sha": hkrej, "reject_main_sha": base,
        "todo_file": "todo/x.md", "section": 51, "leased_paths": ["docs/other.md"], "summary": "rej",
    }
    cases.append({
        "name": "ckrej", "decision_base": base, "candidate_rev": hkrej, "historical_outcome": "rejected",
        "expected": {"h-krej": "reject"}, "members": [{"id": "h-krej", "base_sha": base, "head_sha": hkrej}],
    })
    hf = tmp_path / "handoffs.json"
    hf.write_text(json.dumps({"handoffs": recorded_bus}), encoding="utf-8")
    ds = tmp_path / "cases.json"
    ds.write_text(json.dumps({"cases": cases}), encoding="utf-8")
    st = tmp_path / "st"
    st.mkdir()
    obs = [
        {"handoff": f"hk{i}", "head_sha": recorded_bus[f"hk{i}"]["head_sha"], "base": base, "verdict": "land",
         "members": [f"hk{i}"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}}
        for i in range(10)
    ]
    (st / integrate.LEDGER).write_text(
        json.dumps({"schema": 1, "count": len(obs), "sha256": integrate.ledger_hash(obs), "records": obs}),
        encoding="utf-8",
    )
    scanned: list[set[str]] = []
    asked = []
    monkeypatch.setattr(mechanics, "ask", lambda *a, **kw: asked.append(a))

    def fake_outcomes(r, h, ids, **kw):
        scanned.append(set(ids))
        return (frozenset({"h-extra"}) if "h-extra" in ids else frozenset(), {})

    monkeypatch.setattr(integrate, "landing_outcomes", fake_outcomes)
    ok_rev, info_rev = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert "h-extra" in scanned[0] and ok_rev is False and asked == []

    # Undecided extra member is also refused before asking judge
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, ids, **kw: (frozenset(), {"h-extra": "unclear"}))
    ok_und, info_und = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok_und is False and "undecided" in info_und["reason"] and asked == []

    # Reverted landing labelled 'reject' CANNOT substitute for an authoritative sent-back (rejected) handoff!
    rev_as_rej_cases = cases[:-2] + [{
        "name": "rev-as-rej", "decision_base": base, "candidate_rev": hextra, "historical_outcome": "rejected",
        "expected": {"h-extra": "reject"}, "members": [{"id": "h-extra", "base_sha": base, "head_sha": hextra}],
    }]
    rev_ds = tmp_path / "rev_as_rej.json"
    rev_ds.write_text(json.dumps({"cases": rev_as_rej_cases}), encoding="utf-8")
    monkeypatch.setattr(
        integrate, "landing_outcomes",
        lambda r, h, ids, **kw: (frozenset({"h-extra"}) if "h-extra" in ids else frozenset(), {}),
    )
    ok_sub, info_sub = mechanics_replay.replay_integration_read(cases_path=rev_ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok_sub is False and "reverted on main" in info_sub["reason"] and asked == []

    # Missing refs/remotes/origin/main MUST refuse replay before calling judge even when HEAD exists!
    _git(repo, "update-ref", "-d", "refs/remotes/origin/main")
    ok_notip, info_notip = mechanics_replay.replay_integration_read(cases_path=ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok_notip is False and "origin/main" in info_notip["reason"] and asked == []

    # CLI: recording routed use 'integration-read' without --provider MUST fail with parser error!
    with pytest.raises(SystemExit) as exc:
        mechanics_replay.main(["integration-read", "--record"])
    assert exc.value.code == 2

    # Malformed dataset (list expected, non-dict member) returns (False, ...) cleanly without raising
    # so settle_replay() withdraws any prior approval.
    mal_ds = tmp_path / "malformed.json"
    mal_ds.write_text(json.dumps({"cases": [
        {"name": "m1", "expected": ["fit"], "members": ["not-a-dict"], "historical_outcome": "landed"},
        {"name": "m2", "expected": {"x": "reject"}, "members": [{"id": "x"}], "historical_outcome": "rejected"},
    ]}), encoding="utf-8")
    ok_mal, info_mal = mechanics_replay.replay_integration_read(cases_path=mal_ds, repo=repo, handoffs_path=hf, state_dir=st)
    assert ok_mal is False and "malformed" in info_mal["reason"] and asked == []
    _enable_integration_read_pair(repo)
    assert mechanics.may_act("integration-read", root=repo) is True
    ev_path = repo / "integration-read@anthropic-claude-sonnet-5-5.json"
    mechanics.settle_replay(
        "integration-read", ok_mal, ev_path, json.dumps(info_mal), "2026-12-14",
        root=repo, pair="anthropic/claude-sonnet-5-5",
    )
    assert mechanics.may_act("integration-read", root=repo) is False


def test_batch_correction_replay_persists_sibling_rejection_and_blocks_admission(tmp_path, monkeypatch):
    """When a batch correction replay evaluates [hA, hB] and the rejection moves from hA to hB,
    replay_on_base persists both members' verdicts so hB's new reject blocks compare()/admission."""
    repo = _init_repo(tmp_path)
    base = _git(repo, "rev-parse", "HEAD")
    _git(repo, "checkout", "-b", "ha", base)
    sha_a = _commit(repo, {"docs/a.md": "a\n"}, "a")
    _git(repo, "checkout", "-b", "hb", base)
    sha_b = _commit(repo, {"docs/b.md": "b\n"}, "b")
    _git(repo, "checkout", "main")
    state = tmp_path / "state"
    state.mkdir()
    wt = tmp_path / "wt"

    hA = {"id": "hA", "state": "landed", "base_sha": base, "head_sha": sha_a,
          "pre_integration_main_sha": base, "landing_mode": "verified",
          "todo_file": "todo/x.md", "section": 1, "leased_paths": ["docs/a.md"], "summary": "a"}
    hB = {"id": "hB", "state": "landed", "base_sha": base, "head_sha": sha_b,
          "pre_integration_main_sha": base, "landing_mode": "verified",
          "todo_file": "todo/x.md", "section": 2, "leased_paths": ["docs/b.md"], "summary": "b"}
    handoffs = {"hA": hA, "hB": hB}
    # Original batch: hA rejected, hB fit
    init_obs = [
        {"at": 100.0, "handoff": "hA", "head_sha": sha_a, "base": base, "verdict": "land",
         "members": ["hA", "hB"], "member_heads": {"hA": sha_a, "hB": sha_b}, "solo": False,
         "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "cross-conflict", "reason": "a vs b"}},
        {"at": 100.0, "handoff": "hB", "head_sha": sha_b, "base": base, "verdict": "land",
         "members": ["hA", "hB"], "member_heads": {"hA": sha_a, "hB": sha_b}, "solo": False,
         "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}},
    ]
    integrate.write_ledger(state, init_obs)

    monkeypatch.setattr(integrate, "ownership_problem", lambda r, w: None)
    cyc = integrate.Cycle(repo, wt, state, sandbox=None)
    monkeypatch.setattr(cyc, "check", lambda applied, **kw: {"status": "green", "label": None, "paths": ["docs/a.md", "docs/b.md"]})

    def fake_read(applied, *, deadline, report_only, verdicts_out=None):
        if verdicts_out is not None:
            verdicts_out["hA"] = {"verdict": "fit", "category": "none", "reason": "", "evidence": "ok"}
            verdicts_out["hB"] = {"verdict": "reject", "category": "cross-conflict", "reason": "moved to B", "evidence": "b"}
        return [], False

    monkeypatch.setattr(cyc, "_integration_read", fake_read)
    write_calls: list[int] = []
    real_write = integrate.write_ledger

    def counting_write(st, recs):
        write_calls.append(len(recs))
        return real_write(st, recs)

    monkeypatch.setattr(integrate, "write_ledger", counting_write)
    added = cyc.replay_on_base(hA, base, force_reeval=True, require_read=True, batch_members=[hA, hB])
    assert {o["handoff"] for o in added} == {"hA", "hB"}
    # Both verdicts MUST land in ONE atomic write_ledger() call (never two separate writes).
    assert len(write_calls) == 1 and write_calls[0] == len(init_obs) + 2
    all_obs, _ = integrate.read_ledger(state)
    rec = integrate.compare(all_obs, handoffs)
    assert [r["handoff"] for r in rec["read_disagreements"]] == ["hB"]
    assert rec["passes"] is False

    # Two rejected siblings from the same batch with one retry marker MUST trigger ONLY ONE correction replay!
    state2 = tmp_path / "state2"
    state2.mkdir()
    both_rej = [
        {"at": 100.0, "handoff": "hA", "head_sha": sha_a, "base": base, "verdict": "land",
         "members": ["hA", "hB"], "member_heads": {"hA": sha_a, "hB": sha_b}, "solo": False,
         "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "cross-conflict", "reason": "a"}},
        {"at": 100.0, "handoff": "hB", "head_sha": sha_b, "base": base, "verdict": "land",
         "members": ["hA", "hB"], "member_heads": {"hA": sha_a, "hB": sha_b}, "solo": False,
         "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "reject", "category": "cross-conflict", "reason": "b"}},
    ]
    real_write(state2, both_rej)
    (state2 / "replay-retry").write_text("retry\n", encoding="utf-8")
    replayed_batches: list[list[str]] = []

    class OnceCycle(integrate.Cycle):
        def replay_on_base(self, h, ubase, *, force_reeval=False, supersedes=None, require_read=False, batch_members=None):
            replayed_batches.append([m["id"] for m in (batch_members or [h])])
            return []

    monkeypatch.setattr(integrate, "Cycle", OnceCycle)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: dict(handoffs))
    monkeypatch.setattr(integrate, "published_tip", lambda r: base)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    ns = type("Args", (), {"worktree": tmp_path / "wt2"})()
    assert integrate._step(ns, state2, repo) == 0
    assert replayed_batches == [["hA", "hB"]]

    # Ordinary shadow Cycle.run() with [hA=fit, hB=reject] MUST also persist both in ONE atomic write_ledger()!
    state3 = tmp_path / "state3"
    state3.mkdir()
    wt3 = tmp_path / "wt3"
    cyc3 = integrate.Cycle(repo, wt3, state3, sandbox=None)
    monkeypatch.setattr(integrate, "fetch_base", lambda r, w: base)
    monkeypatch.setattr(cyc3, "check", lambda applied, **kw: {"status": "green", "label": None, "paths": ["docs/a.md", "docs/b.md"]})
    monkeypatch.setattr(cyc3, "_integration_read", fake_read)
    run_writes: list[int] = []

    def counting_write3(st, recs):
        run_writes.append(len(recs))
        return real_write(st, recs)

    monkeypatch.setattr(integrate, "write_ledger", counting_write3)
    hA_ready = dict(hA, state="ready", created_at=1.0)
    hB_ready = dict(hB, state="ready", created_at=2.0)
    made3 = cyc3.run([hA_ready, hB_ready])
    assert {o["handoff"] for o in made3} == {"hA", "hB"}
    assert run_writes == [2]
    rec3 = integrate.compare(integrate.read_ledger(state3)[0], handoffs)
    assert [r["handoff"] for r in rec3["read_disagreements"]] == ["hB"] and rec3["passes"] is False


def test_matching_judge_and_main_rejection_agrees_while_judge_fit_against_main_reject_blocks():
    """With 10 fitting landings + 1 mechanically-green handoff that BOTH integration-read and main reject,
    compare() records result='agree' (preserving mechanical_result='disagree') and passes=True.
    If integration-read said 'fit' while main rejected it, compare() records disagree and passes=False."""
    base = "b" * 40
    handoffs = {
        f"h{i}": {"state": "landed", "head_sha": f"{i:040x}", "pre_integration_main_sha": base, "landing_mode": "verified"}
        for i in range(10)
    }
    handoffs["h-rej"] = {"state": "rejected", "head_sha": "f" * 40, "reject_main_sha": base}
    obs_base = [
        {"at": 100.0 + i, "handoff": f"h{i}", "head_sha": f"{i:040x}", "base": base, "verdict": "land",
         "members": [f"h{i}"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}}
        for i in range(10)
    ]
    # 1) Judge rejects + main rejects -> combined decision agrees, mechanical_result stays disagree, passes=True!
    obs_match = obs_base + [{
        "at": 120.0, "handoff": "h-rej", "head_sha": "f" * 40, "base": base, "verdict": "land",
        "members": ["h-rej"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
        "integration_read": {"verdict": "reject", "category": "out-of-scope", "reason": "creep"},
    }]
    rec_match = integrate.compare(obs_match, handoffs)
    rej_row = next(r for r in rec_match["rows"] if r["handoff"] == "h-rej")
    assert rej_row["result"] == "agree" and rej_row["mechanical_result"] == "disagree"
    assert rec_match["disagreements"] == [] and rec_match["passes"] is True

    # 2) Judge says fit + main rejects -> disagrees and blocks admission!
    obs_miss = obs_base + [{
        "at": 120.0, "handoff": "h-rej", "head_sha": "f" * 40, "base": base, "verdict": "land",
        "members": ["h-rej"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
        "integration_read": {"verdict": "fit"},
    }]
    rec_miss = integrate.compare(obs_miss, handoffs)
    assert [r["handoff"] for r in rec_miss["disagreements"]] == ["h-rej"] and rec_miss["passes"] is False


def test_step_correction_replay_recovers_judge_fit_against_main_rejection(tmp_path, monkeypatch):
    """When mechanical checks pass, integration-read says fit, and main rejects, touching replay-retry
    schedules a correction replay through _step() on the original batch and enforces 3 subsequent
    fitting landings before passes becomes True."""
    repo = _init_repo(tmp_path)
    state = tmp_path / "state"
    state.mkdir()
    base = _git(repo, "rev-parse", "HEAD")
    handoffs = {
        f"h{i}": {"id": f"h{i}", "state": "landed", "head_sha": f"{i:040x}",
                  "pre_integration_main_sha": base, "landing_mode": "verified", "updated_at": 100.0 + i}
        for i in range(10)
    }
    handoffs["h-rej"] = {"id": "h-rej", "state": "rejected", "head_sha": "f" * 40, "reject_main_sha": base}
    obs = [
        {"at": 100.0 + i, "handoff": f"h{i}", "head_sha": f"{i:040x}", "base": base, "verdict": "land",
         "members": [f"h{i}"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
         "integration_read": {"verdict": "fit"}}
        for i in range(10)
    ] + [{
        "at": 120.0, "handoff": "h-rej", "head_sha": "f" * 40, "base": base, "verdict": "land",
        "members": ["h-rej"], "member_heads": {"h-rej": "f" * 40}, "solo": True, "reason": "ok",
        "verifier_rev": integrate.SHADOW_VERIFIER_REV, "integration_read": {"verdict": "fit"},
    }]
    integrate.write_ledger(state, obs)
    (state / "replay-retry").write_text("fixed prompt\n", encoding="utf-8")

    replayed: list[tuple[str, bool, bool]] = []

    class CorrCycle(integrate.Cycle):
        def replay_on_base(self, h, ubase, *, force_reeval=False, supersedes=None, require_read=False, batch_members=None):
            replayed.append((h["id"], force_reeval, require_read))
            cur, _ = integrate.read_ledger(self.state)
            corr = {
                "at": 200.0, "handoff": h["id"], "head_sha": h["head_sha"], "base": ubase, "verdict": "land",
                "members": [m["id"] for m in (batch_members or [h])], "solo": True, "replay": True,
                "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
                "integration_read": {"verdict": "reject", "category": "out-of-scope", "reason": "caught now"},
            }
            integrate.write_ledger(self.state, cur + [corr])
            return [corr]

    monkeypatch.setattr(integrate, "Cycle", CorrCycle)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: dict(handoffs))
    monkeypatch.setattr(integrate, "published_tip", lambda r: base)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda r, h, o, **kw: (frozenset(), {}))
    ns = type("Args", (), {"worktree": tmp_path / "wt"})()
    assert integrate._step(ns, state, repo) == 0
    assert replayed == [("h-rej", True, True)]

    after_obs, _ = integrate.read_ledger(state)
    rec_after = integrate.compare(after_obs, handoffs)
    assert rec_after["disagreements"] == []
    assert rec_after["post_correction_needed"] == 3 and rec_after["passes"] is False

    # 3 new post-correction fitting landings bring passes to True!
    for j in (10, 11, 12):
        handoffs[f"h{j}"] = {"id": f"h{j}", "state": "landed", "head_sha": f"{j:040x}",
                             "pre_integration_main_sha": base, "landing_mode": "verified", "updated_at": 300.0 + j}
        after_obs.append({
            "at": 300.0 + j, "handoff": f"h{j}", "head_sha": f"{j:040x}", "base": base, "verdict": "land",
            "members": [f"h{j}"], "solo": True, "reason": "ok", "verifier_rev": integrate.SHADOW_VERIFIER_REV,
            "integration_read": {"verdict": "fit"},
        })
    rec_final = integrate.compare(after_obs, handoffs)
    assert rec_final["post_correction_landed_with_read"] == 3 and rec_final["passes"] is True


def test_red_correction_batch_records_inconclusive_for_backoff_and_sequential_rename_reconstruction(tmp_path, monkeypatch):
    """(1) When a correction replay fails mechanical verification and _first_failing() isolates a sibling
    (returning stop=None), replay_on_base still records an inconclusive observation on the requested
    handoff so _step() enforces cooldown/exhaustion instead of looping indefinitely.
    (2) _reconstruct_batch_tree() applies each member's commits sequentially like pick(), matching
    Cycle.assemble() even on a rename-then-rewrite commit sequence with an independent main edit."""
    repo = _init_repo(tmp_path)
    orig_lines = [f"line_{i}" for i in range(40)]
    base0 = _commit(repo, {"docs/old_name.md": "\n".join(orig_lines) + "\n"}, "seed")

    # Worker branch: commit 1 renames old_name.md -> new_name.md; commit 2 rewrites lines 15..39 heavily.
    _git(repo, "checkout", "-b", "w-rename", base0)
    _git(repo, "mv", "docs/old_name.md", "docs/new_name.md")
    _git(repo, "commit", "-m", "rename")
    rewritten = orig_lines[:15] + [f"brand_new_content_{i}_completely_different" for i in range(15, 40)]
    h_head = _commit(repo, {"docs/new_name.md": "\n".join(rewritten) + "\n"}, "rewrite")

    # Main independently edits line 0 of old_name.md -> decision_base!
    _git(repo, "checkout", "main")
    main_lines = ["line_0_from_main"] + orig_lines[1:]
    dec_base = _commit(repo, {"docs/old_name.md": "\n".join(main_lines) + "\n"}, "main edit")

    # Actual shadow assembly via Cycle.assemble() (pick() cherry-picks commit 1 then commit 2):
    wt = tmp_path / "wt"
    st = tmp_path / "st"
    st.mkdir()
    monkeypatch.setattr(integrate, "ownership_problem", lambda r, w: None)
    cyc = integrate.Cycle(repo, wt, st, sandbox=None)
    cyc.base = dec_base
    integrate.ensure_worktree(repo, wt, dec_base)
    cyc.hooks.mkdir(parents=True, exist_ok=True)
    h_ren = {"id": "h-ren", "base_sha": base0, "head_sha": h_head}
    applied, conflicts = cyc.assemble([h_ren])
    assert len(applied) == 1 and conflicts == []
    assembled_tree = _git(wt, "rev-parse", "HEAD^{tree}")
    reconstructed_tree = mechanics_replay._reconstruct_batch_tree(repo, dec_base, [h_ren])
    assert reconstructed_tree == assembled_tree

    # (1) Red correction batch where _first_failing returns (hB, None): hA MUST get an inconclusive record!
    monkeypatch.setattr(cyc, "check", lambda a, **kw: {"status": "red", "label": "lint", "paths": ["docs/new_name.md"]})
    monkeypatch.setattr(cyc, "_first_failing", lambda a, r: ({"id": "hB"}, None))
    added = cyc.replay_on_base(h_ren, dec_base, force_reeval=True, require_read=True, batch_members=[h_ren])
    assert len(added) == 1 and added[0]["handoff"] == "h-ren"
    assert added[0]["verdict"] == "inconclusive" and added[0]["replay"] is True
