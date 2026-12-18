"""scripts/deferral_owners.py: an unfinished item in a closed section names work that is still open."""
import pathlib
import subprocess
import sys

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]))
import deferral_owners as own  # noqa: E402

S, T = chr(0xA7), "T"
STAMPS = "\n> **Verified:** 2026-12-01 | commit `abc`\n> **Quality reviewed:** 2026-12-01 | Astra\n"


class Tree:
    def __init__(self, root):
        self.root = root
        (root / "todo/01-a").mkdir(parents=True)
        self.write("TODO-02-owner.md", {4: (" ", "- [ ] the work itself", "")})

    def write(self, name, sections):
        rows = "".join(f"| x | {n} | s{n} | -- | [{mark}] |\n" for n, (mark, _, _) in sections.items())
        body = "".join(f"\n## {n}. S{n}\n\n{items}\n{end}" for n, (_, items, end) in sections.items())
        (self.root / "todo/01-a" / name).write_text(
            f"# T\n\n| S | Order | Deliverable | Depends On | Status |\n| - | - | - | - | - |\n{rows}{body}")

    def closed(self, item, note=""):
        self.write("TODO-01-x.md", {1: ("x", item, STAMPS + note)})
        return [text for *_, text in own.unowned(self.root)]


@pytest.fixture
def tree(tmp_path):
    return Tree(tmp_path)


def test_an_item_nobody_open_owns_is_named(tree):
    assert tree.closed("- [/] load the saved settings at boot") == ["load the saved settings at boot"]
    assert tree.closed("- [ ] load them\n", "> **Deferred:** [M] later\n") == ["load them"]   # the older check skips these
    assert tree.closed("- [x] done\n- [/] Commit: `x`") == []


def test_an_open_section_owns_it_until_that_section_closes(tree):
    item = f"- [/] load them -> XREF: 01-a/TODO-02-owner.md {S}4"
    assert tree.closed(item) == []
    tree.write("TODO-02-owner.md", {4: ("x", "- [x] the work itself", STAMPS)})
    assert len(tree.closed(item)) == 1                                        # named in the commit that closes the owner


def test_the_owner_may_stand_on_a_following_line_or_in_the_sections_stamp(tree):
    assert tree.closed(f"- [/] load them\n  - blocked on 01-a/TODO-02-owner.md {S}4") == []
    assert tree.closed(f"- [/] load them\n  it waits for 01-a/TODO-02-owner.md {S}4") == []
    assert tree.closed("- [/] load them", f"> **Deferred:** [M] -> XREF: 01-a/TODO-02-owner.md {S}4\n") == []


def test_a_section_sign_without_a_file_is_this_file_and_never_itself(tree):
    assert len(tree.closed(f"- [/] load them, see {S}1")) == 1
    tree.write("TODO-01-x.md", {1: ("x", f"- [/] load them -> {S}2", STAMPS), 2: (" ", "- [ ] it", "")})
    assert own.unowned(tree.root) == []


def test_a_bare_sign_in_the_stamp_means_its_own_file_whatever_the_item_names(tree):
    tree.write("TODO-02-owner.md", {4: (" ", "- [ ] the work itself", ""), 6: ("x", "- [x] it", STAMPS)})
    tree.write("TODO-01-x.md", {1: ("x", f"- [/] load them, after 01-a/TODO-02-owner.md {S}6", STAMPS + f"> **Deferred:** [M] see {S}4\n"),
                                4: ("x", "- [x] old", STAMPS)})
    assert len(own.unowned(tree.root)) == 1                # section 4 of this file is closed; the other file's is not meant


def test_the_plans_address_names_a_file(tree):
    assert tree.closed(f"- [/] load them -> D01 {T}02 {S}4") == []
    assert len(tree.closed(f"- [/] load them -> D01 {T}07 {S}4")) == 1


def test_a_need_is_an_owner_only_when_the_plan_knows_it(tree):
    assert tree.closed("- [/] measure it (Needs: bare-metal)") == []
    assert len(tree.closed("- [/] measure it (Needs: more time)")) == 1
    assert len(tree.closed("- [/] measure it (Needs: operator-decision)")) == 1


def test_the_baseline_passes_old_debt_takes_no_new_and_only_shrinks(tree, capsys):
    def git(*args):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(tree.root), *args],
                       check=True, capture_output=True, timeout=30)
    tree.closed("- [/] old")
    key = own.unowned(tree.root)[0][0]
    listed = tree.root / own.BASELINE
    listed.write_text(f"# c\n{key} x\n")
    git("init", "-q")
    git("add", "-A")
    git("commit", "-qm", "one")
    run = ["--root", str(tree.root)]
    assert own.main(run) == 0
    tree.closed("- [/] old\n- [/] new")
    assert own.main(run) == 1 and "new" in capsys.readouterr().out
    added = next(k for k, *_, text in own.unowned(tree.root) if text == "new")
    listed.write_text(f"# c\n{key} x\n{added} y\n")
    assert own.main(run) == 1 and "only shrinks" in capsys.readouterr().out
    listed.write_text(f"# c\n{key} x\n")
    git("add", "-A")
    tree.closed(f"- [/] old\n- [/] new -> 01-a/TODO-02-owner.md {S}4")        # fixed on disk, not in what is committed
    assert own.main(run) == 0 and own.main([*run, "--staged"]) == 1
    tree.closed("- [x] old")
    own.main([*run, "--shrink"])
    assert listed.read_text() == "# c\n"
    (tree.root / ".git/HEAD").write_text("broken\n")
    with pytest.raises(subprocess.CalledProcessError):
        own.main(run)                                      # no comparison is no verdict
