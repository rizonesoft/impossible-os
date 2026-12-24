#!/usr/bin/env python3
"""Tests for scripts/todo-plan.py against a small fixture corpus.

The fixture is a real todo/ tree in a temporary directory: the tool builds its
own graph from it with the repository's builder and classifier, so these tests
cover the whole path a real sync takes.
"""
import importlib.util
import hashlib
import json
import os
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
SCRIPT = HERE.parent / "todo-plan.py"
PLAN = "todo/implementation-plan.md"
S = "§"

STAMPS = ("> **Verified:** 2026-01-01 | commit `abc1234` | 1/1 items | build OK\n"
          "> **Quality reviewed:** 2026-01-01 | Codex 3x | 0 open\n")


def todo(ident, domain, title, rows, bodies):
    """rows: (n, deliverable, depends, status); bodies: n -> (heading, extra text)."""
    out = ["---", "schema_version: 1", f"id: {ident}", f"domain: {domain}", "status: active",
           f'title: "{title}"', "---", "", f"# {title}", "", "## Implementation Order", "",
           "| Order | Deliverable | Depends On | Status |", "| :---: | --- | --- | :---: |"]
    out += [f"| {n} | {d} | {dep} | [{st}] |" for n, d, dep, st in rows]
    for n, (heading, extra) in bodies.items():
        out += ["", f"## {n}. {heading}", "", "- [ ] one item", extra]
    return "\n".join(out) + "\n"


def make_repo(tmp, beta_rows=None, beta_bodies=None):
    root = pathlib.Path(tmp)
    (root / "todo" / "00-alpha").mkdir(parents=True)
    (root / "todo" / "01-beta").mkdir(parents=True)
    # Alpha 2 waits on Beta 1, a later domain: it must be planned after it.
    (root / "todo" / "00-alpha" / "TODO-01-alpha.md").write_text(todo(
        "alpha", "00-alpha", "TODO-01 -- Alpha",
        [(1, "First", "--", "x"), (2, "Second", "TODO-01-beta " + S + "1", " "), (3, "Third", S + "1", " ")],
        {1: ("First Thing", STAMPS), 2: ("Second Thing", ""), 3: ("Third Thing", "")}))
    (root / "todo" / "01-beta" / "TODO-01-beta.md").write_text(todo(
        "beta", "01-beta", "TODO-01 -- Beta",
        beta_rows or [(1, "Base", "--", " "), (2, "Top", S + "1", " ")],
        beta_bodies or {1: ("Base Layer", ""), 2: ("Top Layer", "")}))
    return root


def run(root, *args):
    return subprocess.run([sys.executable, str(SCRIPT), "--repo-root", str(root), *args],
                          text=True, capture_output=True, timeout=300)


def rows(root):
    return [ln for ln in (root / PLAN).read_text().splitlines() if ln.startswith("| [")]


def index_of(lines, ref):
    hits = [i for i, ln in enumerate(lines) if f"`{ref}`" in ln]
    assert len(hits) == 1, (ref, lines)
    return hits[0]


def test_seed_lists_every_section_once_in_dependency_order():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        r = run(root, "--seed")
        assert r.returncode == 0, r.stderr + r.stdout
        lines = rows(root)
        assert len(lines) == 5, lines
        assert "[x]" in lines[index_of(lines, f"D00 T01 {S}1")]
        assert "First Thing" in lines[index_of(lines, f"D00 T01 {S}1")]
        assert index_of(lines, f"D01 T01 {S}1") < index_of(lines, f"D00 T01 {S}2")
        text = (root / PLAN).read_text()
        assert "**1 of 5 sections complete (20%).**" in text, text
        # The dependent sits in the later domain's phase, not its own.
        assert text.index("### Phase 1 --") < text.index(f"`D00 T01 {S}2`")
        assert run(root, "--check").returncode == 0
        assert run(root, "--seed").returncode == 2  # never overwrites a plan


def test_check_fails_on_a_stale_box_and_sync_repairs_it():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        beta.write_text(beta.read_text().replace("| 1 | Base | -- | [ ] |", "| 1 | Base | -- | [x] |")
                        .replace("## 1. Base Layer\n\n- [ ] one item\n", "## 1. Base Layer\n\n- [x] one item\n" + STAMPS))
        r = run(root, "--check")
        assert r.returncode == 1 and "is stale" in r.stderr, r.stderr
        assert run(root, "--sync").returncode == 0
        assert "[x]" in rows(root)[index_of(rows(root), f"D01 T01 {S}1")]
        assert "**2 of 5 sections complete (40%).**" in (root / PLAN).read_text()
        assert run(root, "--check").returncode == 0


def test_shipped_without_both_stamps_is_not_done():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, "Base", "--", "x"), (2, "Top", S + "1", " ")])
        assert run(root, "--seed").returncode == 0
        assert "[/]" in rows(root)[index_of(rows(root), f"D01 T01 {S}1")]


def test_sync_places_a_new_section_after_its_file_and_keeps_hand_written_prose():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        plan = root / PLAN
        plan.write_text(plan.read_text().replace(
            "Seeded from the `01` domain and from the sections of earlier domains that depend on it.",
            "Beta comes second because Alpha needs its base layer."))
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        beta.write_text(todo("beta", "01-beta", "TODO-01 -- Beta",
                             [(1, "Base", "--", " "), (2, "Top", S + "1", " "), (3, "New", S + "2", " ")],
                             {1: ("Base Layer", ""), 2: ("Top Layer", ""), 3: ("Newly Filed", "")}))
        assert run(root, "--check").returncode == 1
        r = run(root, "--sync")
        assert r.returncode == 0 and f"placed D01 T01 {S}3 in Phase 1" in r.stdout, r.stdout + r.stderr
        lines = rows(root)
        assert index_of(lines, f"D01 T01 {S}3") == index_of(lines, f"D01 T01 {S}2") + 1
        assert "Beta comes second because Alpha needs its base layer." in plan.read_text()
        assert run(root, "--check").returncode == 0


def test_sync_removes_a_row_whose_section_is_gone_and_a_duplicate():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        plan = root / PLAN
        dup = rows(root)[index_of(rows(root), f"D01 T01 {S}2")]
        plan.write_text(plan.read_text() + dup + f"\n| [ ] | `D01 T09 {S}7` | Gone |\n")
        r = run(root, "--sync")
        assert r.returncode == 0, r.stderr
        assert "no such section" in r.stdout and "duplicate" in r.stdout, r.stdout
        assert len(rows(root)) == 5
        assert run(root, "--check").returncode == 0


def test_check_refuses_a_row_moved_before_its_dependency():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        plan = root / PLAN
        lines = plan.read_text().split("\n")
        a = next(i for i, ln in enumerate(lines) if f"`D01 T01 {S}1`" in ln)
        b = next(i for i, ln in enumerate(lines) if f"`D01 T01 {S}2`" in ln)
        lines[a], lines[b] = lines[b], lines[a]
        plan.write_text("\n".join(lines))
        r = run(root, "--check")
        assert r.returncode == 1, r.stdout
        assert f"D01 T01 {S}2 (Phase 1) sits before its dependency D01 T01 {S}1" in r.stderr, r.stderr
        # A sync does not reorder rows: the order is authored, the check holds it.
        assert run(root, "--sync").returncode == 1


def test_next_lists_only_what_can_be_built_now():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        r = run(root, "--next")
        assert r.returncode == 0, r.stderr
        got = [ln.split("`")[1] for ln in r.stdout.splitlines()]
        # Alpha 3 waits only on finished work; Beta 1 waits on nothing.
        assert got == [f"D01 T01 {S}1", f"D00 T01 {S}3"] or got == [f"D00 T01 {S}3", f"D01 T01 {S}1"], got
        assert got[0] == [ln.split("`")[1] for ln in rows(root) if ln.split("`")[1] in got][0]


def test_long_headings_become_short_row_titles():
    long_name = "Panic QR Code *(deferred -- needs a module diff and a phone scan; the loader encoder is the seed)*"
    wordy = "A Heading That Simply Runs On And On Past Any Width A Table Cell Could Reasonably Be Asked To Hold, And Then Carries On For Some While Longer Until Nobody Is Reading `tail`"
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_bodies={1: (long_name, ""), 2: (wordy + " `[Opus]`", "")})
        assert run(root, "--seed").returncode == 0
        lines = rows(root)
        assert lines[index_of(lines, f"D01 T01 {S}1")].split("|")[3].strip() == "Panic QR Code", lines
        cell = lines[index_of(lines, f"D01 T01 {S}2")].split("|")[3].strip()
        assert cell.endswith("...") and len(cell) <= 120 and "[Opus]" not in cell and "`" not in cell, cell
        assert run(root, "--check").returncode == 0


def cells(root, ref):
    lines = rows(root)
    return [c.strip() for c in lines[index_of(lines, ref)].split("|")[1:-1]]


def test_rows_carry_needs_and_items_and_ignore_code_samples():
    body = ("**Needs:** bare-metal, operator\n- [x] two\n- [/] three\n  - [ ] a sub-bullet is not an item\n"
            "```\n**Needs:** attended\n- [ ] inside a code sample\n```\n")
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_bodies={1: ("Base Layer", body), 2: ("Top Layer", "")})
        assert run(root, "--seed").returncode == 0
        assert cells(root, f"D01 T01 {S}1")[3:] == ["bare-metal, operator", "3"]
        assert cells(root, f"D01 T01 {S}2")[3:] == ["none", "1"]
        assert run(root, "--check").returncode == 0
        r = run(root, "--next", "--json")
        # A Need labels a section; it does not hold it back.
        got = {x["ref"]: (x["needs"], x["items"]) for x in json.loads(r.stdout)}
        assert got[f"D01 T01 {S}1"] == (["bare-metal", "operator"], 3), got


def test_a_needs_or_items_change_makes_the_plan_stale():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        f = root / "todo" / "01-beta" / "TODO-01-beta.md"
        f.write_text(f.read_text().replace("## 2. Top Layer\n", "## 2. Top Layer\n\n**Needs:** whpx-host\n- [ ] another\n"))
        r = run(root, "--check")
        assert r.returncode == 1 and "stale" in r.stderr, r.stderr
        assert run(root, "--sync").returncode == 0
        assert cells(root, f"D01 T01 {S}2")[3:] == ["whpx-host", "2"]
        assert run(root, "--check").returncode == 0


def release_repo(d, base, top):
    """A repository where Beta 2 (`top`) waits on Beta 1 (`base`); Alpha's two open sections are `later`."""
    root = make_repo(d, beta_bodies={1: ("Base Layer", base), 2: ("Top Layer", top)})
    alpha = root / "todo" / "00-alpha" / "TODO-01-alpha.md"
    text = alpha.read_text()
    for heading in ("## 2. Second Thing\n", "## 3. Third Thing\n"):
        assert text.count(heading) == 1
        text = text.replace(heading, heading + "\n**Release:** later\n")
    alpha.write_text(text)
    assert run(root, "--seed").returncode == 0
    return root


def test_the_first_release_is_checked_and_counted():
    one, later = "**Release:** 1", "**Release:** later"
    refused = [("**Release:** soon", later, "names soon"), ("**Release:**", later, "(empty)"),
               (one + "\n\n" + later, later, "more than one"), (later, one, f"waits for D01 T01 {S}1"),
               ("", later, f"D01 T01 {S}1 (todo/01-beta/TODO-01-beta.md) has no **Release:** line")]
    for base, top, said in refused:
        with tempfile.TemporaryDirectory() as d:
            r = run(release_repo(d, base, top), "--check")
            assert r.returncode == 1 and said in r.stderr, (base, top, r.stderr)
    with tempfile.TemporaryDirectory() as d:
        root = release_repo(d, one, one)
        r = run(root, "--check")
        assert r.returncode == 0, r.stderr
        assert "**The first release:** 2 of its 2 sections left, 0 done and 0 in progress." in run(root, "--progress").stdout


def test_rows_with_no_section_of_their_own_take_the_files_line():
    """An export table's rows have no `## N.` body to carry the line: the file says it once, above its table."""
    with tempfile.TemporaryDirectory() as d:
        root = release_repo(d, "**Release:** 1", "**Release:** 1")
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        text = beta.read_text()
        for heading in ("## 1. Base Layer", "## 2. Top Layer"):
            assert text.count(heading) == 1
            text = text.replace(heading, "## " + heading.split(". ")[1])
        text = text.replace("**Release:** 1\n", "")
        beta.write_text(text)
        assert "has no **Release:** line" in run(root, "--check").stderr
        beta.write_text(text.replace("## Implementation Order\n", "## Implementation Order\n\n**Release:** later\n"))
        assert "Release:" not in run(root, "--check").stderr
        beta.write_text(text.replace("## Base Layer\n", "## Base Layer\n\n**Release:** later\n"))     # some prose, not the file
        assert "has no **Release:** line" in run(root, "--check").stderr
        beta.write_text(beta.read_text().replace("## Implementation Order\n", "## Implementation Order (exports)\n"))
        assert "has no **Release:** line" in run(root, "--check").stderr


def test_a_roadmap_with_no_release_line_is_not_asked_for_one():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        assert run(root, "--check").returncode == 0
        assert "first release" not in run(root, "--progress").stdout


def test_a_needs_value_outside_the_list_fails_the_check():
    for value, said in (("a-fast-machine", "names a-fast-machine"), ("operator, operator", "twice"),
                        ("none, operator", "names none"), ("", "(empty)")):
        with tempfile.TemporaryDirectory() as d:
            root = make_repo(d, beta_bodies={1: ("Base Layer", f"**Needs:** {value}"), 2: ("Top Layer", "")})
            assert run(root, "--seed").returncode == 0
            r = run(root, "--check")
            assert r.returncode == 1 and said in r.stderr and f"D01 T01 {S}1" in r.stderr, (value, r.stderr)
    with tempfile.TemporaryDirectory() as d:
        pass
    for two in ("**Needs:** operator\n\n**Needs:** none", "**Needs:** none\n\n**Needs:** operator"):
        with tempfile.TemporaryDirectory() as d:
            root = make_repo(d, beta_bodies={1: ("Base Layer", two), 2: ("Top Layer", "")})
            assert run(root, "--seed").returncode == 0
            r = run(root, "--check")
            assert r.returncode == 1 and "more than one" in r.stderr, (two, r.stderr)


def test_sync_upgrades_a_three_column_plan():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        plan = root / PLAN
        old = []
        for ln in plan.read_text().splitlines():
            parts = ln.split("|")
            old.append("|".join(parts[:4]) + "|" if ln.startswith("|") and len(parts) == 7 else ln)
        plan.write_text("\n".join(old) + "\n")
        assert "Needs" not in plan.read_text()
        assert run(root, "--check").returncode == 1
        assert run(root, "--sync").returncode == 0
        text = plan.read_text()
        assert text.count("| Needs") == text.count("| Done") > 0 and all(len(ln.split("|")) == 7 for ln in rows(root)), text
        assert run(root, "--check").returncode == 0


def test_sync_repairs_a_plan_git_could_not_merge():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        plan = root / PLAN
        clean = plan.read_text()
        lines = clean.splitlines()
        i = index_of(lines, f"D01 T01 {S}1")
        theirs = "|".join(lines[i].split("|")[:4]) + "|"  # the other side still writes three columns
        j = next(k for k, ln in enumerate(lines) if ln.startswith("> **Progress:**"))
        lines[i:i + 1] = ["<<<<<<< HEAD", lines[i], "=======", theirs.replace("[ ]", "[x]"), ">>>>>>> abc1234 (ship)"]
        lines[j:j + 1] = ["<<<<<<< HEAD", lines[j], "||||||| base", lines[j], "=======", lines[j] + " stale", ">>>>>>> abc1234 (ship)"]
        plan.write_text("\n".join(lines) + "\n")
        assert run(root, "--check").returncode == 1
        r = run(root, "--sync")
        assert r.returncode == 0 and "conflict markers" in r.stdout, (r.stdout, r.stderr)
        assert plan.read_text() == clean, plan.read_text()
        assert run(root, "--check").returncode == 0
        # A conflict that takes in a phase heading, its paragraph and the table header, the other side in three columns.
        lines = clean.splitlines()
        a = next(k for k, ln in enumerate(lines) if ln.startswith("### Phase 1 "))
        b = index_of(lines, f"D01 T01 {S}1")
        ours = lines[a:b + 1]
        theirs = ["|".join(ln.split("|")[:4]) + "|" if ln.startswith("|") else ln for ln in ours]
        assert theirs != ours
        lines[a:b + 1] = ["<<<<<<< HEAD", *ours, "=======", *theirs, ">>>>>>> abc1234 (ship)"]
        plan.write_text("\n".join(lines) + "\n")
        r = run(root, "--sync")
        assert r.returncode == 0, r.stderr
        got = plan.read_text()
        assert got.count("### Phase 1 ") == 1 and got.count("| Done") == clean.count("| Done"), got
        assert rows(root) == [ln for ln in clean.splitlines() if ln.startswith("| [")]
        assert run(root, "--check").returncode == 0


def test_resolve_reads_a_pasted_row():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        r = run(root, "--resolve", f"process: | [ ] | `D00 T01 {S}2`  | Second Thing |")
        assert r.returncode == 0, r.stderr
        assert r.stdout.split("\t")[:2] == ["todo/00-alpha/TODO-01-alpha.md", "2"], r.stdout
        assert run(root, "--resolve", f"D07 T01 {S}1").returncode == 1


def test_a_cycle_is_listed_and_fails_the_check():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, "Base", S + "2", " "), (2, "Top", S + "1", " ")])
        assert run(root, "--seed").returncode == 0
        r = run(root, "--check")
        assert r.returncode == 1 and f"dependency cycle: D01 T01 {S}1, D01 T01 {S}2" in r.stderr, r.stderr
        r = run(root, "--cycles")
        assert r.returncode == 0 and len(r.stdout.splitlines()) == 2, r.stdout
        # Neither member of the cycle can be built until the tables are corrected.
        assert f"D01 T01 {S}" not in run(root, "--next").stdout
        # Breaking the cycle in the table clears the check.
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        beta.write_text(beta.read_text().replace(f"| 1 | Base | {S}2 |", "| 1 | Base | -- |"))
        assert run(root, "--sync").returncode == 0
        r = run(root, "--check")
        assert r.returncode == 0, r.stderr


def test_a_row_labelled_with_another_section_fails_the_check():
    # Order 1 describes section 2: without a Section column the graph reads
    # Order as the section number, so every "Depends On" cell naming either
    # section resolves to the wrong one.
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, S + "2 Top", "--", " "), (2, S + "1 Base", "--", " ")])
        assert run(root, "--seed").returncode == 0
        r = run(root, "--check")
        assert r.returncode == 1 and f"todo/01-beta/TODO-01-beta.md Order 1 is labelled {S}2" in r.stderr, r.stderr
        # A matching label is fine.
        root2 = make_repo(d + "/ok", beta_rows=[(1, S + "1 Base", "--", " "), (2, S + "2 Top", S + "1", " ")])
        assert run(root2, "--seed").returncode == 0
        assert run(root2, "--check").returncode == 0, run(root2, "--check").stderr


def test_a_section_that_depends_on_itself_fails_the_check():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, S + "1 Base", "--", " "), (2, S + "2 Top", S + "2", " ")])
        assert run(root, "--seed").returncode == 0
        r = run(root, "--check")
        assert r.returncode == 1 and "depends on itself" in r.stderr, r.stderr


def test_a_dependency_on_a_missing_section_fails_the_check():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, S + "1 Base", "--", " "), (2, S + "2 Top", S + "9", " ")])
        assert run(root, "--seed").returncode == 0
        r = run(root, "--check")
        assert r.returncode == 1 and "names no section that work can finish" in r.stderr, r.stderr


def test_a_bare_reference_to_the_own_file_is_a_self_dependency():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, S + "1 Base", "--", "x"), (2, S + "2 Top", "TODO-01", " ")])
        assert run(root, "--seed").returncode == 0
        r = run(root, "--check")
        assert r.returncode == 1 and "depends on itself" in r.stderr, r.stderr


def test_an_edge_between_two_cycles_is_still_held():
    # Beta 1 and 2 form one cycle, Beta 3 and 4 another, and 1 also waits on 3.
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, "A", S + "2, " + S + "3", " "), (2, "B", S + "1", " "),
                                       (3, "C", S + "4", " "), (4, "D", S + "3", " ")],
                         beta_bodies={1: ("A", ""), 2: ("B", ""), 3: ("C", ""), 4: ("D", "")})
        assert run(root, "--seed").returncode == 0
        lines = rows(root)
        assert index_of(lines, f"D01 T01 {S}3") < index_of(lines, f"D01 T01 {S}1"), lines
        r = run(root, "--check")
        assert "sits before" not in r.stderr and r.stderr.count("dependency cycle:") == 2, r.stderr
        plan = root / PLAN
        text = plan.read_text().split("\n")
        a = next(i for i, ln in enumerate(text) if f"`D01 T01 {S}1`" in ln)
        c = next(i for i, ln in enumerate(text) if f"`D01 T01 {S}3`" in ln)
        text[a], text[c] = text[c], text[a]
        plan.write_text("\n".join(text))
        r = run(root, "--check")
        assert r.returncode == 1 and f"D01 T01 {S}1 (Phase 1) sits before its dependency D01 T01 {S}3" in r.stderr, r.stderr


def git(root, *args):
    done = subprocess.run(["git", "-C", str(root), "-c", "user.name=plan-fixture", "-c", "user.email=plan-fixture@invalid",
                           "-c", "core.hooksPath=/dev/null", *args], text=True, capture_output=True, timeout=120)
    assert done.returncode == 0, done.stderr
    return done.stdout


def ship_beta_1(root):
    beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
    beta.write_text(beta.read_text().replace("| 1 | Base | -- | [ ] |", "| 1 | Base | -- | [x] |")
                    .replace("## 1. Base Layer\n\n- [ ] one item\n", "## 1. Base Layer\n\n- [x] one item\n" + STAMPS))


def test_staged_check_judges_the_index_not_the_working_tree():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        git(root, "init", "-q")
        git(root, "add", "-A")
        git(root, "commit", "-q", "-m", "fixture")
        assert run(root, "--check", "--staged").returncode == 0
        # A TODO edit outside the commit: the working tree is stale, the index is not.
        ship_beta_1(root)
        assert run(root, "--check").returncode == 1
        assert run(root, "--check", "--staged").returncode == 0
        # The TODO edit staged, the plan synced but NOT staged: the commit would carry a stale plan.
        git(root, "add", "todo/01-beta")
        assert run(root, "--sync").returncode == 0
        assert run(root, "--check").returncode == 0
        r = run(root, "--check", "--staged")
        assert r.returncode == 1 and "as staged" in r.stderr, r.stderr
        git(root, "add", PLAN)
        assert run(root, "--check", "--staged").returncode == 0
        # A stale plan in the index is still judged when the working tree no longer has the file.
        git(root, "commit", "-q", "-m", "shipped")
        alpha = root / "todo" / "00-alpha" / "TODO-01-alpha.md"
        alpha.write_text(alpha.read_text().replace("## 3. Third Thing", "## 3. Renamed Thing"))
        git(root, "add", "todo/00-alpha")
        (root / PLAN).unlink()
        assert run(root, "--check", "--staged").returncode == 1


def test_a_commit_that_removes_the_plan_is_refused():
    """Without the plan the staged check judged nothing, a missing Release line included."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        git(root, "init", "-q")
        git(root, "add", "-A")
        git(root, "commit", "-q", "-m", "fixture")
        git(root, "rm", "-q", "--cached", PLAN)
        r = run(root, "--check", "--staged")
        assert r.returncode == 2 and "removes" in r.stderr, r.stderr


def test_staged_check_passes_inside_a_linked_worktree_hook():
    """Live 2026-11-11: a hook in a linked worktree exports GIT_DIR, and the build of the staged export read the
    real repository's history from the export's directory, refusing every commit made in a repair worktree."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(pathlib.Path(d) / "main")
        assert run(root, "--seed").returncode == 0
        git(root, "init", "-q")
        git(root, "add", "-A")
        git(root, "commit", "-q", "-m", "fixture")
        # The newest commit must not touch todo/: that is when the whole repository's history and the
        # corpus's own history give different answers.
        (root / "README.md").write_text("not the corpus\n")
        git(root, "add", "README.md")
        git(root, "commit", "-q", "-m", "outside the corpus")
        wt = pathlib.Path(d) / "wt"
        git(root, "worktree", "add", "-q", "--detach", str(wt))
        gitdir = git(wt, "rev-parse", "--absolute-git-dir").strip()
        done = subprocess.run([sys.executable, str(SCRIPT), "--repo-root", str(wt), "--check", "--staged"],
                              text=True, capture_output=True, timeout=300, cwd=str(wt),
                              env={**os.environ, "GIT_DIR": gitdir, "GIT_INDEX_FILE": gitdir + "/index"})
        assert done.returncode == 0, done.stderr


def test_a_second_sync_waits_for_the_first_and_gives_up_by_name():
    import fcntl
    import os
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        before = (root / PLAN).read_text()
        ship_beta_1(root)
        with open(root / "build" / ".todo-plan.lock", "w") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            r = subprocess.run([sys.executable, str(SCRIPT), "--repo-root", str(root), "--sync"], text=True,
                               capture_output=True, timeout=300, env={**os.environ, "TODO_PLAN_LOCK_WAIT_S": "0.3"})
            assert r.returncode == 2 and "another sync holds" in r.stderr, r.stderr
            assert (root / PLAN).read_text() == before
        assert run(root, "--sync").returncode == 0
        assert (root / PLAN).read_text() != before


def test_a_plan_that_changed_under_the_sync_is_not_overwritten():
    spec = importlib.util.spec_from_file_location("todo_plan", SCRIPT)
    tp = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tp)
    with tempfile.TemporaryDirectory() as d:
        path = pathlib.Path(d) / "implementation-plan.md"
        path.write_text("edited by someone else\n")
        try:
            tp.write_atomic(path, "ours\n", "what we read\n")
        except tp.PlanError:
            pass
        else:
            raise AssertionError("a changed plan was overwritten")
        assert path.read_text() == "edited by someone else\n"
        assert [p.name for p in pathlib.Path(d).iterdir()] == ["implementation-plan.md"]
        tp.write_atomic(path, "ours\n", "edited by someone else\n")
        assert path.read_text() == "ours\n"


if __name__ == "__main__":
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_") and callable(v)]
    for t in tests:
        t()
    print(f"PASS: todo-plan ({len(tests)} tests)")


def pin_line(root, refs=None):
    plan = root / PLAN
    refs = refs or [f"`D02 T33 {S}{n}`" for n in range(2, 8)]
    plan.write_text(plan.read_text().replace("\n### Phase 0", "\n> **Pinned first:** " + ", ".join(refs) + "\n\n### Phase 0", 1))


def test_a_pinned_ref_that_names_no_section_fails_the_check():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        pin_line(root, [f"`D09 T09 {S}9`"])
        r = run(root, "--check")
        assert r.returncode == 1 and f"names D09 T09 {S}9, which is no section" in r.stderr, r.stderr


def test_the_pinned_relocation_rows_lead_the_product_phases_until_done():
    """TODO-33 sections 2 to 7 come before every other open product row (operator, 2026-12-06)."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        (root / "todo" / "02-kernel").mkdir()
        hh = root / "todo" / "02-kernel" / "TODO-33-higher-half.md"
        rows_ = [(n, f"Step {n}", "--", " ") for n in range(1, 8)]
        hh.write_text(todo("higher-half", "02-kernel", "TODO-33 -- Higher Half", rows_,
                           {n: (f"Step {n} Thing", "") for n in range(1, 8)}))
        assert run(root, "--seed").returncode == 0
        pin_line(root)
        # Seeded by domain, the open Beta rows (Phase 1) sit before the pinned rows (Phase 2): refused.
        r = run(root, "--check")
        assert r.returncode == 1 and "lead the product phases" in r.stderr and f"D01 T01 {S}1" in r.stderr, r.stderr
        # Moved to the top of the first product phase, the plan passes.
        plan = root / PLAN
        lines = plan.read_text().split("\n")
        pins = [ln for ln in lines if any(f"`D02 T33 {S}{n}`" in ln for n in range(2, 8))]
        lines = [ln for ln in lines if ln not in pins]
        first_beta = index_of(lines, f"D01 T01 {S}1")
        lines[first_beta:first_beta] = pins
        plan.write_text("\n".join(lines))
        run(root, "--sync")  # re-pads the table the rows moved into; it never reorders
        r = run(root, "--check")
        assert r.returncode == 0, r.stderr
        assert run(root, "--next").stdout.splitlines()[0].split("`")[1] in (f"D00 T01 {S}3", f"D02 T33 {S}2")
        # Phase 0 (machinery) rows are not product rows and may sit anywhere above them.
        assert index_of(rows(root), f"D00 T01 {S}3") < index_of(rows(root), f"D02 T33 {S}2")


def test_finished_pinned_rows_constrain_nothing():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        (root / "todo" / "02-kernel").mkdir()
        rows_ = [(n, f"Step {n}", "--", "x") for n in range(1, 8)]
        (root / "todo" / "02-kernel" / "TODO-33-higher-half.md").write_text(todo(
            "higher-half", "02-kernel", "TODO-33 -- Higher Half", rows_,
            {n: (f"Step {n} Thing", STAMPS) for n in range(1, 8)}))
        assert run(root, "--seed").returncode == 0
        pin_line(root)
        r = run(root, "--check")
        assert r.returncode == 0, r.stderr


TRACK = "todo/weekend-plan.md"


def test_a_track_mirrors_its_sections_and_a_stale_one_fails_the_check():
    """A track (todo/*-plan.md) orders plan rows by hand; its cells come from the sections, as the plan's do."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        track = root / TRACK
        track.write_text("# Weekend\n\nHand-written order.\n\n| Done | Section | Deliverable | Needs | Items |\n"
                         "| :--: | --- | --- | --- | ---: |\n"
                         f"| [ ] | `D01 T01 {S}2` | x | none | 0 |\n| [ ] | `D00 T01 {S}1` | x | none | 0 |\n")
        r = run(root, "--check")
        assert r.returncode == 1 and f"{TRACK} is stale" in r.stderr, r.stderr
        assert run(root, "--sync").returncode == 0
        text = track.read_text()
        assert "Top Layer" in text and "First Thing" in text and "Hand-written order." in text, text
        assert text.index(f"`D01 T01 {S}2`") < text.index(f"`D00 T01 {S}1`")  # the hand order is kept
        assert "[x]" in [ln for ln in text.splitlines() if f"`D00 T01 {S}1`" in ln][0]
        assert run(root, "--check").returncode == 0
        # A section that ships later flips the track's box on the next sync, as it flips the plan's.
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        beta.write_text(beta.read_text().replace("| 2 | Top | " + S + "1 | [ ] |", "| 2 | Top | " + S + "1 | [x] |")
                        .replace("## 2. Top Layer\n\n- [ ] one item\n", "## 2. Top Layer\n\n- [x] one item\n" + STAMPS))
        assert run(root, "--check").returncode == 1
        assert run(root, "--sync").returncode == 0
        assert "[x]" in [ln for ln in track.read_text().splitlines() if f"`D01 T01 {S}2`" in ln][0]


def builds_first(root, *refs):
    (root / TRACK).write_text("# Focus\n\n> **Builds first:** in this order.\n\n"
                              "| Done | Section | Deliverable | Needs | Items |\n| :--: | --- | --- | --- | ---: |\n"
                              + "".join(f"| [ ] | `{r}` | x | none | 0 |\n" for r in refs))


def next_refs(root):
    return [r["ref"] for r in json.loads(run(root, "--next", "0", "--json").stdout)]


def test_a_track_that_builds_first_decides_the_run_order():
    """One edit to the track is enough: the sync pins its open rows and the run takes them first."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(n, f"b{n}", "--", " ") for n in (1, 2, 3)],
                         beta_bodies={n: (f"Beta {n}", "") for n in (1, 2, 3)})
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}3", f"D01 T01 {S}2")
        assert run(root, "--check").returncode == 1            # the plan does not follow the track yet
        assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
        assert next_refs(root)[:2] == [f"D01 T01 {S}3", f"D01 T01 {S}2"], next_refs(root)
        assert f"> **Pinned first:** `D01 T01 {S}3`, `D01 T01 {S}2`\n" in (root / PLAN).read_text()
        builds_first(root, f"D01 T01 {S}2")
        assert run(root, "--sync").returncode == 0
        assert next_refs(root)[0] == f"D01 T01 {S}2"
        before = (root / PLAN).read_text()
        assert run(root, "--sync").returncode == 0 and (root / PLAN).read_text() == before, "a second sync moved rows"


def test_a_new_dependency_of_a_pinned_section_is_pinned_before_it():
    """2026-12-24: the needs job filed a section that a pinned one waits for. It stayed behind the pins, so the order
    check refused the plan, and the job failed every 3 minutes."""
    names = {n: (f"Beta {n}", "") for n in range(1, 7)}
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(n, f"b{n}", "--", " ") for n in (1, 2, 3)], beta_bodies={n: names[n] for n in (1, 2, 3)})
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}3", f"D01 T01 {S}2")
        assert run(root, "--sync").returncode == 0
        # Section 2 now waits for 5, which waits for 6; section 4 is nobody's dependency.
        (root / "todo/01-beta/TODO-01-beta.md").write_text(todo(
            "beta", "01-beta", "TODO-01 -- Beta",
            [(1, "b1", "--", " "), (2, "b2", S + "5", " "), (3, "b3", "--", " "), (4, "b4", "--", " "), (5, "b5", S + "6", " "),
             (6, "b6", "--", " ")], names))
        r = run(root, "--sync")
        assert r.returncode == 0, r.stderr
        text = (root / PLAN).read_text()
        assert "> **Pinned first:** " + ", ".join(f"`D01 T01 {S}{n}`" for n in (3, 6, 5, 2)) + "\n" in text, text
        assert next_refs(root)[:2] == [f"D01 T01 {S}3", f"D01 T01 {S}6"], next_refs(root)
        assert run(root, "--sync").returncode == 0 and (root / PLAN).read_text() == text, "a second sync moved rows"
        assert run(root, "--check").returncode == 0


def test_a_follow_up_of_a_track_section_joins_the_track_after_it():
    """A review that files a follow-up (2026-12-10: section 24 of the time file) must not leave it outside the order
    its parent was built in. A finished one is not added; one spawned by a finished follow-up still is."""
    spawn = "\n> **Spawned-by:** section %s (review)\n"
    stamped = [(2, "b2", "--", " "), (3, "b3", "--", "x"), (4, "b4", "--", " "), (5, "b5", "--", " ")]
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, "b1", "--", " ")] + stamped,
                         beta_bodies={1: ("Beta 1", ""), 2: ("Beta 2", spawn % 1), 3: ("Beta 3", spawn % 1 + STAMPS),
                                      4: ("Beta 4", spawn % 3), 5: ("Beta 5", spawn % "1 of [TODO-09](x.md)" + "\n")})
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        beta.write_text(beta.read_text().replace("> **Spawned-by:** section 1 of [TODO-09](x.md) (review)",
                                                 "> **Spawned-by:** section 1 (review) of [TODO-09](x.md)")
                        .replace("## 3. Beta 3\n\n- [ ]", "## 3. Beta 3\n\n- [x]"))
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
        rows = [ln.split("`")[1] for ln in (root / TRACK).read_text().splitlines() if ln.startswith("| [")]
        assert rows == [f"D01 T01 {S}1", f"D01 T01 {S}2", f"D01 T01 {S}4"], rows
        assert run(root, "--check").returncode == 0


def test_a_shared_follow_up_joins_the_track_of_any_section_it_holds_findings_of():
    spawn = "\n> **Spawned-by:** section 1 (review)\n> **Spawned-by:** section 2 (review)\n"
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(n, f"b{n}", "--", " ") for n in (1, 2, 3)],
                         beta_bodies={1: ("Beta 1", ""), 2: ("Beta 2", ""), 3: ("Beta 3", spawn)})
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}2")                  # only the second of its parents is on the track
        assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
        rows = [ln.split("`")[1] for ln in (root / TRACK).read_text().splitlines() if ln.startswith("| [")]
        assert rows == [f"D01 T01 {S}2", f"D01 T01 {S}3"], rows


def test_a_shared_follow_up_stands_after_every_section_it_holds_findings_of():
    """A join can add a parent that stands further down, on a track that has the follow-up already."""
    first = "\n> **Spawned-by:** section 1 (review)\n"
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(n, f"b{n}", dep, " ") for n, dep in ((1, "--"), (2, "--"), (3, f"{S}1"))],
                         beta_bodies={1: ("Beta 1", ""), 2: ("Beta 2", ""), 3: ("Beta 3", first)})
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1", f"D01 T01 {S}2")
        beta = root / "todo" / "01-beta" / "TODO-01-beta.md"
        for order in ((1, 3, 2), (1, 2, 3)):
            assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
            rows = [ln.split("`")[1] for ln in (root / TRACK).read_text().splitlines() if ln.startswith("| [")]
            assert rows == [f"D01 T01 {S}{n}" for n in order], rows
            assert run(root, "--check").returncode == 0, run(root, "--check").stderr
            text = beta.read_text().replace(first, first + "> **Spawned-by:** section 2 (review)\n")
            beta.write_text(text.replace(f"| {S}1 |", f"| {S}1, {S}2 |"))


def test_a_follow_up_filed_in_a_continuation_file_joins_the_track_after_its_parent():
    """A review past a file's cap files its follow-up in the file the parent continues in, with a provenance line
    that names the parent file (scripts/review_spawn.py). The track takes it after its parent like any follow-up, so a
    temporary lane pinned to the parent's phase gets it (2026-12-12, lanes section 38 round 1)."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(1, "b1", "--", " ")], beta_bodies={1: ("Beta 1", "")})
        (root / "todo" / "01-beta" / "TODO-02-more.md").write_text(todo(
            "more", "01-beta", "TODO-02 -- More", [(1, "m1", "--", " ")],
            {1: ("More 1", "\n> **Spawned-by:** section 1 (review) of [TODO-01-beta section 1]"
                           "(TODO-01-beta.md#1-beta-1)\n")}))
        assert run(root, "--seed").returncode == 0, run(root, "--seed").stderr
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
        rows_ = [ln.split("`")[1] for ln in (root / TRACK).read_text().splitlines() if ln.startswith("| [")]
        assert rows_ == [f"D01 T01 {S}1", f"D01 T02 {S}1"], rows_
        assert run(root, "--check").returncode == 0


def test_a_track_with_a_lower_order_builds_before_one_named_earlier():
    """2026-12-12: the operator put the weekend plan ahead of the focus plan; file-name order put the focus plan first."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d, beta_rows=[(n, f"b{n}", "--", " ") for n in (1, 2, 3)],
                         beta_bodies={n: (f"Beta {n}", "") for n in (1, 2, 3)})
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}3")                               # todo/weekend-plan.md, no order: 100
        (root / "todo" / "focus-plan.md").write_text(
            "# Focus\n\n> **Builds first:** in this order.\n\n| Done | Section | Deliverable | Needs | Items |\n"
            f"| :--: | --- | --- | --- | ---: |\n| [ ] | `D01 T01 {S}2` | x | none | 0 |\n")
        assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
        assert next_refs(root)[:2] == [f"D01 T01 {S}2", f"D01 T01 {S}3"]   # file-name order without one
        track = root / TRACK
        track.write_text(track.read_text().replace("> **Builds first:** in this order.",
                                                   "> **Builds first:** order 1, in this order."))
        assert run(root, "--sync").returncode == 0, run(root, "--check").stderr
        assert next_refs(root)[:2] == [f"D01 T01 {S}3", f"D01 T01 {S}2"], next_refs(root)
        assert f"> **Pinned first:** `D01 T01 {S}3`, `D01 T01 {S}2`\n" in (root / PLAN).read_text()
        assert run(root, "--check").returncode == 0


def test_a_plain_track_pins_nothing():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        pin_line(root, [f"`D01 T01 {S}2`"])
        assert run(root, "--sync").returncode in (0, 1)
        builds_first(root, f"D00 T01 {S}1")
        track = root / TRACK
        track.write_text(track.read_text().replace("> **Builds first:**", "> In"))
        run(root, "--sync")
        assert f"> **Pinned first:** `D01 T01 {S}2`" in (root / PLAN).read_text()


def test_a_track_row_that_names_no_section_fails_the_check():
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        (root / TRACK).write_text("| Done | Section | Deliverable | Needs | Items |\n| :--: | --- | --- | --- | ---: |\n"
                                  f"| [ ] | `D00 T01 {S}9` | Gone | none | 1 |\n")
        r = run(root, "--check")
        assert r.returncode == 1 and f"names D00 T01 {S}9, which is no section" in r.stderr, r.stderr


def test_every_track_ends_with_the_writers_end_mark():
    """A pinned lane reads the focus plan and refuses one without the mark: a save cut at a row boundary has none."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        text = (root / TRACK).read_text()
        lines = text.rstrip("\n").split("\n")
        body = "\n".join(lines[:-1]).rstrip("\n") + "\n"
        assert lines[-1] == f"<!-- track: end sha256={hashlib.sha256(body.encode()).hexdigest()} -->"
        assert run(root, "--sync").returncode == 0 and run(root, "--check").returncode == 0
        assert (root / TRACK).read_text() == text                         # a second sync certifies the same bytes
        (root / TRACK).write_text(text.replace("| [ ]", "|  [ ]", 1))     # an edit after the sync
        assert run(root, "--check").returncode == 1                       # the mark no longer certifies it: stale


def test_a_sync_repairs_a_conflicted_track_before_it_certifies_it():
    """2026-12-13: a rebase left an empty conflict block where the two end marks had differed, and a row both sides
    carried; the sync rewrote the end mark and certified the file with the markers still in it."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        track = root / TRACK
        whole = track.read_text()
        body, mark = whole[:whole.index("<!-- track: end")], whole[whole.index("<!-- track: end"):]
        row = next(ln for ln in body.split("\n") if ln.startswith("| [") and f"D01 T01 {S}1" in ln)
        track.write_text(body + "<<<<<<< HEAD\n" + row + "\n=======\n" + row + "\n>>>>>>> abc (theirs)\n"
                         + "<<<<<<< HEAD\n=======\n>>>>>>> abc (theirs)\n" + mark)
        r = run(root, "--sync")
        assert r.returncode == 0, r.stderr
        text = track.read_text()
        assert not any(ln.startswith(("<<<<<<<", "=======", ">>>>>>>")) for ln in text.split("\n")), text
        assert sum(1 for ln in text.split("\n") if ln.startswith("| [") and f"D01 T01 {S}1" in ln) == 1, text
        assert run(root, "--check").returncode == 0


def test_a_sync_repairs_a_track_whose_conflict_is_inside_its_table():
    """2026-12-19: two sides had counted one row's items differently, with rows before and after it; the table check
    read the markers first and the sync refused the file it is there to repair."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        track = root / TRACK
        whole = track.read_text()
        row = next(ln for ln in whole.split("\n") if ln.startswith("| [") and f"D01 T01 {S}1" in ln)
        other = row.rstrip("| 0123456789") + " | 99 |"
        mark = whole[whole.index("<!-- track: end"):].rstrip("\n")
        block = "<<<<<<< HEAD\n{}\n=======\n{}\n>>>>>>> abc (theirs)"
        track.write_text(whole.replace(row, block.format(row, other))
                         .replace(mark, block.format(mark, "<!-- track: end sha256=" + "0" * 64 + " -->")))
        r = run(root, "--sync")
        assert r.returncode == 0, r.stderr
        assert track.read_text() == whole
        assert run(root, "--check").returncode == 0


def test_a_track_that_lost_its_committed_end_mark_is_refused_not_marked_whole():
    """Round 7: a sync after a cut save must not put the mark back and pass the cut file off as whole."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        git = ["git", "-C", str(root), "-c", "user.email=t@e", "-c", "user.name=T", "-c", "commit.gpgsign=false"]
        subprocess.run([*git, "init", "-q"], check=True, timeout=30)
        subprocess.run([*git, "add", "-A"], check=True, timeout=30)
        subprocess.run([*git, "commit", "-qm", "seed"], check=True, timeout=30)
        track = root / TRACK
        whole = track.read_text()
        track.write_text(whole[:whole.index("<!-- track: end")].rstrip("\n").rsplit("\n", 1)[0] + "\n")
        r = run(root, "--sync")
        assert r.returncode != 0 and "lost its end mark" in r.stderr, r.stderr
        assert "<!-- track: end" not in track.read_text()


def test_a_git_failure_never_lets_the_sync_mark_a_cut_track_whole():
    """Round 8: a failed read of the committed copy cannot be told from "never committed"; the sync refuses."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        git = ["git", "-C", str(root), "-c", "user.email=t@e", "-c", "user.name=T", "-c", "commit.gpgsign=false"]
        subprocess.run([*git, "init", "-q"], check=True, timeout=30)
        subprocess.run([*git, "add", "-A"], check=True, timeout=30)
        subprocess.run([*git, "commit", "-qm", "seed"], check=True, timeout=30)
        track = root / TRACK
        whole = track.read_text()
        track.write_text(whole[:whole.index("<!-- track: end")].rstrip("\n").rsplit("\n", 1)[0] + "\n")
        blob = subprocess.run([*git, "rev-parse", f"HEAD:{TRACK}"], capture_output=True, text=True, timeout=30,
                              check=True).stdout.strip()
        loose = root / ".git" / "objects" / blob[:2]
        loose.chmod(0)                                # the committed copy cannot be read
        try:
            r = run(root, "--sync")
        finally:
            loose.chmod(0o755)
        assert r.returncode != 0 and "<!-- track: end" not in track.read_text(), r.stderr


def test_an_unresolvable_head_in_a_repository_with_commits_refuses_the_sync():
    """Round 9: only a repository with no ref at all is unborn; a HEAD that fails to resolve otherwise is a failure."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        git = ["git", "-C", str(root), "-c", "user.email=t@e", "-c", "user.name=T", "-c", "commit.gpgsign=false"]
        subprocess.run([*git, "init", "-q"], check=True, timeout=30)
        subprocess.run([*git, "add", "-A"], check=True, timeout=30)
        subprocess.run([*git, "commit", "-qm", "seed"], check=True, timeout=30)
        track = root / TRACK
        whole = track.read_text()
        track.write_text(whole[:whole.index("<!-- track: end")].rstrip("\n").rsplit("\n", 1)[0] + "\n")
        (root / ".git" / "HEAD").write_text("ref: refs/heads/elsewhere\n")   # HEAD resolves to nothing; refs exist
        r = run(root, "--sync")
        assert r.returncode != 0 and "<!-- track: end" not in track.read_text(), r.stderr


def test_the_sync_refuses_to_certify_a_row_edited_out_of_shape():
    """Redesign plan pass: a row without its leading pipe would drop out of the track (and a lane's pins) once the
    sync certified the file; the sync refuses it instead."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        track = root / TRACK
        text = track.read_text()
        row = [ln for ln in text.split("\n") if ln.startswith("| [")][0]
        track.write_text(text.replace(row, row[1:]))
        r = run(root, "--sync")
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr
        assert run(root, "--check").returncode != 0


def test_every_line_of_a_track_table_must_be_a_row_the_sync_reads():
    """Redesign pass 2: a three-cell row with its leading pipe dropped has too few bars to look like a row; inside a
    table it is still refused, never certified away."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        (root / TRACK).write_text("# Track\n\n| Done | Section | Deliverable |\n| :--: | --- | --- |\n"
                                  f"| [ ] | `D01 T01 {S}1` | x |\n[ ] | `D01 T01 {S}2` | y |\n")
        r = run(root, "--sync")
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr


def test_a_track_naming_no_section_is_never_certified():
    """Redesign pass 2: a failed sync must not publish a certificate for the row it refused."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        builds_first(root, f"D01 T01 {S}1")
        assert run(root, "--sync").returncode == 0
        track = root / TRACK
        before = track.read_text()
        track.write_text(before.replace(f"`D01 T01 {S}1`", f"`D01 T01 {S}999`"))
        edited = track.read_text()
        r = run(root, "--sync")
        assert r.returncode != 0 and track.read_text() == edited       # left as edited: its old mark no longer fits


def test_a_row_split_from_its_table_by_a_newline_is_refused():
    """Redesign pass 3: a damaged row outside its table (its leading pipe turned into a newline) is still refused."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        (root / TRACK).write_text("# Track\n\n| Done | Section | Deliverable |\n| :--: | --- | --- |\n"
                                  f"| [ ] | `D01 T01 {S}1` | x |\n\n[ ] | `D01 T01 {S}2` | y |\n")
        r = run(root, "--sync")
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr


def test_a_row_pasted_onto_a_table_header_is_refused():
    """Redesign pass 4: a header line is a header only when nothing of a row rides on it."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        (root / TRACK).write_text("# Track\n\n| Done | Section | Deliverable | Needs | Items | [ ] | "
                                  f"`D01 T01 {S}2` | y | none | 0 |\n| :--: | --- | --- | --- | ---: |\n"
                                  f"| [ ] | `D01 T01 {S}1` | x | none | 0 |\n")
        r = run(root, "--sync")
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr


def test_a_row_fragment_beside_a_cell_bar_outside_a_table_is_refused():
    """Redesign pass 5: a legacy row whose whole box cell became a newline leaves its address and title behind two
    bars, outside the table; a section address beside a cell bar is refused anywhere."""
    with tempfile.TemporaryDirectory() as d:
        root = make_repo(d)
        assert run(root, "--seed").returncode == 0
        (root / TRACK).write_text("# Track\n\n| Done | Section | Deliverable |\n| :--: | --- | --- |\n"
                                  f"| [ ] | `D01 T01 {S}1` | x |\n\n `D01 T01 {S}2` | y |\n")
        r = run(root, "--sync")
        assert r.returncode != 0 and "cannot read" in r.stderr, r.stderr


def test_a_phase_heading_with_extra_spaces_is_the_same_phase_to_writer_and_reader():
    """Redesign pass 5: the reader uses the writer's grammar (track_grammar), so Markdown whitespace in a heading
    never moves rows to another phase on one side only."""
    spec = importlib.util.spec_from_file_location("todo_plan_grammar", SCRIPT)
    plan = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(plan)
    text = (f"## 3.  Phase\n\n| Done | Section | Deliverable |\n| :--: | --- | --- |\n| [ ] | `D01 T01 {S}1` | x |\n"
            f"\n##  7. Later\n\n| Done | Section | Deliverable |\n| :--: | --- | --- |\n| [ ] | `D01 T01 {S}2` | y |\n")
    phases, bad = plan.track_grammar(text)
    assert not bad and phases == {3: [f"D01 T01 {S}1"], 7: [f"D01 T01 {S}2"]}


def test_a_phase_heading_carries_nothing_of_a_row_and_may_be_indented():
    """Redesign pass 6: a row joined to its phase heading is refused; a heading indented up to three spaces is the
    same phase; a heading that looks like a phase but is not one is refused."""
    spec = importlib.util.spec_from_file_location("todo_plan_heading", SCRIPT)
    plan = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(plan)
    table = "| Done | Section | Deliverable |\n| :--: | --- | --- |\n"
    joined = f"## 3. Phase | [ ] | `D01 T01 {S}1` | x |\n\n" + table + f"| [ ] | `D01 T01 {S}2` | y |\n"
    assert plan.track_grammar(joined)[1]
    indented = f"## 7. Seven\n\n{table}| [ ] | `D01 T01 {S}1` | x |\n\n   ## 8. Eight\n\n{table}| [ ] | `D01 T01 {S}2` | y |\n"
    phases, bad = plan.track_grammar(indented)
    assert not bad and phases == {7: [f"D01 T01 {S}1"], 8: [f"D01 T01 {S}2"]}
    assert plan.track_grammar(f"###8. Not a phase\n\n{table}| [ ] | `D01 T01 {S}2` | y |\n")[1]
    assert plan.track_grammar(f"## 8 No dot\n\n{table}| [ ] | `D01 T01 {S}2` | y |\n")[1]   # redesign pass 7

