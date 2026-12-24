#!/usr/bin/env python3
"""scripts/imports.py: nothing that moved out of the roadmap can be forgotten."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import imports

FILE = "todo/11-apps/TODO-09-calculator.md"
MOVED, IMPORT = (f"{FILE} {imports.SIGN}{n}" for n in (1, 3))
TEXT = f"# T\n\n## Implementation Order\n\n| Step | Section | Dep | Status |\n| --- | --- | --- | --- |\n| 1 | Engine | {imports.SIGN}3 | [ ] |\n| 2 | Other | -- | [ ] |\n| 3 | Import | -- | [ ] |\n\n## 1. Engine\n\n**Moved:** calculator\n\n## 2. Other\n\ntext\n\n## 3. Import\n\n**Import:** calculator\n\n- [ ] x\n"
PLAN = f"| Done | Section |\n| :-: | --- |\n| [ ]  | `D{11} T{9:02} {imports.SIGN}3`  | Import | none | 1 |\n"


def written(path):
    """What a child wrote to path, or "" so far. The shell makes the file before it writes to it, so a file that
    exists can still be empty (CI, 2026-12-23: the pid read from one was "")."""
    try:
        return path.read_text(encoding="utf-8").strip()
    except FileNotFoundError:
        return ""


class Imports(unittest.TestCase):
    def setUp(self):
        # A hook exports variables that would point git at the repository running the hook.
        clean = {k: v for k, v in os.environ.items() if not k.startswith("GIT_") and k != "IMPOSSIBLE_REPOS"}
        patch = mock.patch.dict(os.environ, clean, clear=True)
        patch.start()
        self.addCleanup(patch.stop)
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name, "os")
        self.root.mkdir()
        self.start(self.root)
        self.ledger = {"schema": 1, "removed": [], "needs": [], "sources": {"calculator": {
            "repository": "Calculator", "from": ["engine", "engine.txt", "run.sh"], "kind": "app", "path": "src/apps/calculator", "section": IMPORT, "commit": None, "tree": None, "open": None}},
            "moved": [{"section": MOVED, "source": "calculator", "to": "Calculator: engine/"}]}
        self.write(FILE, TEXT)
        self.write("todo/implementation-plan.md", PLAN)
        self.save()
        self.commit()

    def start(self, root):
        self.git("init", "-q", root=root)
        self.git("config", "core.hooksPath", os.devnull, root=root)

    def git(self, *arguments, root=None):
        return subprocess.run(["git", "-C", str(root or self.root), "-c", "user.name=T", "-c", "user.email=t@example.invalid", *arguments],
                              capture_output=True, check=True, timeout=60).stdout.decode().strip()

    def write(self, path, text, root=None):
        path = (root or self.root) / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def save(self):
        self.write("todo/imports.json", json.dumps(self.ledger))

    def commit(self, root=None):
        self.git("add", "-A", root=root)
        self.git("commit", "-qm", "x", "--allow-empty", root=root)

    def faults(self):
        """What the check says about everything staged now."""
        self.git("add", "-A")
        return "\n".join(imports.check(self.root))

    def test_a_complete_ledger_passes(self):
        self.assertEqual(self.faults(), "")

    def test_each_side_is_missed(self):
        for old, new, said in (("**Import:** calculator", "", "does not carry the one line **Import:**"),
                               ("**Moved:** calculator", "", "does not carry the one line **Moved:**"),
                               ("## 1. Engine", "## 7. Engine", "keeps its address"),
                               ("## 3. Import", "## 8. Import", "is not a roadmap section"),
                               ("text", "**Moved:** calculator", "has no row"),
                               ("text", "**Moved:** new_app", "has no row"), ("text", "**Moved:**", "has no row"),
                               ("text", "**Import:** notepad", "has no source")):
            self.write(FILE, TEXT.replace(old, new, 1))
            self.assertIn(said, self.faults(), old)

    def test_a_mark_that_is_not_seen_is_not_a_mark(self):
        for hidden in ("```\n**Import:** calculator\n```", "<!--\n**Import:** calculator\n-->", " ## 9. Other\n\n**Import:** calculator"):
            self.write(FILE, TEXT.replace("**Import:** calculator", hidden))
            self.assertIn("does not carry the one line **Import:**", self.faults(), hidden)

    def test_a_section_number_of_three_digits_works(self):
        self.write(FILE, TEXT.replace("## 3. Import", "## 103. Import").replace(f"| Engine | {imports.SIGN}3 |", f"| Engine | {imports.SIGN}103 |"))
        self.ledger["sources"]["calculator"]["section"] = IMPORT[:-1] + "103"
        self.save()
        self.assertEqual(self.faults(), "")

    def drop(self):
        self.ledger["moved"] = []
        self.write(FILE, TEXT.replace("**Moved:** calculator", ""))
        self.save()

    def test_an_entry_cannot_leave_without_a_reason_also_once_committed(self):
        self.drop()
        self.assertIn("left todo/imports.json 1 time(s) and has 0 reason(s)", self.faults())
        self.commit()
        self.assertIn("left todo/imports.json 1 time(s) and has 0 reason(s)", self.faults())
        self.ledger["removed"] = [{"name": f"moved {MOVED}", "reason": "the owner dropped it"}]
        self.save()
        self.assertEqual(self.faults(), "")
        self.commit()
        self.ledger["removed"] = []
        self.save()
        self.assertIn("is kept for good", self.faults())

    def test_one_reason_excuses_one_removal(self):
        first = [dict(r) for r in self.ledger["moved"]]
        self.drop()
        self.ledger["removed"] = [{"name": f"moved {MOVED}", "reason": "one"}]
        self.save()
        self.commit()
        self.ledger["moved"] = first
        self.write(FILE, TEXT)
        self.save()
        self.commit()
        self.drop()
        self.assertIn("left todo/imports.json 2 time(s) and has 1 reason(s)", self.faults())
        self.ledger["removed"].append({"name": f"moved {MOVED}", "reason": "two"})
        self.save()
        self.assertEqual(self.faults(), "")

    def test_the_ledger_itself_cannot_vanish(self):
        (self.root / "todo/imports.json").unlink()
        self.assertIn("is missing", self.faults())
        self.commit()
        self.assertIn("is missing", self.faults())

    def test_a_ledger_that_was_deleted_and_put_back_still_owes_its_reasons(self):
        (self.root / "todo/imports.json").unlink()
        self.commit()
        self.save()
        self.assertIn("left todo/imports.json 1 time(s)", self.faults())

    def test_everything_is_read_from_one_tree(self):
        """A ledger staged while the check runs is not mixed with the older one."""
        self.git("add", "-A")
        real = imports.todo_fence.staged_docs

        def moved(root):
            answer = real(root)
            self.write("todo/imports.json", "{")
            self.git("add", "-A")
            return answer

        with mock.patch.object(imports.todo_fence, "staged_docs", moved):
            self.assertEqual(imports.check(self.root), [])
        self.assertNotEqual(self.faults(), "")

    def test_an_import_is_not_done_before_anything_arrived(self):
        for done in (PLAN.replace("[ ]", "[x]"), PLAN.replace("| [ ]  | ", "|[x]|")):
            self.assertNotEqual(done, PLAN)
            self.write("todo/implementation-plan.md", done)
            self.assertIn("is done, and nothing was imported", self.faults())

    def arrive(self):
        """The program's own repository, and its copy here, pinned."""
        repos = Path(self.temp.name, "repos")
        theirs = repos / "Calculator"
        theirs.mkdir(parents=True)
        self.start(theirs)
        for root, path in ((theirs, "."), (self.root, "src/apps/calculator")):
            self.write(f"{path}/engine/a.c", "int a;\n", root=root)
            self.write(f"{path}/run.sh", "#!/bin/sh\n", root=root)
            self.write(f"{path}/engine.txt", "git sorts it before engine/\n", root=root)
            (root / path / "run.sh").chmod(0o755)
            (root / path / "engine/alias.h").symlink_to("a.c")
        self.write("AGENTS.md", "not imported\n", root=theirs)
        self.commit(root=theirs)
        self.git("add", "-A")
        source = self.ledger["sources"]["calculator"]
        source["commit"] = self.git("rev-parse", "HEAD", root=theirs)
        source["tree"] = self.git("rev-parse", self.git("write-tree") + ":src/apps/calculator")
        self.save()
        return repos, source

    def test_files_without_a_pin_are_refused(self):
        self.write("src/apps/calculator/a.c", "int a;\n")
        self.assertIn("not imported yet", self.faults())

    def test_the_copy_has_the_tree_id_of_its_own_repository(self):
        repos, source = self.arrive()
        self.assertEqual(self.faults(), "")
        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos), "GIT_DIR": str(self.root / ".git")}):
            self.assertEqual("\n".join(imports.check(self.root)), "")
        self.commit()
        copy = self.root / "src/apps/calculator"
        for change in (lambda: (copy / "engine/a.c").write_text("int b;\n"), lambda: (copy / "new.c").write_text(""),
                       lambda: (copy / "engine/a.c").rename(copy / "engine/b.c"), lambda: (copy / "run.sh").chmod(0o644),
                       lambda: ((copy / "engine/alias.h").unlink(), (copy / "engine/alias.h").symlink_to("../run.sh"))):
            change()
            self.assertIn("is not the pinned copy", self.faults())
            self.git("reset", "-q", "--hard")
        self.assertEqual(self.faults(), "")

    def test_a_pin_that_is_not_where_the_copy_came_from_is_refused(self):
        repos, source = self.arrive()
        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos)}):
            good = source["commit"]
            theirs = repos / "Calculator"
            for wrong in ("a" * 40, "abc", self.git("rev-parse", "HEAD^{tree}", root=theirs)):
                source["commit"] = wrong
                self.save()
                self.assertNotEqual(self.faults(), "", wrong)
            source["commit"], source["repository"] = good, "Calculater"
            self.save()
            self.assertIn("a repository that is not there", self.faults())

    def test_a_bad_ledger_is_refused(self):
        good = json.dumps(self.ledger)
        for bad in ("{", "[]", good.replace('"schema": 1', '"schema": 2'), good.replace('"kind": "app", ', ""), good.replace('["engine", "engine.txt", "run.sh"]', "[]"),
                    good.replace('["engine", "engine.txt", "run.sh"]', '["engine", "engine"]'), good.replace('["engine", "engine.txt", "run.sh"]', '["../x"]'),
                    good.replace('"open": null', '"open": {}'), good.replace('"Calculator"', '" "', 1),
                    good.replace('"Calculator"', "3", 1), good.replace('"calculator": {', '"Cal c": {'), good.replace("src/apps/calculator", "../x"), good.replace("src/apps/calculator", ".git"),
                    good.replace('"Calculator"', '"../Calculator"', 1),
                    good.replace('"moved": [', '"moved": [1, '), good.replace('"removed": []', '"removed": [{"name": "x", "reason": " "}]')):
            self.assertNotEqual(bad, good)
            self.write("todo/imports.json", bad)
            self.assertNotEqual(self.faults(), "", bad)

    def test_a_name_that_is_not_text_does_not_stop_the_check(self):
        with open(os.fsencode(self.root / "todo") + b"/\xff.txt", "w"):
            pass
        self.assertEqual(self.faults(), "")

    def linked(self):
        """The same as arrive(), with a remote that pull and propose reach, and gh standing in."""
        repos, source = self.arrive()
        theirs, remotes = repos / "Calculator", Path(self.temp.name, "remotes")
        self.git("branch", "-M", "main", root=theirs)
        self.git("clone", "-q", "--bare", str(theirs), str(remotes / "Calculator.git"))
        self.git("remote", "add", "origin", str(remotes / "Calculator.git"), root=theirs)
        self.commit()
        self.calls, self.state, self.broken = [], {"state": "OPEN", "mergeCommit": None, "isCrossRepository": False, "commits": []}, False
        real = imports.outside

        def outside(*command, **more):
            if command[0] != "gh":
                return real(*command, **more)
            if command[2] == "create" and self.broken:
                raise SystemExit("imports: gh pr: no network")
            self.calls.append(command[1:3])
            if command[2] == "list":
                return "[]"
            return json.dumps(self.state) if command[2] == "view" else f"https://github.com/rizonesoft/Calculator/pull/{len(self.calls)}"

        identity = {f"GIT_{who}_{what}": value for who in ("AUTHOR", "COMMITTER") for what, value in (("NAME", "T"), ("EMAIL", "t@example.invalid"))}
        home = Path(self.temp.name, "home")
        home.mkdir()
        (home / ".gitconfig").write_text("[user]\nname = T\nemail = t@example.invalid\n")
        for patch in (mock.patch.object(imports, "outside", outside), mock.patch.dict(os.environ, {"IMPOSSIBLE_REMOTE": str(remotes), "HOME": str(home), **identity})):
            patch.start()
            self.addCleanup(patch.stop)
        return theirs, remotes / "Calculator.git"

    def now(self):
        return json.loads((self.root / "todo/imports.json").read_text())["sources"]["calculator"]

    def change(self, text):
        self.write("src/apps/calculator/engine/a.c", text)
        self.git("add", "-A")

    def test_a_change_here_is_proposed_there_and_comes_back(self):
        theirs, remote = self.linked()
        self.write("README.md", "newer\n", root=theirs)  # their main moved on meanwhile
        self.commit(root=theirs)
        self.git("push", "-q", "origin", "main", root=theirs)
        self.change("int changed;\n")
        self.assertIn("propose the change", self.faults())
        imports.propose(self.root, "calculator", "engine: changed here")
        self.assertEqual(self.faults(), "")
        branch = self.git("for-each-ref", "--format=%(refname)", "refs/heads/impossible-os", root=remote)
        self.assertEqual(self.git("show", f"{branch}:engine/a.c", root=remote), "int changed;")
        self.assertEqual(self.git("show", f"{branch}:AGENTS.md", root=remote), "not imported")
        self.assertEqual(self.git("diff", "--name-only", "main", branch, root=remote), "engine/a.c")
        self.commit()
        self.state["commits"] = [{"oid": self.git("rev-parse", branch, root=remote)}]
        with self.assertRaisesRegex(SystemExit, "drop its change"):
            imports.pull(self.root, "calculator", None)
        self.git("update-ref", "refs/heads/main", branch, root=remote)
        head = self.git("rev-parse", branch, root=remote)
        for commits, fork in (([{"oid": "a" * 40}], False), ([{"oid": head}], True)):
            self.state = {"state": "MERGED", "mergeCommit": {"oid": head}, "isCrossRepository": fork, "commits": commits}
            with self.assertRaisesRegex(SystemExit, "does not hold this change"):
                imports.pull(self.root, "calculator", None)
        self.state["isCrossRepository"] = False
        imports.pull(self.root, "calculator", None)
        self.assertEqual((self.now()["open"], self.now()["commit"]), (None, self.state["mergeCommit"]["oid"]))
        self.assertEqual(self.faults(), "")
        self.assertEqual((self.root / "src/apps/calculator/engine/a.c").read_text(), "int changed;\n")
        self.assertFalse((self.root / "src/apps/calculator/AGENTS.md").exists())

    def test_a_second_change_replaces_the_first_proposal(self):
        self.linked()
        self.change("int one;\n")
        imports.propose(self.root, "calculator", "one")
        self.change("int two;\n")
        self.assertIn("propose it again", self.faults())
        imports.propose(self.root, "calculator", "two")  # the first one is not known to be ours: it is left alone
        self.assertNotIn(("pr", "close"), self.calls)
        self.state["commits"] = [{"oid": self.now()["open"]["head"]}]
        self.change("int three;\n")
        imports.propose(self.root, "calculator", "three")
        self.assertEqual(self.calls[-1], ("pr", "close"))
        self.assertEqual(self.faults(), "")
        with self.assertRaisesRegex(SystemExit, "no new change"):
            imports.propose(self.root, "calculator", "again")

    def test_nothing_unstaged_or_unproposed_is_lost(self):
        self.linked()
        path = self.root / "src/apps/calculator/engine/a.c"
        path.write_text("int unstaged;\n")
        for command in (lambda: imports.pull(self.root, "calculator", None), lambda: imports.propose(self.root, "calculator", "x")):
            with self.assertRaisesRegex(SystemExit, "not staged"):
                command()
        self.git("add", "-A")
        with self.assertRaisesRegex(SystemExit, "was not proposed"):
            imports.pull(self.root, "calculator", None)
        self.git("reset", "-q", "--hard")
        for flag, back in (("--assume-unchanged", "--no-assume-unchanged"), ("--skip-worktree", "--no-skip-worktree")):
            self.git("update-index", flag, "src/apps/calculator/engine/a.c")
            path.write_text("int unseen;\n")
            with self.assertRaisesRegex(SystemExit, "not staged"):
                imports.pull(self.root, "calculator", None)
            self.assertEqual(path.read_text(), "int unseen;\n")
            self.git("update-index", back, "src/apps/calculator/engine/a.c")

    def test_a_pull_that_fails_leaves_everything_as_it_was(self):
        theirs, remote = self.linked()
        self.write("engine/a.c", "int newer;\n", root=theirs)
        self.commit(root=theirs)
        self.git("push", "-q", "origin", "main", root=theirs)
        with mock.patch.object(imports, "index", side_effect=OSError("planted")), self.assertRaises(OSError):
            imports.pull(self.root, "calculator", None)
        self.assertEqual(self.git("status", "--porcelain"), "")
        self.git("config", "filter.f.smudge", "false")
        self.git("config", "filter.f.clean", "cat")
        self.git("config", "filter.f.required", "true")
        (self.root / ".git/info/attributes").write_text("src/** filter=f\n")
        imports.pull(self.root, "calculator", None)  # a filter of this repository has no say
        self.assertEqual((self.root / "src/apps/calculator/engine/a.c").read_text(), "int newer;\n")
        self.assertEqual("\n".join(imports.check(self.root)), "")

    def test_a_conflict_proposes_nothing(self):
        theirs, remote = self.linked()
        self.write("engine/a.c", "int theirs;\n", root=theirs)
        self.commit(root=theirs)
        self.git("push", "-q", "origin", "main", root=theirs)
        self.change("int ours;\n")
        with self.assertRaises(SystemExit):
            imports.propose(self.root, "calculator", "x")
        self.assertIsNone(self.now()["open"])
        self.assertEqual(self.git("for-each-ref", "--format=%(refname)", "refs/heads/impossible-os", root=remote), "")

    def test_a_try_that_stopped_after_the_push_goes_on(self):
        theirs, remote = self.linked()
        self.change("int once;\n")
        self.broken = True
        with self.assertRaisesRegex(SystemExit, "no network"):
            imports.propose(self.root, "calculator", "x")
        self.assertIsNone(self.now()["open"])
        self.broken = False
        imports.propose(self.root, "calculator", "x")
        self.assertEqual(self.faults(), "")

    def test_a_folder_missing_on_either_side_proposes_nothing(self):
        theirs, remote = self.linked()
        self.git("rm", "-q", "src/apps/calculator/run.sh")
        with self.assertRaisesRegex(SystemExit, "run.sh is in the copy or under from"):
            imports.propose(self.root, "calculator", "x")
        self.assertEqual(self.git("for-each-ref", "--format=%(refname)", "refs/heads/impossible-os", root=remote), "")

    def test_attributes_neither_drop_nor_change_a_file(self):
        theirs, remote = self.linked()
        self.write(".gitattributes", "src/** text eol=crlf\n")
        self.git("add", ".gitattributes")
        self.git("commit", "-qm", "x")
        self.write("engine/.gitattributes", "hidden.c export-ignore\n", root=theirs)
        self.write("engine/hidden.c", "int hidden;\n", root=theirs)
        self.commit(root=theirs)
        self.git("push", "-q", "origin", "main", root=theirs)
        imports.pull(self.root, "calculator", None)
        self.assertEqual("\n".join(imports.check(self.root)), "")
        self.assertEqual(self.git("show", ":src/apps/calculator/engine/hidden.c"), "int hidden;")
        self.git("commit", "-qm", "x")
        blob = subprocess.run(["git", "-C", str(self.root), "hash-object", "-w", "--stdin"], input=b"int b;\n", capture_output=True, check=True).stdout.decode().strip()
        self.git("update-index", "--cacheinfo", f"100644,{blob},src/apps/calculator/engine/a.c")
        self.git("checkout", "-q", "--", "src")
        imports.propose(self.root, "calculator", "x")
        branch = self.git("for-each-ref", "--format=%(refname)", "refs/heads/impossible-os", root=remote)
        self.assertEqual(self.git("diff", "--name-only", "main", branch, root=remote), "engine/a.c")

    def test_a_staged_ledger_that_differs_from_the_file_is_not_overwritten(self):
        self.linked()
        self.ledger = json.loads((self.root / "todo/imports.json").read_text())
        text = (self.root / "todo/imports.json").read_text()
        self.write("todo/imports.json", text.replace('"kind": "app"', '"kind": "part"'))
        self.git("add", "-A")
        self.write("todo/imports.json", text)
        with self.assertRaisesRegex(SystemExit, "not staged"):
            imports.pull(self.root, "calculator", None)

    def test_a_hook_names_this_repository_and_not_the_other(self):
        theirs, remote = self.linked()
        self.write("engine/new.c", "int n;\n", root=theirs)
        self.commit(root=theirs)
        self.git("push", "-q", "origin", "main", root=theirs)
        with mock.patch.dict(os.environ, {"GIT_DIR": str(self.root / ".git"), "GIT_WORK_TREE": str(self.root)}):
            imports.pull(self.root, "calculator", None)
        self.assertTrue((self.root / "src/apps/calculator/engine/new.c").is_file())

    def test_a_pin_without_its_tree_is_refused_also_with_an_open_change(self):
        self.linked()
        self.change("int a1;\n")
        imports.propose(self.root, "calculator", "x")
        self.ledger = json.loads((self.root / "todo/imports.json").read_text())
        self.ledger["sources"]["calculator"]["tree"] = None
        self.save()
        self.assertIn("are not full hashes", self.faults())

    def test_a_moved_section_waits_for_its_import(self):
        self.write(FILE, TEXT.replace(f"| Engine | {imports.SIGN}3 |", "| Engine | -- |"))
        self.assertIn("does not depend on its import", self.faults())
        self.write(FILE, TEXT)
        row = PLAN.splitlines()[2].replace(f"{imports.SIGN}3", f"{imports.SIGN}1").replace("[ ]", "[x]")
        self.write("todo/implementation-plan.md", PLAN + row + "\n")
        self.assertIn("is done in the plan, and its import", self.faults())

    def test_what_is_new_at_the_top_of_a_repository_is_not_left_out_unseen(self):
        theirs, remote = self.linked()
        for name, said in (("todo", None), ("levels", "levels is new in Calculator")):
            self.write(f"{name}/x", "x", root=theirs)
            self.commit(root=theirs)
            self.git("push", "-q", "origin", "main", root=theirs)
            if said:
                with self.assertRaisesRegex(SystemExit, said):
                    imports.pull(self.root, "calculator", None)
            else:
                imports.pull(self.root, "calculator", None)

    def test_a_need_and_its_section_are_never_without_each_other(self):
        self.ledger["needs"] = [{"id": "calculator-sound", "source": "calculator", "what": "a sound", "section": f"{FILE} {imports.SIGN}2"}]
        self.save()
        self.assertIn("does not carry the line **Need:** calculator-sound", self.faults())
        self.write(FILE, TEXT.replace("text", "**Need:** calculator-sound"))
        self.assertEqual(self.faults(), "")
        self.commit()
        self.ledger["needs"] = []
        self.save()
        self.assertIn("**Need:** calculator-sound has no row", self.faults())
        self.write(FILE, TEXT)
        self.assertIn("need calculator-sound left todo/imports.json", self.faults())

    def test_what_a_program_declares_and_nobody_builds_is_named(self):
        repos, source = self.arrive()
        for name in ("Calculator", "ImpossibleSDK"):
            (repos / name).mkdir(exist_ok=True)
        self.start(repos / "ImpossibleSDK")
        self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["FunctionNamedHere", "FunctionOfNobody"]}}]}), root=repos / "ImpossibleSDK")
        self.commit(root=repos / "ImpossibleSDK")
        self.write("app.json", json.dumps({"needs": [{"id": "calculator-sound", "what": "a sound"}]}), root=repos / "Calculator")
        self.ledger["sources"]["impossible-sdk"] = {**self.ledger["sources"]["calculator"], "repository": "ImpossibleSDK", "kind": "part", "path": "src/libs/sdk", "commit": None, "tree": None, "section": f"{FILE} {imports.SIGN}2"}
        tier = {"id": "impossible-sdk-tier-1", "source": "impossible-sdk", "what": "tier 1", "section": f"{imports.NEEDS} {imports.SIGN}1"}
        self.ledger["needs"] = [tier]
        self.save()
        self.write(FILE, TEXT.replace("text", "FunctionOfNobody in prose answers nothing"))
        self.write(imports.NEEDS, "# T\n\n## 1. One\n\n**Need:** impossible-sdk-tier-1\n\n- [ ] `kernel32.dll`: `FunctionNamedHere`\n- [ ] `user32.dll`: `FunctionOfNobody`\n```\n- [ ] `kernel32.dll`: `FunctionOfNobody`\n```\n\n## 2. Another tier\n\n- [ ] `kernel32.dll`: `FunctionOfNobody`\n")
        self.git("add", "-A")
        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos)}):
            # The program's need is not committed there yet.
            self.assertEqual(imports.wanted(self.root), ["impossible-sdk needs 1 more Windows function(s) of tier 1: FunctionOfNobody"])
            self.commit(root=repos / "Calculator")
            self.assertIn("calculator needs a sound (calculator-sound)", imports.wanted(self.root))
            self.write(imports.NEEDS, "# T\n\n## Implementation Order\n\n| a | Order | Deliverable | Depends On | Status |\n| --- | --- | --- | --- | --- |\n| x | 1 | " + imports.SIGN + "1 one | -- | [ ] |\n\n---\n\n## 1. One\n\n```\n**Release:** 1\n```\n\n**Release:**  later\n\n**Need:** impossible-sdk-tier-1\n\n- [ ] `kernel32.dll`: `FunctionNamedHere`\n\n---\n\n## Verification\n")
            self.write(FILE, TEXT.replace("text", "**Import:** impossible-sdk"))
            self.save()
            with self.assertRaisesRegex(SystemExit, "not staged"):
                imports.file_needs(self.root)
            self.git("add", "-A")
            imports.file_needs(self.root)
            self.assertEqual(imports.wanted(self.root), [])
            self.assertEqual(self.faults(), "")
            text = (self.root / imports.NEEDS).read_text()
            rows = [line for line in text.split("\n") if line.startswith("| ")][2:]
            self.assertEqual([r.split("|")[2].strip() for r in rows], ["1", "2", "3"])
            self.assertIn(f"| {imports.SIGN}3, -- |", rows[0])  # the tier waits for what was added to it
            self.assertIn("`TODO-08`", rows[2])
            self.assertIn("- [ ] `FunctionOfNobody` of `kernel32.dll` acts as on Windows", text)
            self.assertEqual(text.count("Name what it stands on"), 2)
            due = [b for b in text.split("\n") if b.startswith("**Release:**")]
            self.assertEqual(due, ["**Release:** 1", "**Release:**  later", "**Release:** 1", "**Release:** later"])  # an example, the tier, a program's own, as the tier
            self.assertLess(text.index("## 3. 1 more"), text.index("## Verification"))
            imports.file_needs(self.root)  # nothing new: nothing written
            self.assertEqual((self.root / imports.NEEDS).read_text(), text)
            for bad in ('{"needs": 7}', '{"needs": [{"id": "A b", "what": "a sound"}]}', '{"needs": [{"id": "a", "what": "two\\nlines"}]}'):
                self.write("app.json", bad, root=repos / "Calculator")
                self.commit(root=repos / "Calculator")
                with self.assertRaisesRegex(SystemExit, "cannot be read"):
                    imports.wanted(self.root)
        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos / "nowhere")}):
            self.assertEqual(imports.wanted(self.root), [])

    def test_a_checkout_named_apart_from_its_repository_is_found_by_its_origin(self):
        repos = Path(self.temp.name, "repos")
        for name, origin in (("SDK", "https://github.com/rizonesoft/ImpossibleSDK.git"), ("Calc", "git@github.com:rizonesoft/Calculator.git"),
                             ("Fork", "https://github.com/someone/Notepad.git"), ("Old", "https://github.com/rizonesoft/Notepad-old.git")):
            (repos / name).mkdir(parents=True)
            self.start(repos / name)
            self.git("remote", "add", "origin", origin, root=repos / name)
        self.assertEqual(imports.checkout(repos, "ImpossibleSDK"), repos / "SDK")
        self.assertEqual(imports.checkout(repos, "Calculator"), repos / "Calc")
        self.assertFalse(imports.checkout(repos, "Notepad").exists(), "another owner's repository or a longer name is not it")
        for name, origin in (("Elsewhere", "https://gitlab.com/rizonesoft/Paint.git"), ("Lower", "https://github.com/rizonesoft/clock")):
            (repos / name).mkdir()
            self.start(repos / name)
            self.git("remote", "add", "origin", origin, root=repos / name)
        self.assertFalse(imports.checkout(repos, "Paint").exists(), "the same owner on another host is not it")
        self.assertEqual(imports.checkout(repos, "Clock"), repos / "Lower", "GitHub's names ignore case")
        (repos / "Locked").mkdir(mode=0)
        self.addCleanup((repos / "Locked").chmod, 0o755)
        self.assertEqual(imports.checkout(repos, "ImpossibleSDK"), repos / "SDK", "a folder it may not read is passed over")
        (repos / "ImpossibleSDK").mkdir()
        self.assertEqual(imports.checkout(repos, "ImpossibleSDK"), repos / "ImpossibleSDK", "the folder of its name comes first")
        (repos / "Calc2").mkdir()
        self.start(repos / "Calc2")
        self.git("remote", "add", "origin", "https://github.com/rizonesoft/Calculator", root=repos / "Calc2")
        self.assertFalse(imports.checkout(repos, "Calculator").exists(), "two checkouts of it are not guessed between")

    def test_the_repositories_beside_are_those_in_the_folder_this_checkout_sits_in(self):
        sdk = Path(self.temp.name, "SDK")
        sdk.mkdir()
        self.start(sdk)
        self.git("remote", "add", "origin", "https://github.com/rizonesoft/ImpossibleSDK.git", root=sdk)
        self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["FunctionOfNobody"]}}]}), root=sdk)
        self.commit(root=sdk)
        self.ledger["sources"]["impossible-sdk"] = {**self.ledger["sources"]["calculator"], "repository": "ImpossibleSDK", "kind": "part", "path": "src/libs/sdk", "commit": None, "tree": None, "section": f"{FILE} {imports.SIGN}2"}
        self.ledger["needs"] = [{"id": "impossible-sdk-tier-1", "source": "impossible-sdk", "what": "tier 1", "section": f"{imports.NEEDS} {imports.SIGN}1"}]
        self.save()
        self.write(imports.NEEDS, "# T\n\n## 1. One\n\n**Need:** impossible-sdk-tier-1\n")
        self.git("add", "-A")
        self.assertEqual(imports.wanted(self.root), ["impossible-sdk needs 1 more Windows function(s) of tier 1: FunctionOfNobody"])

    def test_a_new_function_is_planned_before_its_tier(self):
        row = {n: f"| [ ] | `D{10} T{13} {imports.SIGN}{n}` | x |" for n in (4, 7, 47)}
        for lines, then in (([row[4], row[47], row[7], "end"], [row[7], row[4], row[47], "end"]), ([row[7], row[4]], [row[7], row[4]]), ([row[4]], [row[4]])):
            self.assertEqual(imports.ahead("\n".join(lines), 7, 4).split("\n"), then)

    def test_a_false_proposal_is_refused(self):
        self.linked()
        self.change("int a1;\n")
        tree = self.git("rev-parse", self.git("write-tree") + ":src/apps/calculator")
        source = self.ledger["sources"]["calculator"]
        for proposal in ("https://github.com/rizonesoft/Notepad/pull/1", "https://github.com/rizonesoft/Calculator/pull/0", "later"):
            source["open"] = {"tree": tree, "proposal": proposal, "head": "a" * 40}
            self.save()
            self.assertIn("is not a pull request", self.faults(), proposal)
        source["open"] = {"tree": source["tree"], "proposal": "https://github.com/rizonesoft/Calculator/pull/1", "head": "a" * 40}
        self.save()
        self.git("checkout", "-q", "HEAD", "--", "src")
        self.assertIn("nothing is open", self.faults())

    def test_checkout_does_not_scan_system_tempdir(self):
        tmpdir = Path(tempfile.gettempdir()).resolve()
        called = []
        orig_iterdir = Path.iterdir

        def guard_iterdir(path_self):
            if path_self.resolve() == tmpdir:
                called.append(path_self)
            return orig_iterdir(path_self)

        Path.iterdir = guard_iterdir
        try:
            res = imports.checkout(tmpdir, "ImpossibleNonexistentRepoXYZ", allow_tempdir=False)
        finally:
            Path.iterdir = orig_iterdir
        self.assertEqual(called, [], "implicit checkout() must not scan the system tempdir")
        self.assertEqual(res, tmpdir / "ImpossibleNonexistentRepoXYZ")

    def test_checkout_prefers_primary_over_linked_worktree(self):
        repos = Path(self.temp.name, "repos-wt")
        sdk = repos / "SDK"
        sdk.mkdir(parents=True)
        self.start(sdk)
        self.git("remote", "add", "origin", "https://github.com/rizonesoft/ImpossibleSDK.git", root=sdk)
        self.write("abi/tiers.json", json.dumps({"tiers": []}), root=sdk)
        self.commit(root=sdk)
        wt = repos / "SDK-codex"
        self.git("worktree", "add", "--detach", "-q", str(wt), "HEAD", root=sdk)
        self.assertEqual(imports.checkout(repos, "ImpossibleSDK"), sdk)
        self.assertEqual(imports.find_checkouts(repos, "ImpossibleSDK", strict=True), [sdk])

        # Even if a linked worktree is literally named ImpossibleSDK, strict discovery prefers primary SDK.
        wt_named = repos / "ImpossibleSDK"
        self.git("worktree", "add", "--detach", "-q", str(wt_named), "HEAD", root=sdk)
        self.assertEqual(imports.find_checkouts(repos, "ImpossibleSDK", strict=True), [sdk])

        # A second independent clone is still reported as ambiguous under strict discovery.
        second = repos / "SDK-second"
        second.mkdir(parents=True)
        self.start(second)
        self.git("remote", "add", "origin", "https://github.com/rizonesoft/ImpossibleSDK.git", root=second)
        self.assertEqual(len(imports.find_checkouts(repos, "ImpossibleSDK", strict=True)), 2)

    def _run_check_42_block(self, repo_root: Path, env_extra: dict | None = None) -> subprocess.CompletedProcess:
        repo = Path(__file__).resolve().parents[2]
        text = (repo / "scripts" / "lint.sh").read_text(encoding="utf-8")
        start = text.index('if [ "${SKIP_LINT_IMPORTS:-0}" = "1" ]; then')
        block = text[start:text.index("\n# Check ", start)]
        block = block[:block.rindex("# ====")]
        script = (
            'set -euo pipefail\n'
            f'RED=""; YELLOW=""; NC=""; ERRORS=0; WARNINGS=0; REPO_ROOT="{repo_root}"\n'
            f'{block}\n'
            'echo "ERRORS=$ERRORS WARNINGS=$WARNINGS"\n'
        )
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        if env_extra:
            env.update(env_extra)
        return subprocess.run(["bash", "-c", script], cwd=repo_root, env=env, capture_output=True, text=True, timeout=60)

    def test_check_42_warns_on_unfiled_need_handles_large_output_and_errors_on_scan_failure(self):
        repo = Path(__file__).resolve().parents[2]
        # Copy real imports.py, todo_fence.py and cache_schema.py into the fixture repo so lint Check 42 runs the real scanner.
        for rel in ("scripts/imports.py", "scripts/todo_fence.py", "scripts/todo-graph/cache_schema.py"):
            self.write(rel, (repo / rel).read_text(encoding="utf-8"))
        repos = Path(self.temp.name, "repos-lint")
        sdk = repos / "SDK"
        sdk.mkdir(parents=True)
        self.start(sdk)
        self.git("remote", "add", "origin", "https://github.com/rizonesoft/ImpossibleSDK.git", root=sdk)
        self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["NewNeededFunc"]}}]}), root=sdk)
        self.commit(root=sdk)

        self.ledger["sources"]["impossible-sdk"] = {
            **self.ledger["sources"]["calculator"],
            "repository": "ImpossibleSDK",
            "kind": "part",
            "path": "src/libs/sdk",
            "commit": None,
            "tree": None,
            "section": f"{FILE} {imports.SIGN}2",
        }
        self.ledger["needs"] = [{"id": "impossible-sdk-tier-1", "source": "impossible-sdk", "what": "tier 1", "section": f"{imports.NEEDS} {imports.SIGN}1"}]
        self.write(FILE, TEXT.replace("text", "**Import:** impossible-sdk"))
        self.write(imports.NEEDS, "# T\n\n## 1. One\n\n**Need:** impossible-sdk-tier-1\n\n- [ ] `kernel32.dll`: `ExistingFunc`\n")
        self.save()
        self.commit()

        # 1. Unfiled SDK need warns and exits 0 (never blocks commits).
        res = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("ERRORS=0 WARNINGS=1", res.stdout, res.stdout + res.stderr)
        self.assertIn("NewNeededFunc", res.stdout)

        # 1b. Moving an SDK tier answer to another owning roadmap file still counts as answered (no duplicate filing).
        other_doc = "todo/10-platform-services/TODO-08-win32-api-surface.md"
        self.write(other_doc, "# Win32\n\n## 2. Core\n\n**Need:** impossible-sdk-tier-1-moved\n\n- [ ] `kernel32.dll`: `NewNeededFunc`\n")
        self.ledger["needs"].append({"id": "impossible-sdk-tier-1-moved", "source": "impossible-sdk", "what": "moved", "section": f"{other_doc} {imports.SIGN}2"})
        self.save()
        self.git("add", "-A")
        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos)}):
            self.assertEqual(imports.unanswered(self.root, sdk_only=True), [])
        self.ledger["needs"].pop()
        self.git("reset", "-q", "--hard", "HEAD")
        (self.root / other_doc).unlink(missing_ok=True)

        # 2. Malformed SDK tiers.json function shapes (null, int, str, non-.dll, .dll-as-fn, bad-id, RecursionError) exit 2.
        for bad_funcs in (
            {"kernel32.dll": None},
            {"kernel32.dll": [123]},
            {"kernel32.dll": "NewFunc"},
            {"notadll": ["Foo"]},
            {"kernel32.dll": ["Foo.dll"]},
            {"kernel32.dll": ["Bad`Name"]},
            {"kernel32.dll": ["Has Space"]},
        ):
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": bad_funcs}]}), root=sdk)
            self.commit(root=sdk)
            bad_tiers = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
            self.assertEqual(bad_tiers.returncode, 0, bad_tiers.stdout + bad_tiers.stderr)
            self.assertIn("ERRORS=1 WARNINGS=0", bad_tiers.stdout, f"{bad_funcs}: {bad_tiers.stdout}")
            self.assertIn("needs scan failed", bad_tiers.stdout)
        # Valid generated checklist item round-trips cleanly through functions_of.
        self.assertEqual(imports.functions_of("- [ ] `NewNeededFunc` of `kernel32.dll` acts as on Windows"), [("kernel32.dll", "NewNeededFunc")])
        # Deeply nested JSON triggers RecursionError -> must still exit 2 and trigger Check 42 error, not warning.
        self.write("abi/tiers.json", "[" * 1500 + "]" * 1500, root=sdk)
        self.commit(root=sdk)
        rec_res = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
        self.assertEqual(rec_res.returncode, 0, rec_res.stdout + rec_res.stderr)
        self.assertIn("ERRORS=1 WARNINGS=0", rec_res.stdout, rec_res.stdout + rec_res.stderr)
        self.assertIn("needs scan failed", rec_res.stdout)
        # Duplicate tier numbers must exit 2 and produce no staged filing.
        self.write("abi/tiers.json", json.dumps({"tiers": [
            {"tier": 1, "functions": {"kernel32.dll": ["DupTierFunc"]}},
            {"tier": 1, "functions": {"kernel32.dll": ["DupTierFunc"]}},
        ]}), root=sdk)
        self.commit(root=sdk)
        dup_res = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
        self.assertEqual(dup_res.returncode, 0, dup_res.stdout + dup_res.stderr)
        self.assertIn("ERRORS=1 WARNINGS=0", dup_res.stdout, dup_res.stdout + dup_res.stderr)
        self.assertIn("needs scan failed", dup_res.stdout)
        self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["NewNeededFunc"]}}]}), root=sdk)
        self.commit(root=sdk)
        good_sdk_sha = self.git("rev-parse", "HEAD", root=sdk)

        # 3. Missing program-needs roadmap fails with exit 2 instead of treating every SDK function as unanswered.
        self.git("rm", "-q", imports.NEEDS)
        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos)}):
            with self.assertRaisesRegex(SystemExit, "cannot be read"):
                imports.unanswered(self.root)
            self.commit()
            with self.assertRaisesRegex(SystemExit, "cannot be read"):
                imports.unanswered(self.root, ref="HEAD")
        self.write(imports.NEEDS, "# T\n\n## 1. One\n\n**Need:** impossible-sdk-tier-1\n\n- [ ] `kernel32.dll`: `ExistingFunc`\n")
        self.commit()

        # 4. Application-only need warns and directs callers to manual --file-needs; malformed app.json errors.
        calc = repos / "Calculator"
        calc.mkdir(parents=True)
        self.start(calc)
        self.write("app.json", json.dumps({"needs": [{"id": "calc-sound", "what": "calculator audio output"}]}), root=calc)
        self.commit(root=calc)
        app_res = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
        self.assertEqual(app_res.returncode, 0, app_res.stdout + app_res.stderr)
        self.assertIn("ERRORS=0 WARNINGS=1", app_res.stdout, app_res.stdout + app_res.stderr)
        self.assertIn("calc-sound", app_res.stdout)
        self.assertIn("for application needs", app_res.stdout)

        self.write("app.json", '{"needs": 7}', root=calc)
        self.commit(root=calc)
        bad_res = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
        self.assertEqual(bad_res.returncode, 0, bad_res.stdout + bad_res.stderr)
        self.assertIn("ERRORS=1 WARNINGS=0", bad_res.stdout, bad_res.stdout + bad_res.stderr)
        self.assertIn("needs scan failed", bad_res.stdout)
        # With IMPORTS_NEEDS_SDK_ONLY=1 and pinned IMPORTS_NEEDS_SDK_REF (used by the scheduled job's commit hook),
        # malformed sibling app.json does not break Check 42.
        scoped_res = self._run_check_42_block(self.root, {
            "IMPOSSIBLE_REPOS": str(repos),
            "IMPORTS_NEEDS_SDK_ONLY": "1",
            "IMPORTS_NEEDS_SDK_REF": good_sdk_sha,
        })
        self.assertEqual(scoped_res.returncode, 0, scoped_res.stdout + scoped_res.stderr)
        self.assertIn("ERRORS=0 WARNINGS=1", scoped_res.stdout, scoped_res.stdout + scoped_res.stderr)
        self.assertIn("NewNeededFunc", scoped_res.stdout)

        # 5. Large needs output (>128 KiB, exceeding Linux pipe buffer) under set -euo pipefail must not SIGPIPE.
        self.write("scripts/imports.py", (
            "import sys\n"
            "if '--needs' in sys.argv:\n"
            "    for i in range(1500):\n"
            "        print(f'imports: impossible-sdk needs function {i:04d} ' + 'x' * 120)\n"
            "    sys.exit(1)\n"
            "sys.exit(0)\n"
        ))
        self.commit()
        big_res = self._run_check_42_block(self.root, {"IMPOSSIBLE_REPOS": str(repos)})
        self.assertEqual(big_res.returncode, 0, big_res.stdout + big_res.stderr)
        self.assertIn("ERRORS=0 WARNINGS=1", big_res.stdout, big_res.stdout + big_res.stderr)

    def test_needs_job_fetches_sdk_remote_files_once_under_push_lock_and_rejects_bad_sdk(self):
        import fcntl
        import shutil
        import threading
        import time
        import imports_needs_job

        base = Path(self.temp.name, "job")
        # Bare OS origin + local OS clone (with repo-local Git identity so test never depends on host Git config).
        os_origin = base / "os-origin.git"
        self.git("init", "--bare", "-q", "-b", "main", str(os_origin))
        os_local = base / "OS"
        os_local.mkdir(parents=True)
        self.start(os_local)
        self.git("config", "user.name", "T", root=os_local)
        self.git("config", "user.email", "t@example.invalid", root=os_local)
        self.git("branch", "-M", "main", root=os_local)
        self.git("remote", "add", "origin", str(os_origin), root=os_local)

        # Bare SDK origin + primary SDK checkout (stays behind) + separate contributor clone that pushes new need.
        sdk_origin = base / "sdk-origin.git"
        self.git("init", "--bare", "-q", "-b", "main", str(sdk_origin))
        repos = base / "repos"
        sdk_local = repos / "ImpossibleSDK"
        sdk_local.mkdir(parents=True)
        self.start(sdk_local)
        self.git("branch", "-M", "main", root=sdk_local)
        self.git("remote", "add", "origin", str(sdk_origin), root=sdk_local)
        self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["OldFunc"]}}]}), root=sdk_local)
        self.commit(root=sdk_local)
        self.git("push", "-q", "origin", "main", root=sdk_local)
        sdk_old_head = self.git("rev-parse", "HEAD", root=sdk_local)

        # Seed OS repo with ledger, program-needs roadmap, and a minimal plan + sync stub so file_needs writes section + ledger + plan row.
        ledger = {
            "schema": 1,
            "removed": [],
            "moved": [],
            "needs": [{"id": "impossible-sdk-tier-1", "source": "impossible-sdk", "what": "tier 1", "section": f"{imports.NEEDS} {imports.SIGN}1"}],
            "sources": {
                "impossible-sdk": {
                    "repository": "ImpossibleSDK",
                    "from": ["abi"],
                    "kind": "part",
                    "path": "src/libs/sdk",
                    "section": f"{FILE} {imports.SIGN}2",
                    "commit": None,
                    "tree": None,
                    "open": None,
                }
            },
        }
        self.write(FILE, TEXT.replace("text", "**Import:** impossible-sdk"), root=os_local)
        self.write(imports.NEEDS, (
            "# Program Needs\n\n## Implementation Order\n\n"
            "| a | Order | Deliverable | Depends On | Status |\n"
            "| --- | --- | --- | --- | --- |\n"
            f"| x | 1 | {imports.SIGN}1 Tier 1 | -- | [ ] |\n\n"
            "---\n\n"
            "## 1. Tier 1\n\n"
            "**Need:** impossible-sdk-tier-1\n\n"
            "- [ ] `kernel32.dll`: `OldFunc`\n\n"
            "---\n\n"
            "## Verification\n"
        ), root=os_local)
        plan_token_prefix = "D" + "10 T" + "13"
        self.write(imports.PLAN, f"| Done | Section | Deliverable |\n| :-: | --- | --- |\n| [ ] | `{plan_token_prefix} {imports.SIGN}1` | Tier 1 |\n", root=os_local)
        self.write("todo/imports.json", json.dumps(ledger, indent=2) + "\n", root=os_local)
        self.write("scripts/format-md-tables.py", "import sys\n", root=os_local)
        self.write("scripts/todo-graph/build-and-validate.sh", "#!/bin/sh\nexit 0\n", root=os_local)
        self.write("scripts/todo-plan.py", (
            "from pathlib import Path\n"
            "import re\n"
            f"needs = Path('{imports.NEEDS}').read_text(encoding='utf-8')\n"
            f"plan_p = Path('{imports.PLAN}')\n"
            "plan = plan_p.read_text(encoding='utf-8')\n"
            "for m in re.finditer(r'^## (\\d+)\\. (.+)$', needs, re.M):\n"
            f"    tok = f'`{plan_token_prefix} {imports.SIGN}{{m[1]}}`'\n"
            "    if tok not in plan:\n"
            "        plan = plan.rstrip('\\n') + f'\\n| [ ] | {tok} | {m[2]} |\\n'\n"
            "plan_p.write_text(plan, encoding='utf-8')\n"
        ), root=os_local)
        self.commit(root=os_local)
        self.git("push", "-q", "origin", "main", root=os_local)
        os_before = self.git("rev-parse", "refs/heads/main", root=os_origin)

        # Create an unrelated worktree whose directory is temporarily missing to prove cleanup never prunes it.
        unrelated_wt = base / "unrelated-wt"
        self.git("worktree", "add", "--detach", "-q", str(unrelated_wt), "HEAD", root=os_local)
        shutil.rmtree(unrelated_wt)

        state_home = base / "state"
        push_lock = state_home / "impossible-os" / "lanes" / "bus" / "push.lock"
        isolated_env = {
            "XDG_STATE_HOME": str(state_home),
            "GIT_CONFIG_GLOBAL": os.devnull,
            "GIT_CONFIG_NOSYSTEM": "1",
        }
        job_args = [
            "--root", str(os_local),
            "--repos", str(repos),
            "--remote", "origin",
            "--branch", "main",
            "--sdk-remote", "origin",
            "--sdk-branch", "main",
        ]

        with mock.patch.dict(os.environ, isolated_env):
            # 1. Clean fast path must NOT acquire/create push.lock, and ignores unmerged sibling app branches.
            calc_branch = repos / "Calculator"
            calc_branch.mkdir(parents=True)
            self.start(calc_branch)
            self.git("checkout", "-qb", "feature/experimental-need", root=calc_branch)
            self.write("app.json", json.dumps({"needs": [{"id": "calc-experimental", "what": "an unmerged branch need"}]}), root=calc_branch)
            self.commit(root=calc_branch)
            self.assertEqual(imports_needs_job.main(job_args), 0)
            self.assertFalse(push_lock.exists())
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_before)

            # 2. Contributor pushes a new SDK function to sdk_origin while sdk_local's HEAD stays on sdk_old_head.
            sdk_contrib = base / "sdk-contrib"
            self.git("clone", "-q", str(sdk_origin), str(sdk_contrib))
            self.git("config", "core.hooksPath", os.devnull, root=sdk_contrib)
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["OldFunc", "FreshRemoteFunc"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)

            # 3. Competing instance holding single-instance lock exits 0 without filing.
            job_lock = os_local / ".git" / imports_needs_job.LOCK_NAME
            lfd = os.open(job_lock, os.O_RDWR | os.O_CREAT, 0o600)
            try:
                fcntl.flock(lfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                self.assertEqual(imports_needs_job.main(job_args), 0)
                self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_before)
            finally:
                os.close(lfd)

            # 4. Real run fetches SDK remote without moving local HEAD, files under push-lock, pushes to bare origin.
            self.assertEqual(imports_needs_job.main(job_args), 0)
            self.assertTrue(push_lock.exists())
            self.assertEqual(self.git("rev-parse", "HEAD", root=sdk_local), sdk_old_head)
            os_after1 = self.git("rev-parse", "refs/heads/main", root=os_origin)
            self.assertNotEqual(os_after1, os_before)
            pushed_needs = self.git("show", f"{os_after1}:{imports.NEEDS}", root=os_origin)
            pushed_ledger = json.loads(self.git("show", f"{os_after1}:{imports.LEDGER}", root=os_origin))
            pushed_plan = self.git("show", f"{os_after1}:{imports.PLAN}", root=os_origin)
            self.assertIn("`FreshRemoteFunc` of `kernel32.dll`", pushed_needs)
            self.assertTrue(any(r["id"] == "impossible-sdk-tier-1-freshremotefunc" for r in pushed_ledger["needs"]))
            self.assertIn(f"`{plan_token_prefix} {imports.SIGN}2`", pushed_plan)
            # Unrelated missing worktree must still be registered (never globally pruned).
            self.assertIn("unrelated-wt", self.git("worktree", "list", "--porcelain", root=os_local))

            # 5. Second run is a no-op (no duplicate filing, no second commit).
            self.assertEqual(imports_needs_job.main(job_args), 0)
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after1)

            # 6. Locked recheck: deterministic synchronization proving initial scan saw TransientFunc and entered
            #    push-lock wait before SDK reverted it; locked recheck refreshes SDK and makes NO commit.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["OldFunc", "FreshRemoteFunc", "TransientFunc"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            entered_push_lock = threading.Event()
            orig_run_group = imports_needs_job._run_group

            def spy_run_group(argv, **kwargs):
                if any(str(a).endswith("push_lock.py") for a in argv):
                    entered_push_lock.set()
                return orig_run_group(argv, **kwargs)

            pfd = os.open(push_lock, os.O_RDWR | os.O_CREAT, 0o600)
            fcntl.flock(pfd, fcntl.LOCK_EX)
            result = []
            try:
                def run_contended():
                    with mock.patch.object(imports_needs_job, "_run_group", side_effect=spy_run_group):
                        result.append(imports_needs_job.main(job_args))

                t = threading.Thread(target=run_contended)
                t.start()
                self.assertTrue(entered_push_lock.wait(timeout=15), "worker did not reach push-lock")
                # Revert the SDK need on sdk_origin while push.lock is held.
                self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["OldFunc", "FreshRemoteFunc"]}}]}), root=sdk_contrib)
                self.commit(root=sdk_contrib)
                self.git("push", "-q", "origin", "main", root=sdk_contrib)
            finally:
                os.close(pfd)
            t.join(timeout=30)
            self.assertFalse(t.is_alive(), "contended worker did not terminate")
            self.assertEqual(result, [0])
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after1)

            # 6b. Mixed-case DLL (KERNEL32.DLL) and colliding function names across two DLLs file cleanly without duplicate IDs.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            self.assertEqual(imports_needs_job.main(job_args), 0)
            os_after2 = self.git("rev-parse", "refs/heads/main", root=os_origin)
            self.assertNotEqual(os_after2, os_after1)
            # Second cycle with same mixed-case DLL must be a no-op (normalized lowercase match).
            self.assertEqual(imports_needs_job.main(job_args), 0)
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after2)
            # Now add SharedName in user32.dll: must allocate a unique ledger ID instead of colliding.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            self.assertEqual(imports_needs_job.main(job_args), 0)
            os_after3 = self.git("rev-parse", "refs/heads/main", root=os_origin)
            self.assertNotEqual(os_after3, os_after2)
            ledger3 = json.loads(self.git("show", f"{os_after3}:{imports.LEDGER}", root=os_origin))
            ids3 = [r["id"] for r in ledger3["needs"]]
            self.assertEqual(len(ids3), len(set(ids3)), f"duplicate ledger IDs: {ids3}")
            self.assertIn("impossible-sdk-tier-1-sharedname", ids3)
            self.assertIn("impossible-sdk-tier-1-sharedname-user32", ids3)

            # 6c. Failed commit hook and delayed push hook timeout clean up owned worktree, reap child group,
            #     preserve unrelated worktree, release locks, and allow subsequent retry to succeed.
            hooks_dir = base / "hooks"
            hooks_dir.mkdir()
            self.git("config", "core.hooksPath", str(hooks_dir), root=os_local)
            pre_commit = hooks_dir / "pre-commit"
            pre_commit.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
            pre_commit.chmod(0o755)
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            self.assertNotEqual(imports_needs_job.main(job_args), 0)
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after3)
            wt_list_after_commit_fail = self.git("worktree", "list", "--porcelain", root=os_local)
            self.assertNotIn("imports-needs-", wt_list_after_commit_fail)
            self.assertIn("unrelated-wt", wt_list_after_commit_fail)
            pre_commit.unlink()

            # Delayed pre-push hook that spawns a nested GNU timeout process group running a TERM-resistant sleeper:
            # dedicated short push timeout guarantees the hook runs, creates its nested-group child, and subreaper
            # supervisor cleanup kills the nested descendant before returning.
            pid_file = base / "hook-child.pid"
            pre_push = hooks_dir / "pre-push"
            pre_push.write_text(f"#!/bin/sh\ntimeout 30 sh -c \"trap '' TERM; echo \\$\\$ > '{pid_file}'; sleep 30\" &\nwait\n", encoding="utf-8")
            pre_push.chmod(0o755)
            with mock.patch.dict(os.environ, {"IMPORTS_NEEDS_PUSH_TIMEOUT": "1"}):
                self.assertNotEqual(imports_needs_job.main(job_args), 0)
            self.assertTrue(written(pid_file), "delayed pre-push hook did not execute")
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after3)
            wt_list_after_push_fail = self.git("worktree", "list", "--porcelain", root=os_local)
            self.assertNotIn("imports-needs-", wt_list_after_push_fail)
            self.assertIn("unrelated-wt", wt_list_after_push_fail)
            child_pid = int(pid_file.read_text(encoding="utf-8").strip())
            with self.assertRaises(ProcessLookupError):
                os.kill(child_pid, 0)
            pre_push.unlink()
            self.git("config", "core.hooksPath", os.devnull, root=os_local)

            # Oversized IMPORTS_NEEDS_LOCKED_BUDGET override is clamped to LOCKED_BUDGET (< push_lock.py PUSH_SECS).
            with mock.patch.dict(os.environ, {"IMPORTS_NEEDS_LOCKED_BUDGET": "9999"}):
                self.assertEqual(
                    imports_needs_job._timeout_from_env("IMPORTS_NEEDS_LOCKED_BUDGET", imports_needs_job.LOCKED_BUDGET, cap=float(imports_needs_job.LOCKED_BUDGET)),
                    float(imports_needs_job.LOCKED_BUDGET),
                )
            # Delayed discovery inside run_locked reduces the actual timeout passed to subsequent fetch.
            seen_fetch_timeouts = []

            def slow_find(*args, **kwargs):
                time.sleep(0.25)
                return [sdk_local]

            def capture_fetch(argv, **kwargs):
                seen_fetch_timeouts.append(kwargs.get("timeout"))
                raise SystemExit("needs-job: stop after capture")

            with mock.patch.object(imports_needs_job, "_verify_push_lock_held"), \
                 mock.patch.object(imports_needs_job, "_check_single_destination"), \
                 mock.patch.object(imports, "find_checkouts", side_effect=slow_find), \
                 mock.patch.object(imports_needs_job, "_run_group", side_effect=capture_fetch):
                with mock.patch.dict(os.environ, {"IMPORTS_NEEDS_LOCKED_BUDGET": "1.0"}):
                    with self.assertRaisesRegex(SystemExit, "stop after capture"):
                        imports_needs_job.run_locked(
                            os_local, repos_dir=repos, remote="origin", branch="main",
                            sdk_remote="origin", sdk_branch="main", sdk_ref=None, fetch=True, os_ref=None,
                        )
            self.assertEqual(len(seen_fetch_timeouts), 1)
            self.assertLess(seen_fetch_timeouts[0], 0.85)

            # Retry after clearing hooks succeeds cleanly, and publication imports.git() calls (diff + rev-parse)
            # stay bounded by IMPORTS_NEEDS_LOCKED_BUDGET rather than reverting to the 120s default.
            pub_git_timeouts: list[tuple[tuple[str, ...], float | None]] = []
            real_subproc_run = subprocess.run

            def spy_run(argv, *args, **kwargs):
                if isinstance(argv, (list, tuple)) and argv and argv[0] == "git" and "diff" in argv and "--cached" in argv:
                    pub_git_timeouts.append((tuple(argv[-3:]), kwargs.get("timeout")))
                elif isinstance(argv, (list, tuple)) and argv and argv[0] == "git" and "HEAD^{commit}" in argv:
                    pub_git_timeouts.append((tuple(argv[-3:]), kwargs.get("timeout")))
                return real_subproc_run(argv, *args, **kwargs)

            with mock.patch.dict(os.environ, {"IMPORTS_NEEDS_LOCKED_BUDGET": "45"}):
                with mock.patch.object(imports_needs_job, "_verify_push_lock_held"), \
                     mock.patch.object(imports.subprocess, "run", side_effect=spy_run):
                    self.assertEqual(
                        imports_needs_job.run_locked(
                            os_local, repos_dir=repos, remote="origin", branch="main",
                            sdk_remote="origin", sdk_branch="main", sdk_ref=None, fetch=True, os_ref=None,
                        ),
                        0,
                    )
            self.assertEqual(len(pub_git_timeouts), 2)
            for _cmd, seen_timeout in pub_git_timeouts:
                self.assertIsNotNone(seen_timeout)
                self.assertLessEqual(seen_timeout, 45.0)
            os_after4 = self.git("rev-parse", "refs/heads/main", root=os_origin)
            self.assertNotEqual(os_after4, os_after3)

            # Sub-100ms remaining budget refuses to run a supervised publication command past the absolute deadline.
            marker_file = base / "past-deadline.marker"
            with self.assertRaisesRegex(SystemExit, "timed out"):
                imports_needs_job._run_group(
                    [sys.executable, "-c", f"import time, pathlib; time.sleep(0.15); pathlib.Path({str(marker_file)!r}).write_text('ran')"],
                    timeout=0.01,
                    lock_bound=True,
                )
            self.assertFalse(marker_file.exists(), "supervised command ran past its sub-100ms deadline")

            # Scheduling/descriptor-discovery delay past the absolute locked deadline refuses to launch the command.
            late_marker = base / "late-launch.marker"
            real_extra_fds = imports_needs_job._inheritable_extra_fds

            def slow_extra_fds():
                time.sleep(0.25)
                return real_extra_fds()

            abs_deadline = time.monotonic() + 0.10
            with mock.patch.object(imports_needs_job, "_inheritable_extra_fds", side_effect=slow_extra_fds):
                with self.assertRaisesRegex(SystemExit, "timed out before launch"):
                    imports_needs_job._run_group(
                        [sys.executable, "-c", f"import pathlib; pathlib.Path({str(late_marker)!r}).write_text('ran')"],
                        timeout=1.0,
                        deadline=abs_deadline,
                        lock_bound=True,
                    )
            self.assertFalse(late_marker.exists(), "command launched after absolute locked deadline expired")

            # Expired locked deadline right after fetch still deletes the temporary private ref in finally.
            real_run_group = imports_needs_job._run_group

            def expire_after_fetch(argv, **kwargs):
                res = real_run_group(argv, **kwargs)
                imports._DEADLINE = time.monotonic() - 1.0
                return res

            with imports.with_deadline(time.monotonic() + 30.0):
                with mock.patch.object(imports_needs_job, "_run_group", side_effect=expire_after_fetch):
                    with self.assertRaisesRegex(SystemExit, "execution deadline expired"):
                        imports_needs_job._fetch_commit(os_local, "origin", "main", "expiretest", deadline=time.monotonic() + 30.0)
            leftover_refs = self.git("for-each-ref", "--format=%(refname)", "refs/impossible-os/needs-job/", root=os_local).strip()
            self.assertEqual(leftover_refs, "", f"temporary private ref leaked after deadline expiry: {leftover_refs}")

            # 6d. Distinct fetch and push URLs on the configured remote are refused before publication.
            other_origin = base / "other-origin.git"
            self.git("init", "--bare", "-q", "-b", "main", str(other_origin))
            self.git("remote", "set-url", "--push", "origin", str(other_origin), root=os_local)
            try:
                with self.assertRaisesRegex(SystemExit, "one identical fetch/push URL"):
                    imports_needs_job.main(job_args)
            finally:
                self.git("config", "--unset-all", "remote.origin.pushurl", root=os_local)

            # 6e. Relative remote URL (../os-origin.git) fetches and pushes to the same repo even though filing runs in /tmp.
            self.git("remote", "set-url", "origin", "../os-origin.git", root=os_local)
            try:
                self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
                self.commit(root=sdk_contrib)
                self.git("push", "-q", "origin", "main", root=sdk_contrib)
                self.assertEqual(imports_needs_job.main(job_args), 0)
                os_after5 = self.git("rev-parse", "refs/heads/main", root=os_origin)
                self.assertNotEqual(os_after5, os_after4)
                self.assertIn("`RelativeUrlFunc`", self.git("show", f"{os_after5}:{imports.NEEDS}", root=os_origin))
            finally:
                self.git("remote", "set-url", "origin", str(os_origin), root=os_local)

            # 6f. --no-fetch refuses publication when local HEAD is ahead of origin/main and a new SDK need exists.
            self.write("local-only.txt", "unpublished\n", root=os_local)
            self.commit(root=os_local)
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc", "OfflineBlockedFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_local)
            self.commit(root=sdk_local)
            with self.assertRaisesRegex(SystemExit, "--no-fetch refuses publication"):
                imports_needs_job.main(["--root", str(os_local), "--repos", str(repos), "--no-fetch"])
            self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after5)

            # 6g. Direct --locked invocation without holding push.lock is refused.
            with self.assertRaisesRegex(SystemExit, "--locked requires"):
                imports_needs_job.main([
                    "--locked", "--root", str(os_local), "--repos", str(repos),
                    "--remote", "origin", "--branch", "main", "--sdk-remote", "origin", "--sdk-branch", "main",
                ])

            # 6h. Killing the locked worker (launched via real push_lock.py) with SIGKILL during a delayed
            #     push terminates the Git/hook group, leaves origin/main unchanged, and the next cycle reclaims the
            #     abandoned worktree while preserving unrelated-wt.
            import signal
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc", "KillWorkerFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            kill_pid_file = base / "kill-hook-child.pid"
            worker_pid_file = base / "kill-worker.pid"
            pre_push = hooks_dir / "pre-push"
            pre_push.write_text(f"#!/bin/sh\ntimeout 30 sh -c \"trap '' TERM; echo \\$\\$ > '{kill_pid_file}'; sleep 30\" &\nwait\n", encoding="utf-8")
            pre_push.chmod(0o755)
            self.git("config", "core.hooksPath", str(hooks_dir), root=os_local)
            lock_script = Path(__file__).resolve().parents[1] / "push_lock.py"
            job_script = Path(__file__).resolve().parents[1] / "imports_needs_job.py"
            wrapper_code = (
                "import os, sys\n"
                f"open({str(worker_pid_file)!r}, 'w').write(str(os.getpid()))\n"
                f"sys.path.insert(0, {str(job_script.parent)!r})\n"
                "import imports_needs_job\n"
                "raise SystemExit(imports_needs_job.main(sys.argv[1:]))\n"
            )
            wrapper_proc = subprocess.Popen(
                [sys.executable, str(lock_script), "--",
                 sys.executable, "-c", wrapper_code, "--locked",
                 "--root", str(os_local), "--repos", str(repos), "--remote", "origin", "--branch", "main",
                 "--sdk-remote", "origin", "--sdk-branch", "main"],
                env={**os.environ, **isolated_env},
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            hook_child_pid = None
            try:
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline and not (written(kill_pid_file) and written(worker_pid_file)):
                    if wrapper_proc.poll() is not None:
                        break
                    time.sleep(0.05)
                self.assertTrue(written(kill_pid_file) and written(worker_pid_file), "locked worker did not reach pre-push hook")
                hook_child_pid = int(kill_pid_file.read_text(encoding="utf-8").strip())
                locked_worker_pid = int(worker_pid_file.read_text(encoding="utf-8").strip())
                os.kill(locked_worker_pid, signal.SIGKILL)
                wrapper_proc.wait(timeout=10)
                # Even with a nested GNU timeout process group running a TERM-resistant command, push.lock
                # stays in the surviving supervisor until _drain_descendants() kills and reaps every nested
                # descendant, then releases promptly; once push.lock is acquired, hook_child_pid is already dead.
                verify_fd = os.open(push_lock, os.O_RDWR | os.O_CREAT, 0o600)
                try:
                    lock_deadline = time.monotonic() + 2.0
                    while True:
                        try:
                            fcntl.flock(verify_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                            break
                        except BlockingIOError:
                            if time.monotonic() >= lock_deadline:
                                raise
                            time.sleep(0.02)
                    fcntl.flock(verify_fd, fcntl.LOCK_UN)
                finally:
                    os.close(verify_fd)
                with self.assertRaises(ProcessLookupError):
                    os.kill(hook_child_pid, 0)
                self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_after5)
            finally:
                if hook_child_pid is not None:
                    try:
                        os.kill(hook_child_pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                if wrapper_proc.poll() is None:
                    wrapper_proc.kill()
                    wrapper_proc.wait()
                pre_push.unlink(missing_ok=True)
                self.git("config", "core.hooksPath", os.devnull, root=os_local)
            # Next cycle reclaims the abandoned owned worktree, preserves unrelated-wt, and completes the filing.
            self.assertEqual(imports_needs_job.main(job_args), 0)
            wt_list_after_reclaim = self.git("worktree", "list", "--porcelain", root=os_local)
            self.assertNotIn("imports-needs-", wt_list_after_reclaim)
            self.assertIn("unrelated-wt", wt_list_after_reclaim)
            os_after6 = self.git("rev-parse", "refs/heads/main", root=os_origin)
            self.assertNotEqual(os_after6, os_after5)

            # 6i. Killing the locked worker with SIGKILL during the --file-needs subprocess kills the filing
            #     subprocess tree before push.lock is released so the next cycle can safely reclaim its worktree.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc", "KillWorkerFunc", "KillFilingFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            filing_pid_file = base / "kill-filing-child.pid"
            filing_worker_pid_file = base / "kill-filing-worker.pid"
            os_contrib = base / "os-contrib"
            self.git("clone", "-q", str(os_origin), str(os_contrib))
            self.git("config", "user.email", "t@t", root=os_contrib)
            self.git("config", "user.name", "t", root=os_contrib)
            slow_bv = os_contrib / "scripts" / "todo-graph" / "build-and-validate.sh"
            orig_bv_text = slow_bv.read_text(encoding="utf-8")
            slow_bv.write_text(f"#!/bin/sh\ntimeout 30 sh -c \"trap '' TERM; echo \\$\\$ > '{filing_pid_file}'; sleep 30\" &\nwait\n", encoding="utf-8")
            slow_bv.chmod(0o755)
            self.commit(root=os_contrib)
            self.git("push", "-q", "origin", "main", root=os_contrib)
            filing_wrapper_code = (
                "import os, sys\n"
                f"open({str(filing_worker_pid_file)!r}, 'w').write(str(os.getpid()))\n"
                f"sys.path.insert(0, {str(job_script.parent)!r})\n"
                "import imports_needs_job\n"
                "raise SystemExit(imports_needs_job.main(sys.argv[1:]))\n"
            )
            filing_proc = subprocess.Popen(
                [sys.executable, str(lock_script), "--",
                 sys.executable, "-c", filing_wrapper_code, "--locked",
                 "--root", str(os_local), "--repos", str(repos), "--remote", "origin", "--branch", "main",
                 "--sdk-remote", "origin", "--sdk-branch", "main"],
                env={**os.environ, **isolated_env},
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            filing_child_pid = None
            try:
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline and not (written(filing_pid_file) and written(filing_worker_pid_file)):
                    if filing_proc.poll() is not None:
                        break
                    time.sleep(0.05)
                self.assertTrue(written(filing_pid_file) and written(filing_worker_pid_file), "locked worker did not reach filing subprocess")
                filing_child_pid = int(filing_pid_file.read_text(encoding="utf-8").strip())
                filing_worker_pid = int(filing_worker_pid_file.read_text(encoding="utf-8").strip())
                os.kill(filing_worker_pid, signal.SIGKILL)
                filing_proc.wait(timeout=10)
                verify_fd = os.open(push_lock, os.O_RDWR | os.O_CREAT, 0o600)
                try:
                    lock_deadline = time.monotonic() + 2.0
                    while True:
                        try:
                            fcntl.flock(verify_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                            break
                        except BlockingIOError:
                            if time.monotonic() >= lock_deadline:
                                raise
                            time.sleep(0.02)
                    fcntl.flock(verify_fd, fcntl.LOCK_UN)
                finally:
                    os.close(verify_fd)
                with self.assertRaises(ProcessLookupError):
                    os.kill(filing_child_pid, 0)
            finally:
                if filing_child_pid is not None:
                    try:
                        os.kill(filing_child_pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                if filing_proc.poll() is None:
                    filing_proc.kill()
                    filing_proc.wait()
                slow_bv.write_text(orig_bv_text, encoding="utf-8")
                slow_bv.chmod(0o755)
                self.commit(root=os_contrib)
                self.git("push", "-q", "origin", "main", root=os_contrib)
            # Next cycle reclaims the abandoned filing worktree and finishes cleanly.
            self.assertEqual(imports_needs_job.main(job_args), 0)
            wt_list_after_filing_reclaim = self.git("worktree", "list", "--porcelain", root=os_local)
            self.assertNotIn("imports-needs-", wt_list_after_filing_reclaim)
            self.assertIn("unrelated-wt", wt_list_after_filing_reclaim)

            # 6j. Killing ONLY the outer run_once process while the inner locked worker is filing releases job.lock
            #     while push.lock stays held; a concurrent retry blocks on push.lock instead of reclaiming the active
            #     filing worktree before the inner worker finishes.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc", "KillWorkerFunc", "KillFilingFunc", "OuterKillFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            outer_ready_file = base / "outer-filing.ready"
            outer_release_file = base / "outer-filing.release"
            self.git("pull", "--rebase", "-q", "origin", "main", root=os_contrib)
            slow_bv.write_text(
                f"#!/bin/sh\necho \"$PWD\" > '{outer_ready_file}'\n"
                f"i=0; while [ ! -f '{outer_release_file}' ] && [ $i -lt 200 ]; do sleep 0.05; i=$((i+1)); done\n"
                "exit 0\n",
                encoding="utf-8",
            )
            slow_bv.chmod(0o755)
            self.commit(root=os_contrib)
            self.git("push", "-q", "origin", "main", root=os_contrib)
            outer_proc = subprocess.Popen(
                [sys.executable, str(job_script), "--root", str(os_local), "--repos", str(repos)],
                env={**os.environ, **isolated_env},
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            retry_proc = None
            try:
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline and not written(outer_ready_file):
                    if outer_proc.poll() is not None:
                        break
                    time.sleep(0.05)
                self.assertTrue(written(outer_ready_file), "outer run_once did not reach filing step")
                active_wt = Path(outer_ready_file.read_text(encoding="utf-8").strip())
                self.assertTrue(active_wt.is_dir())
                # Kill ONLY the outer run_once process (releases job.lock; inner locked worker keeps push.lock).
                outer_proc.kill()
                outer_proc.wait(timeout=10)
                # Start a retry immediately while the inner worker is still blocked on outer_release_file.
                retry_proc = subprocess.Popen(
                    [sys.executable, str(job_script), "--root", str(os_local), "--repos", str(repos)],
                    env={**os.environ, **isolated_env},
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                )
                time.sleep(0.4)
                # Active filing worktree MUST still exist (retry is serialized on push.lock, not reclaiming early).
                self.assertTrue(active_wt.is_dir(), "retry reclaimed active filing worktree while inner worker held push.lock")
                self.assertIsNone(retry_proc.poll(), "retry should still be waiting on push.lock")
                # Release inner worker so both finish cleanly.
                outer_release_file.write_text("go\n", encoding="utf-8")
                retry_proc.wait(timeout=20)
                self.assertEqual(retry_proc.returncode, 0)
            finally:
                outer_release_file.write_text("go\n", encoding="utf-8")
                if outer_proc.poll() is None:
                    outer_proc.kill()
                    outer_proc.wait()
                if retry_proc is not None and retry_proc.poll() is None:
                    retry_proc.kill()
                    retry_proc.wait()
                self.git("pull", "--rebase", "-q", "origin", "main", root=os_contrib)
                slow_bv.write_text(orig_bv_text, encoding="utf-8")
                slow_bv.chmod(0o755)
                self.commit(root=os_contrib)
                self.git("push", "-q", "origin", "main", root=os_contrib)
            self.assertIn("`OuterKillFunc`", self.git("show", f"refs/heads/main:{imports.NEEDS}", root=os_origin))
            wt_list_after_outer = self.git("worktree", "list", "--porcelain", root=os_local)
            self.assertNotIn("imports-needs-", wt_list_after_outer)

            # 6k. Killing the worker during a stalled fetch terminates the transport descendant before push.lock releases.
            fetch_pid_file = base / "kill-fetch-child.pid"
            fetch_worker_pid_file = base / "kill-fetch-worker.pid"
            fake_upload_pack = base / "fake-upload-pack.sh"
            fake_upload_pack.write_text(
                f"#!/bin/sh\ntimeout 30 sh -c \"trap '' TERM; echo \\$\\$ > '{fetch_pid_file}'; sleep 30\" &\nwait\n",
                encoding="utf-8",
            )
            fake_upload_pack.chmod(0o755)
            self.git("config", "remote.origin.uploadpack", str(fake_upload_pack), root=os_local)
            fetch_wrapper_code = (
                "import os, sys\n"
                "from pathlib import Path\n"
                f"open({str(fetch_worker_pid_file)!r}, 'w').write(str(os.getpid()))\n"
                f"sys.path.insert(0, {str(job_script.parent)!r})\n"
                "import imports_needs_job\n"
                f"imports_needs_job._fetch_commit(Path({str(os_local)!r}), 'origin', 'main', 'killtest')\n"
            )
            fetch_proc = subprocess.Popen(
                [sys.executable, str(lock_script), "--", sys.executable, "-c", fetch_wrapper_code],
                env={**os.environ, **isolated_env},
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            fetch_child_pid = None
            try:
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline and not (written(fetch_pid_file) and written(fetch_worker_pid_file)):
                    if fetch_proc.poll() is not None:
                        break
                    time.sleep(0.05)
                self.assertTrue(written(fetch_pid_file) and written(fetch_worker_pid_file), "fetch worker did not reach upload-pack")
                fetch_child_pid = int(fetch_pid_file.read_text(encoding="utf-8").strip())
                fetch_worker_pid = int(fetch_worker_pid_file.read_text(encoding="utf-8").strip())
                os.kill(fetch_worker_pid, signal.SIGKILL)
                fetch_proc.wait(timeout=10)
                verify_fd = os.open(push_lock, os.O_RDWR | os.O_CREAT, 0o600)
                try:
                    lock_deadline = time.monotonic() + 2.0
                    while True:
                        try:
                            fcntl.flock(verify_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                            break
                        except BlockingIOError:
                            if time.monotonic() >= lock_deadline:
                                raise
                            time.sleep(0.02)
                    fcntl.flock(verify_fd, fcntl.LOCK_UN)
                finally:
                    os.close(verify_fd)
                with self.assertRaises(ProcessLookupError):
                    os.kill(fetch_child_pid, 0)
            finally:
                if fetch_child_pid is not None:
                    try:
                        os.kill(fetch_child_pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                if fetch_proc.poll() is None:
                    fetch_proc.kill()
                    fetch_proc.wait()
                self.git("config", "--unset-all", "remote.origin.uploadpack", root=os_local)

            # 6l. A dirty primary checkout (simulating an active overnight run) does not block scheduled publication
            #     because push executes from the clean isolated filing worktree.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc", "KillWorkerFunc", "KillFilingFunc", "OuterKillFunc", "DirtyPrimaryFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            dirty_file = os_local / "in-flight-overnight-work.txt"
            dirty_file.write_text("dirty primary tree\n", encoding="utf-8")
            pre_push = hooks_dir / "pre-push"
            pre_push.write_text(
                "#!/bin/sh\n"
                "TOP=$(git rev-parse --show-toplevel)\n"
                "if [ -n \"$(git -C \"$TOP\" status --porcelain)\" ]; then\n"
                "  echo 'REFUSED: dirty tree' >&2\n"
                "  exit 1\n"
                "fi\n"
                f"exec '{sys.executable}' '{Path(__file__).resolve().parents[1] / 'push_lock.py'}' --held\n",
                encoding="utf-8",
            )
            pre_push.chmod(0o755)
            self.git("config", "core.hooksPath", str(hooks_dir), root=os_local)
            try:
                self.assertEqual(imports_needs_job.main(job_args), 0)
                self.assertIn("`DirtyPrimaryFunc`", self.git("show", f"refs/heads/main:{imports.NEEDS}", root=os_origin))
            finally:
                dirty_file.unlink(missing_ok=True)
                pre_push.unlink(missing_ok=True)
                self.git("config", "core.hooksPath", os.devnull, root=os_local)

            # 6m. A worktree-specific includeIf.gitdir conditional Git config redirecting remote.origin.pushurl
            #     in the /tmp worktree is detected and refused before pushing to the wrong destination.
            self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"KERNEL32.DLL": ["OldFunc", "FreshRemoteFunc", "SharedName", "AfterFailureFunc", "RelativeUrlFunc", "KillWorkerFunc", "KillFilingFunc", "OuterKillFunc", "DirtyPrimaryFunc", "GitdirMismatchFunc"], "user32.dll": ["SharedName"]}}]}), root=sdk_contrib)
            self.commit(root=sdk_contrib)
            self.git("push", "-q", "origin", "main", root=sdk_contrib)
            os_before_6m = self.git("rev-parse", "refs/heads/main", root=os_origin)
            wt_override_cfg = base / "wt-override.gitconfig"
            wt_override_cfg.write_text(f"[remote \"origin\"]\n\tpushurl = {other_origin}\n", encoding="utf-8")
            self.git("config", "includeIf.gitdir:**/.git/worktrees/**.path", str(wt_override_cfg), root=os_local)
            try:
                self.assertNotEqual(imports_needs_job.main(job_args), 0)
                self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_before_6m)
                self.assertEqual(self.git("rev-list", "--all", root=other_origin).strip(), "")
            finally:
                self.git("config", "--unset-all", "includeIf.gitdir:**/.git/worktrees/**.path", root=os_local)

            # 6n. A relative remote paired with a worktree-specific url.*.insteadOf rule matching its resolved
            #     absolute path is refused before pushing, leaving both os_origin and other_origin unchanged.
            wt_insteadof_cfg = base / "wt-insteadof.gitconfig"
            wt_insteadof_cfg.write_text(f'[url "{other_origin}"]\n\tinsteadOf = {os_origin.resolve()}\n', encoding="utf-8")
            self.git("remote", "set-url", "origin", "../os-origin.git", root=os_local)
            self.git("config", "includeIf.gitdir:**/.git/worktrees/**.path", str(wt_insteadof_cfg), root=os_local)
            try:
                self.assertNotEqual(imports_needs_job.main(job_args), 0)
                self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_before_6m)
                self.assertEqual(self.git("rev-list", "--all", root=other_origin).strip(), "")
            finally:
                self.git("config", "--unset-all", "includeIf.gitdir:**/.git/worktrees/**.path", root=os_local)
                self.git("remote", "set-url", "origin", str(os_origin), root=os_local)

            # Empty pushInsteadOf prefix with identical explicit relative fetch/push URLs is also refused.
            wt_empty_push_cfg = base / "wt-empty-push.gitconfig"
            wt_empty_push_cfg.write_text(f'[url "{other_origin}#"]\n\tpushInsteadOf = \n', encoding="utf-8")
            self.git("remote", "set-url", "origin", "../os-origin.git", root=os_local)
            self.git("remote", "set-url", "--push", "origin", "../os-origin.git", root=os_local)
            self.git("config", "includeIf.gitdir:**/.git/worktrees/**.path", str(wt_empty_push_cfg), root=os_local)
            try:
                self.assertNotEqual(imports_needs_job.main(job_args), 0)
                self.assertEqual(self.git("rev-parse", "refs/heads/main", root=os_origin), os_before_6m)
                self.assertEqual(self.git("rev-list", "--all", root=other_origin).strip(), "")
            finally:
                self.git("config", "--unset-all", "includeIf.gitdir:**/.git/worktrees/**.path", root=os_local)
                self.git("config", "--unset-all", "remote.origin.pushurl", root=os_local)
                self.git("remote", "set-url", "origin", str(os_origin), root=os_local)

            # 7. Strict SDK discovery rejects missing, ambiguous, and unreadable SDK inputs.
            missing_repos = base / "missing-repos"
            missing_repos.mkdir()
            with self.assertRaisesRegex(SystemExit, "not found"):
                imports_needs_job.main(["--root", str(os_local), "--repos", str(missing_repos), "--no-fetch"])

            ambig_repos = base / "ambig-repos"
            for cname in ("SDK-a", "SDK-b"):
                cdir = ambig_repos / cname
                cdir.mkdir(parents=True)
                self.start(cdir)
                self.git("remote", "add", "origin", "https://github.com/rizonesoft/ImpossibleSDK.git", root=cdir)
            with self.assertRaisesRegex(SystemExit, "ambiguous"):
                imports_needs_job.main(["--root", str(os_local), "--repos", str(ambig_repos), "--no-fetch"])

            bad_sdk_repos = base / "bad-sdk-repos"
            bad_sdk = bad_sdk_repos / "SDK"
            bad_sdk.mkdir(parents=True)
            self.start(bad_sdk)
            self.git("remote", "add", "origin", "https://github.com/rizonesoft/ImpossibleSDK.git", root=bad_sdk)
            self.write("abi/tiers.json", "{not json", root=bad_sdk)
            self.commit(root=bad_sdk)
            with self.assertRaisesRegex(SystemExit, "cannot be read"):
                imports_needs_job.main(["--root", str(os_local), "--repos", str(bad_sdk_repos), "--no-fetch"])

        # 8. Timer installation from a linked worktree always points at primary (never the disposable worktree),
        #    refuses enable=True if primary lacks the script, persists remote/branch/repos, rejects incompatible flags,
        #    and passes systemd-analyze verify.
        systemd_dir = base / "systemd"
        odd_repos = base / "repos%1$x"
        odd_repos.mkdir()
        lane_wt = base / "lane-wt"
        self.git("worktree", "add", "--detach", "-q", str(lane_wt), "HEAD", root=os_local)
        with self.assertRaisesRegex(SystemExit, "does not exist in primary checkout"):
            imports_needs_job.install_timer(lane_wt, systemd_dir=systemd_dir, enable=True, repos_dir=odd_repos)
        with self.assertRaises(SystemExit):
            imports_needs_job.main(["--root", str(lane_wt), "--install-timer", "--no-fetch", "--systemd-dir", str(systemd_dir), "--no-enable"])
        custom_state = base / "custom-state%2$y"
        with mock.patch.dict(os.environ, {"XDG_STATE_HOME": str(custom_state)}):
            rc_install = imports_needs_job.main([
                "--root", str(lane_wt),
                "--repos", str(odd_repos),
                "--remote", "upstream",
                "--branch", "trunk",
                "--sdk-remote", "sdk-up",
                "--sdk-branch", "release",
                "--install-timer",
                "--systemd-dir", str(systemd_dir),
                "--no-enable",
            ])
        self.assertEqual(rc_install, 0)
        self.git("worktree", "remove", "--force", str(lane_wt), root=os_local)
        svc_path = systemd_dir / imports_needs_job.SERVICE_NAME
        tmr_path = systemd_dir / imports_needs_job.TIMER_NAME
        svc = svc_path.read_text(encoding="utf-8")
        tmr = tmr_path.read_text(encoding="utf-8")
        self.assertNotIn("WorkingDirectory=", svc)
        self.assertNotIn("lane-wt", svc)
        self.assertIn(str(os_local / "scripts" / "imports_needs_job.py"), svc)
        self.assertIn('Environment="XDG_STATE_HOME=', svc)
        # The commit hook needs the tools in a person's own folders; systemd's PATH has neither (2026-12-18).
        self.assertIn(f'Environment="PATH={Path.home()}/.local/bin:{Path.home()}/bin:', svc)
        for folder in ("/usr/sbin", "/usr/bin", "/snap/bin"):      # mkfs.fat, the compiler, node packages
            self.assertIn(f":{folder}", svc)
        self.assertIn("custom-state%%2$y", svc)
        self.assertNotIn("custom-state%%2$$y", svc)
        self.assertIn("repos%%1$$x", svc)
        self.assertIn('--remote "upstream"', svc)
        self.assertIn('--branch "trunk"', svc)
        self.assertIn('--sdk-remote "sdk-up"', svc)
        self.assertIn('--sdk-branch "release"', svc)
        self.assertIn("OnUnitActiveSec=3min", tmr)
        self.assertIn(f"Unit={imports_needs_job.SERVICE_NAME}", tmr)
        if shutil.which("systemd-analyze"):
            chk = subprocess.run(["systemd-analyze", "verify", str(svc_path)], capture_output=True, text=True, timeout=30)
            self.assertNotIn("WorkingDirectory", chk.stderr)
            self.assertNotIn("Invalid", chk.stderr)

    def test_file_needs_preserves_relocated_tier_owner_across_files(self):
        base = Path(self.temp.name, "relocated")
        os_repo = base / "OS"
        repos = base / "repos"
        sdk_repo = repos / "ImpossibleSDK"
        os_repo.mkdir(parents=True)
        sdk_repo.mkdir(parents=True)
        self.start(os_repo)
        self.start(sdk_repo)
        self.write("abi/tiers.json", json.dumps({"tiers": [{"tier": 1, "functions": {"kernel32.dll": ["BaseFunc", "NewAddedFunc"]}}]}), root=sdk_repo)
        self.commit(root=sdk_repo)

        other_todo = "todo/05-win32-subsystem/TODO-99-other.md"
        ledger = {
            "schema": 1,
            "removed": [],
            "moved": [],
            "needs": [{"id": "impossible-sdk-tier-1", "source": "impossible-sdk", "what": "tier 1", "section": f"{other_todo} {imports.SIGN}2"}],
            "sources": {
                "impossible-sdk": {
                    "repository": "ImpossibleSDK",
                    "from": ["abi"],
                    "kind": "part",
                    "path": "src/libs/sdk",
                    "section": f"{FILE} {imports.SIGN}2",
                    "commit": None,
                    "tree": None,
                    "open": None,
                }
            },
        }
        self.write(FILE, TEXT.replace("text", "**Import:** impossible-sdk"), root=os_repo)
        self.write(other_todo, (
            "# Other Subsystem\n\n## Implementation Order\n\n"
            "| a | Order | Deliverable | Depends On | Status |\n"
            "| --- | --- | --- | --- | --- |\n"
            f"| x | 1 | {imports.SIGN}1 Unrelated | -- | [x] |\n"
            f"| x | 2 | {imports.SIGN}2 Relocated Tier 1 | {imports.SIGN}1 | [ ] |\n\n"
            "---\n\n"
            "## 1. Unrelated\n\n- [x] Done\n\n---\n\n"
            "## 2. Relocated Tier 1\n\n"
            "**Need:** impossible-sdk-tier-1\n\n"
            "- [ ] `kernel32.dll`: `BaseFunc`\n\n---\n\n## Verification\n"
        ), root=os_repo)
        self.write(imports.NEEDS, (
            "# Program Needs\n\n## Implementation Order\n\n"
            "| a | Order | Deliverable | Depends On | Status |\n"
            "| --- | --- | --- | --- | --- |\n"
            f"| x | 1 | {imports.SIGN}1 Setup | -- | [ ] |\n"
            f"| x | 2 | {imports.SIGN}2 Unrelated Needs Section | -- | [ ] |\n\n"
            "---\n\n"
            "## 1. Setup\n\n- [ ] Setup\n\n---\n\n"
            "## 2. Unrelated Needs Section\n\n- [ ] Unrelated\n\n---\n\n## Verification\n"
        ), root=os_repo)
        needs_tok = "D" + "10 T" + "13"
        other_tok = "D" + "05 T" + "99"
        self.write(imports.PLAN, (
            "| Done | Section | Deliverable |\n"
            "| :-: | --- | --- |\n"
            f"| [ ] | `{needs_tok} {imports.SIGN}1` | Setup |\n"
            f"| [ ] | `{needs_tok} {imports.SIGN}2` | Unrelated Needs Section |\n"
            f"| [ ] | `{other_tok} {imports.SIGN}2` | Relocated Tier 1 |\n"
        ), root=os_repo)
        self.write("todo/imports.json", json.dumps(ledger, indent=2) + "\n", root=os_repo)
        self.write("scripts/format-md-tables.py", "import sys\n", root=os_repo)
        self.write("scripts/todo-graph/build-and-validate.sh", "#!/bin/sh\nexit 0\n", root=os_repo)
        self.write("scripts/todo-plan.py", (
            "from pathlib import Path\n"
            "import re\n"
            f"needs = Path('{imports.NEEDS}').read_text(encoding='utf-8')\n"
            f"plan_p = Path('{imports.PLAN}')\n"
            "plan = plan_p.read_text(encoding='utf-8')\n"
            "for m in re.finditer(r'^## (\\d+)\\. (.+)$', needs, re.M):\n"
            f"    tok = f'`{needs_tok} {imports.SIGN}{{m[1]}}`'\n"
            "    if tok not in plan:\n"
            "        plan = plan.rstrip('\\n') + f'\\n| [ ] | {tok} | {m[2]} |\\n'\n"
            "plan_p.write_text(plan, encoding='utf-8')\n"
        ), root=os_repo)
        self.commit(root=os_repo)

        with mock.patch.dict(os.environ, {"IMPOSSIBLE_REPOS": str(repos)}):
            imports.file_needs(os_repo, sdk_ref="HEAD", strict_sdk=True, sdk_only=True, sdk_dir=sdk_repo)

        needs_text = (os_repo / imports.NEEDS).read_text(encoding="utf-8")
        other_text = (os_repo / other_todo).read_text(encoding="utf-8")
        plan_text = (os_repo / imports.PLAN).read_text(encoding="utf-8")
        # Unrelated same-number row in the program-needs roadmap is NOT modified.
        self.assertIn(f"| x | 2 | {imports.SIGN}2 Unrelated Needs Section | -- | [ ] |", needs_text)
        # Relocated tier owner in the other roadmap file appends the cross-file dependency so local deps keep their owner.
        self.assertIn(f"{imports.SIGN}1, `10-platform-services/TODO-13` {imports.SIGN}3", other_text)
        # Verify the real todo-graph parser resolves local dep against other_todo and appended dep against TODO-13.
        graph_dir = str(Path(__file__).resolve().parents[1] / "todo-graph")
        if graph_dir not in sys.path:
            sys.path.insert(0, graph_dir)
        import build as todo_graph_build
        dep_cell = f"{imports.SIGN}1, `10-platform-services/TODO-13` {imports.SIGN}3"
        parsed = todo_graph_build._parse_dep_cell(dep_cell)
        self.assertEqual(parsed, [{"target": "self", "sections": [1]}, {"target": "10-platform-services/TODO-13", "sections": [3]}])
        # Implementation plan orders the new need before the relocated tier owner and after the unrelated row.
        plan_lines = plan_text.splitlines()
        idx_unrelated = next(i for i, l in enumerate(plan_lines) if f"`{needs_tok} {imports.SIGN}2`" in l)
        idx_new = next(i for i, l in enumerate(plan_lines) if f"`{needs_tok} {imports.SIGN}3`" in l)
        idx_relocated = next(i for i, l in enumerate(plan_lines) if f"`{other_tok} {imports.SIGN}2`" in l)
        self.assertLess(idx_unrelated, idx_new)
        self.assertLess(idx_new, idx_relocated)

        # Six-column Implementation Order table (separate Section column) also updates cleanly; missing row raises.
        six_col = (
            "# Six Col\n\n## Implementation Order\n\n"
            "| Icon | Order | Section | Deliverable | Depends On | Status |\n"
            "| --- | --- | --- | --- | --- | --- |\n"
            f"| * | 2 | {imports.SIGN}2 | Relocated Tier 1 | {imports.SIGN}1 | [ ] |\n"
        )
        updated_six = imports._add_io_dependency(six_col, 2, f"`10-platform-services/TODO-13` {imports.SIGN}3", append=True)
        self.assertIn(f"| {imports.SIGN}1, `10-platform-services/TODO-13` {imports.SIGN}3 |", updated_six)
        with self.assertRaisesRegex(SystemExit, "expected exactly 1"):
            imports._add_io_dependency(six_col, 99, f"`10-platform-services/TODO-13` {imports.SIGN}3", append=True)

        # Live five-column Step/Section/Dependency/Status layout (numeric Step, descriptive Section without section sign).
        step_col = (
            "# Step Layout\n\n## Implementation Order\n\n"
            "| Step | Section | Dependency | Tag | Status |\n"
            "| --- | --- | --- | --- | --- |\n"
            f"| 1 | First Feature | -- | core | [x] |\n"
            f"| 2 | Relocated Tier 1 | {imports.SIGN}1 | core | [ ] |\n"
        )
        updated_step = imports._add_io_dependency(step_col, 2, f"`10-platform-services/TODO-13` {imports.SIGN}3", append=True)
        self.assertIn(f"| {imports.SIGN}1, `10-platform-services/TODO-13` {imports.SIGN}3 |", updated_step)

    def test_the_real_ledger_passes(self):
        self.assertEqual(imports.check(Path(__file__).resolve().parents[2]), [])


if __name__ == "__main__":
    unittest.main()
