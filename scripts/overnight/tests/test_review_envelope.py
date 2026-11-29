#!/usr/bin/env python3
# Protects the crash-aware review envelope (Tier-A cost fix, 2026-07-12):
# a Codex leg that crashes (rc != 0 / "app-server exited unexpectedly") must be
# reported so the runner re-dispatches ONLY that leg, never the whole 3-leg
# bundle. Regression here silently restores the full-bundle re-dispatch that
# was a top measured token sink.
import json, subprocess, sys, tempfile, pathlib

HERE = pathlib.Path(__file__).resolve().parent
SCRIPT = HERE.parent / "review-envelope.py"


def _build(root: pathlib.Path, legs: dict) -> None:
    """legs: {kind: body_text}. Writes leg .out files + manifest.jsonl."""
    rev = root / ".claude" / "overnight" / "reviews"
    rev.mkdir(parents=True, exist_ok=True)
    lines = []
    for i, (kind, body) in enumerate(legs.items(), 1):
        out = rev / f"{kind}.out"
        out.write_text(body, encoding="utf-8")
        lines.append(json.dumps({"ts": i, "kind": kind, "todo": "todo/x.md",
                                 "jobId": f"j{i}", "logFile": str(out),
                                 "prompt_sha256": "z"}))
    (rev / "manifest.jsonl").write_text("\n".join(lines) + "\n", encoding="utf-8")


def _run(root: pathlib.Path):
    r = subprocess.run([sys.executable, str(SCRIPT), str(root)],
                       text=True, capture_output=True)
    return r.returncode, json.loads(r.stdout)


def test_crashed_leg_flagged_and_isolated():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {
            "adversarial": "[HIGH] finding\nTurn completed (rc=0)\n",
            "consistency": "codex app-server exited unexpectedly, rc=1\n"
                           "Turn completed (rc=1)\n",
            "perf": "ok\nTurn completed (rc=0)\n",
        })
        rc, env = _run(root)
        assert rc == 1, "crashed leg must make exit non-zero"
        assert env["all_complete"] is True, "all legs have a completion marker"
        assert env["all_clean"] is False, "a crashed leg is not clean"
        assert env["crashed"] == ["consistency"], env["crashed"]
        # ONLY the crashed leg is re-dispatched -- clean legs are reused.
        assert env["needs_redispatch"] == ["consistency"], env["needs_redispatch"]
        assert env["kinds"]["consistency"]["crashed"] is True
        assert env["kinds"]["consistency"]["rc"] == 1
        assert env["kinds"]["adversarial"]["crashed"] is False
        assert env["kinds"]["adversarial"]["rc"] == 0


def test_all_clean_exits_zero():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {
            "adversarial": "ok\nTurn completed (rc=0)\n",
            "consistency": "ok\nTurn completed (rc=0)\n",
            "perf": "ok\nTurn completed (rc=0)\n",
        })
        rc, env = _run(root)
        assert rc == 0, "all clean legs -> exit 0"
        assert env["all_clean"] is True
        assert env["crashed"] == []
        assert env["needs_redispatch"] == []


def test_a_quoted_clean_line_never_hides_a_failed_exit():
    # A review can quote an earlier "Turn completed (rc=0)"; the dispatcher's
    # <log>.done (and, without it, the LAST terminal line) is the real status.
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        body = "quoting: \nTurn completed (rc=0)\nok\nTurn completed (rc=1)\n"
        _build(root, {"adversarial": body, "consistency": body})
        rev = root / ".claude" / "overnight" / "reviews"
        (rev / "adversarial.out.done").write_text("1\n")
        rc, env = _run(root)
        for kind in ("adversarial", "consistency"):
            assert env["kinds"][kind]["rc"] == 1, (kind, env["kinds"][kind])
            assert env["kinds"][kind]["crashed"] is True
            assert kind in env["needs_redispatch"]


def test_the_companion_progress_line_is_not_a_finished_leg():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "[codex] Turn completed.\n"})
        rc, env = _run(root)
        assert env["kinds"]["adversarial"]["complete"] is False
        assert env["all_clean"] is False


def test_a_leg_whose_dispatcher_writes_done_files_waits_for_one():
    # A newly dispatched leg never falls back to log text, even a terminal-looking line.
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "quoting:\nTurn completed (rc=0)\n"})
        man = root / ".claude/overnight/reviews/manifest.jsonl"
        e = json.loads(man.read_text()); e["done_file"] = True
        man.write_text(json.dumps(e) + "\n")
        rc, env = _run(root)
        assert env["kinds"]["adversarial"]["complete"] is False
        assert "adversarial" in env["needs_redispatch"]


def test_a_checked_receipt_waits_for_its_published_status():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "review text\n"})
        man = root / ".claude/overnight/reviews/manifest.jsonl"
        e = json.loads(man.read_text())
        e.update({"done_file": True, "pass_checked": True, "rc": 0, "highest": "none"})
        man.write_text(json.dumps(e) + "\n")
        rc, env = _run(root)
        assert env["kinds"]["adversarial"]["complete"] is False
        (root / ".claude/overnight/reviews/adversarial.out.done").write_text("0\n")
        rc, env = _run(root)
        assert env["kinds"]["adversarial"]["complete"] is True and env["kinds"]["adversarial"]["crashed"] is False


def test_a_quoted_crash_message_never_overrides_a_clean_exit():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "the last run hit: app-server exited unexpectedly\nok\nTurn completed (rc=0)\n"})
        (root / ".claude/overnight/reviews/adversarial.out.done").write_text("0\n")
        rc, env = _run(root)
        assert env["kinds"]["adversarial"]["crashed"] is False
        assert env["kinds"]["adversarial"]["complete"] is True


def test_missing_leg_needs_redispatch():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {
            "adversarial": "ok\nTurn completed (rc=0)\n",
            "perf": "ok\nTurn completed (rc=0)\n",
        })
        rc, env = _run(root)
        assert rc == 1
        assert "consistency" in env["missing"]
        assert "consistency" in env["needs_redispatch"]


def _run_args(root, *extra):
    r = subprocess.run([sys.executable, str(SCRIPT), str(root), *extra],
                       text=True, capture_output=True, timeout=30)
    return r.returncode, json.loads(r.stdout)


def test_todo_scope_excludes_other_sections():
    # E3: the manifest accumulates; --todo must NOT pull a different section's
    # (newer) review when scoped to this one.
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        rev.mkdir(parents=True)
        old = rev / "old.out"
        new = rev / "new.out"
        old.write_text("[CRITICAL] stale TODO-12\nTurn completed (rc=0)\n")
        new.write_text("[HIGH] fresh TODO-22\nTurn completed (rc=0)\n")
        (rev / "manifest.jsonl").write_text(
            json.dumps({"ts": 100, "kind": "adversarial", "todo": "todo/TODO-12.md",
                        "logFile": str(old)}) + "\n"
            + json.dumps({"ts": 200, "kind": "adversarial", "todo": "todo/TODO-22.md",
                          "logFile": str(new)}) + "\n")
        # Unscoped: newest (TODO-22) wins.
        _, env = _run_args(root, "--kinds", "adversarial")
        assert env["kinds"]["adversarial"]["artifact"].endswith("new.out")
        # Scoped to TODO-12: must pull the OLD one, not the newest.
        _, env = _run_args(root, "--kinds", "adversarial", "--todo", "todo/TODO-12.md")
        assert env["kinds"]["adversarial"]["artifact"].endswith("old.out"), env
        # Scoped to TODO-22: current section only.
        _, env = _run_args(root, "--kinds", "adversarial", "--todo", "todo/TODO-22.md")
        assert env["kinds"]["adversarial"]["artifact"].endswith("new.out"), env


def test_since_window_excludes_prior_round():
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        rev.mkdir(parents=True)
        (rev / "a.out").write_text("[HIGH] x\nTurn completed (rc=0)\n")
        (rev / "manifest.jsonl").write_text(
            json.dumps({"ts": 100, "kind": "adversarial", "todo": "todo/x.md",
                        "logFile": str(rev / "a.out")}) + "\n")
        _, env = _run_args(root, "--kinds", "adversarial", "--since", "150")
        assert "adversarial" in env["missing"], env  # ts=100 < 150 -> scoped out


def test_section_scope_excludes_other_sections_and_unattributed():
    # v14 close-out (2026-08-16): --todo alone ingested an EARLIER section's
    # legs from the same TODO. --section must exclude a different section AND
    # an entry with no section field (fail toward redispatch: one extra
    # dispatch, never another section's findings triaged as this one's).
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        rev.mkdir(parents=True)
        for name in ("s25.out", "s26.out", "nosec.out"):
            (rev / name).write_text("[HIGH] x\nTurn completed (rc=0)\n")
        (rev / "manifest.jsonl").write_text("\n".join([
            json.dumps({"ts": 100, "kind": "adversarial", "todo": "todo/x.md",
                        "section": 25, "logFile": str(rev / "s25.out")}),
            json.dumps({"ts": 200, "kind": "adversarial", "todo": "todo/x.md",
                        "section": 26, "logFile": str(rev / "s26.out")}),
            json.dumps({"ts": 300, "kind": "consistency", "todo": "todo/x.md",
                        "logFile": str(rev / "nosec.out")}),
        ]) + "\n")
        _, env = _run_args(root, "--kinds", "adversarial", "--todo",
                           "todo/x.md", "--section", "25")
        assert env["kinds"]["adversarial"]["artifact"].endswith("s25.out"), env
        _, env = _run_args(root, "--kinds", "adversarial", "--todo",
                           "todo/x.md", "--section", "26")
        assert env["kinds"]["adversarial"]["artifact"].endswith("s26.out"), env
        # REFUSAL: an unattributed leg never satisfies a section-scoped ask.
        _, env = _run_args(root, "--kinds", "consistency", "--todo",
                           "todo/x.md", "--section", "26")
        assert "consistency" in env["missing"], env


def test_next_step_names_receive_only_when_clean():
    # 2026-09-28: the envelope states the next step. A clean wave names the
    # receive; a wave with a missing/crashed leg must NOT tell the run to
    # receive (refusal direction), it names the legs to re-dispatch instead.
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "ok\nTurn completed (rc=0)\n",
                      "perf": "ok\nTurn completed (rc=0)\n",
                      "consistency": "ok\nTurn completed (rc=0)\n"})
        rc, env = _run(root)
        assert rc == 0 and "receiving-code-review" in env["next"], env
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "ok\nTurn completed (rc=0)\n",
                      "perf": "ok\nTurn completed (rc=0)\n"})
        rc, env = _run(root)
        assert rc == 1 and "receiving" not in env["next"].split(";")[0], env
        assert "consistency" in env["next"], env


if __name__ == "__main__":
    test_crashed_leg_flagged_and_isolated()
    test_all_clean_exits_zero()
    test_missing_leg_needs_redispatch()
    test_todo_scope_excludes_other_sections()
    test_since_window_excludes_prior_round()
    test_section_scope_excludes_other_sections_and_unattributed()
    test_next_step_names_receive_only_when_clean()
    print("PASS: review-envelope")


def _build_passes(root: pathlib.Path, legs: dict) -> None:
    """legs: {kind: (body, receipt-or-None)}. A receipt is what scripts/codex-dispatch.sh adds to the manifest
    line once it has checked a pass; None is the broker's registration of a pass that has not finished."""
    rev = root / ".claude" / "overnight" / "reviews"
    rev.mkdir(parents=True, exist_ok=True)
    lines = []
    for i, (kind, (body, receipt)) in enumerate(legs.items(), 1):
        out = rev / f"{kind}.out"
        out.write_text(body, encoding="utf-8")
        line = {"ts": i, "kind": kind, "todo": "todo/x.md", "section": 7, "jobId": f"j{i}", "logFile": str(out)}
        line.update(receipt or {})
        lines.append(json.dumps(line))
    (rev / "manifest.jsonl").write_text("\n".join(lines) + "\n", encoding="utf-8")


def _receipt(rc=0, highest="none"):
    return {"route": "codex-dispatch.sh", "rc": rc, "pass_checked": True, "highest": highest}


def test_a_pass_reports_its_receipt_and_a_blocking_level_is_named():
    """A pass ending at P2 was reported with no word that it holds the stamp."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build_passes(root, {
            "round": ("- [medium] [P2] a defect (a.c:1)\nHIGHEST: P2\nTurn completed (rc=0)\n", _receipt(0, "P2")),
            "performance": ("nothing found\nHIGHEST: none\nTurn completed (rc=0)\n", _receipt(0, "none")),
        })
        rc, env = _run_args(root, "--kinds", "round,performance", "--todo", "todo/x.md", "--section", "7")
        assert rc == 0, env
        assert env["blocking"] == ["round"] and env["needs_redispatch"] == [] and env["incomplete"] == []
        assert env["kinds"]["round"]["pass"] == {"rc": 0, "highest": "P2"}
        assert env["kinds"]["performance"]["pass"] == {"rc": 0, "highest": "none"}
        assert "receiving-code-review" in env["next"] and "dispatch it again" in env["next"], env["next"]
        assert any("P2" in f for f in env["kinds"]["round"]["findings"])


def test_an_incomplete_pass_is_not_a_crash_and_is_dispatched_again():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build_passes(root, {
            "round": ("LENS adversarial: clean\n[codex-dispatch] INCOMPLETE -- no verdict line for: quality\n"
                      "Turn completed (rc=3)\n", _receipt(3, "")),
            "performance": ("HIGHEST: none\nTurn completed (rc=0)\n", _receipt(0, "none")),
        })
        rc, env = _run_args(root, "--kinds", "round,performance", "--section", "7")
        assert rc == 1, env
        assert env["incomplete"] == ["round"] and env["crashed"] == [] and env["needs_redispatch"] == ["round"]
        assert env["kinds"]["round"]["incomplete"] is True and env["blocking"] == []


def test_a_pass_with_no_checked_receipt_is_not_usable():
    """Still running under the broker (its log is not finished), or finished some way that checked nothing."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build_passes(root, {"round": ("still thinking\n", None),
                             "completion": ("looks fine\nTurn completed (rc=0)\n", None)})
        rc, env = _run_args(root, "--kinds", "round,completion", "--section", "7")
        assert rc == 1 and env["needs_redispatch"] == ["round", "completion"], env


def test_an_older_kind_is_reported_exactly_as_before():
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"adversarial": "all good\nTurn completed (rc=0)\n",
                      "consistency": "- [high] thing (a.c:1)\nTurn completed (rc=0)\n",
                      "perf": "fine\nTurn completed (rc=0)\n"})
        rc, env = _run(root)
        assert rc == 0 and env["blocking"] == [] and env["incomplete"] == [] and "pass" not in env["kinds"]["perf"]


def test_the_receipt_decides_how_a_pass_ended_not_the_transcript():
    """Review finding: the first `Turn completed (rc=N)` in the text decided, so a review that quoted an rc=0
    line and whose dispatcher then failed was reported clean with its own receipt saying rc 1."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        quoted = "the log said: Turn completed (rc=0)\nthen it broke\nTurn completed (rc=1)\n"
        _build_passes(root, {"round": (quoted, _receipt(1, "")),
                             "performance": ("app-server exited unexpectedly, rc=1 was the old failure\n"
                                             "HIGHEST: none\nTurn completed (rc=0)\n", _receipt(0, "none")),
                             "completion": ("HIGHEST: none\nTurn completed (rc=0)\n", _receipt(0, ""))})
        rc, env = _run_args(root, "--kinds", "round,performance,completion", "--section", "7")
        assert rc == 1, env
        assert env["crashed"] == ["round"] and env["kinds"]["round"]["rc"] == 1
        assert env["incomplete"] == ["completion"], "rc 0 with no recorded level is not a verdict"
        assert env["needs_redispatch"] == ["round", "completion"], env["needs_redispatch"]
        assert env["kinds"]["performance"]["crashed"] is False, "a quoted crash line does not fail a receipted pass"


if __name__ == "__main__":
    test_the_receipt_decides_how_a_pass_ended_not_the_transcript()
    test_a_pass_reports_its_receipt_and_a_blocking_level_is_named()
    test_an_incomplete_pass_is_not_a_crash_and_is_dispatched_again()
    test_a_pass_with_no_checked_receipt_is_not_usable()
    test_an_older_kind_is_reported_exactly_as_before()
    print("PASS: review envelope passes")


def test_an_unreadable_pin_blocks_every_level_as_the_commit_gate_does():
    import importlib.util
    spec = importlib.util.spec_from_file_location("review_envelope_fallback", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    with tempfile.TemporaryDirectory() as d:
        assert mod.blocking_levels(pathlib.Path(d)) == ("P1", "P2", "P3")


def test_a_pass_its_broker_ended_by_its_limit_is_dispatched_again():
    """The pass published 0 just before its broker published 124: the envelope reads the broker's status, as
    the commit gate does, so the pass is dispatched again rather than credited; until the broker publishes,
    the pass is pending."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        broker = rev / "broker-round.out"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "none"), "done_file": True, "parent": "detached:x",
                                        "parent_log": str(broker)})})
        (rev / "round.out.done").write_text("0\n")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert env["needs_redispatch"] == ["round"] and env["kinds"]["round"]["complete"] is False, env
        broker.write_text("")
        pathlib.Path(str(broker) + ".done").write_text("124\n")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert env["needs_redispatch"] == ["round"] and env["kinds"]["round"]["crashed"] is True, env
        pathlib.Path(str(broker) + ".done").write_text("0\n")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert env["needs_redispatch"] == [] and rc == 0, env


def test_a_status_or_transcript_replaced_by_a_fifo_never_hangs_the_envelope():
    """A FIFO with no writer at the pass's .done (and then at its transcript): the envelope answers at once,
    with the pass unfinished, rather than blocking in the open."""
    import os
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "none"), "done_file": True})})
        os.mkfifo(rev / "round.out.done")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert env["kinds"]["round"]["complete"] is False, env
        os.unlink(rev / "round.out.done")
        (rev / "round.out.done").write_text("0\n")
        os.unlink(rev / "round.out")
        os.mkfifo(rev / "round.out")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert env["kinds"]["round"]["complete"] is False and env["needs_redispatch"] == ["round"], env


def test_a_published_failure_overrides_a_clean_receipt():
    """The receipt says 0, then the dispatcher publishes 3 (its manifest helper was lost): the published
    status decides, so the pass is incomplete and dispatched again, never a clean wave."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "none"), "done_file": True})})
        (rev / "round.out.done").write_text("3\n")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert env["needs_redispatch"] == ["round"] and env["kinds"]["round"]["pass"]["rc"] == 3, env


def test_a_pass_its_broker_ended_before_its_own_status_is_dispatched_again():
    """The broker ended the pass between its receipt and its own status (no .done for the pass) and published
    124: the leg is a finished failure, dispatched again, never pending for ever."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        broker = rev / "broker-round.out"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\n",
                                       {**_receipt(0, "none"), "done_file": True, "parent": "detached:x",
                                        "parent_log": str(broker)})})
        broker.write_text("")
        pathlib.Path(str(broker) + ".done").write_text("124\n")
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        leg = env["kinds"]["round"]
        assert env["needs_redispatch"] == ["round"] and leg["crashed"] is True and leg["rc"] == 124, env


def _envelope_module():
    import importlib.util
    spec = importlib.util.spec_from_file_location("review_envelope_t", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_a_manifest_replaced_by_a_fifo_is_refused_at_once():
    """A FIFO with no writer at the manifest path: the envelope refuses at once, nonzero, never waits."""
    import os
    import time
    with tempfile.TemporaryDirectory() as d:
        rev = pathlib.Path(d) / ".claude/overnight/reviews"
        rev.mkdir(parents=True)
        os.mkfifo(rev / "manifest.jsonl")
        began = time.monotonic()
        r = subprocess.run([sys.executable, str(SCRIPT), d, "--kinds", "round", "--todo", "todo/x.md",
                            "--section", "7"], text=True, capture_output=True, timeout=20)
        assert r.returncode != 0 and time.monotonic() - began < 10, r
        assert "cannot be read" in json.loads(r.stdout)["error"], r.stdout


def test_a_torn_newest_row_never_exposes_an_older_clean_pass():
    """A clean checked round, then a row cut short that may be this section's newer round: the round is
    unknown (read again), never credited from the older row and never dispatched again."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n", _receipt(0, "none"))})
        with open(rev / "manifest.jsonl", "a") as fh:
            fh.write('{"ts": 9, "kind": "round", "todo": "todo/x.md", "sect\n')
        rc, env = _run_args(root, "--kinds", "round", "--todo", "todo/x.md", "--section", "7")
        assert rc != 0 and env["all_clean"] is False, env
        assert env["unreadable"] == ["round"] and env["needs_redispatch"] == [], env
        assert "do NOT dispatch it again" in env["next"], env["next"]


def test_a_status_read_error_is_read_again_never_dispatched_again(monkeypatch):
    """An I/O error reading the pass's own status, then its broker's: either way the pass is unreadable,
    kept out of needs_redispatch, and the caller is told to read again."""
    import errno
    import types
    env_mod = _envelope_module()
    pin = env_mod._review_pin()
    real = pin._review_result()
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        broker = rev / "broker-round.out"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "none"), "done_file": True, "parent": "detached:x",
                                        "parent_log": str(broker)})})
        (rev / "round.out.done").write_text("0\n")
        broker.write_text("")
        pathlib.Path(str(broker) + ".done").write_text("0\n")
        for failing in (str(rev / "round.out.done"), str(broker) + ".done"):
            def read(path, failing=failing):
                if path == failing:
                    return None, OSError(errno.EIO, "Input/output error")
                return real.read_status_file(path)
            monkeypatch.setattr(pin, "_review_result", lambda read=read: types.SimpleNamespace(read_status_file=read))
            out = []
            monkeypatch.setattr(env_mod, "print", lambda *a, **k: out.append(a[0]), raising=False)
            rc = env_mod.main([str(root), "--kinds", "round", "--todo", "todo/x.md", "--section", "7"])
            env = json.loads(out[-1])
            assert rc != 0 and env["unreadable"] == ["round"] and env["needs_redispatch"] == [], (failing, env)


def test_a_large_transcript_is_read_in_bounded_memory():
    """A 64 MiB transcript under a 200 MiB address-space limit: the envelope streams it, so the leg is read
    with the right size and digest instead of failing on a copy of the whole file."""
    import hashlib
    import resource
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build_passes(root, {"round": ("", _receipt(0, "none"))})
        out = root / ".claude/overnight/reviews/round.out"
        line = b"- [low] a line of a long review that goes on " + b"x" * 60 + b"\n"
        with open(out, "wb") as fh:
            for _ in range((64 << 20) // len(line)):
                fh.write(line)
            fh.write(b"HIGHEST: none\nTurn completed (rc=0)\n")
        want = hashlib.sha256(out.read_bytes()).hexdigest()

        def limit():
            resource.setrlimit(resource.RLIMIT_AS, (200 << 20, 200 << 20))
        r = subprocess.run([sys.executable, str(SCRIPT), d, "--kinds", "round", "--todo", "todo/x.md",
                            "--section", "7"], text=True, capture_output=True, timeout=120, preexec_fn=limit)
        env = json.loads(r.stdout)
        leg = env["kinds"]["round"]
        assert r.returncode == 0 and leg["sha256"] == want and leg["bytes"] == out.stat().st_size, (r.stderr, leg)
        assert leg["findings_truncated"] > 0 and leg["tail"][-1] == "Turn completed (rc=0)", leg["tail"]


def test_a_transcript_read_error_is_read_again_never_dispatched_again(monkeypatch):
    """Status 0 and a checked receipt, then EIO while the transcript is read: the pass is unreadable and kept
    out of needs_redispatch; a transcript that is no file at all still goes back for dispatch."""
    import errno
    env_mod = _envelope_module()
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "none"), "done_file": True})})
        (rev / "round.out.done").write_text("0\n")
        real_read = env_mod.os.read

        def failing(fd, n):                  # only the transcript's reads fail; its status reads as usual
            if env_mod.os.readlink(f"/proc/self/fd/{fd}").endswith("/round.out"):
                raise OSError(errno.EIO, "Input/output error")
            return real_read(fd, n)
        monkeypatch.setattr(env_mod.os, "read", failing)
        out = []
        monkeypatch.setattr(env_mod, "print", lambda *a, **k: out.append(a[0]), raising=False)
        rc = env_mod.main([str(root), "--kinds", "round", "--todo", "todo/x.md", "--section", "7"])
        env = json.loads(out[-1])
        assert rc != 0 and env["unreadable"] == ["round"] and env["needs_redispatch"] == [], env
        monkeypatch.setattr(env_mod.os, "read", real_read)
        assert env_mod._scan(rev) is None


def test_a_full_file_table_on_the_transcript_open_is_read_again(monkeypatch):
    """Status 0, then the transcript's open fails with ENFILE (the host's file table is full): that says
    nothing about the transcript, so the pass is unreadable and never dispatched again."""
    import errno
    env_mod = _envelope_module()
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        _build_passes(root, {"round": ("clean\nHIGHEST: none\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "none"), "done_file": True})})
        (rev / "round.out.done").write_text("0\n")
        real_open = env_mod.os.open

        def opening(path, *a, **k):
            if str(path).endswith("/round.out"):
                raise OSError(errno.ENFILE, "Too many open files in system")
            return real_open(path, *a, **k)
        monkeypatch.setattr(env_mod.os, "open", opening)
        out = []
        monkeypatch.setattr(env_mod, "print", lambda *a, **k: out.append(a[0]), raising=False)
        rc = env_mod.main([str(root), "--kinds", "round", "--todo", "todo/x.md", "--section", "7"])
        env = json.loads(out[-1])
        assert rc != 0 and env["unreadable"] == ["round"] and env["needs_redispatch"] == [], env


def test_a_transcript_still_growing_is_read_only_to_its_size_when_opened(monkeypatch):
    """A review appends a MiB for every MiB read: the scan reads the size the file had when it was opened,
    so it ends instead of chasing the end of a transcript that keeps growing."""
    env_mod = _envelope_module()
    with tempfile.TemporaryDirectory() as d:
        f = pathlib.Path(d) / "r.out"
        f.write_bytes(b"x" * (3 << 20) + b"\nHIGHEST: none\n")
        size = f.stat().st_size
        real_read, grown = env_mod.os.read, [0]

        def reading(fd, n):
            data = real_read(fd, n)
            if grown[0] < 20:
                grown[0] += 1
                with open(f, "ab") as fh:
                    fh.write(b"y" * (1 << 20))
            return data
        monkeypatch.setattr(env_mod.os, "read", reading)
        scan = env_mod._scan(f)
        assert isinstance(scan, dict) and scan["bytes"] == size and grown[0] <= 5, (scan and scan.get("bytes"), grown)


def test_a_space_padded_line_is_matched_in_linear_time():
    """A non-finding line of 8,192 spaces then text costs the finding matcher no more than a millisecond or
    two; the accepted bullet, numbered and bracketed prefixes still match."""
    env_mod = _envelope_module()
    import time
    began = time.monotonic()
    for _ in range(20):
        assert env_mod.FINDING_RE.match(" " * 8192 + "x") is None
    assert time.monotonic() - began < 0.2, time.monotonic() - began
    for line in ("- [high] P2: x", "  * medium thing", "1. [critical] y", "H1 z", "-  - low w"):
        assert env_mod.FINDING_RE.match(line), line


def test_a_transcript_cut_short_while_it_is_read_is_unreadable_never_complete(monkeypatch):
    """Status 0, and the transcript is truncated between its fstat and its first read: the pass is unreadable
    (read again), never a complete read with no findings, and never dispatched again."""
    env_mod = _envelope_module()
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        rev = root / ".claude/overnight/reviews"
        _build_passes(root, {"round": ("- [medium] P2: a finding\nHIGHEST: P2\nTurn completed (rc=0)\n",
                                       {**_receipt(0, "P2"), "done_file": True})})
        (rev / "round.out.done").write_text("0\n")
        real_fstat = env_mod.os.fstat

        def fstat(fd):
            st = real_fstat(fd)
            if env_mod.os.readlink(f"/proc/self/fd/{fd}").endswith("/round.out"):
                env_mod.os.truncate(rev / "round.out", 0)
            return st
        monkeypatch.setattr(env_mod.os, "fstat", fstat)
        out = []
        monkeypatch.setattr(env_mod, "print", lambda *a, **k: out.append(a[0]), raising=False)
        rc = env_mod.main([str(root), "--kinds", "round", "--todo", "todo/x.md", "--section", "7"])
        env = json.loads(out[-1])
        assert rc != 0 and env["unreadable"] == ["round"] and env["needs_redispatch"] == [], env


def test_a_refused_retry_never_hides_the_clean_pass_before_it():
    """Review of section 77, round 4: after a clean round, a broker retry refused before its review left a launch
    row and a refused row; the envelope took the refusal (no log, incomplete) and asked for another dispatch,
    which the one-pass gate then refuses again. With the refused retry the envelope reads exactly what it read
    before it."""
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        _build(root, {"round": "HIGHEST: none\nTurn completed (rc=0)\n"})
        before = _run_args(root, "--kinds", "round")[1]
        m = root / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
        with m.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"ts": 2, "kind": "round", "todo": "todo/x.md", "jobId": "detached:u1"}) + "\n")
            fh.write(json.dumps({"ts": 3, "kind": "round", "todo": "todo/x.md", "jobId": "detached:u1",
                                 "route": "codex-dispatch.sh", "refused": True}) + "\n")
        after = _run_args(root, "--kinds", "round")[1]
        assert after["kinds"]["round"]["jobId"] == "j1" and after == before, (before, after)
