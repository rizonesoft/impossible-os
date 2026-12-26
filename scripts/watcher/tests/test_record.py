#!/usr/bin/env python3
"""The recorder's loop detector: a numbered chain of the same commit reads as one repeated subject."""
import contextlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import on_call  # noqa: E402
import record  # noqa: E402


def runs(*rows):
    """gh's list, newest first, from "start end conclusion" rows of 2026-12-23 in UTC."""
    out = []
    for i, row in enumerate(rows):
        start, end, conclusion = row.split()
        out.append({"createdAt": f"2026-12-23T{start}:00Z", "updatedAt": f"2026-12-23T{end}:00Z",
                    "conclusion": "" if conclusion == "running" else conclusion, "headSha": f"{i:08x}"})
    return out


class GreenMain(unittest.TestCase):
    """The SDK's builds of 2026-12-23: nothing passed after 08:42, and no alert said so."""

    SDK = ("11:51 14:12 failure", "11:43 11:51 cancelled", "11:23 12:45 failure", "10:31 11:23 cancelled", "10:23 10:31 cancelled",
           "10:07 10:23 cancelled", "10:06 10:07 cancelled", "09:37 11:28 failure", "09:29 09:37 cancelled", "09:26 09:29 cancelled",
           "08:45 09:26 cancelled", "08:42 08:45 cancelled", "08:25 09:57 failure", "07:30 08:42 success", "05:47 07:11 failure")

    def at(self, clock):
        return record.epoch(f"2026-12-23T{clock}:00Z")

    def test_the_day_nobody_saw(self):
        self.assertEqual(record.green_alerts("SDK", runs(*self.SDK), self.at("14:45")), [
            "ALERT no green main: SDK has had no passing build for 6 h (the last was 0000000d): 13 since, "
            "9 cancelled, 4 failed, 0 running or waiting"])
        self.assertEqual(record.green_alerts("SDK", runs(*self.SDK), self.at("11:41")), [])

    def test_a_quiet_main_is_no_fault(self):
        self.assertEqual(record.green_alerts("Fonts", runs("01:00 02:00 success"), self.at("23:00")), [])
        self.assertEqual(record.green_alerts("Fonts", runs("22:30 22:30 running", "01:00 02:00 success"), self.at("23:00")), [])
        self.assertEqual(record.green_alerts("Fonts", runs("03:00 03:01 skipped", "01:00 02:00 success"), self.at("23:00")), [])

    def test_a_main_that_never_passed(self):
        self.assertEqual(record.green_alerts("New", runs("09:00 09:00 running", "05:00 05:10 failure"), self.at("09:10")), [
            "ALERT no green main: New has had no passing build for 4 h (none among the last 2): 2 since, "
            "0 cancelled, 1 failed, 1 running or waiting"])

    def test_a_line_that_stands_still(self):
        status = {"slots": [{"holder": {"repo": "/x/Fonts", "running_s": 600}}, {"holder": None}],
                  "waiters": [{"repo": "/x/SDK", "waited_s": 60}, {"repo": "/x/Heliograph", "waited_s": 5400}]}
        self.assertEqual(record.queue_alerts(status), [
            "ALERT build queue: 2 job(s) wait, the longest 90 min (Heliograph); slots held by Fonts 10 min"])
        status["waiters"].pop()
        self.assertEqual(record.queue_alerts(status) + record.queue_alerts({}), [])

    def test_an_unread_repository_is_named(self):
        with tempfile.TemporaryDirectory() as d:
            repo = Path(d) / "SDK"
            self.assertEqual(record.repo_alerts(repo, 0, ask=lambda *a, **k: None), [])      # nothing builds there
            (repo / ".github/workflows").mkdir(parents=True)
            (repo / ".github/workflows/build.yml").touch()
            self.assertEqual(record.repo_alerts(repo, 0, ask=lambda *a, **k: None),
                             ["ALERT builds of SDK could not be read from GitHub"])

    def test_the_recorder_asks_at_every_pass(self):
        loop = (Path(record.__file__).parent / "loop.sh").read_text(encoding="utf-8")
        self.assertRegex(loop, r"(?m)^  timeout 300 .*record\.py\" --family")


class Unpushed(unittest.TestCase):
    """Commits only this machine holds are named, however new a rebase made them look."""

    def setUp(self):
        self.family = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.family)
        self.now = int(time.time())

    def git(self, repo, *a, at=0):
        env = {**os.environ, "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_AUTHOR_DATE": f"@{at or self.now} +0000",
               "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t", "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
        subprocess.run(["git", "-C", str(repo), *a], check=True, capture_output=True, env=env, timeout=30)

    def checkout(self, name, ages, behind=0):
        repo = self.family / name
        repo.mkdir()
        self.git(repo, "init", "-q", "-b", "main")
        self.git(repo, "commit", "-q", "--allow-empty", "-m", "base")
        self.git(repo, "checkout", "-q", "-b", "remote")
        for _ in range(behind):
            self.git(repo, "commit", "-q", "--allow-empty", "-m", "theirs")
        self.git(repo, "update-ref", "refs/remotes/origin/main", "remote")
        self.git(repo, "checkout", "-q", "main")
        for h in ages:
            self.git(repo, "commit", "-q", "--allow-empty", "-m", "ours", at=self.now - h * 3600)

    def test_old_or_many_commits_are_named_and_fresh_ones_are_not(self):
        self.checkout("Old", [19, 1])
        self.checkout("Many", [0] * record.UNPUSHED_N)
        self.checkout("Fresh", [3, 0])
        self.checkout("Even", [])
        self.checkout("Apart", [20], behind=5)
        self.assertEqual(record.unpushed_alerts(self.family, self.now), [
            "ALERT unpushed Apart: 1 commit(s) only on this machine, the oldest 20 h old, and 5 on GitHub it lacks",
            f"ALERT unpushed Many: {record.UNPUSHED_N} commit(s) only on this machine, the oldest 0 h old",
            "ALERT unpushed Old: 2 commit(s) only on this machine, the oldest 19 h old"])

    def test_commits_on_another_branch_of_github_are_safe_and_named_only_after_half_a_day(self):
        for name, ages in (("Safe", [5] * record.UNPUSHED_N), ("Waits", [13, 0]), ("Partly", [6, 6])):
            self.checkout(name, ages)
            on_branch = "main~1" if name == "Partly" else "main"
            self.git(self.family / name, "update-ref", "refs/remotes/origin/waiting/s1", on_branch)
        self.assertEqual(record.unpushed_alerts(self.family, self.now), [
            "ALERT unpushed Partly: 1 commit(s) only on this machine, the oldest 6 h old",
            "ALERT unpushed Waits: 2 commit(s) not on GitHub's main, the oldest 13 h old"])


class ScratchAlerts(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        for name, kb in (("111", 3000), ("222", 40)):
            (self.root / name).mkdir()
            (self.root / name / "f").write_bytes(b"x" * kb * 1024)

    def test_a_large_folder_is_named_with_its_owner_and_a_small_one_is_silent(self):
        with mock.patch.object(record, "SCRATCH_GB", 1 / 1024):          # 1 MB
            alerts = list(record.scratch_alerts(self.root, user=lambda ident: f"/home/x/{ident}"))
        self.assertEqual(len(alerts), 1)
        self.assertIn(f"{self.root}/111 holds", alerts[0])
        self.assertIn("used from /home/x/111:", alerts[0])

    def test_a_folder_too_slow_to_measure_is_said_and_the_next_is_still_measured(self):
        real = subprocess.run

        def run(cmd, **kw):
            if cmd[-1].endswith("111"):
                raise subprocess.TimeoutExpired(cmd, 1)
            return real(cmd, **kw)
        with mock.patch.object(record.subprocess, "run", run), mock.patch.object(record, "SCRATCH_GB", 0):
            alerts = sorted(record.scratch_alerts(self.root))
        self.assertEqual(len(alerts), 2)
        self.assertIn("111 could not be measured", alerts[0])
        self.assertIn("222 holds", alerts[1])

    def test_a_pass_cut_off_at_its_first_folder_does_not_begin_with_it_every_time(self):
        with mock.patch.object(record, "SCRATCH_GB", 0):
            first = {next(record.scratch_alerts(self.root, user=lambda ident: "")).split()[3] for _ in range(60)}
        self.assertEqual(first, {f"{self.root}/111", f"{self.root}/222"})

    def test_a_cut_off_pass_ends_its_du_too_and_an_unnamed_folder_is_not_called_unused(self):
        loop = (Path(record.__file__).parent / "loop.sh").read_text(encoding="utf-8")
        self.assertRegex(loop, r"(?m)^  timeout 1500 .*record\.py\" --disk")       # --foreground would leave du running
        with mock.patch.object(record, "SCRATCH_GB", 0):
            alert = next(record.scratch_alerts(self.root, user=lambda ident: ""))
        self.assertIn("no live process names it", alert)

    def test_a_pass_that_was_cut_off_is_made_again_and_a_whole_one_waits_an_hour(self):
        found = mock.Mock(side_effect=[KeyboardInterrupt, iter(["ALERT x"]), iter(["ALERT y"])])
        with mock.patch.object(record, "D", self.root), mock.patch.object(record, "scratch_alerts", found), \
                contextlib.redirect_stdout(io.StringIO()) as said:
            with self.assertRaises(KeyboardInterrupt):
                record.disk()
            record.disk()
            record.disk()
        self.assertEqual(said.getvalue().count("ALERT x"), 1)
        self.assertNotIn("ALERT y", said.getvalue())

    def test_its_user_is_where_the_live_processes_that_name_it_work(self):
        ident = f"{os.getpid():012d}"                                    # another run of this test may be at work
        child = subprocess.Popen(["sleep", "30", f"7.{ident}"], cwd=self.root / "111")
        self.addCleanup(child.wait)
        self.addCleanup(child.kill)
        for _ in range(100):                                             # until the child is sleep, no longer a copy of this test
            if ident.encode() in Path(f"/proc/{child.pid}/cmdline").read_bytes():
                break
            time.sleep(0.02)
        self.assertEqual(record.scratch_user(ident), str((self.root / "111").resolve()))
        self.assertEqual(record.scratch_user("no-such-folder-name"), "")
        self.assertEqual(record.scratch_user(self.root.name), str((self.root / "111").resolve()))      # a plain `make` in it

    def test_drive_c_speaks_only_when_it_is_low(self):
        self.assertEqual(record.drive_alerts(49 * 1024 ** 3), ["ALERT drive C has 49 GB free"])
        self.assertEqual(record.drive_alerts(50 * 1024 ** 3), [])


class LoopAlerts(unittest.TestCase):
    def test_ordinal_chain_on_main_alerts(self):
        subjects = [f"overnight: integrator shadow cycle {o} redesign pass fixes"
                    for o in ("sixth", "fifth", "fourth", "third", "second")] + ["todo: split the integrator"]
        alerts = record.loop_alerts("main", subjects)
        self.assertEqual(len(alerts), 1)
        self.assertIn("main repeated subject x5", alerts[0])

    def test_numbered_rounds_alert(self):
        subjects = [f"overnight: shadow cycle round {n} fixes" for n in (1, 2, 3)]
        self.assertEqual(len(record.loop_alerts("lane-1", subjects)), 1)

    def test_distinct_work_is_silent(self):
        subjects = ["kernel: pmm zone split", "docs: pmm page", "todo: stamp section 4", "fs: ixfs journal replay"]
        self.assertEqual(record.loop_alerts("main", subjects), [])


class InfraShareTest(unittest.TestCase):
    def test_infra_over_a_third_alerts(self):
        a = record.infra_share_alerts({"todo/00-infrastructure/TODO-11-x.md#27": 15, "todo/01-boot-platform/TODO-01-y.md#22": 10})
        self.assertEqual(a, ["ALERT product-first? 15/25 review passes in 24 h on 00-infrastructure"])

    def test_product_majority_is_silent(self):
        self.assertEqual(record.infra_share_alerts({"todo/00-infrastructure/T.md#1": 5, "todo/08-graphics-ui/T.md#2": 20}), [])

    def test_few_passes_are_silent(self):
        self.assertEqual(record.infra_share_alerts({"todo/00-infrastructure/T.md#1": 10}), [])


class ImageAlertTest(unittest.TestCase):
    def test_low_image_near_the_user_base_alerts(self):
        self.assertIn("0x800000", record.image_alert("0x7fe000"))

    def test_low_image_with_headroom_is_silent(self):
        self.assertIsNone(record.image_alert("0x600000"))

    def test_higher_half_image_is_not_judged_against_the_user_base(self):
        self.assertIsNone(record.image_alert("0xffffffff810fe000"))

    def test_higher_half_image_near_the_window_alerts(self):
        self.assertIn("2 GiB", record.image_alert("0xffffffffe0000000"))

    def test_unreadable_size_is_silent(self):
        self.assertIsNone(record.image_alert("n/a"))

class PinAlert(unittest.TestCase):
    """The pin and ~/.codex/config.toml name different models: the dispatcher refuses every pass (2026-12-12, the
    GPT-6.3 Astra move left the pin on 6.2 and nothing said so until the operator asked)."""

    def _files(self, d, pin_model, config_text):
        real = Path(record.HERE).parents[1] / ".conclave" / "reviewers.toml"
        pin = Path(d) / "reviewers.toml"
        pin.write_text(re.sub(r'(?m)^model = "[^"]+"', f'model = "{pin_model}"', real.read_text(), count=1))
        config = Path(d) / "config.toml"
        config.write_text(config_text)
        return pin, config

    def test_a_pin_on_another_model_than_codex_alerts(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            pin, config = self._files(d, "gpt-6.2-astra", 'model = "gpt-6.3-astra"\n')
            alerts = record.pin_alerts(pin, config)
            self.assertEqual(len(alerts), 1)
            self.assertIn("gpt-6.2-astra", alerts[0])
            self.assertIn("gpt-6.3-astra", alerts[0])

    def test_a_matching_pin_is_silent(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            pin, config = self._files(d, "gpt-6.3-astra", 'model = "gpt-6.3-astra"\n')
            self.assertEqual(record.pin_alerts(pin, config), [])

    def test_an_unreadable_config_alerts(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            pin, config = self._files(d, "gpt-6.3-astra", "model = [\n")
            self.assertEqual(len(record.pin_alerts(pin, config)), 1)


class SessionRows(unittest.TestCase):
    def test_every_listed_session_has_a_row_and_campaigns_carry_their_run_marker(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            root = Path(d) / "os"
            (Path(d) / "sdk/build").mkdir(parents=True)
            (Path(d) / "sdk/build/unattended-run.json").write_text("{}")
            root.mkdir()
            rows = record.session_rows([{"name": "sdk", "kind": "campaign", "repository": "../sdk"},
                                        {"name": "brand", "kind": "campaign", "repository": "../brand"},
                                        {"name": "terminal-agy", "kind": "manual", "repository": "../t"}], root)
        self.assertEqual([r["name"] for r in rows], ["sdk", "brand", "terminal-agy"])
        self.assertTrue(rows[0]["run_marker"])
        self.assertFalse(rows[1]["run_marker"])
        self.assertNotIn("run_marker", rows[2])

    def test_the_shipped_list_names_the_sibling_campaigns_and_their_codex_runners(self):
        import sessions
        text = (Path(record.HERE).parents[1] / ".conclave/sessions.toml").read_text()
        entries = {e["name"]: e for e in sessions.parse(text)}
        for repo in ("sdk", "brand", "fonts"):
            self.assertEqual(entries[repo]["kind"], "campaign")
            self.assertEqual(entries[f"{repo}-codex"]["engine"], "codex")
        for engine in ("claude", "codex", "agy"):
            self.assertEqual(entries[f"terminal-{engine}"]["kind"], "manual")

    def test_a_list_that_cannot_be_trusted_is_refused(self):
        import sessions
        one = '[[session]]\nname = "a"\nkind = "session"\nengine = "codex"\nrepository = "../a"\nsession = "s"\n'
        self.assertEqual(len(sessions.parse(one)), 1)
        for bad in (one + one, one + one.replace('"a"', '"b"'), one.replace('"a"', '"main"'), one.replace("codex", "gpt"),
                    one.replace('"../a"', '"/a"'), one.replace('kind = "session"', 'kind = "lane"'),
                    one + 'number = 3\n', one + 'server = "-L ../x"\n', "x = 1", "[["):
            with self.assertRaises(sessions.SessionsError, msg=bad):
                sessions.parse(bad)


class ParkAlerts(unittest.TestCase):
    LANE14 = """  Recommendation: Preserve authored default colors and apply the formulas exclusively to custom
  accents.
\u2022 I'll check main and Helio for a decision on the accent calculation and verify the saved graphics
  work before resuming.
\u2022 Waiting for background terminal (1h 57m 03s \u2022 esc to interrupt)
"""

    def test_a_writer_waiting_for_a_decision_alerts_even_above_its_last_line(self):
        self.assertEqual(record.park_alerts("lane-14", self.LANE14),
                         ["ALERT parked? lane-14 waits for a decision: \u2022 I'll check main and Helio for a decision "
                          "on the accent calculation and verify the saved graphics"])

    def test_other_waiting_phrasings_alert(self):
        for line in ("Shall I proceed with the stamp?", "Waiting on the operator to pick a palette.",
                     "Parked: awaiting approval for the ABI change.", "Decision for you: which cursor theme",
                     "I'm holding for your run.sh stop and not taking section 44.",
                     "Work can resume once the orchestrator restores lane 14.",
                     "  Hooks need review",
                     "  1 hook is new or changed. Hooks can run outside the sandbox after you trust them.",
                     "> 1. Trust all and continue",
                     "  \u2190 for agents \u00b7 ? for shortcuts            Goal stalled (/goal resume)"):
            self.assertTrue(record.park_alerts("x", line), line)

    def test_ordinary_work_and_a_watcher_steer_are_silent(self):
        screen = ("\u2022 Waiting for background terminal (2h)\n"
                  "\u203a [Watcher] No decision is coming from main: the decision on the accent is yours\n"
                  "Recorded the decision in todo/answers.md and built it.\n"
                  "keep the work moving through the review and CI gates and make routine implementation decisions\n"
                  "Astra reviewed the Stop hook; trust the reviewer and approve the hook change in the commit.\n")
        self.assertEqual(record.park_alerts("lane-14", screen), [])


class StashAlerts(unittest.TestCase):
    def test_a_stash_older_than_an_hour_alerts_and_a_fresh_one_does_not(self):
        listing = "1000\tOn (no branch): lane-14 section 2 after round 8\n9000\tOn (no branch): fresh\n"
        self.assertEqual(record.stash_alerts(listing, 10000),
                         ["ALERT stash left 150 min: On (no branch): lane-14 section 2 after round 8"])
        self.assertEqual(record.stash_alerts("", 10000), [])


class ReviewPasses(unittest.TestCase):
    def test_rows_of_the_wrong_shape_are_skipped_not_fatal(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            m = Path(d) / "manifest.jsonl"
            m.write_text("null\n[]\n\"x\"\n" + json.dumps({"todo": "t.md", "section": "1", "ts": "late"}) + "\n"
                         + json.dumps({"todo": "t.md", "section": "1", "kind": "round", "ts": 10}) + "\n")
            orig_root, orig_list = record.ROOT, record.SESSIONS
            try:
                record.ROOT, record.SESSIONS = Path(d) / "x", []
                (Path(d) / "x/.claude/overnight/reviews").mkdir(parents=True)
                (Path(d) / "x/.claude/overnight/reviews/manifest.jsonl").write_text(m.read_text())
                self.assertEqual(record.review_passes(0), {"t.md#1": 1})
            finally:
                record.ROOT, record.SESSIONS = orig_root, orig_list


    def test_a_refused_or_failed_pass_is_not_counted(self):
        """2026-12-18: ten rounds the reviewer refused raised a spiral alert the cap did not agree with."""
        import tempfile
        rows = []
        for i in range(25):
            launch = {"todo": "t.md", "section": "1", "kind": "round", "ts": 10 + i, "prompt_sha256": f"p{i}"}
            rows += [launch, {**launch, "ts": 20 + i, "jobId": f"direct:{i}", "rc": 0 if i < 3 else 1}]
        with tempfile.TemporaryDirectory() as d:
            rev = Path(d) / "x/.claude/overnight/reviews"
            rev.mkdir(parents=True)
            rev.joinpath("manifest.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            orig_root, orig_list = record.ROOT, record.SESSIONS
            try:
                record.ROOT, record.SESSIONS = Path(d) / "x", []
                counted = record.review_passes(0)
                self.assertEqual(counted, {"t.md#1": 3})
                self.assertEqual(record.spiral_alerts(counted, counted), [])
            finally:
                record.ROOT, record.SESSIONS = orig_root, orig_list

    def test_a_section_built_and_reviewed_but_not_closed_is_named_after_six_hours(self):
        """2026-12-24: three sections with every item ticked had no stamp, and nothing shipped for 37 h."""
        now, late, fresh = 100 * 3600, 90 * 3600, 95 * 3600
        bodies = {1: ("- [x] a\n- [ ] Commit: `c`\n", late), 2: ("- [x] a\n- [ ] b\n", late),
                  3: ("- [x] a\n\n> **Verified:** 2026-12-24\n", late), 4: ("- [x] a\n", fresh), 5: ("- [x] a\n", None), 6: ("- [x] a\n- [/] waits\n", late),
                  7: ("- [ ] open\n\n```\n## 8. An example\n- [x] a\n```\n", late), 8: ("- [ ] open\n", late)}
        rows = [{"kind": "round", "todo": "todo/t.md"}, []]                 # from before receipts named a section; damaged
        rows += [{"todo": "todo/t.md", "section": n, "kind": "round", "ts": ts, "rc": 0} for n, (_, at) in bodies.items() if at
                 for ts in (at, now - 60)]                                  # a pass a minute ago starts no new clock
        rows += [{"todo": "todo/t.md", "section": 5, "kind": "plan", "ts": 1}, {"todo": "todo/gone.md", "section": 1, "kind": "round", "ts": 1}]
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "todo").mkdir()
            (Path(d) / ".claude/overnight/reviews").mkdir(parents=True)
            (Path(d) / "todo/t.md").write_text("# T\n\n" + "".join(f"## {n}. Name {n}\n\n{body}\n" for n, (body, _) in bodies.items()))
            (Path(d) / ".claude/overnight/reviews/manifest.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            said = record.unclosed_alerts(Path(d), now)
        self.assertEqual(said, ["ALERT not closed todo/t.md#1 (Name 1): all items ticked, no stamp, first reviewed 10 h ago"])

    def test_a_chain_of_plan_passes_is_named_long_before_the_general_limit(self):
        """2026-12-24: 11 plan passes of one section in 4 h, and no alert."""
        import tempfile
        n = record.PLAN_PASSES_N
        kinds = {"1": ["plan"] * n, "2": ["plan"] * (n - 1) + ["round"] * 5}
        rows = [{"todo": "t.md", "section": sec, "kind": kind, "ts": 10, "prompt_sha256": f"{sec}-{i}", "rc": 0}
                for sec, passes in kinds.items() for i, kind in enumerate(passes)]
        with tempfile.TemporaryDirectory() as d:
            rev = Path(d) / "x/.claude/overnight/reviews"
            rev.mkdir(parents=True)
            rev.joinpath("manifest.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            with mock.patch.object(record, "ROOT", Path(d) / "x"), mock.patch.object(record, "SESSIONS", []):
                plans = record.review_passes(0, kind="plan")
        self.assertEqual(plans, {"t.md#1": n, "t.md#2": n - 1})
        self.assertEqual(record.plan_alerts(plans, plans), [f"ALERT plan spiral? t.md#1 has {n} plan passes in 24 h"])
        self.assertEqual(record.plan_alerts(plans, {}), [])

    def test_an_operator_terminals_passes_are_reported_and_never_judged(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            for name, n in (("x", 1), ("terminal", 25)):
                rev = Path(d) / name / ".claude/overnight/reviews"
                rev.mkdir(parents=True)
                rev.joinpath("manifest.jsonl").write_text("".join(
                    json.dumps({"todo": "t.md", "section": "1", "kind": "round", "ts": 10, "jobId": f"{name}-{i}"}) + "\n"
                    for i in range(n)))
            orig_root, orig_list = record.ROOT, record.SESSIONS
            try:
                record.ROOT = Path(d) / "x"
                record.SESSIONS = [{"name": "terminal-claude", "kind": "manual", "repository": "../terminal"}]
                self.assertEqual(record.review_passes(0), {"t.md#1": 26})
                run_only = record.review_passes(0, manual=False)
                self.assertEqual(run_only, {"t.md#1": 1})
                self.assertEqual(record.spiral_alerts(run_only, run_only), [])
            finally:
                record.ROOT, record.SESSIONS = orig_root, orig_list


class Budgets(unittest.TestCase):
    def test_a_fifo_manifest_is_skipped_at_once(self):
        import os
        import tempfile
        import time
        with tempfile.TemporaryDirectory() as d:
            fifo = Path(d) / "manifest.jsonl"
            os.mkfifo(fifo)
            t = time.monotonic()
            self.assertEqual(record._manifest_lines(fifo), [])
            self.assertLess(time.monotonic() - t, 5)

    def test_checkout_probes_are_short_and_share_one_budget(self):
        seen = []
        orig = record.sh
        try:
            record.sh = lambda *cmd, timeout=40, **kw: seen.append(timeout) or "abc subject"
            record.session_rows([{"name": f"s{n}", "kind": "session", "repository": f"../s{n}"} for n in range(16)],
                                Path("/tmp"))
        finally:
            record.sh = orig
        self.assertTrue(seen and max(seen) <= 5, seen)


if __name__ == "__main__":
    unittest.main()


class SpiralAlerts(unittest.TestCase):
    def test_only_a_chain_still_running_alerts(self):
        day = {"a.md#1": 40, "b.md#2": 25, "c.md#3": 5}
        self.assertEqual(record.spiral_alerts(day, {"a.md#1": 2, "c.md#3": 1}),
                         ["ALERT spiral? a.md#1 has 40 review passes in 24 h"])
        self.assertEqual(record.spiral_alerts(day, {}), [])


class IdleAlerts(unittest.TestCase):
    COMPOSER = "› Ask Codex to do anything\n  GPT-6.3-Astra medium · ~/impossible/x · lane prompt\n"

    def test_a_codex_writer_at_rest_alerts_with_its_end_time(self):
        screen = "• The URL parser section is stamped.\n▸ Worked for 1h 25m 22s • 10:01\n" + self.COMPOSER
        self.assertEqual(record.idle_alerts("lane-5-codex", screen),
                         ["ALERT idle? lane-5-codex: Codex turn ended at 10:01 and nothing is running"])

    def test_a_working_or_waiting_codex_writer_is_quiet(self):
        for busy in ("• Working (5m 02s • esc to interrupt)", "• Waiting for background terminal (2h • esc to interrupt)"):
            self.assertEqual(record.idle_alerts("x", "• doing things\n" + busy + "\n" + self.COMPOSER), [])

    def test_other_engines_are_not_judged(self):
        self.assertEqual(record.idle_alerts("main", "❯ \n  OS · Opus 5.5 · CTX 82%\n"), [])


class StallAlerts(unittest.TestCase):
    """2026-12-21, Oliver's daily review: Fonts busy 11 h with no commit, Minesweeper at rest 24 h on rows that need a
    display session its runner lacks. Neither raised an alert."""
    COMPOSER = IdleAlerts.COMPOSER
    H = 3600

    def test_busy_with_no_commit_for_six_hours_is_stalled(self):
        busy = "• Waiting for background terminal (120h • esc to interrupt)\n" + self.COMPOSER
        self.assertEqual(record.stall_alerts("fonts-codex", busy, 11 * self.H, []),
                         ["ALERT stalled? fonts-codex: busy and no commit for 11 h"])
        self.assertEqual(record.stall_alerts("fonts-codex", busy, 5 * self.H, []), [])

    def test_at_rest_with_rows_held_by_a_need_names_the_need(self):
        self.assertEqual(record.stall_alerts("minesweeper-codex", self.COMPOSER, 24 * self.H, ["caption", "display-session"]),
                         ["ALERT held? minesweeper-codex: at rest 24 h, its ready rows need caption, display-session, "
                          "which this runner lacks"])
        self.assertEqual(record.stall_alerts("x", self.COMPOSER, 24 * self.H, []), [])  # nothing held: parked or idle? says it
        self.assertEqual(record.stall_alerts("x", self.COMPOSER, 2 * self.H, ["display-session"]), [])

    def test_facts_read_the_newest_commit_and_the_held_needs(self):
        repo = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, repo)
        git = lambda *a, **e: subprocess.run(["git", "-C", str(repo), *a], check=True, capture_output=True,
                                             env=dict(os.environ, **e))
        git("init", "-q")
        old = str(int(time.time()) - 8 * self.H)
        git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "--allow-empty", "-m", "x",
            GIT_COMMITTER_DATE=old, GIT_AUTHOR_DATE=old)
        (repo / "scripts").mkdir()
        (repo / "scripts/todo-graph.py").write_text(
            "import sys, json\nauto = 'auto' in sys.argv\n"
            "if 'detect' in sys.argv: print('display-session,storage'); sys.exit()\n"
            "rows = [{'ref': 'a', 'needs': ['display-session', 'caption']}, {'ref': 'b', 'needs': []}]\n"
            "print(json.dumps([r for r in rows if not auto or not r['needs']]))\n")
        quiet, held = record.stall_facts(str(repo))
        self.assertGreaterEqual(quiet, 8 * self.H - 60)
        self.assertEqual(held, ["caption"])               # what detect meets is not named
        young = record.stall_facts(str(repo), since=int(time.time()) - self.H)
        self.assertLess(young[0], 2 * self.H)             # a session begun an hour ago is an hour quiet, not eight
        (repo / "scripts/todo-graph.py").write_text("print('not json')\n")
        self.assertEqual(record.stall_facts(str(repo))[1], [])      # a plan that does not answer holds nothing
        self.assertEqual(record.stall_facts(""), (0, []))
        self.assertEqual(record.stall_facts("/nonexistent"), (0, []))


class ParkedRunner(unittest.TestCase):
    """2026-12-19: Calculator, Minesweeper and Sudoku had only rows that wait for the SDK and were called idle every ten
    minutes. The closing words are theirs; the plan decides, so no wording silences a runner that has work."""
    WORDS = ("  The working tree is clean. No rows are ready, so the runner is idle.",
             "  main is clean and synchronized. The runner found no open requests or currently eligible rows.",
             "           supplies local dates. The title bar still awaits SDK title-bar support. No rows are ready.")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        (self.repo / "scripts").mkdir()
        subprocess.run(["git", "init", "-q"], cwd=self.repo, check=True)
        self.plan("print('[]')")

    def plan(self, body):
        """The program's plan tool, answering `query ready --have auto` with BODY."""
        (self.repo / "scripts/todo-graph.py").write_text(
            "import pathlib, sys\nassert sys.argv[1:] == ['query', 'ready', '--have', 'auto']\n" + body + "\n")
        subprocess.run(["git", "add", "-A"], cwd=self.repo, check=True)
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "core.hooksPath=/dev/null", "commit", "-qm", "x"],
                       cwd=self.repo, check=True)

    def said(self, words):
        """What a whole pass of the recorder says about one runner at rest with WORDS on its screen."""
        def screens(root, repos, born=None):
            repos["x-codex"] = str(self.repo)
            return {"x-codex": words + "\n" + IdleAlerts.COMPOSER}
        out = io.StringIO()
        quiet = {n: mock.DEFAULT for n in ("sh", "git")}
        with tempfile.TemporaryDirectory() as d, mock.patch.multiple(record, D=Path(d), pane_screens=screens, **quiet) as m, \
                contextlib.redirect_stdout(out):
            m["sh"].return_value = m["git"].return_value = ""
            record.main()
        return [line for line in out.getvalue().splitlines() if "idle?" in line]

    def test_a_runner_whose_plan_has_nothing_ready_is_quiet_whatever_it_wrote(self):
        for words in self.WORDS + ("• Done.",):
            self.assertEqual(self.said(words), [], words)

    def test_the_alert_is_back_once_what_it_waits_for_has_landed(self):
        self.plan("""print('[]' if not pathlib.Path('../landed-' + pathlib.Path.cwd().name).exists() else '[{"ref": "the title bar"}]')""")
        mark = self.repo.parent / ("landed-" + self.repo.name)
        self.addCleanup(mark.unlink, missing_ok=True)
        self.assertEqual(self.said(self.WORDS[0]), [])
        mark.touch()
        self.assertEqual(len(self.said(self.WORDS[0])), 1)

    def test_a_runner_with_work_is_called_idle_whatever_it_wrote(self):
        self.plan("""print('[{"ref": "a row"}]')""")
        for words in self.WORDS:                    # an old recap still on the screen, or a wrong one
            self.assertEqual(len(self.said(words)), 1, words)

    def test_the_plan_is_asked_with_a_way_into_windows(self):
        """The recorder is a service, without WSL_INTEROP: a Need probed on Windows would never be met."""
        self.plan("import os; print('[]' if os.environ.get('WSL_INTEROP') else '[1]')")
        with mock.patch.object(on_call, "windows_env", lambda: dict(os.environ, WSL_INTEROP="/run/WSL/1_interop")):
            self.assertTrue(record.parked(str(self.repo)))

    def test_unfinished_work_or_a_plan_that_does_not_answer_is_not_parked(self):
        (self.repo / "half.c").write_text("x")
        self.assertEqual(len(self.said(self.WORDS[0])), 1)
        (self.repo / "half.c").unlink()
        for body in ("sys.exit(2)", "print('no plan')", "print('{}')"):
            self.plan(body)
            self.assertEqual(len(self.said(self.WORDS[0])), 1, body)
        self.plan("import time; time.sleep(30); print('[]')")
        began = time.monotonic()
        self.assertFalse(record.parked(str(self.repo), 1))
        self.assertLess(time.monotonic() - began, 10)
        self.plan("print('[]')")
        self.assertTrue(record.parked(str(self.repo)))
        self.assertFalse(record.parked(str(self.repo), 0))  # the budget of the pass is used up
        self.assertFalse(record.parked(""))
        self.assertFalse(record.parked("/nonexistent"))


class JudgeAlertTest(unittest.TestCase):
    def _ledger(self, d, **fields):
        p = Path(d) / "mechanics-spend.json"
        p.write_text(json.dumps(dict({"pending": None, "switch": None}, **fields)))
        return p

    def test_a_pending_call_older_than_an_hour_alerts(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            p = self._ledger(d, pending={"at": "2026-12-12T22:06:45Z", "use": "loop-detect", "reason": "APIConnectionError"})
            alerts = record.judge_alerts(p, 1797250000.0)
            self.assertEqual(len(alerts), 1)
            self.assertIn("stuck", alerts[0])
            self.assertIn("2026-12-12T22:06:45Z", alerts[0])

    def test_a_fresh_pending_call_and_a_clean_ledger_are_silent(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            p = self._ledger(d, pending={"at": "2026-12-14T17:00:00Z", "use": "u"})
            self.assertEqual(record.judge_alerts(p, 1797267600.0 + 60), [])
            self.assertEqual(record.judge_alerts(self._ledger(d), 1797267600.0), [])
            self.assertEqual(record.judge_alerts(Path(d) / "missing.json", 1797267600.0), [])

    def test_an_active_switch_and_an_unreadable_ledger_alert(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            p = self._ledger(d, switch={"at": "2026-12-14T00:00:00Z", "reason": "recorded spend reached $180"})
            self.assertIn("switch active", record.judge_alerts(p, 1797267600.0)[0])
            p.write_text("{")
            self.assertIn("unreadable", record.judge_alerts(p, 1797267600.0)[0])

    def test_only_the_monthly_limit_switch_is_silent(self):
        """The limit moves the judge to the subscription and ends with the month; any other switch is a fault."""
        import tempfile
        stuck = {"at": "2026-12-12T22:06:45Z", "use": "loop-detect"}
        with tempfile.TemporaryDirectory() as d:
            for kind, alerts in (("spend", 0), ("balance", 1), (None, 1)):
                sw = {"at": "2026-12-25T21:45:52Z", "kind": kind, "reason": "recorded spend reached $80"}
                p = self._ledger(d, switch=sw)
                self.assertEqual(len(record.judge_alerts(p, 1797267600.0)), alerts, kind)
                p = self._ledger(d, switch=sw, pending=stuck)
                self.assertIn("stuck", record.judge_alerts(p, 1797267600.0)[0], kind)
