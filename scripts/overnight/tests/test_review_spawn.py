#!/usr/bin/env python3
"""Review findings are filed in the roadmap (operator, 2026-12-02): a section at its review cap files its open P1/P2
as a Spawned-by follow-up section, and a plan, completion or reconciliation pass files what it found missing as
items. Also: an older review kind cannot run uncounted past the cap on a section on the pinned schedule."""
from __future__ import annotations

import json
import pathlib
import re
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
    monkeypatch.setattr(rs.review_gates, "classify", lambda *a, **k: None)   # no judge: every finding is filed
    receipt.transcript = transcript
    return tmp_path, receipt


def _head(root):
    """A commit in the fixture repository: a stop counts only when its head is on the checkout's history."""
    subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q",
                    "--allow-empty", "-m", "c"], check=True, timeout=30)
    return subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"], capture_output=True, text=True,
                          check=True, timeout=30).stdout.strip()


def _run(root, *args):
    return rs.main([TODO, "4", "--manifest", str(root / "manifest.jsonl"), "--root", str(root), *args])


def test_at_the_cap_open_p1_p2_become_a_new_section_with_its_row(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", "HIGHEST: none\n") + "\n" + receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "## 5. Review follow-up: Thing 4" in text
    assert "> **Spawned-by:** section 4 (review)" in text and "> **User impact:** " in text
    assert "- [ ] Cold first touch publishes a subtree" in text and "- [ ] Allocation failure loops" in text
    assert "A comment is stale" not in text                       # a P3 is fixed in the fix commit, not filed
    rows = [[c.strip() for c in ln.strip().strip("|").split("|")] for ln in text.splitlines() if ln.startswith("|")]
    assert ["💎", "5", "\u00a75 Review follow-up: Thing 4 -- 2 left at the review cap", "\u00a74", "[ ]"] in rows
    assert text.index("## 5. Review follow-up: Thing 4") < text.index("## Verification")   # body after the last numbered section
    assert _run(root, "--cap") == 0 and (root / TODO).read_text() == text  # nothing is filed twice


def test_at_the_cap_a_finding_a_later_pass_rechecked_is_not_filed_again(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    perf1 = ROUND.replace("Cold first touch publishes a subtree", "A copy of the whole log on every call")
    rows = [receipt("round", "HIGHEST: none\n", head="a" * 40),
            receipt("performance", perf1, head="b" * 40),              # answered by the next performance pass
            receipt("completion", COMPLETION, head="b" * 40),          # answered by the reconciliation
            receipt("performance", "HIGHEST: none\n", head="c" * 40),
            receipt("reconciliation", ROUND, head="c" * 40)]           # the last pass: nothing re-checked it
    (root / "manifest.jsonl").write_text("\n".join(rows) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "- [ ] Cold first touch publishes a subtree" in text
    assert "A copy of the whole log" not in text and "The unload path has no test" not in text
    same = [receipt("round", "HIGHEST: none\n"), receipt("performance", perf1, head="b" * 40),
            receipt("performance", "HIGHEST: none\n", head="b" * 40)]  # a re-run on the same candidate answers nothing
    (root / "manifest.jsonl").write_text("\n".join(same) + "\n")
    assert _run(root, "--cap") == 0 and "- [ ] A copy of the whole log on every call" in (root / TODO).read_text()


def test_the_row_takes_the_parent_rows_shape(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo(separate_col=True))
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    rows = [[c.strip() for c in ln.strip().strip("|").split("|")] for ln in (root / TODO).read_text().splitlines()
            if ln.startswith("|")]
    assert ["💎", "5", "\u00a75", "Review follow-up: Thing 4 -- 2 left at the review cap", "\u00a74", "[ ]"] in rows
    fmt = subprocess.run([sys.executable, str(SCRIPTS / "format-md-tables.py"), "--check", str(root / TODO)],
                         capture_output=True, text=True)
    assert fmt.returncode == 0, fmt.stdout                              # lint Check 17 takes it as written


SUCC = "todo/09-test/TODO-02-review-pipeline.md"
DECLARE = "> **Continued in:** TODO-02-review-pipeline.md (Review Pipeline), created when this file is full\n\n"


def _flat(text):
    """Table cells compared without the alignment padding (filings align every table they touch)."""
    return re.sub(r" +", " ", text)


def _full(root, receipt, declare=True, text=ROUND):
    """A TODO at its 99-section cap (optionally declaring its successor) with a docs page covering it."""
    body = _todo(extra_sections=95)
    if declare:
        body = body.replace("## Implementation Order", DECLARE + "## Implementation Order", 1)
    (root / TODO).write_text('---\nschema_version: 1\nid: fixture\ndomain: 09-test\nstatus: active\n'
                             'title: "TODO-01 -- Fixture"\n---\n\n' + body)
    (root / "docs").mkdir(exist_ok=True)
    (root / "docs/fixture.md").write_text(f"<!-- docs: covers={TODO} -->\n# Fixture\n")
    (root / "manifest.jsonl").write_text(receipt("round", text) + "\n")


def test_a_full_file_with_no_declared_successor_is_refused_with_a_name_to_declare(repo):
    """Operator, 2026-12-04: a successor gets a proper subject name, which this script never invents."""
    root, receipt = repo
    _full(root, receipt, declare=False)
    before = (root / TODO).read_text()
    assert _run(root, "--cap") == 4 and (root / TODO).read_text() == before
    assert not (root / SUCC).exists()


def test_a_full_file_continues_in_its_declared_successor(repo):
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    parent = (root / TODO).read_text()
    succ = (root / SUCC).read_text()
    assert "> **Continued in:** [TODO-02 -- Review Pipeline](TODO-02-review-pipeline.md)" in parent
    assert "## 100." not in parent                                       # the full file gains no section
    assert 'title: "TODO-02 -- Review Pipeline"' in succ and "id: review-pipeline" in succ
    assert "## 1. Review follow-up: Thing 4" in succ
    assert "> **Spawned-by:** section 4 (review) of [TODO-01-fixture section 4](TODO-01-fixture.md#4-thing-4)" in succ
    assert "- [ ] Cold first touch publishes a subtree" in succ and "- [ ] Allocation failure loops" in succ
    assert "| 💎 | 1 | \u00a71 Review follow-up: Thing 4 -- 2 left at the review cap | TODO-01 \u00a74 | [ ] |" in _flat(succ)
    assert f"covers={TODO},{SUCC} " in (root / "docs/fixture.md").read_text()
    sys.path.insert(0, str(SCRIPTS / "todo-graph"))
    import build as graph_build
    assert [r["n"] for r in graph_build.extract_implementation_order(succ)] == [1]
    # Filed once; a new finding joins the same follow-up.
    assert _run(root, "--cap") == 0 and (root / SUCC).read_text() == succ
    (root / "manifest.jsonl").write_text(receipt("round", ROUND.replace("Allocation failure loops", "A new leak")) + "\n")
    assert _run(root, "--cap") == 0
    assert "- [ ] A new leak" in (root / SUCC).read_text() and "## 2." not in (root / SUCC).read_text()


def test_a_second_parent_section_files_after_the_tables_were_aligned(repo):
    """Astra, overflow round 1: the successor's table was found by the parent's exact header line, which its own
    alignment changes, so the second parent section to file there failed."""
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    r3 = json.loads(receipt("round", ROUND.replace("Cold first touch", "Section three defect")))
    r3["section"] = 3
    (root / "manifest.jsonl").write_text(json.dumps(r3) + "\n")
    assert rs.main([TODO, "3", "--manifest", str(root / "manifest.jsonl"), "--root", str(root), "--cap"]) == 0
    succ = (root / SUCC).read_text()
    assert "## 2. Review follow-up: Thing 3" in succ and "- [ ] Section three defect" in succ
    assert [r["n"] for r in __import__("build").extract_implementation_order(succ)] == [1, 2]


def test_an_interrupted_filing_repairs_the_docs_page_on_its_next_run(repo):
    """Astra, overflow round 1: a filing stopped after the successor was written left it off the docs page, and a
    retry that found nothing new returned early."""
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    (root / "docs/fixture.md").write_text(f"<!-- docs: covers={TODO} -->\n# Fixture\n")
    assert _run(root, "--cap") == 0
    assert f"covers={TODO},{SUCC} " in (root / "docs/fixture.md").read_text()


def test_a_successor_section_is_not_its_parents_follow_up(repo):
    """Astra, overflow round 1: a successor section carries its parent's provenance (`section 4 (review) of ...`);
    the successor's own section 4 at its cap must get its own follow-up, not be mistaken for it."""
    root, receipt = repo
    line = "> **Spawned-by:** section 4 (review) of [TODO-09-other section 4](TODO-09-other.md#4-x)"
    text = _todo().replace("## 4. Thing 4\n\n", f"## 4. Thing 4\n\n{line}\n\n", 1)
    (root / TODO).write_text(text)
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    out = (root / TODO).read_text()
    assert "## 5. Review follow-up: Thing 4" in out and "> **Spawned-by:** section 4 (review)\n" in out


def test_the_provenance_anchor_keeps_underscores():
    """Astra, overflow round 1: GitHub's anchor keeps `_` (todo-graph validate.py _slugify_heading)."""
    assert rs._provenance(23, TODO, "Unify SKIP_REVIEW_HOOK opt-out").endswith("#23-unify-skip_review_hook-opt-out)")


def test_a_provenance_line_is_read_only_against_its_own_file():
    """A follow-up in the successor names its parent's section; it never counts as spawned by the successor's own
    section of that number, and the parent's design follow-up is found through it."""
    import review_gates
    import todo_fence
    line = "> **Spawned-by:** section 4 (review) of [TODO-01-fixture section 4](TODO-01-fixture.md#4-thing-4)"
    assert todo_fence.spawned_from_elsewhere(line) and not todo_fence.spawned_from_elsewhere(
        "> **Spawned-by:** section 4 (review)")
    cont = f"## 1. Review follow-up: Thing 4\n\n{line}\n\n- [ ] fix design {'a' * 12}\n"
    assert review_gates.follow_up_names_design("", 4, "a" * 64, [("TODO-02-x.md", cont)], "TODO-01-fixture.md")
    assert not review_gates.follow_up_names_design("", 4, "a" * 64, [("TODO-02-x.md", cont)], "TODO-09-other.md")
    assert not review_gates.follow_up_names_design(cont, 4, "a" * 64)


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
    assert "## 5. Review follow-up: Thing 4" in text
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
    assert text.count("file_findings --cap") == 1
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
    follow = text[text.index("## 5. Review follow-up: Thing 4"):]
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
    assert "## 4. Review follow-up: Filesystem access scoped" in text and "> **Spawned-by:** section 2 (review)" in text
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



SMALL = """Findings:
- [medium] P2: Allocation failure loops (src/kernel/pe.c:800)
  Recommendation: Return OOM.
HIGHEST: P2
"""


def _shared(items=1, status="[ ]", release="", generation=""):
    """The fixture with section 5: the open follow-up of section 2, holding `items` findings."""
    text = _todo()
    row = f"| X | 5 | \u00a75 Review follow-up{generation}: Thing 2 | \u00a72 | {status} |\n"
    at = text.index("\n## 1. ")
    body = ("## 5. Review follow-up: Thing 2\n\n> **Spawned-by:** section 2 (review)\n\n**Design:** n/a\n\n" + release
            + "".join(f"- [ ] Old finding {i}\n  - P2, round pass\n" for i in range(items))
            + '- [ ] Commit: "x"\n\n---\n\n')
    text = text[:at] + row + text[at:]
    front = "---\nschema_version: 1\nid: fixture\ndomain: 09-test\nstatus: active\ntitle: \"Fixture\"\n---\n\n"
    return front + text.replace("## Verification", body + "## Verification")


def _section(text, n):
    lines = text.splitlines()
    return "\n".join(next(lines[s:e] for k, s, e in rs._bounds(lines) if k == n))


def _cap(root, receipt, text, findings):
    (root / TODO).write_text(text)
    (root / "manifest.jsonl").write_text(receipt("round", findings) + "\n")
    assert _run(root, "--cap") == 0
    return (root / TODO).read_text()


def test_a_p2_joins_the_files_open_follow_up(repo):
    root, receipt = repo
    text = _cap(root, receipt, _shared(), SMALL)
    five = _section(text, 5)
    assert "## 6." not in text and "Allocation failure loops" in five and "Old finding 0" in five
    assert "> **Spawned-by:** section 2 (review)\n> **Spawned-by:** section 4 (review)" in five
    row = next(b for b in text.splitlines() if b.startswith("|") and "\u00a75 " in b)
    assert "\u00a74, \u00a72" in row
    assert _run(root, "--cap") == 0 and (root / TODO).read_text() == text      # a retry finds it filed


@pytest.mark.parametrize("why, text, findings", [
    ("a P1 is its own work", _shared(), ROUND),
    ("it is full", _shared(items=8), SMALL),
    ("its work has begun", _shared(status="[/]"), SMALL),
    ("it is for a later release", _shared(release="**Release:** later\n\n"), SMALL),
])
def test_a_follow_up_of_its_own(repo, why, text, findings):
    root, receipt = repo
    after = _cap(root, receipt, text, findings)
    assert "Allocation failure loops" in _section(after, 6), why
    assert "section 4 (review)" in _section(after, 6) and "Allocation" not in _section(after, 5), why


def test_a_parity_gap_gets_a_section_of_its_own(repo):
    root, receipt = repo
    text = _shared().replace("| [ ] |\n| X | 5", "| [x] |\n| X | 5")
    text = text.replace("## 5. Review", "> **Verified:** 2026-07-31 | commit `x` | 1/1\n"
                        "> **Quality reviewed:** 2026-07-31 | Codex\n\n---\n\n## 5. Review", 1)
    (root / TODO).write_text(text)
    assert _run(root, "--gaps", "completion", "--transcript", receipt.transcript(COMPLETION)) == 0
    after = (root / TODO).read_text()
    assert "The unload path has no test" in _section(after, 6) and "unload" not in _section(after, 5)


def test_its_own_full_follow_up_hands_over_to_the_next(repo):
    root, receipt = repo
    text = _shared(items=8).replace("Spawned-by:** section 2", "Spawned-by:** section 4")
    after = _cap(root, receipt, text, SMALL)
    assert "Allocation failure loops" in _section(after, 6) and "Allocation" not in _section(after, 5)


def test_a_third_generation_replaces_the_mechanism(repo):
    root, receipt = repo
    text = _todo().replace("## 3. Thing 3\n\n", "## 3. Thing 3\n\n> **Spawned-by:** section 2 (review)\n\n")
    text = text.replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n> **Spawned-by:** section 1 (review)\n"
                        "> **Spawned-by:** section 3 (review)\n\n")
    assert [k for k, _c in rs.generations(text.splitlines(), 4)] == [3, 4]      # the longest line, not the first
    after = _section(_cap(root, receipt, text, SMALL), 5)
    assert after.index("- [ ] Redesign of: the mechanism") < after.index("- [ ] Allocation failure loops")
    assert "generation 3" in after


def test_a_second_generation_does_not(repo):
    root, receipt = repo
    text = _todo().replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n> **Spawned-by:** section 3 (review)\n"
                           "**Release:** later\n\n")
    after = _section(_cap(root, receipt, text, SMALL), 5)
    assert "Redesign of:" not in after and "**Release:** later" in after


def test_a_follow_up_of_a_section_with_no_release_line_is_for_the_first_release(repo):
    root, receipt = repo
    assert "\n**Release:** 1\n" in _section(_cap(root, receipt, _todo(), SMALL), 5)


def test_a_follow_up_that_the_section_waits_for_does_not_take_its_findings(repo):
    root, receipt = repo
    text = _shared()
    row = next(b for b in text.splitlines() if b.startswith("|") and "\u00a74 " in b)
    after = _cap(root, receipt, text.replace(row, row.replace("| -- |", "| \u00a75 |")), SMALL)
    assert "Allocation failure loops" in _section(after, 6) and "Allocation" not in _section(after, 5)


def test_a_shared_generation_does_not_end_the_lineages_it_holds():
    text = _todo().replace("## 3. Thing 3\n\n", "## 3. Thing 3\n\n> **Spawned-by:** section 2 (review)\n\n"
                           + "- [ ] a\n" * 10 + "\n")
    shared = "> **Spawned-by:** section 3 (review)\n> **Spawned-by:** section 1 (review)\n\n" + "- [ ] b\n" * 10
    text = text.replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n" + shared + "\n")
    line = rs.generations(text.splitlines(), 4)
    assert [k for k, _c in line] == [3, 4] and line[1][1] is None
    found = [(f"finding {i}", "P2", "round", "", "a.py:1", "") for i in range(10)]
    assert rs.lineage_verdict(text.splitlines(), 4, found) == (found, None)


def _find(title, level="P2", kind="round", loc="a.py:1"):
    return (title, level, kind, "", loc, "")


def _file(root, text, *batches, mode="cap", **kw):
    """The fixture after each batch of findings of section 4 was filed, one filing after the other."""
    if text:
        (root / TODO).write_text(text)
    for batch in batches:
        rs.file_findings(str(root), TODO, "4", batch, mode, **kw)
    return (root / TODO).read_text()


STAMPS = "> **Verified:** 2026-07-31 | commit `x` | 1/1\n> **Quality reviewed:** 2026-07-31 | Codex\n\n"


@pytest.mark.parametrize("first, then, mode", [
    (_find("small"), _find("grave", "P1"), "cap"),                      # after a join, a P1 still stands alone
    (_find("small"), _find("missing", kind="completion"), "gaps"),      # and so does a parity gap
])
def test_a_shared_follow_up_takes_no_p1_or_gap_later(repo, first, then, mode):
    root, _receipt = repo
    text = _shared().replace("| [ ] |\n| X | 5", "| [x] |\n| X | 5").replace("## 5. Review", STAMPS + "---\n\n## 5. Review", 1)
    assert "small" in _section(_file(root, text, [first]), 5)
    after = _file(root, None, [then], mode=mode)
    assert then[0] in _section(after, 6) and then[0] not in _section(after, 5)


@pytest.mark.parametrize("held", ["P1, round pass", "P2, completion pass at `abc`"])
def test_a_section_opened_for_a_p1_or_a_gap_is_never_shared(repo, held):
    root, _receipt = repo
    after = _file(root, _shared().replace("P2, round pass", held), [_find("small")])
    assert "small" in _section(after, 6) and "small" not in _section(after, 5)


def test_a_title_the_shared_follow_up_holds_is_one_item(repo):
    root, _receipt = repo
    after = _section(_file(root, _shared(items=8), [_find("Old finding 0", loc="b.py:2")]), 5)     # full, yet no new item
    assert after.count("- [ ] Old finding 0") == 1 and "`b.py:2`" in after and "section 4 (review)" in after


def test_a_third_generation_does_not_join_another_sections_follow_up(repo):
    root, _receipt = repo
    text = _shared()
    for child, parent in ((3, 1), (4, 3)):
        text = text.replace(f"## {child}. Thing {child}\n\n", f"## {child}. Thing {child}\n\n> **Spawned-by:** section {parent} (review)\n\n")
    after = _file(root, text, [_find("small")])
    six = _section(after, 6)
    assert six.index("- [ ] Redesign of: the mechanism") < six.index("- [ ] small") and "small" not in _section(after, 5)


def test_a_range_or_a_path_through_another_file_is_a_wait(repo):
    root, _receipt = repo
    other = root / "todo/09-test/TODO-02-other.md"
    row = next(b for b in _shared().splitlines() if b.startswith("|") and "\u00a74 " in b)
    front = _shared()[:_shared().index("# Fixture")].replace("fixture", "other")
    other.write_text(front + "# Other\n\n## Implementation Order\n\n| \u2b50 | Order | Deliverable | Depends On | Status |\n"
                     "| --- | :---: | --- | --- | :---: |\n| X | 1 | \u00a71 One | TODO-01 \u00a75 | [ ] |\n\n## 1. One\n\n- [ ] a\n")
    for cell in ("\u00a75-\u00a75", "TODO-02 \u00a71"):
        after = _file(root, _shared().replace(row, row.replace("| -- |", f"| {cell} |")), [_find("small")])
        assert "small" in _section(after, 6) and "small" not in _section(after, 5), cell


def test_a_section_number_of_another_file_is_not_the_dependency(repo):
    root, _receipt = repo
    text = _shared()
    row = next(b for b in text.splitlines() if b.startswith("|") and "\u00a75 " in b)
    after = _file(root, text.replace(row, row.replace("| \u00a72 |", "| \u00a72, TODO-07 \u00a74 |")), [_find("small")])
    rows = {r["n"]: r["depends_on"] for r in rs.graph_build.extract_implementation_order(after)}
    assert any(d["target"] == "self" and 4 in d["sections"] for d in rows[5]), rows[5]


def test_the_callers_manifest_says_what_was_reviewed(repo):
    root, receipt = repo
    log = root / "elsewhere.jsonl"
    log.write_text(json.dumps(json.loads(receipt("plan", ROUND)) | {"section": "5"}) + "\n")
    after = _file(root, _shared(), [_find("small")], manifest=log)
    assert "small" in _section(after, 6) and "small" not in _section(after, 5)


def test_an_example_in_a_fence_is_no_provenance_and_no_release_line(repo):
    root, _receipt = repo
    example = "```\n> **Spawned-by:** section 3 (review)\n**Release:** later\n```\n\n"
    text = _shared().replace("**Design:** n/a\n\n- [ ] Old", example + "**Design:** n/a\n\n- [ ] Old")
    five = _section(_file(root, text, [_find("small")]), 5)
    assert "> **Spawned-by:** section 2 (review)\n> **Spawned-by:** section 4 (review)" in five
    lines = ("## 1. A\n\n```\n**Release:** 1\n```\n\n**Release:**  later").splitlines()
    assert rs._release(lines, 0, len(lines)) == "later"


def test_a_raised_level_counts_and_a_batch_names_every_file():
    lines = "- [ ] a\n  - P3, round pass\n  - P1, round pass\n- [ ] b\n  - P3, round pass".splitlines()
    assert rs._blocking_items(lines, 0, len(lines)) == 1
    got = rs._dedupe([_find("a", "P3", loc="x.py:1"), _find("a", "P2", loc="y.py:2, x.py:9"), _find("a", "P3", loc="z.py:3")])
    assert [(f[1], f[4]) for f in got] == [("P2", "y.py:2, x.py:9, z.py:3")]


def test_a_follow_up_in_the_continuation_has_the_same_rules(repo):
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    _file(root, None, [_find("Allocation failure loops", loc="other.c:5")])
    assert "`other.c:5`" in (root / SUCC).read_text()                            # the place is not lost
    _file(root, None, *[[_find(f"more {i}")] for i in range(9)])
    lines = (root / SUCC).read_text().splitlines()
    counts = [rs._open_count(lines, s, e) for _k, s, e in rs._bounds(lines) if rs._parents(lines, s, e)]
    assert counts == [8, 3], counts


def test_a_shared_follow_up_that_was_started_takes_no_more(repo):
    root, _receipt = repo
    after = _file(root, _shared(), [_find("small")])
    row = next(b for b in after.splitlines() if b.startswith("|") and "\u00a75 " in b)
    after = _file(root, after.replace(row, row.replace("[ ]", "[/]")), [_find("late")])
    assert "small" in _section(after, 5) and "late" in _section(after, 6) and "late" not in _section(after, 5)


def test_a_section_opened_for_a_redesign_is_never_shared(repo):
    root, _receipt = repo
    held = _shared().replace("P2, round pass", "redesign, lineage pass")
    after = _file(root, held, [_find("small")])
    assert "small" in _section(after, 6) and "small" not in _section(after, 5)
    after = _file(root, _shared(), [_find("replace it", rs.REDESIGN)])
    assert "replace it" in _section(after, 6) and "replace it" not in _section(after, 5)


def test_the_command_reads_the_callers_manifest(repo):
    root, receipt = repo
    (root / TODO).write_text(_shared())
    rows = [json.loads(receipt("plan", ROUND)) | {"section": "5"}, json.loads(receipt("round", SMALL))]
    (root / "manifest.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
    assert _run(root, "--cap") == 0
    after = (root / TODO).read_text()
    assert "Allocation failure loops" in _section(after, 6) and "Allocation" not in _section(after, 5)


def test_a_repeated_stop_finding_updates_the_continuation(repo):
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    for _ in range(2):                                                   # the second filing adds nothing
        _file(root, None, [_find("Allocation failure loops", "P1", loc="other.c:5")], mode="stop")
        assert (root / SUCC).read_text().count("  - P1, round pass, `other.c:5`") == 1


def test_a_level_only_rises_and_a_file_is_compared_whole():
    def noted(item, found):
        lines = ["- [ ] t", *item]
        added = rs._settle(lines, [(0, len(lines))], [found])[1]
        return added, rs._blocking_items(lines, 0, len(lines))
    assert noted(["  - P3, round pass, `a.py:3`"], _find("t", "P2", loc="a.py:3")) == (True, 1)
    assert noted(["  - P2, round pass, `a.py:3`"], _find("t", "P3", loc="a.py:9")) == (False, 1)
    assert noted([], _find("t", "P3", loc="")) == (False, 1)              # no level counts as blocking, and stays so
    assert noted(["  - P2, round pass, `src/a.py:1`"], _find("t", loc="a.py:1"))[0]
    assert noted(["  - P2, round pass, `b.py:1`", "  - Recommendation: see a.py"], _find("t", loc="a.py:1"))[0]
    assert rs._places("a.py:1, 5, b.py:2-3") == {"a.py": "a.py:1, 5", "b.py": "b.py:2-3"}


def test_a_retry_after_the_lineage_ended_keeps_the_new_place(repo):
    root, _receipt = repo
    text = _shared().replace("section 2 (review)", "section 4 (review)").replace("P2, round pass", "P1, round pass")
    text = text.replace("## 4. Thing 4\n\n", f"## 4. Thing 4\n\n{rs.ENDED} at its allowance\n\n")
    again = [_find("Old finding 0", "P1", loc="b.py:2"), _find("small")]
    after = _file(root, text, again)
    assert "`b.py:2`" in _section(after, 5) and "small" not in after


def test_a_stop_raises_the_item_a_lifted_stop_left_in_the_section(repo):
    root, _receipt = repo
    text = _todo().replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n- [ ] leak\n  - P2, round pass, `a.py:1`\n")
    after = _section(_file(root, text, [_find("leak", "P1", loc="b.py:2")], mode="stop"), 4)
    assert after.count("- [ ] leak") == 1 and "  - P1, round pass, `b.py:2`" in after


def test_a_finding_about_commits_counts_for_the_room():
    lines = ["- [ ] Commit signature detection rereads the index", '- [ ] Commit: "x"', "- [ ] other"]
    assert rs._open_count(lines, 0, len(lines)) == 2


def test_a_follow_up_put_off_takes_nothing_of_a_section_due_now(repo):
    root, receipt = repo
    text = _shared(release="**Release:** later\n\n").replace("section 2 (review)", "section 4 (review)")
    after = _file(root, text, [_find("small")])
    assert "small" in _section(after, 6) and "\n**Release:** 1\n" in _section(after, 6)
    now = text.replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n**Release:** later\n\n")
    assert "small" in _section(_file(root, now, [_find("small")]), 5)
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    succ = (root / SUCC).read_text()
    assert succ.count("**Release:** 1") == 1
    (root / SUCC).write_text(succ.replace("**Release:** 1", "**Release:** later"))
    _file(root, None, [_find("small")])
    lines = (root / SUCC).read_text().splitlines()
    held = next((s, e) for _k, s, e in rs._bounds(lines) if "- [ ] small" in lines[s:e])
    assert rs._release(lines, *held) == "1"


def _where(root, title):
    """The release of every section that holds an open item `title`, in the file and its continuation."""
    out = []
    for path in (root / TODO, root / SUCC):
        if path.exists():
            lines = path.read_text().splitlines()
            out += [rs._release(lines, s, e) for _k, s, e in rs._bounds(lines) if f"- [ ] {title}" in lines[s:e]]
    return out


@pytest.mark.parametrize("mode", ["cap", "gaps", "stop"])
def test_an_item_put_off_does_not_hold_a_finding_that_is_due_now(repo, mode):
    root, receipt = repo
    text = _shared(release="**Release:** later\n\n").replace("section 2 (review)", "section 4 (review)")
    stamped = text.replace("## 4. Thing 4\n\n", f"## 4. Thing 4\n\n{STAMPS}\n")
    _file(root, stamped, [_find("Old finding 0", "P1", loc="b.py:2")], mode=mode)
    assert "1" in _where(root, "Old finding 0")
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    (root / SUCC).write_text((root / SUCC).read_text().replace("**Release:** 1", "**Release:** later"))
    _file(root, None, [_find("Allocation failure loops", "P1", loc="b.py:2")], mode="cap" if mode == "gaps" else mode)
    assert "1" in _where(root, "Allocation failure loops")


def test_a_full_continuation_never_gives_a_finding_to_a_follow_up_put_off(repo):
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    succ = (root / SUCC).read_text().replace("**Release:** 1", "**Release:** later")
    k = next(k for k, s, e in rs._bounds(succ.splitlines()) if "Allocation failure loops" in "\n".join(succ.splitlines()[s:e]))
    (root / SUCC).write_text(succ.replace(f"## {k}. ", "## 99. ").replace(f"| {k} | \u00a7{k} ", "| 99 | \u00a799 "))
    with pytest.raises(rs.FileError):
        _file(root, None, [_find("small")])


@pytest.mark.parametrize("mode", ["cap", "gaps", "stop", "reopen"])
def test_wherever_an_open_item_holds_a_finding_it_gets_what_is_new(repo, mode):
    """The class of rounds 2 to 4: the place that counted a finding as filed was not the place that was updated."""
    root, receipt = repo
    raised, places = _find("held", "P1", loc="b.py:2"), 0
    item = "- [ ] held\n  - P2, round pass, `a.py:1`\n"
    follow = _shared().replace("section 2 (review)", "section 4 (review)").replace("- [ ] Old finding 0\n  - P2, round pass\n", item)
    inside = _todo().replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n" + item)
    for text in (follow, inside):
        _file(root, text, [raised], mode=mode)
        after = (root / TODO).read_text()
        assert after.count("- [ ] held") == 1 or (mode == "cap" and text is inside)     # a parent holds nothing at the cap
        assert "  - P1, round pass, `b.py:2`" in after
        places += 1
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    _file(root, None, [_find("Allocation failure loops", "P1", loc="b.py:2")], mode=mode)
    both = (root / TODO).read_text() + (root / SUCC).read_text()
    assert "  - P1, round pass, `b.py:2`" in both and places == 2


def test_a_title_already_open_records_the_other_file_and_the_higher_level():
    lines = ("## 5. F\n\n- [ ] same title\n  - P2, round pass, `a.py:3`\n- [ ] next\n").splitlines()
    span = [(0, len(lines))]
    assert not rs._settle(lines, span, [("same title", "P2", "round", "", "a.py:90-92", "")])[1]   # only it moved
    assert rs._settle(lines, span, [("same title", "P2", "round", "", "b.py:7", "")])[1]
    span = [(0, len(lines))]
    assert rs._settle(lines, span, [("same title", "P1", "round", "", "a.py:3", "")])[1]
    assert lines[2:6] == ["- [ ] same title", "  - P2, round pass, `a.py:3`", "  - P2, round pass, `b.py:7`",
                          "  - P1, round pass, `a.py:3`"] and lines[6] == "- [ ] next"
    span = [(0, len(lines))]
    assert not rs._settle(lines, span, [("same title", "P1", "round", "", "b.py:9", "")])[1]       # a retry


def test_sections_that_name_each_other_end_the_walk():
    text = _todo().replace("## 3. Thing 3\n\n", "## 3. Thing 3\n\n> **Spawned-by:** section 4 (review)\n\n")
    text = text.replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n> **Spawned-by:** section 3 (review)\n\n")
    assert [k for k, _c in rs.generations(text.splitlines(), 4)] == [3, 4]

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


def test_the_first_successor_row_is_judged_in_the_successor(repo):
    """Astra, overflow round 1: the first successor row was probed in the parent's table, where section 1 is a
    shipped row, and refused; it is checked against the successor's own table."""
    root, receipt = repo
    _full(root, receipt)
    t = (root / TODO).read_text()
    (root / TODO).write_text(t.replace("| 💎 | 1 | \u00a71 Thing 1 | -- | [ ] |", "| 💎 | 1 | \u00a71 Thing 1 | -- | [x] |", 1))
    assert _run(root, "--cap") == 0
    assert "## 1. Review follow-up: Thing 4" in (root / SUCC).read_text()


def test_a_successor_with_its_own_layout_gets_a_row_in_that_layout(repo):
    """Astra, overflow round 2: a declared successor that already exists with a separate section column got the
    parent's cells by position, which its parser read as a row with no status."""
    root, receipt = repo
    _full(root, receipt)
    head = "| \u2b50 | Order | \u00a7 | Deliverable | Depends On | Status |\n| --- | :---: | --- | --- | --- | :---: |\n"
    (root / SUCC).write_text("# TODO-02 -- Review Pipeline\n\n## Implementation Order\n\n" + head + "\n")
    assert _run(root, "--cap") == 0
    sys.path.insert(0, str(SCRIPTS / "todo-graph"))
    import build as graph_build
    rows = graph_build.extract_implementation_order((root / SUCC).read_text())
    assert [(r["n"], str(r.get("status")).strip()) for r in rows] == [(1, "")] or \
        [(r["n"], str(r.get("status")).strip()) for r in rows] == [(1, "[ ]")], rows
    assert "Review follow-up: Thing 4" in str(rows[0].get("deliverable"))


def test_an_interrupted_first_write_leaves_no_successor_and_the_retry_files(repo, monkeypatch):
    """Astra, overflow round 2: the successor is written to a sibling and linked into place, so a failure before
    that leaves nothing a retry would trip on."""
    root, receipt = repo
    _full(root, receipt)

    def boom(*a, **k):
        raise OSError("disk full")
    monkeypatch.setattr(rs.os, "link", boom)
    assert _run(root, "--cap") == 2 and not (root / SUCC).exists()
    assert not list((root / "todo/09-test").glob(".*.tmp"))
    monkeypatch.undo()
    monkeypatch.setattr(rp, "receipt_complete", lambda e: True)
    monkeypatch.setattr(rs, "_sync", lambda root: None)
    assert _run(root, "--cap") == 0 and "## 1. Review follow-up: Thing 4" in (root / SUCC).read_text()


def test_a_full_successor_is_not_filled_past_its_cap(repo):
    root, receipt = repo
    _full(root, receipt)
    (root / SUCC).write_text(_todo(extra_sections=95).replace("# Fixture", "# TODO-02 -- Review Pipeline", 1))
    assert _run(root, "--cap") == 4
    assert "## 100." not in (root / SUCC).read_text()


def test_a_declaration_inside_a_code_fence_is_an_example():
    import todo_fence
    text = "# x\n\n```\n> **Continued in:** TODO-05-example.md (Example)\n## 1. Not a section\n```\n\n" \
           "> **Continued in:** TODO-02-real.md (Real)\n\n## 1. One\n"
    assert todo_fence.successors(text, "todo/a/TODO-01-x.md") == [("todo/a/TODO-02-real.md", "Real", False)]


def test_the_spawn_depth_crosses_into_the_parent_file(repo):
    """Astra, overflow round 2: the review-spawn depth restarted at the file boundary."""
    import importlib.util
    root, _receipt = repo
    spec = importlib.util.spec_from_file_location("section_manifest", SCRIPTS / "overnight/section-manifest.py")
    sm = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sm)
    parent = root / "todo/09-test/TODO-01-fixture.md"
    parent.write_text("## 1. One\n\n## 2. Two\n\n> **Spawned-by:** section 1 (review)\n\n"
                      "## 3. Three\n\n> **Spawned-by:** section 2 (review)\n")
    succ = root / SUCC
    succ.write_text("## 1. Review follow-up: Thing 3\n\n> **Spawned-by:** section 3 (review) of "
                    "[TODO-01-fixture section 3](TODO-01-fixture.md#3-three)\n\n"
                    "## 3. Local three\n\n")
    chains = sm.spawn_chains(succ.read_text().split("\n"), succ)
    assert chains[1][2] == 3                      # 1 here + 2 in the parent, not 1, and not the local section 3


DEP_HEAD = "| ⭐ | Order | \u00a7 | Deliverable | Dep | Status |\n| --- | :---: | --- | --- | --- | :---: |\n"
STEP_HEAD = "| Step | Section | \U0001f48e/⭐ | Dependency | Status |\n| :---: | --- | :---: | --- | :---: |\n"


def test_rows_follow_the_parsers_column_roles_across_real_layouts(repo):
    """Astra, overflow round 3: a `Dep` column fell through to a copy of the parent's own dependency, and a
    successor whose only title column is `Section` got the number alone. Both repository layouts now read back
    as an open row naming the parent section."""
    root, receipt = repo
    _full(root, receipt)
    t = (root / TODO).read_text()
    rows = "".join(f"| \U0001f48e | {i} | \u00a7{i} | Thing {i} | \u00a77 | [ ] |\n" for i in range(1, 5))
    import re as _re
    t = _re.sub(r"\| ⭐ \| Order \| Deliverable \| Depends On \| Status \|\n\| --- \| :---: \| --- \| --- \| :---: \|\n"
                r"(?:\|.*\n)+", lambda m: DEP_HEAD + rows, t, count=1)
    assert DEP_HEAD in t                             # the parent really is in the `Dep` layout
    (root / TODO).write_text(t)
    (root / SUCC).write_text("# TODO-02 -- Review Pipeline\n\n## Implementation Order\n\n" + STEP_HEAD + "\n")
    assert _run(root, "--cap") == 0
    sys.path.insert(0, str(SCRIPTS / "todo-graph"))
    import build as graph_build
    got = graph_build.extract_implementation_order((root / SUCC).read_text())
    assert len(got) == 1 and got[0]["n"] == 1, got
    assert got[0]["depends_on"] == [{"target": "TODO-01", "sections": [4]}], got
    assert "Review follow-up: Thing 4" in got[0]["deliverable"] and str(got[0]["status"]).strip() == "", got


def test_a_fenced_example_is_not_a_filed_follow_up():
    """Astra, overflow round 3: a successor whose only Spawned-by line and design item sit in a code fence is an
    example; it never satisfies the parent's stamp."""
    import review_gates
    line = "> **Spawned-by:** section 4 (review) of [TODO-01-fixture section 4](TODO-01-fixture.md#4-thing-4)"
    cont = f"## 1. Docs\n\n```\n{line}\n- [ ] fix design {'a' * 12}\n```\n"
    assert not review_gates.follow_up_names_design("", 4, "a" * 64, [("TODO-02-x.md", cont)], "TODO-01-fixture.md")
    assert rs._spawned_here(cont.splitlines(), 4, "todo/09-test/TODO-01-fixture.md", "1") == []


def test_a_finding_is_never_filed_inside_a_fenced_example(repo):
    """Astra, overflow round 4: a follow-up ending in a fenced checklist took the new item inside the fence, where
    the stamp gate never reads it, and the retry counted it as filed."""
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    s = (root / SUCC).read_text().rstrip("\n").removesuffix("---").rstrip("\n")
    (root / SUCC).write_text(s + "\n\n```\n- [ ] an example item\n```\n\n---\n")
    (root / "manifest.jsonl").write_text(receipt("round", ROUND.replace("Allocation failure loops", "A new leak")) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / SUCC).read_text()
    assert text.count("- [ ] A new leak") == 1 and text.index("- [ ] A new leak") > text.rindex("```")
    import todo_fence
    seen = [ln for _n, _t, ls in todo_fence.section_blocks(text, unmasked=True) for ln in ls if "A new leak" in ln]
    assert seen == ["- [ ] A new leak"]
    assert _run(root, "--cap") == 0 and (root / SUCC).read_text() == text


def test_a_successor_layout_without_a_depends_column_is_refused(repo):
    root, receipt = repo
    _full(root, receipt)
    (root / SUCC).write_text("# TODO-02 -- Review Pipeline\n\n## Implementation Order\n\n"
                             "| Order | Deliverable | Status |\n| :---: | --- | :---: |\n\n")
    before = (root / SUCC).read_text()
    assert _run(root, "--cap") == 4 and (root / SUCC).read_text() == before


def test_a_display_section_column_shows_the_successors_number(repo):
    """Astra, overflow round 4: an `Order | \u00a7 | ...` successor copied the parent's \u00a74 into its \u00a7 cell."""
    root, receipt = repo
    _full(root, receipt)
    (root / SUCC).write_text("# TODO-02 -- Review Pipeline\n\n## Implementation Order\n\n" + DEP_HEAD + "\n")
    assert _run(root, "--cap") == 0
    row = next(ln for ln in (root / SUCC).read_text().splitlines() if "Review follow-up" in ln and ln.startswith("|"))
    cells = [c.strip() for c in row.strip("|").split("|")]
    assert cells[1] == "1" and cells[2] == "\u00a71" and cells[4] == "TODO-01 \u00a74", cells


def test_a_successor_number_has_one_spelling():
    import todo_fence
    text = "# x\n\n> **Continued in:** TODO-2-one.md (One)\n\n## 1. A\n"
    assert todo_fence.successors(text, "todo/a/TODO-01-x.md") == []


def test_an_items_indented_example_stays_with_it(repo):
    """Astra, overflow round 5: a new finding was inserted between a checkbox and its indented fenced example."""
    lines = ["## 1. One", "", "- [ ] the original item", "  ```", "  example", "  ```", "  - and its instruction",
             "", "---"]
    rs._insert_items(lines, 0, len(lines), ["- [ ] a new finding"])
    assert lines.index("- [ ] a new finding") > lines.index("  - and its instruction")


def test_the_suggested_declaration_is_one_the_parser_accepts(repo, capsys):
    """Astra, overflow round 5: the refusal suggested `TODO-2-...`, which the two-digit parser rejects."""
    import todo_fence
    root, receipt = repo
    _full(root, receipt, declare=False)
    assert _run(root, "--cap") == 4
    err = capsys.readouterr().err
    import re as _re
    line = _re.search(r"`(> \*\*Continued in:\*\* TODO-\d+-<subject>\.md \(<Subject>\))`", err).group(1)
    line = line.replace("<subject>", "next").replace("<Subject>", "Next")
    assert todo_fence.successors(f"# x\n\n{line}\n\n## 1. A\n", TODO)


def test_a_blank_line_does_not_split_an_item_from_its_example(repo):
    """Astra, overflow round 6: a blank line before an item's indented fence ended its block early."""
    lines = ["## 1. One", "", "- [ ] the original item", "", "  ```", "  example", "  ```", "  - and its instruction",
             "", "---"]
    rs._insert_items(lines, 0, len(lines), ["- [ ] a new finding"])
    assert lines.index("- [ ] a new finding") > lines.index("  - and its instruction")


def test_a_mixed_indent_fence_stays_whole(repo):
    """Astra, overflow round 7: a tab-indented line inside an item's fence split the fence. Findings now go at the
    end of the section, so no example is ever split."""
    import todo_fence
    lines = ["## 1. One", "", "- [ ] the original item", "", "  ~~~", "\texample", "  ~~~", "  - and its instruction",
             "", "---"]
    rs._insert_items(lines, 0, len(lines), ["- [ ] a new finding"])
    text = "\n".join(lines)
    assert lines.index("- [ ] a new finding") > lines.index("  - and its instruction")
    mask = todo_fence.scan_text(text).mask
    assert mask[lines.index("\texample")] and not mask[lines.index("- [ ] a new finding")]


def test_an_unclosed_fence_refuses_the_filing(repo):
    """Astra, overflow round 8: a section ending in a fence never closed would hide an appended finding."""
    root, receipt = repo
    (root / TODO).write_text(_todo().replace("## Verification", "```sh\nexample\n\n## Verification", 1))
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    before = (root / TODO).read_text()
    assert _run(root, "--cap") == 2 and (root / TODO).read_text() == before


def test_an_indented_rule_stays_with_its_example(repo):
    """Astra, overflow round 8: only the section's own unindented `---` is its closing rule."""
    lines = ["## 1. One", "", "- [ ] the item", "", "      sample", "      ---", "", "---"]
    rs._insert_items(lines, 0, len(lines), ["- [ ] a new finding"])
    assert lines.index("- [ ] a new finding") > lines.index("      ---") and lines[-1] == "---"
    lines = ["## 1. One", "", "- [ ] the item", "", "---  "]          # a rule with trailing spaces is still the rule
    rs._insert_items(lines, 0, len(lines), ["- [ ] a new finding"])
    assert lines[-1] == "---  " and lines.index("- [ ] a new finding") < len(lines) - 1


def test_a_stop_files_what_it_obliges_from_its_ledger(repo):
    """The spiral detector's threshold: the spiral detector's stop records each open finding with the judge's verdict; --stop
    files the outside ones always, the mechanism ones unless a cleared redesign lifted the stop, nit never."""
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    found = [{"title": "The pane survives a crash", "level": "P2", "kind": "round", "head": "a" * 9,
              "loc": "x.py:1", "rec": "Kill it by id.", "verdict": "mechanism"},
             {"title": "The docs page names the old flag", "level": "P2", "kind": "round", "head": "a" * 9,
              "loc": "docs/x.md:3", "rec": "", "verdict": "outside"},
             {"title": "The label says stop", "level": "P2", "kind": "round", "head": "a" * 9, "loc": "", "rec": "",
              "verdict": "nit"}]
    rp.append_stop_record(root / "manifest.jsonl", {"type": "stop", "todo": TODO, "section": 4, "head": _head(root),
                                                    "trigger": "r#plateau", "classified": True, "nit_acts": True,
                                                    "findings": found})
    assert _run(root, "--stop") == 0
    text = (root / TODO).read_text()
    assert "- [ ] The pane survives a crash" in text and "- [ ] The docs page names the old flag" in text
    assert "The label says stop" not in text and "stopped its review chain" in text
    assert "Cold first touch" not in text                              # the ledger, not the newest round, decides
    assert _run(root, "--stop") == 0 and (root / TODO).read_text() == text


def test_a_redesign_lifts_the_round_loop_but_every_finding_is_still_filed(repo):
    """Second redesign plan of the spiral detector's threshold: a redesign names one class and a plateau can hold
    several, so clearing it discharged an unrelated mechanism finding. It now lifts only the round loop."""
    root, receipt = repo
    (root / TODO).write_text(_todo())
    plan = json.loads(receipt("plan", "HIGHEST: none\n"))
    plan["redesign_of"], plan["highest"] = "r#plateau", "none"
    (root / "manifest.jsonl").write_text(json.dumps(plan) + "\n")
    rp.append_stop_record(root / "manifest.jsonl", {
        "type": "stop", "todo": TODO, "section": 4, "head": _head(root), "trigger": "r#plateau", "classified": True,
        "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"},
                     {"title": "The docs page names the old flag", "verdict": "outside"}]})
    assert _run(root, "--stop") == 0
    text = (root / TODO).read_text()
    own = text[text.index("## 4."):text.index("## 5.")] if "## 5." in text else text[text.index("## 4."):]
    assert "- [ ] The docs page names the old flag" in own and "- [ ] The pane survives a crash" in own
    assert "Spawned-by" not in text                     # a redesign reopened the section: no follow-up is spawned


def test_at_the_stop_a_mixed_first_stop_files_only_its_outside_findings(repo):
    """Round 2 of the spiral detector's threshold: the dispatcher's filing recomputed the stop as stamped and filed
    the mechanism finding a redesign was still free to discharge; at the stop only the outside one is filed."""
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    rp.append_stop_record(root / "manifest.jsonl", {
        "type": "stop", "todo": TODO, "section": 4, "head": _head(root), "trigger": "r#plateau", "classified": True,
        "nit_acts": True, "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"},
                                       {"title": "The docs page names the old flag", "verdict": "outside"}]})
    assert _run(root, "--stop", "--at-stop") == 0
    text = (root / TODO).read_text()
    assert "- [ ] The docs page names the old flag" in text and "The pane survives a crash" not in text
    assert _run(root, "--stop") == 0 and "- [ ] The pane survives a crash" in (root / TODO).read_text()


def test_a_mixed_stop_filed_at_the_stop_then_redesigned_files_each_finding_once(repo):
    """Third redesign plan of the spiral detector's threshold: the outside finding filed at the stop sits in the
    follow-up, and after a cleared redesign --stop files only the mechanism finding, in the section itself; the
    stamp takes each finding in either place."""
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    rp.append_stop_record(root / "manifest.jsonl", {
        "type": "stop", "todo": TODO, "section": 4, "head": _head(root), "trigger": "r#plateau", "classified": True,
        "nit_acts": True, "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"},
                                       {"title": "The docs page names the old flag", "verdict": "outside"}]})
    assert _run(root, "--stop", "--at-stop") == 0
    plan = json.loads(receipt("plan", "HIGHEST: none\n"))
    plan["redesign_of"], plan["highest"] = "r#plateau", "none"
    with open(root / "manifest.jsonl", "a") as fh:
        fh.write(json.dumps(plan) + "\n")
    for _ in range(2):                                                    # a retry files nothing twice
        assert _run(root, "--stop") == 0
    text = (root / TODO).read_text()
    assert text.count("- [ ] The docs page names the old flag") == 1, text
    assert text.count("- [ ] The pane survives a crash") == 1, text


def test_a_retried_stop_filing_never_reopens_a_ticked_finding(repo):
    """Fourth redesign plan of the spiral detector's threshold: the filer's duplicate check saw only open items, so
    a retried --stop appended an open copy beside a finding the writer had already ticked."""
    root, receipt = repo
    (root / TODO).write_text(_todo())
    plan = json.loads(receipt("plan", "HIGHEST: none\n"))
    plan["redesign_of"], plan["highest"] = "r#plateau", "none"
    (root / "manifest.jsonl").write_text(json.dumps(plan) + "\n")
    rp.append_stop_record(root / "manifest.jsonl", {
        "type": "stop", "todo": TODO, "section": 4, "head": _head(root), "trigger": "r#plateau", "classified": True,
        "nit_acts": True, "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"}]})
    assert _run(root, "--stop") == 0
    (root / TODO).write_text((root / TODO).read_text().replace("- [ ] The pane survives a crash",
                                                              "- [x] The pane survives a crash"))
    assert _run(root, "--stop") == 0
    text = (root / TODO).read_text()
    assert "- [ ] The pane survives a crash" not in text and text.count("The pane survives a crash") == 1, text


def test_a_redesign_never_reopens_a_finding_filed_in_the_continuation(repo):
    """Fifth redesign plan of the spiral detector's threshold: in a full file the outside finding of a mixed stop
    goes to the declared successor; after a cleared redesign --stop scanned only the parent and filed a second,
    open copy there, even of a finding ticked in the successor."""
    root, receipt = repo
    _full(root, receipt)
    m = root / "manifest.jsonl"
    rp.append_stop_record(m, {
        "type": "stop", "todo": TODO, "section": 4, "head": _head(root), "trigger": "r#plateau", "classified": True,
        "nit_acts": True, "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"},
                                       {"title": "The docs page names the old flag", "verdict": "outside"}]})
    assert _run(root, "--stop", "--at-stop") == 0
    succ = root / SUCC
    assert "- [ ] The docs page names the old flag" in succ.read_text()
    succ.write_text(succ.read_text().replace("- [ ] The docs page names the old flag",
                                             "- [x] The docs page names the old flag"))
    plan = json.loads(receipt("plan", "HIGHEST: none\n"))
    plan["redesign_of"], plan["highest"] = "r#plateau", "none"
    with open(m, "a") as fh:
        fh.write(json.dumps(plan) + "\n")
    assert _run(root, "--stop") == 0
    parent, after = (root / TODO).read_text(), succ.read_text()
    assert "- [ ] The pane survives a crash" in parent and "The docs page names the old flag" not in parent
    assert _run(root, "--stop") == 0
    assert (root / TODO).read_text() == parent and succ.read_text() == after   # a retry changes neither file


def test_a_new_section_never_reuses_a_moved_number(repo):
    """Astra, receipt-alias review: the numbers a file gave up when its sections moved are reserved (its `Moved
    numbers:` line), so a follow-up is filed above them and never inherits a moved section's receipts."""
    import todo_fence
    root, receipt = repo
    text = _todo().replace("## Implementation Order", "> **Moved numbers:** 5-6, 9 (moved elsewhere)\n\n"
                           "## Implementation Order", 1)
    assert todo_fence.reserved_numbers(text) == {5, 6, 9}
    (root / TODO).write_text(text)
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    assert _run(root, "--cap") == 0
    out = (root / TODO).read_text()
    assert "## 10. Review follow-up: Thing 4" in out and "## 5. Review follow-up: Thing 4" not in out


def test_a_successor_whose_next_number_is_reserved_is_skipped(repo):
    """Astra, reservation review: a successor with 98 sections that gave up 99 has no number left; selection used
    to pick it anyway and the filing failed on every retry. Selection and allocation share one next-number rule."""
    root, receipt = repo
    _full(root, receipt)
    t = (root / TODO).read_text().replace(
        DECLARE, DECLARE + "> **Continued in:** TODO-03-second.md (Second), created when the first is full\n\n", 1)
    (root / TODO).write_text(t)
    first = _todo(extra_sections=94).replace("# Fixture", "# TODO-02 -- Review Pipeline", 1).replace(
        "## Implementation Order", "> **Moved numbers:** 99 (moved elsewhere)\n\n## Implementation Order", 1)
    (root / SUCC).write_text(first)
    assert _run(root, "--cap") == 0
    assert (root / "todo/09-test/TODO-03-second.md").exists()
    assert "## 1. Review follow-up: Thing 4" in (root / "todo/09-test/TODO-03-second.md").read_text()
    assert (root / SUCC).read_text() == first


# ------------------------------------------------------------------ follow-up lineages (the follow-up lineage rule, Q115)

def _lineage_todo(counts, extra=""):
    """A file whose section 1 is the root and sections 2.. are its follow-up generations, each spawned by the one
    before with `counts[i]` P2 items (an item with no level sub-bullet counts as blocking, a P3 does not)."""
    head = "| ⭐ | Order | Deliverable | Depends On | Status |\n| --- | :---: | --- | --- | :---: |\n"
    n = len(counts) + 1
    rows = "".join(f"| 💎 | {i} | \u00a7{i} Thing {i} | -- | [ ] |\n" for i in range(1, n + 1))
    body = "## 1. Thing 1\n\n- [x] done\n\n---\n\n"
    for g, c in enumerate(counts, start=2):
        items = "".join(f"- [ ] gen {g} finding {k}\n  - P2, round pass at `abc`\n" for k in range(c))
        items += "- [ ] gen %d nit\n  - P3, round pass at `abc`\n" % g
        body += f"## {g}. Thing {g}\n\n> **Spawned-by:** section {g - 1} (review)\n\n{items}{extra}\n---\n\n"
    return f"# Fixture\n\n## Implementation Order\n\n{head}{rows}\n{body}## Verification\n\n- [ ] run it\n"


def _f(title, level="P2"):
    return (title, level, "round", "abc", "", "")


def test_the_lineage_walk_counts_each_generations_blocking_items():
    lines = _lineage_todo([10, 9, 3]).splitlines()
    assert rs.generations(lines, 4) == [(2, 10), (3, 9), (4, 3)]
    assert rs.generations(lines, 1) == []                     # the root is no generation
    hand = _lineage_todo([2], extra="- [ ] the performance pass is owed\n").splitlines()
    assert rs.generations(hand, 2) == [(2, 3)]                # an item with no level counts as blocking


def test_a_lineage_that_stops_shrinking_ends_and_keeps_only_p1():
    # 10 > 9 > 8: two generations in a row that did not shrink by 20%, the allowance, so it still files.
    lines = _lineage_todo([10, 9]).splitlines()
    kept, note = rs.lineage_verdict(lines, 3, [_f(f"n{i}") for i in range(8)])
    assert note is None and len(kept) == 8
    kept, note = rs.lineage_verdict(_lineage_todo([10, 9, 9]).splitlines(), 4, [_f(f"n{i}") for i in range(8)])
    assert note and kept == []                                # a third in a row: the lineage ends
    lines = _lineage_todo([10, 9, 9, 8]).splitlines()
    kept, note = rs.lineage_verdict(lines, 5, [_f("a"), _f("b", "P1"), _f("c")])
    assert note is None                                       # 8 > 3: the generation shrank
    kept, note = rs.lineage_verdict(lines, 5, [_f(f"n{i}") for i in range(7)] + [_f("keep", "P1")])
    assert note and note.startswith(rs.ENDED) and kept == [_f("keep", "P1")]
    kept, deep_note = rs.lineage_verdict(lines, 5, [_f(f"n{i}") for i in range(8)], deep=True)
    assert deep_note is None and len(kept) == 8               # DEEP_PATHS: four final generations


def test_a_capped_follow_up_whose_lineage_ended_files_no_new_section(repo):
    root, receipt = repo
    (root / TODO).write_text(_lineage_todo([10, 9, 9]))       # section 4 is the third non-shrinking generation
    many = "Findings:\n" + "".join(f"- [high] P2: Finding number {i} (src/a.c:{i + 1})\n" for i in range(8)) + "HIGHEST: P2\n"
    (root / "manifest.jsonl").write_text(receipt("round", many) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "## 5." not in text and "Finding number" not in text
    assert text.count(rs.ENDED) == 1 and "10 > 9 > 9 > 8" in text
    assert _run(root, "--cap") == 0 and (root / TODO).read_text() == text    # recorded once


def test_an_ended_lineage_still_files_a_p1(repo):
    root, receipt = repo
    (root / TODO).write_text(_lineage_todo([10, 9, 9]))
    mixed = ("Findings:\n- [critical] P1: The P1 that must file (src/a.c:1)\n"
             + "".join(f"- [high] P2: Finding number {i} (src/a.c:{i + 2})\n" for i in range(8)) + "HIGHEST: P1\n")
    (root / "manifest.jsonl").write_text(receipt("round", mixed) + "\n")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "## 5. Review follow-up: Thing 4" in text and "- [ ] The P1 that must file" in text
    assert "Finding number" not in text and rs.ENDED in text


def test_joining_an_open_follow_up_is_not_a_new_generation(repo):
    root, receipt = repo
    text = _lineage_todo([10, 9, 9, 1])                        # section 5 is section 4's open follow-up
    (root / TODO).write_text(text)
    many = "Findings:\n" + "".join(f"- [high] P2: Finding number {i} (src/a.c:{i + 1})\n" for i in range(8)) + "HIGHEST: P2\n"
    (root / "manifest.jsonl").write_text(receipt("round", many) + "\n")
    assert _run(root, "--cap") == 0
    assert "- [ ] Finding number 7" in (root / TODO).read_text() and rs.ENDED not in (root / TODO).read_text()


def test_an_all_nit_cap_files_nothing_only_once_the_smart_exit_acts(repo, monkeypatch):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", COMPLETION.replace("P3:", "P2:")) + "\n")
    nit = lambda found, *a, **k: [dict(f, verdict="nit", reason="taste") for f in found]   # noqa: E731
    monkeypatch.setattr(rs.review_gates, "classify", nit)
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: False)
    assert _run(root, "--cap") == 0 and "The unload path has no test" in (root / TODO).read_text()
    (root / TODO).write_text(_todo())
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: use == "smart-exit")
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "## 5." not in text and rs.SORTED in text
    digest = rs.exit_digest(str(root), TODO, "4", rs.cap_findings(root / "manifest.jsonl", TODO, "4"))
    assert f"(digest {digest})" in text


def test_a_p1_rated_nit_is_never_dropped_at_the_cap(repo, monkeypatch):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    (root / "manifest.jsonl").write_text(receipt("round", ROUND) + "\n")
    monkeypatch.setattr(rs.review_gates, "classify",
                        lambda found, *a, **k: [dict(f, verdict="nit", reason="x") for f in found])
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: True)
    assert _run(root, "--cap") == 0
    text = (root / TODO).read_text()
    assert "- [ ] Cold first touch publishes a subtree" in text and rs.SORTED not in text


def test_most_findings_in_a_follow_ups_own_fix_lines_call_a_redesign(repo, monkeypatch):
    root, receipt = repo
    (root / TODO).write_text(_lineage_todo([3]))
    monkeypatch.setattr(rs, "in_fix_lines", lambda *a: {0, 1})
    monkeypatch.setattr(rs.review_gates, "classify",
                        lambda found, *a, **k: [dict(f, verdict="mechanism", reason="x") for f in found])
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: use == "smart-exit")
    found = [_f("one"), _f("two"), _f("three")]
    out, note = rs.cap_sort(str(root), root / "m.jsonl", TODO, "2", found, parent=1)
    assert note is None and out[0][1] == rs.REDESIGN and out[0][0].startswith("Redesign of:") and out[1:] == found
    out, _ = rs.cap_sort(str(root), root / "m.jsonl", TODO, "2", found, parent=None)
    assert out == found                                        # a root section is no follow-up: nothing to redesign
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: False)
    out, _ = rs.cap_sort(str(root), root / "m.jsonl", TODO, "2", found, parent=1)
    assert out == found                                        # report-only until the smart exit acts
    lines = _lineage_todo([3]).splitlines()
    redesign = ("Redesign of: x", rs.REDESIGN, "cap", "", "", "")
    assert rs.lineage_verdict(lines, 2, [redesign] + found)[0][0] == redesign
    ended = _lineage_todo([10, 9, 9]).splitlines()
    assert rs.lineage_verdict(ended, 4, [redesign] + [_f(f"n{i}") for i in range(8)])[0] == []


def test_a_review_follow_up_names_its_parent_for_the_recheck_note(repo):
    root, _receipt = repo
    (root / TODO).write_text(_lineage_todo([3]))
    sys.path.insert(0, str(SCRIPTS))
    import review_scope
    assert rs.section_parent(str(root), TODO, "2") == 1 and rs.section_parent(str(root), TODO, "1") is None
    assert "follow-up of section 1" in review_scope.follow_up_paragraph(TODO, "2", root=str(root))
    assert review_scope.follow_up_paragraph(TODO, "1", root=str(root)) == ""


def test_the_dispatcher_counts_settled_code_by_the_narrowing_verdict_and_notes_follow_ups():
    """The scope paragraph and the counted level take COUNT_DEEP (DEEP_PATHS, or a judged full scope), never the
    raw tier, and every pass of a review follow-up carries its recheck note."""
    text = (SCRIPTS / "codex-dispatch.sh").read_text()
    assert '$([ "$SECTION_DEEP" = "1" ] && echo --deep)' not in text
    assert text.count('$([ "$COUNT_DEEP" = "1" ] && echo --deep)') == 2
    assert 'review_gates.py" narrow' in text and '[ "$NARROW" = "narrow" ] || COUNT_DEEP=1' in text
    assert '--follow-up "$TODO_PATH" "$SECTION"' in text
    # The judge is asked only once the locked admission (lane, tier, cap) has passed, and only for a scoped pass,
    # whose paragraph waits as a mark in the prompt until then.
    admitted = text.index("the section's pass spend could not be read from the reviews manifest (reason above)\"; exit 2")
    assert text.index('review_gates.py" narrow') > admitted
    # and after the candidate is pinned and the smart gates have spoken: a stale or refused pass never waits on it
    assert text.index('review_gates.py" narrow') > text.index("the candidate changed while the $KIND pass was prepared")
    assert text.index('review_gates.py" narrow') > text.index('GATE_FIELDS="$(python3 "$GATES" check')
    assert text.index('review_gates.py" narrow') < text.index('LAUNCH_TS="$(date +%s)"')
    recheck = text.index("the candidate changed while the scope of this $KIND pass was judged")
    assert text.index('review_gates.py" narrow') < recheck < text.index('LAUNCH_TS="$(date +%s)"')
    compare = text.index('[ "$(candidate_id 2>/dev/null)" != "$LAUNCH_ID" ]; then', text.index('review_gates.py" narrow'))
    assert compare < recheck
    assert text.index('PROMPT="${PROMPT/"$SCOPE_MARK"/"$SCOPE_PARA"}"') > admitted
    assert text.count("$SCOPE_MARK") == 3



# ------------------------------------------------------------------ round pass of the lineage rule, 2026-12-06

def test_a_performance_finding_followed_only_by_rounds_stays_open(repo):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    perf = "Findings:\n- [high] P1: The log is copied on every call (src/a.c:3)\nHIGHEST: P1\n"
    rows = [receipt("performance", perf, head="a" * 40), receipt("round", "HIGHEST: none\n", head="b" * 40)]
    (root / "manifest.jsonl").write_text("\n".join(rows) + "\n")
    assert [f[0] for f in rs.cap_findings(root / "manifest.jsonl", TODO, "4")] == ["The log is copied on every call"]
    plan = "Findings:\n- [high] P2: The plan misses a case (todo/x.md:1)\nHIGHEST: P2\n"
    (root / "manifest.jsonl").write_text(receipt("plan", plan) + "\n")
    assert rs.cap_findings(root / "manifest.jsonl", TODO, "4") == []    # plan findings file through --gaps


def test_a_finding_raised_to_p1_is_kept_as_a_p1():
    p2 = ("Same finding", "P2", "round", "a", "", "")
    p1 = ("Same finding", "P1", "round", "b", "", "")
    assert rs._dedupe([p2, p1]) == [p1] and rs._dedupe([p1, p2]) == [p1]


def test_an_unanswered_cap_sort_files_every_finding_with_no_redesign(repo, monkeypatch):
    root, _receipt = repo
    monkeypatch.setattr(rs, "in_fix_lines", lambda *a: {0, 1, 2})
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: True)
    found = [_f("one"), _f("two"), _f("three")]
    assert rs.cap_sort(str(root), root / "m.jsonl", TODO, "2", found, parent=1) == (found, None)
    assert rs.CAP_SORT_SECS < 150                             # the dispatcher gives the whole filer 150 s


def test_a_finding_is_blamed_at_the_candidate_its_pass_read(repo, monkeypatch):
    root, receipt = repo
    rows = [json.loads(receipt("round", "HIGHEST: none\n", head=h * 40)) for h in "abc"]
    for r in rows:
        r["worktree_sha256"] = rp.CLEAN_WORKTREE
    (root / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n")
    seen = []
    monkeypatch.setattr(rs.review_gates, "last_fix_lines_many",
                        lambda root, a, b, path, ranges: seen.append(b) or {n for x, y in ranges for n in range(x, y + 1)})
    hits = rs.in_fix_lines(str(root), root / "manifest.jsonl", TODO, "4",
                           [("x", "P2", "round", "bbbbbbbbb", "src/a.c:3", ""),
                            ("y", "P2", "round", "aaaaaaaaa", "src/a.c:4", "")])
    assert hits == {0} and seen == ["b" * 40]                 # the base itself wrote no fix line


def test_a_terminal_follow_up_takes_no_dropped_finding_on_a_retry(repo):
    root, receipt = repo
    text = _lineage_todo([10, 9, 9]).replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n" + rs.ENDED + " x\n\n", 1)
    text = text.replace("## Verification", "## 5. Thing 5\n\n> **Spawned-by:** section 4 (review)\n\n"
                        "- [ ] The P1 that must file\n  - P1, round pass at `abc`\n\n---\n\n## Verification", 1)
    text = text.replace("| 💎 | 4 |", "| 💎 | 5 | \u00a75 Thing 5 | -- | [ ] |\n| 💎 | 4 |", 1)
    (root / TODO).write_text(text)
    mixed = ("Findings:\n- [critical] P1: Another P1 (src/a.c:1)\n- [high] P2: A dropped P2 (src/a.c:2)\n"
             "HIGHEST: P1\n")
    (root / "manifest.jsonl").write_text(receipt("round", mixed) + "\n")
    assert _run(root, "--cap") == 0
    out = (root / TODO).read_text()
    assert "- [ ] Another P1" in out and "A dropped P2" not in out


def test_the_lineage_walk_follows_a_follow_up_into_its_parents_file(repo):
    root, _receipt = repo
    parent = _lineage_todo([10, 9])
    (root / TODO).write_text(parent)
    child = ("# Next\n\n## 1. Three\n\n> **Spawned-by:** section 3 (review) of "
             "[TODO-01-fixture section 3](TODO-01-fixture.md#3-thing-3)\n\n"
             + "".join(f"- [ ] f{k}\n  - P2, round pass at `a`\n" for k in range(9)) + "\n")
    lines = child.splitlines()
    assert rs.generations(lines, 1) == [(1, 9)]               # no loader: the walk stops at the file edge
    load = rs.sibling_loader(str(root), "todo/09-test/TODO-02-next.md")
    assert rs.generations(lines, 1, load) == [(2, 10), (3, 9), (1, 9)]
    assert rs.lineage_verdict(lines, 1, [_f(f"n{i}") for i in range(9)], load=load)[1] is not None


def test_a_recorded_end_binds_a_later_smaller_filing_with_no_child(repo):
    root, receipt = repo
    text = _lineage_todo([10, 9, 9]).replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n" + rs.ENDED + " x\n\n", 1)
    (root / TODO).write_text(text)
    few = "Findings:\n- [high] P2: A small P2 (src/a.c:1)\nHIGHEST: P2\n"     # 1 < 0.8 * 9: it would shrink
    (root / "manifest.jsonl").write_text(receipt("round", few) + "\n")
    assert _run(root, "--cap") == 0
    assert "A small P2" not in (root / TODO).read_text() and "## 5." not in (root / TODO).read_text()


def test_a_finding_rechecked_on_another_candidate_at_the_same_head_is_answered(repo):
    root, receipt = repo
    perf = "Findings:\n- [high] P2: The log is copied on every call (src/a.c:3)\nHIGHEST: P2\n"
    first = json.loads(receipt("performance", perf, head="a" * 40))
    first["worktree_sha256"] = "1" * 64
    again = json.loads(receipt("performance", "HIGHEST: none\n", head="a" * 40))
    again["worktree_sha256"] = "2" * 64
    (root / "manifest.jsonl").write_text(json.dumps(first) + "\n" + json.dumps(again) + "\n")
    assert rs.cap_findings(root / "manifest.jsonl", TODO, "4") == []
    again["worktree_sha256"] = "1" * 64                       # the very same candidate answers nothing
    (root / "manifest.jsonl").write_text(json.dumps(first) + "\n" + json.dumps(again) + "\n")
    assert len(rs.cap_findings(root / "manifest.jsonl", TODO, "4")) == 1


def test_a_finding_from_a_dirty_candidate_is_left_unattributed(repo, monkeypatch):
    root, receipt = repo
    rows = [json.loads(receipt("round", "HIGHEST: none\n", head=h * 40)) for h in "abc"]
    for r in rows:
        r["worktree_sha256"] = rp.CLEAN_WORKTREE
    rows[1]["worktree_sha256"] = "9" * 64
    (root / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n")
    monkeypatch.setattr(rs.review_gates, "last_fix_lines_many",
                        lambda root, a, b, path, ranges: {n for x, y in ranges for n in range(x, y + 1)})
    hits = rs.in_fix_lines(str(root), root / "manifest.jsonl", TODO, "4",
                           [("x", "P2", "round", "bbbbbbbbb", "src/a.c:3", ""),
                            ("y", "P2", "round", "ccccccccc", "src/a.c:4", "")])
    assert hits == {1}



def test_a_clean_pass_is_attributed_beside_a_dirty_pass_at_the_same_head(repo, monkeypatch):
    """Completion pass of the lineage rule: cleanliness belongs to the finding's own pass, not to its commit."""
    root, receipt = repo
    rows = [json.loads(receipt("round", "HIGHEST: none\n", head=h * 40)) for h in "abb"]
    for r in rows:
        r["worktree_sha256"] = rp.CLEAN_WORKTREE
    rows[2]["worktree_sha256"] = "9" * 64                               # a dirty pass at the same commit b
    (root / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n")
    monkeypatch.setattr(rs.review_gates, "last_fix_lines_many",
                        lambda root, a, b, path, ranges: {n for x, y in ranges for n in range(x, y + 1)})
    hits = rs.in_fix_lines(str(root), root / "manifest.jsonl", TODO, "4",
                           [("x", "P2", "round", "bbbbbbbbb", "src/a.c:3", "", True),
                            ("y", "P2", "round", "bbbbbbbbb", "src/a.c:4", "", False)])
    assert hits == {0}


def test_a_filing_into_an_open_child_in_a_continuation_is_no_new_generation(repo, monkeypatch):
    """Completion pass of the lineage rule: a cap that joins an open follow-up in the declared successor adds no
    generation, so a lineage at its allowance still files the new P2 there instead of recording its end."""
    root, receipt = repo
    _full(root, receipt)
    assert _run(root, "--cap") == 0
    assert rs._continued_follow_up(root / TODO, TODO, (root / TODO).read_text(), 4, "1")
    monkeypatch.setattr(rs, "lineage_verdict", lambda *a, **k: ([], rs.ENDED + " at its allowance"))
    (root / "manifest.jsonl").write_text(receipt("round", ROUND.replace("Allocation failure loops", "A new leak")) + "\n")
    assert _run(root, "--cap") == 0
    assert "- [ ] A new leak" in (root / SUCC).read_text() and rs.ENDED not in (root / TODO).read_text()


def test_a_joined_child_that_closed_before_the_lock_decides_the_lineage_again(repo, monkeypatch):
    """Reconciliation pass of the lineage rule: the continuation was read as holding an open follow-up, which was
    closed before the successor's lock; the filer decides again (the lineage verdict runs) rather than creating
    a new follow-up as a joined one."""
    root, receipt = repo
    _full(root, receipt)
    real_follow, real_overflow, locked = rs._continued_follow_up, rs._overflow, []

    def stale(*a):                                   # the open child is seen until the successor's lock is taken
        return True if not locked else real_follow(*a)

    def overflow(*a, **k):
        locked.append(1)
        return real_overflow(*a, **k)
    monkeypatch.setattr(rs, "_continued_follow_up", stale)
    monkeypatch.setattr(rs, "_overflow", overflow)
    monkeypatch.setattr(rs, "lineage_verdict", lambda *a, **k: ([], rs.ENDED + " at its allowance"))
    msg = rs.file_findings(str(root), TODO, "4", [_f("A new leak")], "cap")
    assert locked and "ended" in msg and rs.ENDED in (root / TODO).read_text() and not (root / SUCC).exists()


def test_a_joined_child_gone_from_a_full_successor_decides_the_lineage_again(repo, monkeypatch):
    """Reconciliation pass of the lineage rule: the sole successor is full and the joined child closed before the
    capacity search; the filer decides again and records the end instead of asking for another successor."""
    root, receipt = repo
    _full(root, receipt)
    monkeypatch.setattr(rs, "_next_in", lambda text: rs.HARD_CAP + 1)    # the successor has no room
    (root / SUCC).write_text("# full\n")
    real_follow, seen = rs._continued_follow_up, []

    def stale(*a):
        seen.append(1)
        return len(seen) == 1 or real_follow(*a)
    monkeypatch.setattr(rs, "_continued_follow_up", stale)
    monkeypatch.setattr(rs, "lineage_verdict", lambda *a, **k: ([], rs.ENDED + " at its allowance"))
    msg = rs.file_findings(str(root), TODO, "4", [_f("A new leak")], "cap")
    assert "ended" in msg and rs.ENDED in (root / TODO).read_text()


def test_a_gap_into_its_own_open_section_reads_no_continuation(repo):
    """Reconciliation pass of the lineage rule: gaps of an unstamped section go into it; an unreadable declared
    successor does not stop them."""
    root, receipt = repo
    _full(root, receipt)
    (root / SUCC).write_bytes(b"\xff\xfe not utf-8\n")
    log = root / "gap.out"
    log.write_text("[codex] noise\n" + rp.REVIEW_HEADER + "\n\nFindings:\n- [high] P2: A local gap (src/a.c:1)\n"
                   "HIGHEST: P2\n")
    assert _run(root, "--gaps", "completion", "--transcript", str(log), "--head", "a" * 40) == 0
    assert "- [ ] A local gap" in (root / TODO).read_text()


def test_gaps_of_a_stamped_section_end_a_lineage_that_stopped_shrinking(repo):
    """Completion pass of the lineage rule: gaps of a stamped section create a follow-up, a generation like any
    other, so a lineage of 10, 9, 9 records its end and files only the P1 (no end was recorded before)."""
    root, _receipt = repo
    text = _lineage_todo([10, 9, 9])
    text = text.replace("| 💎 | 4 | \u00a74 Thing 4 | -- | [ ] |", "| 💎 | 4 | \u00a74 Thing 4 | -- | [x] |")
    text = text.replace("- [ ] gen 4 nit\n  - P3, round pass at `abc`\n",
                        "- [x] gen 4 nit\n  - P3, round pass at `abc`\n\n> **Verified:** 2026-12-06 | x\n"
                        "> **Quality reviewed:** 2026-12-06 | Codex\n")
    text = text.replace("- [ ] gen 4 finding", "- [x] gen 4 finding")
    (root / TODO).write_text(text)
    log = root / "gap.out"
    p2 = "".join(f"- [high] P2: A gap P2 number {k} (src/a.c:{k + 10})\n" for k in range(7))
    log.write_text("[codex] noise\n" + rp.REVIEW_HEADER + "\n\nFindings:\n- [critical] P1: A gap P1 (src/a.c:2)\n"
                   + p2 + "HIGHEST: P1\n")                             # 8 blocking after 10, 9, 9: no shrink
    assert _run(root, "--gaps", "completion", "--transcript", str(log), "--head", "a" * 40) == 0
    out = (root / TODO).read_text()
    assert "A gap P1" in out and "A gap P2 number" not in out and rs.ENDED in out


def test_a_dispatcher_clean_receipt_is_a_clean_candidate():
    clean = {"head": "a" * 40, "index_tree": "staged-" + "f" * 64, "worktree_sha256": rp.CLEAN_WORKTREE}
    assert rs._clean_candidate(".", clean)
    assert not rs._clean_candidate(".", dict(clean, worktree_sha256="1" * 64))


def test_gaps_of_a_stamped_section_whose_lineage_ended_file_only_a_p1(repo):
    root, _receipt = repo
    text = _lineage_todo([10, 9, 9]).replace("## 4. Thing 4\n\n", "## 4. Thing 4\n\n" + rs.ENDED + " x\n\n", 1)
    text = text.replace("| 💎 | 4 | \u00a74 Thing 4 | -- | [ ] |", "| 💎 | 4 | \u00a74 Thing 4 | -- | [x] |")
    text = text.replace("- [ ] gen 4 nit\n  - P3, round pass at `abc`\n",
                        "- [x] gen 4 nit\n  - P3, round pass at `abc`\n\n> **Verified:** 2026-12-06 | x\n"
                        "> **Quality reviewed:** 2026-12-06 | Codex\n")
    text = text.replace("- [ ] gen 4 finding", "- [x] gen 4 finding")
    (root / TODO).write_text(text)
    log = root / "gap.out"
    log.write_text("[codex] noise\n" + rp.REVIEW_HEADER + "\n\nFindings:\n- [high] P2: A gap P2 (src/a.c:1)\n"
                   "- [critical] P1: A gap P1 (src/a.c:2)\nHIGHEST: P1\n")
    assert _run(root, "--gaps", "completion", "--transcript", str(log), "--head", "a" * 40) == 0
    out = (root / TODO).read_text()
    assert "A gap P1" in out and "A gap P2" not in out



def test_attribution_blames_each_candidate_path_once_and_stops_when_out_of_time(repo, monkeypatch):
    root, receipt = repo
    rows = [json.loads(receipt("round", "HIGHEST: none\n", head=h * 40)) for h in "ab"]
    for r in rows:
        r["worktree_sha256"] = rp.CLEAN_WORKTREE
    (root / "manifest.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n")
    calls = []

    def many(root_, prev, head, path, ranges):
        calls.append((head, path, sorted(ranges)))
        return {4}
    monkeypatch.setattr(rs.review_gates, "last_fix_lines_many", many)
    found = [("x", "P2", "round", "bbbbbbbbb", "src/a.c:3", ""), ("y", "P2", "round", "bbbbbbbbb", "src/a.c:4-5", "")]
    assert rs.in_fix_lines(str(root), root / "manifest.jsonl", TODO, "4", found) == {1}
    assert calls == [("b" * 40, "src/a.c", [(3, 3), (4, 5)])]

    def spent(root_, prev, head, path, ranges):     # the first blame answers, the second runs out of time
        if path == "src/b.c":
            raise rs.review_gates.Indeterminate("the gate budget is spent")
        return {3}
    monkeypatch.setattr(rs.review_gates, "last_fix_lines_many", spent)
    both = found + [("z", "P2", "round", "bbbbbbbbb", "src/b.c:9", "")]
    assert rs.in_fix_lines(str(root), root / "manifest.jsonl", TODO, "4", both) == set()


def test_the_cap_sort_runs_under_one_deadline_and_restores_it(monkeypatch):
    seen = []
    monkeypatch.setattr(rs.review_gates, "exit_context", lambda *a: "")
    monkeypatch.setattr(rs.review_gates, "classify", lambda d, r, a, deadline, context, log_as=None: seen.append(
        (deadline, rs.review_gates._GATE_DEADLINE)) or None)
    rs.review_gates._GATE_DEADLINE = None
    f = [("x", "P2", "round", "abc", "", "")]
    assert rs.cap_sort(".", "m", TODO, "4", f) == (f, None)
    assert seen and seen[0][0] == seen[0][1] is not None and rs.review_gates._GATE_DEADLINE is None


def test_a_cap_retry_over_a_filed_set_asks_the_judge_nothing(repo, monkeypatch):
    root, receipt = repo
    (root / TODO).write_text(_todo())
    perf = "Findings:\n- [high] P2: The log is copied on every call (src/a.c:3)\nHIGHEST: P2\n"
    (root / "manifest.jsonl").write_text(receipt("performance", perf) + "\n")
    assert _run(root, "--cap") == 0
    asked = []
    monkeypatch.setattr(rs, "cap_sort", lambda *a, **k: asked.append(1) or (a[4], None))
    assert _run(root, "--cap") == 0
    assert asked == []


def test_the_lineage_walk_scans_each_file_once(monkeypatch):
    lines = _lineage_todo([10, 9, 9, 9]).splitlines()
    scans = []
    for name in ("scan_text", "fence_scan"):                 # every entry point to the fence scanner
        real = getattr(rs.todo_fence, name)
        monkeypatch.setattr(rs.todo_fence, name, lambda t, real=real: scans.append(1) or real(t))
    assert len(rs.generations(lines, 5)) == 4
    assert len(scans) == 1



def test_a_cap_retry_after_an_acting_smart_exit_asks_the_judge_nothing(repo, monkeypatch):
    root, receipt = repo
    perf = "Findings:\n- [high] P2: The log is copied on every call (src/a.c:3)\nHIGHEST: P2\n"
    (root / "manifest.jsonl").write_text(receipt("performance", perf) + "\n")
    found = rs.cap_findings(root / "manifest.jsonl", TODO, "4")
    (root / TODO).write_text(_todo())
    note = (f"{rs.SORTED} the judge rated all 1 findings nit-picking (digest "
            f"{rs.exit_digest(str(root), TODO, '4', found)}), so none is filed.")
    text = (root / TODO).read_text()
    i = text.index("## 4.")
    j = text.index("\n", i)
    (root / TODO).write_text(text[:j + 1] + "\n" + note + "\n" + text[j + 1:])
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: use == "smart-exit")
    monkeypatch.setattr(rs, "cap_sort", lambda *a, **k: (_ for _ in ()).throw(AssertionError("judged again")))
    before = (root / TODO).read_text()
    assert _run(root, "--cap") == 0
    assert (root / TODO).read_text() == before
    monkeypatch.setattr(rs.mechanics, "may_act", lambda use, root=None: False)     # report-only: judged as before
    with pytest.raises(AssertionError):
        _run(root, "--cap")



def test_the_recorded_exit_binds_evidence_and_decisions_not_titles_alone(repo):
    root, _receipt = repo
    (root / TODO).write_text(_todo())
    f = [("The log is copied", "P2", "performance", "abc", "src/a.c:3", "on every call")]
    base = rs.exit_digest(str(root), TODO, "4", f)
    text = (root / TODO).read_text()
    i = text.index("\n", text.index("## 4."))
    noted = text[:i + 1] + "\n" + rs.SORTED + " the judge rated all 1 findings nit-picking (digest x).\n" + text[i + 1:]
    (root / TODO).write_text(noted)
    assert rs.exit_digest(str(root), TODO, "4", f) == base               # the verdict line itself is left out
    stamped = noted.replace(rs.SORTED, "  > **Verified:** 2026-12-06 | x\n>> **Quality reviewed:** 2026-12-06 | Codex\n"
                            + "x" * 7000 + "\n\n---\n" + rs.SORTED, 1)
    (root / TODO).write_text(stamped)
    assert rs.exit_digest(str(root), TODO, "4", f) == base   # stamps in any form, a long section: the text is no input
    (root / TODO).write_text(noted)
    assert rs.exit_digest(str(root), TODO, "4", [f[0][:4] + ("src/a.c:9", "on every call")]) != base
    assert rs.exit_digest(str(root), TODO, "4", [f[0][:1] + ("P3",) + f[0][2:]]) != base
    (root / "todo/answers.md").write_text("# Answers\n\n## Q1 (09-test/TODO-01 \u00a74): threat model\n\nIn scope now.\n")
    assert rs.exit_digest(str(root), TODO, "4", f) != base               # a new decision asks the judge again
    decided = rs.exit_digest(str(root), TODO, "4", f)
    with open(root / "todo/answers.md", "a") as fh:                      # another section's answer after it
        fh.write("\n## Q2 (09-test/TODO-01 \u00a71): other\n\nUnrelated.\n")
    assert rs.exit_digest(str(root), TODO, "4", f) == decided
    text = (root / "todo/answers.md").read_text().replace("In scope now.", "Out of scope now.")
    (root / "todo/answers.md").write_text(text)
    assert rs.exit_digest(str(root), TODO, "4", f) != decided


def test_a_follow_up_is_named_after_the_work_it_continues():
    """The plan shows a follow-up by what it fixes, never by a bare section number (operator, 2026-12-08)."""
    assert rs.follow_up_title("The scripted integrator lands live batches") == \
        "Review follow-up: The scripted integrator lands live batches"
    assert rs.follow_up_title("Review follow-up: Lane bus") == "Review follow-up 2: Lane bus"
    assert rs.follow_up_title("Review follow-up 2: Lane bus") == "Review follow-up 3: Lane bus"
    assert not re.search(r"Section \d+'s", rs.follow_up_title("Thing 4"))
