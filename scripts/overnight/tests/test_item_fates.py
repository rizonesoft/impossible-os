#!/usr/bin/env python3
"""Every roadmap item that stops being open work is noticed, whatever way it left, and a doubt or a silence is told."""
import json
import pathlib
import subprocess
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
import item_fates as fates  # noqa: E402

S = chr(0xA7)
STAMPS = "> **Verified:** 2026-12-01 | commit `abc` | 1/1 items | build OK\n> **Quality reviewed:** 2026-12-01 | Codex | 0 open\n"
OWNER = "- [ ] `save_all()` writes every hive"


class Repo:
    def __init__(self, root):
        self.root = root
        (root / "todo/01-a").mkdir(parents=True)
        (root / "src/test").mkdir(parents=True)
        self.git("init", "-q")
        self.roadmap("- [ ] seed")
        self.commit()

    def git(self, *args):
        return subprocess.run(["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@t", *args], check=True,
                              capture_output=True, text=True).stdout.strip()

    def roadmap(self, body, box=" ", owner=OWNER, stamps=""):
        rows = f"| 💎 | 1 | {S}1 | one | -- | [{box}] |\n| 💎 | 2 | {S}2 | two | -- | [ ] |\n"
        (self.root / "todo/01-a/TODO-01-x.md").write_text(
            f"# T\n\n## Implementation Order\n\n| P | O | S | D | N | St |\n| - | - | - | - | - | - |\n{rows}\n---\n\n"
            f"## 1. One\n\n{body}\n\n{stamps}\n---\n\n## 2. Two\n\n{owner}\n", encoding="utf-8")

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", "x")
        return self.git("rev-parse", "HEAD")


@pytest.fixture
def repo(tmp_path):
    return Repo(tmp_path)


def between(repo, old_body, new_body, **new):
    repo.roadmap(old_body)
    old = repo.commit()
    repo.roadmap(new_body, **new)
    return [(one["fate"], one["text"].splitlines()[0]) for one in fates.fates(repo.root, old, repo.commit())]


def test_each_way_an_item_leaves_is_a_fate(repo):
    load = "- [ ] wire `load_hives()` into boot"
    closed = {"box": "x", "stamps": STAMPS}
    assert between(repo, load, "- [x] wire `load_hives()` into boot") == [("ticked", "wire `load_hives()` into boot")]
    assert between(repo, load, "- [x] `load_hives()` wired into boot: hives load") == [("ticked", "wire `load_hives()` into boot")]
    assert between(repo, load, "- [ ] something else entirely") == [("gone", "wire `load_hives()` into boot")]
    assert [f for f, _ in between(repo, load, f"- [/] wire `load_hives()` into boot -> {S}2", **closed)] == ["handed"]
    assert [f for f, _ in between(repo, load, "- [/] wire `load_hives()` into boot (Needs: bare-metal)", **closed)] == ["excused"]


def test_an_item_still_open_or_only_reworded_is_not_a_fate(repo):
    assert between(repo, "- [ ] wire `load_hives()` into boot", "- [ ] wire `load_hives()` into the boot path") == []


def test_a_twin_or_a_neighbour_that_reads_alike_hides_nothing(repo):
    two = "- [ ] Wire `load_hives()` into boot\n- [ ] Wire `save_hives()` into boot"
    assert [f for f, _ in between(repo, two, two.replace("[ ]", "[x]", 1))] == ["ticked"]
    twin = {"owner": "- [ ] the same words"}
    repo.roadmap("- [ ] the same words", **twin)
    old = repo.commit()
    repo.roadmap("- [x] the same words", **twin)
    assert [one["fate"] for one in fates.fates(repo.root, old, repo.commit())] == ["ticked"]


def test_a_section_that_closes_over_an_item_with_no_owner_is_told(repo):
    said = between(repo, "- [ ] wire it", "- [ ] wire it", box="x", stamps=STAMPS)
    assert said == [("handed", "wire it")]


def test_an_item_that_keeps_its_first_line_and_loses_part_of_its_work_is_told(repo):
    whole = "- [ ] Secure one-shot deletion of the value\n  - then drop the persistence gate in the entropy registry"
    assert between(repo, whole, whole.splitlines()[0]) == [("reworded", "Secure one-shot deletion of the value")]


def test_an_unchanged_item_is_read_again_when_the_owner_it_names_closes(repo):
    other = repo.root / "todo/01-a/TODO-02-y.md"
    repo.roadmap("- [ ] the work")
    other.write_text((repo.root / "todo/01-a/TODO-01-x.md").read_text().replace("[ ] |", "[x] |", 1).replace(
        "- [ ] the work", f"- [/] wire it -> 01-a/TODO-01-x.md {S}1, then {S}2\n\n{STAMPS}"))
    old = repo.commit()
    repo.roadmap("- [x] the work", box="x", stamps=STAMPS)
    said = [(one["file"][-12:], one["fate"], one["now"].splitlines()[0]) for one in fates.fates(repo.root, old, repo.commit())]
    assert ("TODO-02-y.md", "handed", "todo/01-a/TODO-01-x.md section 2:") in said


def test_without_an_approved_replay_nothing_passes_in_silence(repo, capsys, monkeypatch):
    repo.roadmap("- [ ] alpha")
    old = repo.commit()
    repo.roadmap("- [x] alpha")
    monkeypatch.setattr(fates.mechanics, "may_act", lambda *a, **k: False)
    fates.report(repo.root, old, repo.commit(), None, lambda *a, **k: {"items": [{"n": 1, "verdict": "holds", "why": "y", "look": []}]})
    assert "not judged" in capsys.readouterr().out


def test_an_item_filed_and_ticked_between_the_two_commits_is_seen(repo):
    old = repo.commit()
    repo.roadmap("- [ ] seed\n- [ ] the flush loses a write")
    repo.commit()
    repo.roadmap("- [ ] seed\n- [x] the flush loses a write")
    assert [one["fate"] for one in fates.fates(repo.root, old, repo.commit())] == ["ticked"]


def test_the_tree_tells_a_function_only_tests_use_from_one_in_use(repo):
    (repo.root / "src/reg.c").write_text("int load_hives(void) { return 0; }\n")
    (repo.root / "src/test/test_reg.c").write_text("load_hives();\n")
    said = fates.where(repo.root, repo.commit(), "wire `load_hives()` and `never_written()`")
    assert "load_hives: 1 product line(s), 1 test line(s)" in said and "never_written: 0 product line(s)" in said


def test_the_website_and_its_facts_count_as_the_product(repo):
    """2026-12-24: an address in project.json and gh-pages was called missing, since only its test was looked at."""
    (repo.root / "gh-pages").mkdir()
    for name, text in (("project.json", '{"brand_url": "https://brand.example.invalid"}'),
                       ("gh-pages/index.html", '<a href="{{brand_url}}/">Brand</a>'), ("README.md", "`brand_url`")):
        (repo.root / name).write_text(text + "\n")
    assert "brand_url: 3 product line(s), 0 test line(s)" in fates.where(repo.root, repo.commit(), "`brand_url` in the site")


def test_a_doubt_and_a_silence_are_told_and_what_holds_is_not(repo, capsys, monkeypatch):
    repo.roadmap("- [ ] alpha `one_thing`\n- [ ] beta `two_thing`")
    old = repo.commit()
    repo.roadmap("- [x] alpha `one_thing`\n- [x] beta `two_thing`")
    new = repo.commit()
    monkeypatch.setattr(fates.mechanics, "may_act", lambda *a, **k: True)
    monkeypatch.setattr(fates.mechanics, "decide", lambda *a, **k: True)

    def ask(use, question, evidence, schema, accept=None, **_):
        answer = {"items": [{"n": 1, "verdict": "holds", "why": "shown", "look": []}, {"n": 2, "verdict": "doubt", "why": "no caller", "look": []}]}
        assert accept(answer) and not accept({"items": answer["items"][:1]})
        return answer
    fates.report(repo.root, old, new, repo.root, ask)
    out = capsys.readouterr().out
    assert out.count("ALERT") == 1 and "beta" in out and "no caller" in out
    told = (repo.root / "alerts.log").read_text()
    assert told.count("ALERT item doubtful") == 1 and told[26:].startswith("ALERT")        # check.sh shows a line from its 27th character
    assert [json.loads(line)["verdict"] for line in (repo.root / "item-fates.jsonl").read_text().splitlines()] == ["holds", "doubt"]
    fates.report(repo.root, old, new, None, lambda *a, **k: None)
    assert capsys.readouterr().out.count("ALERT item not judged") == 2


def test_more_evidence_than_the_judge_takes_is_asked_in_parts(repo, monkeypatch):
    items = [{"file": "todo/a.md", "n": 1, "fate": "handed", "text": f"item {i}", "now": "x" * 5000} for i in range(6)]
    monkeypatch.setattr(fates, "ROOM", 12000)
    sizes = []

    def ask(use, question, evidence, schema, **_):
        sizes.append(sum(len(e["text"]) for e in evidence))
        return {"items": [{"n": i, "verdict": "holds", "why": "y", "look": []} for i in range(1, 1 + sum(e["source"].startswith("item ") for e in evidence))]}
    head = repo.commit()
    assert all(one["verdict"] == "holds" for one in fates.judge(repo.root, head, head, items, ask))
    assert len(sizes) == 3 and max(sizes) <= 12000


def test_a_doubt_gets_one_more_look_at_the_code_it_names(repo):
    (repo.root / "src/reg.c").write_text("int load_hives(void)\n{\n    return 42;\n}\n")
    head, seen = repo.commit(), []

    def ask(use, question, evidence, schema, **_):
        seen.append("\n".join(e["text"] for e in evidence))
        found = "return 42" in seen[-1]
        return {"items": [{"n": 1, "verdict": "holds" if found else "doubt", "why": "x", "look": [] if found else ["load_hives()", "; rm"]}]}
    one = {"file": "todo/a.md", "n": 1, "fate": "ticked", "text": "hives load", "now": ""}
    assert fates.judge(repo.root, head, head, [one], ask)[0]["verdict"] == "holds" and len(seen) == 2


def test_a_question_that_began_is_not_cut_and_none_begins_late(repo):
    calls = []

    def ask(*_a, **k):
        calls.append(k.get("deadline"))
        return {"items": [{"n": 1, "verdict": "holds", "why": "y", "look": []}]}
    one, head = {"file": "todo/a.md", "n": 1, "fate": "ticked", "text": "x", "now": ""}, repo.commit()
    assert fates.judge(repo.root, head, head, [dict(one)], ask, fates.time.monotonic() + 60)[0]["verdict"] == "holds" and calls == [None]
    assert fates.judge(repo.root, head, head, [dict(one)], ask, fates.time.monotonic() - 1)[0]["verdict"] is None and len(calls) == 1


def test_the_code_shown_is_the_function_itself_whatever_follows_its_name(repo):
    (repo.root / "src/reg.h").write_text("long RegMake(HKEY h);\n")
    (repo.root / "src/reg.c").write_text("long RegMake(HKEY h, int x)\n{\n    flags = reg_enter();\n    return 0;\n}\n")
    assert "reg_enter" in fates.code(repo.root, repo.commit(), ["RegMake"])


def test_the_mark_moves_only_after_a_whole_run(repo, monkeypatch):
    state, old = repo.root / "state", repo.commit()
    state.mkdir()
    repo.git("update-ref", "refs/remotes/origin/main", old)
    run = ["--root", str(repo.root), "--since-last", "--state", str(state)]
    assert fates.main(run) == 0 and (state / "item-fates.last").read_text().strip() == old
    repo.git("update-ref", "refs/remotes/origin/main", repo.commit() if repo.roadmap("- [x] seed") is None else old)

    def broken(*_a, **_k):
        raise RuntimeError("stopped")
    monkeypatch.setattr(fates, "report", broken)
    with pytest.raises(RuntimeError):
        fates.main(run)
    assert (state / "item-fates.last").read_text().strip() == old
    first = repo.git("rev-parse", "origin/main")
    repo.git("update-ref", "refs/remotes/origin/main", repo.commit())
    monkeypatch.setattr(fates, "STEP", 1)
    monkeypatch.setattr(fates, "report", lambda *a: None)
    fates.main(run)
    assert (state / "item-fates.last").read_text().strip() == first        # a step of the backlog, and it is kept


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
