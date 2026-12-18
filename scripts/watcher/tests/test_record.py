#!/usr/bin/env python3
"""The recorder's loop detector: a numbered chain of the same commit reads as one repeated subject."""
import json
import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import record  # noqa: E402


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


