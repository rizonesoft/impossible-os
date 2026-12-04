#!/usr/bin/env python3
"""Review findings are filed in the roadmap (operator, 2026-12-02): a section at its review cap files its open P1/P2
as a Spawned-by follow-up section, and a plan, completion or reconciliation pass files what it found missing as
items. Also: an older review kind cannot run uncounted past the cap on a section on the pinned schedule."""
from __future__ import annotations

import json
import pathlib
import subprocess
import sys

import pytest

SCRIPTS = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS))
import review_pin as rp  # noqa: E402  the scripts directory is put on the path just above
import review_spawn as rs  # noqa: E402
rs._sync_real = rs._sync

TODO = "todo/09-test/TODO-01-fixture.md"

ROUND = """Findings:
- [critical] P1 [fix-range] Cold first touch publishes a subtree (src/kernel/mm/vmm.c:279-286)
  Body text.
  Recommendation: Use single-leaf attachment.
- [medium] P2: Allocation failure loops (src/kernel/pe.c:800)
  Recommendation: Return OOM.
- [low] P3 [fix-range] A comment is stale (src/kernel/pe.c:10)
HIGHEST: P1
"""
COMPLETION = """Findings:
- [high] P2: The unload path has no test (src/kernel/pe.c:900)
  Recommendation: Add a regression.
- [low] P3: The docs page omits the new flag (docs/x.md:3)
HIGHEST: P2
"""


def _todo(status4="[ ]", separate_col=False, extra_sections=0):
    if separate_col:
        head = "| ⭐ | Order | \u00a7 | Deliverable | Depends On | Status |\n| --- | :---: | --- | --- | --- | :---: |\n"
        rows = "".join(f"| 💎 | {i} | \u00a7{i} | Thing {i} | -- | {status4 if i == 4 else '[ ]'} |\n" for i in range(1, 5))
    else:
        head = "| ⭐ | Order | Deliverable | Depends On | Status |\n| --- | :---: | --- | --- | :---: |\n"
        rows = "".join(f"| 💎 | {i} | \u00a7{i} Thing {i} | -- | {status4 if i == 4 else '[ ]'} |\n" for i in range(1, 5))
    stamps = "> **Verified:** 2026-07-31 | commit `x` | 1/1\n> **Quality reviewed:** 2026-07-31 | Codex\n\n"
    body = "".join(f"## {i}. Thing {i}\n\n**Design:** n/a\n\n- [x] done item\n  - detail\n\n"
                   + (stamps if i == 4 and status4 == "[x]" else "") + "---\n\n"
                   for i in range(1, 5 + extra_sections))
    return f"# Fixture\n\n## Implementation Order\n\n{head}{rows}\n{body}## Verification\n\n- [ ] run it\n"


@pytest.fixture
def repo(tmp_path, monkeypatch):
    (tmp_path / "todo/09-test").mkdir(parents=True)
    subprocess.run(["git", "init", "-q", str(tmp_path)], check=True, timeout=30)   # the filing lock lives in .git
    count = [0]

    def transcript(text):
        count[0] += 1
        log = tmp_path / f"{count[0]}-pass.out"
        log.write_text("[codex] noise\n" + rp.REVIEW_HEADER + "\n\n" + text)
        return str(log)

    def receipt(kind, text, head="a" * 40):
        return json.dumps({"ts": 1, "kind": kind, "todo": TODO, "section": 4, "head": head,
                           "logFile": transcript(text), "pass_checked": True, "rc": 0,
                           "route": "codex-dispatch.sh", "done_file": True})

    monkeypatch.setattr(rp, "receipt_complete", lambda e: True)
    monkeypatch.setattr(rs, "_sync", lambda root: None)       # the planner is tested on its own
    receipt.transcript = transcript
    return tmp_path, receipt


def _run(root, *args):
    return rs.main([TODO, "4", "--manifest", str(root / "manifest.jsonl"), "--root", str(root), *args])


def test_at_the_cap_open_p1_p2_become_a_new_section_with_its_row(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", "HIGHEST: none\n") + "\n" + receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "## 5. Section 4's open findings" in text
    assert "> **Spawned-by:** section 4 (review)" in text and "> **User impact:** " in text
    assert "- [ ] Cold first touch publishes a subtree" in text and "- [ ] Allocation failure loops" in text
    assert "A comment is stale" not in text                       # a P3 is fixed in the fix commit, not filed
    rows = [[c.strip() for c in ln.strip().strip("|").split("|")] for ln in text.splitlines() if ln.startswith("|")]
    assert ["💎", "5", "\u00a75 Section 4's open findings -- 2 left at the review cap", "\u00a74", "[ ]"] in rows
    assert text.index("## 5. Section 4") < text.index("## Verification")   # body after the last numbered section
    assert _run(root, "--cap") == 0 and (root / TODO).read_text() == text  # nothing is filed twice


def test_the_row_takes_the_parent_rows_shape(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo(separate_col=True))
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    rows = [[c.strip() for c in ln.strip().strip("|").split("|")] for ln in (root / TODO).read_text().splitlines()
            if ln.startswith("|")]
    assert ["💎", "5", "\u00a75", "Section 4's open findings -- 2 left at the review cap", "\u00a74", "[ ]"] in rows
    fmt = subprocess.run([sys.executable, str(SCRIPTS / "format-md-tables.py"), "--check", str(root / TODO)],
                         capture_output=True, text=True)
    assert fmt.returncode == 0, fmt.stdout                              # lint Check 17 takes it as written


def test_a_99_section_file_names_a_new_file_instead(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo(extra_sections=95))
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    before = (root / TODO).read_text()
    assert _run(root, "--cap") == 4 and (root / TODO).read_text() == before


def test_completion_gaps_are_items_in_the_open_section(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text("")             # the pass's own receipt is not complete yet
    assert _run(root, "--gaps", "completion", "--transcript", receipt.transcript(COMPLETION)) == 0
    text = (root / TODO).read_text()
    sec4 = text[text.index("## 4. Thing 4"):text.index("## Verification")]
    assert "- [ ] The unload path has no test" in sec4 and "- [ ] The docs page omits the new flag" in sec4
    assert "## 5." not in text


def test_gaps_of_a_stamped_section_go_to_its_follow_up(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo(status4="[x]"))
    (root / "manifest.jsonl").write_text("")
    assert _run(root, "--gaps", "completion", "--transcript", receipt.transcript(COMPLETION)) == 0
    text = (root / TODO).read_text()
    assert "## 5. Section 4's open findings" in text
    sec4 = text[text.index("## 4. Thing 4"):text.index("## 5.")]
    assert "unload path" not in sec4
    # A second gap pass adds to that follow-up rather than opening another.
    assert _run(root, "--gaps", "plan", "--transcript",
                receipt.transcript("- [high] P1: Missing reset path (a.c:1)\nHIGHEST: P1\n")) == 0
    text = (root / TODO).read_text()
    assert "## 6." not in text and "- [ ] Missing reset path" in text[text.index("## 5."):]


def test_an_older_kind_cannot_run_uncounted_on_a_pinned_section(tmp_path, monkeypatch):
    monkeypatch.setattr(rp, "receipt_complete", lambda e: True)
    m = tmp_path / "manifest.jsonl"
    todo = "todo/00-infrastructure/TODO-01-developer-tooling-stack.md"

    def allowed(kind):
        return subprocess.run([sys.executable, str(SCRIPTS / "review_pin.py"), "--pass-allowed", kind, todo, "99",
                               "--manifest", str(m)], capture_output=True, text=True)
    m.write_text("")
    assert allowed("re-adversarial").returncode == 0               # a section on the older kinds keeps them
    m.write_text(json.dumps({"ts": 1, "kind": "round", "todo": todo, "section": 99, "head": "a" * 40,
                             "pass_checked": True, "rc": 0, "route": "codex-dispatch.sh", "done_file": True,
                             "logFile": str(tmp_path / "x.out")}) + "\n")
    (tmp_path / "x.out").write_text("x")
    (tmp_path / "x.out.done").write_text("0\n")
    r = allowed("re-adversarial")
    assert r.returncode == 5 and "pinned schedule" in r.stderr, (r.returncode, r.stderr)
    assert allowed("round").returncode == 0


def test_the_dispatcher_files_findings_at_the_cap_and_after_gap_passes():
    text = (SCRIPTS / "codex-dispatch.sh").read_text()
    assert text.count("file_findings --cap") == 2
    gaps = 'file_findings --gaps "$KIND" --transcript "$LOG_FILE" --head "$TREE_HEAD"'
    assert gaps in text and text.index(gaps) < text.index('mv -fT "$done_tmp" "$LOG_FILE.done"')
    assert '"$KIND:${DECLARED_HIGHEST:-$PASS_HIGHEST}"' in text     # a settled finding is still filed
    # An older kind on a pinned section is refused before the pass runs (exit 5 from --pass-allowed).
    older = text.index('if [ "$OLD_RC" = "5" ]')
    assert older < text.index("LAUNCH_ID=")


def test_a_gap_first_pass_is_filed_from_its_own_transcript(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text("")
    assert _run(root, "--gaps", "completion", "--transcript", receipt.transcript(COMPLETION)) == 0
    assert _run(root, "--gaps", "reconciliation", "--transcript",
                receipt.transcript("- [low] P3: Another gap (b.c:2)\nHIGHEST: P3\n")) == 0
    sec4 = (root / TODO).read_text().split("## 4. Thing 4")[1]
    assert "The unload path has no test" in sec4 and "Another gap" in sec4


def test_a_finding_noted_in_the_parent_still_reaches_the_follow_up(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo().replace("## 4. Thing 4\n\n**Design:** n/a\n\n- [x] done item",
                                             "## 4. Thing 4\n\n**Design:** n/a\n\n- [x] Cold first touch publishes a subtree\n"
                                             "- [ ] Allocation failure loops"))
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    follow = text[text.index("## 5. Section 4"):]
    assert "- [ ] Cold first touch publishes a subtree" in follow and "- [ ] Allocation failure loops" in follow
    assert _run(root, "--cap") == 0 and (root / TODO).read_text() == text
    assert follow.count("Allocation failure loops") == 1


BOOT_DEVICE = """# Fixture

## Implementation Order

| ⭐  | Order | Deliverable                     | Depends On | Status |
| --- | :---: | ------------------------------- | ---------- | :----: |
| 💎  |   1   | Boot device identification      | --         |  [x]   |
| 💎  |   2   | Filesystem access scoped        | \u00a71         |  [x]   |
| 💎  |   3   | Fallback chain                  | \u00a72         |  [ ]   |

## 1. Boot device identification

- [x] done

> **Verified:** 2026-07-31 | commit `x` | 1/1
> **Quality reviewed:** 2026-07-31 | Codex

## 2. Filesystem access scoped

- [x] done

> **Verified:** 2026-07-31 | commit `x` | 1/1
> **Quality reviewed:** 2026-07-31 | Codex

## 3. Fallback chain

- [ ] todo

## Verification

- [ ] run it
"""

STEP_FIRST = """# Fixture

## Implementation Order

| Step | Section                    | 💎/⭐ | Dependency    |
| ---- | -------------------------- | ----- | ------------- |
| 1    | Research charter           | ⭐    | This file     |
| 2    | Architecture options       | ⭐    | \u00a71            |

## 1. Research charter

- [ ] charter

## 2. Architecture options

- [ ] options
"""


def test_a_stamped_row_without_a_sign_is_read_as_stamped(repo, tmp_path):
    root, receipt = repo
    todo = root / TODO
    todo.write_text(BOOT_DEVICE)
    rc = rs.main([TODO, "2", "--manifest", str(root / "manifest.jsonl"), "--root", str(root), "--gaps", "completion",
                  "--transcript", receipt.transcript(COMPLETION)])
    assert rc == 0
    text = todo.read_text()
    sec2 = text[text.index("## 2. Filesystem"):text.index("## 3. Fallback")]
    assert "unload path" not in sec2                               # no orphan behind the stamps
    assert "## 4. Section 2's open findings" in text and "> **Spawned-by:** section 2 (review)" in text
    rows = {r["n"]: r for r in rs.graph_build.extract_implementation_order(text)}
    assert 4 in rows and rows[4]["status"].strip() == ""


def test_a_step_first_table_gets_a_row_the_parser_reads(repo):
    root, receipt = repo
    (root / TODO).write_text(STEP_FIRST)
    rows = rs._table(STEP_FIRST.splitlines())
    assert rows is not None
    at, row = rs._new_row(STEP_FIRST.splitlines(), rows, 2, 3, 1)
    probe = STEP_FIRST.splitlines()
    probe.insert(at, row)
    got = {r["n"]: r for r in rs.graph_build.extract_implementation_order("\n".join(probe))}
    assert 3 in got and got[3]["status"].strip() == ""


def test_an_unreadable_table_writes_nothing(repo):
    root, receipt = repo
    text = _todo().replace("## Implementation Order", "## Plan Order")
    (root / TODO).write_text(text)
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 2 and (root / TODO).read_text() == text


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))


def test_a_bracketed_priority_is_filed_and_an_unreadable_finding_files_nothing(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    mixed = "- [critical] [P1] data loss (a.py:3)\n- [low] P3: [settled] a nit (b.py:1)\nHIGHEST: P1\n"
    (root / "manifest.jsonl").write_text(receipt("round", mixed) + "\n")
    assert _run(root, "--cap") == 0
    assert "- [ ] data loss" in (root / TODO).read_text()
    text = _todo()
    (root / TODO).write_text(text)
    bad = "- [critical] P1 data loss in a shape (a.py:3\n- [high] weird line\nHIGHEST: P1\n"
    assert _run(root, "--gaps", "completion", "--transcript", receipt.transcript(bad)) == 2
    assert (root / TODO).read_text() == text


def test_a_glyph_form_follow_up_is_reused(repo):
    root, receipt = repo
    text = _todo().replace("## Verification", "## 5. Older follow-up\n\n> **Spawned-by:** \u00a74 (review)\n\n"
                                              "- [ ] an earlier item\n\n## Verification")
    text = text.replace("| 💎 | 4 | \u00a74 Thing 4 | -- | [ ] |", "| 💎 | 4 | \u00a74 Thing 4 | -- | [ ] |\n| 💎 | 5 | \u00a75 Older follow-up | \u00a74 | [ ] |")
    (root / TODO).write_text(text)
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    out = (root / TODO).read_text()
    assert "## 6." not in out and "- [ ] Cold first touch publishes a subtree" in out[out.index("## 5. Older"):]


def test_overlapping_filings_in_one_todo_both_land(repo):
    import threading
    root, receipt = repo
    (root / TODO).write_text(_todo())
    t1 = receipt.transcript("- [high] P2: Gap one (a.c:1)\nHIGHEST: P2\n")
    t2 = receipt.transcript("- [high] P2: Gap two (b.c:1)\nHIGHEST: P2\n")
    real = rs._publish

    def slow(path, before, lines):          # widen the window between the read and the write
        import time
        time.sleep(0.2)
        return real(path, before, lines)
    rs._publish = slow
    try:
        rcs = []
        a = threading.Thread(target=lambda: rcs.append(rs.main([TODO, "3", "--manifest", "/dev/null", "--root", str(root),
                                                                "--gaps", "completion", "--transcript", t1])))
        b = threading.Thread(target=lambda: rcs.append(rs.main([TODO, "4", "--manifest", "/dev/null", "--root", str(root),
                                                                "--gaps", "completion", "--transcript", t2])))
        a.start(); b.start(); a.join(); b.join()
    finally:
        rs._publish = real
    out = (root / TODO).read_text()
    assert rcs == [0, 0] and "- [ ] Gap one" in out and "- [ ] Gap two" in out


def test_a_failed_plan_sync_is_reported_and_a_retry_runs_it(repo, monkeypatch):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    tr = receipt.transcript(COMPLETION)
    calls = []

    def failing(r):
        calls.append(r)
        raise rs.FileError("the TODO holds the findings but the plan sync failed", 3)
    monkeypatch.setattr(rs, "_sync", failing)
    assert _run(root, "--gaps", "completion", "--transcript", tr) == 3
    assert "The unload path has no test" in (root / TODO).read_text()
    monkeypatch.setattr(rs, "_sync", lambda r: calls.append(r))
    assert _run(root, "--gaps", "completion", "--transcript", tr) == 0 and len(calls) == 2


def test_filers_with_different_temporary_directories_share_one_lock(repo):
    import os
    root, receipt = repo
    (root / TODO).write_text(_todo())
    procs = []
    for i, gap in enumerate(("Gap one", "Gap two", "Gap three")):
        tr = receipt.transcript(f"- [high] P2: {gap} (a.c:{i + 1})\nHIGHEST: P2\n")
        tmp = root / f"tmp{i}"
        tmp.mkdir()
        code = ("import sys, time; sys.path.insert(0, %r); import review_spawn as rs\n"
                "rs._sync = lambda r: None\n"
                "real = rs._publish\n"
                "rs._publish = lambda *a: (time.sleep(0.3), real(*a))[1]\n"
                "sys.exit(rs.main(%r))") % (str(SCRIPTS), [TODO, str(3 + i % 2), "--manifest", "/dev/null", "--root",
                                                            str(root), "--gaps", "completion", "--transcript", tr])
        # Each filer leads its own process group, so teardown can stop its whole tree (a child never outlives
        # its test, global rules section 11).
        procs.append(subprocess.Popen([sys.executable, "-c", code], env={**os.environ, "TMPDIR": str(tmp)},
                                      stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, start_new_session=True))
    try:
        rcs = [pr.wait(timeout=60) for pr in procs]
        errs = [pr.stderr.read() for pr in procs]
    finally:
        import signal
        for pr in procs:
            if pr.poll() is None:
                try:
                    os.killpg(pr.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            pr.wait(timeout=10)
            pr.stderr.close()
    out = (root / TODO).read_text()
    assert rcs == [0, 0, 0], errs
    assert all(f"- [ ] {g}" in out for g in ("Gap one", "Gap two", "Gap three"))


def test_a_missing_planner_is_a_sync_failure_and_a_retry_repairs_it(repo, monkeypatch):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    tr = receipt.transcript(COMPLETION)
    monkeypatch.setattr(rs, "_sync", rs.__dict__["_sync_real"])
    assert _run(root, "--gaps", "completion", "--transcript", tr) == 3     # no scripts/todo-plan.py under root
    filed = (root / TODO).read_text()
    assert filed.count("The unload path has no test") == 1
    (root / "scripts").mkdir()
    (root / "scripts/todo-plan.py").write_text("import pathlib; pathlib.Path('synced').write_text('1')\n")
    assert _run(root, "--gaps", "completion", "--transcript", tr) == 0
    assert (root / "synced").exists() and (root / TODO).read_text() == filed


def test_a_fenced_heading_is_not_a_section_boundary(repo):
    """Headings come from the shared rule (todo_fence): a `## N.` inside a code fence neither starts a section nor
    ends one, so a gap is filed in the section that really holds the fence."""
    root, receipt = repo
    fenced = "```\n## 9. Not a heading\n```\n"
    (root / TODO).write_text(_todo().replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n" + fenced + "\n"))
    assert _run(root, "--gaps", "completion", "--transcript", receipt.transcript(COMPLETION)) == 0
    text = (root / TODO).read_text()
    sec4 = text[text.index("## 4. Thing 4"):text.index("## Verification")]
    assert "## 9. Not a heading" in sec4 and "- [ ] The unload path has no test" in sec4
    # The item follows the section's own last item, which sits after the fence: a hand-rolled splitter ended the
    # section at the fenced line and put the item inside the fence.
    assert sec4.index("- [x] done item") < sec4.index("- [ ] The unload path has no test")
    assert "## 10." not in text
