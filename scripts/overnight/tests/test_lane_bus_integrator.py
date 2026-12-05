#!/usr/bin/env python3
"""The lane bus serves the integrator's checkout (section 27 of the lanes and integration TODO).

The integrator builds a candidate in its own detached worktree, whose HEAD is not main's: the bus verbs read
that checkout's HEAD when told (`--tree`), keep each attempt's base and picks apart, return a handoff to its
worker through one recoverable transition, decide a rejection on a pinned published tip after a verified
rollback, and record the landing's own main-side commits."""
import importlib
import json
import sys
from pathlib import Path

import pytest

fl = importlib.import_module("test_four_lanes")        # the tests directory is on sys.path (conftest.py)
REPO, _main_commit, _reviewed_worker_commit = fl.REPO, fl._main_commit, fl._reviewed_worker_commit
bus_cmd, git = fl.bus_cmd, fl.git
four_repo = fl.four_repo                                # the shared fixture, collected here by its name

sys.path.insert(0, str(REPO / "scripts"))
bus = importlib.import_module("lane_bus")
lanes = importlib.import_module("lanes")

TODO = "todo/02-kernel-core/TODO-01-sched.md"


def _integrator_tree(fx) -> Path:
    """The integrator's own worktree: detached at main, with the marker the integrator writes."""
    primary = fx["primary"]
    wt = fx["tmp"] / "integrator"
    git(primary, "worktree", "add", "-q", "--detach", str(wt), "main")
    gitdir = Path(git(wt, "rev-parse", "--absolute-git-dir").stdout.strip())
    (gitdir / bus.INTEGRATOR_MARKER).write_text("created by the test\n")
    return wt


def _handoff(fx) -> tuple[str, str, str]:
    """A reviewed worker commit handed off: (handoff id, worker base, worker head)."""
    primary, wt1 = fx["primary"], fx["lane-1"]
    base, head, rec = _reviewed_worker_commit(primary, wt1, TODO, "it")
    r = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "ready", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    return json.loads(r.stdout)["handoff"]["handoff_id"], base, head


def _pick(tree: Path, sha: str) -> str:
    git(tree, "-c", "core.hooksPath=/dev/null", "cherry-pick", sha)
    return git(tree, "rev-parse", "HEAD").stdout.strip()


def _records(fx):
    state = fx["state"] / "impossible-os" / "lanes" / "bus"
    hos = json.loads((state / "handoffs.json").read_text())["handoffs"]
    claims = json.loads((state / "claims.json").read_text())["claims"]
    return hos, claims


def _claim(claims: dict, hid: str) -> dict:
    return next(c for c in claims.values() if c.get("handoff_id") == hid)


def test_begin_record_and_import_read_the_integrator_s_checkout(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    main_tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", main_tip)
    picked = _pick(wt, head)
    assert git(primary, "rev-parse", "HEAD").stdout.strip() == main_tip      # the two HEADs differ
    # The runner's verbs cannot write into the integrator's attempt.
    r = bus_cmd(primary, "integrate-record", hid, "--shas", picked, check=False)
    assert r.returncode == 2 and "held by the integrator" in r.stderr, r.stderr
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    out = json.loads(bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1").stdout)
    assert out["status"] == "imported" and out["moved_to"] == picked
    manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    rows = [json.loads(x) for x in manifest.read_text().splitlines() if x.strip()]
    assert [x for x in rows if x.get("imported_from") == hid and x.get("moved_to") == picked]
    hos, claims = _records(four_repo)
    assert hos[hid]["attempt"] == "a1" and hos[hid]["integrated_shas"] == [picked]
    assert _claim(claims, hid)["owner"] == "main"
    # The stamp gate on main credits the imported chain at the integrator's candidate.
    sys.path.insert(0, str(REPO / ".claude" / "hooks"))
    import section_commit_gate as gate
    receipts, readable = gate._pass_receipts(primary, TODO, "1")
    assert fl._judge(gate)(primary, "1", receipts, readable, picked, todo=TODO) == []


def test_the_primary_or_a_lane_checkout_is_refused_as_the_tree_before_any_write(four_repo):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    for tree, why in ((primary, "primary checkout"), (four_repo["lane-2"], "branch checked out")):
        r = bus_cmd(primary, "integrate-begin", hid, "--tree", str(tree), "--attempt", "a1", "--base", tip,
                    check=False)
        assert r.returncode == 2 and why in r.stderr, r.stderr
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "ready" and not hos[hid].get("attempt")
    assert _claim(claims, hid)["owner"] == "lane-1"


def test_the_same_attempt_again_keeps_its_picks_and_reconciles_the_claim(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    # A begin stopped after its handoff write: the claim still the worker's.
    state = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json"
    data = json.loads(state.read_text())
    for c in data["claims"].values():
        if c.get("handoff_id") == hid:
            c.update(owner="lane-1", state="ready")
    state.write_text(json.dumps(data))
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    hos, claims = _records(four_repo)
    assert _claim(claims, hid)["owner"] == "main" and _claim(claims, hid)["state"] == "integrating"
    assert hos[hid]["integrated_shas"] == [picked] and hos[hid]["pre_integration_main_sha"] == tip
    st, rec = lanes.read_lane_record(lanes.working_map(primary), "lane-1")
    assert rec and rec.get("status") == "integrating" and not rec.get("leased_paths")
    # A new attempt archives the first and starts clean.
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip)
    hos, _claims = _records(four_repo)
    assert hos[hid]["integrated_shas"] == [] and hos[hid]["attempt"] == "a2"
    assert hos[hid]["attempts"][-1]["attempt"] == "a1" and hos[hid]["attempts"][-1]["integrated_shas"] == [picked]


class Killed(BaseException):
    pass


@pytest.mark.parametrize("after", [1, 2, 3])
@pytest.mark.parametrize("verb", ["integrate-requeue", "integrate-defer"])
def test_a_requeue_stopped_after_any_write_is_finished_by_the_reaper(four_repo, monkeypatch, verb, after):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    real, n = bus._atomic_write_json, [0]

    def write(path, data):
        real(path, data)
        n[0] += 1
        if n[0] == after:
            raise Killed()
    monkeypatch.setattr(bus, "_atomic_write_json", write)
    monkeypatch.chdir(primary)
    extra = ["--kind", "chain", "--reason", "does not transfer"] if verb == "integrate-defer" else ["--solo"]
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), verb, hid, *extra])
    monkeypatch.setattr(bus, "_atomic_write_json", real)
    hos, _claims = _records(four_repo)
    assert hos[hid].get("requeue_intent")                    # stopped part way, the intent on record
    dry = bus_cmd(primary, "reap-stale").stdout          # reported once, as the requeue it is
    assert dry.count(hid) == 1 and "interrupted-requeue" in dry, dry
    r = bus_cmd(primary, "reap-stale", "--apply")
    assert "interrupted-requeue" in r.stdout, r.stdout
    hos, claims = _records(four_repo)
    ho, cl = hos[hid], _claim(claims, hid)
    assert ho["state"] == "ready" and not ho.get("requeue_intent")
    assert cl["owner"] == "lane-1" and cl["state"] == "ready"
    assert ho["integrated_shas"] == [] and ho["attempts"][-1]["integrated_shas"] == [picked]
    if verb == "integrate-defer":
        assert ho["route"] == "main" and ho["defer_reason"] == "chain"
    else:
        assert ho["solo"] is True and not ho.get("route")
    st, rec = lanes.read_lane_record(lanes.working_map(primary), "lane-1")
    assert rec and rec.get("status") == "waiting-integration" and rec.get("leased_paths") == ho["leased_paths"]
    assert "src/kernel/k.c" in ho["leased_paths"]
    # A second reaper pass finds nothing left to repair for it.
    assert "interrupted-requeue" not in bus_cmd(primary, "reap-stale", "--apply").stdout


def test_a_deferred_handoff_reaches_the_runner_with_none_of_the_integrator_s_picks(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    abandoned = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", abandoned, "--tree", str(wt), "--attempt", "a1")
    bus_cmd(primary, "integrate-defer", hid, "--kind", "manifest-damage", "--reason", "line 7 unreadable",
            "--detail", "manifest.jsonl:7")
    r = bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip, check=False)
    assert r.returncode == 2 and "route main" in r.stderr, r.stderr
    assert f"deferred to main: {hid}" in bus_cmd(primary, "status").stdout
    assert "manifest.jsonl:7" in bus_cmd(primary, "status").stdout
    _main_commit(primary, "docs/other.md", "# main moved on\n")   # the runner's pick has another parent
    bus_cmd(primary, "integrate-begin", hid)                  # the runner's own attempt
    hos, _claims = _records(four_repo)
    assert hos[hid]["integrated_shas"] == [] and hos[hid]["attempt"].startswith("runner-")
    picked = _pick(primary, head)
    assert picked != abandoned
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    bus_cmd(primary, "integrate-done", hid, "--main-sha", picked)
    hos, _claims = _records(four_repo)
    assert hos[hid]["integrated_shas"] == [picked] and hos[hid]["landing_commits"] == [picked]


def test_a_record_validated_under_one_attempt_writes_nothing_into_the_next(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    real, calls = bus._git_output, []

    def git_out(root, *args):
        out = real(root, *args)
        if args == ("rev-parse", "--verify", "HEAD^{commit}") and Path(root) == wt:
            calls.append(args)
            if len(calls) == 3:                    # the re-read after validation, outside the bus lock
                bus_cmd(primary, "integrate-requeue", hid)
                bus_cmd(primary, "integrate-begin", hid)        # the runner takes it meanwhile
        return out
    monkeypatch.setattr(bus, "_git_output", git_out)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-record", hid, "--shas", picked, "--tree", str(wt),
                   "--attempt", "a1"])
    assert rc == 75 and len(calls) == 3
    hos, _claims = _records(four_repo)
    assert hos[hid]["attempt"].startswith("runner-") and hos[hid]["integrated_shas"] == []


def _batch(fx, *, partial: bool = False):
    """A singleton batch pushed and rolled back: B (main), the pick P and a separate stamp S on the candidate
    (T = S), published as origin/main, then the rollback R on top. The primary's own main stays at B."""
    primary = fx["primary"]
    hid, _base, head = _handoff(fx)
    wt = _integrator_tree(fx)
    b = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", b)
    p = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", p, "--tree", str(wt), "--attempt", "a1")
    (wt / TODO).write_text("## 1. Sched\n- [x] work `src/kernel/k.c`\n> **Verified:** stamp\n")
    git(wt, "add", TODO)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "stamp")
    t = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(wt, "revert", "--no-edit", "--no-commit", p) if partial else git(wt, "revert", "--no-commit", f"{b}..{t}")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "roll back the batch")
    r = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", r)
    return hid, wt, b, p, t, r


def _reject(primary, hid, r, b, t):
    return bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "red", "--main-ref",
                   "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b, "--batch-tip", t,
                   check=False)


def test_a_singleton_rolled_back_on_the_published_tip_is_rejected(four_repo):
    primary = four_repo["primary"]
    hid, _wt, b, _p, t, r = _batch(four_repo)
    # Without the proof the pick reads live: the aggregate rollback is not the pick's own inverse.
    plain = bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "red", "--main-ref",
                    "refs/remotes/origin/main", check=False)
    assert plain.returncode == 2 and "un-reverted" in plain.stderr, plain.stderr
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 0, res.stderr
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "rejected" and _claim(claims, hid)["owner"] == "lane-1"


def test_a_rollback_that_leaves_the_stamp_is_not_a_proof(four_repo):
    primary = four_repo["primary"]
    hid, _wt, b, _p, t, r = _batch(four_repo, partial=True)
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 2 and "not the whole batch" in res.stderr, res.stderr


def test_a_pick_applied_again_after_the_rollback_keeps_the_rejection_refused(four_repo):
    primary = four_repo["primary"]
    hid, wt, b, p, t, r = _batch(four_repo)
    again = _pick(wt, p)
    git(primary, "update-ref", "refs/remotes/origin/main", again)
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 2 and "un-reverted" in res.stderr, res.stderr


def test_done_records_the_runner_s_cherry_pick_not_the_worker_commit(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    _main_commit(primary, "docs/other.md", "# main moved on\n")
    bus_cmd(primary, "integrate-begin", hid)
    picked = _pick(primary, head)
    assert picked != head
    bus_cmd(primary, "integrate-done", hid, "--main-sha", picked)      # no integrate-record
    hos, _claims = _records(four_repo)
    assert hos[hid]["landing_commits"] == [picked]


def test_done_records_an_adapted_resolution_and_leaves_out_an_abandoned_pick(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)
    pre = git(primary, "rev-parse", "HEAD").stdout.strip()
    abandoned = _pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", abandoned)
    git(primary, "reset", "-q", "--hard", pre)               # the candidate is rebuilt
    (primary / "src/kernel/k.c").write_text("int k(void) { return 8; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "resolve by hand")
    resolution = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-done", hid, "--main-sha", resolution, "--adapted")
    hos, _claims = _records(four_repo)
    assert hos[hid]["landing_commits"] == [resolution]
