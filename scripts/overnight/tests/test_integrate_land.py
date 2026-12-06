#!/usr/bin/env python3
"""The scripted integrator lands live batches (section 24 of the lanes and integration TODO).

On a fixture bus, primary checkout and origin, a built batch is pushed once under the push lock, CI is read on
the pushed commit, and every member is then landed, rejected or held on a freshly fetched tip; red CI rolls the
batch back in one commit and returns a batch's members to be built alone, or rejects a solo member."""
import importlib
import json
import sys

import pytest

lv = importlib.import_module("test_integrate_live")
fl, git, bus_cmd, _main_commit = lv.fl, lv.git, lv.bus_cmd, lv._main_commit
four_repo, live, worker, handoffs, ready = lv.four_repo, lv.live, lv.worker, lv.handoffs, lv.ready
integrate, SCHED, APP, PLAN = lv.integrate, lv.SCHED, lv.APP, lv.PLAN


class FakeCI:
    """CI answers in order: "green", "red", "running", "cancelled"; re-runs are recorded and accepted."""

    def __init__(self, *answers, take_rerun=True):
        self.answers, self.seen, self.reruns, self.take_rerun = list(answers), [], [], take_rerun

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

    def rerun(self, run_id):
        self.reruns.append(run_id)
        return self.take_rerun


def lander(fx, ci):
    return integrate.Lander(fx["primary"], fx["wt"], fx["state_i"], [], runner=lv.green,
                            commit_hooks=fx["stamp_hooks"], plan_sync=[sys.executable, "-c", PLAN],
                            today="2026-12-06", ci=ci)


@pytest.fixture
def landing(live, monkeypatch):
    monkeypatch.setattr(integrate, "PUSH_SECS", 60)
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
