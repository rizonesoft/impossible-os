#!/usr/bin/env python3
"""The scripted integrator lands live batches (section 24 of the lanes and integration TODO).

On a fixture bus, primary checkout and origin, a built batch is pushed once under the push lock, CI is read on
the pushed commit, and every member is then landed, rejected or held on a freshly fetched tip; red CI rolls the
batch back in one commit and returns a batch's members to be built alone, or rejects a solo member."""
import importlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path

import pytest

lv = importlib.import_module("test_integrate_live")
fl, git, bus_cmd, _main_commit = lv.fl, lv.git, lv.bus_cmd, lv._main_commit
four_repo, live, worker, handoffs, ready = lv.four_repo, lv.live, lv.worker, lv.handoffs, lv.ready
integrate, SCHED, APP, UI, PLAN = lv.integrate, lv.SCHED, lv.APP, lv.UI, lv.PLAN


class FakeCI:
    """CI answers in order: "green", "red", "running", "cancelled"; re-runs are recorded and accepted."""

    def __init__(self, *answers, take_rerun=True):
        self.answers, self.seen, self.reruns, self.take_rerun = list(answers), [], [], take_rerun
        self.befores = []                           # the attempt each re-run request was sent with

    def status(self, sha, since):
        self.seen.append(sha)
        a = self.answers.pop(0)
        run = {"databaseId": 41, "status": "completed", "createdAt": "2026-12-06T00:00:00Z"}
        if a == "green":
            return "green", {"passed": ["build.yml"]}, {"build.yml": [dict(run, conclusion="success")]}
        if a == "red":
            return "red", {"failed": {"build.yml": 41}}, {"build.yml": [dict(run, conclusion="failure")]}
        if a == "cancelled":
            return "unknown", {"cancelled": ["build.yml"]}, {"build.yml": [dict(run, conclusion="cancelled")]}
        return "running", {"waiting_on": ["build.yml"]}, {}

    def rerun(self, run_id, before=None):
        self.reruns.append(run_id)
        self.befores.append(before)
        return self.take_rerun

    def attempt(self, run_id):
        """GitHub's attempt number: one more for every re-run it took."""
        return 1 + (self.reruns.count(run_id) if self.take_rerun else 0)


def lander(fx, ci):
    return integrate.Lander(fx["primary"], fx["wt"], fx["state_i"], [], runner=lv.green,
                            commit_hooks=fx["stamp_hooks"], plan_sync=[sys.executable, "-c", PLAN],
                            today="2026-12-06", ci=ci)


@pytest.fixture
def landing(live, monkeypatch):
    monkeypatch.setattr(integrate, "PUSH_SECS", 60)
    monkeypatch.setattr(integrate.mechanics, "may_act", lambda use, repo=None: True)
    return live


def origin_main(fx) -> str:
    return git(fx["primary"], "ls-remote", str(fx["origin"]), "refs/heads/main").stdout.split()[0]


def journal(fx):
    p = fx["state_i"] / "batch.json"
    return json.loads(p.read_text()) if p.exists() else None


def test_a_green_batch_is_pushed_once_and_its_member_lands_with_its_stamp(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "g1")
    ci = FakeCI("running", "green")
    first = lander(landing, ci).land(ready(landing))
    cand = first["pushed"]
    assert origin_main(landing) == cand and journal(landing)["phase"] == "pushed"
    assert lander(landing, ci).land(ready(landing))["ci"] == "running"
    out = lander(landing, ci).land(ready(landing))
    assert out["landed"] == {hid: "landed"} and journal(landing) is None
    h = handoffs(landing)[hid]
    assert h["state"] == "landed" and h["main_sha"] == cand
    assert "|  [x]     |" in git(landing["primary"], "show", f"{cand}:{SCHED}").stdout
    assert ci.seen == [cand, cand]                  # CI was read on the journal's commit


def test_main_moving_before_the_push_rebuilds_the_same_handoff_on_the_new_tip(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "m1")
    lan = lander(landing, FakeCI())
    built = lan.build(ready(landing))
    runner = _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    out = lander(landing, FakeCI()).land(ready(landing))
    assert "pushed" in out, out
    assert out["pushed"] != built["candidate"]
    assert git(landing["primary"], "merge-base", "--is-ancestor", runner, out["pushed"], check=False).returncode == 0
    assert handoffs(landing)[hid]["state"] == "integrating" and journal(landing)["pushes"] == 1


def test_a_red_batch_is_rolled_back_in_one_commit_and_its_members_are_built_alone_next(landing):
    a = worker(landing, "lane-1", "int k(void) { return 7; }\n", "r1")
    b = worker(landing, "lane-2", "int u(void) { return 2; }\n", "r2")
    base = origin_main(landing)
    ci = FakeCI("red")
    pushed = lander(landing, ci).land(ready(landing))["pushed"]
    out = lander(landing, ci).land(ready(landing))
    revert = out["rolled_back"]
    assert origin_main(landing) == revert and git(landing["primary"], "rev-parse", f"{revert}^").stdout.strip() == pushed
    spec = ["--", ".", ":(exclude)COUNT.md", ":(exclude)README.md"]
    assert git(landing["primary"], "diff", "--quiet", base, revert, *spec, check=False).returncode == 0
    hos = handoffs(landing)
    assert out["members"] == {a: "requeued", b: "requeued"}
    assert all(hos[x]["state"] == "ready" and hos[x]["solo"] for x in (a, b))
    assert journal(landing) is None


def test_a_red_solo_member_is_rolled_back_on_a_newer_tip_and_rejected_with_the_ci_result(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "s1")
    ci = FakeCI("red")
    pushed = lander(landing, ci).land(ready(landing))["pushed"]
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    runner = _main_commit(landing["primary"], "docs/runner.md", "# runner after the batch\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    out = lander(landing, ci).land(ready(landing))
    revert = out["rolled_back"]
    assert git(landing["primary"], "rev-parse", f"{revert}^").stdout.strip() == runner
    h = handoffs(landing)[hid]
    assert out["members"] == {hid: "rejected"} and h["state"] == "rejected" and h["reject_stage"] == "ci"
    assert pushed[:12] in h["reject_reason"]
    assert "runner after the batch" in git(landing["primary"], "show", f"{revert}:docs/runner.md").stdout


def test_a_runner_revert_during_ci_holds_the_member_for_the_watcher(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "v1")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    pick = handoffs(landing)[hid]["integrated_shas"][0]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", pick)
    git(landing["primary"], "push", "-q", "origin", "main")
    out = lander(landing, ci).land(ready(landing))
    assert out["landed"] == {hid: "held"}
    held = json.loads((landing["state_i"] / "held" / f"{hid}.json").read_text())
    assert held["owed"] == "complete" and "picks reverted, stamp intact" in held["why"]
    assert held["pick_classes"] == {"tip": origin_main(landing), "picks": {pick: "reverted"}}
    assert handoffs(landing)[hid]["state"] == "integrating"
    # A later cycle rechecks it: still mixed, so it stays held and nothing new waits on it.
    again = lander(landing, FakeCI()).land(None)
    assert again["rechecked"][hid].startswith("held")


def test_a_cancelled_run_is_rerun_three_times_then_the_journal_is_held(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "c1")
    ci = FakeCI("cancelled", "cancelled", "cancelled", "cancelled")
    lander(landing, ci).land(ready(landing))
    for n in (1, 2, 3):
        out = lander(landing, ci).land(ready(landing))
        assert out["ci"] == "rerun" and journal(landing)["reruns"] == n
    out = lander(landing, ci).land(ready(landing))
    assert "cancelled 4 times" in out["held"] and ci.reruns == [41, 41, 41]
    assert (landing["state_i"] / "hold.json").exists()
    assert lander(landing, FakeCI()).land(ready(landing))["held"]      # no new batch while it is held


def test_a_refused_rerun_holds_the_journal(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "c2")
    ci = FakeCI("cancelled", take_rerun=False)
    lander(landing, ci).land(ready(landing))
    out = lander(landing, ci).land(ready(landing))
    assert "refused the re-run" in out["held"]


def test_a_restart_after_the_push_was_accepted_reads_it_as_pushed(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "p1")
    lan = lander(landing, FakeCI())
    real = integrate.Lander._push

    def push_then_die(self, sha):
        real(self, sha)
        raise lv.Killed()
    monkeypatch.setattr(integrate.Lander, "_push", push_then_die)
    with pytest.raises(lv.Killed):
        lan.land(ready(landing))
    assert journal(landing)["phase"] == "pushing"
    monkeypatch.setattr(integrate.Lander, "_push", real)
    out = lander(landing, FakeCI()).land(ready(landing))
    assert out["pushed"] == origin_main(landing) and journal(landing)["phase"] == "pushed"


def test_a_pre_push_refusal_returns_a_batch_to_be_built_alone_and_publishes_nothing(landing):
    hooks = landing["stamp_hooks"]
    (hooks / "pre-push").write_text("#!/bin/sh\necho refused by the fixture gate\nexit 1\n")
    (hooks / "pre-push").chmod(0o755)
    a = worker(landing, "lane-1", "int k(void) { return 7; }\n", "pp1")
    b = worker(landing, "lane-2", "int u(void) { return 2; }\n", "pp2")
    before = origin_main(landing)
    out = lander(landing, FakeCI()).land(ready(landing))
    assert out["refused"] == "pre-push" and origin_main(landing) == before
    hos = handoffs(landing)
    assert all(hos[x]["state"] == "ready" and hos[x]["solo"] for x in (a, b))


def test_the_bus_refuses_a_worker_handoff_while_its_requeue_is_unfinished(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "q1")
    ci = FakeCI("red")
    lan = lander(landing, ci)
    lan.land(ready(landing))
    # A post-rollback requeue stopped after its intent: the claim is not yet the worker's.
    data = json.loads((integrate.lanes.bus_dir() / "handoffs.json").read_text())
    data["handoffs"][hid]["requeue_intent"] = {"route": None, "defer_reason": None, "detail": "", "reason": "x",
                                               "solo": True, "lease": [], "attempt": data["handoffs"][hid]["attempt"],
                                               "at": 0, "rollback": "0" * 40}
    (integrate.lanes.bus_dir() / "handoffs.json").write_text(json.dumps(data))
    r = bus_cmd(landing["primary"], "reap-stale", "--apply", check=False)
    assert "post-rollback-requeue" in r.stdout + r.stderr
    assert json.loads((integrate.lanes.bus_dir() / "handoffs.json").read_text())["handoffs"][hid]["requeue_intent"]


def test_a_worker_handoff_is_refused_while_the_claim_s_requeue_is_unfinished(landing):
    a = worker(landing, "lane-1", "int k(void) { return 7; }\n", "w1")
    worker(landing, "lane-2", "int u(void) { return 2; }\n", "w2")
    ci = FakeCI("red")
    lander(landing, ci).land(ready(landing))
    lander(landing, ci).land(ready(landing))                     # rolled back: both requeued to their workers
    path = integrate.lanes.bus_dir() / "handoffs.json"
    data = json.loads(path.read_text())
    data["handoffs"][a]["requeue_intent"] = {"route": None, "defer_reason": None, "detail": "", "reason": "x",
                                             "solo": True, "lease": [], "attempt": "20261206T000000-00000000",
                                             "at": 0, "rollback": "0" * 40}
    path.write_text(json.dumps(data))
    wt, (todo, src) = landing["lane-1"], lv.LANES["lane-1"]
    base = handoffs(landing)[a]["base_sha"]                       # the claim's base: the range grows
    (wt / src).write_text("int k(void) { return 8; }\n")
    git(wt, "add", src)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "lane-1 fix")
    head = git(wt, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt, todo, 1, base, head, prefix="w3", absolute_logs=True)
    r = bus_cmd(landing["primary"], "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "fixed", check=False)
    assert r.returncode != 0 and "requeue" in (r.stdout + r.stderr)


# -- the round pass's findings (section 24, fix range after ec9722be8) --------------------------------------------


def _pushed(fx, ci, *specs):
    hids = [worker(fx, lane, text, prefix) for lane, text, prefix in specs]
    out = lander(fx, ci).land(ready(fx))
    return hids, out["pushed"]


def test_a_build_s_reconcile_refuses_a_journal_the_landing_step_owns(landing):
    _pushed(landing, FakeCI(), ("lane-1", "int k(void) { return 7; }\n", "o1"))
    before = journal(landing)
    lan = lander(landing, FakeCI())
    with pytest.raises(integrate.Refused, match="landing step"):
        lan.reconcile()
    assert journal(landing) == before                 # the pushed candidate is never returned as unbuilt


def test_a_missing_hold_alert_is_written_again_on_the_next_land(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "h1")
    ci = FakeCI("cancelled", take_rerun=False)
    lander(landing, ci).land(ready(landing))
    lander(landing, ci).land(ready(landing))
    (landing["state_i"] / "hold.json").unlink()
    assert lander(landing, FakeCI()).land(ready(landing))["held"]
    assert json.loads((landing["state_i"] / "hold.json").read_text())["why"].startswith("GitHub refused")


def test_a_lost_rerun_request_is_sent_again_without_a_new_count(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "lr1")
    ci = FakeCI("cancelled", "cancelled")
    lander(landing, ci).land(ready(landing))
    real = ci.rerun
    # the stop lands after the count, before the send
    ci.rerun = lambda rid, before=None: (_ for _ in ()).throw(lv.Killed())
    with pytest.raises(lv.Killed):
        lander(landing, ci).land(ready(landing))
    assert journal(landing)["reruns"] == 1 and ci.reruns == []
    ci.rerun = real
    out = lander(landing, ci).land(ready(landing))
    assert out["ci"] == "rerun" and journal(landing)["reruns"] == 1 and ci.reruns == [41]


def test_the_push_gates_read_the_candidate_even_when_the_worktree_moved(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "wt1")
    lan = lander(landing, FakeCI())
    built = lan.build(ready(landing))
    git(landing["wt"], "checkout", "-q", "--detach", lan.base)    # a shadow cycle left the worktree elsewhere
    seen = []
    real = integrate.Lander._pre_push
    monkeypatch.setattr(integrate.Lander, "_pre_push",
                        lambda self, sha, remote: seen.append(self._head()) or real(self, sha, remote))
    out = lander(landing, FakeCI()).land(ready(landing))
    assert out["pushed"] == built["candidate"] and seen == [built["candidate"]]


def test_a_member_already_returned_stops_the_push_of_its_candidate(landing, monkeypatch):
    a = worker(landing, "lane-1", "int k(void) { return 7; }\n", "rt1")
    b = worker(landing, "lane-2", "int u(void) { return 2; }\n", "rt2")
    lan = lander(landing, FakeCI())
    before = origin_main(landing)
    lan.build(ready(landing))
    j = journal(landing)
    bus_cmd(landing["primary"], "integrate-requeue", a, "--attempt", j["attempt"], "--reason", "stopped mid-return")
    seen = []
    real = integrate.Lander._pre_push
    monkeypatch.setattr(integrate.Lander, "_pre_push",
                        lambda self, sha, remote: seen.append(self.attempt) or real(self, sha, remote))
    out = lander(landing, FakeCI()).land(ready(landing))
    # The batch with a member gone is never put to the gates: the rest goes back, and the next cycle builds both.
    assert "returned" in out and seen == [] and journal(landing) is None and origin_main(landing) == before
    assert all(h["state"] == "ready" for h in handoffs(landing).values())
    again = lander(landing, FakeCI()).land(ready(landing))
    assert again.get("pushed") and seen and j["attempt"] not in seen


def test_a_stop_inside_a_gate_refusal_resumes_its_return_and_never_pushes(landing, monkeypatch):
    hooks = landing["stamp_hooks"]
    (hooks / "pre-push").write_text("#!/bin/sh\necho refused\nexit 1\n")
    (hooks / "pre-push").chmod(0o755)
    a = worker(landing, "lane-1", "int k(void) { return 7; }\n", "gr1")
    b = worker(landing, "lane-2", "int u(void) { return 2; }\n", "gr2")
    real, calls = integrate.Lander._requeue, []

    def die_on_second(self, h, reason):
        calls.append(h["id"])
        if len(calls) == 2:
            raise lv.Killed()
        return real(self, h, reason)
    monkeypatch.setattr(integrate.Lander, "_requeue", die_on_second)
    before = origin_main(landing)
    with pytest.raises(lv.Killed):
        lander(landing, FakeCI()).land(ready(landing))
    assert journal(landing)["phase"] == "returning"
    monkeypatch.setattr(integrate.Lander, "_requeue", real)
    (hooks / "pre-push").write_text("#!/bin/sh\nexit 0\n")      # a gate that would now pass must not be asked
    lander(landing, FakeCI()).land(ready(landing))
    hos = handoffs(landing)
    assert origin_main(landing) == before and all(hos[x]["state"] == "ready" for x in (a, b))


def test_a_landed_member_whose_notification_was_lost_is_notified_from_its_held_record(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "n1")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    lan = lander(landing, ci)
    j = journal(landing)
    lan.attempt = j["attempt"]
    lan._hold_member(dict(handoffs(landing)[hid], id=hid), j, "complete", "fixture hold")
    data = json.loads((integrate.lanes.bus_dir() / "handoffs.json").read_text())
    rec = data["handoffs"][hid]
    rec.update(state="landed", main_sha=j["candidate"], notified_at=None)
    (integrate.lanes.bus_dir() / "handoffs.json").write_text(json.dumps(data))
    sent = []
    monkeypatch.setattr(integrate.Lander, "_done", lambda self, h, tip: sent.append(h["id"]))
    out = lander(landing, FakeCI("running")).land(None)
    assert sent == [hid] and out["rechecked"][hid] == "settled:landed"
    assert not (landing["state_i"] / "held" / f"{hid}.json").exists()


def test_a_held_member_keeps_its_ci_result_for_the_recheck(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "ci1")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    pick = handoffs(landing)[hid]["integrated_shas"][0]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", pick)
    git(landing["primary"], "push", "-q", "origin", "main")
    lander(landing, ci).land(ready(landing))
    held = json.loads((landing["state_i"] / "held" / f"{hid}.json").read_text())
    assert held["ci"] and held["ci"].get("passed") == ["build.yml"]


def test_a_reverted_member_is_rejected_against_the_published_main(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "rv1")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    base = handoffs(landing)[hid]["pre_integration_main_sha"]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", f"{base}..HEAD")   # all of it
    git(landing["primary"], "push", "-q", "origin", "main")
    asked = []
    real = integrate.bus
    monkeypatch.setattr(integrate, "bus", lambda repo, *a, **k: asked.append(a) or real(repo, *a, **k))
    out = lander(landing, ci).land(ready(landing))
    assert out["landed"] == {hid: "rejected"}
    rej = [a for a in asked if a[0] == "integrate-reject"][0]
    assert rej[rej.index("--main-ref") + 1] == integrate.PUBLISHED_REF


def test_class_picks_reads_a_whole_member_inverse_as_reverted(tmp_path):
    repo = tmp_path / "r"
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    (repo / "f").write_text("A\n")
    git(repo, "add", "f")
    git(repo, "commit", "-qm", "A")
    picks = []
    for v in ("B\n", "C\n"):
        (repo / "f").write_text(v)
        git(repo, "commit", "-qam", v.strip())
        picks.append(git(repo, "rev-parse", "HEAD").stdout.strip())
    (repo / "f").write_text("A\n")
    git(repo, "commit", "-qam", "back to A")
    tip = git(repo, "rev-parse", "HEAD").stdout.strip()
    assert integrate.class_picks(repo, picks, tip) == "reverted"


def test_stamp_marks_ignores_a_fenced_example_stamp():
    lines = ["# T", "", "## Implementation Order", "", "| # | Section | Status |", "|---|---|---|",
             "| 1 | One | [ ] |", "", "## 1. One", "", "- [ ] item", "",
             "```", "> **Verified:** example only", "```", ""]
    text = "\n".join(lines) + "\n"
    marks = integrate.stamp_marks(text, "1")
    assert marks is not None and marks[1] == ()


def _set_intent(hid, **intent):
    path = integrate.lanes.bus_dir() / "handoffs.json"
    data = json.loads(path.read_text())
    base = {"route": None, "defer_reason": None, "detail": "", "reason": "x", "solo": True, "lease": [],
            "attempt": data["handoffs"][hid]["attempt"], "at": 0}
    data["handoffs"][hid]["requeue_intent"] = dict(base, **intent)
    path.write_text(json.dumps(data))


def test_a_requeue_without_the_rollback_never_finishes_a_post_rollback_intent(landing):
    (hid,), _cand = _pushed(landing, FakeCI(), ("lane-1", "int k(void) { return 7; }\n", "rb1"))
    _set_intent(hid, rollback="0" * 40)
    att = handoffs(landing)[hid]["attempt"]
    r = bus_cmd(landing["primary"], "integrate-requeue", hid, "--attempt", att, "--solo", "--reason", "replay",
                check=False)
    assert r.returncode != 0 and "after rollback" in r.stdout + r.stderr
    assert handoffs(landing)[hid]["requeue_intent"]["rollback"] == "0" * 40


def test_a_requeue_classified_on_an_old_tip_is_refused_and_writes_nothing(landing):
    (hid,), cand = _pushed(landing, FakeCI(), ("lane-1", "int k(void) { return 7; }\n", "et1"))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    att = handoffs(landing)[hid]["attempt"]
    stale = lv.integrate.published_tip(landing["primary"])
    runner = _main_commit(landing["primary"], "docs/runner.md", "# moved\n")
    git(landing["primary"], "update-ref", "refs/remotes/origin/main", runner)
    r = bus_cmd(landing["primary"], "integrate-requeue", hid, "--attempt", att, "--reason", "classed earlier",
                "--main-ref", "refs/remotes/origin/main", "--expect-tip", stale, check=False)
    assert r.returncode != 0 and "class the member again" in r.stdout + r.stderr
    h = handoffs(landing)[hid]
    assert h["state"] == "integrating" and not h.get("requeue_intent")


def test_the_reaper_leaves_a_post_rollback_requeue_s_claim_alone(landing):
    (hid,), _cand = _pushed(landing, FakeCI(), ("lane-1", "int k(void) { return 7; }\n", "rp1"))
    _set_intent(hid, rollback="0" * 40)
    path = integrate.lanes.bus_dir() / "claims.json"
    data = json.loads(path.read_text())
    key = next(k for k, c in data["claims"].items() if c.get("handoff_id") == hid)
    data["claims"][key].update(state="claimed", owner="lane-1")         # the transition stopped half way
    path.write_text(json.dumps(data))
    bus_cmd(landing["primary"], "reap-stale", "--apply", check=False)
    c = json.loads(path.read_text())["claims"][key]
    assert (c["state"], c["owner"]) == ("claimed", "lane-1")


def test_the_post_rollback_recheck_reads_the_attempt_the_intent_archived():
    h = {"attempt": None, "integrated_shas": [], "pre_integration_main_sha": None,
         "attempts": [{"attempt": "a0", "integrated_shas": ["x"], "base": "b0"},
                      {"attempt": "a1", "integrated_shas": ["p1", "p2"], "base": "b1"}]}
    rec = integrate.Lander._attempt_record(h, "a1")
    assert rec["integrated_shas"] == ["p1", "p2"] and rec["base"] == "b1"


def test_a_rollback_runs_the_plan_sync_on_the_restored_tree(landing):
    _main_commit(landing["primary"], PLAN_FILE, "open")       # what the sync writes for the open section
    git(landing["primary"], "push", "-q", "origin", "main")
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "ps1")
    sync = ("import pathlib\nt = pathlib.Path('" + SCHED + "').read_text()\n"
            "pathlib.Path('" + PLAN_FILE + "').write_text('stamped' if '|  [x]     |' in t else 'open')\n")
    ci = FakeCI("red")
    lan = integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                           commit_hooks=landing["stamp_hooks"], plan_sync=[sys.executable, "-c", sync],
                           today="2026-12-06", ci=ci)
    lan.land(ready(landing))
    lan2 = integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                            commit_hooks=landing["stamp_hooks"], plan_sync=[sys.executable, "-c", sync],
                            today="2026-12-06", ci=ci)
    revert = lan2.land(ready(landing))["rolled_back"]
    assert git(landing["primary"], "show", f"{revert}:{PLAN_FILE}").stdout == "open"


TRACK_FILE = "todo/weekend-plan.md"


def _track_sync(stamped_text, open_text):
    """A plan sync that rewrites the plan and a track, as todo-plan.py --sync does for a section a track lists."""
    return ("import pathlib\nt = pathlib.Path('" + SCHED + "').read_text()\n"
            "s = '|  [x]     |' in t\n"
            "pathlib.Path('" + PLAN_FILE + "').write_text('stamped' if s else 'open')\n"
            "pathlib.Path('" + TRACK_FILE + "').write_text(" + repr(stamped_text) + " if s else " + repr(open_text)
            + ")\n")


def test_a_stamp_may_rewrite_a_plan_track_the_tree_holds(landing):
    """Stamping a section a track lists rewrites the track too: the candidate keeps it, and the track's new bytes
    are the ones published."""
    _main_commit(landing["primary"], PLAN_FILE, "open")
    _main_commit(landing["primary"], TRACK_FILE, "track open\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "tr1")
    lan = integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                           commit_hooks=landing["stamp_hooks"],
                           plan_sync=[sys.executable, "-c", _track_sync("track stamped\n", "track open\n")],
                           today="2026-12-06", ci=FakeCI())
    out = lan.land(ready(landing))
    assert out.get("pushed"), out
    assert handoffs(landing)[hid]["state"] != "rejected", handoffs(landing)[hid]
    assert git(landing["primary"], "show", f"{origin_main(landing)}:{TRACK_FILE}").stdout == "track stamped\n"


def test_a_rollback_restores_a_plan_track_with_the_plan(landing):
    _main_commit(landing["primary"], PLAN_FILE, "open")
    _main_commit(landing["primary"], TRACK_FILE, "track open\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "tr2")
    ci = FakeCI("red")

    def mk():
        return integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                                commit_hooks=landing["stamp_hooks"],
                                plan_sync=[sys.executable, "-c", _track_sync("track stamped\n", "track open\n")],
                                today="2026-12-06", ci=ci)
    mk().land(ready(landing))
    revert = mk().land(ready(landing))["rolled_back"]
    assert git(landing["primary"], "show", f"{revert}:{TRACK_FILE}").stdout == "track open\n"
    assert git(landing["primary"], "show", f"{revert}:{PLAN_FILE}").stdout == "open"


def test_a_rollback_survives_a_track_the_runner_removed_after_the_batch(landing):
    _main_commit(landing["primary"], PLAN_FILE, "open")
    _main_commit(landing["primary"], TRACK_FILE, "track open\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "tr3")
    ci = FakeCI("red")

    def mk():
        return integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                                commit_hooks=landing["stamp_hooks"],
                                plan_sync=[sys.executable, "-c", _track_sync("track stamped\n", "track open\n")],
                                today="2026-12-06", ci=ci)
    mk().land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "rm", "-q", TRACK_FILE)
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "commit", "-q", "-m", "drop the track")
    git(landing["primary"], "push", "-q", "origin", "main")
    sync = _track_sync("track stamped\n", "track open\n").replace(
        "pathlib.Path('" + TRACK_FILE + "').write_text(", "(lambda *a: None)(")
    lan = integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                           commit_hooks=landing["stamp_hooks"], plan_sync=[sys.executable, "-c", sync],
                           today="2026-12-06", ci=ci)
    revert = lan.land(ready(landing))["rolled_back"]
    assert revert and git(landing["primary"], "cat-file", "-e", f"{revert}:{TRACK_FILE}",
                          check=False).returncode != 0
    assert git(landing["primary"], "show", f"{revert}:{PLAN_FILE}").stdout == "open"


def test_a_rollback_with_nothing_left_to_undo_holds_instead_of_failing_every_cycle(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "eh1")
    ci = FakeCI("red")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    base = handoffs(landing)[hid]["pre_integration_main_sha"]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", f"{base}..HEAD")
    git(landing["primary"], "push", "-q", "origin", "main")
    out = lander(landing, ci).land(ready(landing))
    assert "changes nothing" in out["held"]


PLAN_FILE = "todo/implementation-plan.md"


def test_a_rollback_publishes_only_the_pinned_inverse_and_the_plan_whatever_the_sync_stages(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "sp1")
    # On the rollback tree (the stamp gone) the tool rewrites the plan, rewrites another file, stages a deletion
    # of a tracked file and stages an untracked one: only the plan may reach the published rollback.
    sync = ("import pathlib, subprocess\n"
            "if pathlib.Path('" + SCHED + "').read_text().count('|  [x]     |') == 0:\n"
            "    pathlib.Path('" + PLAN_FILE + "').write_text('plan after the rollback\\n')\n"
            "    pathlib.Path('" + APP + "').write_text('rewritten by a tool\\n')\n"
            "    pathlib.Path('planted.txt').write_text('planted\\n')\n"
            "    subprocess.run(['git', 'rm', '-q', '" + UI + "'], check=True)\n"
            "    subprocess.run(['git', 'add', 'planted.txt'], check=True)\n")
    ci = FakeCI("red")

    def mk():
        return integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                                commit_hooks=landing["stamp_hooks"], plan_sync=[sys.executable, "-c", sync],
                                today="2026-12-06", ci=ci)
    base = origin_main(landing)
    before = {f: git(landing["primary"], "show", f"{base}:{f}").stdout for f in (APP, UI)}
    pushed = mk().land(ready(landing))["pushed"]
    mk().land(ready(landing))
    back = origin_main(landing)
    assert back != pushed and git(landing["primary"], "rev-parse", f"{back}^").stdout.strip() == pushed
    for f, text in before.items():
        assert git(landing["primary"], "show", f"{back}:{f}").stdout == text
    assert git(landing["primary"], "show", f"{back}:{PLAN_FILE}").stdout == "plan after the rollback\n"
    assert git(landing["primary"], "cat-file", "-e", f"{back}:planted.txt", check=False).returncode != 0


def test_a_huge_gate_refusal_keeps_the_journal_readable_through_a_restart(landing, monkeypatch):
    hooks = landing["stamp_hooks"]
    (hooks / "pre-push").write_text("#!/bin/sh\nhead -c 2000000 /dev/zero | tr '\\\\0' x\nexit 1\n")
    (hooks / "pre-push").chmod(0o755)
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "hg1")
    worker(landing, "lane-2", "int u(void) { return 2; }\n", "hg2")
    real = integrate.Lander._requeue
    monkeypatch.setattr(integrate.Lander, "_requeue", lambda self, h, r: (_ for _ in ()).throw(lv.Killed()))
    with pytest.raises(lv.Killed):
        lander(landing, FakeCI()).land(ready(landing))
    j = integrate.read_journal(landing["state_i"])
    assert j["phase"] == "returning" and len(j["returning"]["why"]) < 5000
    assert list(landing["state_i"].glob("pre-push-refused-*.log"))
    monkeypatch.setattr(integrate.Lander, "_requeue", real)
    lander(landing, FakeCI()).land(ready(landing))
    assert all(h["state"] == "ready" for h in handoffs(landing).values())


def test_no_destination_url_reaches_the_candidate_gates(landing):
    seen = landing["state_i"] / "pre-push-args"
    (landing["stamp_hooks"] / "pre-push").write_text(f"#!/bin/sh\nprintf '%s|%s' \"$1\" \"$2\" > {seen}\n")
    (landing["stamp_hooks"] / "pre-push").chmod(0o755)
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pu1")
    assert lander(landing, FakeCI()).land(ready(landing))["pushed"]
    assert seen.read_text() == "origin|"


def test_an_origin_that_pushes_elsewhere_than_it_fetches_is_refused_before_any_gate(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pu2")
    git(landing["primary"], "config", "remote.origin.pushurl", str(landing["origin"]) + "/.")
    before = origin_main(landing)
    with pytest.raises(integrate.Refused, match="pushes to another URL"):
        lander(landing, FakeCI()).land(ready(landing))
    assert origin_main(landing) == before


def _second_destination(landing):
    other = landing["origin"].parent / "other.git"
    git(landing["primary"], "init", "-q", "--bare", str(other))
    for url in (str(landing["origin"]), str(other)):
        git(landing["primary"], "config", "--add", "remote.origin.pushurl", url)
    return other


def test_a_second_push_url_after_the_fetch_url_is_refused_and_neither_repository_moves(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pu3")
    other = _second_destination(landing)
    before = origin_main(landing)
    with pytest.raises(integrate.Refused, match="more URLs"):
        lander(landing, FakeCI()).land(ready(landing))
    assert origin_main(landing) == before
    assert git(landing["primary"], "--git-dir", str(other), "rev-parse", "--verify", "-q", "refs/heads/main",
               check=False).returncode != 0


def test_a_rollback_never_pushes_once_origin_names_another_destination(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pu4")
    ci = FakeCI("red")
    pushed = lander(landing, ci).land(ready(landing))["pushed"]
    other = _second_destination(landing)
    for _ in range(integrate.ROLLBACK_TRIES + 1):    # refusals before any transport spend no rollback try
        with pytest.raises(integrate.Refused, match="more URLs"):
            lander(landing, ci).land(ready(landing))
    assert origin_main(landing) == pushed and "rolled_back" not in journal(landing)
    assert git(landing["primary"], "--git-dir", str(other), "rev-parse", "--verify", "-q", "refs/heads/main",
               check=False).returncode != 0
    git(landing["primary"], "config", "--unset-all", "remote.origin.pushurl")
    out = lander(landing, ci).land(ready(landing))
    assert origin_main(landing) == out["rolled_back"] != pushed


def test_a_push_url_differing_only_by_a_trailing_carriage_return_is_refused(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pu5")
    git(landing["primary"], "config", "remote.origin.pushurl", str(landing["origin"]) + "\r")
    before = origin_main(landing)
    with pytest.raises(integrate.Refused, match="pushes to another URL"):
        lander(landing, FakeCI()).land(ready(landing))
    assert origin_main(landing) == before


def test_a_relative_origin_names_the_repository_the_tip_was_fetched_from(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pu6")
    (landing["primary"] / "origin-link.git").symlink_to(landing["origin"])
    git(landing["primary"], "config", "remote.origin.url", "origin-link.git")
    out = lander(landing, FakeCI()).land(ready(landing))
    assert origin_main(landing) == out["pushed"]


@pytest.mark.parametrize("act", [
    "os.remove(P); os.mkfifo(P)",
    "shutil.move('todo', OUT); os.symlink(OUT, 'todo')",
    "os.remove(P)",
])
def test_a_rollback_whose_plan_sync_leaves_no_readable_plan_holds_and_publishes_nothing(landing, act):
    _main_commit(landing["primary"], PLAN_FILE, "plan\n")        # main tracks a plan before the batch
    git(landing["primary"], "push", "-q", "origin", "main")
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "pr1")
    out_dir = landing["origin"].parent / "elsewhere"
    # Every sync writes the plan, so the candidate tracks one; on the rollback tree the sync then breaks it.
    sync = ("import os, pathlib, shutil\n"
            f"P, OUT = '{PLAN_FILE}', '{out_dir}'\n"
            "pathlib.Path(P).write_text('plan\\n')\n"
            "if pathlib.Path('" + SCHED + "').read_text().count('|  [x]     |') == 0:\n"
            f"    {act}\n")
    ci = FakeCI("red")

    def mk():
        return integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                                commit_hooks=landing["stamp_hooks"], plan_sync=[sys.executable, "-c", sync],
                                today="2026-12-06", ci=ci)
    pushed = mk().land(ready(landing))["pushed"]
    assert git(landing["primary"], "cat-file", "-e", f"{pushed}:{PLAN_FILE}", check=False).returncode == 0
    out = mk().land(ready(landing))
    assert "cannot be built" in out["held"] and origin_main(landing) == pushed


def test_an_unreadable_run_attempt_never_resends_a_rerun_outside_the_count(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "ua1")
    ci = FakeCI("cancelled", "cancelled")
    reads = iter([1])
    ci.attempt = lambda rid: next(reads, None)       # read once before the request, unreadable after it
    lander(landing, ci).land(ready(landing))
    lander(landing, ci).land(ready(landing))
    out = lander(landing, ci).land(ready(landing))
    # every request sent was counted (an ambiguous accepted request is section 34's open item)
    assert out["ci"] == "rerun" and journal(landing)["reruns"] == 2 and len(ci.reruns) <= 2


def test_a_rerun_with_the_attempt_already_read_sends_without_reading_it_again(tmp_path):
    ci = integrate.GitHubCI(tmp_path)
    calls = []

    def fake_run(argv, repo):
        calls.append(argv[:3])
        return subprocess.CompletedProcess(argv, 1, "", "")       # the answer is lost: the attempt decides
    ci.mod._run = fake_run
    ci._attempt = lambda rid: (calls.append(["attempt"]), 3)[1]
    assert ci.rerun(41, 2) is True
    assert calls == [["gh", "run", "rerun"], ["attempt"]]


def test_a_gate_that_never_settles_returns_the_batch_instead_of_crashing_every_cycle(landing, monkeypatch):
    (landing["stamp_hooks"] / "pre-push").write_text("#!/bin/sh\nsleep 30\n")
    (landing["stamp_hooks"] / "pre-push").chmod(0o755)
    monkeypatch.setattr(integrate, "PUSH_SECS", 2)
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "gt1")
    before = origin_main(landing)
    out = lander(landing, FakeCI()).land(ready(landing))
    assert "pushed" not in out and origin_main(landing) == before
    assert all(h["state"] != "integrating" for h in handoffs(landing).values())
    assert "did not settle" in "".join(p.read_text() for p in landing["state_i"].glob("pre-push-refused-*.log")) \
        or "did not settle" in json.dumps(out)


def test_completion_reads_a_todo_once_per_commit_for_every_member_section(landing, monkeypatch):
    lan = lander(landing, FakeCI())
    reads, real = [], integrate._blob

    def counted(repo, rev, path):
        reads.append((rev, path))
        return real(repo, rev, path)
    monkeypatch.setattr(integrate, "_blob", counted)
    parses, real_rows = [], integrate.order_rows
    monkeypatch.setattr(integrate, "order_rows", lambda text: (parses.append(1), real_rows(text))[1])
    tip = origin_main(landing)
    first = [lan._marks(tip, SCHED, s) for s in ("1", "2", "1")]
    assert reads == [(tip, SCHED)] and len(parses) == 1          # one read and one table parse per revision
    expected = integrate.stamp_marks(real(landing["primary"], tip, SCHED).decode(), "1")
    assert first[0] == first[2] == expected


def test_a_rerun_request_carries_the_attempt_read_before_it(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "rb1")
    ci = FakeCI("cancelled")
    lander(landing, ci).land(ready(landing))
    lander(landing, ci).land(ready(landing))
    assert ci.reruns == [41] and ci.befores == [1]


def test_a_rollback_tool_that_never_settles_holds_instead_of_crashing_every_cycle(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "us1")
    sync = ("import pathlib, time\n"
            "if pathlib.Path('" + SCHED + "').read_text().count('|  [x]     |') == 0:\n"
            "    time.sleep(30)\n")
    ci = FakeCI("red")

    def mk():
        return integrate.Lander(landing["primary"], landing["wt"], landing["state_i"], [], runner=lv.green,
                                commit_hooks=landing["stamp_hooks"], plan_sync=[sys.executable, "-c", sync],
                                today="2026-12-06", ci=ci)
    pushed = mk().land(ready(landing))["pushed"]
    real = integrate._clock_left
    monkeypatch.setattr(integrate, "_clock_left", lambda t, argv: min(real(t, argv), 2))
    out = mk().land(ready(landing))
    assert "did not settle" in out["held"] and origin_main(landing) == pushed
    assert "did not settle" in journal(landing)["held"]


def test_a_stop_inside_a_rebuild_keeps_the_rebuilds_already_spent(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "rs1")
    lander(landing, FakeCI()).build(ready(landing))
    _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    real, built = integrate.write_journal, []

    def stop_after_the_rebuilt_record(state, j):
        real(state, j)
        if j.get("phase") == "built":
            raise lv.Killed()                         # the stop lands right after the rebuild is resumable
    monkeypatch.setattr(integrate, "write_journal", stop_after_the_rebuilt_record)
    with pytest.raises(lv.Killed):
        lander(landing, FakeCI()).land(ready(landing))
    assert journal(landing)["phase"] == "built" and journal(landing)["pushes"] == 1


def test_class_picks_reports_each_pick_of_a_mixed_member(tmp_path):
    repo = tmp_path / "r"
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    _main_commit(repo, "base.txt", "base\n")
    c1 = _main_commit(repo, "a.txt", "a\n")
    c2 = _main_commit(repo, "b.txt", "b\n")
    git(repo, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", c2)
    tip = git(repo, "rev-parse", "HEAD").stdout.strip()
    detail = {}
    assert integrate.class_picks(repo, [c1, c2], tip, detail) == "mixed"
    assert detail == {c1: "live", c2: "reverted"}


def test_a_stop_inside_a_rebuilds_build_carries_its_count_to_the_next_build(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "rc1")
    lander(landing, FakeCI()).build(ready(landing))
    _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    real, seen = integrate.write_journal, []

    def stop_inside_the_rebuild(state, j):
        real(state, j)
        if j.get("phase") == "building" and j.get("pushes"):
            raise lv.Killed()                         # before the rebuilt candidate is resumable
    monkeypatch.setattr(integrate, "write_journal", stop_inside_the_rebuild)
    with pytest.raises(lv.Killed):
        lander(landing, FakeCI()).land(ready(landing))

    def record(state, j):
        seen.append(dict(j))
        real(state, j)
    monkeypatch.setattr(integrate, "write_journal", record)
    lander(landing, FakeCI()).land(ready(landing))
    building = [j for j in seen if j.get("phase") == "building"]
    assert building and building[0]["pushes"] == 1
    assert not (landing["state_i"] / integrate.REBUILDS).exists()    # the push cleared the spent budget


def test_a_host_git_timeout_in_the_rollback_is_retried_not_held(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "gt1")
    ci = FakeCI("red")
    pushed = lander(landing, ci).land(ready(landing))["pushed"]
    real = subprocess.run

    def apply_times_out(argv, *a, **kw):
        if isinstance(argv, list) and "apply" in argv and "--3way" in argv:
            raise subprocess.TimeoutExpired(argv, 1)     # the host's own git, under I/O contention once
        return real(argv, *a, **kw)
    monkeypatch.setattr(integrate.subprocess, "run", apply_times_out)
    with pytest.raises(subprocess.TimeoutExpired):
        lander(landing, ci).land(ready(landing))
    assert journal(landing)["phase"] == "rolling-back" and not journal(landing).get("held")
    monkeypatch.setattr(integrate.subprocess, "run", real)
    out = lander(landing, ci).land(ready(landing))
    assert out.get("rolled_back") and origin_main(landing) != pushed


def test_a_held_record_follows_a_recheck_on_a_new_tip(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "hr1")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    pick = handoffs(landing)[hid]["integrated_shas"][0]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", pick)
    git(landing["primary"], "push", "-q", "origin", "main")
    lander(landing, ci).land(ready(landing))
    _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    again = lander(landing, FakeCI()).land(None)
    assert again["rechecked"][hid].startswith("held")
    held = json.loads((landing["state_i"] / "held" / f"{hid}.json").read_text())
    assert held["pick_classes"] == {"tip": origin_main(landing), "picks": {pick: "reverted"}}
    assert held["why"] == f"picks reverted, stamp intact on {origin_main(landing)[:12]}"


def test_a_stop_before_a_rebuilds_first_journal_keeps_its_count(landing, monkeypatch):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "sb1")
    lander(landing, FakeCI()).build(ready(landing))
    _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    real_build, seen, real = integrate.Lander.build, [], integrate.write_journal

    def stop_in_the_fetch(self, ready, pushes=0):
        if pushes:
            raise lv.Killed()                         # the rebuild's own fetch, before any journal is written
        return real_build(self, ready, pushes)
    monkeypatch.setattr(integrate.Lander, "build", stop_in_the_fetch)
    with pytest.raises(lv.Killed):
        lander(landing, FakeCI()).land(ready(landing))
    assert integrate.read_journal(landing["state_i"]) is None
    monkeypatch.setattr(integrate.Lander, "build", real_build)
    monkeypatch.setattr(integrate, "write_journal", lambda state, j: (seen.append(dict(j)), real(state, j)))
    lander(landing, FakeCI()).land(ready(landing))
    assert [j for j in seen if j.get("phase") == "building"][0]["pushes"] == 1


def test_another_batch_built_first_keeps_a_handoffs_rebuild_count(landing):
    first = worker(landing, "lane-1", "int k(void) { return 7; }\n", "ob1")
    waiting = worker(landing, "lane-2", "int u(void) { return 2; }\n", "ob2")
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    (landing["state_i"] / integrate.REBUILDS).write_text(json.dumps({waiting: 2, first: 1, "landed-long-ago": 1}))
    lan = lander(landing, FakeCI())
    lan.select = lambda ready: [h for h in ready if h["id"] == first]   # the other handoff waits its turn
    assert lan.land(ready(landing))["pushed"]     # built, pushed, its own count cleared, a finished one pruned
    assert json.loads((landing["state_i"] / integrate.REBUILDS).read_text()) == {waiting: 2}


def test_a_host_git_timeout_before_the_gate_leaves_the_batch_to_push_again(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "dt1")
    lander(landing, FakeCI()).build(ready(landing))

    def times_out(self):
        raise subprocess.TimeoutExpired(["git", "remote", "get-url"], 1)
    monkeypatch.setattr(integrate.Lander, "_one_destination", times_out)
    with pytest.raises(subprocess.TimeoutExpired):
        lander(landing, FakeCI()).land(ready(landing))
    assert journal(landing)["phase"] == "built" and handoffs(landing)[hid]["state"] == "integrating"


def test_a_refused_settlement_keeps_the_held_record_current(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "rs2")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    pick = handoffs(landing)[hid]["integrated_shas"][0]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", pick)
    git(landing["primary"], "push", "-q", "origin", "main")
    lander(landing, ci).land(ready(landing))

    def live(self, h, j, tip):
        self.pick_classes[str(h["id"])] = {"tip": tip, "picks": {pick: "live"}}
        return "live", "intact"

    def refuse(self, h, tip):
        raise integrate.BusRefused(1, "busy", "the bus is locked")
    monkeypatch.setattr(integrate.Lander, "outcome", live)
    monkeypatch.setattr(integrate.Lander, "_done", refuse)
    again = lander(landing, FakeCI()).land(None)
    assert "the bus is locked" in again["rechecked"][hid]
    held = json.loads((landing["state_i"] / "held" / f"{hid}.json").read_text())
    assert held["pick_classes"]["picks"] == {pick: "live"} and "the bus is locked" in held["why"]


def test_a_replayed_return_makes_the_same_rebuild_decision(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "rp1")
    lander(landing, FakeCI()).build(ready(landing))
    _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    (landing["state_i"] / integrate.REBUILDS).write_text(json.dumps({hid: 2}))   # two rebuilds already spent
    real_retire, seen, real = integrate.Lander._retire, [], integrate.write_journal

    def stop_before_retiring(self, j, why):
        raise lv.Killed()                             # after the ledger write, before the journal goes
    monkeypatch.setattr(integrate.Lander, "_retire", stop_before_retiring)
    with pytest.raises(lv.Killed):
        lander(landing, FakeCI()).land(ready(landing))
    monkeypatch.setattr(integrate.Lander, "_retire", real_retire)
    monkeypatch.setattr(integrate, "write_journal", lambda state, j: (seen.append(dict(j)), real(state, j)))
    out = lander(landing, FakeCI()).land(ready(landing))
    assert "gave_up" not in out and [j for j in seen if j.get("phase") == "building"][0]["pushes"] == 3


def test_a_push_clears_only_the_candidates_own_rebuild_counts(landing):
    a = worker(landing, "lane-1", "int k(void) { return 7; }\n", "pc1")
    b = worker(landing, "lane-2", "int u(void) { return 2; }\n", "pc2")
    lan = lander(landing, FakeCI())
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    (landing["state_i"] / integrate.REBUILDS).write_text(json.dumps({a: 2, b: 1}))
    lan._clear_pushed({"members": [{"id": a}, {"id": b}], "landing": [b]})   # a was left out of it
    assert json.loads((landing["state_i"] / integrate.REBUILDS).read_text()) == {a: 2}


def test_an_unreadable_rebuild_record_is_refused_not_reset(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "ur1")
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    (landing["state_i"] / integrate.REBUILDS).write_text("{not json")
    with pytest.raises(integrate.Refused, match="rebuild record"):
        lander(landing, FakeCI()).land(ready(landing))
    assert (landing["state_i"] / integrate.REBUILDS).read_text() == "{not json"
    with pytest.raises(integrate.Refused, match="rebuild record"):
        lander(landing, FakeCI())._set_rebuilds(["someone"], None)


def test_a_gate_that_never_starts_leaves_a_solo_candidate_to_push_again(landing):
    (landing["stamp_hooks"] / "pre-push").write_text("#!/bin/sh\nexit 0\n")
    (landing["stamp_hooks"] / "pre-push").chmod(0o755)
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "gs1")
    lander(landing, FakeCI()).build(ready(landing))
    broken = lander(landing, FakeCI())
    broken.sandbox = ["false"]                        # the sandbox launcher fails before any hook runs
    with pytest.raises(integrate.Refused, match="did not start"):
        broken.land(ready(landing))
    assert journal(landing)["phase"] == "built" and handoffs(landing)[hid]["state"] == "integrating"


def test_an_undecided_recheck_records_its_reason_for_the_watcher(landing, monkeypatch):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "ud1")
    ci = FakeCI("green")
    lander(landing, ci).land(ready(landing))
    git(landing["primary"], "fetch", "-q", "origin", "main")
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", "origin/main")
    pick = handoffs(landing)[hid]["integrated_shas"][0]
    git(landing["primary"], "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", pick)
    git(landing["primary"], "push", "-q", "origin", "main")
    lander(landing, ci).land(ready(landing))

    def undecided(self, h, j, tip):
        self.pick_classes[str(h["id"])] = {"tip": tip, "picks": {pick: "live"}}
        raise integrate._Undecided("the TODO on that tip cannot be read")
    monkeypatch.setattr(integrate.Lander, "outcome", undecided)
    lander(landing, FakeCI()).land(None)
    held = json.loads((landing["state_i"] / "held" / f"{hid}.json").read_text())
    assert "cannot be read" in held["why"] and held["pick_classes"]["picks"] == {pick: "live"}


def test_a_fifo_at_the_rebuild_record_is_refused_without_waiting(landing):
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "ff1")
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    os.mkfifo(landing["state_i"] / integrate.REBUILDS)
    with pytest.raises(integrate.Refused, match="rebuild record"):
        lander(landing, FakeCI()).land(ready(landing))


@pytest.mark.parametrize("value", [False, 2.9, 0, 4, "2"])
def test_a_rebuild_count_the_writer_never_emits_is_refused(landing, value):
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    (landing["state_i"] / integrate.REBUILDS).write_text(json.dumps({"h": value}))
    with pytest.raises(integrate.Refused, match="malformed"):
        lander(landing, FakeCI())._spent(["h"])


def test_a_member_left_out_of_the_candidate_takes_its_spent_rebuilds_with_it(landing):
    good = worker(landing, "lane-1", "int k(void) { return 7; }\n", "lo1")
    bad = worker(landing, "lane-2", "int u(void) { return 1; } /* RED */\n", "lo2")
    (landing["state_i"]).mkdir(parents=True, exist_ok=True)
    (landing["state_i"] / integrate.REBUILDS).write_text(json.dumps({bad: 3}))

    def runner(argv, cwd, timeout):
        label = argv[argv.index("scripts/overnight/run-artifact.sh") + 1]
        red = "RED" in (integrate.Path(cwd) / "user/u.c").read_text()
        env = {"label": label, "exit": 1 if red else 0, "state": "complete", "log": f"/x/{label}.log"}
        return integrate.subprocess.CompletedProcess(argv, 0, json.dumps(env), "")
    lan = lander(landing, FakeCI())
    lan.runner = runner
    assert lan.build(ready(landing))["members"] == [good]
    assert journal(landing).get("pushes", 0) == 0 and journal(landing)["landing"] == [good]


def test_a_gate_launcher_that_stalls_before_the_hook_leaves_the_batch_built(landing, monkeypatch):
    (landing["stamp_hooks"] / "pre-push").write_text("#!/bin/sh\nexit 0\n")
    (landing["stamp_hooks"] / "pre-push").chmod(0o755)
    monkeypatch.setattr(integrate, "GATE_START_SECS", 2)    # the hook itself keeps the fixture's minute
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "st1")
    lander(landing, FakeCI()).build(ready(landing))
    stalled = lander(landing, FakeCI())
    stall = landing["state_i"].parent / "stall"
    stall.write_text("#!/bin/sh\nexec sleep 30\n")
    stall.chmod(0o755)
    stalled.sandbox = [str(stall)]                    # the launcher never reaches the shell that prints the marker
    t0 = time.monotonic()
    with pytest.raises(integrate.Refused, match="did not start"):
        stalled.land(ready(landing))
    assert time.monotonic() - t0 < 30                 # the push lock is let go at the start deadline
    assert journal(landing)["phase"] == "built" and handoffs(landing)[hid]["state"] == "integrating"


def test_a_rerun_with_an_unreadable_attempt_does_not_read_it_again(tmp_path):
    ci = integrate.GitHubCI(tmp_path)
    calls = []

    def fake_run(argv, repo):
        calls.append(argv[:3])
        return subprocess.CompletedProcess(argv, 0, "", "")
    ci.mod._run = fake_run
    ci._attempt = lambda rid: (calls.append(["attempt"]), None)[1]
    assert ci.rerun(41, None) is True
    assert calls == [["gh", "run", "rerun"]]


def test_a_short_gate_refusal_writes_no_transcript_and_old_ones_are_bounded(landing):
    lan = lander(landing, FakeCI())
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    lan.attempt = "a-short"
    assert lan._gate_log("refused: one line") == "refused: one line"
    assert not list(landing["state_i"].glob("pre-push-refused-*.log"))
    for i in range(integrate.GATE_LOGS_KEPT + 5):
        lan.attempt = f"a-{i:03d}"
        lan._gate_log("x" * (integrate.GATE_TAIL + 1))
        p = landing["state_i"] / f"pre-push-refused-a-{i:03d}.log"
        os.utime(p, (1_000_000 + i, 1_000_000 + i))
    kept = sorted(p.name for p in landing["state_i"].glob("pre-push-refused-*.log"))
    newest = f"pre-push-refused-a-{integrate.GATE_LOGS_KEPT + 4:03d}.log"
    assert len(kept) == integrate.GATE_LOGS_KEPT and kept[-1] == newest


def test_a_gate_launcher_that_closes_its_output_unstarted_is_stopped_at_once(landing, monkeypatch):
    (landing["stamp_hooks"] / "pre-push").write_text("#!/bin/sh\nexit 0\n")
    (landing["stamp_hooks"] / "pre-push").chmod(0o755)
    monkeypatch.setattr(integrate, "PUSH_SECS", 40)
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "co1")
    lander(landing, FakeCI()).build(ready(landing))
    quiet = landing["state_i"].parent / "quiet"
    quiet.write_text("#!/bin/sh\nexec >&- 2>&-\nexec sleep 60\n")
    quiet.chmod(0o755)
    lan = lander(landing, FakeCI())
    lan.sandbox = [str(quiet)]
    t0 = time.monotonic()
    with pytest.raises(integrate.Refused, match="did not start"):
        lan.land(ready(landing))
    assert time.monotonic() - t0 < 20 and journal(landing)["phase"] == "built"
    assert handoffs(landing)[hid]["state"] == "integrating"


def test_a_clear_with_nothing_of_its_own_reads_no_bus(landing, monkeypatch):
    waiting = worker(landing, "lane-1", "int k(void) { return 7; }\n", "nc1")
    landing["state_i"].mkdir(parents=True, exist_ok=True)
    (landing["state_i"] / integrate.REBUILDS).write_text(json.dumps({waiting: 2}))
    reads, real = [], integrate.read_handoffs
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: (reads.append(1), real(repo))[1])
    lander(landing, FakeCI())._clear_pushed({"members": [{"id": "pushed"}], "landing": ["pushed"]})
    assert reads == [] and json.loads((landing["state_i"] / integrate.REBUILDS).read_text()) == {waiting: 2}


# -- The integrator handover: the lease the runner reads, the one admission rule, the shared push lock

def _land_args(fx):
    return type("A", (), {"worktree": fx["wt"]})()


def _rec(passes):
    return {
        "passes": passes,
        "counted": 10 if passes else 0,
        "needed": 10,
        "disagreements": [],
        "compare_rev": integrate.COMPARE_CACHE_REV,
        "read_disagreements": [],
        "landed_with_read": 10 if passes else 0,
    }


def _selects(self, ready):
    """A land with no journal: it selects (judging admission) and builds nothing."""
    ready()
    return {"rechecked": []}


def test_a_land_that_fails_before_taking_work_leaves_no_lease(landing, monkeypatch):
    """A refusal (no bwrap, say) before any handoff is taken hands them back to the runner at once, call after call,
    and a later poll that succeeds holds the lease again."""
    state = integrate.state_dir()
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "lz")
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: _rec(True))

    def refuse(self, ready):
        raise integrate.Refused("bwrap is not installed")
    monkeypatch.setattr(integrate.Lander, "land", refuse)
    for _ in range(2):
        with pytest.raises(integrate.Refused):
            integrate._land(_land_args(landing), state, landing["primary"])
        assert not integrate.lanes.integrator_live()
    monkeypatch.setattr(integrate.Lander, "land", _selects)
    assert integrate._land(_land_args(landing), state, landing["primary"]) == 0
    assert integrate.lanes.integrator_live()
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: _rec(False))
    with pytest.raises(integrate.Refused, match="shadow record passes"):
        integrate._land(_land_args(landing), state, landing["primary"])
    assert not integrate.lanes.integrator_live()                   # a failing record hands everything back


def test_a_held_journal_closes_admission_and_the_lease(landing, monkeypatch):
    state = integrate.state_dir()
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "hj")
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: _rec(True))
    monkeypatch.setattr(integrate.Lander, "land", _selects)
    integrate._land(_land_args(landing), state, landing["primary"])
    assert integrate.lanes.integrator_live()
    (state / integrate.HOLD).write_text("{}")
    assert not integrate.admits_new_batch(state, _rec(True))
    integrate._land(_land_args(landing), state, landing["primary"])
    assert not integrate.lanes.integrator_live()

    def hold_now(self, ready):                                   # a hold this very call creates
        (state / integrate.HOLD).write_text("{}")
        return {}
    (state / integrate.HOLD).unlink()
    monkeypatch.setattr(integrate.Lander, "land", hold_now)
    integrate._land(_land_args(landing), state, landing["primary"])
    assert not integrate.lanes.integrator_live()


def test_build_under_a_hold_refuses_even_with_a_passing_record(landing, monkeypatch, capsys):
    """_build takes one admission answer for the lease and the build: a held journal waits for a person, so a
    passing record with a ready handoff and no journal still builds nothing and holds no lease."""
    state = integrate.state_dir()
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "bh")
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: _rec(True))
    monkeypatch.setattr(integrate.Live, "build", lambda self, ready: pytest.fail("built under a hold"))
    state.mkdir(parents=True, exist_ok=True)
    (state / integrate.HOLD).write_text("{}")
    args = integrate.argparse.Namespace(cmd="build", worktree=landing["wt"])
    assert integrate._build(args, state, landing["primary"]) == integrate.EXIT_REFUSED
    assert "held journal waits for a person" in capsys.readouterr().err
    assert not integrate.lanes.integrator_live() and handoffs(landing)[hid]["state"] == "ready"


def test_land_advances_an_owned_journal_without_the_shadow_scan(landing, monkeypatch):
    """Recovery never waits behind admission: a journal the integrator owns advances with no _compare, and the
    lease the batch was built under is kept, never renewed; a call with no journal still judges admission."""
    state = integrate.state_dir()
    worker(landing, "lane-1", "int k(void) { return 7; }\n", "oj")
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: _rec(True))
    monkeypatch.setattr(integrate.Lander, "land", _selects)
    integrate._land(_land_args(landing), state, landing["primary"])
    assert integrate.lanes.integrator_live()                       # the batch's admission published the lease
    lease = (state / integrate.lanes.INTEGRATOR_LEASE).read_text()
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: pytest.fail("scanned before the journal advanced"))
    for phase in ("built",) + integrate.OWNED_PHASES:
        monkeypatch.setattr(integrate, "read_journal", lambda st, p=phase: {"phase": p, "attempt": "a1"})
        advanced = []
        monkeypatch.setattr(integrate.Lander, "land", lambda self, ready, a=advanced: a.append(1) or {})
        assert integrate._land(_land_args(landing), state, landing["primary"]) == 0
        assert advanced and integrate.lanes.integrator_live(), phase
        # Never renewed: polling a journal (unreadable CI, say) cannot hold the runner off past the grace.
        assert (state / integrate.lanes.INTEGRATOR_LEASE).read_text() == lease, phase


def test_a_rebuild_the_admission_rule_refuses_returns_its_members_and_builds_nothing(landing):
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "ad")
    lander(landing, FakeCI()).build(ready(landing))
    _main_commit(landing["primary"], "docs/runner.md", "# runner\n")
    git(landing["primary"], "push", "-q", "origin", "main")
    before = origin_main(landing)
    lan = lander(landing, FakeCI())
    lan.admit = lambda: False
    out = lan.land(ready(landing))
    assert out.get("refused"), out
    assert journal(landing) is None and origin_main(landing) == before
    assert handoffs(landing)[hid]["state"] == "ready"              # the runner may take it


def test_push_lock_runs_the_command_holding_the_lock_it_inherits(landing, tmp_path):
    """The runner's ship step: the command holds the integrator's push lock (a second taker is refused while it
    runs), keeps the caller's environment, and its exit status is the verb's."""
    probe = ("import fcntl,os,sys;fd=os.open(sys.argv[1],os.O_RDWR)\n"
             "mine=[f for f in os.listdir('/proc/self/fd') if f!=str(fd) and\n"
             "      os.path.realpath(f'/proc/self/fd/{f}')==os.path.realpath(sys.argv[1])]\n"
             "if not mine: sys.exit(7)\n"                       # the locked descriptor was not inherited
             "try:\n fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB);sys.exit(9)\n"
             "except BlockingIOError:\n sys.exit(int(os.environ.get('PUSH_LOCK_PROBE','0')))\n")
    lock = integrate.lanes.bus_dir() / integrate.PUSH_LOCK
    env = dict(os.environ, PUSH_LOCK_PROBE="5")
    r = subprocess.run([sys.executable, str(integrate.__file__), "push-lock", "--", sys.executable, "-c", probe,
                        str(lock)], env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 5, r.stdout + r.stderr                 # held while it ran, environment kept
    assert integrate.push_locked([]) == 2


def test_push_lock_stops_a_stalled_command_and_its_group_at_the_deadline(landing, tmp_path, monkeypatch):
    """A locked pull or push that stalls is stopped with its whole process group at PUSH_SECS (a grandchild holding
    the inherited lock descriptor included), the verb reports the timeout, and the next taker gets the lock."""
    monkeypatch.setattr(integrate, "PUSH_SECS", 1.0)
    pids = tmp_path / "pids"
    stall = ("import os,subprocess,sys,time\n"
             "g=subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)'],close_fds=False)\n"
             f"open({str(pids)!r},'w').write(f'{{os.getpid()}} {{g.pid}}')\n"
             "time.sleep(60)\n")
    start = time.monotonic()
    assert integrate.push_locked([sys.executable, "-c", stall]) == integrate.EXIT_PUSH_TIMEOUT
    assert time.monotonic() - start < 1.0 + integrate.GROUP_GRACE + 5
    for pid in map(int, pids.read_text().split()):
        try:
            state = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0]
        except FileNotFoundError:
            state = "gone"
        assert state in ("gone", "Z"), (pid, state)
    with integrate.push_lock(timeout=1.0):                    # the lock is free again
        pass


def _gone(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z"
    except FileNotFoundError:
        return True


def _wait_for(path, secs=20):
    end = time.monotonic() + secs
    while not path.exists() or not path.read_text().strip():
        assert time.monotonic() < end, f"{path} never written"
        time.sleep(0.05)
    return path.read_text()


def _child_holding_the_lock(body):
    """A separate process that imports the integrator and runs `body` (it is stopped outright by the test)."""
    here = str(Path(integrate.__file__).parent)
    code = f"import sys\nsys.path.insert(0, {here!r})\nimport integrate\n{body}\n"
    return subprocess.Popen([sys.executable, "-c", code], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def _lock_taken():
    try:
        with integrate.push_lock(timeout=0.2):
            return False
    except integrate.Refused:
        return True


def test_a_killed_push_lock_wrapper_still_frees_the_lock_at_the_deadline(landing, tmp_path):
    """The deadline outlives the wrapper: with the wrapper killed outright (no finally, no handler) while its locked
    command stalls, the command keeps the lock only until PUSH_SECS, then its whole group is stopped and the next
    pusher takes the lock."""
    pids = tmp_path / "pids"
    # The grandchild ignores TERM and holds the lock descriptor: a deadline that sent TERM first would see the
    # direct child exit and stop waiting while the grandchild kept the lock (round 2, 2026-12-09).
    stall = ("import os,subprocess,sys,time\n"
             "g=subprocess.Popen([sys.executable,'-c','import signal,time; "
             "signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)'],close_fds=False)\n"
             f"open({str(pids)!r},'w').write(f'{{os.getpid()}} {{g.pid}}')\n"
             "time.sleep(60)\n")
    wrapper = _child_holding_the_lock(f"integrate.PUSH_SECS = 2.0\n"
                                      f"sys.exit(integrate.push_locked([sys.executable, '-c', {stall!r}]))")
    try:
        stalled = [int(p) for p in _wait_for(pids).split()]
        wrapper.kill()
        wrapper.wait(timeout=10)
        assert _lock_taken()                                     # the command still holds it: no push can overtake
        start = time.monotonic()
        with integrate.push_lock(timeout=2.0 + integrate.GROUP_GRACE + 8):
            assert time.monotonic() - start < 2.0 + integrate.GROUP_GRACE + 8
        assert all(_gone(p) for p in stalled), stalled
    finally:
        if wrapper.poll() is None:
            wrapper.kill()
            wrapper.wait(timeout=10)


def test_a_locked_git_keeps_the_lock_after_its_caller_dies_until_its_deadline(landing, tmp_path):
    """The integrator's own push: git under the lock inherits it and runs lock-bound, so an integrator killed
    mid-transport cannot free the lock while its push may still move main, and the push still ends at its bound."""
    marker = tmp_path / "started"
    body = (f"with integrate.push_lock() as fd:\n"
            f"    open({str(marker)!r}, 'w').write('1')\n"
            f"    integrate.git(integrate.Path({str(landing['primary'])!r}), '-c', 'alias.stall=!sleep 60', 'stall',\n"
            f"                  check=False, timeout=2.0, lock_fd=fd)\n")
    caller = _child_holding_the_lock(body)
    try:
        _wait_for(marker)
        time.sleep(0.5)                                          # git and its stall are running under the bound
        caller.kill()
        caller.wait(timeout=10)
        assert _lock_taken()                                     # git still holds it
        start = time.monotonic()
        with integrate.push_lock(timeout=2.0 + integrate.GROUP_GRACE + 8):
            assert time.monotonic() - start < 2.0 + integrate.GROUP_GRACE + 8
    finally:
        if caller.poll() is None:
            caller.kill()
            caller.wait(timeout=10)


def test_a_push_to_main_outside_the_push_lock_is_refused(landing):
    with pytest.raises(integrate.Refused, match="outside the push lock"):
        lander(landing, FakeCI())._push("0" * 40)


def test_land_judges_admission_afresh_at_each_selection(landing, monkeypatch):
    """A rebuild after main moved asks again: a record that passed for the first selection and fails on the moved
    tip refuses the reselection, and the lease follows the last judgement."""
    state, answers = integrate.state_dir(), iter([True, False])
    hid = worker(landing, "lane-1", "int k(void) { return 7; }\n", "af")
    monkeypatch.setattr(integrate, "_compare", lambda *a, **k: _rec(next(answers)))
    seen = {}

    def land(self, ready):
        seen["selected"] = ready()
        seen["reselect"] = self.admit()
        return {}
    monkeypatch.setattr(integrate.Lander, "land", land)
    assert integrate._land(_land_args(landing), state, landing["primary"]) == 0
    assert [h["id"] for h in seen["selected"]] == [hid] and seen["reselect"] is False
    assert not integrate.lanes.integrator_live()


def test_land_gives_its_rebuilds_the_same_admission_answer(landing, monkeypatch):
    state, seen = integrate.state_dir(), []
    monkeypatch.setattr(integrate.Lander, "land", lambda self, ready: seen.append(self.admit()) or {})
    for passes in (True, False):
        monkeypatch.setattr(integrate, "_compare", lambda *a, p=passes, **k: _rec(p))
        integrate._land(_land_args(landing), state, landing["primary"])
    assert seen == [True, False]
