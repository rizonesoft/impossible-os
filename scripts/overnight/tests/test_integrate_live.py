#!/usr/bin/env python3
"""The integrator builds stamped live candidates (the stamped-candidate build of the lanes and integration TODO).

On a fixture bus, primary checkout and origin, the live build takes the ready handoffs, rejects one that
conflicts with main alone, picks the rest through the bus verbs, copies each section's imported receipts into
its own checkout so the real stamp gate can judge the stamp commit, stamps and commits each member, and keeps
only what its checks pass. A journal written before the first begin lets the next start return the members a
killed build left mid-attempt."""
import importlib
import json
import os
import sys
import textwrap

import pytest

fl = importlib.import_module("test_four_lanes")
REPO, bus_cmd, git, _main_commit = fl.REPO, fl.bus_cmd, fl.git, fl._main_commit
four_repo = fl.four_repo

sys.path.insert(0, str(REPO / "scripts" / "overnight"))
integrate = importlib.import_module("integrate")

SEC = "§"
SCHED, APP, UI = "todo/02-kernel-core/TODO-01-sched.md", "todo/11-apps/TODO-02-app.md", "todo/08-graphics-ui/TODO-03-ui.md"
LANES = {"lane-1": (SCHED, "src/kernel/k.c"), "lane-2": (APP, "user/u.c"), "lane-3": (UI, "docs/other.md")}


class Killed(BaseException):
    """A simulated kill of the integrator process at a chosen point (BaseException: nothing in it may catch it)."""


def _todo(title: str, path: str) -> str:
    row = f"| x   |   1   |   {SEC}1    | {title:<23} | --         |  [ ]     |"
    return (f"# {title}\n\n"
            "| x   |   #   |    S    | Title                   | Depends On |  Status  |\n"
            "|-----|-------|---------|-------------------------|------------|----------|\n"
            f"{row}\n\n"
            f"## 1. {title}\n\n- [x] work `{path}`\n\n**Test checkpoint:** it works.\n\n---\n")


# The stamp hook: the real three-pass judgement of the repository's gate, run at the checkout being committed,
# so a stamp lands only when the receipts the integrator copied there satisfy it.
JUDGE = textwrap.dedent(f"""\
    import subprocess, sys
    sys.path.insert(0, {str(REPO / ".claude" / "hooks")!r})
    import section_commit_gate as gate
    from pathlib import Path
    root = Path(subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True).stdout.strip())
    head = subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True, cwd=root).stdout.strip()
    staged = subprocess.run(["git", "diff", "--cached", "--name-only"], capture_output=True, text=True,
                            cwd=root).stdout.split()
    todo = next(p for p in staged if p.startswith("todo/"))
    receipts, readable = gate._pass_receipts(root, todo, "1")
    issues = gate._three_pass_issues(root, "1", receipts, readable, head, todo=todo)
    with open(root.parent / "judged.txt", "a") as fh:
        fh.write(f"{{todo}} {{issues}}\\n")
    sys.exit(1 if issues else 0)
    """)

# The plan check: refuses a candidate whose user/u.c carries the marker (a stamp the plan would not accept).
PLAN = "import pathlib, sys; sys.exit(1 if 'BREAKS-PLAN' in pathlib.Path('user/u.c').read_text() else 0)"


def green(argv, cwd, timeout):
    label = argv[argv.index("scripts/overnight/run-artifact.sh") + 1]
    env = {"label": label, "exit": 0, "state": "complete", "log": f"/x/{label}.log"}
    return integrate.subprocess.CompletedProcess(argv, 0, json.dumps(env), "")


@pytest.fixture
def live(four_repo):
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    for todo, title, path in ((SCHED, "Sched", "src/kernel/k.c"), (APP, "App", "user/u.c"),
                              (UI, "UI", "docs/other.md")):
        _main_commit(primary, todo, _todo(title, path))
    origin = tmp / "origin.git"
    git(tmp, "init", "-q", "--bare", str(origin))
    git(primary, "remote", "add", "origin", str(origin))
    git(primary, "push", "-q", "origin", "main")
    for n in (1, 2, 3):                                   # the workers start from today's main
        git(four_repo[f"lane-{n}"], "-c", "core.hooksPath=/dev/null", "reset", "-q", "--hard", "main")
    hooks = tmp / "stamp-hooks"
    hooks.mkdir()
    (hooks / "judge.py").write_text(JUDGE)
    (hooks / "pre-commit").write_text(f"#!/bin/sh\nexec {sys.executable} {hooks / 'judge.py'}\n")
    (hooks / "pre-commit").chmod(0o755)
    return dict(four_repo, origin=origin, stamp_hooks=hooks, wt=tmp / "integrator", state_i=tmp / "integrator-state")


def worker(fx, lane: str, text: str, prefix: str) -> str:
    """A reviewed worker change handed off from `lane`: its handoff id."""
    primary, wt = fx["primary"], fx[lane]
    todo, path = LANES[lane]
    bus_cmd(primary, "beat", lane, "--pid", str(os.getpid()), "--task", prefix)
    bus_cmd(primary, "assign", lane, "--todo", todo, "--section", "1", "--paths", path)
    base = git(wt, "rev-parse", "HEAD").stdout.strip()
    (wt / path).write_text(text)
    git(wt, "add", path)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", f"{lane} work")
    head = git(wt, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt, todo, 1, base, head, prefix=prefix, absolute_logs=True)
    r = bus_cmd(primary, "handoff", lane, "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "ready", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    return json.loads(r.stdout)["handoff"]["handoff_id"]


def make(fx):
    return integrate.Live(fx["primary"], fx["wt"], fx["state_i"], [], runner=green,
                          commit_hooks=fx["stamp_hooks"], plan_sync=[sys.executable, "-c", PLAN],
                          today="2026-12-05")


def ready(fx) -> list[dict]:
    return [h for h in integrate.read_handoffs(fx["primary"]).values() if h.get("state") == "ready"]


def handoffs(fx) -> dict:
    return integrate.read_handoffs(fx["primary"])


def test_a_batch_of_three_builds_one_stamped_candidate_holding_only_the_clean_member(live):
    primary = live["primary"]
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "c1")
    breaks = worker(live, "lane-2", "int u(void) { return 1; } /* BREAKS-PLAN */\n", "c2")
    conflicting = worker(live, "lane-3", "# Other, from the worker\n", "c3")
    _main_commit(primary, "docs/other.md", "# Other, from main\n")       # the worker's file moved under it
    git(primary, "push", "-q", "origin", "main")
    base = git(primary, "rev-parse", "main").stdout.strip()

    out = make(live).build(ready(live))

    assert out["base"] == base and out["members"] == [clean]
    hos = handoffs(live)
    assert hos[clean]["state"] == "integrating"
    assert hos[conflicting]["state"] == "rejected" and hos[conflicting]["reject_stage"] == "conflict"
    assert base in hos[conflicting]["reject_reason"]                     # the fix request names the base
    assert hos[breaks]["state"] == "rejected" and hos[breaks]["reject_stage"] == "stamp"
    # The candidate is the base plus the clean member's pick and its stamp commit, and nothing else.
    wt = live["wt"]
    log = git(wt, "log", "--format=%s", f"{base}..{out['candidate']}").stdout.splitlines()
    assert log == [f"integrator: stamp {SCHED} section 1 (handoff {clean})", "lane-1 work"]
    sched = git(wt, "show", f"{out['candidate']}:{SCHED}").stdout
    assert "|  [x]     |" in sched and "> **Verified:** 2026-12-05 | commit `" in sched
    assert f"imported from handoff `{clean}`: plan 1, round 1" in sched
    assert "BREAKS-PLAN" not in git(wt, "show", f"{out['candidate']}:user/u.c").stdout
    # The real stamp gate judged the stamp at the candidate's root with the copied receipts, and passed it.
    judged = (live["tmp"] / "judged.txt").read_text().splitlines()
    assert f"{SCHED} []" in judged
    # The disposable copy is gone before the checks, and the journal hands the candidate on.
    assert not (wt / ".claude" / "overnight" / "reviews").exists()
    journal = json.loads((live["state_i"] / "batch.json").read_text())
    assert journal["phase"] == "built" and journal["candidate"] == out["candidate"]
    assert journal["landing"] == [clean]


def test_a_kill_right_after_the_first_begin_is_requeued_by_the_next_start(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "k1")
    real = integrate.bus

    def bus(repo, *args):
        out = real(repo, *args)
        if args[0] == "integrate-begin":
            raise Killed()
        return out
    monkeypatch.setattr(integrate, "bus", bus)
    with pytest.raises(Killed):
        make(live).build(ready(live))
    assert handoffs(live)[hid]["state"] == "integrating"
    journal = json.loads((live["state_i"] / "batch.json").read_text())
    assert [m["id"] for m in journal["members"]] == [hid]

    monkeypatch.setattr(integrate, "bus", real)
    make(live).reconcile()
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and not h.get("route")
    assert not (live["state_i"] / "batch.json").exists()


def test_an_interrupted_deferral_is_finished_with_its_own_route_on_restart(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "d1")
    real = integrate.bus
    real_steps = integrate.lane_bus._requeue_steps

    def bus(repo, *args):
        if args[0] == "integrate-import":
            raise integrate.BusRefused(66, "BusChainRefused", "the chain does not transfer")
        if args[0] == "integrate-defer":                  # the intent is written, then the process dies
            hos = json.loads((live["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json").read_text())
            assert not hos["handoffs"][hid].get("requeue_intent")
            write_intent_only(repo, args)
            raise Killed()
        return real(repo, *args)

    def write_intent_only(repo, args):
        integrate.lane_bus._requeue_steps = lambda *a, **k: (_ for _ in ()).throw(Killed())
        try:
            integrate.lane_bus.main(["--repo-root", str(repo), *args])
        except Killed:
            pass
        finally:
            integrate.lane_bus._requeue_steps = real_steps
    monkeypatch.chdir(live["primary"])
    monkeypatch.setattr(integrate, "bus", bus)
    with pytest.raises(Killed):
        make(live).build(ready(live))
    pending = handoffs(live)[hid]
    assert pending.get("requeue_intent", {}).get("route") == "main"
    monkeypatch.setattr(integrate, "bus", real)
    make(live).reconcile()
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and h.get("route") == "main" and h.get("defer_reason") == "chain"
    assert not h.get("requeue_intent") and not (live["state_i"] / "batch.json").exists()


@pytest.mark.parametrize("code,cls,route", [
    (75, "BusRetry", None),
    (65, "BusManifestDamage", "main"),
    (66, "BusChainRefused", "main"),
])
def test_each_import_refusal_takes_its_own_disposition(live, monkeypatch, code, cls, route):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", f"i{code}")
    other = worker(live, "lane-2", "int u(void) { return 2; }\n", f"j{code}")
    real = integrate.bus

    def bus(repo, *args):
        if args[0] == "integrate-import" and args[1] == hid:
            raise integrate.BusRefused(code, cls, "line 3 of main's manifest is unreadable")
        return real(repo, *args)
    monkeypatch.setattr(integrate, "bus", bus)
    out = make(live).build(ready(live))
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and h.get("route") == route
    if route:
        assert h.get("defer_detail") == "line 3 of main's manifest is unreadable"
    # Its picks were undone before the next member: the candidate holds only the other one.
    assert out["members"] == [other]
    log = git(live["wt"], "log", "--format=%s", f"{out['base']}..{out['candidate']}").stdout.splitlines()
    assert log == [f"integrator: stamp {APP} section 1 (handoff {other})", "lane-2 work"]


@pytest.mark.parametrize("cls,stage", [("BusError", "record"), ("TimeoutExpired", None)])
def test_a_record_refusal_rejects_only_when_the_bus_decided_it(live, monkeypatch, cls, stage):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", f"r{cls[:3]}")
    real = integrate.bus

    def bus(repo, *args):
        if args[0] == "integrate-record":
            raise integrate.BusRefused(2, cls, "no match")
        return real(repo, *args)
    monkeypatch.setattr(integrate, "bus", bus)
    make(live).build(ready(live))
    h = handoffs(live)[hid]
    if stage:
        assert h["state"] == "rejected" and h["reject_stage"] == stage and "rebase onto" in h["reject_reason"]
    else:
        assert h["state"] == "ready"                       # a read failure sends no fix request


def test_a_solo_handoff_is_built_alone(live):
    lv = make(live)
    hs = [{"id": "a", "created_at": 1, "solo": True}, {"id": "b", "created_at": 2},
          {"id": "c", "created_at": 3, "route": "main"}]
    assert [h["id"] for h in lv.select(hs)] == ["a"]
    hs[0]["created_at"] = 9
    assert [h["id"] for h in lv.select(hs)] == ["b"]


def test_stamp_text_flips_exactly_the_section_s_row_and_refuses_a_second_stamp():
    text = _todo("Sched", "src/kernel/k.c")
    out = integrate.stamp_text(text, "1", "V", "Q")
    assert "|  [x]     |" in out and out.count("[x]") == 2            # the row and the already-done item
    assert "\n> **Verified:** V\n> **Quality reviewed:** Q\n\n---\n" in out
    with pytest.raises(ValueError, match="already carries a stamp"):
        integrate.stamp_text(out, "1", "V", "Q")
    with pytest.raises(ValueError, match="no section 2"):
        integrate.stamp_text(text, "2", "V", "Q")


def test_a_red_check_isolates_the_failing_member_on_rebuilt_stamped_subsets(live):
    good = worker(live, "lane-1", "int k(void) { return 7; }\n", "g1")
    bad = worker(live, "lane-2", "int u(void) { return 1; } /* RED */\n", "b1")

    def runner(argv, cwd, timeout):
        label = argv[argv.index("scripts/overnight/run-artifact.sh") + 1]
        red = "RED" in (integrate.Path(cwd) / "user/u.c").read_text()
        env = {"label": label, "exit": 1 if red else 0, "state": "complete", "log": f"/x/{label}.log"}
        return integrate.subprocess.CompletedProcess(argv, 0, json.dumps(env), "")

    lv = make(live)
    lv.runner = runner
    out = lv.build(ready(live))
    assert out["members"] == [good]
    h = handoffs(live)[bad]
    assert h["state"] == "rejected" and h["reject_stage"] == "verify"
    # The kept candidate is the good member's rebuilt stamped chain alone.
    log = git(live["wt"], "log", "--format=%s", f"{out['base']}..{out['candidate']}").stdout.splitlines()
    assert log == [f"integrator: stamp {SCHED} section 1 (handoff {good})", "lane-1 work"]
    assert handoffs(live)[good]["integrated_shas"][-1] == git(live["wt"], "rev-parse",
                                                               f"{out['candidate']}~1").stdout.strip()


def test_a_rejection_left_unannounced_is_replayed_once_on_restart(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "p1")
    real = integrate.bus
    real_post = integrate.lane_bus._post_message_once

    def bus(repo, *args):
        if args[0] == "integrate-import":
            raise integrate.BusRefused(2, "BusError", "boom")   # stands for any import refusal before the stamp
        return real(repo, *args)

    def reject_then_die(self, h, stage, reason, artifact=None, begun=True):
        integrate.lane_bus._post_message_once = lambda *a, **k: (_ for _ in ()).throw(Killed())
        try:
            integrate.lane_bus.main(["--repo-root", str(live["primary"]), "integrate-reject", h["id"], "--stage",
                                     stage, "--reason", reason, "--attempt", self.attempt, "--tree", str(self.wt)])
        finally:
            integrate.lane_bus._post_message_once = real_post
    monkeypatch.chdir(live["primary"])
    monkeypatch.setattr(integrate, "bus", bus)
    monkeypatch.setattr(integrate.Live, "_defer", lambda self, h, kind, exc: reject_then_die(self, h, "stamp", "x"))
    with pytest.raises(Killed):
        make(live).build(ready(live))
    h = handoffs(live)[hid]
    assert h["state"] == "rejected" and h.get("notified_at") is None
    monkeypatch.setattr(integrate, "bus", real)
    make(live).reconcile()
    h = handoffs(live)[hid]
    assert h["state"] == "rejected" and h.get("notified_at") is not None
    msgs = (live["state"] / "impossible-os" / "lanes" / "bus").rglob("*.json*")
    fixes = [m for m in msgs if "fix_request" in m.read_text(errors="replace")]
    assert fixes, "the fix request was sent"
    assert not (live["state_i"] / "batch.json").exists()
