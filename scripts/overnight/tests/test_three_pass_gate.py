#!/usr/bin/env python3
"""The commit gate judges a section reviewed under the reviewer pin by that shape, and an older one as before.

docs/specs/2026-11-11-three-pass-review-design.md: plan before the code; then a round, a performance pass and a
completion pass, each of which must have read the candidate being stamped and ended below a blocking level.
"""
import json
import pathlib
import subprocess
import sys
import time

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / ".claude/hooks"))
sys.path.insert(0, str(REPO / "scripts"))  # review_pin, which reads each test repo's own pin
import section_commit_gate as gate  # noqa: E402

import pytest

TODO = "todo/00-x/TODO-01-x.md"
BODY = "# X\n\n## 7. Seven\n\n- [x] item\n\n## 8. Eight\n\n- [ ] item\n"
STAMP = "> **Verified:** 2026-11-11 by the gate test.\n"
README = ("# Project\n<!-- COUNT-BADGE:START (auto-generated) -->\n  <img alt=\"lines-1\" />\n<!-- COUNT-BADGE:END -->\n"
          "\nSuites: <!-- project:stat_x -->1<!-- /project --> so far.\n\nHand-written text.\n")
PASSES = ("plan", "round", "performance", "completion", "reconciliation")


def _pin():
    """The repository's own pin."""
    return (REPO / ".conclave/reviewers.toml").read_text()


EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"


def _git(root, *args):
    done = subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                           "-c", "core.hooksPath=/dev/null", *args], capture_output=True, text=True, timeout=60)
    assert done.returncode == 0, done.stderr
    return done.stdout.strip()


def _history(tmp_path, source="src/kernel/a.c"):
    """plan-time commit, the build, the fix after the first round, a tooling change, a TODO-only commit; and an
    unrelated branch. `final` is the last commit that changes anything a pass reads."""
    root = tmp_path / "repo"
    root.mkdir()
    _git(root, "init", "-q", "-b", "main")
    (root / "README.md").write_text(README)
    (root / ".conclave").mkdir()
    (root / ".conclave/reviewers.toml").write_text(_pin())
    heads = {}
    for name, path, text in (("plan", TODO, BODY), ("build", source, "int a;\n"),
                             ("fix", source, "int a = 1;\n"), ("final", "scripts/x.sh", "echo x\n"),
                             ("docs", TODO, BODY + "\n")):
        f = root / path
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text(text)
        _git(root, "add", "-A")
        _git(root, "commit", "-q", "-m", name)
        heads[name] = _git(root, "rev-parse", "HEAD")
    _git(root, "checkout", "-q", "--orphan", "elsewhere")
    _git(root, "commit", "-q", "--allow-empty", "-m", "elsewhere")
    heads["elsewhere"] = _git(root, "rev-parse", "HEAD")
    _git(root, "checkout", "-q", "main")
    return root, heads


# The dispatcher's digest of a candidate with nothing uncommitted (review_pin.CLEAN_WORKTREE).
CLEAN = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"


def _receipt(kind, head, order, section="7", **over):
    line = {"kind": kind, "todo": TODO, "section": int(section), "head": head, "jobId": f"direct:{order}",
            "route": "codex-dispatch.sh", "rc": 0, "pass_checked": True, "highest": "none",
            "worktree_sha256": CLEAN, "base": EMPTY_TREE}
    line.update(over)
    return line


def _judge(root, stamp_under="7", also_stage=None, highest=None, receipt=None, manifest_tail="",
           manifest_head="", stamp=STAMP, **stamps):
    """stamps: kind=(head, order) or (head, order, section). A pass kind becomes the dispatcher's receipt in the
    reviews manifest, oldest first by `order` (worst level `none` unless `highest` names another; `receipt` gives
    per-kind overrides). An older kind becomes a stamp. Stages a stamp under one section (or several,
    comma-separated), asks the gate about TODO, and puts the tree back."""
    now = time.time_ns()
    entry, receipts = {}, []
    for kind, spec in stamps.items():
        head, order = spec[0], spec[1]
        section = spec[2] if len(spec) > 2 else "7"
        kind = kind.replace("_", "-")
        if kind in PASSES:
            over = dict((receipt or {}).get(kind, {}))
            if kind in (highest or {}):
                over["highest"] = highest[kind]
            line = _receipt(kind, head, order, section)
            line.update(over)
            receipts.append((order, line))
        else:
            entry[kind] = now - (100 - order) * 1_000_000_000
            entry[f"{kind}_head"] = head
            entry[f"{kind}_section"] = section
    state = root / ".claude/state/last-review-stamps.json"
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(json.dumps({TODO: entry} if entry else {}))
    manifest = root / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(manifest_head + "".join(json.dumps(r) + "\n" for _, r in sorted(receipts, key=lambda x: x[0]))
                        + manifest_tail)
    text = (root / TODO).read_text()
    for n in stamp_under.split(","):
        marker = {"7": "## 7. Seven\n\n- [x] item\n", "8": "## 8. Eight\n\n- [ ] item\n"}[n]
        text = text.replace(marker, marker + "\n" + stamp)
    (root / TODO).write_text(text)
    for path, body in (also_stage or {}).items():
        (root / path).parent.mkdir(parents=True, exist_ok=True)
        (root / path).write_text(body)
    _git(root, "add", "-A", "--", ":!.claude")
    gate._commit_diff_deadline.clear()      # each judgement is its own invocation of the hook
    gate._staged_paths(root, fresh=True)     # and reads the index it was given, as a detection does
    try:
        return gate._four_dispatch_evidence(root, [TODO])
    finally:
        _git(root, "reset", "-q", "--hard", "HEAD")
        for path in (also_stage or {}):
            if (root / path).exists() and not _git(root, "ls-files", "--", path):
                (root / path).unlink()


def _good(h, **over):
    """A section whose plan preceded the code and whose three checked passes read the final candidate."""
    passes = dict(plan=(h["plan"], 1), round=(h["final"], 2), performance=(h["final"], 3), completion=(h["final"], 4))
    passes.update(over)
    return {k: v for k, v in passes.items() if v is not None}


def test_a_section_is_accepted_when_every_pass_read_the_candidate_and_ended_clean(tmp_path):
    root, h = _history(tmp_path)
    assert _judge(root, **_good(h)) == (True, "")
    # Dispatched at HEAD itself, which adds only TODO text over `final`.
    assert _judge(root, **_good(h, completion=(h["docs"], 4))) == (True, "")
    # A completion with gaps, the repair, then a clean reconciliation on the repaired candidate.
    assert _judge(root, highest={"completion": "P2"},
                  **_good(h, completion=(h["build"], 4), reconciliation=(h["final"], 5))) == (True, "")
    # A P3 is fixed but does not hold the stamp in the repository pin (operator, 2026-11-29).
    assert _judge(root, highest={"round": "P3", "performance": "P3", "completion": "P3"}, **_good(h)) == (True, "")
    # A pin that blocks only P1 and P2 files a P3 instead: it does not hold the stamp. (The pin is stubbed, not
    # edited: an edited pin is staged with the stamp, which the gate rightly refuses as unreviewed.)
    real = gate._blocking_levels
    gate._blocking_levels = lambda _root: ("P1", "P2")
    try:
        assert _judge(root, highest={"round": "P3", "performance": "P3", "completion": "P3"}, **_good(h)) == (True, "")
    finally:
        gate._blocking_levels = real
    # Generated files, the TODO itself, and README's generated regions may ride along with the stamp.
    regenerated = README.replace("<!-- project:stat_x -->1<!-- /project -->", "<!-- project:stat_x -->2<!-- /project -->")
    assert _judge(root, also_stage={"COUNT.md": "counts\n", "README.md": regenerated,
                                    "docs/test-coverage/coverage.md": "c\n", "todo/00-x/notes.md": "n\n"},
                  **_good(h)) == (True, "")


def test_refusal_each_missing_or_outdated_pass_is_named(tmp_path):
    root, h = _history(tmp_path)
    cases = (
        (_good(h, plan=None), "missing: plan"),
        (_good(h, round=None), "missing: round"),
        (_good(h, performance=None), "missing: performance"),
        (_good(h, completion=None), "missing: completion"),
        # A pass that read the build; fixes came after it and that pass has not read them.
        (_good(h, round=(h["build"], 2)), "round is not the last word on this candidate"),
        (_good(h, performance=(h["build"], 3)), "performance is not the last word on this candidate"),
        (_good(h, completion=(h["build"], 4)), "completion is not the last word on this candidate"),
        # A reconciliation that is newer but itself older than the last fix.
        (_good(h, reconciliation=(h["build"], 5)), "reconciliation is not the last word on this candidate"),
        (_good(h, plan=(h["elsewhere"], 1)), "not in this history"),
        (_good(h, round=(h["elsewhere"], 2)), "not in this history"),
        (_good(h, completion=(h["elsewhere"], 4)), "not in this history"),
        (_good(h, round=("", 2)), "round has no checked, complete receipt"),
        # A reconciliation alone is not a completion.
        (_good(h, completion=None, reconciliation=(h["final"], 5)), "missing: completion"),
    )
    for stamps, want in cases:
        ok, why = _judge(root, **stamps)
        assert not ok and want in why and "three-pass review incomplete" in why, (stamps, why)
        assert "adversarial|consistency|perf" not in why, "a refusal here must not point at the older kinds"


def test_refusal_a_pass_that_ended_at_a_blocking_level_does_not_count(tmp_path):
    """A completion that returned gaps, or a round with a P1 still open, is not the last word."""
    root, h = _history(tmp_path)
    for kind in ("round", "performance", "completion"):
        for level in ("P1", "P2"):
            ok, why = _judge(root, highest={kind: level}, **_good(h))
            assert not ok and f"{kind} ended at {level}" in why, (kind, level, why)
    ok, why = _judge(root, highest={"reconciliation": "P1"}, **_good(h, reconciliation=(h["final"], 5)))
    assert not ok and "reconciliation ended at P1" in why, why
    ok, why = _judge(root, highest={"completion": "sort of fine"}, **_good(h))
    assert not ok and "records no HIGHEST level" in why, why


def test_a_section_that_spent_the_pass_cap_needs_no_clean_round(tmp_path):
    """At pass_cap the round loop ends (the spec); the performance and last passes still read the candidate."""
    root, h = _history(tmp_path)
    cap = int(gate._pass_cap(root))
    def spent(n):  # n earlier checked rounds that read the build and ended at P2
        return "".join(json.dumps(_receipt("round", h["build"], 0, highest="P2", jobId=f"spent:{i}")) + "\n" for i in range(n))
    stuck = _good(h, round=(h["build"], 2))
    ok, why = _judge(root, highest={"round": "P2"}, manifest_head=spent(cap - 5), **stuck)
    assert not ok and "round" in why, why  # 4 passes short of the cap: the round still holds the stamp
    ok, why = _judge(root, highest={"round": "P2"}, manifest_head=spent(cap - 4), **stuck)
    assert ok, why
    for kind in ("performance", "completion"):  # neither is waived
        ok, why = _judge(root, highest={"round": "P2"}, manifest_head=spent(cap - 4),
                         **_good(h, round=(h["build"], 2), **{kind: (h["build"], 3)}))
        assert not ok and f"{kind} is not the last word" in why, (kind, why)
    ok, why = _judge(root, highest={"round": "P2", "performance": "P2"}, manifest_head=spent(cap - 4), **stuck)
    assert not ok and "performance ended at P2" in why, why


def test_a_section_that_spent_pass_cap_and_closing_cap_needs_no_clean_pass(tmp_path, monkeypatch):
    """Operator, 2026-11-29: past pass_cap + closing_cap the dispatcher refuses every pass, so the stamp no
    longer needs any pass to be clean; each must still be complete and on this history."""
    import review_spawn
    # These receipts carry no transcript: the open finding is section 8's own `item`, once 8 is the follow-up.
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [("item", "P2", "round", "abc", "", "")])
    root, h = _history(tmp_path)
    cap, closing = gate._caps(root)
    assert closing > 0
    def spent(n):
        return "".join(json.dumps(_receipt("round", h["build"], 0, highest="P2", jobId=f"spent:{i}")) + "\n" for i in range(n))
    stuck = _good(h, round=(h["build"], 2))
    blocking = {"round": "P2", "performance": "P1", "completion": "P2"}
    ok, why = _judge(root, highest=blocking, manifest_head=spent(cap + closing - 5), **stuck)
    assert not ok and "performance ended at P1" in why, why       # one pass short of the ceiling
    ok, why = _judge(root, highest=blocking, manifest_head=spent(cap + closing - 4), **stuck)
    assert not ok and "Spawned-by:** section 7" in why, why    # nothing found may be lost: file it first
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)\n\n", 1))
    _git(root, "commit", "-qam", "file the open findings")
    ok, why = _judge(root, highest=blocking, manifest_head=spent(cap + closing - 4), **stuck)
    assert ok, why
    ok, why = _judge(root, receipt={"performance": {"rc": 3}}, highest=blocking,
                     manifest_head=spent(cap + closing), **stuck)
    assert not ok and "no checked, complete receipt" in why, why  # a pass with no verdict still holds it


def test_past_the_ceiling_a_pass_that_never_ran_is_owed_to_the_follow_up(tmp_path, monkeypatch):
    """2026-11-29: the cap fell from 55 to 20 under a section that had spent 30 passes on rounds read on
    uncommitted changes and never reached performance or completion. Past the ceiling no pass can run, so each
    such pass is moved to the follow-up section, which must name it; it is never dropped."""
    import review_spawn
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [])   # these receipts carry no transcript
    root, h = _history(tmp_path)
    cap, closing = gate._caps(root)
    spent = "".join(json.dumps(_receipt("round", h["build"], 0, highest="P2", jobId=f"spent:{i}")) + "\n" for i in range(cap + closing))
    only_rounds = _good(h, round=(h["build"], 2), performance=None, completion=None)
    dirty = {"round": {"worktree_sha256": "f" * 64}}
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)\n\n", 1))
    _git(root, "commit", "-qam", "file the open findings")
    ok, why = _judge(root, receipt=dirty, manifest_head=spent, **only_rounds)
    assert not ok and "missing: performance" in why and "the performance pass is owed" in why, why
    todo.write_text(todo.read_text().replace(
        "> **Spawned-by:** section 7 (review)\n\n", "> **Spawned-by:** section 7 (review)\n\n- [ ] the round pass "
        "on a committed candidate\n- [ ] the performance pass section 7 never had\n- [ ] the completion pass\n\n", 1))
    _git(root, "commit", "-qam", "owe the passes")
    ok, why = _judge(root, receipt=dirty, manifest_head=spent, **only_rounds)
    assert ok, why
    # Before the ceiling nothing is owed: the missing pass can still run, so it is still required.
    ok, why = _judge(root, receipt=dirty, manifest_head=spent.split("\n", 4)[-1], **only_rounds)
    assert not ok and "missing: performance" in why and "is owed" not in why, why


def test_refusal_only_a_checked_complete_receipt_from_the_dispatcher_counts(tmp_path):
    """A receipt is what scripts/codex-dispatch.sh writes once it has checked a pass. A line the broker writes
    when a dispatch starts, an incomplete pass, and a line from any other route are not receipts."""
    root, h = _history(tmp_path)
    for kind in ("round", "performance", "completion"):
        for bad in ({"pass_checked": False}, {"rc": 3}, {"route": "review-broker"}, {"head": ""}):
            ok, why = _judge(root, receipt={kind: bad}, **_good(h))
            assert not ok and f"{kind} has no checked, complete receipt" in why, (kind, bad, why)
    ok, why = _judge(root, receipt={"plan": {"rc": 3}}, **_good(h))
    assert not ok and "plan has no checked, complete receipt" in why, why
    # A pass dispatched again and still running: the newest line for it is the one that decides.
    running = json.dumps({"kind": "round", "todo": TODO, "section": 7, "head": h["final"], "jobId": "systemd-run:x"})
    ok, why = _judge(root, manifest_tail=running + "\n", **_good(h))
    assert not ok and "round has no checked, complete receipt" in why, why


def test_refusal_a_tooling_change_after_a_pass_is_unread(tmp_path):
    """Review finding: freshness looked only at src/, include/, user/ and tools/, so a hook or script changed
    after the completion pass left it valid and a tooling section could be stamped over unreviewed changes."""
    root, h = _history(tmp_path)
    ok, why = _judge(root, **_good(h, completion=(h["fix"], 4)))
    assert not ok and "changed since it ran: ['scripts/x.sh']" in why, why


def test_refusal_a_pass_for_another_section_does_not_count(tmp_path):
    """Review finding: the stamp entry is per TODO and keeps earlier passes, so section 8 could reuse the
    plan and round of section 7 with only a fresh completion of its own."""
    root, h = _history(tmp_path)
    ok, why = _judge(root, stamp_under="8", **_good(h, completion=(h["final"], 4, "8")))
    assert not ok and "missing: plan" in why and "missing: round" in why and "missing: performance" in why, why
    eight = {k: (v[0], v[1], "8") for k, v in _good(h).items()}
    assert _judge(root, stamp_under="8", **eight) == (True, "")
    ok, why = _judge(root, **_good(h, completion=(h["final"], 4, "8")))
    assert not ok and "missing: completion" in why, why
    ok, why = _judge(root, stamp_under="7,8", **_good(h))
    assert not ok and "one commit stamps one section" in why, why
    gate._staged_paths(root, fresh=True)
    assert gate._stamped_sections(root, TODO) is None, "nothing staged: no section to read"


def test_refusal_a_fix_staged_with_the_stamp_is_read_by_no_pass(tmp_path):
    """Review finding: a completion at HEAD was accepted without looking at the index, so a source fix
    staged together with the stamp was committed unreviewed."""
    root, h = _history(tmp_path)
    for path in ("src/kernel/a.c", "scripts/x.sh", ".githooks/pre-commit", "docs/new-page.md"):
        ok, why = _judge(root, also_stage={path: "changed with the stamp\n"}, **_good(h))
        assert not ok and f"staged with the stamp but read by no pass: ['{path}']" in why, (path, why)


def test_refusal_an_exemption_covers_generated_content_only(tmp_path):
    """Review finding: README.md and everything under todo/ were exempt whole, so a hand edit to the README, or
    a script renamed into todo/, changed reviewed content with no pass reading it."""
    root, h = _history(tmp_path)
    ok, why = _judge(root, also_stage={"README.md": README.replace("Hand-written text.", "Changed by hand.")},
                     **_good(h))
    assert not ok and "staged with the stamp but read by no pass: ['README.md']" in why, why
    ok, why = _judge(root, also_stage={"todo/00-x/run-me.sh": "echo hi\n"}, **_good(h))
    assert not ok and "'todo/00-x/run-me.sh'" in why, why
    # The same, committed after the passes instead of staged.
    (root / "README.md").write_text(README.replace("Hand-written text.", "Changed by hand."))
    _git(root, "add", "README.md")
    _git(root, "commit", "-q", "-m", "hand edit")
    ok, why = _judge(root, **_good(h))
    assert not ok and "changed since it ran: ['README.md']" in why, why
    # A reviewed script renamed into todo/: its removal from where it ran is listed.
    before = _git(root, "rev-parse", "HEAD")
    _git(root, "mv", "scripts/x.sh", "todo/00-x/x.md")
    _git(root, "commit", "-q", "-m", "moved")
    ok, why = _judge(root, **_good(h, round=(before, 2), performance=(before, 3), completion=(before, 4)))
    assert not ok and "'scripts/x.sh'" in why, why


def test_the_post_commit_count_badge_is_not_content(tmp_path):
    """The post-commit hook rewrites README's COUNT-BADGE block after every commit, so a stamp made after any
    commit saw README as changed since its passes ran. Only the block's body is exempt: the markers and the
    text outside them stay content."""
    root, h = _history(tmp_path)
    badge = README.replace('alt="lines-1"', 'alt="lines-2"')
    assert badge != README
    ok, why = _judge(root, also_stage={"README.md": badge}, **_good(h))
    assert ok, why
    gone = README.replace("<!-- COUNT-BADGE:END -->\n", "")
    ok, why = _judge(root, also_stage={"README.md": gone}, **_good(h))
    assert not ok and "['README.md']" in why, why


def test_a_stub_baseline_population_move_is_not_content(tmp_path):
    """Lint Check 7 refuses a stamp unless the stub-lint population (`total`) moves with the items it ticks,
    and the gate refused that same file as unreviewed content: no stamp that ticks a symbol-naming item could
    land. Only the population fields are exempt; the `resolved` floor and an absent old side stay content."""
    root, _h = _history(tmp_path)
    path = gate._STUB_BASELINE
    base = {"resolved": 5, "total": 10, "recorded": "2026-12-01", "raised_by": "a", "why": "w",
            "by_owner": {"todo/a.md": {"occurrences": 4, "resolved": 2}, "todo/b.md": {"occurrences": 6, "resolved": 3}}}
    (root / "scripts" / "lint").mkdir(parents=True, exist_ok=True)
    (root / path).write_text(json.dumps(base, indent=1) + "\n")
    # An old side with no such file is content.
    _git(root, "add", path)
    assert gate._stub_baseline_population_only(root, "HEAD:" + path, ":" + path) is False
    _git(root, "commit", "-q", "-m", "baseline")
    moved = dict(base, total=16, recorded="2026-12-03", raised_by="stamped six refs",
                 by_owner={"todo/a.md": {"occurrences": 10, "resolved": 2}, "todo/b.md": {"occurrences": 6, "resolved": 3}})
    (root / path).write_text(json.dumps(moved, indent=1) + "\n")
    _git(root, "add", path)
    assert gate._stub_baseline_population_only(root, "HEAD:" + path, ":" + path) is True
    assert gate._unread_by_final_pass(root, [path], "HEAD:", ":") == []
    lowered = dict(moved, resolved=4)
    (root / path).write_text(json.dumps(lowered, indent=1) + "\n")
    _git(root, "add", path)
    assert gate._stub_baseline_population_only(root, "HEAD:" + path, ":" + path) is False
    owner_floor = dict(moved, by_owner={"todo/a.md": {"occurrences": 10, "resolved": 1},
                                        "todo/b.md": {"occurrences": 6, "resolved": 3}})
    (root / path).write_text(json.dumps(owner_floor, indent=1) + "\n")
    _git(root, "add", path)
    assert gate._stub_baseline_population_only(root, "HEAD:" + path, ":" + path) is False
    assert gate._unread_by_final_pass(root, [path], "HEAD:", ":") == [path]
    (root / path).write_text("not json\n")
    _git(root, "add", path)
    assert gate._unread_by_final_pass(root, [path], "HEAD:", ":") == [path]


def test_an_older_section_is_judged_exactly_as_before(tmp_path):
    root, h = _history(tmp_path)
    assert _judge(root, adversarial=(h["fix"], 1), consistency=(h["fix"], 2), perf=(h["fix"], 3)) == (True, "")
    # The older rule reads only kernel-shaped paths and does not look at the index; both are unchanged.
    assert _judge(root, also_stage={"scripts/y.sh": "x\n"},
                  adversarial=(h["fix"], 1), consistency=(h["fix"], 2), perf=(h["fix"], 3)) == (True, "")
    ok, why = _judge(root, adversarial=(h["fix"], 1), consistency=(h["fix"], 2))
    assert not ok and "missing: perf" in why and "three-pass" not in why, why
    ok, why = _judge(root, adversarial=(h["build"], 1), consistency=(h["fix"], 2), perf=(h["fix"], 3))
    assert not ok and "source changed since dispatch" in why, why


def test_refusal_one_pass_puts_the_section_on_the_new_rules(tmp_path):
    """The three older stamps cannot be topped up with a single pass, nor a pass set with older kinds."""
    root, h = _history(tmp_path)
    ok, why = _judge(root, adversarial=(h["fix"], 1), consistency=(h["fix"], 2), perf=(h["fix"], 3),
                     round=(h["final"], 4))
    assert not ok and "missing: plan" in why and "missing: completion" in why \
        and "missing: performance" in why, why
    # Passes for another section of the same TODO leave this one on the older rules it started with.
    assert _judge(root, adversarial=(h["fix"], 1), consistency=(h["fix"], 2), perf=(h["fix"], 3),
                  round=(h["final"], 4, "8")) == (True, "")


def test_a_fix_commit_in_a_reviewed_todo_is_not_held_for_a_re_adversarial(tmp_path):
    root, h = _history(tmp_path)
    _judge(root, plan=(h["plan"], 1))
    assert gate._pass_receipts(root, TODO, None)[0], "the plan receipt marks the TODO as reviewed under the pin"
    assert not gate._pass_receipts(root, "todo/other.md", None)[0]


def test_a_broken_pin_does_not_open_the_gate(tmp_path):
    root, h = _history(tmp_path)
    assert gate._blocking_levels(root) == ("P1", "P2")
    (root / ".conclave/reviewers.toml").write_text("schema_version = [")
    assert gate._blocking_levels(root) == gate._BLOCKING_FALLBACK
    ok, why = _judge(root, highest={"completion": "P2"}, **_good(h))
    assert not ok and "completion ended at P2" in why, why


def test_refusal_a_receipt_behind_an_unreadable_line_is_not_trusted(tmp_path):
    """Review finding: a newer blocking receipt cut short while it was written was skipped, and the older
    clean receipt behind it carried the stamp."""
    root, h = _history(tmp_path)
    assert _judge(root, **_good(h)) == (True, "")
    cut = '{"kind": "completion", "todo": "' + TODO + '", "section": 7, "head": "' + h["final"] + '", "rc": 0, "pas'
    ok, why = _judge(root, manifest_tail=cut, **_good(h))
    assert not ok and "cannot be read past a line" in why and "missing: completion" in why, why
    assert _judge(root, manifest_tail="\n  \n", **_good(h)) == (True, ""), "blank lines are not receipts"
    # Cut too short to say which TODO it was for: it may be this one's.
    ok, why = _judge(root, manifest_tail='{"ts": 17943', **_good(h))
    assert not ok and "cannot be read past a line" in why, why
    # An unreadable line that names another TODO is not this one's.
    other = '{"ts": 1795170000, "kind": "completion", "todo": "todo/00-x/TODO-02-other.md", "section": 7, "rc": 0, "pas'
    assert _judge(root, manifest_tail=other + "\n", **_good(h)) == (True, "")
    # Cut inside the todo value, or just before its closing quote: it may still be this one's (review 2026-11-20).
    for cut in ('{"kind": "completion", "todo": "' + TODO[:8], '{"kind": "completion", "todo": "' + TODO):
        ok, why = _judge(root, manifest_tail=cut, **_good(h))
        assert not ok and "cannot be read past a line" in why, (cut, why)
    # Another TODO's receipt torn before its newline, with this TODO's newer one glued on (review 2026-11-20).
    glued = other + '"}{"kind": "completion", "todo": "' + TODO + '", "section": 7, "rc": 0, "highest": "P2"}'
    ok, why = _judge(root, manifest_tail=glued, **_good(h))
    assert not ok and "cannot be read past a line" in why, why
    # This TODO's newer receipt torn inside its timestamp, another TODO's appended to it (review 2026-11-20).
    stamp_cut = '{"ts": 1795170000' + other.replace('"pas', '"pass_checked": true}')
    ok, why = _judge(root, manifest_tail=stamp_cut, **_good(h))
    assert not ok and "cannot be read past a line" in why, why
    # Another TODO's write cut after its section, this TODO's append cut inside the opening ts key.
    ok, why = _judge(root, manifest_tail=other.split(', "rc"')[0] + '{"ts', **_good(h))
    assert not ok and "cannot be read past a line" in why, why


def test_passes_dispatched_again_after_old_corruption_are_accepted(tmp_path):
    """Review finding: an unreadable line OLDER than every required receipt still refused the stamp, so
    dispatching the passes again, the remedy the message offered, never worked."""
    root, h = _history(tmp_path)
    assert _judge(root, manifest_head="{cut short\n", **_good(h)) == (True, "")
    # A pass that is NOT among the newer receipts would have to be looked for past the line.
    ok, why = _judge(root, manifest_head="{cut short\n", **_good(h, performance=None))
    assert not ok and "cannot be read past a line" in why and "missing: performance" in why, why
    # With no receipt of its own in the readable part, a TODO cannot be called an older-shape one either.
    ok, why = _judge(root, manifest_tail="{cut short", adversarial=(h["fix"], 1), consistency=(h["fix"], 2),
                     perf=(h["fix"], 3))
    assert not ok and "cannot be read past a line" in why, why


def test_refusal_a_manifest_that_exists_and_cannot_be_read_is_not_an_empty_one(tmp_path):
    """Review finding: any read error was taken for "no passes", which sent a pass-reviewed section to the
    older rules, where leftover stamps could carry it."""
    import os
    root, h = _history(tmp_path)
    legacy = dict(adversarial=(h["fix"], 1), consistency=(h["fix"], 2), perf=(h["fix"], 3))
    assert _judge(root, **legacy) == (True, "")
    manifest = root / gate._PASS_MANIFEST
    assert gate._pass_receipts(root, TODO, None) == ({}, True)
    manifest.unlink()
    assert gate._pass_receipts(root, TODO, None) == ({}, True), "a manifest that was never written"
    manifest.mkdir()                                  # exists, and reading it fails
    try:
        assert gate._pass_receipts(root, TODO, None) == ({}, False)
    finally:
        manifest.rmdir()
    manifest.write_bytes(b"\xff\xfe not text \xff\n")
    assert gate._pass_receipts(root, TODO, None) == ({}, False)
    if os.geteuid() != 0:
        manifest.write_text("")
        manifest.chmod(0)
        try:
            assert gate._pass_receipts(root, TODO, None) == ({}, False)
        finally:
            manifest.chmod(0o644)


def test_refusal_another_sections_receipt_does_not_lift_the_fix_commit_hold(tmp_path, monkeypatch):
    """Review finding: a plan receipt for section 7 released a locking fix in section 8, an older-shape
    section, from the re-adversarial hold, and nothing later made up for it."""
    root, h = _history(tmp_path)
    for name in ("_skill_entry_stale", "_entry_is_foreign"):
        monkeypatch.setattr(gate, name, lambda *a, **k: False)
    monkeypatch.setattr(gate, "_skill_entry_finished", lambda *a, **k: False)
    progress = root / ".claude/state/skill-progress.json"

    def active(section_args):
        progress.parent.mkdir(parents=True, exist_ok=True)
        progress.write_text(json.dumps({"review-todo-section": {"todo_path": TODO, "args": f"{TODO} {section_args}"}}))

    def hold():
        (root / "src/kernel/a.c").write_text("int a = 1;\nspinlock_t sa_lock;\n")
        _git(root, "add", "src/kernel/a.c")
        try:
            return gate._re_adversarial_trigger_check(root, ["src/kernel/a.c"], [])
        finally:
            _git(root, "reset", "-q", "--hard", "HEAD")

    manifest = root / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps(_receipt("plan", h["plan"], 1, "7")) + "\n")
    active("section 8")
    (root / ".claude/state/last-review-stamps.json").write_text("{}")
    assert gate._active_section(root) == (TODO, "8")
    ok, why = hold()
    assert not ok and "re-adversarial" in why, why
    active("section 7")
    assert hold() == (True, "")
    active("with no section named")
    assert gate._active_section(root) == (TODO, "")
    ok, _why = hold()
    assert not ok, "a section that cannot be identified keeps the hold"
    # Two identifiers that disagree identify nothing (the confirmation pass: section=7 with args naming 8
    # resolved to 7 and released section 8).
    progress.write_text(json.dumps({"review-todo-section": {"todo_path": TODO, "section": 7,
                                                             "args": f"{TODO} section 8"}}))
    assert gate._active_section(root) == (TODO, "")
    ok, _why = hold()
    assert not ok
    progress.write_text(json.dumps({"review-todo-section": {"todo_path": TODO, "section": "7",
                                                             "args": f"{TODO} section 7"}}))
    assert gate._active_section(root) == (TODO, "7") and hold() == (True, "")
    # A broker's registration of a job that was then refused is not a pass.
    manifest.write_text(json.dumps({"kind": "plan", "todo": TODO, "section": 7, "head": h["plan"],
                                    "jobId": "detached:codex-rev-plan-x"}) + "\n")
    ok, why = hold()
    assert not ok and "re-adversarial" in why, why


def test_without_skill_state_the_staged_todo_diff_names_the_section(tmp_path):
    """2026-12-12: lane 14 (Codex) had complete plan and round receipts for its section, but no Claude skill state
    named a section in flight, so a fix commit was held for the old re-adversarial pass. The staged TODO diff
    names the section; changes in two sections, or receipts for another section, still keep the hold."""
    root, h = _history(tmp_path)
    manifest = root / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps(_receipt("plan", h["plan"], 1, "7")) + "\n")
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state/last-review-stamps.json").write_text("{}")
    assert not (root / ".claude/state/skill-progress.json").exists()

    def hold(body):
        (root / "src/kernel/a.c").write_text("int a = 1;\nspinlock_t sa_lock;\n")
        (root / TODO).write_text(body)
        _git(root, "add", "src/kernel/a.c", TODO)
        try:
            return gate._re_adversarial_trigger_check(root, ["src/kernel/a.c"], [TODO])
        finally:
            _git(root, "reset", "-q", "--hard", "HEAD")

    in_seven = BODY.replace("## 7. Seven\n\n- [x] item\n", "## 7. Seven\n\n- [x] item\n- [x] another\n") + "\n"
    assert hold(in_seven) == (True, "")
    in_eight = BODY.replace("## 8. Eight\n\n- [ ] item\n", "## 8. Eight\n\n- [x] item\n") + "\n"
    ok, why = hold(in_eight)
    assert not ok and "re-adversarial" in why, "receipts for section 7 do not release section 8"
    both = in_seven.replace("## 8. Eight\n\n- [ ] item\n", "## 8. Eight\n\n- [x] item\n")
    ok, why = hold(both)
    assert not ok and "re-adversarial" in why, "a commit across two sections names none"
    # The file's own matter (an order table above the sections, a comparison after them) names no section.
    framed = "# X\n\n## Implementation Order\n\n| 7 | [ ] |\n\n" + BODY[len("# X\n\n"):] + "\n## OS Comparison\n\nold\n"
    (root / TODO).write_text(framed)
    _git(root, "commit", "-qam", "framed")
    manifest.write_text(json.dumps(_receipt("plan", _git(root, "rev-parse", "HEAD"), 1, "7")) + "\n")
    ship = framed.replace("| 7 | [ ] |", "| 7 | [x] |").replace("- [x] item\n\n## 8.", "- [x] item\n- [x] another\n\n## 8.") \
        .replace("\nold\n", "\nnew\n")
    assert hold(ship) == (True, "")
    ok, _why = hold(framed.replace("| 7 | [ ] |", "| 7 | [x] |").replace("\nold\n", "\nnew\n"))
    assert not ok, "the file's own matter alone names no section"


def test_skill_state_for_another_todo_leaves_the_staged_diff_to_name_the_section(tmp_path, monkeypatch):
    """2026-12-15: main's review of a native-API section was the skill in flight while main landed lane 13's
    memory-protection section, whose round receipts were complete; the fix commit was held for the old
    re-adversarial pass because the skill state named another file. The staged TODO diff names the section."""
    root, h = _history(tmp_path)
    for name in ("_skill_entry_stale", "_entry_is_foreign"):
        monkeypatch.setattr(gate, name, lambda *a, **k: False)
    monkeypatch.setattr(gate, "_skill_entry_finished", lambda *a, **k: False)
    manifest = root / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps(_receipt("plan", h["plan"], 1, "7")) + "\n")
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state/last-review-stamps.json").write_text("{}")
    other = "todo/02-other/TODO-09-other.md"
    (root / ".claude/state/skill-progress.json").write_text(
        json.dumps({"review-todo-section": {"todo_path": other, "args": f"{other} section 44"}}))
    assert gate._active_section(root) == (other, "44")

    def hold(body):
        (root / "src/kernel/a.c").write_text("int a = 1;\nspinlock_t sa_lock;\n")
        (root / TODO).write_text(body)
        _git(root, "add", "src/kernel/a.c", TODO)
        try:
            return gate._re_adversarial_trigger_check(root, ["src/kernel/a.c"], [TODO])
        finally:
            _git(root, "reset", "-q", "--hard", "HEAD")

    in_seven = BODY.replace("## 7. Seven\n\n- [x] item\n", "## 7. Seven\n\n- [x] item\n- [x] another\n") + "\n"
    assert hold(in_seven) == (True, "")
    in_eight = BODY.replace("## 8. Eight\n\n- [ ] item\n", "## 8. Eight\n\n- [x] item\n") + "\n"
    ok, why = hold(in_eight)
    assert not ok and "re-adversarial" in why, "receipts for section 7 do not release section 8"


def test_the_section_whose_row_the_commit_completes_owns_it(tmp_path):
    """2026-12-16: a section ship that also filed items in another TODO, and in two more sections of its own,
    was judged by the other file's receipts, because that file sorts first and no diff names one section."""
    root, h = _history(tmp_path)
    manifest = root / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps(_receipt("plan", h["plan"], 1, "7")) + "\n")
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state/last-review-stamps.json").write_text("{}")
    (root / "src/kernel/a.c").write_text("int a = 1;\nspinlock_t sa_lock;\n")
    _git(root, "add", "src/kernel/a.c")
    other = "todo/00-first/TODO-01-first.md"

    def hold(flipped):
        return gate._re_adversarial_trigger_check(root, ["src/kernel/a.c"], [other, TODO], flipped)[0]

    assert hold({TODO: ["7"]}) is True
    assert hold({TODO: ["8"]}) is False, "receipts for section 7 do not release section 8"
    assert hold({TODO: ["7", "8"]}) is False, "two rows name no one section"
    assert hold({other: ["7"], TODO: ["7"]}) is False
    assert hold(None) is False


def test_the_committing_process_says_whose_commit_it_is(tmp_path, monkeypatch):
    """2026-12-16: another session's tool call rewrote the shared marker while this one's commit was in its lint,
    so the committer's own section read as foreign and the commit was judged by another file's receipts."""
    import time
    marker = tmp_path / gate._COMMITTING_SESSION_REL
    marker.parent.mkdir(parents=True)
    marker.write_text(json.dumps({"session_id": "watcher", "ts": time.time()}))
    for name in ("CLAUDE_CODE_SESSION_ID", "ANTIGRAVITY_CONVERSATION_ID"):
        monkeypatch.delenv("CLAUDE_CODE_SESSION_ID", raising=False)
        monkeypatch.delenv("ANTIGRAVITY_CONVERSATION_ID", raising=False)
        assert gate._entry_is_foreign(tmp_path, {"session_id": "mine"}), "with no session of its own, the marker"
        monkeypatch.setenv(name, "mine")
        assert not gate._entry_is_foreign(tmp_path, {"session_id": "mine"})
        assert gate._entry_is_foreign(tmp_path, {"session_id": "watcher"})


def test_one_comparison_of_two_commits_is_run_once_and_given_a_short_wait(tmp_path, monkeypatch):
    root, h = _history(tmp_path)
    gate._commit_diffs.clear()
    real, seen = subprocess.check_output, []

    def counting(cmd, **kw):
        if cmd[:2] == ["git", "diff"] and "--cached" not in cmd:
            seen.append((tuple(cmd), kw.get("timeout")))
        return real(cmd, **kw)

    monkeypatch.setattr(gate._proc, "check_output", counting)
    # Three routed passes at one commit before HEAD: one list of changed files serves all of them.
    assert _judge(root, **_good(h)) == (True, "")
    commands = [cmd for cmd, _ in seen]
    assert commands and len(commands) == len(set(commands)), "a comparison of the same two commits ran twice"
    assert all(wait == gate._COMMIT_DIFF_TIMEOUT for _, wait in seen)
    # A comparison that cannot be made is said so; it is not a pass.
    gate._commit_diffs.clear()
    monkeypatch.setattr(gate, "_commit_diff", lambda *a, **k: None)
    ok, why = _judge(root, **_good(h))
    assert not ok and "could not list what changed" in why, why


def test_the_comparisons_share_one_budget_and_stop_when_it_is_spent(tmp_path, monkeypatch):
    root, h = _history(tmp_path)
    # Every routed pass at a different commit, and every comparison timing out: three of them at three seconds
    # each would outlast the hook.
    apart = _good(h, round=(h["build"], 2), performance=(h["fix"], 3), completion=(h["final"], 4))
    gate._commit_diffs.clear()
    gate._commit_diff_deadline.clear()
    clock, waits = [100.0], []

    def slow(_root, *args, timeout=10):
        waits.append(timeout)
        clock[0] += timeout          # it used its whole wait and gave nothing
        return None

    monkeypatch.setattr(gate, "_clock", lambda: clock[0])
    monkeypatch.setattr(gate, "_git_lines", lambda root, *args, timeout=10: (
        slow(root, *args, timeout=timeout) if args[:1] == ("diff",) and "--cached" not in args else
        gate.subprocess.check_output(["git", *args], cwd=str(root), text=True).splitlines()))
    ok, why = _judge(root, **apart)
    assert not ok and "could not" in why, why
    assert sum(waits) <= gate._COMMIT_DIFF_BUDGET and waits == [3, 3], waits
    gate._commit_diffs.clear()
    gate._commit_diff_deadline.clear()


def test_a_section_built_during_an_outage_is_judged_from_its_recorded_base(tmp_path):
    root, h = _history(tmp_path)
    # Built while the reviewer was down, so its plan pass came late: at `final`, after the code.
    late = _good(h, plan=(h["final"], 1), round=(h["docs"], 2), performance=(h["docs"], 3), completion=(h["docs"], 4))
    assert _judge(root, **late) == (True, "")
    owed = root / ".claude/state/review-owed.json"
    owed.write_text(json.dumps([{"todo": TODO, "section": 7, "base": h["plan"], "since": 1}]))
    shown = {k: {"base": h["plan"]} for k in ("round", "performance", "completion")}
    try:
        # The routed reviewer's own passes were based at the late plan pass: they read nothing of the section.
        ok, why = _judge(root, receipt={k: {"base": h["final"]} for k in shown}, **late)
        assert not ok and "round was shown this section from" in why and "performance was shown" in why, why
        # And a receipt that names no base at all is not evidence either.
        ok, why = _judge(root, **late)
        assert not ok and "completion was shown this section from" in why, why
        assert _judge(root, receipt=shown, **late) == (True, "")
        # A record that cannot be read is said so; it is not read as nothing owed.
        owed.write_text("{")
        ok, why = _judge(root, receipt=shown, **late)
        assert not ok and "where this section started could not be read" in why, why
    finally:
        owed.unlink()


def test_refusal_a_stamp_needs_a_pin_that_loads(tmp_path):
    """The blocking levels and the pass cap fall back when the pin cannot be read; the stamp must not."""
    root, h = _history(tmp_path)
    pin = root / ".conclave/reviewers.toml"
    good = pin.read_text()
    cases = (
        (None, "could not be read"),
        ("schema_version = [", "could not be read"),
        # The second reviewer was removed: a pin that still names one is refused, never quietly half-read.
        (good + '\n[second]\nreviewer = "carbon"\n', "could not be read"),
    )
    try:
        for text, want in cases:
            if text is None:
                pin.unlink()
            else:
                pin.write_text(text)
            _git(root, "add", "-A", "--", ".conclave")
            _git(root, "commit", "-q", "--allow-empty", "-m", "pin")
            head = _git(root, "rev-parse", "HEAD")
            ok, why = _judge(root, **_good(h, round=(head, 2), performance=(head, 3), completion=(head, 4)))
            assert not ok and want in why and "reviewer pin" in why, (text, why)
            _git(root, "reset", "-q", "--hard", "HEAD~1")
    finally:
        pin.write_text(good)
    assert _judge(root, **_good(h)) == (True, "")




def test_refusal_a_pass_that_read_uncommitted_changes_does_not_count(tmp_path):
    """Those changes can be discarded before the stamp is staged, so the pass reviewed bytes it never carries."""
    root, h = _history(tmp_path)
    for kind in ("round", "performance", "completion"):
        ok, why = _judge(root, receipt={kind: {"worktree_sha256": "f" * 64}}, **_good(h))
        assert not ok and f"{kind} read uncommitted changes" in why, (kind, why)


def test_refusal_a_replacement_ref_does_not_put_a_pass_in_this_history(tmp_path):
    """A replace ref that grafts another branch under this history: the gate walks stored objects, as the
    candidate reader does, so a pass from that branch is still not in this history."""
    root, h = _history(tmp_path)
    _git(root, "replace", "--graft", h["plan"], h["elsewhere"])
    ok, why = _judge(root, **_good(h, plan=(h["elsewhere"], 1)))
    assert not ok and "not in this history" in why, why


def test_refusal_a_graft_file_refuses_the_stamp(tmp_path):
    root, h = _history(tmp_path)
    (root / ".git/info").mkdir(exist_ok=True)
    (root / ".git/info/grafts").write_text(f"{h['plan']} {h['elsewhere']}\n")
    ok, why = _judge(root, **_good(h))
    assert not ok and "graft file" in why, why


def test_refusal_a_pass_shown_the_section_from_past_its_start(tmp_path):
    """A caller's REVIEW_BASE at the section's second commit: the reviewer saw build..final and never the build
    commit itself, so the pass does not cover the section even though its receipt names the candidate."""
    root, h = _history(tmp_path)
    late = {k: {"base": h["build"]} for k in ("round", "performance", "completion")}
    ok, why = _judge(root, receipt=late, **_good(h))
    assert not ok and "not at or before where it starts" in why, why
    early = {k: {"base": h["plan"]} for k in ("round", "performance", "completion")}
    assert _judge(root, receipt=early, **_good(h)) == (True, "")
    none = {"round": {"base": None}}
    ok, why = _judge(root, receipt=none, **_good(h))
    assert not ok and "no recorded base" in why, why


def test_refusal_a_round_at_the_pass_cap_is_still_held_to_the_section_start(tmp_path):
    """At the pass cap the round's level stops holding the stamp; where it was shown the section from does not."""
    root, h = _history(tmp_path)
    real = gate._caps
    gate._caps = lambda _root, *_section: (1, 0)
    try:
        late = {"round": {"base": h["build"]}}
        ok, why = _judge(root, receipt=late, highest={"round": "P2"}, **_good(h))
        assert not ok and "round was shown this section from" in why, why
        assert _judge(root, highest={"round": "P2"}, **_good(h)) == (True, "")
    finally:
        gate._caps = real


def test_the_graft_lookup_is_made_once_and_briefly(tmp_path):
    root, _h = _history(tmp_path)
    calls = []
    real = gate._git_lines
    gate._git_lines = lambda r, *a, **k: (calls.append(k.get("timeout")), real(r, *a, **k))[1]
    gate._graft_issues.clear()
    try:
        assert gate._graft_issue(root) == "" and gate._graft_issue(root) == ""
    finally:
        gate._git_lines = real
        gate._graft_issues.clear()
    assert calls == [gate._GRAFT_LOOKUP_TIMEOUT] and gate._GRAFT_LOOKUP_TIMEOUT <= 2, calls


def test_one_ancestry_question_is_asked_once(tmp_path):
    """Three passes sharing one base ask git once, inside the budget the commit comparisons share."""
    root, h = _history(tmp_path)
    calls = []
    real = gate._proc.run
    gate._proc.run = lambda cmd, *a, **k: (calls.append(cmd), real(cmd, *a, **k))[1]
    gate._ancestry.clear()
    try:
        for _ in range(3):
            assert gate._git_is_ancestor(root, h["plan"], h["build"])
    finally:
        gate._proc.run = real
        gate._ancestry.clear()
    assert sum("--is-ancestor" in c for c in calls) == 1, calls


def test_refusal_a_round_with_no_verdict_holds_the_stamp_at_the_pass_cap(tmp_path):
    """The cap waives the round's level, never its verdict: a round that ended incomplete (rc 3, a lens it
    did not report) still holds the stamp, beside a completed round with blocking findings, which does not."""
    root, h = _history(tmp_path)
    real = gate._caps
    gate._caps = lambda _root, *_section: (1, 0)
    try:
        ok, why = _judge(root, receipt={"round": {"rc": 3}}, **_good(h))
        assert not ok and "round has no checked, complete receipt" in why, why
        assert _judge(root, highest={"round": "P1"}, **_good(h)) == (True, "")
    finally:
        gate._caps = real


def test_refusal_a_capped_round_from_another_branch_holds_the_stamp(tmp_path):
    """At the cap a round from an abandoned branch can share the plan's base; it read other code, so it
    does not stand in for this candidate's round."""
    root, h = _history(tmp_path)
    real = gate._caps
    gate._caps = lambda _root, *_section: (1, 0)
    try:
        ok, why = _judge(root, receipt={"round": {"head": h["elsewhere"]}}, **_good(h))
        assert not ok and "not in this history" in why, why
        ok, why = _judge(root, receipt={"round": {"worktree_sha256": "0" * 64}}, **_good(h))
        assert not ok and "uncommitted" in why, why
    finally:
        gate._caps = real


def test_the_stamp_path_reads_share_the_hooks_deadline(tmp_path):
    """Reads that each fit their own wait cannot together outlast the hook: once its deadline is spent, every
    further git read is refused (None), so the hook still answers in time, with a refusal."""
    root, _h = _history(tmp_path)
    saved = list(gate._hook_deadline)
    gate._hook_deadline[:] = [time.monotonic() - 1]
    try:
        began = time.monotonic()
        assert gate._git_lines(root, "rev-parse", "HEAD") is None
        assert gate._readme_only_regenerated(root, "HEAD:README.md", "HEAD:README.md") is False
        assert time.monotonic() - began < 0.5
    finally:
        gate._hook_deadline[:] = saved
    assert gate._git_lines(root, "rev-parse", "HEAD")


def test_the_pass_count_stops_at_the_cap(tmp_path, monkeypatch):
    """Asked only whether a section has reached its cap, the count stops there: receipts past the cap (each
    one costs its status reads) are never checked."""
    manifest = tmp_path / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True)
    rows = [json.dumps({"todo": "todo/x.md", "section": 7, "kind": "round"}) for _ in range(10)]
    manifest.write_text("\n".join(rows) + "\n")
    checked = []
    gate._review_pin_path(None)
    import review_pin                    # the one count (review_pin.spent_passes) the gate and round guard share
    monkeypatch.setattr(review_pin, "receipt_complete", lambda e: checked.append(e) or True)
    assert gate._spent_passes(tmp_path, "todo/x.md", "7", 3) == 3 and len(checked) == 3
    checked.clear()
    assert gate._spent_passes(tmp_path, "todo/x.md", "7") == 10 and len(checked) == 10


def test_a_verdict_reached_after_the_deadline_is_a_refusal():
    """A check that stalls past the hook's budget and then returns success inside the watchdog's grace: the
    hook refuses, as the watchdog would have, rather than approve late."""
    def late():
        time.sleep(0.09)
        return 0
    assert gate._with_deadline(0.02, "harness", late) == 2
    assert gate._with_deadline(5.0, "harness", lambda: 0) == 0


def test_the_pass_count_reads_the_manifest_newest_first(tmp_path, monkeypatch):
    """A long history of other sections, then this section's passes: the count reads from the end and stops
    at the cap, so the rows before it are never parsed."""
    manifest = tmp_path / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True)
    other = [json.dumps({"todo": "todo/y.md", "section": 1, "kind": "round"}) for _ in range(2000)]
    mine = [json.dumps({"todo": "todo/x.md", "section": 7, "kind": "round"}) for _ in range(3)]
    manifest.write_text("\n".join(other + mine) + "\n")
    gate._review_pin_path(None)
    import review_pin
    monkeypatch.setattr(review_pin, "receipt_complete", lambda e: True)
    parsed = []
    real = gate.json.loads
    monkeypatch.setattr(gate.json, "loads", lambda s, *a, **k: parsed.append(s) or real(s, *a, **k))
    assert gate._spent_passes(tmp_path, "todo/x.md", "7", 3) == 3 and len(parsed) <= 3, len(parsed)


def test_section_ship_accepts_round_receipt_without_claude_session_state(tmp_path):
    """Any writer shipping via --git-hook-mode passes without Claude's
    last-codex-review.json or skill-progress.json when a checked, complete Astra `round`
    receipt covers the promoted section on the current history, and is refused without it.
    """
    root, h = _history(tmp_path)
    io_header = "# X\n\n## Implementation Order\n\n| Order | Deliverable | Status |\n| :---: | --- | :---: |\n"
    row_7_open = "| 7 | Seven | [ ] |\n"
    row_7_done = "| 7 | Seven | [x] |\n"
    row_8_open = "| 8 | Eight | [ ] |\n"
    row_8_done = "| 8 | Eight | [x] |\n"
    body = io_header + row_7_open + row_8_open + "\n## 7. Seven\n\n- [ ] item\n\n## 8. Eight\n\n- [ ] item\n"
    (root / ".gitignore").write_text(".claude/state/\nbuild/\n")
    (root / TODO).write_text(body)
    (root / "src/kernel/a.c").write_text("int a = 2;\n")
    (root / "src/kernel/f_or_d").write_text("int f = 1;\n")
    _git(root, "add", "-A", "--", ".gitignore", TODO, "src/kernel/a.c", "src/kernel/f_or_d")
    _git(root, "commit", "-q", "-m", "impl start")
    impl_head = _git(root, "rev-parse", "HEAD")

    # Stage a section-ship commit (source change + IO row 7 flip) with a fresh build log.
    (root / "src/kernel/a.c").write_text("int a = 3;\n")
    (root / TODO).write_text(body.replace(row_7_open, row_7_done))
    build_log = root / "build/build.log"
    build_log.parent.mkdir(parents=True, exist_ok=True)
    build_log.write_text("=== BUILD OK ===\n")
    src_mtime = (root / "src/kernel/a.c").stat().st_mtime
    import os
    os.utime(build_log, (src_mtime + 5, src_mtime + 5))
    _git(root, "add", "--", "src/kernel/a.c", TODO)

    def _run_hook() -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(REPO / ".claude/hooks/section_commit_gate.py"), "--git-hook-mode"],
            cwd=root, capture_output=True, text=True, timeout=60,
        )

    manifest = root / gate._PASS_MANIFEST
    manifest.parent.mkdir(parents=True, exist_ok=True)
    cur_head, idx_tree, wt_sha = gate._current_candidate(root)
    assert cur_head == impl_head and idx_tree.startswith("staged-") and len(wt_sha) == 64

    # 1. No round receipt -> refused.
    r = _run_hook()
    assert r.returncode == 2 and "last-codex-review.json missing" in r.stderr, r.stderr

    # 2. Bad round receipts (wrong section, unchecked, incomplete rc, unrelated branch,
    #    missing index_tree, mismatched index_tree, mismatched worktree_sha256) -> refused.
    for bad in (
        _receipt("round", impl_head, 1, section="8", index_tree=idx_tree, worktree_sha256=wt_sha),
        _receipt("round", impl_head, 1, section="7", pass_checked=False, index_tree=idx_tree, worktree_sha256=wt_sha),
        _receipt("round", impl_head, 1, section="7", rc=1, index_tree=idx_tree, worktree_sha256=wt_sha),
        _receipt("round", h["elsewhere"], 1, section="7", index_tree=idx_tree, worktree_sha256=wt_sha),
        _receipt("round", impl_head, 1, section="7", worktree_sha256=wt_sha),
        _receipt("round", impl_head, 1, section="7", index_tree="staged-" + "0" * 64, worktree_sha256=wt_sha),
        _receipt("round", impl_head, 1, section="7", index_tree=idx_tree, worktree_sha256="0" * 64),
    ):
        manifest.write_text(json.dumps(bad) + "\n")
        r = _run_hook()
        assert r.returncode == 2, (bad, r.stderr)

    # 3. Checked, complete Astra round receipt bound to HEAD + index_tree + worktree_sha256 -> allowed.
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_tree, worktree_sha256=wt_sha),
    ) + "\n")
    r = _run_hook()
    assert r.returncode == 0, r.stderr

    # 3b. Staging unreviewed edits after the round receipt on the same HEAD invalidates index_tree -> refused.
    (root / "src/kernel/a.c").write_text("int a = 4;\n")
    _git(root, "add", "--", "src/kernel/a.c")
    r = _run_hook()
    assert r.returncode == 2, r.stderr

    # 3c. Partial-staging split: round dispatched with unstaged v4 while v3 is staged must be refused
    #     both while v4 is on disk and after reverting working a.c back to v3 (worktree_sha256 mismatch),
    #     including quoted/glob-like filenames returned verbatim via `git diff --cached -z`.
    (root / "src/kernel/a.c").write_text("int a = 3;\n")
    _git(root, "add", "--", "src/kernel/a.c")
    (root / "src/kernel/a.c").write_text("int a = 4;\n")
    _, idx_split, wt_split = gate._current_candidate(root)
    assert idx_split == idx_tree and wt_split != wt_sha
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_split, worktree_sha256=wt_split),
    ) + "\n")
    assert _run_hook().returncode == 2
    (root / "src/kernel/a.c").write_text("int a = 3;\n")
    assert _run_hook().returncode == 2

    special_rel = 'src/kernel/a "q" [1].c'
    (root / special_rel).write_text("int q = 1;\n")
    _git(root, "--literal-pathspecs", "add", "--", special_rel)
    (root / special_rel).write_text("int q = 2;\n")
    os.utime(build_log, ((root / special_rel).stat().st_mtime + 10, (root / special_rel).stat().st_mtime + 10))
    _, idx_q_split, wt_q_split = gate._current_candidate(root)
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_q_split, worktree_sha256=wt_q_split),
    ) + "\n")
    assert _run_hook().returncode == 2
    (root / special_rel).write_text("int q = 1;\n")
    os.utime(build_log, ((root / special_rel).stat().st_mtime + 10, (root / special_rel).stat().st_mtime + 10))
    assert _run_hook().returncode == 2
    (root / special_rel).write_text("int q = 2;\n")
    _git(root, "--literal-pathspecs", "add", "--", special_rel)
    os.utime(build_log, ((root / special_rel).stat().st_mtime + 10, (root / special_rel).stat().st_mtime + 10))
    _, idx_q_clean, wt_q_clean = gate._current_candidate(root)
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_q_clean, worktree_sha256=wt_q_clean),
    ) + "\n")
    assert _run_hook().returncode == 0
    _git(root, "--literal-pathspecs", "rm", "-f", "--", special_rel)

    # 3d. Staged deletion recreated on disk before review creates a deletion/worktree split -> refused
    #     even with a matching round receipt; removing the recreated file allows clean deletion commit.
    _git(root, "rm", "-f", "--", "src/kernel/a.c")
    (root / "src/kernel").mkdir(parents=True, exist_ok=True)
    (root / "src/kernel/a.c").write_text("int a = 99;\n")
    os.utime(build_log, ((root / "src/kernel/a.c").stat().st_mtime + 10, (root / "src/kernel/a.c").stat().st_mtime + 10))
    _, idx_del, wt_del = gate._current_candidate(root)
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_del, worktree_sha256=wt_del),
    ) + "\n")
    assert _run_hook().returncode == 2
    (root / "src/kernel/a.c").unlink()
    _, idx_del_clean, wt_del_clean = gate._current_candidate(root)
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_del_clean, worktree_sha256=wt_del_clean),
    ) + "\n")
    assert _run_hook().returncode == 0
    (root / "src/kernel").mkdir(parents=True, exist_ok=True)
    (root / "src/kernel/a.c").write_text("int a = 3;\n")
    _git(root, "add", "--", "src/kernel/a.c")
    os.utime(build_log, ((root / "src/kernel/a.c").stat().st_mtime + 10, (root / "src/kernel/a.c").stat().st_mtime + 10))

    # 3e. File-to-directory replacement (D f_or_d + A f_or_d/sub.c) and GIT_GLOB_PATHSPECS=1 stay valid.
    _git(root, "rm", "-f", "--", "src/kernel/f_or_d")
    (root / "src/kernel/f_or_d").mkdir(parents=True, exist_ok=True)
    (root / "src/kernel/f_or_d/sub.c").write_text("int s = 1;\n")
    _git(root, "add", "--", "src/kernel/f_or_d/sub.c")
    f2d_status = _git(root, "diff", "--cached", "--no-renames", "--name-status")
    assert "D\tsrc/kernel/f_or_d" in f2d_status and "A\tsrc/kernel/f_or_d/sub.c" in f2d_status, f2d_status
    os.utime(build_log, ((root / "src/kernel/f_or_d/sub.c").stat().st_mtime + 10, (root / "src/kernel/f_or_d/sub.c").stat().st_mtime + 10))
    _, idx_f2d, wt_f2d = gate._current_candidate(root)
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_f2d, worktree_sha256=wt_f2d),
    ) + "\n")
    r_glob = subprocess.run(
        [sys.executable, str(REPO / ".claude/hooks/section_commit_gate.py"), "--git-hook-mode"],
        cwd=root, env={**os.environ, "GIT_GLOB_PATHSPECS": "1"}, capture_output=True, text=True, timeout=60,
    )
    assert r_glob.returncode == 0, r_glob.stderr
    _git(root, "rm", "-rf", "--", "src/kernel/f_or_d")
    _git(root, "checkout", "HEAD", "--", "src/kernel/f_or_d")

    # Restore matching round receipt before checking multi-section promotion.
    manifest.write_text(json.dumps(
        _receipt("round", impl_head, 1, section="7", index_tree=idx_tree, worktree_sha256=wt_sha),
    ) + "\n")
    assert _run_hook().returncode == 0

    # 4. Two sections flipped in one commit (7 and 8) with only section 7 receipt -> refused.
    (root / TODO).write_text(body.replace(row_7_open, row_7_done).replace(row_8_open, row_8_done))
    _git(root, "add", "--", TODO)
    r = _run_hook()
    assert r.returncode == 2, r.stderr



def test_an_exhausted_stamp_reads_its_follow_up_once(tmp_path, monkeypatch):
    """Performance pass of section 77: the gate re-read the staged TODO for the plan, each owed pass and the
    follow-up check, each with a fresh git budget against the hook's ten seconds."""
    calls = []
    real = gate._staged_texts
    monkeypatch.setattr(gate, "_staged_texts", lambda *a, **k: (calls.append(1), real(*a, **k))[1])
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    root, _h = _history(tmp_path)
    for _ in range(4):
        gate._follow_up_items(root, TODO, "7")
    assert len(calls) == 1


def test_past_the_ceiling_an_off_history_plan_is_owed_to_the_follow_up(tmp_path, monkeypatch):
    """Completion pass of section 77: a rebase that left the checked plan's head off history after the last slot
    was spent made the stamp impossible: the plan was rejected as cross-branch, and the dispatcher refuses a
    replacement past the ceiling. A plan confirmed off history is owed to the follow-up like any other pass."""
    import review_spawn
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [])   # these receipts carry no transcript
    root, h = _history(tmp_path)
    cap, closing = gate._caps(root)
    spent = "".join(json.dumps(_receipt("round", h["build"], 0, highest="P2", jobId=f"spent:{i}")) + "\n" for i in range(cap + closing))
    off = _git(root, "commit-tree", f"{h['plan']}^{{tree}}", "-m", "rebased away")
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)\n\n", 1))
    _git(root, "commit", "-qam", "follow-up")
    ok, why = _judge(root, manifest_head=spent, **_good(h, plan=(off, 1)))
    assert not ok and "not in this history" in why and "plan pass is owed" in why, why
    todo.write_text(todo.read_text().replace("> **Spawned-by:** section 7 (review)\n\n",
                                             "> **Spawned-by:** section 7 (review)\n\n- [ ] the plan pass on history\n\n", 1))
    _git(root, "commit", "-qam", "owe the plan")
    ok, why = _judge(root, manifest_head=spent, **_good(h, plan=(off, 1)))
    assert ok, why


def _moved_history(tmp_path, hunk=""):
    """A worker reviewed plan..worker (one source commit); main moved on with an unrelated tooling commit; the
    worker's commit was cherry-picked onto main. With `hunk`, the picked commit was then amended to that content
    (a conflict resolution that changed the reviewed change). Returns (root, heads, moved receipt fields)."""
    root = tmp_path / "repo"
    root.mkdir()
    _git(root, "init", "-q", "-b", "main")
    (root / "README.md").write_text(README)
    (root / ".conclave").mkdir()
    (root / ".conclave/reviewers.toml").write_text(_pin())
    (root / TODO).parent.mkdir(parents=True, exist_ok=True)
    (root / TODO).write_text(BODY)
    (root / "src/kernel").mkdir(parents=True)
    (root / "src/kernel/a.c").write_text("int a;\n")
    _git(root, "add", "-A")
    _git(root, "commit", "-q", "-m", "plan")
    h = {"plan": _git(root, "rev-parse", "HEAD")}
    _git(root, "checkout", "-q", "-b", "worker")
    (root / "src/kernel/a.c").write_text("int a = 1;\n")
    _git(root, "commit", "-q", "-am", "worker build")
    h["worker"] = _git(root, "rev-parse", "HEAD")
    _git(root, "checkout", "-q", "main")
    (root / "scripts").mkdir()
    (root / "scripts/other.sh").write_text("echo other\n")
    _git(root, "add", "-A")
    _git(root, "commit", "-q", "-m", "main moved on")
    _git(root, "cherry-pick", h["worker"])
    if hunk:
        (root / "src/kernel/a.c").write_text(hunk)
        _git(root, "commit", "-q", "--amend", "-a", "--no-edit")
    h["picked"] = _git(root, "rev-parse", "HEAD")
    moved = {"moved_from": _git(root, "rev-parse", "HEAD^"), "moved_to": h["picked"],
             "moved_src_base": h["plan"], "base": h["plan"]}
    return root, h, moved


def test_a_reviewed_range_cherry_picked_onto_a_newer_base_is_covered(tmp_path):
    # The chain read plan..worker on the worker's branch; main took the same change on a newer base. The gate
    # recomputes both changes and credits the imported receipts at moved_to (section 91 of the
    # automation-hardening TODO).
    root, h, moved = _moved_history(tmp_path)
    passes = dict(plan=(h["plan"], 1), round=(h["worker"], 2), performance=(h["worker"], 3),
                  completion=(h["worker"], 4))
    over = {k: dict(moved) for k in ("round", "performance", "completion")}
    assert _judge(root, receipt=over, **passes) == (True, "")
    # Without the import's fields the worker's head is simply another branch.
    ok, why = _judge(root, receipt={k: {"base": h["plan"]} for k in over}, **passes)
    assert not ok and "not in this history (cross-branch)" in why, why


def test_refusal_the_same_range_with_one_hunk_changed_is_not_covered(tmp_path):
    root, h, moved = _moved_history(tmp_path, hunk="int a = 2;\n")
    passes = dict(plan=(h["plan"], 1), round=(h["worker"], 2), performance=(h["worker"], 3),
                  completion=(h["worker"], 4))
    ok, why = _judge(root, receipt={k: dict(moved) for k in ("round", "performance", "completion")}, **passes)
    assert not ok and "does not make the same change" in why, why
    # A whitespace-only change is a change too: the identity is the exact bytes, not a patch-id.
    (tmp_path / "ws").mkdir()
    root2, h2, moved2 = _moved_history(tmp_path / "ws", hunk="int a  = 1;\n")
    passes2 = dict(plan=(h2["plan"], 1), round=(h2["worker"], 2), performance=(h2["worker"], 3),
                   completion=(h2["worker"], 4))
    ok2, why2 = _judge(root2, receipt={k: dict(moved2) for k in ("round", "performance", "completion")}, **passes2)
    assert not ok2 and "does not make the same change" in why2, why2


def test_refusal_a_moved_receipt_whose_integration_is_not_in_this_history(tmp_path):
    root, h, moved = _moved_history(tmp_path)
    passes = dict(plan=(h["plan"], 1), round=(h["worker"], 2), performance=(h["worker"], 3),
                  completion=(h["worker"], 4))
    gone = {**moved, "moved_to": h["worker"], "moved_from": h["plan"]}   # the worker branch is not main's history
    ok, why = _judge(root, receipt={k: dict(gone) for k in ("round", "performance", "completion")}, **passes)
    assert not ok and "integrated at" in why and "cross-branch" in why, why


def test_a_follow_up_in_the_continuation_file_satisfies_the_stamp(tmp_path):
    """Operator, 2026-12-04: a TODO at its 99-section cap files its follow-ups in the file it continues in
    (review_spawn.py). The gate follows the full file's `> **Continued in:**` line to find them, and a provenance
    line naming another file never counts for the continuation's own section of that number."""
    root, _h = _history(tmp_path)
    todo = root / TODO
    cont = todo.parent / "TODO-99-continued.md"
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    assert gate._follow_up_items(root, TODO, "7") == []
    first = todo.read_text().index("\n## ") + 1
    text = todo.read_text()
    todo.write_text(text[:first] + "> **Continued in:** [TODO-99](TODO-99-continued.md)\n\n" + text[first:])
    cont.write_text("# Continued\n\n## 1. Section 7's open findings\n\n"
                    f"> **Spawned-by:** section 7 (review) of [{todo.stem} section 7]({todo.name}#7-seven)\n\n"
                    "- [ ] the open finding\n")
    _git(root, "add", str(cont))
    _git(root, "commit", "-qam", "continue")
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    assert gate._follow_up_items(root, TODO, "7") == ["- [ ] the open finding"]
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    rel = str(cont.relative_to(root))
    assert gate._follow_up_items(root, rel, "7") == []        # not the continuation's own section 7's follow-up


def test_a_stopped_chain_stamps_like_a_capped_one_once_its_findings_are_filed(tmp_path):
    """The spiral detector's threshold: the spiral detector's stop ends the round loop as the cap does. The stamp reads the
    stop the dispatcher recorded (review_pin.active_stop): the round need not be clean, the open findings must be
    filed; a cleared redesign lifts a first stop, and the round must then be clean again."""
    root, h = _history(tmp_path)
    stuck = _good(h, round=(h["build"], 2))
    ok, why = _judge(root, highest={"round": "P2"}, **stuck)
    assert not ok and "round" in why, why                              # no stop: the round holds the stamp
    ledger = root / ".claude/overnight/reviews/stops.jsonl"
    ledger.parent.mkdir(parents=True, exist_ok=True)
    owed = {"classified": True, "nit_acts": True,
            "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"}]}
    ledger.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h["build"],
                                  "trigger": "direct:2#plateau", "stop": "plateau", "follow_up_only": False,
                                  **owed}) + "\n")
    ok, why = _judge(root, highest={"round": "P2"}, **stuck)
    assert not ok and "spiral detector stopped" in why and "--stop" in why, why   # file the findings first
    ok, why = _judge(root, highest={"round": "P2", "performance": "P2"}, **stuck)
    assert not ok and "performance ended at P2" in why, why            # the closing passes still hold it
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)\n\n"
                                             "- [ ] The pane survives a crash\n\n", 1))
    _git(root, "commit", "-qam", "file the open findings")
    ok, why = _judge(root, highest={"round": "P2"}, **stuck)
    assert ok, why
    redesign = json.dumps(_receipt("plan", h["build"], 0, jobId="direct:redesign", redesign_of="direct:2#plateau")) + "\n"
    ok, why = _judge(root, highest={"round": "P2"}, manifest_head=redesign, **stuck)
    assert not ok and "round" in why, why                              # a cleared redesign lifts the stop
    ledger.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h["elsewhere"],
                                  "trigger": "x#plateau", "stop": "plateau", "follow_up_only": True, **owed}) + "\n")
    ok, why = _judge(root, highest={"round": "P2"}, **stuck)
    assert ok, why              # every recorded stop counts, whatever its history (round 3 of the threshold)


def test_a_stop_binds_the_stamp_to_its_own_findings_and_an_all_nit_end_files_nothing(tmp_path):
    """The spiral detector's threshold (plan pass, 2026-12-04): any open follow-up item does not satisfy a stop; each finding
    the stop obliges the section to file must be there. An end (every open finding nit-picking) stamps with
    nothing filed. A cleared redesign lifts the round rules back and owes every finding in the section itself."""
    root, h = _history(tmp_path)
    stuck = _good(h, round=(h["build"], 2))
    ledger = root / ".claude/overnight/reviews/stops.jsonl"
    ledger.parent.mkdir(parents=True, exist_ok=True)

    def stop(**over):
        rec = {"type": "stop", "todo": TODO, "section": 7, "head": h["build"], "trigger": "direct:2#plateau",
               "stop": "plateau", "follow_up_only": False, "classified": True, "nit_acts": True,
               "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"},
                            {"title": "The docs page names the old flag", "verdict": "outside"},
                            {"title": "The label says stop", "verdict": "nit"}]}
        rec.update(over)
        ledger.write_text(json.dumps(rec) + "\n")
    todo = root / TODO
    todo.write_text(todo.read_text().replace(
        "## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)\n\n- [ ] An older finding\n\n", 1))
    _git(root, "commit", "-qam", "an older follow-up")
    stop()
    ok, why = _judge(root, highest={"round": "P2"}, **stuck)
    assert not ok and "The pane survives a crash" in why and "The docs page" in why, why
    assert "The label says stop" not in why                            # nit-picking is never filed
    todo.write_text(todo.read_text().replace("- [ ] An older finding\n", "- [ ] An older finding\n"
                                             "- [ ] The pane survives a crash\n- [ ] The docs page names the old flag\n"))
    _git(root, "commit", "-qam", "file the stop's findings")
    ok, why = _judge(root, highest={"round": "P2"}, **stuck)
    assert ok, why
    (tmp_path / "end").mkdir()
    root2, h2 = _history(tmp_path / "end")
    ledger2 = root2 / ".claude/overnight/reviews/stops.jsonl"
    ledger2.parent.mkdir(parents=True, exist_ok=True)
    ledger2.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h2["build"],
                                   "trigger": "direct:2#plateau", "stop": "plateau", "classified": True, "end": True,
                                   "nit_acts": True, "findings": [{"title": "The label says stop", "verdict": "nit"}]}) + "\n")
    ok, why = _judge(root2, highest={"round": "P2"}, **_good(h2, round=(h2["build"], 2)))
    assert ok, why                                                     # ended: no clean round, nothing filed
    todo.write_text(todo.read_text().replace("- [ ] The docs page names the old flag\n", ""))
    _git(root, "commit", "-qam", "drop the outside item")
    redesign = json.dumps(_receipt("plan", h["build"], 0, jobId="direct:redesign",
                                   redesign_of="direct:2#plateau")) + "\n"
    ok, why = _judge(root, manifest_head=redesign, **_good(h))
    # A cleared redesign reopens the section: every finding is still owed, as an item of section 7 itself or of
    # its follow-up (where an earlier filing put it never decides the stamp), ticked as the redesign fixes it.
    assert not ok and "The docs page names the old flag" in why and "The pane survives" not in why, why
    todo.write_text(todo.read_text().replace("## 8. Eight\n", "- [x] The pane survives a crash\n"
                                             "- [ ] The docs page names the old flag\n\n## 8. Eight\n", 1))
    _git(root, "commit", "-qam", "file the redesigned stop's findings in the section itself")
    ok, why = _judge(root, manifest_head=redesign, **_good(h))
    assert ok, why


def test_one_filed_item_never_satisfies_two_findings_that_share_a_prefix():
    """Round 1 of the spiral detector's threshold: the stamp matched the first 60 characters of a title anywhere in
    the follow-up's lines, so filing one of two findings that share a long lead satisfied both."""
    a = "The recovery pane keeps a stale handle after the worker restarts and the rollback fails"
    b = "The recovery pane keeps a stale handle after the worker restarts and the rollback is skipped"
    assert a[:60] == b[:60]
    lines = ["- [ ] " + a, "  - P2, round pass at `aaaaaaaaa`"]
    assert gate._unfiled([a, b], lines) == [b]
    assert gate._unfiled([a, b], lines + ["- [x] " + b]) == []


def test_a_stopped_round_is_the_round_evidence_on_any_history_or_tree(tmp_path):
    """Round 4 of the spiral detector's threshold: a stop on a round that read uncommitted changes, or whose
    commit a rebase removed, left the stamp asking for a round the stop refuses. The recorded stop is the round
    evidence; once its findings are filed the section stamps, and the closing passes still read the candidate."""
    root, h = _history(tmp_path)
    ledger = root / ".claude/overnight/reviews/stops.jsonl"
    ledger.parent.mkdir(parents=True, exist_ok=True)
    ledger.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h["elsewhere"],
                                  "trigger": "direct:2#plateau", "stop": "plateau", "follow_up_only": True,
                                  "classified": True, "nit_acts": True,
                                  "findings": [{"title": "The pane survives a crash", "verdict": "mechanism"}]}) + "\n")
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)"
                                             "\n\n- [ ] The pane survives a crash\n\n", 1))
    _git(root, "commit", "-qam", "file the open findings")
    for round_at in (dict(round=(h["elsewhere"], 2)), dict(round=(h["final"], 2))):
        ok, why = _judge(root, highest={"round": "P2"}, receipt={"round": {"worktree_sha256": "f" * 64}},
                         **_good(h, **round_at))
        assert ok, why
    ok, why = _judge(root, highest={"round": "P2", "performance": "P2"}, **_good(h, round=(h["elsewhere"], 2)))
    assert not ok and "performance ended at P2" in why, why


def test_a_failed_round_after_the_stop_does_not_hold_the_stamp(tmp_path):
    """Redesign plan of the spiral detector's threshold: a round retry that failed after the stopped wave was the
    newest round receipt, and the stamp asked for a round the stop refuses. The stop alone is the round evidence."""
    root, h = _history(tmp_path)
    ledger = root / ".claude/overnight/reviews/stops.jsonl"
    ledger.parent.mkdir(parents=True, exist_ok=True)
    ledger.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h["final"],
                                  "trigger": "direct:2#plateau", "stop": "plateau", "follow_up_only": True,
                                  "classified": True, "nit_acts": True, "findings": []}) + "\n")
    ok, why = _judge(root, receipt={"round": {"rc": 1, "pass_checked": False}}, **_good(h))
    assert ok, why


def test_a_stopped_round_hidden_by_an_unreadable_line_is_not_owed(tmp_path):
    """Third redesign plan of the spiral detector's threshold: a damaged manifest line hiding the stopped round made
    the stamp ask for a round the stop refuses. A pass the stop does not stand for is still owed."""
    root, h = _history(tmp_path)
    ledger = root / ".claude/overnight/reviews/stops.jsonl"
    ledger.parent.mkdir(parents=True, exist_ok=True)
    ledger.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h["final"],
                                  "trigger": "direct:2#plateau", "stop": "plateau", "follow_up_only": True,
                                  "classified": True, "nit_acts": True, "findings": []}) + "\n")
    hidden = json.dumps(_receipt("round", h["final"], 2)) + "\n{damaged\n"
    ok, why = _judge(root, manifest_head=hidden, plan=(h["plan"], 1), performance=(h["final"], 3),
                     completion=(h["final"], 4))
    assert ok, why
    ok, why = _judge(root, manifest_head=json.dumps(_receipt("performance", h["final"], 3)) + "\n{damaged\n",
                     plan=(h["plan"], 1), completion=(h["final"], 4))
    assert not ok and "cannot be read past a line" in why, why


def test_a_follow_up_spelled_with_the_section_sign_counts(tmp_path):
    """Sixth redesign plan of the spiral detector's threshold: the filer appends to a `Spawned-by: \u00a7N (review)`
    follow-up (two exist in the bootloader recovery roadmap), but the stamp matched only `section N`."""
    root, h = _history(tmp_path)
    ledger = root / ".claude/overnight/reviews/stops.jsonl"
    ledger.parent.mkdir(parents=True, exist_ok=True)
    ledger.write_text(json.dumps({"type": "stop", "todo": TODO, "section": 7, "head": h["final"],
                                  "trigger": "direct:2#plateau", "stop": "plateau", "follow_up_only": True,
                                  "classified": True, "nit_acts": True,
                                  "findings": [{"title": "The pane survives a crash", "verdict": "outside"}]}) + "\n")
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** \u00a77 (review)\n\n"
                                             "- [ ] The pane survives a crash\n\n", 1))
    _git(root, "commit", "-qam", "file the finding under a section-sign provenance")
    ok, why = _judge(root, **_good(h))
    assert ok, why


def test_an_exhausted_stamp_owes_no_follow_up_once_nothing_is_open_or_the_lineage_ended(tmp_path, monkeypatch):
    """The follow-up lineage rule: past the cap a follow-up holds what the last passes left open. With nothing open (each
    finding re-checked by a later pass) none is owed; when the lineage ended only a P1 is; a recorded smart exit
    over exactly this open set (no P1) settles it once the use acts."""
    import review_spawn
    import mechanics
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    p2 = ("an open P2", "P2", "round", "abc", "", "")
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [])
    assert gate._follow_up_issue(root, TODO, "7") == []
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [p2])
    assert gate._follow_up_issue(root, TODO, "7")
    monkeypatch.setattr(review_spawn, "lineage_verdict", lambda lines, n, f, deep=False, load=None: ([], "**Lineage ended:** x"))
    assert gate._follow_up_issue(root, TODO, "7") == []
    monkeypatch.setattr(review_spawn, "lineage_verdict",
                        lambda lines, n, f, deep=False, load=None: ([x for x in f if x[1] == "P1"], "**Lineage ended:** x"))
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [p2, ("a P1", "P1", "round", "abc", "", "")])
    assert gate._follow_up_issue(root, TODO, "7")                 # a P1 always files
    monkeypatch.setattr(review_spawn, "lineage_verdict", lambda lines, n, f, deep=False, load=None: (f, None))
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [p2])
    todo = root / TODO
    note = f"{review_spawn.SORTED} all nit (digest {review_spawn.exit_digest(root, TODO, '7', [p2])}), so none is filed."
    todo.write_text(todo.read_text().replace("- [x] item\n", "- [x] item\n\n" + note + "\n", 1))
    _git(root, "add", "-A")
    gate._STAGED_CACHE.clear()
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: False)
    assert gate._follow_up_issue(root, TODO, "7")                 # the smart exit is report-only
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: use == "smart-exit")
    assert gate._follow_up_issue(root, TODO, "7") == []
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [p2, ("another", "P2", "round", "abc", "", "")])
    assert gate._follow_up_issue(root, TODO, "7")                 # the record names another set


def test_a_stop_whose_lineage_ended_owes_only_its_p1(tmp_path, monkeypatch):
    """The follow-up lineage rule: the stop route reads the same lineage verdict when no open follow-up holds the
    generation: an ended lineage owes only its P1 findings."""
    import review_spawn
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    p2 = ("an open P2", "P2", "round", "abc", "", "")
    p1 = ("an open P1", "P1", "round", "abc", "", "")
    monkeypatch.setattr(review_spawn, "stop_findings", lambda *a, **k: [p2])
    assert gate._stop_filing_issue(root, TODO, "7")
    monkeypatch.setattr(review_spawn, "lineage_verdict",
                        lambda lines, n, f, deep=False, load=None: ([x for x in f if x[1] == "P1"], "**Lineage ended:** x"))
    assert gate._stop_filing_issue(root, TODO, "7") == []
    monkeypatch.setattr(review_spawn, "stop_findings", lambda *a, **k: [p2, p1])
    why = gate._stop_filing_issue(root, TODO, "7")
    assert why and "an open P1" in why[0] and "an open P2" not in why[0]



def test_an_unrelated_follow_up_item_does_not_stand_for_an_open_cap_finding(tmp_path, monkeypatch):
    """Round pass of the lineage rule: past the cap each open finding must be an item of the follow-up; one item
    filed for something else is no filing."""
    import review_spawn
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)"
                                             "\n\n- [ ] An earlier P2\n", 1))
    _git(root, "add", "-A")
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [("A new P1", "P1", "round", "abc", "", "")])
    why = gate._follow_up_issue(root, TODO, "7")
    assert why and "A new P1" in why[0]
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [("An earlier P2", "P2", "round", "abc", "", "")])
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    assert gate._follow_up_issue(root, TODO, "7") == []
    # A parent item of the same title is no filing in the follow-up.
    todo.write_text(todo.read_text().replace("- [x] item\n", "- [x] item\n- [x] Only in the parent\n", 1))
    _git(root, "add", "-A")
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [("Only in the parent", "P2", "round", "abc", "", "")])
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    assert gate._follow_up_issue(root, TODO, "7")

    def unreadable(*a):
        raise review_spawn.review_gates.Indeterminate("a transcript is gone")
    monkeypatch.setattr(review_spawn, "cap_findings", unreadable)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    why = gate._follow_up_issue(root, TODO, "7")
    assert why and "could not be read" in why[0]


def test_a_recorded_lineage_end_binds_its_terminal_follow_up(tmp_path, monkeypatch):
    """Round pass of the lineage rule: once the terminal P1 child exists, the stamp still owes only the P1."""
    import review_spawn
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    todo = root / TODO
    todo.write_text(todo.read_text().replace("- [x] item\n", "- [x] item\n\n" + review_spawn.ENDED + " x\n", 1)
                    .replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)\n\n"
                             "- [ ] The kept P1\n", 1))
    _git(root, "add", "-A")
    found = [("The kept P1", "P1", "round", "abc", "", ""), ("A dropped P2", "P2", "round", "abc", "", "")]
    monkeypatch.setattr(review_spawn, "stop_findings", lambda *a, **k: found)
    assert gate._stop_filing_issue(root, TODO, "7") == []
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: found)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    assert gate._follow_up_issue(root, TODO, "7") == []



def test_the_stamp_walks_ancestor_files_as_the_index_holds_them(tmp_path):
    root, _h = _history(tmp_path)
    other = root / "todo/00-x/TODO-02-y.md"
    other.write_text("# y\n\n## 3. Three\n\n- [ ] staged\n")
    _git(root, "add", "-A")
    other.write_text("# y\n\n## 3. Three\n\n- [ ] unstaged edit\n")
    load = gate._staged_sibling_loader(root, TODO)
    assert "- [ ] staged" in load("TODO-02-y.md")



def test_a_ticked_follow_up_item_does_not_stand_for_a_reopened_cap_finding(tmp_path, monkeypatch):
    import review_spawn
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    todo = root / TODO
    todo.write_text(todo.read_text().replace("## 8. Eight\n\n", "## 8. Eight\n\n> **Spawned-by:** section 7 (review)"
                                             "\n\n- [x] The reopened P1\n", 1))
    _git(root, "add", "-A")
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [("The reopened P1", "P1", "round", "abc", "", "")])
    why = gate._follow_up_issue(root, TODO, "7")
    assert why and "The reopened P1" in why[0]



def test_the_staged_todo_is_read_once_per_judgment(tmp_path, monkeypatch):
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    reads = []
    real = gate._staged_texts
    monkeypatch.setattr(gate, "_staged_texts", lambda r, paths: reads.append(tuple(paths)) or real(r, paths))
    gate._follow_up_items(root, TODO, "7")
    gate._own_section_lines(root, TODO, "7")
    gate._lineage_kept(root, TODO, "7", [("a", "P2", "round", "abc", "", "")])
    assert reads.count((TODO,)) == 1


def test_no_open_finding_reads_no_lineage(tmp_path, monkeypatch):
    import review_spawn
    root, _h = _history(tmp_path)
    gate._FOLLOW_UP_CACHE.clear(); gate._STAGED_CACHE.clear()
    monkeypatch.setattr(review_spawn, "cap_findings", lambda *a: [])
    monkeypatch.setattr(gate, "_lineage_kept", lambda *a: (_ for _ in ()).throw(AssertionError("read")))
    assert gate._follow_up_issue(root, TODO, "7") == []


PAIR = [{"ts": 1, "kind": "round", "head": "a" * 40, "logFile": "x"}] * 2


def _by_fallback(head, end=None, **over):
    """What the dispatcher writes for a pass the fallback reviewer was given."""
    failed = {"rc": 1, "highest": "", "fallback_end": end} if end else {}
    return {"reviewer": "gemini-4-neon-high", "refusals": PAIR, **failed, **over}


def test_a_pass_the_fallback_read_counts_when_the_stamp_names_it(tmp_path):
    root, h = _history(tmp_path)
    line = f"> **Fallback review:** gemini-4-neon-high read the round on `{h['final'][:9]}`.\n"
    read = {"round": _by_fallback(h["final"])}
    assert _judge(root, receipt=read, stamp=STAMP + line, **_good(h)) == (True, "")
    ok, why = _judge(root, receipt=read, **_good(h))
    assert not ok and "Fallback review" in why, why
    empty = {"round": _by_fallback(h["final"], refusals=[{"why": "usage", "from": "the pass", "ts": 1}])}
    assert _judge(root, receipt=empty, stamp=STAMP + line, **_good(h)) == (True, "")
    # Without what opens the fallback, a pass by another reviewer is no pass.
    for nothing in (PAIR[:1], [{}, {}], [{"why": "outage"}]):
        ok, why = _judge(root, receipt={"round": _by_fallback(h["final"], refusals=nothing)}, stamp=STAMP + line, **_good(h))
        assert not ok and "round has no checked, complete receipt" in why, why


@pytest.mark.parametrize("opened", [PAIR, [{"why": "usage", "from": "the pass", "ts": 1}]], ids=["refused", "no usage"])
def test_a_pass_nobody_could_review_may_be_missing_only_on_record(tmp_path, opened):
    root, h = _history(tmp_path)
    head = h["final"][:9]
    line = f"> **Review not finished:** round on `{head}`: no verdict (Q1).\n"
    place = TODO.removeprefix("todo/").removesuffix("-x.md")
    record = {"todo/answers.md": f"# A\n\n## Q1 ({place} section 7): why?\n\nA: the round on `{head}`: no verdict.\n"}
    failed = {"round": _by_fallback(h["final"], "no verdict", refusals=opened)}
    assert _judge(root, receipt=failed, stamp=STAMP + line, also_stage=record, **_good(h)) == (True, "")
    for stamp, staged in ((STAMP, record), (STAMP + line, {}),
                          (STAMP + line, {"todo/answers.md": record["todo/answers.md"].replace("section 7", "section 8")})):
        ok, why = _judge(root, receipt=failed, stamp=stamp, also_stage=staged, **_good(h))
        assert not ok and "round could be reviewed by nobody" in why, why
    # The same words excuse nothing else: another end, a finding, or a candidate the fallback was not given.
    for over in ({"rc": 1}, {"provider_refused": True, "rc": 1}, {"highest": "P1"},
                 _by_fallback(h["final"], "timeout"), _by_fallback(h["final"], highest="P1")):
        assert not _judge(root, receipt={"round": over}, stamp=STAMP + line, also_stage=record, **_good(h))[0], over
    assert not _judge(root, receipt=failed, stamp=STAMP + line, also_stage=record, **_good(h, round=(h["fix"], 2)))[0]
