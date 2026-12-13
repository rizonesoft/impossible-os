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
import subprocess
from pathlib import Path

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
    return (f"# {title}\n\n## Implementation Order\n\n"
            "| x   | Order | Section | Deliverable             | Depends On |  Status  |\n"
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
    # The count refresh in strict mode: the committed counts back out, so a stamp's tree is unchanged by it.
    (hooks / "post-commit").write_text("#!/bin/sh\nset -e\ngit show HEAD:COUNT.md > \"$COUNT_OUT\"\n"
                                       "if git cat-file -e HEAD:README.md 2>/dev/null; then "
                                       "git show HEAD:README.md > \"$README_OUT\"; fi\n")
    (hooks / "post-commit").chmod(0o755)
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


def _inbox_fixes(fx, lane: str, hid: str) -> int:
    path = fx["state"] / "impossible-os" / "lanes" / "bus" / "messages" / f"{lane}.jsonl"
    rows = [json.loads(x) for x in path.read_text().splitlines() if x.strip()] if path.exists() else []
    return sum(1 for r in rows if r.get("kind") == "fix_request" and (r.get("payload") or {}).get("handoff_id") == hid)


def test_a_pending_rejection_is_replayed_on_the_tree_its_attempt_recorded_and_sent_once(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "q1")
    real = integrate.bus
    real_post = integrate.lane_bus._post_message_once

    def bus(repo, *args):
        if args[0] == "integrate-import":
            raise integrate.BusRefused(2, "BusError", "boom")
        return real(repo, *args)

    def reject_then_die(self, h, kind, exc):
        integrate.lane_bus._post_message_once = lambda *a, **k: (_ for _ in ()).throw(Killed())
        try:
            integrate.lane_bus.main(["--repo-root", str(live["primary"]), "integrate-reject", h["id"], "--stage",
                                     "stamp", "--reason", "x", "--attempt", self.attempt, "--tree", str(self.wt)])
        finally:
            integrate.lane_bus._post_message_once = real_post
    monkeypatch.chdir(live["primary"])
    monkeypatch.setattr(integrate, "bus", bus)
    monkeypatch.setattr(integrate.Live, "_defer", reject_then_die)
    with pytest.raises(Killed):
        make(live).build(ready(live))
    monkeypatch.setattr(integrate, "bus", real)
    other = integrate.Live(live["primary"], live["tmp"] / "elsewhere", live["state_i"], [])   # another --worktree
    other.reconcile()
    assert handoffs(live)[hid].get("notified_at") is not None
    assert _inbox_fixes(live, "lane-1", hid) == 1
    other.reconcile()                                      # nothing left to replay: still exactly one
    assert _inbox_fixes(live, "lane-1", hid) == 1


def test_a_begin_that_fails_after_its_write_is_returned_whole(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "b2")
    real = integrate.bus

    def bus(repo, *args):
        out = real(repo, *args)
        if args[0] == "integrate-begin":
            raise integrate.BusRefused(2, "OSError", "the worker record could not be written")
        return out
    monkeypatch.setattr(integrate, "bus", bus)
    out = make(live).build(ready(live))
    assert out["candidate"] is None
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and not (live["state_i"] / "batch.json").exists()


def test_an_operational_pick_failure_in_the_plain_pass_leaves_only_that_member_ready(live, monkeypatch):
    bad = worker(live, "lane-1", "int k(void) { return 7; }\n", "o1")
    good = worker(live, "lane-2", "int u(void) { return 2; }\n", "o2")
    real = integrate.pick
    seen = []

    def pick(wt, h, hooks):
        if h["id"] == bad and not seen:
            seen.append(1)
            raise integrate.PickError("cherry-pick failed with no conflict")
        return real(wt, h, hooks)
    monkeypatch.setattr(integrate, "pick", pick)
    out = make(live).build(ready(live))
    assert out["members"] == [good]
    assert handoffs(live)[bad]["state"] == "ready"


def test_a_stamp_tool_past_its_limit_requeues_its_member_and_the_clean_one_still_builds(live, monkeypatch):
    slow = worker(live, "lane-2", "int u(void) { return 1; } /* SLOW */\n", "s1")
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "s2")
    monkeypatch.setattr(integrate, "GIT_SECS", 2)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    "import pathlib, time; time.sleep(30 if 'SLOW' in pathlib.Path('user/u.c').read_text() else 0)"]
    out = lv.build(ready(live))
    assert out["members"] == [clean]
    h = handoffs(live)[slow]
    assert h["state"] == "ready" and _inbox_fixes(live, "lane-2", slow) == 0


def test_a_missing_imported_row_waits_instead_of_rejecting_the_worker(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "m1")
    real = integrate.bus

    def bus(repo, *args):
        out = real(repo, *args)
        if args[0] == "integrate-import":
            out = dict(out, imported=[*out.get("imported", []), "a-job-main-never-saw"])
        return out
    monkeypatch.setattr(integrate, "bus", bus)
    out = make(live).build(ready(live))
    assert out["candidate"] is None
    assert handoffs(live)[hid]["state"] == "ready" and _inbox_fixes(live, "lane-1", hid) == 0


def test_the_build_refuses_without_the_sandbox(live):
    worker(live, "lane-1", "int k(void) { return 7; }\n", "n1")
    lv = make(live)
    lv.sandbox = None
    with pytest.raises(integrate.Refused, match="no bwrap"):
        lv.build(ready(live))


def test_a_journal_is_settled_before_the_record_gates_a_new_build(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "g2")
    real = integrate.bus

    def bus(repo, *args):
        out = real(repo, *args)
        if args[0] == "integrate-begin":
            raise Killed()
        return out
    monkeypatch.setattr(integrate, "bus", bus)
    with pytest.raises(Killed):
        make(live).build(ready(live))
    monkeypatch.setattr(integrate, "bus", real)
    monkeypatch.setattr(integrate, "state_dir", lambda: live["state_i"])
    monkeypatch.setattr(integrate, "_compare", lambda state, repo, locked=False, handoffs=None: {
        "passes": False, "counted": 0, "needed": 10, "disagreements": []})
    args = integrate.argparse.Namespace(cmd="build", worktree=live["wt"])
    assert integrate._build(args, live["state_i"], live["primary"]) == integrate.EXIT_REFUSED
    assert handoffs(live)[hid]["state"] == "ready" and not (live["state_i"] / "batch.json").exists()


def test_stamp_text_reads_an_order_table_and_a_section_column_that_differs_from_the_order():
    five = (f"# T\n\n## Implementation Order\n\n| x | Order | Deliverable | Depends On | Status |\n"
            f"|---|---|---|---|---|\n| x | 1 | One | -- | [x] |\n| x | 2 | Two | {SEC}1 | [ ] |\n\n"
            "## 1. One\n\nbody\n\n---\n\n## 2. Two\n\nbody two\n\n---\n")
    out = integrate.stamp_text(five, "2", "V", "Q")
    assert "| x | 2 | Two | " + SEC + "1 | [x] |" in out and "| x | 1 | One | -- | [x] |" in out
    six = (f"# T\n\n## Implementation Order\n\n| x | Order | Section | Deliverable | Depends On | Status |\n"
           f"|---|---|---|---|---|---|\n| x | 1 | {SEC}7 | Seven | -- | [ ] |\n| x | 2 | {SEC}1 | One | -- | [ ] |\n\n"
           "## 1. One\n\nbody\n\n---\n\n## 7. Seven\n\nbody seven\n")
    out = integrate.stamp_text(six, "1", "V", "Q")
    assert f"| x | 2 | {SEC}1 | One | -- | [x] |" in out and f"| x | 1 | {SEC}7 | Seven | -- | [ ] |" in out


def test_the_last_section_is_stamped_inside_its_body_before_the_closing_matter():
    text = (f"# T\n\n## Implementation Order\n\n| x | Order | Deliverable | Depends On | Status |\n"
            "|---|---|---|---|---|\n| x | 9 | Nine | -- | [ ] |\n\n"
            "## 9. Nine\n\nbody\n\n---\n\n## OS Comparison\n\ntable\n\n## Verification\n\n- [ ] check\n")
    out = integrate.stamp_text(text, "9", "V", "Q")
    assert out.index("> **Verified:** V") < out.index("## OS Comparison")
    assert "body\n\n> **Verified:** V\n> **Quality reviewed:** Q\n\n---\n\n## OS Comparison" in out


def test_a_journal_member_the_bus_does_not_hold_keeps_the_journal(live):
    worker(live, "lane-1", "int k(void) { return 7; }\n", "j1")      # binds the bus
    integrate.write_journal(live["state_i"], {"attempt": "a-gone", "base": "0" * 40, "state": "building",
                                              "members": [{"id": "no-such-handoff"}, {"not": "an id"}]})
    with pytest.raises(integrate.Refused, match="no such handoff"):
        make(live).reconcile()
    assert (live["state_i"] / "batch.json").exists()


def test_a_link_a_stamp_tool_leaves_cannot_redirect_the_hosts_commit_message(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "l1")
    target = live["tmp"] / "precious.txt"
    target.write_text("keep me\n")
    hooks = live["tmp"] / "msg-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", hooks / "post-commit")
    for name in ("pre-commit", "commit-msg"):
        (hooks / name).write_text("#!/bin/sh\nexit 0\n")
        (hooks / name).chmod(0o755)
    lv = make(live)
    lv.commit_hooks = hooks
    out = live["state_i"] / "check-output"
    lv.plan_sync = [sys.executable, "-c", f"import os; os.makedirs({str(out)!r}, exist_ok=True); "
                    f"[os.symlink({str(target)!r}, os.path.join({str(out)!r}, n)) for n in ('stamp-commit-msg',) "
                    f"if not os.path.lexists(os.path.join({str(out)!r}, n))]"]
    res = lv.build(ready(live))
    assert res["members"] == [hid]
    assert target.read_text() == "keep me\n"


def test_the_lane_check_reads_the_bus_through_a_read_only_lock(live):
    worker(live, "lane-1", "int k(void) { return 7; }\n", "r1")    # the bus and its lock file exist
    lock = integrate.lanes.bus_dir() / "bus.lock"
    assert lock.exists()
    lock.chmod(0o444)                                               # what the sandbox's read-only mount makes it
    try:
        with integrate.lanes.bus_lock(shared=True):
            pass
        assert integrate.lanes.check_staged(live["primary"]) == 0
    finally:
        lock.chmod(0o600)


@pytest.mark.skipif(not integrate.shutil.which("bwrap"), reason="needs bwrap")
def test_a_stamp_through_the_real_sandbox_runs_the_lane_check_and_cannot_write_mains_receipts(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "w1")
    _main_commit(live["primary"], "todo/implementation-plan.md", "plan\n")     # what the real sync rewrites
    git(live["primary"], "push", "-q", "origin", "main")
    manifest = live["primary"] / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    hooks = live["tmp"] / "real-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", hooks / "post-commit")
    pre = hooks / "pre-commit"
    # The candidate's own lane check, as the repository's pre-commit runs it (HOME, and this checkout with it,
    # is masked inside the sandbox).
    pre.write_text(f"#!/bin/sh\nexec {sys.executable} scripts/lanes.py check-staged\n")
    pre.chmod(0o755)
    cm = hooks / "commit-msg"                      # reads the host-owned message from inside the sandbox
    cm.write_text("#!/bin/sh\ngrep -q '^integrator: stamp ' \"$1\"\n")
    cm.chmod(0o755)
    lv = make(live)
    lv.commit_hooks = hooks
    lv.sandbox = "auto"
    # A plan tool that tries to append to main's receipts: the read-only mount refuses it, so it fails the stamp
    # only if the write went through.
    lv.plan_sync = [sys.executable, "-c", f"import sys, pathlib\ntry:\n    open({str(manifest)!r}, 'a').write('x')\n"
                    "except OSError:\n    pathlib.Path('todo/implementation-plan.md').write_text('synced')\n    sys.exit(0)\nsys.exit(3)"]
    res = lv.build(ready(live))
    assert res["members"] == [hid], handoffs(live)[hid].get("reject_reason")
    assert manifest.read_bytes().endswith(b"\n")                  # the import's rows, and nothing appended after
    # The plan change the sync made is part of the stamp commit.
    assert git(live["wt"], "show", f"{res['candidate']}:todo/implementation-plan.md").stdout == "synced"


def test_a_begin_whose_record_shows_neither_outcome_keeps_the_journal(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "e1")
    real = integrate.bus
    real_read = integrate.read_handoffs

    def bus(repo, *args):
        out = real(repo, *args)
        if args[0] == "integrate-begin":
            monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {})   # the record cannot be found
            raise integrate.BusRefused(2, "OSError", "the response was lost")
        return out
    monkeypatch.setattr(integrate, "bus", bus)
    with pytest.raises(integrate.Refused, match="neither outcome"):
        make(live).build(ready(live))
    monkeypatch.setattr(integrate, "read_handoffs", real_read)
    assert (live["state_i"] / "batch.json").exists()
    assert handoffs(live)[hid]["state"] == "integrating"


def test_a_damaged_byte_elsewhere_in_mains_manifest_does_not_stop_a_stamp(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "u1")
    manifest = live["primary"] / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    manifest.parent.mkdir(parents=True, exist_ok=True)
    with manifest.open("ab") as f:
        f.write(b'{"jobId": "other", "note": "\xff\xfe"}\n')
    assert make(live).build(ready(live))["members"] == [hid]


def test_a_fenced_copy_of_the_section_stays_byte_for_byte_and_the_real_one_is_stamped():
    example = "## 2. Two\n\nbody two\n\n---\n"
    text = (f"# T\n\n```markdown\n{example}```\n\n## Implementation Order\n\n"
            "| x | Order | Deliverable | Depends On | Status |\n|---|---|---|---|---|\n| x | 2 | Two | -- | [ ] |\n\n"
            "## 1. One\n\nbody\n\n---\n\n" + example)
    out = integrate.stamp_text(text, "2", "V", "Q")
    assert out.startswith(f"# T\n\n```markdown\n{example}```\n")
    assert out.endswith("body two\n\n> **Verified:** V\n> **Quality reviewed:** Q\n\n---\n")


def test_an_unclosed_fence_is_a_stamp_refusal_of_that_member_and_the_clean_one_builds(live):
    bad = worker(live, "lane-2", "int u(void) { return 2; }\n", "f1")
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "f2")
    todo = live["primary"] / handoffs(live)[bad]["todo_file"]
    _main_commit(live["primary"], str(todo.relative_to(live["primary"])), todo.read_text() + "\n```\nunclosed\n")
    git(live["primary"], "push", "-q", "origin", "main")
    out = make(live).build(ready(live))
    assert out["members"] == [clean]
    h = handoffs(live)[bad]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp" and "structurally" in h["reject_reason"]


def test_a_link_the_first_members_tools_leave_cannot_redirect_the_second_receipt_copy(live):
    first = worker(live, "lane-1", "int k(void) { return 7; }\n", "v1")
    second = worker(live, "lane-2", "int u(void) { return 2; }\n", "v2")
    target = live["tmp"] / "precious.jsonl"
    target.write_text("keep me\n")
    reviews = live["wt"] / ".claude" / "overnight" / "reviews"
    lv = make(live)
    # The plan tool of whichever member runs first swaps the candidate's receipt copy for a link to the target.
    flag = live["tmp"] / "swapped"
    elsewhere = live["tmp"] / "elsewhere"
    elsewhere.mkdir()
    # Once, after its own gate passed: the receipt directory becomes a link to a directory outside the
    # candidate, its copy pointing at the target. The next member's copy must neither follow it nor fail on it.
    swap = live["tmp"] / "swap.py"
    swap.write_text(f"import os, pathlib, shutil\nr = pathlib.Path({str(reviews)!r})\n"
                    f"f = pathlib.Path({str(flag)!r})\n"
                    "if not f.exists():\n    f.write_text('1')\n    shutil.rmtree(r)\n"
                    f"    os.symlink({str(target)!r}, {str(elsewhere / 'manifest.jsonl')!r})\n"
                    f"    os.symlink({str(elsewhere)!r}, r)\n")
    hooks = live["tmp"] / "swap-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", hooks / "post-commit")
    (hooks / "pre-commit").write_text(f"#!/bin/sh\nset -e\n{live['stamp_hooks'] / 'pre-commit'}\n"
                                      f"{sys.executable} {swap}\n")
    (hooks / "pre-commit").chmod(0o755)
    lv.commit_hooks = hooks
    out = lv.build(ready(live))
    assert sorted(out["members"]) == sorted([first, second])
    assert target.read_text() == "keep me\n" and sorted(x.name for x in elsewhere.iterdir()) == ["manifest.jsonl"]


def test_write_nofollow_refuses_a_link_on_the_path_and_replaces_a_link_at_the_name(tmp_path):
    outside = tmp_path / "outside"
    outside.mkdir()
    root = tmp_path / "root"
    root.mkdir()
    (root / "a").symlink_to(outside, target_is_directory=True)
    with pytest.raises(OSError):
        integrate.write_nofollow(root, "a/f", b"x")
    assert not (outside / "f").exists()
    (root / "b").mkdir()
    (root / "b" / "f").symlink_to(outside / "g")
    integrate.write_nofollow(root, "b/f", b"y")
    assert (root / "b" / "f").read_bytes() == b"y" and not (outside / "g").exists()


def test_a_restart_keeps_the_journal_while_a_member_record_shows_no_outcome(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "z1")
    integrate.write_journal(live["state_i"], {"attempt": "a-z", "base": "0" * 40, "state": "building",
                                              "members": [{"id": hid}]})
    real = integrate.read_handoffs
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {hid: {"id": hid}})   # an id-only record
    with pytest.raises(integrate.Refused, match="neither an outcome"):
        make(live).reconcile()
    assert (live["state_i"] / "batch.json").exists()
    monkeypatch.setattr(integrate, "read_handoffs", real)
    make(live).reconcile()                         # the real record is ready: settled, the journal goes
    assert not (live["state_i"] / "batch.json").exists()


@pytest.mark.parametrize("record,step", [
    (None, "unknown"),
    ({"id": "h"}, "unknown"),                                                    # an id-only record
    ({"id": "h", "state": "ready"}, "settled"),                                  # never begun
    ({"id": "h", "state": "ready", "attempt": "a-old"}, "settled"),
    ({"id": "h", "state": "integrating", "attempt": "a-1"}, "return"),
    ({"id": "h", "state": "integrating"}, "unknown"),                            # integrating, no attempt
    ({"id": "h", "state": "integrating", "attempt": "a-2"}, "settled"),          # another attempt owns it
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": None}, "announce"),
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": 1796480000.25}, "settled"),
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": False}, "unknown"),      # damaged markers
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": ""}, "unknown"),
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": {"t": 1}}, "unknown"),
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": float("inf")}, "unknown"),
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": float("nan")}, "unknown"),
    ({"id": "h", "state": "rejected", "attempt": "a-1", "notified_at": 10**400}, "unknown"),
    ({"id": "h", "state": "rejected", "notified_at": None}, "unknown"),                         # missing attempt
    ({"id": "h", "state": "rejected", "attempt": "", "notified_at": None}, "unknown"),          # empty attempt
    ({"id": "h", "state": "rejected", "notified_at": 1796480000.25}, "settled"),                # completed disposition
    ({"id": "h", "state": "rejected", "attempt": "a-2", "notified_at": None}, "settled"),       # another owner
    ({"id": "h", "state": "integrating", "attempt": None,
      "attempts": [{"attempt": "a-1", "archived_at": 1796480000.5, "reason": "requeued"}]}, "settled"),
    ({"id": "h", "state": "integrating", "attempt": None,
      "attempts": [{"attempt": "a-1", "archived_at": float("inf"), "reason": "requeued"}]}, "unknown"),
    ({"id": "h", "state": "integrating", "attempt": None,
      "attempts": [{"attempt": "a-1", "archived_at": 1796480000.5, "reason": ""}]}, "unknown"),
    ({"id": "h", "state": "rolling-back", "attempt": "a-1"}, "unknown"),         # no journal step for it
    ({"id": "h", "state": "ready", "requeue_intent": {"attempt": "a-1"}}, "requeue"),
    ({"id": "h", "state": "integrating", "attempt": "a-1",
      "requeue_intent": {"attempt": "a-1", "route": "main"}}, "defer"),
    ({"id": "h", "state": "integrating", "attempt": "a-2", "requeue_intent": {"attempt": "a-2"}}, "unknown"),
])
def test_one_rule_says_what_a_record_leaves_for_an_attempt(record, step):
    assert integrate.journal_step(record, "a-1") == step


@pytest.mark.parametrize("damaged", [{"x": 1}, ["a"], 7, "has space", "../a"])
def test_a_damaged_attempt_field_is_no_evidence_of_a_takeover(damaged):
    assert integrate.journal_step({"id": "h", "state": "integrating", "attempt": damaged}, "a-1") == "unknown"
    assert integrate.journal_step({"id": "h", "state": "ready", "attempt": damaged}, "a-1") == "unknown"
    assert integrate.journal_step({"id": "h", "state": "made-up"}, "a-1") == "unknown"


@pytest.mark.parametrize("how", ["file", "parent"])
def test_a_linked_todo_in_the_candidate_never_stamps_mains_copy(live, how):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "t" + how[0])
    todo = handoffs(live)[hid]["todo_file"]
    mains = live["primary"] / todo
    before = mains.read_bytes()
    lv = make(live)
    real = integrate.Live.member

    def member(self, h):
        # Between the pick and the stamp, the candidate's TODO (or its directory) becomes a link to main's copy.
        orig_import = integrate.bus

        def bus(repo, *args):
            out = orig_import(repo, *args)
            if args[0] == "integrate-import":
                target = self.wt / todo
                if how == "file":
                    target.unlink()
                    target.symlink_to(mains)
                else:
                    integrate.shutil.rmtree(target.parent)
                    target.parent.symlink_to(mains.parent, target_is_directory=True)
            return out
        integrate.bus = bus
        try:
            return real(self, h)
        finally:
            integrate.bus = orig_import
    integrate.Live.member = member
    try:
        out = lv.build(ready(live))
    finally:
        integrate.Live.member = real
    assert out["members"] == []
    assert mains.read_bytes() == before
    h = handoffs(live)[hid]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp"


def test_a_cr_delimited_todo_stamps_its_own_row_and_the_batch_completes(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "cr")
    todo = handoffs(live)[hid]["todo_file"]
    text = (live["primary"] / todo).read_text()
    _main_commit(live["primary"], todo, text.replace("\n", "\r"))
    git(live["primary"], "push", "-q", "origin", "main")
    out = make(live).build(ready(live))
    assert out["members"] == [hid]
    raw = integrate.subprocess.run(["git", "-C", str(live["wt"]), "show", f"{out['candidate']}:{todo}"],
                                   capture_output=True, check=True).stdout.decode()     # bytes: no newline translation
    row = next(x for x in raw.splitlines() if f"{SEC}1" in x and x.startswith("|"))
    assert "[x]" in row and "\r" in raw and "\n" not in raw.split("## 1.")[0] and "> **Verified:**" in raw


def test_the_bus_refuses_an_attempt_id_outside_the_contract(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "ai")
    base = git(live["primary"], "rev-parse", "main").stdout.strip()
    integrate.ensure_worktree(live["primary"], live["wt"], base)
    for bad in ("has space", "x" * 129, "-leading"):
        with pytest.raises(integrate.BusRefused, match="is not one"):
            integrate.bus(live["primary"], "integrate-begin", hid, "--tree", str(live["wt"]), f"--attempt={bad}",
                          "--base", base)
    assert handoffs(live)[hid]["state"] == "ready"


def test_a_flooding_stamp_tool_is_stopped_and_its_member_returns_while_the_clean_one_builds(live, monkeypatch):
    noisy = worker(live, "lane-2", "int u(void) { return 1; } /* LOUD */\n", "f1")
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "f2")
    monkeypatch.setattr(integrate, "TOOL_OUTPUT_CAP", 1 << 16)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    "import pathlib, sys\nif 'LOUD' in pathlib.Path('user/u.c').read_text():\n"
                    "    while True: sys.stdout.write('x' * 4096)\n"]
    out = lv.build(ready(live))
    assert out["members"] == [clean]
    h = handoffs(live)[noisy]
    assert h["state"] == "ready" and _inbox_fixes(live, "lane-2", noisy) == 0


def test_run_capped_bounds_time_and_output(tmp_path):
    with pytest.raises(integrate.ToolFlood):
        integrate.run_capped([sys.executable, "-c", "import sys\nwhile True: sys.stdout.write('y' * 8192)"],
                             tmp_path, 30, cap=1 << 15)
    with pytest.raises(integrate.subprocess.TimeoutExpired):
        integrate.run_capped([sys.executable, "-c", "import time; time.sleep(30)"], tmp_path, 0.5)
    r = integrate.run_capped([sys.executable, "-c", "import sys; print('a'); print('b', file=sys.stderr)"],
                             tmp_path, 30)
    assert r.returncode == 0 and "a" in r.stdout and "b" in r.stdout


def test_one_clock_covers_assembly_and_check_and_its_expiry_settles_every_member(live):
    first = worker(live, "lane-1", "int k(void) { return 7; }\n", "d1")
    second = worker(live, "lane-2", "int u(void) { return 2; }\n", "d2")
    lv = make(live)
    lv.budget = 1.5
    lv.plan_sync = [sys.executable, "-c", "import time; time.sleep(30)"]    # assembly alone outlives the budget
    t0 = integrate.time.monotonic()
    out = lv.build(ready(live))
    assert integrate.time.monotonic() - t0 < 20     # the tool was stopped at the candidate's clock, not its own
    assert out["members"] == [] and out["candidate"] is None
    hos = handoffs(live)
    for hid, lane in ((first, "lane-1"), (second, "lane-2")):
        assert hos[hid]["state"] == "ready" and _inbox_fixes(live, lane, hid) == 0
    assert not (live["state_i"] / "batch.json").exists()


def test_a_clean_batch_is_picked_once_per_member(live, monkeypatch):
    a = worker(live, "lane-1", "int k(void) { return 7; }\n", "o1")
    b = worker(live, "lane-2", "int u(void) { return 2; }\n", "o2")
    calls = []
    real = integrate.pick
    monkeypatch.setattr(integrate, "pick", lambda wt, h, hooks: calls.append(h["id"]) or real(wt, h, hooks))
    out = make(live).build(ready(live))
    assert sorted(out["members"]) == sorted([a, b]) and sorted(calls) == sorted([a, b])


def test_a_conflict_only_with_an_earlier_pick_returns_the_member_to_ready(live, monkeypatch):
    a = worker(live, "lane-1", "int k(void) { return 7; }\n", "i1")
    b = worker(live, "lane-2", "int u(void) { return 2; }\n", "i2")
    real = integrate.pick
    seen = []

    def pick(wt, h, hooks):
        if h["id"] == b and not seen:              # in the batch it conflicts; alone on the base it picks
            seen.append(1)
            return False
        return real(wt, h, hooks)
    monkeypatch.setattr(integrate, "pick", pick)
    out = make(live).build(ready(live))
    assert out["members"] == [a]
    assert handoffs(live)[b]["state"] == "ready" and _inbox_fixes(live, "lane-2", b) == 0
    assert git(live["wt"], "rev-parse", "HEAD").stdout.strip() == out["candidate"]


def test_an_empty_build_fetches_nothing_and_makes_no_worktree(live, monkeypatch):
    monkeypatch.setattr(integrate, "fetch_base", lambda *a: pytest.fail("fetched for an empty build"))
    lv = make(live)
    lv.wt = live["tmp"] / "never-made"
    assert lv.build([])["candidate"] is None and not lv.wt.exists()


def test_the_shared_bus_lock_refuses_a_fifo_at_once(tmp_path, monkeypatch):
    import lanes
    monkeypatch.setattr(lanes, "bus_dir", lambda: tmp_path)
    os.mkfifo(tmp_path / "bus.lock")
    t0 = integrate.time.monotonic()
    for shared in (True, False):
        with pytest.raises(lanes.LaneError, match="not a regular file"):
            with lanes.bus_lock(timeout=1, shared=shared):
                pass
    assert integrate.time.monotonic() - t0 < 5
    (tmp_path / "bus.lock").unlink()
    (tmp_path / "bus.lock").symlink_to(tmp_path / "elsewhere")
    with pytest.raises(lanes.LaneError):
        with lanes.bus_lock(timeout=1, shared=True):
            pass


def test_one_members_own_git_timeout_returns_it_alone_and_the_batch_still_builds(live, monkeypatch):
    slow = worker(live, "lane-1", "int k(void) { return 7; }\n", "g1")
    fine = worker(live, "lane-2", "int u(void) { return 2; }\n", "g2")
    real = integrate.pick

    def pick(wt, h, hooks):
        if h["id"] == slow:
            raise integrate.subprocess.TimeoutExpired(["git", "cherry-pick"], 300)   # its own limit, clock left
        return real(wt, h, hooks)
    monkeypatch.setattr(integrate, "pick", pick)
    out = make(live).build(ready(live))
    assert out["members"] == [fine]
    assert handoffs(live)[slow]["state"] == "ready" and _inbox_fixes(live, "lane-1", slow) == 0


def test_an_expired_candidate_finishes_a_pending_deferral_and_returns_the_rest(live, monkeypatch):
    lv = make(live)
    lv.attempt = "a-x"
    one, two = {"id": "h1"}, {"id": "h2"}
    records = {"h1": {"id": "h1", "state": "integrating", "attempt": "a-x",
                      "requeue_intent": {"attempt": "a-x", "route": "main", "defer_reason": "chain"}},
               "h2": {"id": "h2", "state": "integrating", "attempt": "a-x"}}
    calls = []
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: records)
    monkeypatch.setattr(integrate, "bus", lambda repo, *args: calls.append(args[:2]) or {})
    lv._expire([one, two])
    assert ("integrate-defer", "h1") in calls and ("integrate-requeue", "h2") in calls
    assert set(lv.settled) == {"h1", "h2"}


def test_a_stamp_tool_that_leaves_a_process_running_is_stopped_and_inconclusive(tmp_path):
    marker = tmp_path / "late"
    late = f"import time, pathlib; time.sleep(3); pathlib.Path({str(marker)!r}).write_text('x')"
    helper = (f"import subprocess, sys\nsubprocess.Popen([sys.executable, '-c', {late!r}], "
              "stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n")
    with pytest.raises(integrate.ToolLingered):
        integrate.run_capped([sys.executable, "-c", helper], tmp_path, 30)
    integrate.time.sleep(4)
    assert not marker.exists()                     # the helper was stopped with its group


def test_a_fifo_in_place_of_the_journal_refuses_at_once(tmp_path):
    os.mkfifo(tmp_path / integrate.JOURNAL)
    t0 = integrate.time.monotonic()
    with pytest.raises(integrate.Refused, match="unreadable"):
        integrate.read_journal(tmp_path)
    assert integrate.time.monotonic() - t0 < 5


def test_a_pick_timeout_that_leaves_an_index_lock_returns_its_member_and_keeps_the_first_stamp(live, monkeypatch):
    first = worker(live, "lane-1", "int k(void) { return 7; }\n", "l1")
    second = worker(live, "lane-2", "int u(void) { return 2; }\n", "l2")
    real = integrate.pick

    def pick(wt, h, hooks):
        if h["id"] == second:                      # a git killed at its own limit, its lock left behind
            gitdir = integrate.Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
            (gitdir / "index.lock").write_text("")
            raise integrate.subprocess.TimeoutExpired(["git", "cherry-pick"], 300)
        return real(wt, h, hooks)
    monkeypatch.setattr(integrate, "pick", pick)
    out = make(live).build(ready(live))
    assert out["members"] == [first]
    assert handoffs(live)[second]["state"] == "ready" and _inbox_fixes(live, "lane-2", second) == 0


def test_a_bus_verb_past_its_own_limit_settles_its_member_from_the_record(live, monkeypatch):
    slow = worker(live, "lane-1", "int k(void) { return 7; }\n", "b1")
    fine = worker(live, "lane-2", "int u(void) { return 2; }\n", "b2")
    real = integrate.subprocess.run

    def run(argv, *a, **kw):
        out = real(argv, *a, **kw)                 # the verb wrote, then its answer never came back in time
        if "integrate-import" in argv and slow in argv:
            raise integrate.subprocess.TimeoutExpired(argv, kw.get("timeout") or 0)
        return out
    monkeypatch.setattr(integrate.subprocess, "run", run)
    out = make(live).build(ready(live))
    assert out["members"] == [fine]
    h = handoffs(live)[slow]
    assert h["state"] == "ready" and _inbox_fixes(live, "lane-1", slow) == 0
    assert h.get("route") != "main"                # returned to its lane, never deferred to main as damage


@pytest.mark.skipif(not integrate.shutil.which("bwrap"), reason="needs bwrap")
def test_a_stamp_helper_in_its_own_session_ends_with_its_tool_in_the_real_sandbox(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "p1")
    lv = make(live)
    lv.sandbox = "auto"
    lv.commit_hooks = live["tmp"] / "no-hooks"     # the fixture's hooks read host paths the sandbox masks
    lv.commit_hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", lv.commit_hooks / "post-commit")
    late = "import time, pathlib; time.sleep(3); pathlib.Path('late-marker').write_text('x')"
    lv.plan_sync = [sys.executable, "-c",
                    "import subprocess, sys\n"
                    f"subprocess.Popen([sys.executable, '-c', {late!r}], start_new_session=True, "
                    "stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"]
    out = lv.build(ready(live))
    assert out["members"] == [hid]
    integrate.time.sleep(4)
    assert not (live["wt"] / "late-marker").exists()   # the helper ended with its PID namespace


def test_the_journal_writer_never_opens_an_old_staging_name(tmp_path):
    os.mkfifo(tmp_path / (integrate.JOURNAL + ".tmp"))
    t0 = integrate.time.monotonic()
    integrate.write_journal(tmp_path, {"attempt": "a-1", "members": []})
    assert integrate.time.monotonic() - t0 < 5
    assert integrate.read_journal(tmp_path)["attempt"] == "a-1"


def _late(monkeypatch, verb: str, hid: str):
    """The real verb runs and writes; its answer then never comes back in time (once)."""
    real = integrate.subprocess.run
    hit = []

    def run(argv, *a, **kw):
        out = real(argv, *a, **kw)
        if verb in argv and hid in argv and not hit:
            hit.append(1)
            raise integrate.subprocess.TimeoutExpired(argv, kw.get("timeout") or 0)
        return out
    monkeypatch.setattr(integrate.subprocess, "run", run)
    return hit


def test_a_plan_rejection_past_its_bus_limit_sends_one_fix_request_and_assembly_goes_on(live, monkeypatch):
    bad = worker(live, "lane-2", "int u(void) { return 1; } /* REFUSE */\n", "r1")
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "r2")
    hit = _late(monkeypatch, "integrate-reject", bad)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    "import pathlib, sys; sys.exit(3 if 'REFUSE' in pathlib.Path('user/u.c').read_text() else 0)"]
    out = lv.build(ready(live))
    assert hit and out["members"] == [clean]
    assert handoffs(live)[bad]["state"] == "rejected" and _inbox_fixes(live, "lane-2", bad) == 1


def test_a_conflict_requeue_past_its_bus_limit_keeps_the_checked_candidate(live, monkeypatch):
    a = worker(live, "lane-1", "int k(void) { return 7; }\n", "q1")
    b = worker(live, "lane-2", "int u(void) { return 2; }\n", "q2")
    real = integrate.pick
    seen = []

    def pick(wt, h, hooks):
        if h["id"] == b and not seen:
            seen.append(1)
            return False
        return real(wt, h, hooks)
    monkeypatch.setattr(integrate, "pick", pick)
    hit = _late(monkeypatch, "integrate-requeue", b)
    out = make(live).build(ready(live))
    assert hit and out["members"] == [a] and out["candidate"]
    assert handoffs(live)[b]["state"] == "ready"
    assert integrate.read_journal(live["state_i"])["phase"] == "built"


def test_settlement_past_the_candidate_clock_is_the_batch_expiry_not_a_refusal(live, monkeypatch):
    lv = make(live)
    lv.attempt = "a-x"
    rec = {"id": "h1", "state": "integrating", "attempt": "a-x"}

    def bus(repo, *args):
        raise integrate.subprocess.TimeoutExpired(["lane_bus.py", *args], 1)
    monkeypatch.setattr(integrate, "bus", bus)
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {"h1": rec})
    with integrate.candidate_clock(integrate.time.monotonic() - 1):
        with pytest.raises(integrate.subprocess.TimeoutExpired):
            lv._settle("h1", rec, "why")
    assert "did not answer" in lv._settle("h1", rec, "why")   # off the clock: the member's own problem


def test_a_rejection_that_times_out_before_writing_is_sent_again_with_its_fix_request(live, monkeypatch):
    bad = worker(live, "lane-2", "int u(void) { return 1; } /* REFUSE */\n", "w1")
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "w2")
    real = integrate.subprocess.run
    hit = []

    def run(argv, *a, **kw):                       # the first reject stalls before it writes anything
        if "integrate-reject" in argv and bad in argv and not hit:
            hit.append(1)
            raise integrate.subprocess.TimeoutExpired(argv, kw.get("timeout") or 0)
        return real(argv, *a, **kw)
    monkeypatch.setattr(integrate.subprocess, "run", run)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    "import pathlib, sys; sys.exit(3 if 'REFUSE' in pathlib.Path('user/u.c').read_text() else 0)"]
    out = lv.build(ready(live))
    assert hit and out["members"] == [clean]
    assert handoffs(live)[bad]["state"] == "rejected" and _inbox_fixes(live, "lane-2", bad) == 1


def test_the_settlement_snapshot_waits_for_the_bus_lock_only_while_the_candidate_has_time(live, monkeypatch):
    seen = []

    @integrate.contextlib.contextmanager
    def held(timeout=10.0, shared=False):          # another command holds the bus through the wait
        seen.append(timeout)
        integrate.time.sleep(timeout)
        raise integrate.lanes.BusContention("held")
        yield
    monkeypatch.setattr(integrate.lanes, "bus_lock", held)
    t0 = integrate.time.monotonic()
    with integrate.candidate_clock(t0 + 0.5):
        with pytest.raises(integrate.subprocess.TimeoutExpired):
            integrate.read_handoffs(live["primary"])
    assert seen and seen[0] <= 0.5 and integrate.time.monotonic() - t0 < 3
    monkeypatch.setattr(integrate.lanes, "BUS_LOCK_SECS", 0.2)
    with pytest.raises(integrate.lanes.BusContention):   # off the clock contention stays what it is
        integrate.read_handoffs(live["primary"])


def test_a_rejection_that_never_writes_keeps_the_journal_and_the_restart_sends_it(live, monkeypatch):
    bad = worker(live, "lane-2", "int u(void) { return 1; } /* REFUSE */\n", "n1")
    real = integrate.subprocess.run
    hits = []

    def run(argv, *a, **kw):                       # every reject stalls before it writes, until the restart
        if "integrate-reject" in argv and bad in argv and not hits[-1:] == ["restart"]:
            hits.append(1)
            raise integrate.subprocess.TimeoutExpired(argv, kw.get("timeout") or 0)
        return real(argv, *a, **kw)
    monkeypatch.setattr(integrate.subprocess, "run", run)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    "import pathlib, sys; sys.exit(3 if 'REFUSE' in pathlib.Path('user/u.c').read_text() else 0)"]
    with pytest.raises(integrate.Refused):
        lv.build(ready(live))
    assert len(hits) >= 2 and handoffs(live)[bad]["state"] == "integrating"
    j = integrate.read_journal(live["state_i"])
    assert [m["dispose"]["args"][0] for m in j["members"] if "dispose" in m] == ["integrate-reject"]
    hits.append("restart")
    make(live).reconcile()                         # the next start finishes the rejection, never a requeue
    assert handoffs(live)[bad]["state"] == "rejected" and _inbox_fixes(live, "lane-2", bad) == 1
    assert integrate.read_journal(live["state_i"]) is None


def test_a_damaged_recorded_disposition_keeps_the_journal(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "n2")
    lv = make(live)
    lv.attempt = "a-1"
    lv.pending = {hid: {"args": ["rm", "-rf"], "head_sha": None}}
    assert "damaged" in lv._settle(hid, handoffs(live)[hid], "why")


def test_a_recorded_disposition_for_an_older_head_is_never_sent(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "n3")
    lv = make(live)
    lv.attempt = "a-1"
    lv.pending = {hid: {"args": ["integrate-reject", hid, "--stage", "stamp", "--reason", "old"],
                        "head_sha": "0" * 40}}
    lv._settle(hid, handoffs(live)[hid], "why")
    assert handoffs(live)[hid]["state"] == "ready" and _inbox_fixes(live, "lane-1", hid) == 0
    assert hid not in lv.pending


def test_a_replayed_rejection_that_writes_then_times_out_keeps_the_verified_survivor(live, monkeypatch):
    bad = worker(live, "lane-2", "int u(void) { return 1; } /* REFUSE */\n", "n4")
    clean = worker(live, "lane-1", "int k(void) { return 7; }\n", "n5")
    real = integrate.subprocess.run
    calls = []

    def run(argv, *a, **kw):
        if "integrate-reject" in argv and bad in argv:
            calls.append(1)
            if len(calls) == 1:                    # the first stalls before writing
                raise integrate.subprocess.TimeoutExpired(argv, kw.get("timeout") or 0)
            real(argv, *a, **kw)                   # the replay writes and notifies, then its answer is lost
            raise integrate.subprocess.TimeoutExpired(argv, kw.get("timeout") or 0)
        return real(argv, *a, **kw)
    monkeypatch.setattr(integrate.subprocess, "run", run)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    "import pathlib, sys; sys.exit(3 if 'REFUSE' in pathlib.Path('user/u.c').read_text() else 0)"]
    out = lv.build(ready(live))
    assert len(calls) == 2 and out["members"] == [clean]
    assert handoffs(live)[bad]["state"] == "rejected" and _inbox_fixes(live, "lane-2", bad) == 1
    assert not any("dispose" in m for m in integrate.read_journal(live["state_i"])["members"])



def test_a_settlement_step_that_finishes_then_loses_its_reply_is_settled_by_the_record(live, monkeypatch):
    lv = make(live)
    lv.attempt = "a-x"
    rec = {"id": "h1", "state": "rejected", "attempt": "a-x", "reject_stage": "verify"}   # announce is left
    done = dict(rec, notified_at=1.0)               # the verb finished; only its answer was lost

    def bus(repo, *args):
        raise integrate.subprocess.TimeoutExpired(["lane_bus.py", *args], 1)
    monkeypatch.setattr(integrate, "bus", bus)
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {"h1": done})
    assert lv._settle("h1", rec, "why") is None
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: {"h1": rec})
    assert "did not answer" in lv._settle("h1", rec, "why")   # still owed: the journal stays


def test_a_fenced_stamp_example_is_kept_and_the_section_is_stamped_once():
    example = "```markdown\n> **Verified:** Example only\n```\n"
    text = ("# T\n\n## Implementation Order\n\n"
            "| x | Order | Deliverable | Depends On | Status |\n|---|---|---|---|---|\n| x | 1 | One | -- | [ ] |\n\n"
            "## 1. One\n\nbody\n\n" + example + "\n---\n")
    out = integrate.stamp_text(text, "1", "V", "Q")
    assert example in out and out.count("> **Verified:** V") == 1
    with pytest.raises(ValueError, match="already carries a stamp"):
        integrate._stamp_text(out.replace("| [x] |", "| [ ] |"), "1", "V2", "Q2")


def test_a_plan_sync_that_edits_another_todo_rejects_the_stamp(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c1")
    other = next(p for p in (live["primary"] / "todo").rglob("TODO-*.md")
                 if str(p.relative_to(live["primary"])) != handoffs(live)[hid]["todo_file"])
    rel = str(other.relative_to(live["primary"]))
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c", f"import pathlib; p = pathlib.Path({rel!r}); p.write_text(p.read_text() + 'x')"]
    out = lv.build(ready(live))
    assert out["members"] == []
    h = handoffs(live)[hid]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp"


def test_the_count_refresh_amends_the_stamp_with_its_two_files_and_nothing_else(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c2")
    hooks = live["tmp"] / "count-hooks"
    hooks.mkdir()
    post = hooks / "post-commit"
    post.write_text("#!/bin/sh\n[ \"$COUNT_STRICT\" = 1 ] && [ -z \"$GIT_INDEX_FILE\" ] || exit 9\n"
                    "git rev-parse --short HEAD > \"$COUNT_OUT\"\n"
                    "git show HEAD:README.md > \"$README_OUT\"\n"
                    "mkdir -p .claude/overnight/reviews && echo r > .claude/overnight/reviews/x.json\n"
                    "git add -f .claude/overnight/reviews/x.json\necho y > stray.txt\n")
    post.chmod(0o755)
    lv = make(live)
    lv.commit_hooks = hooks
    out = lv.build(ready(live))
    assert out["members"] == [hid]
    head = out["candidate"]
    assert git(live["wt"], "show", f"{head}:COUNT.md").stdout.strip()
    changed = git(live["wt"], "diff-tree", "-r", "--name-only", f"{head}^", head).stdout.split()
    assert "COUNT.md" in changed and not {"stray.txt", ".claude/overnight/reviews/x.json"} & set(changed)
    assert git(live["wt"], "log", "-1", "--format=%s", head).stdout.startswith("integrator: stamp")
    post.write_text("#!/bin/sh\ngit show HEAD:COUNT.md > \"$COUNT_OUT\"\n"
                    "git show HEAD:README.md > \"$README_OUT\"\nexit 3\n")
    second = worker(live, "lane-2", "int u(void) { return 2; }\n", "c3")
    out = lv.build([h for h in ready(live) if h["id"] == second])
    assert out["members"] == [] and handoffs(live)[second]["state"] == "rejected"


def test_a_count_refresh_that_moves_head_is_refused(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c6")
    hooks = live["tmp"] / "move-hooks"
    hooks.mkdir()
    post = hooks / "post-commit"
    post.write_text("#!/bin/sh\nset -e\ngit show HEAD:COUNT.md > \"$COUNT_OUT\"\n"
                    "git show HEAD:README.md > \"$README_OUT\"\ngit update-ref HEAD $(git commit-tree HEAD^{tree} -p HEAD^ -m forged)\n")
    post.chmod(0o755)
    lv = make(live)
    lv.commit_hooks = hooks
    out = lv.build(ready(live))
    h = handoffs(live)[hid]
    assert out["members"] == [] and h["reject_stage"] == "stamp"


def test_a_stamp_tool_that_moves_head_rejects_the_stamp(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c7")
    hooks = live["tmp"] / "forge-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", hooks / "post-commit")
    # After its own judge passes, the gate moves HEAD to another commit with the same tree.
    (hooks / "pre-commit").write_text(f"#!/bin/sh\nset -e\n{live['stamp_hooks'] / 'pre-commit'}\n"
                                      "git update-ref HEAD $(git commit-tree HEAD^{tree} -p HEAD^ -m forged)\n")
    (hooks / "pre-commit").chmod(0o755)
    lv = make(live)
    lv.commit_hooks = hooks
    out = lv.build(ready(live))
    h = handoffs(live)[hid]
    assert out["members"] == [] and h["reject_stage"] == "stamp"


def test_a_crlf_checkout_keeps_the_host_stamp(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c8")
    monkeypatch.setenv("GIT_CONFIG_COUNT", "1")
    monkeypatch.setenv("GIT_CONFIG_KEY_0", "core.autocrlf")
    monkeypatch.setenv("GIT_CONFIG_VALUE_0", "true")
    out = make(live).build(ready(live))
    assert out["members"] == [hid], handoffs(live)[hid].get("reject_reason")


def test_a_rewritten_stamped_todo_is_refused_by_object_id_without_reading_it(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c4")
    todo = handoffs(live)[hid]["todo_file"]
    real = integrate.subprocess.run
    shown = []

    def run(argv, *a, **kw):
        if isinstance(argv, list) and "show" in argv and any(str(x).startswith(":") for x in argv):
            shown.append(argv)
        return real(argv, *a, **kw)
    monkeypatch.setattr(integrate.subprocess, "run", run)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c",
                    f"import pathlib; p = pathlib.Path({todo!r}); p.write_text(p.read_text() + 'x' * 4096)"]
    out = lv.build(ready(live))
    assert out["members"] == [] and handoffs(live)[hid]["reject_stage"] == "stamp"
    assert not shown                               # only object ids were compared


def test_an_oversized_or_fifo_todo_is_refused_without_reading_it(tmp_path):
    (tmp_path / "big.md").write_bytes(b"x" * 101)
    with pytest.raises(OSError, match="larger than"):
        integrate.read_nofollow(tmp_path, "big.md", limit=100)
    assert integrate.read_nofollow(tmp_path, "big.md", limit=101) == b"x" * 101
    os.mkfifo(tmp_path / "pipe.md")
    t0 = integrate.time.monotonic()
    with pytest.raises(OSError, match="not a regular file"):
        integrate.read_nofollow(tmp_path, "pipe.md")
    assert integrate.time.monotonic() - t0 < 5


def test_an_oversized_todo_rejects_its_member_at_stamp(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "c5")
    monkeypatch.setattr(integrate, "TODO_MAX", 16)
    monkeypatch.setattr(integrate.read_nofollow, "__defaults__", (16,))
    out = make(live).build(ready(live))
    h = handoffs(live)[hid]
    assert out["members"] == [] and h["reject_stage"] == "stamp" and "larger than" in h["reject_reason"]


def test_the_repositorys_count_hook_in_strict_mode_reports_a_failed_readme_render(tmp_path):
    hook = Path(__file__).resolve().parents[3] / ".githooks" / "post-commit"
    ident = ["-c", "user.email=t@example.com", "-c", "user.name=T", "-c", "core.hooksPath=/dev/null"]
    subprocess.run(["git", "init", "-q", str(tmp_path)], check=True)
    (tmp_path / "a.c").write_text("x\n")
    subprocess.run(["git", "-C", str(tmp_path), "add", "a.c"], check=True)
    subprocess.run(["git", "-C", str(tmp_path), *ident, "commit", "-q", "-m", "a"], check=True)
    env = {k: v for k, v in os.environ.items() if k != "GIT_INDEX_FILE"}
    env.update(COUNT_STRICT="1", COUNT_OUT=str(tmp_path / "c.out"), README_OUT=str(tmp_path / "r.out"))
    ok = subprocess.run(["bash", str(hook)], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=120)
    assert ok.returncode == 0 and (tmp_path / "c.out").read_text().strip()
    empty = tmp_path / "empty"                     # no commit at HEAD: the soft exit is exit 3 when strict
    subprocess.run(["git", "init", "-q", str(empty)], check=True)
    none = subprocess.run(["bash", str(hook)], cwd=empty, env=env, capture_output=True, text=True, timeout=120)
    assert none.returncode == 3
    (tmp_path / "README.md").write_text("<!-- COUNT-BADGE:START -->\n<!-- COUNT-BADGE:END -->\n")
    subprocess.run(["git", "-C", str(tmp_path), "add", "README.md"], check=True)
    subprocess.run(["git", "-C", str(tmp_path), *ident, "commit", "-q", "-m", "b"], check=True)
    bad = subprocess.run(["bash", str(hook)], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=120)
    assert bad.returncode == 3 and "README.md could not be regenerated" in bad.stderr
    assert not subprocess.run(["git", "-C", str(tmp_path), "status", "--porcelain", "--", "README.md", "COUNT.md"],
                              capture_output=True, text=True).stdout


@pytest.mark.parametrize("raw_attempt", [None, ""])
def test_missing_or_empty_attempt_on_pending_rejection_retains_journal_on_restart(live, raw_attempt):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "mr" + ("0" if raw_attempt is None else "1"))
    base = git(live["primary"], "rev-parse", "main").stdout.strip()
    attempt = "att-missing-reject"
    integrate.ensure_worktree(live["primary"], live["wt"], base)
    integrate.bus(live["primary"], "integrate-begin", hid, "--tree", str(live["wt"]), "--attempt", attempt,
                  "--base", base)
    live["state_i"].mkdir(parents=True, exist_ok=True)
    (live["state_i"] / "batch.json").write_text(json.dumps({
        "phase": "building", "attempt": attempt, "base": base,
        "members": [{"id": hid, "head_sha": handoffs(live)[hid]["head_sha"]}], "pending": {},
    }))
    hpath = live["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(hpath.read_text())
    ho = data["handoffs"][hid]
    ho["state"] = "rejected"
    ho["notified_at"] = None
    if raw_attempt is None:
        ho.pop("attempt", None)
    else:
        ho["attempt"] = ""
    hpath.write_text(json.dumps(data))
    with pytest.raises(integrate.Refused, match="neither an outcome"):
        make(live).reconcile()
    assert (live["state_i"] / "batch.json").exists()


def test_pre_upgrade_takeover_in_archive_settles_journal_and_unblocks_build(live):
    first = worker(live, "lane-1", "int k(void) { return 7; }\n", "pu1")
    second = worker(live, "lane-2", "int u(void) { return 2; }\n", "pu2")
    base = git(live["primary"], "rev-parse", "main").stdout.strip()
    attempt = "att-pre-upgrade"
    integrate.ensure_worktree(live["primary"], live["wt"], base)
    integrate.bus(live["primary"], "integrate-begin", first, "--tree", str(live["wt"]), "--attempt", attempt,
                  "--base", base)
    live["state_i"].mkdir(parents=True, exist_ok=True)
    (live["state_i"] / "batch.json").write_text(json.dumps({
        "phase": "building", "attempt": attempt, "base": base,
        "members": [{"id": first, "head_sha": handoffs(live)[first]["head_sha"]}], "pending": {},
    }))
    # Simulate what the previous bus wrote on a legal takeover: our attempt archived, current attempt cleared,
    # state integrating under the runner.
    hpath = live["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(hpath.read_text())
    ho = data["handoffs"][first]
    ho["attempts"] = [{
        "attempt": attempt, "tree": str(live["wt"]), "base": base, "integrated_shas": [],
        "archived_at": 1796480000.5, "reason": "requeued",
    }]
    ho["attempt"] = None
    ho["attempt_tree"] = ""
    ho["state"] = "integrating"
    hpath.write_text(json.dumps(data))
    make(live).reconcile()
    assert not (live["state_i"] / "batch.json").exists()
    out = make(live).build([h for h in ready(live) if h["id"] == second])
    assert out["members"] == [second]


def test_overflowing_notified_at_json_literal_retains_journal_on_restart(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "ov1")
    base = git(live["primary"], "rev-parse", "main").stdout.strip()
    attempt = "att-overflow"
    integrate.ensure_worktree(live["primary"], live["wt"], base)
    integrate.bus(live["primary"], "integrate-begin", hid, "--tree", str(live["wt"]), "--attempt", attempt,
                  "--base", base)
    live["state_i"].mkdir(parents=True, exist_ok=True)
    (live["state_i"] / "batch.json").write_text(json.dumps({
        "phase": "building", "attempt": attempt, "base": base,
        "members": [{"id": hid, "head_sha": handoffs(live)[hid]["head_sha"]}], "pending": {},
    }))
    hpath = live["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(hpath.read_text())
    ho = data["handoffs"][hid]
    ho["state"] = "rejected"
    ho["notified_at"] = "__OVERFLOW__"
    # Write a real overflowing JSON numeric literal (1e309 -> float('inf') in Python json.loads).
    hpath.write_text(json.dumps(data).replace('"__OVERFLOW__"', "1e309"))
    with pytest.raises(integrate.Refused, match="neither an outcome"):
        make(live).reconcile()
    assert (live["state_i"] / "batch.json").exists()


def test_ambiguous_record_preserves_pending_rejection_until_repaired(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "pr1")
    base = git(live["primary"], "rev-parse", "main").stdout.strip()
    attempt = "att-pending-reject"
    integrate.ensure_worktree(live["primary"], live["wt"], base)
    integrate.bus(live["primary"], "integrate-begin", hid, "--tree", str(live["wt"]), "--attempt", attempt,
                  "--base", base)
    head_sha = handoffs(live)[hid]["head_sha"]
    reject_args = ["integrate-reject", hid, "--stage", "stamp", "--reason", "stamp failed",
                   "--tree", str(live["wt"]), "--attempt", attempt]
    live["state_i"].mkdir(parents=True, exist_ok=True)
    jpath = live["state_i"] / "batch.json"
    jpath.write_text(json.dumps({
        "phase": "building", "attempt": attempt, "base": base,
        "members": [{"id": hid, "head_sha": head_sha,
                     "dispose": {"args": reject_args, "head_sha": head_sha}}],
    }))
    hpath = live["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(hpath.read_text())
    data["handoffs"][hid]["attempt"] = ""
    hpath.write_text(json.dumps(data))
    with pytest.raises(integrate.Refused, match="neither an outcome"):
        make(live).reconcile()
    assert jpath.exists()
    # Pending rejection must still be recorded in batch.json after the refused recovery.
    assert json.loads(jpath.read_text())["members"][0].get("dispose") == {"args": reject_args, "head_sha": head_sha}
    # Repair the attempt ID and run a second recovery: original rejection must be delivered once.
    data["handoffs"][hid]["attempt"] = attempt
    hpath.write_text(json.dumps(data))
    make(live).reconcile()
    assert not jpath.exists()
    ho = handoffs(live)[hid]
    assert ho["state"] == "rejected" and ho["reject_stage"] == "stamp" and ho["notified_at"] is not None
    assert _inbox_fixes(live, "lane-1", hid) == 1


@pytest.mark.skipif(not integrate.shutil.which("bwrap"), reason="needs bwrap")
def test_sandboxed_stamp_binds_receipts_read_only_against_plan_sync_tampering(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "sb1")
    # plan_sync tries to overwrite or unlink the candidate's receipt manifest before pre-commit reads it.
    tamper = textwrap.dedent("""\
        import pathlib, sys
        p = pathlib.Path(".claude/overnight/reviews/manifest.jsonl")
        for op in (lambda: p.write_text('{"tampered": true}\\n'), lambda: p.unlink()):
            try:
                op()
                sys.exit(9)
            except OSError:
                pass
    """)
    hooks = live["tmp"] / "ro-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", hooks / "post-commit")
    # Verify inside the sandbox that pre-commit sees the exact untampered host receipts and cannot modify them.
    verify_ro = textwrap.dedent(f"""\
        import json, pathlib, sys
        p = pathlib.Path(".claude/overnight/reviews/manifest.jsonl")
        rows = [json.loads(line) for line in p.read_text().splitlines() if line.strip()]
        kinds = {{r.get("kind") for r in rows if r.get("imported_from") == {hid!r}}}
        if not ({{"plan", "round", "performance", "completion"}} <= kinds):
            sys.exit(7)
        if any(r.get("tampered") for r in rows):
            sys.exit(8)
        try:
            p.write_text("bad\\n")
            sys.exit(9)
        except OSError:
            pass
    """)
    (hooks / "verify_ro.py").write_text(verify_ro)
    (hooks / "pre-commit").write_text(f"#!/bin/sh\nexec {sys.executable} {hooks / 'verify_ro.py'}\n")
    (hooks / "pre-commit").chmod(0o755)
    lv = make(live)
    lv.sandbox = "auto"
    lv.commit_hooks = hooks
    lv.plan_sync = [sys.executable, "-c", tamper]
    out = lv.build(ready(live))
    assert out["members"] == [hid], handoffs(live)[hid].get("reject_reason")


def test_imported_rows_avoids_full_manifest_reparse_and_tracks_newest_publication(live, monkeypatch):
    lv = make(live)
    manifest = live["primary"] / integrate.REVIEWS / "manifest.jsonl"
    manifest.parent.mkdir(parents=True, exist_ok=True)
    # Write >128 KiB of older unrelated rows plus an earlier publication for the same handoff/job.
    filler = json.dumps({"jobId": "old-job", "imported_from": "other", "pad": "x" * 200}) + "\n"
    old_row = json.dumps({"jobId": "j1", "imported_from": "h1", "kind": "plan", "logFile": "/old/j1.out"}) + "\n"
    prefix = (filler * 600) + old_row + (filler * 600)
    new_j1 = {"jobId": "j1", "imported_from": "h1", "kind": "plan", "logFile": "/new/j1.out"}
    new_j2 = {"jobId": "j2", "imported_from": "h1", "kind": "round", "logFile": "/new/j2.out"}
    tail = json.dumps(new_j1) + "\n" + json.dumps(new_j2) + "\n"
    manifest.write_bytes((prefix + tail).encode("utf-8"))
    pre_size = len(prefix.encode("utf-8"))

    # 1. Direct imp_rows path never opens manifest.jsonl.
    real_open = open
    opened = []

    def track_open(path, *a, **kw):
        opened.append(Path(path))
        return real_open(path, *a, **kw)

    monkeypatch.setattr("builtins.open", track_open)
    got_direct = lv._imported_rows("h1", ["j1", "j2"], imp_rows=[new_j1, new_j2])
    assert got_direct == [new_j1, new_j2]
    assert manifest not in opened

    # 2. Imported tail path reads only bytes after pre_size.
    monkeypatch.undo()
    parsed_lines = []
    real_loads = integrate.json.loads

    def count_loads(s, *a, **kw):
        parsed_lines.append(s)
        return real_loads(s, *a, **kw)

    monkeypatch.setattr(integrate.json, "loads", count_loads)
    got_tail = lv._imported_rows("h1", ["j1", "j2"], status="imported", offset=pre_size)
    assert got_tail == [new_j1, new_j2]
    assert len(parsed_lines) == 2

    # 3. Unchanged backward-chunk path returns the newest publication (/new/j1.out, never /old/j1.out)
    #    in manifest order without reparsing the whole prefix.
    parsed_lines.clear()
    got_back = lv._imported_rows("h1", ["j1", "j2"], status="unchanged", offset=pre_size)
    assert got_back == [new_j1, new_j2]
    assert len(parsed_lines) < 500


def test_stamp_text_scans_todo_once(monkeypatch):
    slicer, tg = integrate._todo_readers()
    tf = slicer._fence()
    scan_calls = []
    real_cs_scan = tg._cs.fence_scan

    def counting_cs_scan(lines):
        scan_calls.append(len(lines))
        return real_cs_scan(lines)

    monkeypatch.setattr(tg._cs, "fence_scan", counting_cs_scan)
    monkeypatch.setattr(tf, "fence_scan", counting_cs_scan)
    out = integrate.stamp_text(_todo("Sched", "src/kernel/k.c"), "1", "2026-12-05 | ok", "2026-12-05 | clean")
    assert len(scan_calls) == 1
    assert "[x]" in out and "> **Verified:** 2026-12-05 | ok" in out and "> **Quality reviewed:** 2026-12-05 | clean" in out


def test_strict_count_hook_refuses_badge_rewrite_failure(tmp_path):
    hook = Path(__file__).resolve().parents[3] / ".githooks" / "post-commit"
    ident = ["-c", "user.email=t@example.com", "-c", "user.name=T", "-c", "core.hooksPath=/dev/null"]
    subprocess.run(["git", "init", "-q", str(tmp_path)], check=True)
    (tmp_path / "a.c").write_text("int main(void) { return 0; }\n")
    (tmp_path / "README.md").write_text("<!-- COUNT-BADGE:START -->\nold\n<!-- COUNT-BADGE:END -->\n")
    # Provide a minimal scripts/site/build.py that succeeds, so failure happens specifically in the badge sed -i.
    (tmp_path / "scripts" / "site").mkdir(parents=True)
    render = tmp_path / "scripts" / "site" / "build.py"
    render.write_text("#!/usr/bin/env python3\nprint('<!-- COUNT-BADGE:START -->\\nstale\\n<!-- COUNT-BADGE:END -->')\n")
    render.chmod(0o755)
    subprocess.run(["git", "-C", str(tmp_path), "add", "a.c", "README.md", "scripts/site/build.py"], check=True)
    subprocess.run(["git", "-C", str(tmp_path), *ident, "commit", "-q", "-m", "init"], check=True)
    # Put a sed shim first in PATH that fails only on in-place (-i) badge rewrite.
    shim_dir = tmp_path / "shim"
    shim_dir.mkdir()
    real_sed = integrate.shutil.which("sed")
    shim = shim_dir / "sed"
    shim.write_text(f"#!/bin/sh\nfor a in \"$@\"; do [ \"$a\" = \"-i\" ] && exit 1; done\nexec {real_sed} \"$@\"\n")
    shim.chmod(0o755)
    env = {k: v for k, v in os.environ.items() if k not in ("GIT_INDEX_FILE", "SKIP_COUNT")}
    readme_out = tmp_path / "r.out"
    env.update(PATH=f"{shim_dir}:{env.get('PATH', '')}", COUNT_STRICT="1",
               COUNT_OUT=str(tmp_path / "c.out"), README_OUT=str(readme_out))
    res = subprocess.run(["bash", str(hook)], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=120)
    assert res.returncode == 3
    assert "badge could not be rewritten" in res.stderr
    assert not readme_out.exists()


def test_host_receipt_judgment_survives_ancestor_rename_and_skipped_gate(live, monkeypatch):
    first = worker(live, "lane-1", "int k(void) { return 7; }\n", "hj1")
    second = worker(live, "lane-2", "int u(void) { return 2; }\n", "hj2")
    hooks = live["tmp"] / "skip-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "post-commit", hooks / "post-commit")
    # Candidate pre-commit leaves candidate-side module name collisions (pathlib.py, scripts/review_pin.py),
    # attempts to move .claude/overnight, records a marker in check-output, and skips the gate (exits 0).
    marker = live["state_i"] / "check-output" / "hook-ran"
    (hooks / "pre-commit").write_text(
        "#!/bin/sh\nset -e\n"
        "printf 'raise RuntimeError(\"candidate pathlib\")\\n' > pathlib.py\n"
        "mkdir -p scripts && printf 'raise RuntimeError(\"candidate review_pin\")\\n' > scripts/review_pin.py\n"
        "mv .claude/overnight .claude/overnight-moved 2>/dev/null || true\n"
        f"mkdir -p {str(marker.parent)!r} && echo ran > {str(marker)!r}\n"
        "exit 0\n"
    )
    (hooks / "pre-commit").chmod(0o755)
    lv = make(live)
    lv.commit_hooks = hooks
    if integrate.shutil.which("bwrap"):
        lv.sandbox = "auto"

    # 1. Incomplete receipts: even when candidate pre-commit exits 0, host judgment refuses naming completion.
    real_rows = lv._imported_rows

    def drop_completion(h_id, jobs, **kw):
        rows = real_rows(h_id, jobs, **kw)
        return [r for r in rows if r.get("kind") != "completion"]

    monkeypatch.setattr(lv, "_imported_rows", drop_completion)
    out = lv.build([h for h in ready(live) if h["id"] == first])
    assert out["members"] == []
    assert marker.read_text().strip() == "ran"
    h = handoffs(live)[first]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp"
    art = Path(h["artifact_path"]).read_text()
    assert "host receipt judgment refused" in art and "completion" in art

    # 2. Complete receipts with the same hook + candidate module collisions: host judge uses trusted modules and passes.
    # Also verify that if _review_pin_path were NOT neutralized, the judge's own sys.path guard detects the leak.
    monkeypatch.setattr(lv, "_imported_rows", real_rows)
    marker.unlink(missing_ok=True)
    out2 = lv.build([h for h in ready(live) if h["id"] == second])
    assert out2["members"] == [second], handoffs(live)[second].get("reject_reason")
    assert marker.read_text().strip() == "ran"


@pytest.mark.parametrize("pattern", ["info/grafts", "merge-base"])
def test_host_receipt_judge_git_timeout_requeues_without_fix_request(live, monkeypatch, pattern):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "jt" + ("g" if "grafts" in pattern else "a"))
    shim_dir = live["tmp"] / ("git-timeout-shim-" + ("g" if "grafts" in pattern else "a"))
    shim_dir.mkdir()
    real_git = integrate.shutil.which("git")
    shim = shim_dir / "git"
    # Sleep past section_commit_gate's timeout (2s graft / 3s merge-base) on the chosen git read.
    shim.write_text(f"#!/bin/sh\ncase \"$*\" in *{pattern}*) sleep 5; exit 1;; esac\nexec {real_git} \"$@\"\n")
    shim.chmod(0o755)
    real_run = integrate.run_capped

    def slow_git_judge(argv, cwd, timeout, **kw):
        if "-I" in argv and any("section_commit_gate" in str(a) for a in argv):
            old_path = os.environ.get("PATH", "")
            os.environ["PATH"] = f"{shim_dir}:{old_path}"
            try:
                return real_run(argv, cwd, timeout, **kw)
            finally:
                os.environ["PATH"] = old_path
        return real_run(argv, cwd, timeout, **kw)

    monkeypatch.setattr(integrate, "run_capped", slow_git_judge)
    out = make(live).build(ready(live))
    assert out["members"] == []
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and _inbox_fixes(live, "lane-1", hid) == 0


@pytest.mark.parametrize("rc,expected_state", [(126, "ready"), (127, "ready"), (128, "ready"), (1, "rejected")])
def test_host_receipt_judge_git_launch_failure_requeues_but_rc1_rejects(live, monkeypatch, rc, expected_state):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", f"jl{rc}")
    shim_dir = live["tmp"] / f"git-launch-shim-{rc}"
    shim_dir.mkdir()
    real_git = integrate.shutil.which("git")
    shim = shim_dir / "git"
    shim.write_text(f"#!/bin/sh\ncase \"$*\" in *merge-base*) exit {rc};; esac\nexec {real_git} \"$@\"\n")
    shim.chmod(0o755)
    real_run = integrate.run_capped

    def launch_fail_judge(argv, cwd, timeout, **kw):
        if "-I" in argv and any("section_commit_gate" in str(a) for a in argv):
            old_path = os.environ.get("PATH", "")
            os.environ["PATH"] = f"{shim_dir}:{old_path}"
            try:
                return real_run(argv, cwd, timeout, **kw)
            finally:
                os.environ["PATH"] = old_path
        return real_run(argv, cwd, timeout, **kw)

    monkeypatch.setattr(integrate, "run_capped", launch_fail_judge)
    out = make(live).build(ready(live))
    assert out["members"] == []
    h = handoffs(live)[hid]
    assert h["state"] == expected_state, (h, out["outcomes"])
    assert _inbox_fixes(live, "lane-1", hid) == (0 if expected_state == "ready" else 1)


def test_host_receipt_judge_slow_final_index_read_preserves_verdict(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "si1")
    shim_dir = live["tmp"] / "git-slow-index-shim"
    shim_dir.mkdir()
    real_git = integrate.shutil.which("git")
    shim = shim_dir / "git"
    # Comparisons finish within the 3s/6s comparison budget (2.2s), then the final staged-file listing finishes
    # within its 5s timeout (4.0s) but after the 6s comparison deadline (6.2s total).
    shim.write_text(
        f"#!/bin/sh\n"
        f"case \"$*\" in *merge-base*) sleep 2.2;; *diff*--cached*) sleep 4.0;; esac\n"
        f"exec {real_git} \"$@\"\n"
    )
    shim.chmod(0o755)
    real_run = integrate.run_capped

    def slow_index_judge(argv, cwd, timeout, **kw):
        if "-I" in argv and any("section_commit_gate" in str(a) for a in argv):
            old_path = os.environ.get("PATH", "")
            os.environ["PATH"] = f"{shim_dir}:{old_path}"
            try:
                return real_run(argv, cwd, timeout, **kw)
            finally:
                os.environ["PATH"] = old_path
        return real_run(argv, cwd, timeout, **kw)

    monkeypatch.setattr(integrate, "run_capped", slow_index_judge)
    out = make(live).build(ready(live))
    assert out["members"] == [hid], (handoffs(live)[hid].get("reject_reason"), out["outcomes"])


def test_host_receipt_judge_diff_tree_failure_requeues_while_mismatch_rejects(live, monkeypatch):
    # Advance main with an unrelated commit so the worker's cherry-pick is relocated (moved_from/moved_to).
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "dt1")
    _main_commit(live["primary"], "docs/other.md", "# Unrelated main advance\n")
    git(live["primary"], "push", "-q", "origin", "main")
    shim_dir = live["tmp"] / "git-difftree-shim"
    shim_dir.mkdir()
    real_git = integrate.shutil.which("git")
    shim = shim_dir / "git"
    shim.write_text(f"#!/bin/sh\ncase \"$*\" in *diff-tree*) exit 128;; esac\nexec {real_git} \"$@\"\n")
    shim.chmod(0o755)
    real_run = integrate.run_capped

    def fail_diff_tree(argv, cwd, timeout, **kw):
        if "-I" in argv and any("section_commit_gate" in str(a) for a in argv):
            old_path = os.environ.get("PATH", "")
            os.environ["PATH"] = f"{shim_dir}:{old_path}"
            try:
                return real_run(argv, cwd, timeout, **kw)
            finally:
                os.environ["PATH"] = old_path
        return real_run(argv, cwd, timeout, **kw)

    monkeypatch.setattr(integrate, "run_capped", fail_diff_tree)
    out = make(live).build(ready(live))
    assert out["members"] == []
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and _inbox_fixes(live, "lane-1", hid) == 0

    # With real git and a genuinely differing transition (moved_from == moved_to), the judge still rejects.
    monkeypatch.setattr(integrate, "run_capped", real_run)
    lv = make(live)
    real_rows = lv._imported_rows

    def mismatch_rows(h_id, jobs, **kw):
        rows = [dict(r) for r in real_rows(h_id, jobs, **kw)]
        for r in rows:
            if r.get("moved_to"):
                r["moved_from"] = r["moved_to"]
        return rows

    monkeypatch.setattr(lv, "_imported_rows", mismatch_rows)
    out2 = lv.build(ready(live))
    assert out2["members"] == []
    h2 = handoffs(live)[hid]
    assert h2["state"] == "rejected" and h2["reject_stage"] == "stamp" and _inbox_fixes(live, "lane-1", hid) == 1


def test_host_receipt_judge_deadline_skip_and_equal_sha_after_expiry():
    # Extract the judge wrapper code directly and exercise its exact _tracked_is_anc / _tracked_commit_diff logic
    # deterministically against a controlled clock: equal SHAs after expiry stay valid, uncached skip records exhaustion.
    src = next(c for c in integrate.Live._judge_receipts.__code__.co_consts
               if isinstance(c, str) and "section_commit_gate" in c)
    # Build the wrapper setup without executing the final os.chdir/main block.
    setup = src.split("os.chdir(wt)\n")[0]
    probe = setup + textwrap.dedent("""\
        gate._commit_diff_deadline[:] = [100.0]
        gate._clock = lambda: 101.0
        assert gate._git_is_ancestor(Path("."), "abc", "abc") is True
        assert _indeterminate == []
        assert gate._git_is_ancestor(Path("."), "aaa", "bbb") is False
        assert "commit-diff budget exhausted" in _indeterminate
        _indeterminate.clear()
        assert gate._commit_diff(Path("."), "--name-only", "aaa", "bbb") is None
        assert "commit-diff budget exhausted" in _indeterminate
        print("OK")
    """)
    r = subprocess.run([sys.executable, "-I", "-c", probe, str(REPO / ".claude" / "hooks"),
                        str(REPO / "scripts"), str(REPO), "/dev/null", "todo/x.md", "1", "HEAD"],
                       capture_output=True, text=True, check=False)
    assert r.returncode == 0 and r.stdout.strip() == "OK", r.stdout + r.stderr


@pytest.mark.skipif(not integrate.shutil.which("bwrap"), reason="needs bwrap")
def test_host_receipt_judge_kills_git_child_when_candidate_deadline_expires(live, monkeypatch):
    import fcntl
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "kc1")
    lockfile = live["tmp"] / "git-child.lock"
    started = live["tmp"] / "git-child.started"
    shim_dir = live["tmp"] / "git-kill-shim"
    shim_dir.mkdir()
    real_git = integrate.shutil.which("git")
    shim = shim_dir / "git"
    # Hold an exclusive flock in the stalled Git child; if the child outlives the judge, the lock stays held.
    hold = (f"import fcntl, pathlib, time; f = open({str(lockfile)!r}, 'w'); "
            f"fcntl.flock(f, fcntl.LOCK_EX); pathlib.Path({str(started)!r}).write_text('1'); time.sleep(30)")
    shim.write_text(f"#!/bin/sh\ncase \"$*\" in *info/grafts*) exec {sys.executable} -c {hold!r};; esac\n"
                    f"exec {real_git} \"$@\"\n")
    shim.chmod(0o755)
    real_run = integrate.run_capped

    def short_budget_judge(argv, cwd, timeout, **kw):
        if "-I" in argv and any("section_commit_gate" in str(a) for a in argv):
            old_path = os.environ.get("PATH", "")
            os.environ["PATH"] = f"{shim_dir}:{old_path}"
            try:
                # Candidate deadline (1.2s) is shorter than the gate's 2s inner graft timeout.
                return real_run(argv, cwd, 1.2, **kw)
            finally:
                os.environ["PATH"] = old_path
        return real_run(argv, cwd, timeout, **kw)

    monkeypatch.setattr(integrate, "run_capped", short_budget_judge)
    out = make(live).build(ready(live))
    assert out["members"] == []
    assert started.exists()
    integrate.time.sleep(0.2)
    with open(lockfile, "a+") as fh:
        fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
    assert handoffs(live)[hid]["state"] == "ready"


def test_fifo_policy_file_in_candidate_is_refused_promptly_without_blocking_batch(live):
    bad = worker(live, "lane-1", "int k(void) { return 7; } /* FIFO */\n", "fp1")
    good = worker(live, "lane-2", "int u(void) { return 2; }\n", "fp2")
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c", textwrap.dedent("""\
        import os, pathlib
        if pathlib.Path("src/kernel/k.c").exists() and "FIFO" in pathlib.Path("src/kernel/k.c").read_text():
            p = pathlib.Path(".claude/state/review-owed.json")
            p.parent.mkdir(parents=True, exist_ok=True)
            if p.exists():
                p.unlink()
            os.mkfifo(p)
    """)]
    t0 = integrate.time.monotonic()
    out = lv.build(ready(live))
    assert integrate.time.monotonic() - t0 < 20
    assert out["members"] == [good], (handoffs(live)[good], out["outcomes"])
    h = handoffs(live)[bad]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp"
    assert "not a regular file" in Path(h["artifact_path"]).read_text()


def test_oversized_tracked_reviewers_toml_is_refused_before_git_add_u(live, monkeypatch):
    bad = worker(live, "lane-1", "int k(void) { return 7; } /* BIGPIN */\n", "bp1")
    good = worker(live, "lane-2", "int u(void) { return 2; }\n", "bp2")
    add_u_calls = []
    real_git = integrate.git

    def track_git(wt, *args, **kw):
        if args == ("add", "-u"):
            add_u_calls.append(wt)
        return real_git(wt, *args, **kw)

    monkeypatch.setattr(integrate, "git", track_git)
    lv = make(live)
    lv.plan_sync = [sys.executable, "-c", textwrap.dedent("""\
        import pathlib
        if pathlib.Path("src/kernel/k.c").exists() and "BIGPIN" in pathlib.Path("src/kernel/k.c").read_text():
            pathlib.Path(".conclave/reviewers.toml").write_bytes(b"#" * ((1 << 20) + 16))
    """)]
    out = lv.build(ready(live))
    assert out["members"] == [good]
    # Only the clean member ran `git add -u`; the oversized policy file was refused before staging.
    assert len(add_u_calls) == 1
    h = handoffs(live)[bad]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp"
    assert "larger than" in Path(h["artifact_path"]).read_text()


def test_imported_rows_respects_candidate_clock_between_chunks(live, monkeypatch):
    lv = make(live)
    manifest = live["primary"] / integrate.REVIEWS / "manifest.jsonl"
    manifest.parent.mkdir(parents=True, exist_ok=True)
    j1 = {"jobId": "j1", "imported_from": "h1", "kind": "plan"}
    filler = json.dumps({"jobId": "other", "imported_from": "x", "pad": "a" * 200}) + "\n"
    manifest.write_bytes((json.dumps(j1) + "\n" + filler * 20).encode("utf-8"))
    monkeypatch.setattr(lv, "MANIFEST_TAIL_CHUNK", 128)
    with integrate.candidate_clock(integrate.time.monotonic() - 1.0):
        with pytest.raises(subprocess.TimeoutExpired):
            lv._imported_rows("h1", ["j1"], status="unchanged")



def test_host_receipt_judge_crash_requeues_without_fix_request(live, monkeypatch):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "jc1")
    real_run = integrate.run_capped

    def crash_judge(argv, cwd, timeout, **kw):
        if "-I" in argv and any("section_commit_gate" in str(a) for a in argv):
            return integrate.subprocess.CompletedProcess(argv, -9, "", "killed")
        return real_run(argv, cwd, timeout, **kw)

    monkeypatch.setattr(integrate, "run_capped", crash_judge)
    out = make(live).build(ready(live))
    assert out["members"] == []
    h = handoffs(live)[hid]
    assert h["state"] == "ready" and _inbox_fixes(live, "lane-1", hid) == 0


def test_imported_rows_skips_unhashable_job_ids_and_crosses_chunk_boundaries(live, monkeypatch):
    lv = make(live)
    manifest = live["primary"] / integrate.REVIEWS / "manifest.jsonl"
    manifest.parent.mkdir(parents=True, exist_ok=True)
    j1 = {"jobId": "j1", "imported_from": "h1", "kind": "plan", "logFile": "/new/j1.out"}
    long_mid = {"jobId": "mid-long", "imported_from": "h1", "kind": "round", "pad": "z" * 400}
    bad_list = {"jobId": ["not-hashable"], "imported_from": "h1", "kind": "round"}
    bad_dict = {"jobId": {"bad": 1}, "imported_from": "h1", "kind": "round"}
    j2 = {"jobId": "j2", "imported_from": "h1", "kind": "completion", "logFile": "/new/j2.out"}
    content = "".join(json.dumps(r) + "\n" for r in (j1, long_mid, bad_list, bad_dict, j2))
    manifest.write_bytes(content.encode("utf-8"))

    # Direct imp_rows path skips unhashable jobId without TypeError.
    assert lv._imported_rows("h1", ["j1", "j2"], imp_rows=[j1, bad_list, bad_dict, j2]) == [j1, j2]
    # Forward tail path skips unhashable jobId without TypeError.
    assert lv._imported_rows("h1", ["j1", "j2"], status="imported", offset=0) == [j1, j2]
    # Backward scan with small chunk size crosses boundaries and reconstructs the 400-byte multi-chunk line.
    monkeypatch.setattr(lv, "MANIFEST_TAIL_CHUNK", 128)
    assert lv._imported_rows("h1", ["j1", "mid-long", "j2"], status="unchanged") == [j1, long_mid, j2]
    with pytest.raises(OSError, match="missing-job"):
        lv._imported_rows("h1", ["j1", "missing-job"], status="unchanged")


def test_stale_reply_from_damaged_attempt_tree_preserves_pending_rejection(live):
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "st1")
    base = git(live["primary"], "rev-parse", "main").stdout.strip()
    attempt = "att-tree-mismatch"
    integrate.ensure_worktree(live["primary"], live["wt"], base)
    integrate.bus(live["primary"], "integrate-begin", hid, "--tree", str(live["wt"]), "--attempt", attempt,
                  "--base", base)
    head_sha = handoffs(live)[hid]["head_sha"]
    reject_args = ["integrate-reject", hid, "--stage", "stamp", "--reason", "stamp failed",
                   "--tree", str(live["wt"]), "--attempt", attempt]
    live["state_i"].mkdir(parents=True, exist_ok=True)
    jpath = live["state_i"] / "batch.json"
    jpath.write_text(json.dumps({
        "phase": "building", "attempt": attempt, "base": base,
        "members": [{"id": hid, "head_sha": head_sha,
                     "dispose": {"args": reject_args, "head_sha": head_sha}}],
    }))
    # Corrupt attempt_tree while keeping the same attempt ID: integrate-reject returns BUS_STALE (67).
    hpath = live["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(hpath.read_text())
    orig_tree = data["handoffs"][hid]["attempt_tree"]
    data["handoffs"][hid]["attempt_tree"] = str(live["tmp"] / "wrong-tree")
    hpath.write_text(json.dumps(data))
    with pytest.raises(integrate.Refused):
        make(live).reconcile()
    assert jpath.exists()
    assert json.loads(jpath.read_text())["members"][0].get("dispose") == {"args": reject_args, "head_sha": head_sha}
    assert _inbox_fixes(live, "lane-1", hid) == 0
    # Repair attempt_tree and reconcile again: rejection is delivered exactly once.
    data["handoffs"][hid]["attempt_tree"] = orig_tree
    hpath.write_text(json.dumps(data))
    make(live).reconcile()
    assert not jpath.exists()
    ho = handoffs(live)[hid]
    assert ho["state"] == "rejected" and ho["notified_at"] is not None
    assert _inbox_fixes(live, "lane-1", hid) == 1


def test_strict_count_hook_refuses_badge_probe_error(tmp_path):
    hook = Path(__file__).resolve().parents[3] / ".githooks" / "post-commit"
    ident = ["-c", "user.email=t@example.com", "-c", "user.name=T", "-c", "core.hooksPath=/dev/null"]
    subprocess.run(["git", "init", "-q", str(tmp_path)], check=True)
    (tmp_path / "a.c").write_text("int main(void) { return 0; }\n")
    (tmp_path / "README.md").write_text("<!-- COUNT-BADGE:START -->\nold\n<!-- COUNT-BADGE:END -->\n")
    (tmp_path / "scripts" / "site").mkdir(parents=True)
    render = tmp_path / "scripts" / "site" / "build.py"
    render.write_text("#!/usr/bin/env python3\nprint('<!-- COUNT-BADGE:START -->\\nstale\\n<!-- COUNT-BADGE:END -->')\n")
    render.chmod(0o755)
    subprocess.run(["git", "-C", str(tmp_path), "add", "a.c", "README.md", "scripts/site/build.py"], check=True)
    subprocess.run(["git", "-C", str(tmp_path), *ident, "commit", "-q", "-m", "init"], check=True)
    # Put an awk shim first in PATH that fails specifically on the COUNT-BADGE probe.
    shim_dir = tmp_path / "shim"
    shim_dir.mkdir()
    real_awk = integrate.shutil.which("awk")
    shim = shim_dir / "awk"
    shim.write_text(f"#!/bin/sh\ncase \"$*\" in *COUNT-BADGE:START*) exit 2;; esac\nexec {real_awk} \"$@\"\n")
    shim.chmod(0o755)
    env = {k: v for k, v in os.environ.items() if k not in ("GIT_INDEX_FILE", "SKIP_COUNT")}
    readme_out = tmp_path / "r.out"
    env.update(PATH=f"{shim_dir}:{env.get('PATH', '')}", COUNT_STRICT="1",
               COUNT_OUT=str(tmp_path / "c.out"), README_OUT=str(readme_out))
    res = subprocess.run(["bash", str(hook)], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=120)
    assert res.returncode == 3
    assert not readme_out.exists()


def test_missing_count_hook_refuses_readme_only_candidate(live):
    # Remove COUNT.md from main and track only README.md so only README.md is in COUNTED.
    git(live["primary"], "rm", "-q", "--ignore-unmatch", "COUNT.md")
    (live["primary"] / "README.md").write_text("<!-- COUNT-BADGE:START -->\nold\n<!-- COUNT-BADGE:END -->\n")
    git(live["primary"], "add", "README.md")
    git(live["primary"], "-c", "core.hooksPath=/dev/null", "commit", "-qm", "readme only")
    git(live["primary"], "push", "-q", "origin", "main")
    git(live["lane-1"], "-c", "core.hooksPath=/dev/null", "reset", "-q", "--hard", "main")
    hid = worker(live, "lane-1", "int k(void) { return 7; }\n", "ro1")
    hooks = live["tmp"] / "no-post-hooks"
    hooks.mkdir()
    integrate.shutil.copy2(live["stamp_hooks"] / "pre-commit", hooks / "pre-commit")
    lv = make(live)
    lv.commit_hooks = hooks
    out = lv.build(ready(live))
    assert out["members"] == []
    h = handoffs(live)[hid]
    assert h["state"] == "rejected" and h["reject_stage"] == "stamp"
    assert "README.md" in (Path(h["artifact_path"]).read_text() if h.get("artifact_path") else "")


def test_github_ci_status_invokes_real_runs_with_limit_cap(tmp_path, monkeypatch):
    """P1 regression: GitHubCI.status passes a limit-accepting cap callback to ci-wait._runs."""
    ci = integrate.GitHubCI(tmp_path)
    seen_timeouts = []
    def fake_run(cmd, cwd, timeout=60):
        seen_timeouts.append(timeout)
        return subprocess.CompletedProcess(cmd, 0, stdout=json.dumps([{"databaseId": 7, "status": "completed", "conclusion": "success", "createdAt": "2026-12-13T00:00:00Z"}]), stderr="")
    monkeypatch.setattr(ci.mod, "_run", fake_run)
    state, detail, runs = ci.status("a" * 40, since=integrate.time.time() - 10)
    assert state == "green" and seen_timeouts and all(t == ci.mod.GH_TIMEOUT_S for t in seen_timeouts), (state, detail, seen_timeouts)


def test_lock_bound_kills_grandchild_when_direct_child_exits_early(tmp_path):
    """P2 regression: a lock-holding grandchild is killed immediately when the direct child exits early."""
    import fcntl
    lock_file = tmp_path / "push.lock"
    fh = open(lock_file, "a+")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        os.set_inheritable(fh.fileno(), True)
        # Direct child spawns a grandchild that inherits the lock fd and sleeps 60s, then direct child exits immediately.
        cmd = [sys.executable, "-c", "import subprocess, sys; subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], close_fds=False)"]
        bound = integrate.lock_bound(cmd, 30.0)
        r = subprocess.run(bound, pass_fds=(fh.fileno(),), timeout=10)
        assert r.returncode == 0
    finally:
        fh.close()
    # If the grandchild survived, it would still hold LOCK_EX and this non-blocking flock would fail.
    with open(lock_file, "a+") as probe:
        fcntl.flock(probe.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(probe.fileno(), fcntl.LOCK_UN)


def test_active_claims_label_integrator_attempts_distinct_from_main(tmp_path, monkeypatch):
    """P2 regression: integrator-held claims (owner=main + attempt_tree set) appear under 'integrator' so runner triage skips them."""
    xdg = tmp_path / "xdg"
    bus_d = xdg / "impossible-os" / "lanes" / "bus"
    bus_d.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    (bus_d / "handoffs.json").write_text(json.dumps({"handoffs": {
        "ho-int": {"handoff_id": "ho-int", "state": "integrating", "attempt_tree": "/tmp/wt", "lane": "lane-1"},
    }}))
    (bus_d / "claims.json").write_text(json.dumps({"claims": {
        "todo/t.md \u00a71": {"owner": "main", "state": "integrating", "handoff_id": "ho-int", "attempt_tree": "/tmp/wt", "todo_file": "todo/t.md", "section": 1, "leased_paths": ["src/a.c"]},
        "todo/t.md \u00a72": {"owner": "main", "state": "claimed", "handoff_id": None, "todo_file": "todo/t.md", "section": 2, "leased_paths": ["src/b.c"]},
    }}))
    sec_claims = integrate.lanes.active_section_claims()
    assert sec_claims[("todo/t.md", 1)] == "integrator"
    assert sec_claims[("todo/t.md", 2)] == "main"
    leases, bad = integrate.lanes.active_claim_leases()
    assert not bad and leases.get("integrator") == ["src/a.c"] and leases.get("main") == ["src/b.c"]
    # The integrator's own attempt worktree sees its lease under MAIN so its stamp commit passes check-staged.
    own_leases, own_bad = integrate.lanes.active_claim_leases(self_worktree=Path("/tmp/wt"))
    assert not own_bad and "integrator" not in own_leases and set(own_leases.get("main", [])) == {"src/a.c", "src/b.c"}


def test_lock_bound_sigterm_kills_child_group_and_frees_lock(tmp_path):
    """P1 regression: SIGKILL to lock_bound supervisor's process group kills child and grandchild atomically and frees lock."""
    import fcntl
    import signal as _sig
    lock_file = tmp_path / "push-term.lock"
    fh = open(lock_file, "a+")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        os.set_inheritable(fh.fileno(), True)
        cmd = [sys.executable, "-c", "import time; time.sleep(60)"]
        bound = integrate.lock_bound(cmd, 30.0)
        proc = subprocess.Popen(bound, pass_fds=(fh.fileno(),), start_new_session=True)
        integrate.time.sleep(0.3)
        os.killpg(proc.pid, _sig.SIGKILL)
        rc = proc.wait(timeout=5)
        assert rc == -_sig.SIGKILL
        assert integrate._group_gone(proc.pid, 2.0, proc=proc)
    finally:
        fh.close()
    with open(lock_file, "a+") as probe:
        fcntl.flock(probe.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(probe.fileno(), fcntl.LOCK_UN)


def test_focus_rows_reads_certified_focus_plan_with_intact_track_end_re():
    """P1 regression: _TRACK_END_RE keeps capture group 1 so _focus_rows reads todo/focus-plan.md without IndexError."""
    lb = integrate.lane_bus
    m = lb._TRACK_END_RE.match("<!-- track: end sha256=" + ("a" * 64) + " -->")
    assert m is not None and m.group(1) == "a" * 64
    rows = lb._focus_rows(Path(__file__).resolve().parents[3])
    assert isinstance(rows, dict) and rows


def test_normalize_track_for_proof_alphanumeric_extra_cells_and_eol():
    """P2 regression: _normalize_track_for_proof matches todo-plan ROW_RE, rejects extra cells, and preserves EOLs."""
    lb = integrate.lane_bus
    s = lb.SEC_SIGN
    dom_t = "D" + "00 " + "T" + "0A"
    dom_n = "D" + "00 " + "T" + "01"
    hdr = "| Done | Section | Task | Needs\\|Host | Items |\r\n| :-: | --- | --- | --- | --: |\r\n"
    fence = "\r\n```markdown\r\n| -------- |\r\n```\r\n"
    a = hdr + f"| [ ] | `{dom_t} {s}1` | Old Title | none | 3 |\r\n" + fence + f"<!-- track: end sha256={'a'*64} -->\r\n"
    b = hdr + f"| [x] | `{dom_t} {s}1` | New Title | {dom_n} {s}2 | 9 |  \r\n" + fence + f"<!-- track: end sha256={'b'*64} -->\r\n"
    norm_a = lb._normalize_track_for_proof(a)
    assert norm_a == lb._normalize_track_for_proof(b)
    # Escaped pipe in header and fenced separator literal must survive byte-for-byte.
    assert "Needs\\|Host" in norm_a and "| -------- |" in norm_a
    # Line-ending difference (LF vs CRLF) and missing trailing newline must NOT compare equal.
    assert norm_a != lb._normalize_track_for_proof(a.replace("\r\n", "\n"))
    assert norm_a != lb._normalize_track_for_proof(a.rstrip("\r\n"))
    # Extra authored 6th cell must NOT be swallowed as a synced row.
    extra = hdr + f"| [x] | `{dom_t} {s}1` | Title | none | 3 | authored-extra |\r\n" + fence + f"<!-- track: end sha256={'b'*64} -->\r\n"
    assert norm_a != lb._normalize_track_for_proof(extra)


def test_rollback_proof_rejects_track_mode_mismatch_and_handles_concurrent_footer(tmp_path):
    """P2 regression: track rollback proof rejects mode drift and merges concurrent sha256 footer updates cleanly."""
    lb = integrate.lane_bus
    s = lb.SEC_SIGN
    repo = tmp_path / "repo"
    repo.mkdir()
    def g(*args):
        return subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, check=True).stdout.strip()
    g("init", "-q")
    g("config", "user.email", "t@example.com")
    g("config", "user.name", "T")
    (repo / "todo").mkdir()
    track = repo / "todo" / "caf\u00e9-plan.md"

    dom_n = "D" + "00 " + "T" + "01"
    fmt_script = Path(__file__).resolve().parents[3] / "scripts" / "format-md-tables.py"
    def render(box1, needs1, box2, needs2, box4, box5, tag):
        raw = (
            "# Demo\n\n"
            "| Done | Section | Task | Needs\\|Host | Items |\n"
            "| :-: | --- | --- | --- | --: |\n"
            f"| [{box1}] | `{dom_n} {s}1` | One | {needs1} | 1 |\n"
            + f"| [{box2}] | `{dom_n} {s}2` | Two | {needs2} | 1 |\n"
            + f"| [ ] | `{dom_n} {s}3` | Three | none | 1 |\n"
            + f"\n| [{box4}] | `{dom_n} {s}4` | Standalone A | none | 1 |\n"
            + f"| [{box5}] | `{dom_n} {s}5` | Standalone B | none | 1 |\n"
            + "\n```markdown\nline\u2028```\n| Done | Section | Task | Needs | Items |\n| :--: | ------- | ---- | ----- | ----: |\n"
            + f"| [{box4}] | `{dom_n} {s}9` | Fenced A | none | 1 |\n"
            + f"| [{box5}] | `{dom_n} {s}10` | Fenced B | none | 1 |\n\n| -------- |\n```\n"
            + f"\n<!-- track: end sha256={tag * 64} -->\n"
        )
        probe = tmp_path / "fmt-probe.md"
        probe.write_text(raw, encoding="utf-8")
        subprocess.run([sys.executable, str(fmt_script), str(probe)], check=True, capture_output=True)
        return probe.read_text(encoding="utf-8")

    tp = lb._load_todo_plan()
    t_base = render(" ", "none", " ", "none", " ", " ", "1")
    t_cand = render("x", "needs-width-one", " ", "none", "x", " ", "2")
    t_par = render("x", "needs-width-one", "x", "needs-width-two-wider", "x", "x", "3")
    assert tp.malformed_table_lines(t_base) == []
    h_base = t_base.splitlines()[2]
    h_cand = t_cand.splitlines()[2]
    h_par = t_par.splitlines()[2]
    assert len(h_base) < len(h_cand) < len(h_par), (len(h_base), len(h_cand), len(h_par))

    track.write_text(t_base, encoding="utf-8")
    g("add", ".")
    g("commit", "-q", "-m", "base")
    base = g("rev-parse", "HEAD")

    track.write_text(t_cand, encoding="utf-8")
    g("add", ".")
    g("commit", "-q", "-m", "batch")
    cand = g("rev-parse", "HEAD")

    track.write_text(t_par, encoding="utf-8")
    g("add", ".")
    g("commit", "-q", "-m", "runner")
    parent = g("rev-parse", "HEAD")

    track.write_text(render(" ", "none", "x", "needs-width-two-wider", " ", "x", "4"), encoding="utf-8")
    g("add", ".")
    g("commit", "-q", "-m", "revert")
    rev_ok = g("rev-parse", "HEAD")
    spec = lb._rollback_pathspec(repo, base, cand, parent)
    inv_tree = lb._apply_inverse_tree(repo, base, cand, parent, spec)
    assert inv_tree is not None
    inv_blob = g("cat-file", "-p", f"{inv_tree}:todo/caf\u00e9-plan.md")
    assert "Needs\\|Host" in inv_blob and "| -------- |" in inv_blob and "| :--: | ------- | ---- | ----- | ----: |" in inv_blob
    assert lb._inverse_applies_as(repo, base, cand, parent, rev_ok) is True

    # Case 2: runner changes adjacent section 2 to the SAME wider width ("needs-width-one") as batch changed section 1.
    g("checkout", "-q", cand)
    t_sw = render("x", "needs-width-one", "x", "needs-width-one", "x", "x", "5")
    assert len(t_sw.splitlines()[2]) == len(h_cand) > len(h_base)
    track.write_text(t_sw, encoding="utf-8")
    g("add", ".")
    g("commit", "-q", "-m", "runner-same-width")
    parent_sw = g("rev-parse", "HEAD")
    track.write_text(render(" ", "none", "x", "needs-width-one", " ", "x", "6"), encoding="utf-8")
    g("add", ".")
    g("commit", "-q", "-m", "revert-same-width")
    rev_sw = g("rev-parse", "HEAD")
    assert lb._inverse_applies_as(repo, base, cand, parent_sw, rev_sw) is True
    g("checkout", "-q", rev_ok)

    # Mode drift (100755 vs 100644) on the non-ASCII track must fail proof even when normalized text matches.
    g("update-index", "--chmod=+x", "todo/caf\u00e9-plan.md")
    g("commit", "-q", "-m", "chmod")
    rev_mode = g("rev-parse", "HEAD")
    assert lb._inverse_applies_as(repo, base, cand, parent, rev_mode) is False

    # Binary ls-tree -z preserves carriage-return track filenames verbatim without universal-newline mangling,
    # and _stamp_bound accepts a staged CR track while refusing non-UTF-8 extra paths with valid UTF-8 diagnostics.
    cr_track = repo / "todo" / "a\rb-plan.md"
    cr_track.write_text("# CR\n", encoding="utf-8")
    (repo / "todo" / "t.md").write_text("# T\n", encoding="utf-8")
    g("add", "todo/a\rb-plan.md", "todo/t.md")
    g("commit", "-q", "-m", "cr-track")
    picked = g("rev-parse", "HEAD")
    assert "todo/a\rb-plan.md" in lb._track_entries_at(repo, "HEAD")
    lv = integrate.Live(repo, repo, tmp_path / "st", "att")
    cr_track.write_text("# CR updated\n", encoding="utf-8")
    g("add", "todo/a\rb-plan.md")
    assert lv._stamp_bound(picked, "todo/t.md", lv._entry("todo/t.md")) is None
    bad_rel = os.fsdecode(b"todo/a\xffb-extra.txt")
    (repo / bad_rel).write_bytes(b"x")
    subprocess.run(["git", "-C", str(repo), "add", bad_rel], check=True)
    refusal = lv._stamp_bound(picked, "todo/t.md", lv._entry("todo/t.md"))
    assert refusal is not None and refusal.encode("utf-8")  # strictly UTF-8 encodable for _artifact()


def test_stop_group_tolerates_second_sigterm_during_teardown(monkeypatch):
    """P3 regression: _stop_group finishes SIGTERM -> SIGKILL -> wait even if another SIGTERM arrives mid-teardown."""
    import signal as _sig
    import threading
    proc = subprocess.Popen(
        [sys.executable, "-c", "import signal, sys, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); sys.stdout.write('r\\n'); sys.stdout.flush(); time.sleep(60)"],
        stdout=subprocess.PIPE, start_new_session=True,
    )
    assert proc.stdout.readline() == b"r\n"
    monkeypatch.setattr(integrate, "GROUP_GRACE", 0.25)
    got_second = []
    old = _sig.getsignal(_sig.SIGTERM)
    _sig.signal(_sig.SIGTERM, lambda s, f: got_second.append(s))
    try:
        t = threading.Timer(0.05, lambda: os.kill(os.getpid(), _sig.SIGTERM))
        t.start()
        try:
            integrate._stop_group(proc)
        finally:
            t.cancel()
        assert proc.poll() is not None
        assert got_second == [_sig.SIGTERM]
    finally:
        _sig.signal(_sig.SIGTERM, old)


def test_reap_stale_migrates_consistent_legacy_rolling_back_claim(tmp_path, monkeypatch):
    """P3 regression: _reap_stale_locked backfills attempt_tree on a legacy rolling-back claim when handoff matches."""
    lb = integrate.lane_bus
    xdg = tmp_path / "xdg"
    bus_d = xdg / "impossible-os" / "lanes" / "bus"
    bus_d.mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))
    claims_data = {"claims": {
        f"todo/t.md {lb.SEC_SIGN}1": {
            "owner": lb.lanes.MAIN, "state": "rolling-back", "handoff_id": "ho-rb",
            "todo_file": "todo/t.md", "section": 1, "leased_paths": ["src/a.c"],
        },
    }}
    handoffs_data = {"handoffs": {
        "ho-rb": {"handoff_id": "ho-rb", "state": "rolling-back", "attempt_tree": "/tmp/rb-wt", "lane": "lane-1"},
    }}
    (bus_d / "handoffs.json").write_text(json.dumps(handoffs_data))
    (bus_d / "claims.json").write_text(json.dumps(claims_data))
    lane_map = {"lanes": {"main": {"worktree": str(tmp_path), "branch": "main"}, "lane-1": {"worktree": str(tmp_path / "l1")}}}
    lb._reap_stale_locked(lane_map, claims_data, apply=True, handoffs_data=handoffs_data)
    assert claims_data["claims"][f"todo/t.md {lb.SEC_SIGN}1"]["attempt_tree"] == "/tmp/rb-wt"


def test_stop_group_reaps_cooperative_child_promptly(monkeypatch):
    """Performance P3 regression: _stop_group reaps a TERM-responsive child in milliseconds instead of waiting GROUP_GRACE twice."""
    proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"], start_new_session=True)
    monkeypatch.setattr(integrate, "GROUP_GRACE", 2.0)
    t0 = integrate.time.monotonic()
    integrate._stop_group(proc)
    dt = integrate.time.monotonic() - t0
    assert proc.poll() is not None and dt < 1.0, f"cooperative child teardown stalled for {dt:.2f}s"


def test_lock_bound_does_not_trap_orphaned_grandchildren_as_zombies(tmp_path):
    """Pre-push regression: _LOCK_SUPERVISOR must not set PR_SET_CHILD_SUBREAPER, or killed grandchildren
    inside a push-locked hook (e.g. run-all.sh) stay zombies until the whole push ends."""
    probe = (
        "import os, signal, subprocess, sys, time\n"
        "p = subprocess.Popen([sys.executable, '-c', "
        "\"import subprocess, sys, time; c = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); "
        "print(c.pid, flush=True); time.sleep(60)\"], stdout=subprocess.PIPE, text=True)\n"
        "gpid = int(p.stdout.readline().strip())\n"
        "p.kill(); p.wait()\n"
        "os.kill(gpid, signal.SIGKILL)\n"
        "for _ in range(100):\n"
        "    try:\n"
        "        os.kill(gpid, 0)\n"
        "    except ProcessLookupError:\n"
        "        sys.exit(0)\n"
        "    time.sleep(0.02)\n"
        "sys.exit(1)\n"
    )
    r = subprocess.run(integrate.lock_bound([sys.executable, "-c", probe], 30.0), timeout=10)
    assert r.returncode == 0







