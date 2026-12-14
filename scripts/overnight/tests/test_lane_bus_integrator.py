#!/usr/bin/env python3
"""The lane bus serves the integrator's checkout (section 27 of the lanes and integration TODO).

The integrator builds a candidate in its own detached worktree, whose HEAD is not main's: the bus verbs read
that checkout's HEAD when told (`--tree`), keep each attempt's base and picks apart, return a handoff to its
worker through one recoverable transition, decide a rejection on a pinned published tip after a verified
rollback, and record the landing's own main-side commits."""
import contextlib
import importlib
import json
import subprocess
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
    assert r.returncode == 67 and "held by the integrator" in r.stderr, r.stderr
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


def _fail_after(monkeypatch, after: int) -> list:
    """End the call (raise Killed) right after its `after`-th durable write: the bus's atomic JSON writes and
    the worker-record write both count, in the order they happen."""
    events: list[str] = []
    real_write, real_sync = bus._atomic_write_json, bus._sync_worker_record

    def note(what):
        events.append(what)
        if len(events) == after:
            raise Killed()

    def write(path, data):
        real_write(path, data)
        note(Path(path).name)

    def sync(*a, **kw):
        out = real_sync(*a, **kw)
        note("worker-record")
        return out
    monkeypatch.setattr(bus, "_atomic_write_json", write)
    monkeypatch.setattr(bus, "_sync_worker_record", sync)
    return [real_write, real_sync]


def _restore(monkeypatch, real) -> None:
    monkeypatch.setattr(bus, "_atomic_write_json", real[0])
    monkeypatch.setattr(bus, "_sync_worker_record", real[1])


@pytest.mark.parametrize("after", [1, 2, 3])       # intent with the archive, claim, worker record (then done)
@pytest.mark.parametrize("verb", ["integrate-requeue", "integrate-defer"])
def test_a_requeue_stopped_after_any_write_is_finished_by_the_reaper(four_repo, monkeypatch, verb, after):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    real = _fail_after(monkeypatch, after)
    monkeypatch.chdir(primary)
    extra = ["--kind", "chain", "--reason", "does not transfer"] if verb == "integrate-defer" else ["--solo"]
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), verb, hid, "--attempt", "a1", *extra])
    _restore(monkeypatch, real)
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
    bus_cmd(primary, "integrate-defer", hid, "--attempt", "a1", "--kind", "manifest-damage", "--reason",
            "line 7 unreadable", "--detail", "manifest.jsonl:7")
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
            if len(calls) == 2:                    # the re-read after validation, outside the bus lock
                bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")
                bus_cmd(primary, "integrate-begin", hid)        # the runner takes it meanwhile
        return out
    monkeypatch.setattr(bus, "_git_output", git_out)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-record", hid, "--shas", picked, "--tree", str(wt),
                   "--attempt", "a1"])
    assert rc == 67 and len(calls) == 2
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
    # the subject the integrator gives its stamp commit (integrate.py _stamp)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", f"integrator: stamp {TODO} section 1 (handoff {hid})")
    t = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(wt, "revert", "--no-edit", "--no-commit", p) if partial else git(wt, "revert", "--no-commit", f"{b}..{t}")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "roll back the batch")
    r = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", r)
    return hid, wt, b, p, t, r


def _reject(primary, hid, r, b, t, attempt="a1"):
    return bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "red", "--main-ref",
                   "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b, "--batch-tip", t,
                   "--attempt", attempt, "--tree", str(primary.parent / "integrator"), check=False)


def test_a_singleton_rolled_back_on_the_published_tip_is_rejected(four_repo):
    primary = four_repo["primary"]
    hid, _wt, b, _p, t, r = _batch(four_repo)
    # Without the proof the pick reads live: the aggregate rollback is not the pick's own inverse.
    plain = bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "red", "--main-ref",
                    "refs/remotes/origin/main", "--tree", str(_wt), "--attempt", "a1", check=False)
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


@pytest.mark.parametrize("after", [1, 2, 3])
def test_a_begin_stopped_after_any_write_is_completed_by_the_same_begin(four_repo, monkeypatch, after):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    # The worker's record and the claim drift back, as after a begin that ended part way through its writes.
    bus._sync_worker_record(lanes.working_map(primary), "lane-1", leased_paths=["src/kernel/k.c"],
                            section="x", todo_file=TODO, status="waiting-integration")
    real = _fail_after(monkeypatch, after)
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1",
                  "--base", tip])
    _restore(monkeypatch, real)
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    hos, claims = _records(four_repo)
    assert hos[hid]["integrated_shas"] == [picked] and hos[hid]["state"] == "integrating"
    assert _claim(claims, hid)["owner"] == "main" and _claim(claims, hid)["state"] == "integrating"
    st, rec = lanes.read_lane_record(lanes.working_map(primary), "lane-1")
    assert rec and rec.get("status") == "integrating" and not rec.get("leased_paths")


@pytest.mark.parametrize("verb", ["integrate-done", "integrate-reject", "integrate-record"])
def test_no_verb_writes_a_handoff_whose_requeue_is_pending(four_repo, monkeypatch, verb):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    real = _fail_after(monkeypatch, 1)                     # the intent is written, nothing else
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-requeue", hid, "--attempt", "a1"])
    _restore(monkeypatch, real)
    git(primary, "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", picked)   # landed meanwhile
    args = {"integrate-done": ["--main-sha", picked],
            "integrate-reject": ["--stage", "ci", "--reason", "red"],
            "integrate-record": ["--shas", picked, "--tree", str(wt), "--attempt", "a1"]}[verb]
    r = bus_cmd(primary, verb, hid, *args, check=False)
    assert r.returncode == 75 and "being requeued" in r.stderr, r.stderr
    bus_cmd(primary, "reap-stale", "--apply")
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "ready" and _claim(claims, hid)["owner"] == "lane-1"
    assert not hos[hid].get("notified_at") and not hos[hid].get("reject_seq")


def test_an_archived_or_superseded_attempt_writes_nothing(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a2")
    late = bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip,
                   check=False)
    assert late.returncode == 67 and "archived" in late.stderr, late.stderr
    for verb, extra in (("integrate-record", ["--shas", picked]), ("integrate-import", [])):
        r = bus_cmd(primary, verb, hid, *extra, "--tree", str(wt), "--attempt", "a1", check=False)
        assert r.returncode == 67, (verb, r.stderr)
    for verb, extra in (("integrate-requeue", []), ("integrate-defer", ["--kind", "chain", "--reason", "x"])):
        r = bus_cmd(primary, verb, hid, "--attempt", "a1", *extra, check=False)
        assert r.returncode == 67, (verb, r.stderr)
    hos, claims = _records(four_repo)
    assert hos[hid]["attempt"] == "a2" and hos[hid]["integrated_shas"] == [picked]
    assert hos[hid]["state"] == "integrating" and _claim(claims, hid)["owner"] == "main"


def test_import_reports_contention_on_its_first_lock_as_a_retry(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    before = manifest.read_bytes() if manifest.exists() else b""
    with lanes.bus_lock():
        r = bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1", check=False)
    assert r.returncode == 75 and json.loads(r.stderr)["class"] == "BusRetry", r.stderr
    assert (manifest.read_bytes() if manifest.exists() else b"") == before


def test_a_damaged_manifest_line_reaches_the_runner_which_repairs_it_and_imports(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text('{"kind": "round", "todo": "' + TODO + '", "sec\n')
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    r = bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1", check=False)
    assert r.returncode == 65 and "line 1" in r.stderr, r.stderr
    bus_cmd(primary, "integrate-defer", hid, "--attempt", "a1", "--kind", "manifest-damage", "--reason",
            "damaged line", "--detail", f"{manifest}:1")
    assert f"{manifest}:1" in bus_cmd(primary, "status").stdout
    bus_cmd(primary, "integrate-begin", hid)                  # the runner's attempt
    landed = _pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", landed)
    assert bus_cmd(primary, "integrate-import", hid, check=False).returncode == 65
    manifest.write_text("")                                   # the runner repairs the named line
    # The import that lands stops after its append, before it clears the damage note.
    real_write = bus._atomic_write_json

    def end_at_cleanup(path, data):
        raise Killed()
    monkeypatch.setattr(bus, "_atomic_write_json", end_at_cleanup)
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-import", hid])
    monkeypatch.setattr(bus, "_atomic_write_json", real_write)
    rows = [x for x in manifest.read_text().splitlines() if x.strip()]
    assert f"deferred to main: {hid}" in bus_cmd(primary, "status").stdout
    again = json.loads(bus_cmd(primary, "integrate-import", hid).stdout)
    assert again["status"] == "unchanged"
    assert [x for x in manifest.read_text().splitlines() if x.strip()] == rows     # nothing appended twice
    assert f"deferred to main: {hid}" not in bus_cmd(primary, "status").stdout


def test_a_rollback_that_differs_only_in_whitespace_is_not_a_proof(four_repo):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    git(wt, "reset", "-q", "--hard", t)
    (wt / "src/kernel/k.c").write_text("int k(void) {  return 0; }\n")      # base bytes, one more space
    git(wt, "checkout", "-q", b, "--", TODO)
    git(wt, "add", "-A")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "roll back, nearly")
    near = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", near)
    res = _reject(primary, hid, near, b, t)
    assert res.returncode == 2 and "not the whole batch" in res.stderr, res.stderr


def test_the_pick_given_as_the_batch_tip_is_not_a_proof(four_repo):
    primary = four_repo["primary"]
    hid, wt, b, p, t, _r = _batch(four_repo)
    git(wt, "reset", "-q", "--hard", t)
    git(wt, "revert", "--no-edit", p)                         # only the pick: the stamp stays
    only_p = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", only_p)
    res = _reject(primary, hid, only_p, b, p)
    assert res.returncode == 2 and "directly follow" in res.stderr, res.stderr


def test_an_old_rollback_proof_rejects_neither_a_ready_handoff_nor_its_next_attempt(four_repo):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 67 and "archived" in res.stderr, res.stderr
    assert _records(four_repo)[0][hid]["state"] == "ready"
    git(wt, "reset", "-q", "--hard", r)
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", r)
    res = _reject(primary, hid, r, b, t)                     # the delayed rejection of the first attempt
    assert res.returncode == 67, res.stderr
    res = _reject(primary, hid, r, b, t, attempt="zz")       # an attempt the handoff never had
    assert res.returncode == 67, res.stderr
    res = _reject(primary, hid, r, b, t, attempt="a2")       # the new attempt has no batch yet
    assert res.returncode == 2 and "recorded no picks" in res.stderr, res.stderr
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and hos[hid]["attempt"] == "a2"
    assert _claim(claims, hid)["owner"] == "main" and not hos[hid].get("reject_seq")


def _two_commit_handoff(fx, prefix: str) -> tuple[str, list[str]]:
    """A reviewed handoff of two independent worker commits (k.c, then u.c): (handoff id, [first, second])."""
    primary, wt1 = fx["primary"], fx["lane-1"]
    bus_cmd(primary, "beat", "lane-1", "--pid", str(fl.os.getpid()), "--task", "w1")
    bus_cmd(primary, "assign", "lane-1", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c,user/u.c")
    base = git(wt1, "rev-parse", "HEAD").stdout.strip()
    shas = []
    for rel, text in (("src/kernel/k.c", "int k(void) { return 7; }\n"), ("user/u.c", "int u(void) { return 7; }\n")):
        (wt1 / rel).write_text(text)
        git(wt1, "add", rel)
        git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", f"change {rel}")
        shas.append(git(wt1, "rev-parse", "HEAD").stdout.strip())
    rec = fl.write_astra_receipts(wt1, TODO, 1, base, shas[-1], prefix=prefix, absolute_logs=True)
    r = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", shas[-1], "--astra-receipts", rec,
                "--summary", "two commits", check=False)
    assert r.returncode == 0, r.stderr
    return json.loads(r.stdout)["handoff"]["handoff_id"], shas


def test_done_records_independent_copies_landed_in_the_other_order(four_repo):
    primary = four_repo["primary"]
    hid, shas = _two_commit_handoff(four_repo, "ord")
    _main_commit(primary, "docs/other.md", "# main moved on\n")
    bus_cmd(primary, "integrate-begin", hid)
    second = _pick(primary, shas[1])
    first = _pick(primary, shas[0])
    bus_cmd(primary, "integrate-done", hid, "--main-sha", first)
    hos, _claims = _records(four_repo)
    assert hos[hid]["landing_commits"] == [second, first]


def test_rollback_begin_does_not_roll_back_the_attempt_that_replaced_the_scanned_one(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    real = bus._matching_handoff_commits_on_tip

    def scan(*a, **kw):
        out = real(*a, **kw)
        bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")
        bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip)
        return out
    monkeypatch.setattr(bus, "_matching_handoff_commits_on_tip", scan)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-rollback-begin", hid, "--stage", "ci", "--reason", "red",
                   "--tree", str(wt), "--attempt", "a1"])
    assert rc == 67
    hos, _claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and hos[hid]["attempt"] == "a2" and hos[hid]["integrated_shas"] == []


def test_a_different_transition_does_not_pass_for_the_pending_requeue(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real = _fail_after(monkeypatch, 1)
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-requeue", hid, "--attempt", "a1"])
    _restore(monkeypatch, real)
    r = bus_cmd(primary, "integrate-defer", hid, "--attempt", "a1", "--kind", "manifest-damage", "--reason",
                "damaged", "--detail", "manifest.jsonl:3", check=False)
    assert r.returncode == 2 and "another requeue pending" in r.stderr, r.stderr
    r = bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1", "--solo", check=False)
    assert r.returncode == 2, r.stderr
    bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")             # the same transition replays
    ho = _records(four_repo)[0][hid]
    assert ho["state"] == "ready" and not ho.get("route") and not ho.get("solo")


def test_an_archived_attempt_is_stale_before_any_state_check(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")                # ready, a1 archived
    for verb, extra in (("integrate-record", ["--shas", picked]), ("integrate-import", [])):
        r = bus_cmd(primary, verb, hid, *extra, "--tree", str(wt), "--attempt", "a1", check=False)
        assert r.returncode == 67, (verb, r.stderr)
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip)
    bus_cmd(primary, "integrate-defer", hid, "--attempt", "a2", "--kind", "chain", "--reason", "x")
    r = bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip, check=False)
    assert r.returncode == 67 and "archived" in r.stderr, r.stderr


def test_done_records_every_copy_when_only_some_picks_were_recorded(four_repo):
    primary = four_repo["primary"]
    hid, shas = _two_commit_handoff(four_repo, "part")
    _main_commit(primary, "docs/other.md", "# main moved on\n")
    bus_cmd(primary, "integrate-begin", hid)
    first = _pick(primary, shas[0])
    bus_cmd(primary, "integrate-record", hid, "--shas", first)               # the second pick went unrecorded
    second = _pick(primary, shas[1])
    bus_cmd(primary, "integrate-done", hid, "--main-sha", second)
    hos, _claims = _records(four_repo)
    assert hos[hid]["landing_commits"] == [first, second]


def test_a_fast_forward_landing_records_every_worker_commit(four_repo):
    primary = four_repo["primary"]
    hid, shas = _two_commit_handoff(four_repo, "ff")
    bus_cmd(primary, "integrate-begin", hid)
    git(primary, "-c", "core.hooksPath=/dev/null", "merge", "-q", "--ff-only", shas[1])
    bus_cmd(primary, "integrate-record", hid, "--shas", shas[0])           # only the first was recorded
    bus_cmd(primary, "integrate-done", hid, "--main-sha", shas[1])
    assert _records(four_repo)[0][hid]["landing_commits"] == shas


def test_a_stale_runner_import_is_told_it_is_stale_before_the_chain_is_judged(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(path.read_text())
    data["handoffs"][hid]["review_carry"] = False              # a chain that would not transfer
    path.write_text(json.dumps(data))
    r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert r.returncode == 67 and "held by the integrator" in r.stderr, r.stderr
    r = bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1", check=False)
    assert r.returncode == 66, r.stderr                         # the integrator itself is told the chain is out


def test_an_old_done_does_not_rewrite_the_next_attempt_s_landing(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    bus_cmd(primary, "integrate-begin", hid)                      # runner-1
    first = _pick(primary, head)
    path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    real_lock, entries = bus.lanes.bus_lock, [0]

    def racing_lock():
        if sys._getframe(1).f_code.co_name == "cmd_integrate_done":
            entries[0] += 1
            if entries[0] == 2:                    # between done's verification and its final write
                bus_cmd(primary, "integrate-requeue", hid, "--attempt", "runner-1")
                bus_cmd(primary, "integrate-begin", hid)                  # runner-2 lands at another commit
                data = json.loads(path.read_text())
                data["handoffs"][hid].update(state="landed", main_sha="b" * 40, landing_commits=["b" * 40],
                                             landing_mode="verified", notified_at=None)
                path.write_text(json.dumps(data))  # and stops after its first durable write
        return real_lock()
    monkeypatch.setattr(bus.lanes, "bus_lock", racing_lock)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", first])
    monkeypatch.setattr(bus.lanes, "bus_lock", real_lock)
    assert rc == 67 and entries[0] == 2
    ho = _records(four_repo)[0][hid]
    assert ho["main_sha"] == "b" * 40 and ho["landing_commits"] == ["b" * 40] and ho["attempt"] == "runner-2"


def test_an_old_proof_does_not_rewrite_the_next_attempt_s_rejection(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")
    git(wt, "reset", "-q", "--hard", r)
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", r)
    real = _fail_after(monkeypatch, 1)                     # reject of a2 stops after its first write
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "verify", "--reason",
                  "a2 broke the build", "--tree", str(wt), "--attempt", "a2"])
    _restore(monkeypatch, real)
    res = _reject(primary, hid, r, b, t)                         # the delayed rejection of a1
    assert res.returncode == 67, res.stderr
    assert bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "x",
                   check=False).returncode == 67                  # only a2 finishes a2's rejection
    bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "something else", "--tree", str(wt),
            "--attempt", "a2")                                      # finishing a2's
    ho = _records(four_repo)[0][hid]
    assert ho["state"] == "rejected" and ho["reject_reason"] == "a2 broke the build"
    assert ho["reject_stage"] == "verify"


def _count_patch_ids(monkeypatch):
    """Every uncached patch-id computation, as (sha, reverse) keys."""
    real, keys = bus._commit_patch_id_uncached, []

    def counted(repo_root, sha, **kw):
        keys.append((str(repo_root), sha, kw.get("reverse")))
        return real(repo_root, sha, **kw)
    monkeypatch.setattr(bus, "_commit_patch_id_uncached", counted)
    bus._PATCH_IDS.clear()
    return keys


def test_a_landing_hashes_each_commit_once(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, shas = _two_commit_handoff(four_repo, "once")
    _main_commit(primary, "docs/other.md", "# main moved on\n")
    bus_cmd(primary, "integrate-begin", hid)
    first = _pick(primary, shas[0])
    bus_cmd(primary, "integrate-record", hid, "--shas", first)
    second = _pick(primary, shas[1])
    keys = _count_patch_ids(monkeypatch)
    monkeypatch.chdir(primary)
    assert bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", second]) == 0
    assert keys and len(keys) == len(set(keys)), keys      # verification, mapping and revert share one hash each
    assert _records(four_repo)[0][hid]["landing_commits"] == [first, second]


def test_a_proven_rollback_at_the_tip_walks_nothing_after_it(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _wt, b, _p, t, r = _batch(four_repo)
    keys = _count_patch_ids(monkeypatch)
    real, walks = bus._git_output, []

    def git_out(root, *args):
        if args[:2] == ("rev-list", "--reverse") and str(args[-1]).startswith(f"{r}.."):
            walks.append(args)
        return real(root, *args)
    monkeypatch.setattr(bus, "_git_output", git_out)
    replays = []
    monkeypatch.setattr(bus, "_unreverted_commits_on_tip", lambda *a, **k: replays.append(1) or [])
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(_wt)])
    assert rc == 0
    assert walks == [] and keys == [] and replays == [], (walks, keys)   # the proof settles B..R
    assert _records(four_repo)[0][hid]["state"] == "rejected"


def test_a_requeue_writes_the_ledger_twice(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real, paths = bus._atomic_write_json, []

    def counted(path, data):
        paths.append(Path(path).name)
        return real(path, data)
    monkeypatch.setattr(bus, "_atomic_write_json", counted)
    monkeypatch.chdir(primary)
    assert bus.main(["--repo-root", str(primary), "integrate-requeue", hid, "--attempt", "a1"]) == 0
    assert paths.count("handoffs.json") == 2 and paths.count("claims.json") == 1, paths
    ho = _records(four_repo)[0][hid]
    assert ho["state"] == "ready" and ho["attempts"][-1]["attempt"] == "a1"


def test_an_import_reads_the_ledger_once_when_it_publishes(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    real, loads = bus._load_handoffs, []

    def counted():
        loads.append(1)
        return real()
    monkeypatch.setattr(bus, "_load_handoffs", counted)
    monkeypatch.chdir(primary)
    assert bus.main(["--repo-root", str(primary), "integrate-import", hid, "--tree", str(wt),
                     "--attempt", "a1"]) == 0
    assert len(loads) == 2, loads                              # the first read and the publication


def test_recorded_picks_off_the_base_are_ordered_without_walking_main(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, shas = _two_commit_handoff(four_repo, "nobase")
    _main_commit(primary, "docs/other.md", "# main moved on\n")     # so a pick cannot reproduce the worker SHA
    bus_cmd(primary, "integrate-begin", hid)
    first, second = _pick(primary, shas[0]), _pick(primary, shas[1])
    tip = git(primary, "rev-parse", "main").stdout.strip()
    real, walks = bus._git_output, []

    def git_out(root, *args):
        if args[:1] == ("rev-list",) and args[-1] == tip:
            walks.append(args)
        return real(root, *args)
    monkeypatch.setattr(bus, "_git_output", git_out)
    ho = {"integrated_shas": [second, first], "pre_integration_main_sha": shas[1]}   # a base main never had
    assert bus._recorded_landing(primary, ho, tip) == [first, second]
    assert bus._recorded_landing(primary, {"integrated_shas": [first]}, tip) == [first]
    assert walks == [], walks


def test_an_adapted_landing_reads_its_commits_in_one_walk(four_repo, monkeypatch):
    primary = four_repo["primary"]
    pre = git(primary, "rev-parse", "main").stdout.strip()
    _main_commit(primary, "docs/other.md", "# other\n")
    _main_commit(primary, "src/kernel/k.c", "int k(void) { return 9; }\n")
    _main_commit(primary, "docs/more.md", "# more\n")
    tip = git(primary, "rev-parse", "main").stdout.strip()
    calls = []
    real = bus._git_bytes

    def git_bytes(root, *args, **kw):
        calls.append(args[0])
        return real(root, *args, **kw)
    monkeypatch.setattr(bus, "_git_bytes", git_bytes)
    got = bus._resolution_commits(primary, pre, tip, {"src/kernel/k.c"})
    assert got == [git(primary, "rev-parse", "main~1").stdout.strip()] and calls == ["log"], (got, calls)


def test_a_commit_that_reverts_the_rollback_makes_the_batch_live_again(four_repo):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    git(wt, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", r)     # pick and stamp back, in one commit
    x = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", x)
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 2 and "un-reverted" in res.stderr, res.stderr
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and _claim(claims, hid)["owner"] == "main"
    git(wt, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", x)     # and undone once more
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())
    assert _reject(primary, hid, r, b, t).returncode == 0
    assert _records(four_repo)[0][hid]["state"] == "rejected"


def test_a_terminal_call_delivered_after_the_next_attempt_began_is_stale(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip)
    a1 = ["--tree", str(wt), "--attempt", "a1"]
    for verb, extra in (("integrate-reject", ["--stage", "verify", "--reason", "late"]),
                        ("integrate-done", ["--main-sha", tip]),
                        ("integrate-rollback-begin", ["--stage", "ci", "--reason", "late"])):
        for who in (a1, []):                       # the integrator's delayed call, and the runner's
            r = bus_cmd(primary, verb, hid, *extra, *who, check=False)
            assert r.returncode == 67, (verb, who, r.stderr)
    r = bus_cmd(primary, "integrate-reject", hid, "--stage", "verify", "--reason", "x", "--attempt", "a2",
                check=False)
    assert r.returncode == 2 and "name its --tree" in r.stderr, r.stderr
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and hos[hid]["attempt"] == "a2"
    assert _claim(claims, hid)["owner"] == "main" and not hos[hid].get("reject_reason")
    bus_cmd(primary, "integrate-reject", hid, "--stage", "verify", "--reason", "a2 failed", "--tree", str(wt),
            "--attempt", "a2")
    assert _records(four_repo)[0][hid]["reject_reason"] == "a2 failed"


def test_a_batch_brought_back_with_a_nearby_edit_is_live(four_repo):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    for rel in ("src/kernel/k.c", TODO):                 # T's content back, the stamp's heading edited beside it
        (wt / rel).write_bytes(git(wt, "show", f"{t}:{rel}").stdout.encode())
    (wt / TODO).write_text((wt / TODO).read_text().replace("## 1. Sched", "## 1. Scheduler"))
    git(wt, "add", "src/kernel/k.c", TODO)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "bring the batch back, edited")
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 2 and "un-reverted" in res.stderr, res.stderr
    assert _claim(_records(four_repo)[1], hid)["owner"] == "main"


def _land_unnotified(fx, hid, note):
    """The integrator's attempt stopped after its landing write, before its notification."""
    path = fx["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(path.read_text())
    data["handoffs"][hid].update(state="landed", main_sha="b" * 40, landing_commits=["b" * 40],
                                 landing_mode="verified", landed_note=note, notified_at=None)
    path.write_text(json.dumps(data))


def test_landing_recovery_is_bound_to_the_attempt_that_landed(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    bus_cmd(primary, "integrate-requeue", hid, "--attempt", "a1")
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a2", "--base", tip)
    _land_unnotified(four_repo, hid, "a2 landed")
    for who in ([], ["--tree", str(wt), "--attempt", "a1"]):   # a delayed runner call, and the old attempt's
        r = bus_cmd(primary, "integrate-done", hid, "--main-sha", tip, "--note", "stale note", *who, check=False)
        assert r.returncode == 67, (who, r.stderr)
        r = bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "late", *who, check=False)
        assert r.returncode == 67, (who, r.stderr)
    ho = _records(four_repo)[0][hid]
    assert ho["state"] == "landed" and ho["landed_note"] == "a2 landed" and ho["notified_at"] is None
    bus_cmd(primary, "integrate-done", hid, "--main-sha", tip, "--note", "other", "--tree", str(wt),
            "--attempt", "a2")
    ho = _records(four_repo)[0][hid]
    assert ho["notified_at"] and ho["landed_note"] == "a2 landed" and ho["main_sha"] == "b" * 40


def test_an_unrelated_commit_after_the_rollback_needs_no_merge_work(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    (wt / "docs").mkdir(exist_ok=True)
    (wt / "docs" / "other.md").write_text("# unrelated\n")
    git(wt, "add", "docs/other.md")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "unrelated")
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())
    real, merges = bus._reapply_worker_change, []

    def counted(*a):
        merges.append(1)
        return real(*a)
    monkeypatch.setattr(bus, "_reapply_worker_change", counted)
    ho = _records(four_repo)[0][hid]
    worker = set(git(primary, "rev-list", f"{ho['base_sha']}..{ho['head_sha']}").stdout.split())
    batch_commits = set(git(wt, "rev-list", f"{b}..{r}").stdout.split()) - worker   # a worker commit is hashed
    keys = _count_patch_ids(monkeypatch)
    real_ok, own_checks = bus._git_ok, []

    def git_ok(root, *args):
        if args[:2] == ("merge-base", "--is-ancestor") and args[2] == _p:
            own_checks.append(args)
        return real_ok(root, *args)
    monkeypatch.setattr(bus, "_git_ok", git_ok)
    real_anc, ancestry = bus._is_ancestor, []

    def anc(root, a_, d_):
        ancestry.append((a_, d_))
        return real_anc(root, a_, d_)
    monkeypatch.setattr(bus, "_is_ancestor", anc)
    real_live, live_checks = bus._batch_paths_changed_since, []

    def live(*a, **k):
        live_checks.append(a)
        return real_live(*a, **k)
    monkeypatch.setattr(bus, "_batch_paths_changed_since", live)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 0 and merges == [], merges
    assert len(live_checks) == 1, live_checks                 # the batch's liveness is asked once
    settled = [c for c in ancestry if (c[1] in (b, t) and c != (b, t)) or c[0] == c[1]]   # B under T: the proof
    assert settled == [], settled                             # nothing the proof already settled is asked again
    assert not {k[1] for k in keys} & batch_commits, keys     # the proven batch is not hashed again
    assert own_checks == [], own_checks                       # the proof placed the recorded pick already


def test_a_batch_ref_that_moves_after_the_proof_does_not_release_the_claim(four_repo, monkeypatch, capsys):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    (wt / TODO).write_text("## 1. Sched\n- [x] work `src/kernel/k.c`\n> **Verified:** stamp again\n")
    git(wt, "add", TODO)                                 # a path only the batch's stamp, not a pick, changed
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "the stamp again after the rollback")
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())
    git(primary, "update-ref", "refs/heads/batch-base", b)
    real = bus._rollback_proof

    def proof_then_move(*a):
        out = real(*a)
        git(primary, "update-ref", "refs/heads/batch-base", t)   # the named base now reads as an empty batch
        return out
    monkeypatch.setattr(bus, "_rollback_proof", proof_then_move)
    real_live, asked = bus._batch_paths_changed_since, []

    def live(*a, **k):
        asked.append(a[1:3])
        return real_live(*a, **k)
    monkeypatch.setattr(bus, "_batch_paths_changed_since", live)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base",
                   "refs/heads/batch-base", "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 2 and asked == [(b, t)], asked                 # the proven batch, by its commit IDs
    assert "a batch path changed after the rollback" in capsys.readouterr().err
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and _claim(claims, hid)["owner"] == "main"


def _archive_attempt(fx, hid, attempt="a1", successor="a2"):
    """What a requeue between the reads leaves: the attempt archived and a successor on the handoff."""
    path = fx["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(path.read_text())
    ho = data["handoffs"][hid]
    ho["attempts"] = [*(ho.get("attempts") or []), {"attempt": attempt}]
    ho["attempt"] = successor
    path.write_text(json.dumps(data))


def _restore_batch_path(wt, primary):
    k = wt / "src/kernel/k.c"
    k.write_text(k.read_text() + "/* back again */\n")
    git(wt, "add", "src/kernel/k.c")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "a batch path again")
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())


def test_main_moving_while_reject_waits_for_its_final_lock_keeps_the_claim(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    real_lock, real_proof, entries = bus.lanes.bus_lock, bus._rollback_proof, []

    def proof(*a):
        out = real_proof(*a)
        entries.append("proved")
        return out

    def lock(*a, **k):
        if entries == ["proved"]:                 # the final lock: the published main moves while it is awaited
            entries.append("moved")
            _restore_batch_path(wt, primary)
        return real_lock(*a, **k)
    monkeypatch.setattr(bus, "_rollback_proof", proof)
    monkeypatch.setattr(bus.lanes, "bus_lock", lock)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 2 and entries == ["proved", "moved"], entries
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and _claim(claims, hid)["owner"] == "main"


def test_a_live_batch_refusal_for_an_archived_attempt_reads_stale(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    _restore_batch_path(wt, primary)
    real_live = bus._batch_paths_changed_since

    def live(*a, **k):
        _archive_attempt(four_repo, hid)          # a requeue lands while the liveness is read
        return real_live(*a, **k)
    monkeypatch.setattr(bus, "_batch_paths_changed_since", live)
    before = _records(four_repo)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 67
    after = _records(four_repo)
    assert after[1] == before[1] and after[0][hid]["state"] == "integrating"     # no reject writes


@pytest.mark.parametrize("failure", ["refused", "launch"])
@pytest.mark.parametrize("verb", ["integrate-done", "integrate-rollback-begin"])
def test_a_verification_refusal_for_an_archived_attempt_reads_stale(four_repo, monkeypatch, verb, failure):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)

    def refuse(*a, **k):
        _archive_attempt(four_repo, hid)          # a requeue lands while the verb reads main
        if failure == "launch":
            raise BlockingIOError(11, "Resource temporarily unavailable")     # git could not be started
        raise bus.BusError("not on main")
    monkeypatch.setattr(bus, "_verify_landing_in_main" if verb == "integrate-done"
                        else "_matching_handoff_commits_on_tip", refuse)
    before = _records(four_repo)
    monkeypatch.chdir(primary)
    extra = ["--main-sha", tip] if verb == "integrate-done" else ["--stage", "ci", "--reason", "red"]
    rc = bus.main(["--repo-root", str(primary), verb, hid, *extra, "--tree", str(wt), "--attempt", "a1"])
    assert rc == 67
    assert _records(four_repo)[1] == before[1]


def test_main_moving_while_done_waits_for_its_final_lock_lands_nothing(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real_lock, state = bus.lanes.bus_lock, []
    monkeypatch.setattr(bus, "_verify_landing_in_main", lambda *a, **k: state.append("verified") or "verified")

    def lock(*a, **k):
        if state == ["verified"]:                 # main moves while done awaits its final lock
            state.append("moved")
            tree = git(primary, "rev-parse", f"{tip}^{{tree}}").stdout.strip()
            moved = git(primary, "commit-tree", tree, "-p", tip, "-m", "later").stdout.strip()
            git(primary, "update-ref", "refs/heads/main", moved)
        return real_lock(*a, **k)
    monkeypatch.setattr(bus.lanes, "bus_lock", lock)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                   "--attempt", "a1"])
    assert rc == 2 and state == ["verified", "moved"], state
    assert _records(four_repo)[0][hid]["state"] == "integrating"


def test_a_concurrent_landing_is_announced_even_after_main_moved(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real_lock, state = bus.lanes.bus_lock, []
    monkeypatch.setattr(bus, "_verify_landing_in_main", lambda *a, **k: state.append("verified") or "verified")

    def lock(*a, **k):
        if state == ["verified"]:                 # the other caller lands, then main moves on
            state.append("landed")
            _land_unnotified(four_repo, hid, "first caller")
            tree = git(primary, "rev-parse", f"{tip}^{{tree}}").stdout.strip()
            git(primary, "update-ref", "refs/heads/main",
                git(primary, "commit-tree", tree, "-p", tip, "-m", "later").stdout.strip())
        return real_lock(*a, **k)
    monkeypatch.setattr(bus.lanes, "bus_lock", lock)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                   "--attempt", "a1"])
    ho = _records(four_repo)[0][hid]
    assert rc == 0 and state == ["verified", "landed"], (rc, state)
    assert ho["notified_at"] and ho["landed_note"] == "first caller" and ho["main_sha"] == "b" * 40


@pytest.mark.parametrize("failure", ["refused", "timeout", "launch"])
def test_a_landing_recorded_while_verification_fails_is_still_announced(four_repo, monkeypatch, failure):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)

    def verify(*a, **k):                          # the other caller lands and main moves before this one reads
        _land_unnotified(four_repo, hid, "first caller")
        if failure == "timeout":
            raise subprocess.TimeoutExpired(["git", "rev-list"], 30)
        if failure == "launch":
            raise BlockingIOError(11, "Resource temporarily unavailable")     # git could not be started
        raise bus.BusError("main moved during verification")
    monkeypatch.setattr(bus, "_verify_landing_in_main", verify)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                   "--attempt", "a1"])
    ho = _records(four_repo)[0][hid]
    assert rc == 0 and ho["notified_at"] and ho["landed_note"] == "first caller" and ho["main_sha"] == "b" * 40


def _announce(fx, hid, note="first caller"):
    """Another caller of the same attempt landed and announced it."""
    _land_unnotified(fx, hid, note)
    path = fx["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(path.read_text())
    data["handoffs"][hid]["notified_at"] = 123.0
    path.write_text(json.dumps(data))


@pytest.mark.parametrize("verified", [True, False])
def test_a_landing_announced_meanwhile_is_returned_unchanged(four_repo, monkeypatch, capsys, verified):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    sent = []

    def verify(*a, **k):
        _announce(four_repo, hid)
        if not verified:
            raise bus.BusError("main moved during verification")
        return "verified"
    monkeypatch.setattr(bus, "_verify_landing_in_main", verify)
    monkeypatch.setattr(bus, "_post_message_once", lambda *a, **k: sent.append(a))
    real_lock, held, printed_held = bus.lanes.bus_lock, [], []

    @contextlib.contextmanager
    def lock(*a, **k):
        with real_lock(*a, **k):
            held.append(1)
            try:
                yield
            finally:
                held.pop()
    monkeypatch.setattr(bus.lanes, "bus_lock", lock)
    monkeypatch.setattr(bus, "print", lambda *a, **k: (printed_held.append(bool(held)), print(*a, **k)),
                        raising=False)
    real_dumps = json.dumps

    def dumps(obj, *a, **k):
        if isinstance(obj, dict) and obj.get("status") == "landed":
            printed_held.append(bool(held))       # the receipt is encoded with the lock released too
        return real_dumps(obj, *a, **k)
    monkeypatch.setattr(bus.json, "dumps", dumps)
    monkeypatch.chdir(primary)
    stored = None
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                   "--attempt", "a1"])
    stored = _records(four_repo)[0][hid]
    out = json.loads(capsys.readouterr().out.strip().splitlines()[-1])
    assert rc == 0 and sent == [] and stored["notified_at"] == 123.0 and stored["landed_note"] == "first caller"
    assert out == {"status": "landed", "handoff": stored}             # the exact stored receipt
    assert printed_held == [False, False]                              # encoded and written with the lock released


def test_a_pending_notification_finished_meanwhile_is_not_sent_again(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    _land_unnotified(four_repo, hid, "first caller")                  # this call starts as a notification retry
    real_load, sent, reads = bus._load_handoffs, [], []

    def load(*a, **k):
        reads.append(1)
        if len(reads) == 2:                       # the final read: the other caller finished the notification
            _announce(four_repo, hid)
        return real_load(*a, **k)
    monkeypatch.setattr(bus, "_load_handoffs", load)
    monkeypatch.setattr(bus, "_post_message_once", lambda *a, **k: sent.append(a))
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                   "--attempt", "a1"])
    assert rc == 0 and sent == [] and len(reads) == 2 and _records(four_repo)[0][hid]["notified_at"] == 123.0


@pytest.mark.parametrize("archived", [True, False])
def test_a_git_timeout_during_verification_reads_stale_for_an_archived_attempt(four_repo, monkeypatch, capsys,
                                                                              archived):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)

    def slow(*a, **k):
        if archived:
            _archive_attempt(four_repo, hid)
        raise subprocess.TimeoutExpired(["git", "log"], 30)
    monkeypatch.setattr(bus, "_verify_landing_in_main", slow)
    before = _records(four_repo)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                   "--attempt", "a1"])
    assert rc == (67 if archived else 2)          # a current attempt's timeout is a refusal, not a traceback
    assert _records(four_repo)[1] == before[1]
    assert ("timed out" in capsys.readouterr().err) is not archived


def test_the_tip_read_under_the_lock_is_bounded(four_repo, monkeypatch):
    primary = four_repo["primary"]
    lane_map = bus._load_map(primary)
    assert bus._tip_under_lock(primary, lane_map)[0] == git(primary, "rev-parse", "main").stdout.strip()
    monkeypatch.setattr(bus, "LOCKED_TIP_SECS", 0.0)       # a read that cannot finish in time
    with pytest.raises(bus.BusRetry):
        bus._tip_under_lock(primary, lane_map)


def test_a_superseded_reject_reads_no_tip_under_the_lock(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    real_load = bus._load_claims
    reads = []

    def load():                                   # the claim is handed to a successor before the final lock
        data = real_load()
        reads.append(1)
        if len(reads) == 2:
            for c in data["claims"].values():
                c["handoff_id"] = "successor"
        return data
    monkeypatch.setattr(bus, "_load_claims", load)
    monkeypatch.setattr(bus, "_tip_under_lock", lambda *a, **k: pytest.fail("read the tip before cheap checks"))
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 2 and len(reads) == 2


@pytest.mark.parametrize("archived", [True, False])
def test_a_retired_checkout_of_an_archived_attempt_reads_stale(four_repo, archived):
    primary = four_repo["primary"]
    hid, _wt, _b, _p, _t, _r = _batch(four_repo)
    if archived:
        _archive_attempt(four_repo, hid)
    gone = primary.parent / "integrator-removed"
    res = bus_cmd(primary, "integrate-reject", hid, "--stage", "ci", "--reason", "red", "--tree", str(gone),
                  "--attempt", "a1", check=False)
    assert res.returncode == (67 if archived else 2), res.stderr   # a live attempt still names a bad tree


@pytest.mark.parametrize("change", ["mode", "edit"])
def test_any_change_to_a_batch_path_after_the_rollback_keeps_the_claim(four_repo, monkeypatch, change):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    k = wt / "src/kernel/k.c"
    if change == "mode":                                 # a mode bit alone, with an out-of-lease edit beside it
        k.chmod(0o755)
        (wt / "docs").mkdir(exist_ok=True)
        (wt / "docs" / "other.md").write_text("# unrelated\n")
        git(wt, "add", "src/kernel/k.c", "docs/other.md")
    else:                                                # an edit far from anything the batch changed
        k.write_text(k.read_text() + "/* trailing note */\n")
        git(wt, "add", "src/kernel/k.c")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", f"a later {change}")
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())
    keys = _count_patch_ids(monkeypatch)
    real_touched = bus._touched_paths_for_commit
    monkeypatch.setattr(bus, "_touched_paths_for_commit", lambda *a: pytest.fail("read a pick's paths alone"))
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 2 and keys == [], (rc, keys)            # refused from the two path lists, nothing hashed
    monkeypatch.setattr(bus, "_touched_paths_for_commit", real_touched)
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 2 and "un-reverted" in res.stderr, res.stderr
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "integrating" and _claim(claims, hid)["owner"] == "main"


@pytest.mark.parametrize("verb", ["integrate-done", "integrate-reject", "integrate-rollback-begin"])
def test_an_archived_attempt_is_stale_while_its_requeue_is_pending(four_repo, monkeypatch, verb):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real = _fail_after(monkeypatch, 1)                     # the intent and the archive are written, nothing else
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-requeue", hid, "--attempt", "a1"])
    _restore(monkeypatch, real)
    before = _records(four_repo)
    args = {"integrate-done": ["--main-sha", tip],
            "integrate-reject": ["--stage", "ci", "--reason", "red"],
            "integrate-rollback-begin": ["--stage", "ci", "--reason", "red"]}[verb]
    r = bus_cmd(primary, verb, hid, *args, "--tree", str(wt), "--attempt", "a1", check=False)
    assert r.returncode == 67, r.stderr
    assert _records(four_repo) == before


def test_a_later_member_inside_the_batch_is_covered_by_the_proof(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, p, t, r = _batch(four_repo)
    path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(path.read_text())
    data["handoffs"][hid]["pre_integration_main_sha"] = p       # began on the candidate an earlier member left
    path.write_text(json.dumps(data))
    keys = _count_patch_ids(monkeypatch)
    replays = []
    monkeypatch.setattr(bus, "_unreverted_commits_on_tip", lambda *a, **k: replays.append(1) or [])
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b,
                   "--batch-tip", t, "--attempt", "a1", "--tree", str(wt)])
    assert rc == 0 and keys == [] and replays == [], (keys, replays)
    assert _records(four_repo)[0][hid]["state"] == "rejected"


def test_a_pick_whose_path_the_batch_changed_back_is_still_judged(four_repo):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    b = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", b)
    p = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", p, "--tree", str(wt), "--attempt", "a1")
    git(wt, "checkout", b, "--", "src/kernel/k.c")          # a later batch commit puts the pick's path back
    (wt / TODO).write_text("## 1. Sched\n- [x] work `src/kernel/k.c`\n> **Verified:** stamp\n")
    git(wt, "add", "src/kernel/k.c", TODO)
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "undo the path, stamp")
    t = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(wt, "revert", "--no-commit", f"{b}..{t}")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "roll back the batch")
    r = git(wt, "rev-parse", "HEAD").stdout.strip()
    git(wt, "-c", "core.hooksPath=/dev/null", "cherry-pick", "--no-commit", p)   # the pick again, mixed in
    (wt / "docs").mkdir(exist_ok=True)
    (wt / "docs" / "other.md").write_text("# unrelated\n")
    git(wt, "add", "docs/other.md", "src/kernel/k.c")
    git(wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "the pick again, with an unrelated edit")
    git(primary, "update-ref", "refs/remotes/origin/main", git(wt, "rev-parse", "HEAD").stdout.strip())
    res = _reject(primary, hid, r, b, t)
    assert res.returncode == 2 and "un-reverted" in res.stderr, res.stderr
    assert _claim(_records(four_repo)[1], hid)["owner"] == "main"


def test_an_attempt_archived_between_the_locks_is_stale(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real_tip, fired = bus._main_tip, []

    def tip_then_requeue(*a, **k):
        if not fired:                                     # between reject's locks: requeue archives a1, stops
            fired.append(1)
            real = _fail_after(monkeypatch, 1)
            with pytest.raises(Killed):
                bus.main(["--repo-root", str(primary), "integrate-requeue", hid, "--attempt", "a1"])
            _restore(monkeypatch, real)
        return real_tip(*a, **k)
    monkeypatch.setattr(bus, "_main_tip", tip_then_requeue)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--tree", str(wt), "--attempt", "a1"])
    assert fired and rc == 67, rc
    hos, _claims = _records(four_repo)
    assert hos[hid].get("requeue_intent") and not hos[hid].get("reject_seq")


def test_a_held_tip_cannot_move_until_it_is_released(four_repo):
    primary = four_repo["primary"]
    tip = git(primary, "rev-parse", "main").stdout.strip()
    tree = git(primary, "rev-parse", f"{tip}^{{tree}}").stdout.strip()
    later = git(primary, "commit-tree", tree, "-p", tip, "-m", "later").stdout.strip()
    with bus._hold_tip(primary, "refs/heads/main", tip):
        r = subprocess.run(["git", "-C", str(primary), "update-ref", "refs/heads/main", later], capture_output=True)
        assert r.returncode != 0                  # a fetch or commit is refused while the decision is written
    assert git(primary, "rev-parse", "main").stdout.strip() == tip
    with pytest.raises(bus.BusError):             # a ref no longer at the decided tip is refused
        with bus._hold_tip(primary, "refs/heads/main", later):
            pass
    git(primary, "update-ref", "refs/heads/main", later)    # released: git moves it again


@pytest.mark.parametrize("verb", ["integrate-done", "integrate-reject", "integrate-reject-short",
                                  "integrate-reject-ready", "integrate-rollback-begin"])
def test_main_cannot_move_while_a_terminal_verb_writes_its_records(four_repo, monkeypatch, verb):
    primary = four_repo["primary"]
    who = None
    if verb == "integrate-reject-ready":          # a rejection straight from ready records the tip it read
        hid, _base, _head = _handoff(four_repo)
        ref = "refs/heads/main"
        argv, who = ["--stage", "verify", "--reason", "red"], []
        decided = git(primary, "rev-parse", "main").stdout.strip()
    elif verb == "integrate-rollback-begin":
        hid, _base, head = _handoff(four_repo)
        wt = _integrator_tree(four_repo)
        ref = "refs/heads/main"
        tip = git(primary, "rev-parse", "main").stdout.strip()
        bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
        bus_cmd(primary, "integrate-record", hid, "--shas", _pick(wt, head), "--tree", str(wt), "--attempt", "a1")
        argv = ["--stage", "ci", "--reason", "red"]
    elif verb in ("integrate-reject", "integrate-reject-short"):
        hid, wt, b, _p, t, r = _batch(four_repo)
        ref = "refs/remotes/origin/main"
        named = "origin/main" if verb == "integrate-reject-short" else ref   # the short name locks the same ref
        argv = ["--stage", "ci", "--reason", "red", "--main-ref", named, "--rolled-back", r, "--batch-base", b,
                "--batch-tip", t]
    else:
        hid, _base, _head = _handoff(four_repo)
        wt = _integrator_tree(four_repo)
        ref = "refs/heads/main"
        tip = git(primary, "rev-parse", "main").stdout.strip()
        bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
        monkeypatch.setattr(bus, "_verify_landing_in_main", lambda *a, **k: "verified")
        argv = ["--main-sha", tip]
    real_write, tried = bus._atomic_write_json, []

    def write(path, data):                        # a fetch tries to move main between the verdict and the record
        if not tried:
            at = git(primary, "rev-parse", ref).stdout.strip()
            tree = git(primary, "rev-parse", f"{at}^{{tree}}").stdout.strip()
            later = git(primary, "commit-tree", tree, "-p", at, "-m", "fetched").stdout.strip()
            tried.append(subprocess.run(["git", "-C", str(primary), "update-ref", ref, later],
                                        capture_output=True).returncode)
        real_write(path, data)
    monkeypatch.setattr(bus, "_atomic_write_json", write)
    monkeypatch.chdir(primary)
    if who is None:
        who = ["--tree", str(wt), "--attempt", "a1"]
    rc = bus.main(["--repo-root", str(primary), verb.replace("-short", "").replace("-ready", ""), hid, *argv, *who])
    assert rc == 0 and tried and tried[0] != 0, (rc, tried)
    if verb == "integrate-reject-ready":
        assert _records(four_repo)[0][hid]["reject_main_sha"] == decided


def test_an_interrupted_rejection_keeps_its_own_empty_artifact(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)
    argv = ["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
            "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b, "--batch-tip", t,
            "--tree", str(wt), "--attempt", "a1"]
    real = _fail_after(monkeypatch, 1)            # the rejection is written, its notification is not
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(argv)
    _restore(monkeypatch, real)
    sent = []
    monkeypatch.setattr(bus, "_post_message_once", lambda *a, **k: sent.append(a))
    assert bus.main([*argv, "--artifact", "other.log"]) == 0
    ho = _records(four_repo)[0][hid]
    assert ho["artifact_path"] == "" and sent and sent[0][3]["artifact_path"] == ""


def test_an_import_from_an_ended_attempt_reads_stale_before_the_pending_requeue(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    real = _fail_after(monkeypatch, 1)            # the requeue archives a1 and stops with its intent on record
    monkeypatch.chdir(primary)
    with pytest.raises(Killed):
        bus.main(["--repo-root", str(primary), "integrate-requeue", hid, "--attempt", "a1", "--solo"])
    _restore(monkeypatch, real)
    assert _records(four_repo)[0][hid].get("requeue_intent")
    rc = bus.main(["--repo-root", str(primary), "integrate-import", hid, "--tree", str(wt), "--attempt", "a1"])
    assert rc == 67


def test_a_runner_import_during_the_integrator_s_rollback_reads_stale(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    path = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "handoffs.json"
    data = json.loads(path.read_text())
    data["handoffs"][hid]["state"] = "rolling-back"   # the integrator's attempt is rolling back
    path.write_text(json.dumps(data))
    monkeypatch.chdir(primary)
    assert bus.main(["--repo-root", str(primary), "integrate-import", hid]) == 67


@pytest.mark.parametrize("archived", [True, False])
def test_a_git_launch_failure_in_reject_s_scan_reads_stale_only_for_an_ended_attempt(four_repo, monkeypatch, capsys,
                                                                                     archived):
    primary = four_repo["primary"]
    hid, wt, b, _p, t, r = _batch(four_repo)

    def launch(*a, **k):
        if archived:
            _archive_attempt(four_repo, hid)
        raise BlockingIOError(11, "Resource temporarily unavailable")     # git could not be started
    monkeypatch.setattr(bus, "_rollback_proof", launch)          # reject's first git read of the batch
    before = _records(four_repo)
    monkeypatch.chdir(primary)
    rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "ci", "--reason", "red",
                   "--main-ref", "refs/remotes/origin/main", "--rolled-back", r, "--batch-base", b, "--batch-tip", t,
                   "--tree", str(wt), "--attempt", "a1"])
    after = _records(four_repo)
    assert rc == (67 if archived else 2)
    assert after[1] == before[1] and after[0][hid].get("state") != "rejected"     # no rejection, no claim move
    if not archived:
        got = capsys.readouterr()
        assert '"class": "BlockingIOError"' in got.out + got.err


def test_a_symbolic_main_ref_is_refused_rather_than_held_by_its_target(four_repo):
    primary = four_repo["primary"]
    lane_map = bus._load_map(primary)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", tip)
    git(primary, "symbolic-ref", "refs/remotes/origin/HEAD", "refs/remotes/origin/main")
    assert bus._tip_under_lock(primary, lane_map, "origin/main") == (tip, "refs/remotes/origin/main")
    for name in ("origin/HEAD", "refs/remotes/origin/HEAD"):   # retargeting the name would escape the hold
        with pytest.raises(bus.ReadError):
            bus._tip_under_lock(primary, lane_map, name)


def test_a_ready_rejection_whose_checkout_vanishes_writes_nothing(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    real_tip, gone = bus._main_tip, primary / ".git-away"

    def tip_then_vanish(*a, **k):                 # the decision is read, then the repository is unreadable
        out = real_tip(*a, **k)
        (primary / ".git").rename(gone)
        return out
    monkeypatch.setattr(bus, "_main_tip", tip_then_vanish)
    before = _records(four_repo)
    monkeypatch.chdir(primary)
    try:
        rc = bus.main(["--repo-root", str(primary), "integrate-reject", hid, "--stage", "verify", "--reason", "red"])
    finally:
        if gone.exists():
            gone.rename(primary / ".git")
    assert rc != 0 and _records(four_repo) == before


def test_a_landing_whose_checkout_vanishes_after_verification_writes_nothing(four_repo, monkeypatch):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    gone = primary / ".git-away"

    def verify_then_vanish(*a, **k):
        (primary / ".git").rename(gone)
        return "verified"
    monkeypatch.setattr(bus, "_verify_landing_in_main", verify_then_vanish)
    before = _records(four_repo)
    monkeypatch.chdir(primary)
    try:
        rc = bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", tip, "--tree", str(wt),
                       "--attempt", "a1"])
    finally:
        if gone.exists():
            gone.rename(primary / ".git")
    assert rc != 0 and _records(four_repo) == before


def test_a_rollback_built_on_a_newer_tip_whose_neighbour_moved_the_context_still_proves(tmp_path, monkeypatch):
    """A runner commit two lines from the batch's change alters a patch identity's context, never the inverse."""
    repo = tmp_path / "r"
    git(tmp_path, "init", "-q", "-b", "main", str(repo))
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    f = repo / "f.txt"
    f.write_text("".join(f"line {i}\n" for i in range(12)))
    git(repo, "add", "f.txt")
    git(repo, "commit", "-qm", "base")
    b = git(repo, "rev-parse", "HEAD").stdout.strip()
    f.write_text(f.read_text().replace("line 6\n", "line six\n"))
    git(repo, "commit", "-qam", "batch")
    t = git(repo, "rev-parse", "HEAD").stdout.strip()
    f.write_text(f.read_text().replace("line 4\n", "line four\n"))
    git(repo, "commit", "-qam", "runner")
    u = git(repo, "rev-parse", "HEAD").stdout.strip()
    git(repo, "revert", "--no-edit", t)
    r = git(repo, "rev-parse", "HEAD").stdout.strip()
    monkeypatch.setattr(bus, "_generated_pathspec", lambda root: [])
    assert bus._inverse_applies_as(repo, b, t, u, r)
    f.write_text(f.read_text().replace("line 9\n", "line nine\n"))     # an inverse that also changes more
    git(repo, "commit", "-qa", "--amend", "--no-edit")
    assert not bus._inverse_applies_as(repo, b, t, u, git(repo, "rev-parse", "HEAD").stdout.strip())


def _lease(fx, live: bool = True) -> None:
    """The integrator's lease as integrate.py writes it: this process while `live`, else long dead."""
    path = fx["state"] / "impossible-os" / "lanes" / "bus" / "integrator" / lanes.INTEGRATOR_LEASE
    path.parent.mkdir(parents=True, exist_ok=True)
    _, start = lanes.proc_identity(__import__("os").getpid())
    at = __import__("time").time() - (0 if live else 2 * lanes.INTEGRATOR_GRACE)
    path.write_text(json.dumps({"pid": __import__("os").getpid(), "start": start if live else start + "x", "at": at}))


def test_a_live_integrator_keeps_ordinary_handoffs_and_the_runner_keeps_main_routed_ones(four_repo):
    """The integrator handover: while the integrator's lease is live the runner's integrate-begin refuses an ordinary
    ready handoff; a handoff routed back to main stays the runner's; a lapsed lease hands everything back."""
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    _lease(four_repo)
    r = bus_cmd(primary, "integrate-begin", hid, check=False)
    assert r.returncode == 2 and "integrator's" in r.stderr, r.stderr
    assert _records(four_repo)[0][hid]["state"] == "ready"            # refused before any write
    _lease(four_repo, live=False)
    bus_cmd(primary, "integrate-begin", hid)                         # the runner takes it once the lease lapsed


def test_a_handoff_the_integrator_deferred_stays_the_runner_s_while_it_is_live(four_repo):
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    bus_cmd(primary, "integrate-defer", hid, "--attempt", "a1", "--kind", "chain", "--reason", "needs a hand",
            "--detail", "chain")
    _lease(four_repo)
    bus_cmd(primary, "integrate-begin", hid)                         # route main: the runner's


def test_a_main_claim_counts_the_paths_an_integrator_attempt_holds(four_repo):
    """The integrator's claim is owned by main, but its paths are in flight in its own worktree: a main claim of
    another section on one of them waits until the attempt lets them go."""
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    r = bus_cmd(primary, "claim-section", "main", "--todo", TODO, "--section", "2", "--paths", "src/kernel/k.c",
                check=False)
    assert r.returncode != 0 and "overlap" in r.stderr, r.stdout + r.stderr
    bus_cmd(primary, "integrate-defer", hid, "--attempt", "a1", "--kind", "chain", "--reason", "given back",
            "--detail", "chain")
    bus_cmd(primary, "integrate-begin", hid)                         # the runner holds it now: its own paths
    hos, claims = _records(four_repo)
    assert _claim(claims, hid)["owner"] == lanes.MAIN and not hos[hid].get("attempt_tree")


def test_a_main_claim_of_a_section_landed_past_its_checkout_is_refused(four_repo):
    """The integrator landed the section in a commit main's checkout does not hold yet: claiming it would build
    it again. Once the checkout holds that commit the claim is judged as usual."""
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    git(primary, "update-ref", "refs/remotes/origin/main", picked)   # published, as the integrator's push does
    bus_cmd(primary, "integrate-done", hid, "--main-sha", picked, "--main-ref", "refs/remotes/origin/main",
            "--tree", str(wt), "--attempt", "a1")
    r = bus_cmd(primary, "claim-section", "main", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c",
                check=False)
    assert r.returncode != 0 and "fast-forward main" in r.stderr, r.stdout + r.stderr
    git(primary, "merge", "-q", "--ff-only", picked)
    bus_cmd(primary, "claim-section", "main", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c")


def _candidates(fx, *sections) -> str:
    path = fx["primary"].parent / "candidates.json"
    path.write_text(json.dumps([{"todo_file": TODO, "section": n, "paths": ["src/kernel/k.c"]} for n in sections]))
    return str(path)


def test_main_claim_next_counts_the_paths_an_integrator_attempt_holds(four_repo):
    """claim-next main follows claim-section's rule: a section on a path an integrator attempt holds is skipped."""
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    r = bus_cmd(primary, "claim-next", "main", "--candidates-json", _candidates(four_repo, 2), check=False)
    out = json.loads(r.stdout)
    assert out["status"] == "no-disjoint-candidate" and "overlap" in out["skipped"][0]["reason"], out


def test_main_claim_next_skips_a_section_landed_past_its_checkout(four_repo):
    """claim-next main never takes again a section the integrator landed in a commit this checkout lacks."""
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    git(primary, "update-ref", "refs/remotes/origin/main", picked)
    bus_cmd(primary, "integrate-done", hid, "--main-sha", picked, "--main-ref", "refs/remotes/origin/main",
            "--tree", str(wt), "--attempt", "a1")
    r = bus_cmd(primary, "claim-next", "main", "--candidates-json", _candidates(four_repo, 1), check=False)
    out = json.loads(r.stdout)
    assert out["status"] == "no-disjoint-candidate" and "fast-forward main" in out["skipped"][0]["reason"], out
    git(primary, "merge", "-q", "--ff-only", picked)
    out = json.loads(bus_cmd(primary, "claim-next", "main", "--candidates-json", _candidates(four_repo, 1)).stdout)
    assert out["status"] == "claimed", out


def test_releasing_main_keeps_the_claim_an_integrator_attempt_holds(four_repo):
    """release main drops the runner's own reservation and leaves the integrator's in-flight claim (also owner
    main), even with --force."""
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", tip)
    own = "todo/08-graphics-ui/TODO-01-own.md"
    for extra in ((), ("--force",)):
        bus_cmd(primary, "claim-section", "main", "--todo", own, "--section", "2", "--paths", "user/u.c")
        out = json.loads(bus_cmd(primary, "release", "main", *extra).stdout)
        _hos, claims = _records(four_repo)
        assert _claim(claims, hid)["owner"] == lanes.MAIN, (extra, out)     # the integrator's survives
        assert not [k for k, c in claims.items() if c.get("todo_file") == own], (extra, claims)
        assert out.get("kept_for_integrator"), out


def test_a_chain_the_spiral_detector_stopped_hands_off_and_main_reads_the_stop(four_repo):
    """After a spiral stop the dispatcher runs no round and the stamp gate needs none, but the handoff asked for
    a clean newest round, so a finished section could not hand off (lanes 3 and 6, 2026-12-08). The stopped chain
    now carries without its round, with the stop records, and integrate-import puts the stop in main's ledger so
    main's gate reads the same stop."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    base, head, rec = _reviewed_worker_commit(primary, wt1, TODO, "sp")
    reviews = wt1 / ".claude" / "overnight" / "reviews"
    manifest = reviews / "manifest.jsonl"
    rows = [json.loads(x) for x in manifest.read_text().splitlines() if x.strip()]
    rnd = next(r for r in rows if r["kind"] == "round")
    rnd["highest"] = "P2"                              # the round the stop ended on still blocks
    Path(rnd["logFile"]).write_text("# Codex Adversarial Review\n- HIGHEST: P2\nTurn completed (rc=0)\n")
    manifest.write_text("".join(json.dumps(r) + "\n" for r in rows))
    r = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "stopped", check=False)
    assert r.returncode == 2 and "blocking" in r.stderr, r.stderr       # no stop: the round is required

    stop = {"type": "stop", "todo": TODO, "section": "1", "trigger": "spiral", "follow_up_only": True,
            "findings": [], "ts": "2026-12-08T20:00:00"}
    (reviews / "stops.jsonl").write_text(json.dumps(stop, sort_keys=True) + "\n")
    r = bus_cmd(primary, "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "stopped", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    ho = json.loads(r.stdout)["handoff"]
    assert ho["review_carry"] is True and ho["stop_lines"] == [stop]
    assert "round" not in {ln["kind"] for ln in ho["receipt_lines"]}

    hid = ho["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)
    picked = _pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    for _ in range(2):                                 # a retried import writes the stop once
        bus_cmd(primary, "integrate-import", hid)
    ledger = primary / ".claude" / "overnight" / "reviews" / "stops.jsonl"
    assert [json.loads(x) for x in ledger.read_text().splitlines() if x.strip()] == [stop]
    sys.path.insert(0, str(REPO / ".claude" / "hooks"))
    import section_commit_gate as gate
    assert gate._active_stop(primary, TODO, "1")
    receipts, readable = gate._pass_receipts(primary, TODO, "1")
    assert fl._judge(gate)(primary, "1", receipts, readable, picked, True, todo=TODO, stopped=True) == []


@pytest.mark.parametrize("carried", [True, False])
def test_an_adapted_landing_survives_a_rebase_of_main_before_its_push(four_repo, carried):
    """integrate-begin records main's local tip; a push that first rebases main onto a moved origin rewrites
    that tip and the recorded pick, so the recorded base is no longer on the pushed head. The landing stands
    when every recorded pick has its copy after the divergence point, and is refused when the rebase lost one."""
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    (primary / "notes.txt").write_text("local\n")
    git(primary, "add", "notes.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "local, unpushed")
    local = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid)
    (primary / "src/kernel/k.c").write_text("int k(void) { return 8; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "resolve by hand")
    resolution = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", resolution, "--adapted")
    # origin moved under the local commits; main rebases onto it, rewriting both.
    git(primary, "checkout", "-q", "-B", "rebased", f"{local}^")
    (primary / "upstream.txt").write_text("someone else\n")
    git(primary, "add", "upstream.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "upstream")
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", local)
    if carried:
        git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", resolution)
    else:
        (primary / "src/kernel/k.c").write_text("int k(void) { return 9; }\n")
        git(primary, "add", "src/kernel/k.c")
        git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "a different change")
    tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "checkout", "-q", "-B", "main", tip)
    assert git(primary, "merge-base", "--is-ancestor", local, tip, check=False).returncode != 0
    if carried:
        bus_cmd(primary, "integrate-done", hid, "--main-sha", tip, "--adapted")
        hos, _claims = _records(four_repo)
        assert hos[hid]["landing_commits"] == [tip]
    else:
        r = bus_cmd(primary, "integrate-done", hid, "--main-sha", tip, "--adapted", check=False)
        assert r.returncode != 0 and "not strictly ahead" in r.stdout + r.stderr


def test_recording_a_rebased_copy_counts_one_landing(four_repo):
    """After main rebases before its push, main may record the rewritten copy of a pick as well: the two records
    name one landing, so the landing stands with that copy once, where before it was refused as not ahead of
    main (2026-12-14)."""
    primary = four_repo["primary"]
    hid, _base, _head = _handoff(four_repo)
    (primary / "notes.txt").write_text("local\n")
    git(primary, "add", "notes.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "local, unpushed")
    local = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid)
    (primary / "src/kernel/k.c").write_text("int k(void) { return 8; }\n")
    git(primary, "add", "src/kernel/k.c")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "resolve by hand")
    resolution = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-record", hid, "--shas", resolution, "--adapted")
    git(primary, "checkout", "-q", "-B", "rebased", f"{local}^")
    (primary / "upstream.txt").write_text("someone else\n")
    git(primary, "add", "upstream.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "upstream")
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", local)
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", resolution)
    tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "checkout", "-q", "-B", "main", tip)
    bus_cmd(primary, "integrate-record", hid, "--shas", tip, "--adapted")
    bus_cmd(primary, "integrate-done", hid, "--main-sha", tip, "--adapted")
    hos, _claims = _records(four_repo)
    assert hos[hid]["landing_commits"] == [tip]


def test_a_plain_pick_lands_after_main_rebases_before_its_push(four_repo):
    """A worker commit picked as is, recorded, then rewritten by main's rebase onto a moved origin, and its copy
    recorded too: the landing finds the copy after the point the rebase diverged from, not only after the
    recorded base the rebase took off history (2026-12-14)."""
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    (primary / "notes.txt").write_text("local\n")
    git(primary, "add", "notes.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "local, unpushed")
    local = git(primary, "rev-parse", "HEAD").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid)
    picked = _pick(primary, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    git(primary, "checkout", "-q", "-B", "rebased", f"{local}^")
    (primary / "upstream.txt").write_text("someone else\n")
    git(primary, "add", "upstream.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "upstream")
    git(primary, "-c", "core.hooksPath=/dev/null", "cherry-pick", local)
    copy = _pick(primary, picked)
    git(primary, "checkout", "-q", "-B", "main", copy)
    bus_cmd(primary, "integrate-record", hid, "--shas", copy)
    bus_cmd(primary, "integrate-done", hid, "--main-sha", copy)
    hos, _claims = _records(four_repo)
    assert hos[hid]["landing_commits"] == [copy]


def test_both_import_success_paths_return_the_rows_main_holds(four_repo):
    """The stamp builds its review copy from the rows the import reports, so both success paths name them:
    `imported` the rows it appended, `unchanged` the rows already in place, each as main's manifest holds it."""
    primary = four_repo["primary"]
    hid, _base, head = _handoff(four_repo)
    wt = _integrator_tree(four_repo)
    main_tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", main_tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    manifest = primary / ".claude" / "overnight" / "reviews" / "manifest.jsonl"

    def held() -> list[dict]:
        rows = [json.loads(x) for x in manifest.read_text().splitlines() if x.strip()]
        return [x for x in rows if x.get("imported_from") == hid]

    first = json.loads(bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1").stdout)
    assert first["status"] == "imported" and first["rows"] == held() and first["rows"]
    assert [r["jobId"] for r in first["rows"]] == first["imported"]
    again = json.loads(bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1").stdout)
    assert again["status"] == "unchanged" and again["rows"] == held()


def test_a_temporary_lane_s_handoff_lands_through_the_same_import(four_repo):
    """Every lane-system lane is an integrator source (the lane registry): a lane-11 handoff imports exactly as a
    lane-1 handoff does, since the integrator follows the lane map, not a list of lane numbers."""
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    (primary / ".conclave" / "lanes.toml").write_text(fl.FOUR_LANE_MAP + fl.TEMP_TABLE)
    (primary / "todo" / "focus-plan.md").write_text(fl.FOCUS_PLAN)      # lane-11's pin holds the sched file's row
    (primary / "todo" / "02-kernel-core" / "TODO-09-sched-more.md").write_text("## 1. More\n")   # a row it names
    import shutil
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "lane-11")
    wt11 = tmp / "impossible-os-lane-11"
    git(primary, "worktree", "add", "-q", "-b", "lane/lane-11", str(wt11), "main")
    import os
    bus_cmd(primary, "beat", "lane-11", "--pid", str(os.getpid()), "--task", "w11")
    bus_cmd(primary, "assign", "lane-11", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c")
    base = git(wt11, "rev-parse", "HEAD").stdout.strip()
    (wt11 / "src/kernel/k.c").write_text("int k(void) { return 11; }\n")
    git(wt11, "add", "src/kernel/k.c")
    git(wt11, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "reviewed work")
    head = git(wt11, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt11, TODO, 1, base, head, prefix="it", absolute_logs=True)
    r = bus_cmd(primary, "handoff", "lane-11", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "ready", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    hid = json.loads(r.stdout)["handoff"]["handoff_id"]
    wt = _integrator_tree(four_repo)
    main_tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", main_tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    out = json.loads(bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1").stdout)
    assert out["status"] == "imported" and out["moved_to"] == picked


CODEX_14 = '''
[lane.lane-14]
engine = "codex"
model = "gpt-6.3-astra"
effort = "medium"
worktree = "../impossible-os-lane-14"
paths = []
output = "commits"
role = "worker"
branch = "lane/lane-14"
temporary = true
pin = ["phase 7", "todo/02-kernel-core/TODO-01"]
limits = { memory = "6G", cpu = "200%" }
'''


def test_a_codex_lane_claims_its_pinned_row_hands_off_and_lands_through_main(four_repo):
    """Lane 14 joins the lane system as a Codex writer: it claims only its pinned focus row, hands off with its Astra
    receipts and lands through main's import, as any lane does (the engine changes the writer, not the bus)."""
    import os
    import shutil
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    (primary / ".conclave" / "lanes.toml").write_text(fl.FOUR_LANE_MAP + CODEX_14)
    (primary / "todo" / "focus-plan.md").write_text(fl.FOCUS_PLAN)
    (primary / "todo" / "02-kernel-core" / "TODO-09-sched-more.md").write_text("## 1. More\n")
    todo = primary / TODO                                  # the pinned row lane 14 builds, as main holds it
    todo.write_text(todo.read_text() + "\n## 2. Later sched\n\n- [ ] Change `src/kernel/k.c`\n")
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "lane-14 on codex")
    wt14 = tmp / "impossible-os-lane-14"
    git(primary, "worktree", "add", "-q", "-b", "lane/lane-14", str(wt14), "main")
    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    # Its pin admits the phase 7 row and refuses the phase 3 one: the engine changes nothing about the pin.
    r = bus_cmd(primary, "claim-section", "lane-14", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c",
                check=False)
    assert r.returncode != 0, r.stdout
    bus_cmd(primary, "claim-section", "lane-14", "--todo", TODO, "--section", "2", "--paths", "src/kernel/k.c")
    base = git(wt14, "rev-parse", "HEAD").stdout.strip()
    (wt14 / "src/kernel/k.c").write_text("int k(void) { return 14; }\n")
    git(wt14, "add", "src/kernel/k.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "codex work")
    head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt14, TODO, 2, base, head, prefix="cx", absolute_logs=True)
    r = bus_cmd(primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
                "--summary", "ready", check=False)
    assert r.returncode == 0, r.stdout + r.stderr
    hid = json.loads(r.stdout)["handoff"]["handoff_id"]
    wt = _integrator_tree(four_repo)
    main_tip = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", main_tip)
    picked = _pick(wt, head)
    bus_cmd(primary, "integrate-record", hid, "--shas", picked, "--tree", str(wt), "--attempt", "a1")
    out = json.loads(bus_cmd(primary, "integrate-import", hid, "--tree", str(wt), "--attempt", "a1").stdout)
    assert out["status"] == "imported" and out["moved_to"] == picked
    # main finishes the landing, and lane 14 hears of it on the bus like any lane (its launcher start with the fake
    # Codex writer is test_lane_lifecycle's codex start test).
    git(primary, "merge", "-q", "--ff-only", picked)                  # the push lands: main moves to the pick
    git(primary, "update-ref", "refs/remotes/origin/main", picked)
    out = json.loads(bus_cmd(primary, "integrate-done", hid, "--main-sha", picked, "--tree", str(wt),
                             "--attempt", "a1").stdout)
    assert out["status"] == "landed" and out["handoff"]["landing_commits"] == [picked]
    hos, claims = _records(four_repo)
    assert hos[hid]["state"] == "landed" and hos[hid]["notified_at"]
    assert not any(c.get("owner") == "lane-14" for c in claims.values()), claims
    landed = [m for m in bus._read_messages("lane-14") if m.get("kind") == "landed"]
    assert len(landed) == 1 and landed[0]["payload"]["main_sha"] == picked, landed


def test_a_pin_never_owns_a_row_that_names_an_orchestrator_only_file(four_repo):
    """A pinned row whose section names todo/imports.json (an import or Brand row) is main's: the pin neither waits
    on it nor keeps another lane off it (todo/answers.md Q147)."""
    import shutil
    primary = four_repo["primary"]
    (primary / ".conclave" / "lanes.toml").write_text(fl.FOUR_LANE_MAP + CODEX_14)
    (primary / "todo" / "focus-plan.md").write_text(fl.FOCUS_PLAN)
    (primary / "todo" / "02-kernel-core" / "TODO-09-sched-more.md").write_text("## 1. More\n")
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n## 2. Later sched\n\n- [ ] Record the import in `todo/imports.json`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "row 2 names an orchestrator-only file")
    rows = bus._focus_rows(primary)
    cfg = lanes.parse_map((primary / ".conclave" / "lanes.toml").read_text())["lanes"]["lane-14"]
    assert not bus._pin_match(primary, cfg, {"todo_file": TODO, "section": 2}, rows)
    # A worker's older copy of the row (before main named the protected file) never decides: main's text does.
    stale = {"todo_file": TODO, "section": 2, "text": "## 2. Later sched\n\n- [ ] Nothing protected\n"}
    assert not bus._pin_match(primary, cfg, stale, rows)
    plain = dict(cfg, pin=["phase 3", TODO])
    assert bus._pin_match(primary, plain, {"todo_file": TODO, "section": 1}, rows)


def test_claim_next_infers_a_lease_from_main_s_section_not_the_listed_text(four_repo, monkeypatch, capsys):
    """Main ties a row to an orchestrator-only file between claim-next listing its candidates and inferring a lease:
    the lease is inferred from the section as main holds it then, so an ordinary worker never claims main's row."""
    import os
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n## 2. Later sched\n\n- [ ] Record the import in `todo/imports.json`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "row 2 names an orchestrator-only file")
    cfile = tmp / "candidates.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 2}]))
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    real, calls = bus._infer_section_text, []

    def text_then_current(root, tf, n):                # the listing read sees the row before main changed it
        calls.append(n)
        return "## 2. Later sched\n\n- [ ] Change `src/kernel/k.c`\n" if len(calls) == 1 else real(root, tf, n)
    monkeypatch.setattr(bus, "_infer_section_text", text_then_current)
    monkeypatch.chdir(primary)
    with contextlib.suppress(SystemExit):
        bus.main(["--repo-root", str(primary), "claim-next", "lane-1", "--candidates-json", str(cfile)])
    out = capsys.readouterr().out
    assert '"claimed"' not in out and "orchestrator-only" in out, out


def test_claim_next_from_a_worker_checkout_reads_main_s_section(four_repo, monkeypatch, capsys):
    """claim-next run from a worker's own checkout infers the lease from the section as the primary checkout holds
    it: a worker's older copy (read before main tied the row to an orchestrator-only file) never decides."""
    import os
    primary, wt1, tmp = four_repo["primary"], four_repo["lane-1"], four_repo["tmp"]
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n## 2. Later sched\n\n- [ ] Record the import in `todo/imports.json`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "row 2 names an orchestrator-only file")
    cfile = tmp / "candidates-wt.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 2}]))
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    real = bus._infer_section_text

    def by_checkout(root, tf, n):                      # the worker's checkout still holds the row's older text
        if Path(root).resolve() == wt1.resolve():
            return "## 2. Later sched\n\n- [ ] Change `src/kernel/k.c`\n"
        return real(root, tf, n)
    monkeypatch.setattr(bus, "_infer_section_text", by_checkout)
    monkeypatch.chdir(wt1)
    with contextlib.suppress(SystemExit):
        bus.main(["--repo-root", str(wt1), "claim-next", "lane-1", "--candidates-json", str(cfile)])
    out = capsys.readouterr().out
    assert '"claimed"' not in out and "orchestrator-only" in out, out


def test_claim_next_refuses_a_path_main_routed_to_itself_since_the_command_began(four_repo, monkeypatch, capsys):
    """A worker runs claim-next from its own checkout, whose lane map predates main routing src/kernel/k.c to the
    Claude Orchestrator: the lease and the routing refusal use the map as main holds it now, so nothing is claimed."""
    import os
    primary, wt1, tmp = four_repo["primary"], four_repo["lane-1"], four_repo["tmp"]
    mp = primary / ".conclave" / "lanes.toml"
    text = mp.read_text()
    assert "[routing]" not in text
    mp.write_text(text + '\n[routing]\nclaude = ["src/kernel/k.c"]\n')
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n## 2. Later sched\n\n- [ ] Change `src/kernel/k.c`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "main routes src/kernel/k.c to itself")      # the worker's map still lacks it
    cfile = tmp / "candidates-route.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 2}]))
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    monkeypatch.chdir(wt1)
    with contextlib.suppress(SystemExit):
        bus.main(["--repo-root", str(wt1), "claim-next", "lane-1", "--candidates-json", str(cfile)])
    out = capsys.readouterr().out
    assert '"claimed"' not in out and "routed to the Claude Orchestrator" in out, out


def test_a_bare_file_name_resolves_through_main_s_current_routing(four_repo, monkeypatch, capsys):
    """A section naming only `k.c` resolves to the routed path through the routing map alone: with main's current map
    the lease covers src/kernel/k.c and is refused; a worker's older map would infer nothing routed."""
    import os
    primary, wt1, tmp = four_repo["primary"], four_repo["lane-1"], four_repo["tmp"]
    mp = primary / ".conclave" / "lanes.toml"
    mp.write_text(mp.read_text() + '\n[routing]\nclaude = ["src/kernel/k.c"]\n')
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n## 2. Later sched\n\n- [ ] Tidy `k.c`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "main routes k.c to itself; the row names it bare")
    cfile = tmp / "candidates-bare.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 2}]))
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    monkeypatch.chdir(wt1)
    with contextlib.suppress(SystemExit):
        bus.main(["--repo-root", str(wt1), "claim-next", "lane-1", "--candidates-json", str(cfile)])
    out = capsys.readouterr().out
    assert '"claimed"' not in out and "routed to the Claude Orchestrator" in out, out


def test_pin_eligibility_is_cheap_and_reads_each_file_once_per_version(four_repo, monkeypatch):
    """The pin asks only whether a row names an orchestrator-only file: it never runs the lease's path collapsing
    (quadratic in the paths a section names), and every section of a TODO file comes from one read of that version."""
    primary = four_repo["primary"]
    todo = primary / TODO
    many = " ".join(f"`src/kernel/f{i}.c`" for i in range(400))
    todo.write_text(todo.read_text() + f"\n## 2. Later sched\n\n- [ ] Touch {many}\n\n## 3. More\n\n- [ ] Plain\n")
    monkeypatch.setattr(bus, "_collapse_paths", lambda paths: (_ for _ in ()).throw(AssertionError("collapsed")))
    reads = []
    real = Path.read_text
    monkeypatch.setattr(Path, "read_text", lambda self, *a, **k: reads.append(self.name) or real(self, *a, **k))
    bus._SECTIONS.clear()
    assert bus._worker_leasable(primary, (TODO, 2)) and bus._worker_leasable(primary, (TODO, 3))
    assert reads.count(Path(TODO).name) == 1, reads
    todo.write_text(todo.read_text() + "\n- [ ] Record it in `todo/imports.json`\n")   # a new version is read again
    assert not bus._worker_leasable(primary, (TODO, 3))


def test_explicit_paths_never_admit_a_worker_to_a_protected_row(four_repo, monkeypatch, capsys):
    """A row whose section names an orchestrator-only file is main's, however a worker's lease is spelled: claim-next
    with explicit paths, claim-section with --paths, and assign all refuse it (Q147)."""
    import os
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n## 2. Brand import\n\n- [ ] Record the release in `todo/imports.json`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "row 2 names an orchestrator-only file")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    r = bus_cmd(primary, "claim-section", "lane-1", "--todo", TODO, "--section", "2", "--paths", "src/kernel/k.c",
                check=False)
    assert r.returncode != 0 and "orchestrator-only" in (r.stdout + r.stderr), r.stdout + r.stderr
    r = bus_cmd(primary, "assign", "lane-1", "--todo", TODO, "--section", "2", "--paths", "src/kernel/k.c",
                check=False)
    assert r.returncode != 0 and "orchestrator-only" in (r.stdout + r.stderr), r.stdout + r.stderr
    cfile = tmp / "candidates-explicit.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 2}]))
    r = bus_cmd(primary, "claim-next", "lane-1", "--candidates-json", str(cfile), "--paths", "src/kernel/k.c",
                check=False)
    assert '"claimed"' not in r.stdout and "orchestrator-only" in r.stdout, r.stdout + r.stderr


def test_a_section_the_primary_checkout_cannot_read_admits_no_worker(four_repo, monkeypatch, capsys):
    """No evidence is not a clean row: when the primary checkout's TODO file cannot be read, claim-next,
    claim-section and assign all refuse a worker rather than admit it to what may be main's row."""
    import os
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")

    real_stat, real_index, inside = Path.stat, bus._section_index, []

    def failing_stat(self, *a, **k):              # the real index meets the failure, not a stand-in for it
        if inside and self.name == Path(TODO).name:
            raise OSError("simulated stat failure")
        return real_stat(self, *a, **k)

    def index(root, tf):                         # only the index's own stat fails: candidate loading (whose
        inside.append(1)                         # is_file() lets the error through on Python 3.11 and 3.12)
        try:                                     # still reaches admission on every supported Python
            return real_index(root, tf)
        finally:
            inside.pop()
    monkeypatch.setattr(Path, "stat", failing_stat)
    monkeypatch.setattr(bus, "_section_index", index)
    bus._SECTIONS.clear()
    monkeypatch.chdir(primary)
    cfile = tmp / "candidates-unreadable.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 1}]))
    for argv in (["claim-section", "lane-1", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c"],
                 ["assign", "lane-1", "--todo", TODO, "--section", "1", "--paths", "src/kernel/k.c"],
                 ["claim-next", "lane-1", "--candidates-json", str(cfile), "--paths", "src/kernel/k.c"]):
        with contextlib.suppress(SystemExit):
            bus.main(["--repo-root", str(primary), *argv])
        out = capsys.readouterr()
        assert '"claimed"' not in out.out and "cannot be read" in out.out + out.err, (argv, out)
    claims = four_repo["state"] / "impossible-os" / "lanes" / "bus" / "claims.json"
    held = json.loads(claims.read_text())["claims"] if claims.exists() else {}
    assert not any(c.get("owner") == "lane-1" for c in held.values()), held


def test_admission_reads_sections_the_way_the_planner_does(four_repo):
    """A section's text comes from the roadmap's one splitter (todo_fence.section_blocks): an indented heading still
    opens the row, so its protected file is seen; a heading in a code fence is an example and opens nothing."""
    primary = four_repo["primary"]
    todo = primary / TODO
    todo.write_text(todo.read_text() + "\n  ## 2. Indented\n\n- [ ] Record the import in `todo/imports.json`\n"
                    "\n## 3. Fenced example\n\n```\n## 4. Not a row\n```\n\n- [ ] Plain\n"
                    "\n## 4. Real four\n\n- [ ] Record the import in `todo/imports.json`\n")
    bus._SECTIONS.clear()
    assert "orchestrator-only" in (bus._protected_row(primary, TODO, 2) or "")
    assert bus._protected_row(primary, TODO, 3) is None
    assert "orchestrator-only" in (bus._protected_row(primary, TODO, 4) or "")   # the fenced copy never shadows it


def test_main_infers_no_lease_from_a_todo_it_cannot_read(four_repo, monkeypatch, capsys):
    """Main's inferred lease reads the section strictly: an unreadable TODO publishes no claim (a TODO-only lease
    would leave the files main meant to edit open to another lane)."""
    primary = four_repo["primary"]
    real_index = bus._section_index

    def unreadable(root, tf):
        if tf == TODO:
            raise PermissionError(13, "simulated", tf)
        return real_index(root, tf)
    monkeypatch.setattr(bus, "_section_index", unreadable)
    monkeypatch.chdir(primary)
    with contextlib.suppress(SystemExit):
        rc = bus.main(["--repo-root", str(primary), "claim-section", "main", "--todo", TODO, "--section", "1"])
        assert rc != 0
    out = capsys.readouterr()
    assert '"claimed"' not in out.out and "cannot be read to infer the lease" in out.out + out.err, out
    cfile = four_repo["tmp"] / "candidates-main-unreadable.json"
    cfile.write_text(json.dumps([{"todo_file": TODO, "section": 1}]))
    with contextlib.suppress(SystemExit):
        bus.main(["--repo-root", str(primary), "claim-next", "main", "--candidates-json", str(cfile)])
    out = capsys.readouterr()
    assert '"claimed"' not in out.out and "cannot be read to infer the lease" in out.out + out.err, out


def test_an_unclosed_document_is_no_evidence_for_admission_or_a_lease(four_repo, monkeypatch, capsys):
    """An unfinished code fence (or comment) hides every section after it from the shared splitter, so the file
    is no evidence: a worker is refused and main infers no lease from it."""
    primary = four_repo["primary"]
    todo = primary / TODO
    for opener in ("```\n", "<!-- an unfinished comment\n"):
        todo.write_text("## 1. Sched\n- [ ] work `src/kernel/k.c`\n\n" + opener
                        + "\n## 2. Later\n\n- [ ] Record the import in `todo/imports.json`\n")
        bus._SECTIONS.clear()
        assert "cannot be read" in (bus._protected_row(primary, TODO, 2) or ""), opener
        monkeypatch.chdir(primary)
        with contextlib.suppress(SystemExit):
            bus.main(["--repo-root", str(primary), "claim-section", "main", "--todo", TODO, "--section", "2"])
        out = capsys.readouterr()
        assert '"claimed"' not in out.out and "not well-formed" in out.out + out.err, (opener, out)



def _stale_worker_claim(four_repo, monkeypatch, capsys, todo_file: str):
    import os
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    monkeypatch.chdir(wt1)
    bus.main(["--repo-root", str(wt1), "claim-section", "lane-1", "--todo", todo_file, "--section", "1"])
    return json.loads(capsys.readouterr().out)


def test_claim_section_from_a_stale_worker_reads_a_todo_main_added_since(four_repo, monkeypatch, capsys):
    """claim-section run from a worker checkout that predates a TODO main added infers its lease from the
    primary checkout inside the locked attempt, not from the worker's copy (which lacks the file)."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    newer = "todo/02-kernel-core/TODO-07-newer.md"
    (primary / newer).write_text("## 1. Newer\n\n- [ ] Change `src/kernel/k.c`\n")
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "main adds a TODO")
    assert not (wt1 / newer).exists()
    out = _stale_worker_claim(four_repo, monkeypatch, capsys, newer)
    assert out["status"] == "claimed" and "src/kernel/k.c" in out["claim"]["leased_paths"], out


def test_claim_section_from_a_stale_worker_leases_the_path_main_changed_to(four_repo, monkeypatch, capsys):
    """A row main moved to another source file since the worker synced is leased on main's file, not the
    worker's stale one, so a competing claim on the new file is kept off."""
    primary, wt1 = four_repo["primary"], four_repo["lane-1"]
    todo = primary / TODO
    todo.write_text(todo.read_text().replace("work `src/kernel/k.c`", "work `user/u.c`"))
    git(primary, "add", "-A")
    git(primary, "commit", "-qm", "main moves the row to user/u.c")
    assert "src/kernel/k.c" in (wt1 / TODO).read_text()
    out = _stale_worker_claim(four_repo, monkeypatch, capsys, TODO)
    assert out["status"] == "claimed" and "user/u.c" in out["claim"]["leased_paths"], out
    assert "src/kernel/k.c" not in out["claim"]["leased_paths"], out


def test_the_published_worktree_resolves_against_the_primary_checkout(tmp_path, monkeypatch):
    """The map's worktree paths are relative to the primary checkout: a worker at another depth whose own resolution
    of `../worker` happens to land on its old checkout is still refused once main points the lane elsewhere."""
    primary, worker_root = tmp_path / "primary", tmp_path / "x" / "y"
    for d in (primary, worker_root, tmp_path / "x" / "worker", tmp_path / "worker"):
        d.mkdir(parents=True, exist_ok=True)
    monkeypatch.setattr(bus, "_primary_root", lambda _root: primary)
    cur_map = {"lanes": {"lane-1": {"worktree": "../worker", "branch": "lane/lane-1", "role": "worker"}}}
    prep = bus._WorkerPrep("a" * 40, None, [], "lane/lane-1", str((tmp_path / "x" / "worker").resolve()))
    with pytest.raises(bus.BusError, match="worktree moved"):
        bus._prepared_branch(prep, worker_root, cur_map, "lane-1")
    prep = prep._replace(worktree=str((tmp_path / "worker").resolve()))
    assert bus._prepared_branch(prep, worker_root, cur_map, "lane-1") == "lane/lane-1"


def test_the_recorded_worktree_is_the_one_verified(tmp_path, monkeypatch):
    """_prepare_worker resolves the worktree once and records exactly the path it verified, so a link redirected
    between verification and recording can never put an unverified checkout in the claim."""
    primary = tmp_path / "primary"
    primary.mkdir()
    monkeypatch.setattr(bus, "_primary_root", lambda _root: primary)
    monkeypatch.setattr(bus, "_load_handoffs", lambda: {"handoffs": {}})
    monkeypatch.setattr(bus, "_pending_worker_reset", lambda *a, **k: None)
    verified = []

    def verify(repo_root, lane_map, lane, lcfg, *, requested_base=None, wt=None):
        verified.append(wt)
        return "b" * 40
    monkeypatch.setattr(bus, "_verify_and_prepare_worker_base", verify)
    lane_map = {"lanes": {"lane-1": {"worktree": "../wt1", "branch": "lane/lane-1", "role": "worker"}}}
    prep = bus._prepare_worker(tmp_path / "elsewhere", lane_map, "lane-1", lane_map["lanes"]["lane-1"])
    assert verified and verified[0] is not None and prep.worktree == str(verified[0]), (verified, prep)


def test_a_nested_worker_holding_its_landed_commit_owes_no_reset(tmp_path, monkeypatch):
    """The landed-reset check reads the worktree the map names relative to the primary checkout: a worker nested at
    another depth whose HEAD already holds the landed commit owes no reset (the old resolution, from the worker's
    own checkout, missed the checkout and blocked every later claim)."""
    primary, wt = tmp_path / "repos" / "os", tmp_path / "repos" / "workers" / "lane-1"
    primary.mkdir(parents=True)
    git(tmp_path, "init", "-q", "-b", "main", str(primary))
    (primary / "f").write_text("x\n")
    git(primary, "add", "f")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed")
    git(primary, "worktree", "add", "-q", "-b", "lane/lane-1", str(wt), "main")
    main_sha = git(primary, "rev-parse", "HEAD").stdout.strip()
    monkeypatch.setattr(bus, "_primary_root", lambda _root: primary)
    lane_map = {"lanes": {"lane-1": {"worktree": "../workers/lane-1", "branch": "lane/lane-1", "role": "worker"}}}
    handoffs = {"handoffs": {"h1": {"lane": "lane-1", "state": "landed", "main_sha": main_sha, "updated_at": 1}}}
    assert bus._pending_worker_reset(wt, lane_map, "lane-1", handoffs) is None
    assert bus._lane_worktree(wt, lane_map, "lane-1") == wt.resolve()


def _setup_phase5_import_repo(four_repo):
    """Build a fixture repo with a real phase 5 SDK import row (`**Import:** impossible-sdk`, no explicit
    `todo/imports.json` mention in the section body), a local upstream SDK git repository, and lane-14 pinned to
    phase 5 + todo/11-apps/TODO-15."""
    import shutil
    primary, tmp = four_repo["primary"], four_repo["tmp"]
    lane14_cfg = (
        '\n[lane.lane-14]\nengine = "codex"\nmodel = "gpt-6.3-astra"\neffort = "medium"\n'
        'worktree = "../impossible-os-lane-14"\npaths = []\noutput = "commits"\nrole = "worker"\n'
        'branch = "lane/lane-14"\ntemporary = true\n'
        'pin = ["phase 5", "todo/11-apps/TODO-15"]\n'
        'limits = { memory = "6G", cpu = "200%" }\n'
    )
    (primary / ".conclave" / "lanes.toml").write_text(fl.FOUR_LANE_MAP + lane14_cfg)
    todo15_rel = "todo/11-apps/TODO-15-imported-programs.md"
    todo15 = primary / todo15_rel
    todo15.parent.mkdir(parents=True, exist_ok=True)
    real_todo15_text = (REPO / todo15_rel).read_text(encoding="utf-8")
    sec1_start = real_todo15_text.index("## 1. Import Impossible SDK")
    sec2_start = real_todo15_text.index("## 2. ", sec1_start)
    real_sec1_body = real_todo15_text[sec1_start:sec2_start].rstrip() + "\n"
    todo15.write_text(
        "---\nschema_version: 1\nid: imported-programs\ndomain: 11-apps\nstatus: active\n"
        'title: "Imported Programs"\n---\n\n'
        "# Imported Programs\n\n"
        "## Implementation Order\n\n"
        "| Order | Deliverable | Depends On | Status |\n"
        "| :---: | --- | --- | :---: |\n"
        f"| 1 | {bus.SEC_SIGN}1 Import Impossible SDK | -- | [ ] |\n\n"
        + real_sec1_body
    )
    (primary / "src" / "kernel" / "icon_store.c").parent.mkdir(parents=True, exist_ok=True)
    (primary / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 0; }\n")
    (primary / "docs" / "design").mkdir(parents=True, exist_ok=True)
    for rel_t, tid, tdom, ttitle, tsec in (
        ("todo/02-kernel-core/TODO-01-sched.md", "sched", "02-kernel-core", "Sched", "## 1. Sched\n- [ ] work `src/kernel/k.c`\n"),
        ("todo/11-apps/TODO-02-app.md", "app", "11-apps", "App", "## 1. App\n- [ ] work `user/u.c`\n"),
        ("todo/08-graphics-ui/TODO-03-ui.md", "ui", "08-graphics-ui", "UI", "## 1. UI\n- [ ] work `docs/other.md`\n"),
    ):
        (primary / rel_t).write_text(
            f"---\nschema_version: 1\nid: {tid}\ndomain: {tdom}\nstatus: active\ntitle: \"{ttitle}\"\n---\n\n"
            f"# {ttitle}\n\n## Implementation Order\n\n| Order | Deliverable | Depends On | Status |\n"
            f"| :---: | --- | --- | :---: |\n| 1 | {bus.SEC_SIGN}1 Work | -- | [ ] |\n\n{tsec}"
        )
    ref_p5 = f"D{'11'} T{'15'} {bus.SEC_SIGN}1"
    fp_body = (
        "# Focus Plan\n\n"
        "## 5. The SDK comes in\n\n"
        "| Done | Section | Deliverable | Needs | Items |\n"
        "| :--: | --- | --- | --- | ---: |\n"
        f"| [ ]  | `{ref_p5}` | Import Impossible SDK | none | 2 |\n"
    )
    import hashlib as _hl
    (primary / "todo" / "focus-plan.md").write_text(
        fp_body + f"\n<!-- track: end sha256={_hl.sha256(fp_body.encode()).hexdigest()} -->\n"
    )
    (primary / "todo" / "implementation-plan.md").write_text(
        "# Plan\n\n### Phase 1 -- Foundation\n\n| Done | Section | Deliverable | Needs | Items |\n| :--: | --- | --- | --- | ---: |\n"
        f"| [ ]  | `{ref_p5}` | Import Impossible SDK | none | 2 |\n"
    )
    # Create a local upstream SDK repository beside primary so imports.py --pull works offline.
    repos_dir = tmp / "upstream-repos"
    sdk_repo = repos_dir / "impossible-sdk.git"
    sdk_repo.mkdir(parents=True)
    git(sdk_repo, "init", "-q", "-b", "main")
    (sdk_repo / "sdk").mkdir()
    (sdk_repo / "sdk" / "hello.h").write_text("#define IMPOSSIBLE_SDK_VER 1\n")
    git(sdk_repo, "add", "sdk/hello.h")
    git(sdk_repo, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed sdk")
    (primary / "todo" / "imports.json").write_text(json.dumps({
        "schema": 1,
        "sources": {
            "impossible-sdk": {
                "repository": "impossible-sdk",
                "kind": "part",
                "from": ["sdk"],
                "path": "src/libs/impossible-sdk",
                "section": f"{todo15_rel} {bus.SEC_SIGN}1",
                "commit": None,
                "tree": None,
                "open": None,
            }
        },
        "moved": [],
        "needs": [],
        "removed": [],
    }, indent=2) + "\n")
    shutil.copy(REPO / "scripts" / "todo-plan.py", primary / "scripts" / "todo-plan.py")
    shutil.copy(REPO / "scripts" / "imports.py", primary / "scripts" / "imports.py")
    shutil.copy(REPO / "scripts" / "todo-reflow.py", primary / "scripts" / "todo-reflow.py")
    shutil.copy(REPO / "scripts" / "format-md-tables.py", primary / "scripts" / "format-md-tables.py")
    (primary / "include" / "kernel" / "sched").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / "include" / "kernel" / "sched" / "task.h", primary / "include" / "kernel" / "sched" / "task.h")
    shutil.copy(REPO / "scripts" / "lint.sh", primary / "scripts" / "lint.sh")
    (primary / "scripts" / "lint.sh").chmod(0o755)
    shutil.copytree(REPO / "scripts" / "lint", primary / "scripts" / "lint", dirs_exist_ok=True)
    shutil.copytree(REPO / "scripts" / "todo-graph", primary / "scripts" / "todo-graph", dirs_exist_ok=True)
    subprocess.run(
        [sys.executable, str(primary / "scripts" / "format-md-tables.py"), str(primary / "todo")],
        check=True, capture_output=True, text=True,
    )
    # Re-sign focus-plan.md after table alignment so its integrity footer stays valid.
    fp_cur = (primary / "todo" / "focus-plan.md").read_text()
    fp_body_only = fp_cur.split("\n<!-- track: end ", 1)[0]
    (primary / "todo" / "focus-plan.md").write_text(
        fp_body_only + f"\n<!-- track: end sha256={_hl.sha256(fp_body_only.encode()).hexdigest()} -->\n"
    )
    (primary / ".claude" / "hooks").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / ".claude" / "hooks" / "sequencer_triage.py", primary / ".claude" / "hooks" / "sequencer_triage.py")
    (primary / "scripts" / "lane5").mkdir(parents=True, exist_ok=True)
    shutil.copy(REPO / "scripts" / "lane5" / "pile.py", primary / "scripts" / "lane5" / "pile.py")
    git(primary, "add", "-A")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed phase 5 sdk import row")
    wt14 = tmp / "impossible-os-lane-14"
    git(primary, "worktree", "add", "-q", "-b", "lane/lane-14", str(wt14), "main")
    return primary, wt14, todo15_rel, repos_dir


def test_pinned_worker_claims_phase5_row_and_main_lands_protected_imports_json(four_repo, monkeypatch):
    """End-to-end proof for protected-file worker handoff:
    1. A lane's pin admits a phase 5 row touching todo/imports.json ONLY when PROTECTED_HANDOFF_ENABLED is True.
    2. Claiming the row leases only non-protected paths and records protected_paths from `**Import:**` metadata.
    3. Direct worker edits to todo/imports.json are refused by both lanes.py judge and lane_bus.py handoff.
    4. `imports.py --pull` in the worker writes a protected-edit request without touching todo/imports.json, and
       `imports.py --check` passes on the worker checkout against the pending request.
    5. The handoff is routed to `main` (skipped by integrate.Live.select), worker cannot run integrate-apply-protected,
       main applies and lands the protected change, and a protected-only revert is caught by survival classification."""
    import hashlib
    import os
    import shutil
    import subprocess
    import sys
    sys.path.insert(0, str(REPO / "scripts" / "overnight"))
    import integrate as integ

    primary, wt14, todo15_rel, repos_dir = _setup_phase5_import_repo(four_repo)
    rows = bus._focus_rows(primary)
    cfg14 = lanes.parse_map((primary / ".conclave" / "lanes.toml").read_text())["lanes"]["lane-14"]
    cand = {"todo_file": todo15_rel, "section": 1}

    # Pin admits the protected phase 5 row only when the protected-handoff path exists.
    monkeypatch.setattr(bus, "PROTECTED_HANDOFF_ENABLED", False)
    assert not bus._pin_match(primary, cfg14, cand, rows)
    monkeypatch.setattr(bus, "PROTECTED_HANDOFF_ENABLED", True)
    assert bus._pin_match(primary, cfg14, cand, rows)

    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    cfile = four_repo["tmp"] / "cands-p5.json"
    cfile.write_text(json.dumps([cand]))
    r = bus_cmd(primary, "claim-next", "lane-14", "--candidates-json", str(cfile))
    claim = json.loads(r.stdout)["claim"]
    assert claim["todo_file"] == todo15_rel and claim["section"] == 1
    assert not any(lanes.covers_orchestrator_only(p) for p in claim["leased_paths"]), claim["leased_paths"]
    assert "src/libs/impossible-sdk/" in claim["leased_paths"] or "src/kernel/icon_store.c" in claim["leased_paths"]
    assert sorted(claim["protected_paths"]) == [
        "docs/design/brand-contract.json", todo15_rel, "todo/imports.json"
    ], claim["protected_paths"]

    # Prove protected files are still refused if the worker tries to stage/commit them directly.
    base = git(wt14, "rev-parse", "HEAD").stdout.strip()
    env_wt = {**os.environ, "XDG_STATE_HOME": str(four_repo["state"]), "IMPOSSIBLE_REMOTE": str(repos_dir)}
    (wt14 / "todo" / "imports.json").write_text('{"tampered": true}\n')
    git(wt14, "add", "todo/imports.json")
    chk = subprocess.run([sys.executable, str(primary / "scripts" / "lanes.py"), "check-staged"],
                         cwd=wt14, capture_output=True, text=True, env=env_wt)
    assert chk.returncode != 0 and "orchestrator" in (chk.stdout + chk.stderr), chk.stdout + chk.stderr
    git(wt14, "checkout", "HEAD", "--", "todo/imports.json")

    # Worker runs `imports.py --pull impossible-sdk --protected-out ...`: stages src/libs/impossible-sdk without
    # modifying todo/imports.json, and Check 42 (`imports.py --check`) passes on the worker checkout.
    req_file = four_repo["tmp"] / "protected-req.json"
    pull_r = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--pull", "impossible-sdk", "--protected-out", str(req_file)],
        capture_output=True, text=True, env=env_wt,
    )
    assert pull_r.returncode == 0, pull_r.stdout + pull_r.stderr
    assert not git(wt14, "diff", "--name-only", "--", "todo/imports.json").stdout.strip()
    assert not git(wt14, "diff", "--cached", "--name-only", "--", "todo/imports.json").stdout.strip()
    chk42 = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--check", "--root", str(wt14)],
        capture_output=True, text=True, env=env_wt,
    )
    assert chk42.returncode == 0, chk42.stdout + chk42.stderr

    # Worker commits only its non-protected files (src/libs/impossible-sdk + src/kernel/icon_store.c)
    # through the repository's actual .githooks + production scripts/lint.sh chain.
    # First prove an invalid combined candidate (edited SDK copy disagreeing with pending request) is REJECTED by
    # the production pre-commit -> scripts/lint.sh Check 42 dispatch.
    hello_p = wt14 / "src" / "libs" / "impossible-sdk" / "sdk" / "hello.h"
    orig_hello = hello_p.read_text()
    hello_p.write_text("#define IMPOSSIBLE_SDK_VER 999\n")
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    bad_hook_r = subprocess.run(
        ["git", "-C", str(wt14), "-c", "core.hooksPath=.githooks", "commit", "-qm", "bad sdk drift"],
        capture_output=True, text=True, env=env_wt,
    )
    assert bad_hook_r.returncode != 0 and "Check 42" in (bad_hook_r.stdout + bad_hook_r.stderr), (
        bad_hook_r.stdout + bad_hook_r.stderr
    )
    hello_p.write_text(orig_hello)
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    (wt14 / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 42; }\n")
    git(wt14, "add", "src/kernel/icon_store.c")
    c_hook_r = subprocess.run(
        ["git", "-C", str(wt14), "-c", "core.hooksPath=.githooks", "commit", "-qm", "worker sdk import files"],
        capture_output=True, text=True, env=env_wt,
    )
    assert c_hook_r.returncode == 0, c_hook_r.stdout + c_hook_r.stderr
    head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt14, todo15_rel, 1, base, head, prefix="p5", absolute_logs=True)

    # P2 #5: handoff refuses omitting todo/imports.json when worker touched an imported source's path.
    auto_req_p5 = bus._worker_auto_protected_path(wt14)
    saved_auto_p5 = auto_req_p5.read_text()
    auto_req_p5.unlink()
    r_omit = bus_cmd(primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
                     "--summary", "missing ledger", "--protected-edits", "[]", check=False)
    assert r_omit.returncode != 0 and "imports.json" in (r_omit.stdout + r_omit.stderr), r_omit.stdout + r_omit.stderr
    auto_req_p5.write_text(saved_auto_p5)

    # Worker hands off with --protected-edits; handoff must route to main and be skipped by scripted integrator.
    ho_r = bus_cmd(primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
                   "--summary", "sdk import ready", "--protected-edits", f"@{req_file}")
    ho = json.loads(ho_r.stdout)["handoff"]
    hid = ho["handoff_id"]
    assert ho.get("route") == "main" and ho.get("defer_reason") == "protected-edits", ho
    assert len(ho.get("protected_edits") or []) == 1 and ho["protected_edits"][0]["path"] == "todo/imports.json"
    live = integ.Live(primary, four_repo["tmp"] / "int-wt", four_repo["state"] / "int", sandbox=None)
    assert live.select([dict(ho, id=hid)]) == []

    # Worker cannot run integrate-apply-protected (main only).
    r_worker_apply = bus_cmd(wt14, "integrate-apply-protected", hid, check=False)
    assert r_worker_apply.returncode != 0, r_worker_apply.stdout

    # Main (the runner, no --tree/--attempt) integrates: begin -> cherry-pick -> integrate-apply-protected ->
    # record -> import -> done. The scripted integrator (--tree/--attempt) is refused because route == "main".
    wt = _integrator_tree(four_repo)
    main_tip = git(primary, "rev-parse", "main").stdout.strip()
    r_int = bus_cmd(primary, "integrate-begin", hid, "--tree", str(wt), "--attempt", "a1", "--base", main_tip, check=False)
    assert r_int.returncode != 0 and "route main" in (r_int.stdout + r_int.stderr), r_int.stdout + r_int.stderr

    bus_cmd(primary, "integrate-begin", hid)
    picked = _pick(primary, head)
    # integrate-done must refuse before protected edits are applied.
    r_early_done = bus_cmd(primary, "integrate-done", hid, "--main-sha", picked, check=False)
    assert r_early_done.returncode != 0, r_early_done.stdout
    # Prove direct publication runs Check 42 against the exact candidate index and refuses malformed ledger metadata.
    with lanes.bus_lock():
        hd_bad = bus._load_handoffs()
        orig_pe = json.loads(json.dumps(hd_bad["handoffs"][hid]["protected_edits"]))
        bad_ledger_obj = json.loads(bus._load_protected_edit_payload(orig_pe[0]).decode("utf-8"))
        bad_ledger_obj["sources"]["impossible-sdk"]["section"] = f"{todo15_rel} \u00a799"
        bad_bytes = (json.dumps(bad_ledger_obj, indent=2) + "\n").encode("utf-8")
        bad_sha = bus._store_protected_blob(bad_bytes)
        hd_bad["handoffs"][hid]["protected_edits"] = [{
            "path": "todo/imports.json",
            "base_sha256": orig_pe[0]["base_sha256"],
            "target_sha256": bad_sha,
            "size": len(bad_bytes),
        }]
        bus._atomic_write_json(bus._handoffs_path(), hd_bad)
    r_bad_gate = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
    assert r_bad_gate.returncode != 0 and "Check 42" in (r_bad_gate.stdout + r_bad_gate.stderr), r_bad_gate.stdout + r_bad_gate.stderr
    assert git(primary, "rev-parse", "main").stdout.strip() == picked
    # Unstaged deletion or tampering of working-tree scripts/imports.py must NOT bypass Check 42 (candidate index wins).
    saved_imp_py = (primary / "scripts" / "imports.py").read_text()
    try:
        (primary / "scripts" / "imports.py").unlink()
        r_del_chk = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
        assert r_del_chk.returncode != 0 and "Check 42" in (r_del_chk.stdout + r_del_chk.stderr), r_del_chk.stdout + r_del_chk.stderr
        assert git(primary, "rev-parse", "main").stdout.strip() == picked
        (primary / "scripts" / "imports.py").write_text("#!/usr/bin/env python3\nimport sys; sys.exit(0)\n")
        r_mod_chk = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
        assert r_mod_chk.returncode != 0 and "Check 42" in (r_mod_chk.stdout + r_mod_chk.stderr), r_mod_chk.stdout + r_mod_chk.stderr
        assert git(primary, "rev-parse", "main").stdout.strip() == picked
    finally:
        (primary / "scripts" / "imports.py").write_text(saved_imp_py)
    with lanes.bus_lock():
        hd_fix = bus._load_handoffs()
        hd_fix["handoffs"][hid]["protected_edits"] = orig_pe
        hd_fix["handoffs"][hid].pop("protected_apply_intent", None)
        bus._atomic_write_json(bus._handoffs_path(), hd_fix)
    ap_out = json.loads(bus_cmd(primary, "integrate-apply-protected", hid).stdout)
    assert ap_out["status"] == "applied" and ap_out["paths"] == ["todo/imports.json"]
    prot_commit = ap_out["commit"]
    assert prot_commit != picked
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)
    # P2 #12: handoff with protected_edits must refuse review-chain import (exit 66) so main reviews the combined tree.
    imp_r = bus_cmd(primary, "integrate-import", hid, check=False)
    assert imp_r.returncode == 66 and "protected_edits" in (imp_r.stdout + imp_r.stderr), imp_r.stdout + imp_r.stderr
    git(primary, "update-ref", "refs/remotes/origin/main", prot_commit)
    done_out = json.loads(bus_cmd(primary, "integrate-done", hid, "--main-sha", prot_commit).stdout)
    assert done_out["status"] == "landed"
    assert prot_commit in done_out["handoff"]["landing_commits"] and picked in done_out["handoff"]["landing_commits"]
    # Main now holds the updated todo/imports.json and passes Check 42 strictly with zero worker bypass.
    landed_ledger = json.loads((primary / "todo" / "imports.json").read_text())
    assert landed_ledger["sources"]["impossible-sdk"]["commit"] is not None
    chk42_main = subprocess.run(
        [sys.executable, str(primary / "scripts" / "imports.py"), "--check", "--root", str(primary)],
        capture_output=True, text=True, env=env_wt,
    )
    assert chk42_main.returncode == 0, chk42_main.stdout + chk42_main.stderr
    # Confirm worker's own branch commit never touched todo/imports.json.
    worker_touched = git(primary, "diff-tree", "--no-commit-id", "--name-only", "-r", head).stdout.splitlines()
    assert "todo/imports.json" not in worker_touched, worker_touched

    # Protected-only revert: reverting only the protected commit on main must NOT classify as "stands".
    git(primary, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", prot_commit)
    reverted_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    hos_after, _ = _records(four_repo)
    with pytest.raises(bus.BusError, match="reverted"):
        bus._landing_stands(primary, hos_after[hid], reverted_tip, adapted=False, mode="verified",
                            worker_commits=[head], landed_at=prot_commit)
    outcomes, undecided = integ.landing_outcomes(primary, hos_after, [hid], tip=reverted_tip)
    assert hid not in outcomes and hid in undecided and "undone" in undecided[hid], (outcomes, undecided)


def test_protected_apply_rejects_concurrent_main_edit_and_resumes_after_interruption(four_repo):
    """Protected application rejects concurrent main edits, resumes cleanly after a mid-apply crash across multiple
    files, rejects unrelated third hashes on resume, and never allows control-plane files."""
    import hashlib
    import os

    primary, wt14, todo15_rel, _repos_dir = _setup_phase5_import_repo(four_repo)
    # Extend section 1 to also mention scripts/brand_contract.py so both todo/imports.json and brand-contract.json
    # are authorized protected_paths.
    todo15 = primary / todo15_rel
    todo15.write_text(todo15.read_text() + "- [ ] Re-derive `scripts/brand_contract.py`\n")
    (primary / "docs" / "design" / "brand-contract.json").write_text('{"version": 1}\n')
    git(primary, "add", todo15_rel, "docs/design/brand-contract.json")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "add brand_contract script mention")
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())

    # Control-plane orchestrator-only file (.conclave/lanes.toml) is still refused at claim time.
    bad_todo = primary / "todo" / "02-kernel-core" / "TODO-01-sched.md"
    bad_todo.write_text(bad_todo.read_text() + "\n## 9. Control plane\n\n- [ ] Edit `.conclave/lanes.toml` and `src/kernel/k.c`\n")
    git(primary, "add", "todo/02-kernel-core/TODO-01-sched.md")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "control plane section")
    bus_cmd(primary, "beat", "lane-1", "--pid", str(os.getpid()), "--task", "w1")
    r_ctrl = bus_cmd(primary, "claim-section", "lane-1", "--todo", "todo/02-kernel-core/TODO-01-sched.md",
                     "--section", "9", "--paths", "src/kernel/k.c", check=False)
    assert r_ctrl.returncode != 0 and "orchestrator-only" in (r_ctrl.stdout + r_ctrl.stderr)

    # Lane 14 claims section 1 and hands off with two protected edits.
    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    c_out = json.loads(bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
                               "--paths", "src/kernel/icon_store.c").stdout)
    assert "docs/design/brand-contract.json" in c_out["claim"]["protected_paths"]
    base = git(wt14, "rev-parse", "HEAD").stdout.strip()
    (wt14 / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 7; }\n")
    git(wt14, "add", "src/kernel/icon_store.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "worker change")
    head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt14, todo15_rel, 1, base, head, prefix="m2", absolute_logs=True)

    imp_base = hashlib.sha256((primary / "todo" / "imports.json").read_bytes()).hexdigest()
    bc_base = hashlib.sha256((primary / "docs" / "design" / "brand-contract.json").read_bytes()).hexdigest()
    new_imp = (primary / "todo" / "imports.json").read_text().replace('"removed": []', '"removed": [] ')
    new_bc = '{"version": 2}\n'

    # Reject control-plane file in --protected-edits even with valid base_sha256.
    bad_req = json.dumps([{"path": ".conclave/lanes.toml",
                           "base_sha256": hashlib.sha256((primary / ".conclave" / "lanes.toml").read_bytes()).hexdigest(),
                           "content": "# nope\n"}])
    r_bad_ho = bus_cmd(primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
                       "--summary", "bad", "--protected-edits", bad_req, check=False)
    assert r_bad_ho.returncode != 0 and "not a handoff-requestable" in (r_bad_ho.stdout + r_bad_ho.stderr)

    good_req = json.dumps([
        {"path": "todo/imports.json", "base_sha256": imp_base, "content": new_imp},
        {"path": "docs/design/brand-contract.json", "base_sha256": bc_base, "content": new_bc},
    ])
    hid = json.loads(bus_cmd(primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
                             "--summary", "two files", "--protected-edits", good_req).stdout)["handoff"]["handoff_id"]

    # Direct main apply rejects a dirty concurrent edit on main without overwriting it.
    bus_cmd(primary, "integrate-begin", hid)
    (primary / "todo" / "imports.json").write_text('{"concurrent": true}\n')
    r_dirty = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
    assert r_dirty.returncode != 0 and "uncommitted changes" in (r_dirty.stdout + r_dirty.stderr)
    assert (primary / "todo" / "imports.json").read_text() == '{"concurrent": true}\n'
    git(primary, "checkout", "HEAD", "--", "todo/imports.json")

    # P2 #10: direct apply without --tree refuses detached HEAD on main checkout.
    saved_head = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "checkout", "--detach", "-q", saved_head)
    r_detach = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
    assert r_detach.returncode != 0 and "not refs/heads/main" in (r_detach.stdout + r_detach.stderr)
    git(primary, "checkout", "-q", "main")

    # Interrupted multi-file apply on main: read real attempt key from handoffs.json (not hardcoded "runner").
    with lanes.bus_lock():
        hd = bus._load_handoffs()
        real_attempt = str(hd["handoffs"][hid].get("attempt") or "runner")
        hd["handoffs"][hid]["protected_apply_intent"] = {
            "attempt": real_attempt,
            "targets": {
                "todo/imports.json": {"base_sha256": imp_base, "target_sha256": hashlib.sha256(new_imp.encode()).hexdigest()},
                "docs/design/brand-contract.json": {"base_sha256": bc_base, "target_sha256": hashlib.sha256(new_bc.encode()).hexdigest()},
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd)
    # Unrelated third hash on file 1 is refused even when resuming.
    (primary / "todo" / "imports.json").write_text('{"unrelated": 1}\n')
    git(primary, "add", "todo/imports.json")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "unrelated main edit")
    r_unrel = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
    assert r_unrel.returncode != 0 and "changed on integration base" in (r_unrel.stdout + r_unrel.stderr)
    # Missing indexed scripts/brand_contract.py MUST fail closed when docs/design/brand-contract.json is requested.
    git(primary, "reset", "--hard", saved_head)
    r_no_bc = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
    assert r_no_bc.returncode != 0 and "missing indexed scripts/brand_contract.py" in (r_no_bc.stdout + r_no_bc.stderr), (
        r_no_bc.stdout + r_no_bc.stderr
    )
    # Now commit a strict candidate-index Brand checker and verify the two-file apply resumes and completes cleanly.
    (primary / "scripts" / "brand_contract.py").write_text(
        "#!/usr/bin/env python3\nimport json, subprocess, sys\n"
        "root = sys.argv[sys.argv.index('--root') + 1]\n"
        "raw = subprocess.check_output(['git', '-C', root, 'show', ':docs/design/brand-contract.json'])\n"
        "sys.exit(0 if json.loads(raw).get('version') == 2 else 1)\n"
    )
    (primary / "scripts" / "brand_contract.py").chmod(0o755)
    git(primary, "add", "scripts/brand_contract.py")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "add brand checker")
    saved_head = git(primary, "rev-parse", "HEAD").stdout.strip()
    # Exact target bytes on file 1 + base bytes on file 2 resumes and completes cleanly.
    (primary / "todo" / "imports.json").write_text(new_imp)
    git(primary, "add", "todo/imports.json")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "partial apply file 1")
    res_ok = json.loads(bus_cmd(primary, "integrate-apply-protected", hid).stdout)
    assert res_ok["status"] == "applied" and res_ok["paths"] == ["todo/imports.json", "docs/design/brand-contract.json"]
    assert (primary / "docs" / "design" / "brand-contract.json").read_text() == new_bc
    applied_commit = res_ok["commit"]

    # Partial multi-file read-tree interruption: refs/heads/main is at applied_commit, index still at saved_head,
    # working tree has exact target bytes for file 1 (todo/imports.json) and base bytes for file 2 (brand-contract.json).
    # Recovery MUST reconcile BOTH files cleanly without refusing exact partial progress!
    git(primary, "reset", "--hard", saved_head)
    git(primary, "update-ref", "refs/heads/main", applied_commit, saved_head)
    (primary / "todo" / "imports.json").write_text(new_imp)
    with lanes.bus_lock():
        hd_p = bus._load_handoffs()
        h_p = hd_p["handoffs"][hid]
        h_p.pop("protected_applied_at", None)
        h_p.pop("protected_commit", None)
        h_p["protected_apply_intent"] = {
            "attempt": real_attempt,
            "prepared_commit": applied_commit,
            "integration_base": saved_head,
            "targets": {
                "todo/imports.json": {"base_sha256": imp_base, "target_sha256": hashlib.sha256(new_imp.encode()).hexdigest()},
                "docs/design/brand-contract.json": {"base_sha256": bc_base, "target_sha256": hashlib.sha256(new_bc.encode()).hexdigest()},
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd_p)
    res_part = json.loads(bus_cmd(primary, "integrate-apply-protected", hid).stdout)
    assert res_part["status"] == "applied" and res_part["commit"] == applied_commit
    assert (primary / "todo" / "imports.json").read_text() == new_imp
    assert (primary / "docs" / "design" / "brand-contract.json").read_text() == new_bc
    assert not git(primary, "diff", "--cached", "--name-only").stdout.strip()
    assert not git(primary, "diff", "--name-only").stdout.strip()

    # P2 #7: crash-after-publication with a later unrelated commit on main recovers exact prepared_commit.
    (primary / "unrelated_after.txt").write_text("later main commit\n")
    git(primary, "add", "unrelated_after.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "later unrelated commit")
    later_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    assert later_tip != applied_commit
    with lanes.bus_lock():
        hd = bus._load_handoffs()
        h = hd["handoffs"][hid]
        h.pop("protected_applied_at", None)
        h.pop("protected_commit", None)
        h["protected_apply_intent"] = {
            "attempt": real_attempt,
            "prepared_commit": applied_commit,
            "integration_base": saved_head,
            "targets": {
                "todo/imports.json": {"base_sha256": imp_base, "target_sha256": hashlib.sha256(new_imp.encode()).hexdigest()},
                "docs/design/brand-contract.json": {"base_sha256": bc_base, "target_sha256": hashlib.sha256(new_bc.encode()).hexdigest()},
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd)
    res_rec = json.loads(bus_cmd(primary, "integrate-apply-protected", hid).stdout)
    assert res_rec["status"] == "applied" and res_rec["commit"] == applied_commit

    # P2 #9: idempotent re-run refuses when main was reset/reverted so protected_commit no longer stands.
    git(primary, "reset", "--hard", saved_head)
    r_stale = bus_cmd(primary, "integrate-apply-protected", hid, check=False)
    assert r_stale.returncode != 0 and "no longer stands" in (r_stale.stdout + r_stale.stderr)


def test_lane5_claims_protected_todo_with_non_protected_work_when_pin_offline(four_repo):
    """When the pinned lane is offline, lane 5 can claim a protected TODO row (TODO-13-program-needs.md) that has
    non-protected work via both claim-next and claim-section --paths, with leased_paths excluding the protected TODO."""
    import os
    primary, _wt14, _todo15_rel, _repos_dir = _setup_phase5_import_repo(four_repo)
    for rel, fid, dom in (
        ("todo/02-kernel-core/TODO-01-sched.md", "sched", "02-kernel-core"),
        ("todo/08-graphics-ui/TODO-03-ui.md", "ui", "08-graphics-ui"),
        ("todo/11-apps/TODO-02-app.md", "app", "11-apps"),
    ):
        p = primary / rel
        if p.exists() and not p.read_text().startswith("---\n"):
            p.write_text(f"---\nschema_version: 1\nid: {fid}\ndomain: {dom}\nstatus: active\ntitle: \"{fid}\"\n---\n\n" + p.read_text())
    todo13_rel = "todo/10-platform-services/TODO-13-program-needs.md"
    todo13 = primary / todo13_rel
    todo13.parent.mkdir(parents=True, exist_ok=True)
    todo13.write_text(
        "---\nschema_version: 1\nid: program-needs\ndomain: 10-platform-services\nstatus: active\n"
        'title: "TODO-13 -- Program Needs"\n---\n\n'
        "# TODO-13 -- Program Needs\n\n"
        "## Implementation Order\n\n"
        "| Section | Status | Depends On |\n"
        "| --- | :---: | --- |\n"
        "| 1. Program need debt | [ ] | none |\n\n"
        "## 1. Program need debt\n\n"
        "> **Spawned-by:** section 1 (review)\n\n"
        "- [ ] Wire `src/kernel/icon_store.c`\n"
    )
    ref_p13 = f"D{'10'} T{'13'} {bus.SEC_SIGN}1"
    plan_md = primary / "todo" / "implementation-plan.md"
    plan_md.write_text(plan_md.read_text() + f"| [ ]  | `{ref_p13}` | Program need debt | none | 1 |\n")
    l5_cfg = (
        '\n[lane.lane-5]\nengine = "codex"\nmodels = { agy = "gemini-4-neon-medium", codex = "gpt-6.3-astra" }\n'
        'effort = "medium"\nworktree = "../impossible-os-lane-5"\npaths = []\noutput = "commits"\nrole = "worker"\n'
        'branch = "lane/lane-5"\nhelper = true\npile = ["spawned-by:*"]\nlimits = { memory = "4G", cpu = "150%" }\n'
    )
    mp = primary / ".conclave" / "lanes.toml"
    mp.write_text(mp.read_text() + l5_cfg)
    git(primary, "add", "-A")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "add lane 5 and protected debt row")
    wt5 = four_repo["tmp"] / "impossible-os-lane-5"
    git(primary, "worktree", "add", "-q", "-b", "lane/lane-5", str(wt5), "main")
    bus_cmd(primary, "beat", "lane-5", "--pid", str(os.getpid()), "--task", "h5")

    # Lane 5 claims the protected TODO debt row with explicit non-protected --paths and via claim-next.
    r = bus_cmd(primary, "claim-section", "lane-5", "--todo", todo13_rel, "--section", "1",
                "--paths", "src/kernel/icon_store.c")
    claim = json.loads(r.stdout)["claim"]
    assert claim["todo_file"] == todo13_rel and claim["section"] == 1
    assert not any(lanes.covers_orchestrator_only(p) for p in claim["leased_paths"]), claim["leased_paths"]
    assert claim["protected_paths"] == [todo13_rel]
    bus_cmd(primary, "release", "lane-5")

    r2 = bus_cmd(primary, "claim-next", "lane-5")
    claim2 = json.loads(r2.stdout)["claim"]
    assert claim2["todo_file"] == todo13_rel and claim2["section"] == 1
    assert not any(lanes.covers_orchestrator_only(p) for p in claim2["leased_paths"]), claim2["leased_paths"]
    assert claim2["protected_paths"] == [todo13_rel]
    bus_cmd(primary, "release", "lane-5")

    # P3 #15: lane 5 assign + --candidates-json protected fallback also exclude protected TODO from leased_paths.
    r3 = bus_cmd(primary, "assign", "lane-5", "--todo", todo13_rel, "--section", "1",
                 "--paths", "src/kernel/icon_store.c")
    claim3 = json.loads(r3.stdout)["claim"]
    assert claim3["protected_paths"] == [todo13_rel]
    assert not any(lanes.covers_orchestrator_only(p) for p in claim3["leased_paths"])
    bus_cmd(primary, "release", "lane-5")

    cfile = four_repo["tmp"] / "l5-cands.json"
    cfile.write_text(json.dumps([{"todo_file": todo13_rel, "section": 1}]))
    r4 = bus_cmd(primary, "claim-next", "lane-5", "--candidates-json", str(cfile))
    claim4 = json.loads(r4.stdout)["claim"]
    assert claim4["todo_file"] == todo13_rel and claim4["protected_paths"] == [todo13_rel]
    bus_cmd(primary, "release", "lane-5")


def test_protected_rollback_reject_and_initial_done_verification(four_repo):
    """P1 #1 & P2 #8: integrate-rollback-begin includes protected_commit, integrate-reject refuses until
    protected_commit is reverted, and initial integrate-done refuses if main dropped the protected edit."""
    import hashlib
    import os

    primary, wt14, todo15_rel, _repos_dir = _setup_phase5_import_repo(four_repo)
    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c")
    base = git(wt14, "rev-parse", "HEAD").stdout.strip()
    (wt14 / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 99; }\n")
    git(wt14, "add", "src/kernel/icon_store.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "worker icon change")
    head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt14, todo15_rel, 1, base, head, prefix="rb", absolute_logs=True)

    imp_base = hashlib.sha256((primary / "todo" / "imports.json").read_bytes()).hexdigest()
    new_imp = (primary / "todo" / "imports.json").read_text().replace('"removed": []', '"removed": []  ')
    req = json.dumps([{"path": "todo/imports.json", "base_sha256": imp_base, "content": new_imp}])
    hid = json.loads(bus_cmd(primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
                             "--summary", "rb test", "--protected-edits", req).stdout)["handoff"]["handoff_id"]

    bus_cmd(primary, "integrate-begin", hid)
    picked = _pick(primary, head)
    prot_commit = json.loads(bus_cmd(primary, "integrate-apply-protected", hid).stdout)["commit"]
    bus_cmd(primary, "integrate-record", hid, "--shas", picked)

    # P2 #8: if main alters todo/imports.json to unrelated content before initial integrate-done, refuse it.
    (primary / "todo" / "imports.json").write_text('{"schema_version": 1, "sources": {}, "clobbered": true}\n')
    git(primary, "add", "todo/imports.json")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "clobber protected file")
    clobbered_tip = git(primary, "rev-parse", "HEAD").stdout.strip()
    git(primary, "update-ref", "refs/remotes/origin/main", clobbered_tip)
    r_bad_done = bus_cmd(primary, "integrate-done", hid, "--main-sha", clobbered_tip, check=False)
    assert r_bad_done.returncode != 0 and "does not survive" in (r_bad_done.stdout + r_bad_done.stderr)

    # Reset back to prot_commit and test P1 #1 rollback + reject.
    git(primary, "reset", "--hard", prot_commit)
    rb = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid, "--stage", "test", "--reason", "failed gate").stdout)
    assert prot_commit in rb["integrated_shas"] and picked in rb["integrated_shas"], rb["integrated_shas"]

    # Reverting only the worker pick leaves protected_commit live -> integrate-reject MUST refuse.
    git(primary, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", picked)
    r_rej1 = bus_cmd(primary, "integrate-reject", hid, "--stage", "test", "--reason", "failed gate", check=False)
    assert r_rej1.returncode != 0 and "un-reverted" in (r_rej1.stdout + r_rej1.stderr)

    # After reverting protected_commit too, integrate-reject succeeds cleanly.
    git(primary, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", prot_commit)
    r_rej2 = bus_cmd(primary, "integrate-reject", hid, "--stage", "test", "--reason", "failed gate")
    assert json.loads(r_rej2.stdout)["status"] == "rejected"


def test_imports_rollback_propose_brand_contract_and_fence_safety(four_repo):
    """P1 #2, P2 #3, #4, #6, #13: imports.py pull rolls back index on write failure, propose --protected-out works,
    brand_contract.py worker check/write is claim-scoped, release cleans stale pending requests, and fenced
    **Import:** examples do not authorize todo/imports.json."""
    import os
    import shutil
    import subprocess
    import sys

    primary, wt14, todo15_rel, repos_dir = _setup_phase5_import_repo(four_repo)
    # P2 #13: fenced **Import:** does not trigger todo/imports.json; real **Import:** line does.
    fenced_only = "```markdown\n**Import:** `impossible-sdk`\n```\n"
    assert "todo/imports.json" not in bus._named_orchestrator_paths("todo/02-kernel-core/TODO-01-sched.md", fenced_only)
    assert "todo/imports.json" in bus._named_orchestrator_paths("todo/02-kernel-core/TODO-01-sched.md", "**Import:** `impossible-sdk`\n")

    # Add brand_contract.py mention to section 1 and copy scripts/brand_contract.py into fixture repo.
    shutil.copy2(REPO / "scripts" / "brand_contract.py", primary / "scripts" / "brand_contract.py")
    todo15 = primary / todo15_rel
    todo15.write_text(todo15.read_text() + "- [ ] Re-derive `scripts/brand_contract.py`\n")
    git(primary, "add", todo15_rel, "scripts/brand_contract.py")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "add brand_contract script")
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())

    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c,src/libs/impossible-sdk/")
    env_wt = {**os.environ, "XDG_STATE_HOME": str(four_repo["state"]), "IMPOSSIBLE_REMOTE": str(repos_dir)}

    # P1 #2: failing --protected-out (directory path) rolls back git index & working tree cleanly.
    bad_out = four_repo["tmp"] / "is_a_dir"
    bad_out.mkdir()
    pull_fail = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--pull", "impossible-sdk", "--protected-out", str(bad_out)],
        capture_output=True, text=True, env=env_wt,
    )
    assert pull_fail.returncode != 0
    assert not git(wt14, "diff", "--cached", "--name-only").stdout.strip()
    assert not git(wt14, "status", "--porcelain", "--", "src/", "todo/").stdout.strip()

    # P2 #4: pull cleanly, make a local change in src/libs/impossible-sdk/, then propose --protected-out
    # without mutating todo/imports.json.
    pull_ok = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-sdk"],
        capture_output=True, text=True, env=env_wt,
    )
    assert pull_ok.returncode == 0, pull_ok.stdout + pull_ok.stderr
    (wt14 / "src" / "libs" / "impossible-sdk" / "sdk" / "hello.h").write_text("#define IMPOSSIBLE_SDK_VER 2\n")
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    fake_bin = four_repo["tmp"] / "fakebin"
    fake_bin.mkdir(exist_ok=True)
    fake_gh = fake_bin / "gh"
    fake_gh.write_text("#!/bin/sh\necho https://github.com/rizonesoft/impossible-sdk/pull/42\n")
    fake_gh.chmod(0o755)
    env_prop = {**env_wt, "PATH": f"{fake_bin}:{env_wt.get('PATH', '')}"}
    prop_out = four_repo["tmp"] / "prop-req.json"
    prop_r = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "add helper", "--protected-out", str(prop_out)],
        capture_output=True, text=True, env=env_prop,
    )
    assert prop_r.returncode == 0, prop_r.stdout + prop_r.stderr
    assert not git(wt14, "diff", "--name-only", "--", "todo/imports.json").stdout.strip()
    prop_entries = json.loads(prop_out.read_text())
    assert len(prop_entries) == 1 and prop_entries[0]["path"] == "todo/imports.json"
    assert "pull/42" in prop_entries[0]["content"]

    # P2 #6: releasing the claim removes <git-dir>/protected-edits.json so stale requests never leak.
    auto_req = bus._worker_auto_protected_path(wt14)
    assert auto_req.is_file()
    # P2 #13: releasing from the primary checkout cleans wt14's git-dir, NOT primary's.
    primary_req = bus._worker_auto_protected_path(primary)
    primary_req.write_text('[{"path": "docs/design/brand-contract.json", "content": "keep"}]\n')
    bus_cmd(primary, "release", "lane-14")
    assert not auto_req.exists()
    assert primary_req.is_file() and "keep" in primary_req.read_text()
    primary_req.unlink()


def test_protected_noop_rollback_rebase_merge_redirect_and_empty_diff(four_repo):
    """Round 2 regressions #1, #3, #4, #5, #6, #12:
    - #1 (P1): no-op protected apply records commit=None, noop=True, and never puts an unrelated main commit on rollback.
    - #3: rejected handoff keeps automatic protected-edits.json intact for corrective commits until landed/released.
    - #4: rebase across unrelated main commit preserves automatic protected request; conflicting rebase is refused.
    - #5: explicit --protected-edits combines with automatic requests by path and rejects conflicting duplicates.
    - #6: todo/imports.json path redirection to another directory with a valid tree hash is refused.
    - #12: zero-net worker diff still runs protected survival verification."""
    import hashlib
    import os
    import subprocess
    import sys

    primary, wt14, todo15_rel, repos_dir = _setup_phase5_import_repo(four_repo)
    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c,src/libs/impossible-sdk/")
    env_wt = {**os.environ, "XDG_STATE_HOME": str(four_repo["state"]), "IMPOSSIBLE_REMOTE": str(repos_dir)}

    # Worker pulls impossible-sdk (writes automatic request) and commits non-protected files.
    pull_r = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-sdk"],
        capture_output=True, text=True, env=env_wt,
    )
    assert pull_r.returncode == 0, pull_r.stdout + pull_r.stderr
    (wt14 / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 11; }\n")
    git(wt14, "add", "src/kernel/icon_store.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "worker sdk import")

    # #4: unrelated commit lands on main; worker rebases onto new_base -> automatic request still merges cleanly.
    (primary / "unrelated_main.txt").write_text("unrelated\n")
    git(primary, "add", "unrelated_main.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "unrelated main advance")
    new_base = git(primary, "rev-parse", "main").stdout.strip()
    git(wt14, "rebase", new_base)
    head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt14, todo15_rel, 1, new_base, head, prefix="r2", absolute_logs=True)

    # #6: redirecting impossible-sdk path to src/kernel (whose tree hash is valid) is refused.
    auto_req = bus._worker_auto_protected_path(wt14)
    auto_items = json.loads(auto_req.read_text())
    imp_base = auto_items[0]["base_sha256"]
    bad_ledger = json.loads(auto_items[0]["content"])
    bad_ledger["sources"]["impossible-sdk"]["path"] = "src/kernel"
    bad_ledger["sources"]["impossible-sdk"]["tree"] = git(wt14, "rev-parse", f"{head}:src/kernel").stdout.strip()
    r_redir = bus_cmd(
        primary, "handoff", "lane-14", "--base", new_base, "--head", head, "--astra-receipts", rec,
        "--summary", "redirect",
        "--protected-edits", json.dumps([{"path": "todo/imports.json", "base_sha256": imp_base,
                                          "content": json.dumps(bad_ledger, indent=2) + "\n"}]),
        check=False,
    )
    assert r_redir.returncode != 0 and ("conflicting duplicate" in (r_redir.stdout + r_redir.stderr)
                                        or "redirects source" in (r_redir.stdout + r_redir.stderr))

    # Also test #6 directly by clearing auto_req temporarily so only the redirected explicit ledger runs.
    saved_auto_txt = auto_req.read_text()
    auto_req.unlink()
    r_redir2 = bus_cmd(
        primary, "handoff", "lane-14", "--base", new_base, "--head", head, "--astra-receipts", rec,
        "--summary", "redirect2",
        "--protected-edits", json.dumps([{"path": "todo/imports.json", "base_sha256": imp_base,
                                          "content": json.dumps(bad_ledger, indent=2) + "\n"}]),
        check=False,
    )
    assert r_redir2.returncode != 0 and "redirects source" in (r_redir2.stdout + r_redir2.stderr)
    auto_req.write_text(saved_auto_txt)

    # #5: explicit --protected-edits for TODO-15 combines with automatic todo/imports.json request!
    todo15_base = hashlib.sha256((primary / todo15_rel).read_bytes()).hexdigest()
    todo15_new = (primary / todo15_rel).read_text() + "\n> Note: worker ready.\n"
    ho_r = bus_cmd(
        primary, "handoff", "lane-14", "--base", new_base, "--head", head, "--astra-receipts", rec,
        "--summary", "combined",
        "--protected-edits", json.dumps([{"path": todo15_rel, "base_sha256": todo15_base, "content": todo15_new}]),
    )
    ho = json.loads(ho_r.stdout)["handoff"]
    hid = ho["handoff_id"]
    assert sorted(e["path"] for e in ho["protected_edits"]) == [todo15_rel, "todo/imports.json"]

    # #3: automatic request is STILL present after handoff and after integrate-reject (fix-requested).
    assert auto_req.is_file()
    bus_cmd(primary, "integrate-begin", hid)
    bus_cmd(primary, "integrate-reject", hid, "--stage", "review", "--reason", "needs polish")
    assert auto_req.is_file()
    chk42 = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--check", "--root", str(wt14)],
        capture_output=True, text=True, env=env_wt,
    )
    assert chk42.returncode == 0, chk42.stdout + chk42.stderr

    # #1 (P1): no-op protected apply (requested bytes == current bytes on main) records commit=None, noop=True,
    # and rollback does NOT include unrelated main tip in integrated_shas.
    bus_cmd(primary, "release", "lane-14")
    git(wt14, "reset", "--hard", new_base)
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c")
    # Create a zero-net worker diff (edit + revert) for #12 as well!
    (wt14 / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 55; }\n")
    git(wt14, "add", "src/kernel/icon_store.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "temp edit")
    git(wt14, "checkout", new_base, "--", "src/kernel/icon_store.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "revert temp edit")
    zero_head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec_z = fl.write_astra_receipts(wt14, todo15_rel, 1, new_base, zero_head, prefix="z", absolute_logs=True)
    # Unchanged TODO-15 bytes -> no-op protected apply.
    unchanged_todo = (primary / todo15_rel).read_text()
    hid_noop = json.loads(bus_cmd(
        primary, "handoff", "lane-14", "--base", new_base, "--head", zero_head, "--astra-receipts", rec_z,
        "--summary", "noop prot",
        "--protected-edits", json.dumps([{"path": todo15_rel, "base_sha256": todo15_base, "content": unchanged_todo}]),
    ).stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_noop)
    ap_noop = json.loads(bus_cmd(primary, "integrate-apply-protected", hid_noop).stdout)
    assert ap_noop["status"] == "applied" and ap_noop["commit"] is None and ap_noop["noop"] is True
    rb_noop = json.loads(bus_cmd(primary, "integrate-rollback-begin", hid_noop, "--stage", "test", "--reason", "rb").stdout)
    assert new_base not in rb_noop["integrated_shas"], rb_noop["integrated_shas"]

    # #12: zero-net worker diff with a real protected edit whose content was reverted MUST fail _landing_stands.
    ho_z = {
        "base_sha": new_base,
        "head_sha": zero_head,
        "pre_integration_main_sha": new_base,
        "protected_edits": [{"path": todo15_rel, "base_sha256": todo15_base,
                             "target_sha256": hashlib.sha256(todo15_new.encode()).hexdigest(),
                             "content": todo15_new}],
    }
    with pytest.raises(bus.BusError, match="reverted"):
        bus._landing_stands(primary, ho_z, new_base, adapted=False, mode="verified", worker_commits=[zero_head])


def test_unauthorized_worker_refusal_locked_requests_and_staged_brand_gate(four_repo):
    """Round 2 regressions #2, #7, #9, #10, #11, #14:
    - #10: unauthorized worker checkout refuses direct writes in both imports.py and brand_contract.py.
    - #11: lanes.update_protected_edits refuses malformed JSON and preserves unrelated pending entries.
    - #7 & #9: malformed existing --protected-out fails BEFORE moving files or calling gh pr create.
    - #2 & #14: real scripts/brand_contract_gate.sh --staged runs in a claimed linked worktree with indexed lanes.py."""
    import os
    import shutil
    import subprocess
    import sys

    primary, wt14, todo15_rel, repos_dir = _setup_phase5_import_repo(four_repo)
    shutil.copy2(REPO / "scripts" / "brand_contract.py", primary / "scripts" / "brand_contract.py")
    shutil.copy2(REPO / "scripts" / "brand_contract_gate.sh", primary / "scripts" / "brand_contract_gate.sh")
    git(primary, "add", "scripts/brand_contract.py", "scripts/brand_contract_gate.sh")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "add brand gate")
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())
    env_wt = {**os.environ, "XDG_STATE_HOME": str(four_repo["state"]), "IMPOSSIBLE_REMOTE": str(repos_dir)}

    # #10: worker with NO active claim must be refused by imports.py --pull (never writes todo/imports.json directly).
    r_unauth = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-sdk"],
        capture_output=True, text=True, env=env_wt,
    )
    assert r_unauth.returncode != 0 and "refusing direct write" in (r_unauth.stdout + r_unauth.stderr)
    assert not git(wt14, "diff", "--name-only", "--", "todo/imports.json").stdout.strip()

    # #11: update_protected_edits refuses malformed JSON and preserves unrelated path entries.
    req_f = four_repo["tmp"] / "locked-req.json"
    req_f.write_text("{not valid json")
    with pytest.raises((ValueError, json.JSONDecodeError)):
        lanes.update_protected_edits(req_f, {"path": "todo/imports.json", "content": "x"})
    assert req_f.read_text() == "{not valid json"
    req_f.unlink()
    lanes.update_protected_edits(req_f, {"path": "todo/imports.json", "content": "a"})
    lanes.update_protected_edits(req_f, {"path": "docs/design/brand-contract.json", "content": "b"})
    combined = lanes.read_protected_edits(req_f)
    assert {e["path"]: e["content"] for e in combined} == {
        "todo/imports.json": "a",
        "docs/design/brand-contract.json": "b",
    }

    # #7: malformed existing --protected-out fails BEFORE moving/replacing the imported copy.
    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c,src/libs/impossible-sdk/")
    malformed_out = four_repo["tmp"] / "malformed.json"
    malformed_out.write_text("{bad")
    r_malf = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--pull", "impossible-sdk", "--protected-out", str(malformed_out)],
        capture_output=True, text=True, env=env_wt,
    )
    assert r_malf.returncode != 0 and "malformed" in (r_malf.stdout + r_malf.stderr)
    assert not (wt14 / "src" / "libs" / "impossible-sdk").exists()

    # #2 & #14 (Round 4 P3): seed real brand inputs + current contract on main, claim with brand-contract.json
    # in protected_paths, modify a contract input (docs/design/tokens.json), assert brand_contract_gate.sh --staged
    # FAILS without a pending request, generate the claim-bound pending request via real brand_contract.py, and
    # assert BOTH brand_contract_gate.sh --staged AND lanes.py check-staged PASS!
    bus_cmd(primary, "release", "lane-14")
    todo15 = primary / todo15_rel
    todo15.write_text(todo15.read_text() + "- [ ] Re-derive `scripts/brand_contract.py`\n")
    real_inputs = [
        "include/icon_store.h", "src/kernel/icon_store.c", "include/generated/fluent_codepoints.h",
        "tools/irespack.c", "include/cursor.h", "src/kernel/drivers/cursor.c", "Makefile",
        "tools/mkfs-ixfs.c", "docs/design/tokens.json", "docs/design/svg-profile.json",
        "docs/design/icons.md", "docs/design/brand-contract.json",
    ]
    for rel in real_inputs:
        src_p = REPO / rel
        if src_p.is_file():
            dst_p = primary / rel
            dst_p.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_p, dst_p)
    shutil.copytree(REPO / "include", primary / "include", dirs_exist_ok=True)
    shutil.copy2(REPO / "tools" / "stb_image.h", primary / "tools" / "stb_image.h")
    for hdr in (REPO / "src" / "kernel").rglob("*.h"):
        dst_h = primary / hdr.relative_to(REPO)
        dst_h.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(hdr, dst_h)
    icon_src_dir = REPO / "resources" / "icons" / "src"
    if icon_src_dir.is_dir():
        shutil.copytree(icon_src_dir, primary / "resources" / "icons" / "src", dirs_exist_ok=True)
    cur_src_dir = REPO / "resources" / "cursors"
    if cur_src_dir.is_dir():
        shutil.copytree(cur_src_dir, primary / "resources" / "cursors", dirs_exist_ok=True)
    git(primary, "add", "-A")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "seed real brand inputs on main")
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())

    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c,src/libs/impossible-sdk/,docs/design/tokens.json")
    # Modify a real contract input in docs/design/tokens.json and stage ONLY tokens.json (leaving brand-contract.json untouched).
    tok_path = wt14 / "docs" / "design" / "tokens.json"
    tok_data = json.loads(tok_path.read_text())
    tok_data["color"]["themes"]["dark"]["accent"] = "#123456"
    tok_path.write_text(json.dumps(tok_data, indent=2) + "\n")
    git(wt14, "add", "docs/design/tokens.json")
    # Without the pending Brand request, the real staged gate MUST FAIL.
    gate_fail = subprocess.run(
        ["bash", str(wt14 / "scripts" / "brand_contract_gate.sh"), str(wt14), "--staged"],
        capture_output=True, text=True, env=env_wt,
    )
    assert gate_fail.returncode != 0, gate_fail.stdout + gate_fail.stderr
    assert "stale" in (gate_fail.stdout + gate_fail.stderr), gate_fail.stdout + gate_fail.stderr
    # Run real brand_contract.py in wt14 -> writes claim-bound pending request, leaves brand-contract.json untouched.
    gen_r = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "brand_contract.py"), "--root", str(wt14)],
        capture_output=True, text=True, env=env_wt,
    )
    assert gen_r.returncode == 0, gen_r.stdout + gen_r.stderr
    assert not git(wt14, "diff", "--name-only", "--", "docs/design/brand-contract.json").stdout.strip()
    # Now the real staged Brand gate MUST PASS via claim lookup + pending-contract selection!
    gate_ok = subprocess.run(
        ["bash", str(wt14 / "scripts" / "brand_contract_gate.sh"), str(wt14), "--staged"],
        capture_output=True, text=True, env=env_wt,
    )
    assert gate_ok.returncode == 0, gate_ok.stdout + gate_ok.stderr
    # And lanes.py check-staged MUST allow the staged non-protected worker file.
    chk_staged = subprocess.run(
        [sys.executable, str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt14, capture_output=True, text=True, env=env_wt,
    )
    assert chk_staged.returncode == 0, chk_staged.stdout + chk_staged.stderr

    # Round 5 P3: keep BOTH Brand (tokens.json + pending brand-contract.json) AND SDK (impossible-sdk + pending
    # todo/imports.json) staged together in wt14, and verify ALL THREE gates (brand_contract_gate.sh --staged,
    # imports.py --check, and lanes.py check-staged) pass on the combined candidate!
    pull_combined = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-sdk"],
        capture_output=True, text=True, env=env_wt,
    )
    assert pull_combined.returncode == 0, pull_combined.stdout + pull_combined.stderr
    assert subprocess.run(
        ["bash", str(wt14 / "scripts" / "brand_contract_gate.sh"), str(wt14), "--staged"],
        capture_output=True, text=True, env=env_wt,
    ).returncode == 0
    assert subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--check", "--root", str(wt14)],
        capture_output=True, text=True, env=env_wt,
    ).returncode == 0
    assert subprocess.run(
        [sys.executable, str(primary / "scripts" / "lanes.py"), "check-staged"],
        cwd=wt14, capture_output=True, text=True, env=env_wt,
    ).returncode == 0

    # Round 5 P2 #2: --protected-out on primary checkout (main) is refused before any upstream mutation.
    r_main_po = subprocess.run(
        [sys.executable, str(primary / "scripts" / "imports.py"), "--root", str(primary),
         "--pull", "impossible-sdk", "--protected-out", str(four_repo["tmp"] / "main-po.json")],
        capture_output=True, text=True, env=env_wt,
    )
    assert r_main_po.returncode != 0 and "only allowed in an authorized worker" in (r_main_po.stdout + r_main_po.stderr)

    # Round 4 & 5 P2 #3: malformed JSON AND truncated-head pending-proposal journals refuse --propose and are preserved.
    gdir14 = lanes.worker_git_dir(wt14)
    assert gdir14 is not None
    (wt14 / "src" / "libs" / "impossible-sdk" / "sdk" / "hello.h").write_text("#define IMPOSSIBLE_SDK_VER 9\n")
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    pj_path = gdir14 / "pending-proposal-impossible-sdk.json"
    pj_path.write_text("{corrupt")
    prop_bad_j = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "corrupt journal"],
        capture_output=True, text=True, env=env_wt,
    )
    assert prop_bad_j.returncode != 0 and "unreadable or malformed" in (prop_bad_j.stdout + prop_bad_j.stderr)
    assert pj_path.is_file()
    pj_path.write_text(json.dumps({
        "tree": "a" * 40,
        "proposal": "https://github.com/rizonesoft/impossible-sdk/pull/99",
        "head": "deadbeef",  # truncated!
    }))
    prop_trunc = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "truncated head"],
        capture_output=True, text=True, env=env_wt,
    )
    assert prop_trunc.returncode != 0 and "damaged or truncated" in (prop_trunc.stdout + prop_trunc.stderr)
    assert pj_path.is_file()

    # Round 6 P2 #1: malformed PR URL suffix refused & preserved; full-length wrong head with OPEN PR preserved.
    copy_tree = git(wt14, "rev-parse", f"{git(wt14, 'write-tree').stdout.strip()}:src/libs/impossible-sdk").stdout.strip()
    pj_path.write_text(json.dumps({
        "tree": copy_tree,
        "proposal": "https://github.com/rizonesoft/impossible-sdk/pull/abc",
        "head": "a" * 40,
    }))
    prop_bad_url = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "bad url"],
        capture_output=True, text=True, env=env_wt,
    )
    assert prop_bad_url.returncode != 0 and "damaged or truncated" in (prop_bad_url.stdout + prop_bad_url.stderr)
    assert pj_path.is_file()

    fake_bin = four_repo["tmp"] / "fakebin_r6"
    fake_bin.mkdir(exist_ok=True)
    fake_gh = fake_bin / "gh"
    fake_gh_log = four_repo["tmp"] / "fake_gh_r6.log"
    fake_gh.write_text(
        f"#!/bin/sh\necho \"$@\" >> {str(fake_gh_log)!r}\n"
        "if [ \"$1\" = \"pr\" ] && [ \"$2\" = \"view\" ]; then\n"
        "  echo '{\"state\":\"OPEN\",\"isCrossRepository\":false,\"commits\":[{\"oid\":\"" + ("b" * 40) + "\"}]}'\n"
        "  exit 0\n"
        "fi\n"
        "if [ \"$1\" = \"pr\" ] && [ \"$2\" = \"list\" ]; then\n"
        "  echo '[]'\n"
        "  exit 0\n"
        "fi\n"
        "echo https://github.com/rizonesoft/impossible-sdk/pull/77\n"
    )
    fake_gh.chmod(0o755)
    env_gh = {**env_wt, "PATH": f"{fake_bin}:{env_wt.get('PATH', '')}"}

    # Full-length wrong head with OPEN PR must refuse AND preserve pj_path (never unlink).
    pj_path.write_text(json.dumps({
        "tree": copy_tree,
        "proposal": "https://github.com/rizonesoft/impossible-sdk/pull/55",
        "head": "c" * 40,
    }))
    prop_mismatch = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "wrong head"],
        capture_output=True, text=True, env=env_gh,
    )
    assert prop_mismatch.returncode != 0 and "journal preserved" in (prop_mismatch.stdout + prop_mismatch.stderr)
    assert pj_path.is_file()

    # Legacy 3-key journal with matching OPEN PR (oid == b*40) recovers cleanly without calling gh pr create.
    pj_path.write_text(json.dumps({
        "tree": copy_tree,
        "proposal": "https://github.com/rizonesoft/impossible-sdk/pull/55",
        "head": "b" * 40,
    }))
    fake_gh_log.write_text("")
    prop_legacy = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "legacy recover"],
        capture_output=True, text=True, env=env_gh,
    )
    assert prop_legacy.returncode == 0 and "pull/55" in prop_legacy.stdout, prop_legacy.stdout + prop_legacy.stderr
    assert "pr create" not in fake_gh_log.read_text()
    assert not pj_path.exists()

    # Post-push interruption (proposal=None, remote branch already pushed at persisted head):
    # First prove a truncated 7-hex nonce branch is refused and preserved without touching gh/git push.
    sdk_upstream = repos_dir / "impossible-sdk.git"
    sdk_head_sha = git(sdk_upstream, "rev-parse", "main").stdout.strip()
    (wt14 / "src" / "libs" / "impossible-sdk" / "sdk" / "hello.h").write_text("#define IMPOSSIBLE_SDK_VER 10\n")
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    copy_tree2 = git(wt14, "rev-parse", f"{git(wt14, 'write-tree').stdout.strip()}:src/libs/impossible-sdk").stdout.strip()
    pj_path.write_text(json.dumps({
        "repository": "impossible-sdk",
        "source_commit": sdk_head_sha,
        "tree": copy_tree2,
        "branch": f"impossible-os/impossible-sdk-{copy_tree2[:12]}-1234567",  # 7 hex digits (truncated!)
        "head": sdk_head_sha,
        "proposal": None,
    }))
    fake_gh_log.write_text("")
    prop_trunc_br = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "truncated branch"],
        capture_output=True, text=True, env=env_gh,
    )
    assert prop_trunc_br.returncode != 0 and "damaged or truncated" in (prop_trunc_br.stdout + prop_trunc_br.stderr)
    assert pj_path.is_file() and fake_gh_log.read_text() == ""

    valid_branch = f"impossible-os/impossible-sdk-{copy_tree2[:12]}-12345678"
    git(sdk_upstream, "branch", valid_branch, sdk_head_sha)
    pj_path.write_text(json.dumps({
        "repository": "impossible-sdk",
        "source_commit": sdk_head_sha,
        "tree": copy_tree2,
        "branch": valid_branch,
        "head": sdk_head_sha,
        "proposal": None,
    }))
    fake_gh_log.write_text("")
    prop_postpush = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--propose", "impossible-sdk", "--title", "post-push resume"],
        capture_output=True, text=True, env=env_gh,
    )
    assert prop_postpush.returncode == 0 and "pull/77" in prop_postpush.stdout, prop_postpush.stdout + prop_postpush.stderr
    assert fake_gh_log.read_text().count("pr create") == 1
    assert not pj_path.exists()

    # Round 7, 8 & 9 P3: prove two concurrent production `imports.py --propose` processes serialize through
    # _ledger_tx_lock inside propose(): process 1 pauses inside `gh pr create`; process 2 signals right before
    # calling real fcntl.flock inside production propose() (deterministic synchronization, zero sleep) and
    # blocks until process 1 writes the ledger and releases, then re-reads the effective ledger and exits
    # "no new change to propose" with EXACTLY ONE `pr create` call total.
    (wt14 / "src" / "libs" / "impossible-sdk" / "sdk" / "hello.h").write_text("#define IMPOSSIBLE_SDK_VER 11\n")
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    ready_f = four_repo["tmp"] / "prop-lock-ready"
    p2_wait_f = four_repo["tmp"] / "prop-p2-at-flock"
    release_f = four_repo["tmp"] / "prop-lock-release"
    conc_gh_log = four_repo["tmp"] / "conc_gh.log"
    conc_gh_log.write_text("")
    fake_gh.write_text(
        f"#!/bin/sh\necho \"$@\" >> {str(conc_gh_log)!r}\n"
        "if [ \"$1\" = \"pr\" ] && [ \"$2\" = \"create\" ]; then\n"
        f"  echo 1 > {str(ready_f)!r}\n"
        f"  while [ ! -f {str(release_f)!r} ]; do sleep 0.02; done\n"
        "  echo https://github.com/rizonesoft/impossible-sdk/pull/88\n"
        "  exit 0\n"
        "fi\n"
        "if [ \"$1\" = \"pr\" ] && [ \"$2\" = \"view\" ]; then\n"
        "  echo '{\"state\":\"OPEN\",\"isCrossRepository\":false,\"commits\":[{\"oid\":\"" + ("b" * 40) + "\"}]}'\n"
        "  exit 0\n"
        "fi\n"
        "echo '[]'\n"
    )
    fake_gh.chmod(0o755)
    prop_cmd = [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
                "--propose", "impossible-sdk", "--title", "concurrent prop"]
    p2_code = (
        f"import fcntl, sys; from pathlib import Path; sys.path.insert(0, {str(wt14 / 'scripts')!r}); "
        f"_orig = fcntl.flock\n"
        f"def _spy(fd, op):\n"
        f"  try:\n"
        f"    return _orig(fd, op)\n"
        f"  except BlockingIOError:\n"
        f"    Path({str(p2_wait_f)!r}).write_text('1')\n"
        f"    raise\n"
        f"fcntl.flock = _spy\n"
        f"import imports\n"
        f"imports.propose(Path({str(wt14)!r}), 'impossible-sdk', 'concurrent prop')\n"
    )
    p1 = subprocess.Popen(prop_cmd, env=env_gh, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, start_new_session=True)
    p2 = None
    try:
        import time as _t
        deadline = _t.monotonic() + 15
        while not ready_f.exists() and _t.monotonic() < deadline:
            _t.sleep(0.02)
        assert ready_f.exists(), f"p1 did not reach gh pr create (rc={p1.poll()})"
        p2 = subprocess.Popen([sys.executable, "-c", p2_code], env=env_gh, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, start_new_session=True)
        deadline2 = _t.monotonic() + 15
        while not p2_wait_f.exists() and p2.poll() is None and _t.monotonic() < deadline2:
            _t.sleep(0.02)
        assert p2_wait_f.exists(), "p2 must reach production fcntl.flock inside propose()"
        assert p2.poll() is None, "second production propose must block on _ledger_tx_lock while first is in flight"
        release_f.write_text("go")
        out1, err1 = p1.communicate(timeout=15)
        out2, err2 = p2.communicate(timeout=15)
        assert p1.returncode == 0 and "pull/88" in out1, out1 + err1
        assert p2.returncode != 0 and "no new change to propose" in (out2 + err2), out2 + err2
    finally:
        for proc in (p1, p2):
            if proc is not None and proc.poll() is None:
                os.killpg(proc.pid, 9)
                proc.wait(timeout=5)
    assert conc_gh_log.read_text().count("pr create") == 1, conc_gh_log.read_text()

    # Round 11 P3: prove two concurrent independent ledger updates (propose impossible-sdk + pull impossible-extra)
    # serialize through _ledger_tx_lock and BOTH updates survive in the resulting effective ledger.
    extra_repo = repos_dir / "impossible-extra.git"
    extra_repo.mkdir()
    git(extra_repo, "init", "-b", "main")
    git(extra_repo, "config", "user.email", "test@impossible.os")
    git(extra_repo, "config", "user.name", "Test")
    (extra_repo / "ext").mkdir()
    (extra_repo / "ext" / "ext.h").write_text("#define IMPOSSIBLE_EXTRA_VER 1\n")
    git(extra_repo, "add", "ext/ext.h")
    git(extra_repo, "commit", "-qm", "extra v1")
    extra_head = git(extra_repo, "rev-parse", "HEAD").stdout.strip()
    todo15_extra_text = (primary / todo15_rel).read_text() + (
        "\n## 2. Extra Import\n\n"
        "**Import:** impossible-extra\n\n"
        "- [ ] Pull extra\n"
    )
    (primary / todo15_rel).write_text(todo15_extra_text)
    imp_cfg = json.loads((primary / "todo" / "imports.json").read_text())
    imp_cfg["sources"]["impossible-extra"] = {
        "repository": "impossible-extra",
        "from": ["ext"],
        "kind": "library",
        "path": "src/libs/impossible-extra",
        "section": f"{todo15_rel} \u00a72",
        "commit": None,
        "tree": None,
        "open": None,
    }
    (primary / "todo" / "imports.json").write_text(json.dumps(imp_cfg, indent=2) + "\n")
    git(primary, "add", "todo/imports.json", todo15_rel)
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "register impossible-extra")
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())
    bus_cmd(primary, "release", "lane-14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c,src/libs/impossible-sdk/,src/libs/impossible-extra/")
    assert subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-sdk"],
        capture_output=True, text=True, env=env_wt,
    ).returncode == 0
    (wt14 / "src" / "libs" / "impossible-sdk" / "sdk" / "hello.h").write_text("#define IMPOSSIBLE_SDK_VER 12\n")
    git(wt14, "add", "src/libs/impossible-sdk/sdk/hello.h")
    ready_f.unlink(missing_ok=True)
    release_f.unlink(missing_ok=True)
    # Performance P2 regression: independent source pull (impossible-extra) completes WITHOUT waiting
    # while propose(impossible-sdk) is paused inside gh pr create, AND both updates survive in the merged ledger!
    pa = subprocess.Popen(prop_cmd, env=env_gh, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, start_new_session=True)
    pb = None
    try:
        import time as _t
        deadline = _t.monotonic() + 15
        while not ready_f.exists() and _t.monotonic() < deadline:
            _t.sleep(0.02)
        assert ready_f.exists(), f"pa did not reach gh pr create (rc={pa.poll()})"
        pb = subprocess.Popen(
            [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-extra"],
            env=env_gh, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True,
        )
        out_b, err_b = pb.communicate(timeout=15)
        assert pb.returncode == 0, out_b + err_b
        assert pa.poll() is None, "pb must finish without waiting for pa's remote gh pr create"
        release_f.write_text("go")
        out_a, err_a = pa.communicate(timeout=15)
        assert pa.returncode == 0 and "pull/88" in out_a, out_a + err_a
    finally:
        for proc in (pa, pb):
            if proc is not None and proc.poll() is None:
                os.killpg(proc.pid, 9)
                proc.wait(timeout=5)
    wt14_gdir = Path(git(wt14, "rev-parse", "--git-dir").stdout.strip())
    if not wt14_gdir.is_absolute():
        wt14_gdir = (wt14 / wt14_gdir).resolve()
    merged_entries = {e["path"]: e["content"] for e in lanes.read_protected_edits(wt14_gdir / "protected-edits.json")}
    merged_ledger = json.loads(merged_entries["todo/imports.json"])
    assert merged_ledger["sources"]["impossible-sdk"]["open"]["proposal"].endswith("/pull/88")
    assert merged_ledger["sources"]["impossible-extra"]["commit"] == extra_head
    chk_merged = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--check"],
        capture_output=True, text=True, env=env_gh,
    )
    assert chk_merged.returncode == 0, chk_merged.stdout + chk_merged.stderr

    # Performance P1 regression: --protected-out aliasing imports-ledger.lock refuses immediately (zero deadlock).
    r_alias = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14),
         "--pull", "impossible-extra", "--protected-out", str(wt14_gdir / "imports-ledger")],
        capture_output=True, text=True, env=env_wt, timeout=15,
    )
    assert r_alias.returncode != 0 and "aliases internal lock" in (r_alias.stdout + r_alias.stderr)

    # Performance P2 regression: shared protected-edits reader/writer enforce 1 MiB byte cap.
    big_f = four_repo["tmp"] / "oversized-req.json"
    with pytest.raises(ValueError, match="limit"):
        lanes.update_protected_edits(big_f, {"path": "todo/imports.json", "content": "x" * (1024 * 1024 + 64)})
    assert not big_f.exists()
    big_f.write_text("[" + (" " * (1024 * 1024 + 64)) + "]")
    with pytest.raises(ValueError, match="limit"):
        lanes.read_protected_edits(big_f)
    big_f.unlink(missing_ok=True)

    # Performance P1 regression: all three bounded readers open with O_NONBLOCK and reject a writerless FIFO immediately.
    fifo_req = four_repo["tmp"] / "fifo-req.json"
    os.mkfifo(fifo_req)
    try:
        with pytest.raises(ValueError, match="regular file"):
            lanes.read_protected_edits(fifo_req)
        with pytest.raises(bus.BusError, match="regular file"):
            bus._read_bounded_text_nofollow(fifo_req, bus.PROTECTED_EDITS_TOTAL_MAX_BYTES, "--protected-edits file")
        r_fifo_pj = subprocess.run(
            [sys.executable, "-c",
             f"import sys; sys.path.insert(0, {str(wt14 / 'scripts')!r}); import imports; from pathlib import Path; "
             f"imports._read_pending_proposal_raw(Path({str(fifo_req)!r}))"],
            capture_output=True, text=True, timeout=5,
        )
        assert r_fifo_pj.returncode != 0 and "regular file" in (r_fifo_pj.stdout + r_fifo_pj.stderr)
        fifo_digest = "d" * 64
        fifo_blob = bus._protected_blobs_dir() / f"{fifo_digest}.blob"
        os.mkfifo(fifo_blob)
        try:
            with pytest.raises(bus.BusError, match="regular file"):
                bus._load_protected_edit_payload({"path": "todo/imports.json", "target_sha256": fifo_digest})
        finally:
            fifo_blob.unlink(missing_ok=True)
    finally:
        fifo_req.unlink(missing_ok=True)
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())
    bus_cmd(primary, "release", "lane-14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c,src/libs/impossible-sdk/")

    # Round 3 P1: locked entry-specific rollback preserves concurrent Brand entry when rolling back ledger entry.
    conc_f = four_repo["tmp"] / "conc-req.json"
    brand_e = {"path": "docs/design/brand-contract.json", "content": "brand-v1"}
    ledg_e = {"path": "todo/imports.json", "content": "ledger-v1"}
    lanes.update_protected_edits(conc_f, brand_e)
    prev_l = lanes.update_protected_edits(conc_f, ledg_e)
    assert prev_l is None
    lanes.restore_protected_edit(conc_f, "todo/imports.json", ledg_e, prev_l)
    assert lanes.read_protected_edits(conc_f) == [brand_e]

    # Round 3 P2: failed Git discovery (invalid GIT_DIR) fails closed as "unauthorized", never "main".
    bad_git_r = subprocess.run(
        [sys.executable, "-c",
         f"import sys; sys.path.insert(0, {str(REPO / 'scripts')!r}); import lanes; from pathlib import Path; "
         f"print(lanes.worker_protected_auth(Path({str(wt14)!r}), 'docs/design/brand-contract.json')[0])"],
        capture_output=True, text=True, env={**env_wt, "GIT_DIR": str(four_repo["tmp"] / "no-such-git")},
    )
    assert bad_git_r.returncode == 0 and bad_git_r.stdout.strip() == "unauthorized", bad_git_r.stdout + bad_git_r.stderr

    # Round 3 P2: --protected-edits '[]' never suppresses automatic requests on handoff.
    git(wt14, "reset", "--hard", git(primary, "rev-parse", "main").stdout.strip())
    bus._clear_worker_auto_protected(wt14)
    pull_r2 = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--pull", "impossible-sdk"],
        capture_output=True, text=True, env=env_wt,
    )
    assert pull_r2.returncode == 0, pull_r2.stdout + pull_r2.stderr
    base2 = git(wt14, "rev-parse", "HEAD").stdout.strip()
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "sdk pull commit")
    head2 = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec2 = fl.write_astra_receipts(wt14, todo15_rel, 1, base2, head2, prefix="e0", absolute_logs=True)
    ho_e0 = json.loads(bus_cmd(
        primary, "handoff", "lane-14", "--base", base2, "--head", head2, "--astra-receipts", rec2,
        "--summary", "empty explicit keeps auto", "--protected-edits", "[]",
    ).stdout)["handoff"]
    assert [e["path"] for e in ho_e0["protected_edits"]] == ["todo/imports.json"]
    # Performance P2 regression: handoffs.json stores content-addressed blob refs, never inline payloads.
    assert "content" not in ho_e0["protected_edits"][0]
    ho_e0_content = bus._load_protected_edit_payload(ho_e0["protected_edits"][0]).decode("utf-8")

    # Round 3 & 4 P2: interrupted isolated --tree apply recovers sole-parent owned commit SHA,
    # and REJECTS ambiguous ancestry (an intervening protected commit between integration_base and tip).
    hid_iso = ho_e0["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_iso)
    iso_wt = _integrator_tree(four_repo)
    iso_base = git(iso_wt, "rev-parse", "HEAD").stdout.strip()
    # First test ambiguous ancestry (2 commits: intervening edit + target bytes) -> MUST REFUSE!
    (iso_wt / "todo" / "imports.json").write_text('{"intervening": true}\n')
    git(iso_wt, "add", "todo/imports.json")
    git(iso_wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "intervening edit")
    (iso_wt / "todo" / "imports.json").write_text(ho_e0_content)
    git(iso_wt, "add", "todo/imports.json")
    git(iso_wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "second commit matching bytes")
    with lanes.bus_lock():
        hd = bus._load_handoffs()
        h = hd["handoffs"][hid_iso]
        h["attempt"] = "iso-1"
        h["attempt_tree"] = str(iso_wt)
        h["protected_apply_intent"] = {
            "attempt": "iso-1",
            "integration_base": iso_base,
            "targets": {"todo/imports.json": {"base_sha256": ho_e0["protected_edits"][0]["base_sha256"],
                                              "target_sha256": ho_e0["protected_edits"][0]["target_sha256"]}},
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd)
    r_ambig = bus_cmd(
        primary, "integrate-apply-protected", hid_iso, "--tree", str(iso_wt), "--attempt", "iso-1", check=False,
    )
    assert r_ambig.returncode != 0 and "ambiguous ancestry" in (r_ambig.stdout + r_ambig.stderr)

    # Now reset to iso_base and make a single direct child commit -> recovers exact owned commit SHA.
    git(iso_wt, "reset", "--hard", iso_base)
    (iso_wt / "todo" / "imports.json").write_text(ho_e0_content)
    git(iso_wt, "add", "todo/imports.json")
    git(iso_wt, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "isolated protected commit")
    iso_prot_sha = git(iso_wt, "rev-parse", "HEAD").stdout.strip()
    iso_res = json.loads(bus_cmd(
        primary, "integrate-apply-protected", hid_iso, "--tree", str(iso_wt), "--attempt", "iso-1",
    ).stdout)
    assert iso_res["status"] == "applied" and iso_res["commit"] == iso_prot_sha and iso_res["noop"] is False
    bus_cmd(primary, "release", "lane-14", "--force")


def test_protected_apply_hardening_concurrency_todo_only_gate_and_branch_switch(four_repo, monkeypatch):
    """Regressions for per-handoff concurrency lock, TODO-only Check 42 enforcement, and branch-switch safety."""
    import argparse
    import hashlib
    import os

    primary, wt14, todo15_rel, _repos_dir = _setup_phase5_import_repo(four_repo)
    bus_cmd(primary, "beat", "lane-14", "--pid", str(os.getpid()), "--task", "w14")
    bus_cmd(primary, "claim-section", "lane-14", "--todo", todo15_rel, "--section", "1",
            "--paths", "src/kernel/icon_store.c")
    base = git(wt14, "rev-parse", "HEAD").stdout.strip()
    (wt14 / "src" / "kernel" / "icon_store.c").write_text("int icon_store_init(void) { return 55; }\n")
    git(wt14, "add", "src/kernel/icon_store.c")
    git(wt14, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "worker icon 55")
    head = git(wt14, "rev-parse", "HEAD").stdout.strip()
    rec = fl.write_astra_receipts(wt14, todo15_rel, 1, base, head, prefix="hd", absolute_logs=True)

    # 1. TODO-only protected edit removing **Import:** impossible-sdk (without touching todo/imports.json)
    # MUST be refused by Check 42 during integrate-apply-protected, leaving main unchanged.
    todo_orig = (primary / todo15_rel).read_text()
    todo_bad = todo_orig.replace("**Import:** impossible-sdk\n", "")
    todo_req = json.dumps([{
        "path": todo15_rel,
        "base_sha256": hashlib.sha256(todo_orig.encode("utf-8")).hexdigest(),
        "content": todo_bad,
    }])
    hid_todo = json.loads(bus_cmd(
        primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
        "--summary", "todo-only bad marker", "--protected-edits", todo_req,
    ).stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_todo)
    picked_todo = _pick(primary, head)
    r_todo_bad = bus_cmd(primary, "integrate-apply-protected", hid_todo, check=False)
    assert r_todo_bad.returncode != 0 and "Check 42" in (r_todo_bad.stdout + r_todo_bad.stderr), (
        r_todo_bad.stdout + r_todo_bad.stderr
    )
    assert git(primary, "rev-parse", "main").stdout.strip() == picked_todo
    git(primary, "reset", "--hard", base)
    bus_cmd(primary, "integrate-reject", hid_todo, "--stage", "protected-apply", "--reason", "failed check 42")

    # 2. Deterministic two-caller lock contention: caller 1 pauses after persisting prepared_commit while holding
    # _protected_apply_lock; caller 2 is proven blocked on the actual per-handoff flock; once caller 1 finishes,
    # caller 2 adopts the same receipt, only one commit is created, and integrate-rollback-begin includes it.
    imp_orig = (primary / "todo" / "imports.json").read_text()
    imp_new = imp_orig.replace('"removed": []', '"removed": []  ')
    imp_req = json.dumps([{
        "path": "todo/imports.json",
        "base_sha256": hashlib.sha256(imp_orig.encode("utf-8")).hexdigest(),
        "content": imp_new,
    }])
    hid_conc = json.loads(bus_cmd(
        primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
        "--summary", "two callers", "--protected-edits", imp_req,
    ).stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_conc)
    picked_conc = _pick(primary, head)
    c1_ready = four_repo["tmp"] / "c1-prepared"
    c1_go = four_repo["tmp"] / "c1-release"
    c2_blocked = four_repo["tmp"] / "c2-blocked"
    c1_code = (
        f"import argparse, json, sys, time; from pathlib import Path; "
        f"sys.path.insert(0, {str(primary / 'scripts')!r}); import lane_bus as b\n"
        f"_orig = b._atomic_write_json\n"
        f"def _hook(p, d):\n"
        f"  _orig(p, d)\n"
        f"  if p == b._handoffs_path() and ((d.get('handoffs') or {{}}).get({hid_conc!r}) or {{}}).get('protected_apply_intent', {{}}).get('prepared_commit'):\n"
        f"    Path({str(c1_ready)!r}).write_text('1')\n"
        f"    while not Path({str(c1_go)!r}).exists(): time.sleep(0.02)\n"
        f"b._atomic_write_json = _hook\n"
        f"sys.exit(b.main(['--repo-root', {str(primary)!r}, 'integrate-apply-protected', {hid_conc!r}]))\n"
    )
    exp_lock = lanes.bus_dir() / f"protected-apply-{hid_conc}.lock"
    c2_code = (
        f"import fcntl, os, sys; from pathlib import Path; "
        f"sys.path.insert(0, {str(primary / 'scripts')!r}); _orig = fcntl.flock\n"
        f"def _spy(fd, op):\n"
        f"  try:\n"
        f"    return _orig(fd, op)\n"
        f"  except BlockingIOError:\n"
        f"    lp = Path({str(exp_lock)!r})\n"
        f"    if lp.exists() and os.fstat(fd).st_ino == lp.stat().st_ino:\n"
        f"      Path({str(c2_blocked)!r}).write_text('1')\n"
        f"    raise\n"
        f"fcntl.flock = _spy\n"
        f"import lane_bus as b\n"
        f"sys.exit(b.main(['--repo-root', {str(primary)!r}, 'integrate-apply-protected', {hid_conc!r}]))\n"
    )
    p1 = subprocess.Popen([sys.executable, "-c", c1_code], cwd=primary, env=os.environ.copy(),
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
    p2 = None
    try:
        import time as _t
        dl = _t.monotonic() + 15
        while not c1_ready.exists() and p1.poll() is None and _t.monotonic() < dl:
            _t.sleep(0.02)
        assert c1_ready.exists(), f"caller 1 did not pause after prepared_commit (rc={p1.poll()})"
        p2 = subprocess.Popen([sys.executable, "-c", c2_code], cwd=primary, env=os.environ.copy(),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
        dl2 = _t.monotonic() + 15
        while not c2_blocked.exists() and p2.poll() is None and _t.monotonic() < dl2:
            _t.sleep(0.02)
        assert c2_blocked.exists() and p2.poll() is None, "caller 2 must block on per-handoff _protected_apply_lock"
        c1_go.write_text("go")
        o1, e1 = p1.communicate(timeout=30)
        o2, e2 = p2.communicate(timeout=30)
        assert p1.returncode == 0, o1 + e1
        assert p2.returncode == 0, o2 + e2
    finally:
        for proc in (p1, p2):
            if proc is not None and proc.poll() is None:
                os.killpg(proc.pid, 9)
                proc.wait(timeout=5)
    j1, j2 = json.loads(o1), json.loads(o2)
    assert j1["commit"] == j2["commit"] and j1["commit"] != picked_conc
    assert j1["noop"] is False and j2["noop"] is False, (j1, j2)
    assert git(primary, "rev-list", "--count", f"{picked_conc}..main").stdout.strip() == "1"
    rb_out = json.loads(bus_cmd(
        primary, "integrate-rollback-begin", hid_conc, "--stage", "protected-apply", "--reason", "rollback verify",
    ).stdout)
    assert j1["commit"] in rb_out["integrated_shas"], rb_out
    for rev_sha in reversed(rb_out["integrated_shas"]):
        git(primary, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", rev_sha)
    bus_cmd(primary, "integrate-reject", hid_conc, "--stage", "protected-apply", "--reason", "rollback verified")
    git(primary, "reset", "--hard", base)

    # 3. Concurrent branch switch right after prepared_commit intent persistence must NEVER advance the other branch.
    hid_sw = json.loads(bus_cmd(
        primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
        "--summary", "branch switch", "--protected-edits", imp_req,
    ).stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_sw)
    picked_sw = _pick(primary, head)
    git(primary, "branch", "other-branch", picked_sw)
    orig_write = bus._atomic_write_json
    switched = {"done": False}

    def _switch_on_prepared(path, data):
        orig_write(path, data)
        if not switched["done"] and path == bus._handoffs_path():
            h = (data.get("handoffs") or {}).get(hid_sw) or {}
            if (h.get("protected_apply_intent") or {}).get("prepared_commit"):
                switched["done"] = True
                git(primary, "checkout", "-q", "other-branch")

    monkeypatch.setattr(bus, "_atomic_write_json", _switch_on_prepared)
    monkeypatch.chdir(primary)
    ns = argparse.Namespace(handoff_id=hid_sw, tree=None, attempt=None, message=None)
    rc = bus.cmd_integrate_apply_protected(ns, primary)
    assert rc == 0 and switched["done"]
    assert git(primary, "rev-parse", "other-branch").stdout.strip() == picked_sw
    assert git(primary, "rev-parse", "main").stdout.strip() != picked_sw
    # other-branch's working tree must stay untouched at imp_orig.
    assert (primary / "todo" / "imports.json").read_text() == imp_orig
    git(primary, "checkout", "-q", "main")
    assert (primary / "todo" / "imports.json").read_text() == imp_new

    # 4. Concurrent working-tree or staged edit injected right before checkout MUST NOT be overwritten, AND
    # interruption immediately after update-ref (leaving stale primary index + worktree at base) reconciles cleanly
    # on retry (zero staged reversal).
    prot_sw = git(primary, "rev-parse", "main").stdout.strip()
    git(primary, "update-ref", "refs/heads/main", picked_sw)
    git(primary, "reset", "--hard", picked_sw)
    # Simulate post-update-ref crash: advance refs/heads/main to prot_sw while index & worktree remain at picked_sw.
    git(primary, "update-ref", "refs/heads/main", prot_sw, picked_sw)
    with lanes.bus_lock():
        hd_rec = bus._load_handoffs()
        h_rec = hd_rec["handoffs"][hid_sw]
        h_rec.pop("protected_applied_at", None)
        h_rec.pop("protected_commit", None)
        h_rec["protected_apply_intent"] = {
            "attempt": str(h_rec.get("attempt") or "runner"),
            "prepared_commit": prot_sw,
            "integration_base": picked_sw,
            "targets": {
                "todo/imports.json": {
                    "base_sha256": hashlib.sha256(imp_orig.encode("utf-8")).hexdigest(),
                    "target_sha256": hashlib.sha256(imp_new.encode("utf-8")).hexdigest(),
                }
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd_rec)
    # 4a. Working-tree concurrent edit before reconcile: refuses WITHOUT overwriting the edit.
    (primary / "todo" / "imports.json").write_text('{"local_unsaved": 1}\n')
    r_wt_conflict = bus_cmd(primary, "integrate-apply-protected", hid_sw, check=False)
    assert r_wt_conflict.returncode != 0 and "conflicting changes" in (r_wt_conflict.stdout + r_wt_conflict.stderr)
    assert (primary / "todo" / "imports.json").read_text() == '{"local_unsaved": 1}\n'
    # 4b. Staged index edit before reconcile: also refuses WITHOUT overwriting.
    git(primary, "add", "todo/imports.json")
    r_idx_conflict = bus_cmd(primary, "integrate-apply-protected", hid_sw, check=False)
    assert r_idx_conflict.returncode != 0 and "conflicting changes" in (r_idx_conflict.stdout + r_idx_conflict.stderr)
    assert (primary / "todo" / "imports.json").read_text() == '{"local_unsaved": 1}\n'
    # 4c. Index already matches prot_sw while working file has divergent local edit: MUST refuse without overwriting!
    git(primary, "checkout", prot_sw, "--", "todo/imports.json")
    (primary / "todo" / "imports.json").write_text('{"divergent_wt": 2}\n')
    r_carry_conflict = bus_cmd(primary, "integrate-apply-protected", hid_sw, check=False)
    assert r_carry_conflict.returncode != 0 and "conflicting changes" in (r_carry_conflict.stdout + r_carry_conflict.stderr)
    assert (primary / "todo" / "imports.json").read_text() == '{"divergent_wt": 2}\n'
    # 4d. Branch switch to a branch at prot_sw right after read-tree must NOT reverse the new branch's checkout,
    # and a failed second symbolic-ref call must fail closed (raise BusError).
    git(primary, "checkout", picked_sw, "--", "todo/imports.json")
    git(primary, "branch", "at-prot", prot_sw)
    orig_sub_run = bus.subprocess.run
    sw_after_rt = {"done": False}

    def _switch_to_prot_after_read_tree(cmd, *a, **kw):
        res = orig_sub_run(cmd, *a, **kw)
        if not sw_after_rt["done"] and isinstance(cmd, list) and "read-tree" in cmd and "-m" in cmd:
            sw_after_rt["done"] = True
            git(primary, "checkout", "-q", "at-prot")
        return res

    monkeypatch.setattr(bus.subprocess, "run", _switch_to_prot_after_read_tree)
    monkeypatch.chdir(primary)
    ns_rec = argparse.Namespace(handoff_id=hid_sw, tree=None, attempt=None, message=None)
    assert bus.cmd_integrate_apply_protected(ns_rec, primary) == 0 and sw_after_rt["done"]
    assert (primary / "todo" / "imports.json").read_text() == imp_new
    assert not git(primary, "diff", "--cached", "--name-only").stdout.strip()
    # Now test failed post-read-tree symbolic-ref -> fails closed with BusError.
    git(primary, "checkout", "-q", "main")
    git(primary, "checkout", picked_sw, "--", "todo/imports.json")
    with lanes.bus_lock():
        hd_f = bus._load_handoffs()
        hd_f["handoffs"][hid_sw].pop("protected_applied_at", None)
        hd_f["handoffs"][hid_sw].pop("protected_commit", None)
        hd_f["handoffs"][hid_sw]["protected_apply_intent"] = {
            "attempt": str(hd_f["handoffs"][hid_sw].get("attempt") or "runner"),
            "prepared_commit": prot_sw,
            "integration_base": picked_sw,
            "targets": {
                "todo/imports.json": {
                    "base_sha256": hashlib.sha256(imp_orig.encode("utf-8")).hexdigest(),
                    "target_sha256": hashlib.sha256(imp_new.encode("utf-8")).hexdigest(),
                }
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd_f)
    rt_seen = {"done": False}

    def _fail_sym_after_read_tree(cmd, *a, **kw):
        if rt_seen["done"] and isinstance(cmd, list) and "symbolic-ref" in cmd and "HEAD" in cmd:
            return subprocess.CompletedProcess(cmd, 128, "", "fatal: corrupt HEAD\n")
        res = orig_sub_run(cmd, *a, **kw)
        if isinstance(cmd, list) and "read-tree" in cmd and "-m" in cmd:
            rt_seen["done"] = True
        return res

    monkeypatch.setattr(bus.subprocess, "run", _fail_sym_after_read_tree)
    with pytest.raises(bus.BusError, match="symbolic-ref HEAD failed after"):
        bus.cmd_integrate_apply_protected(ns_rec, primary)
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    # 4e. Switching BEFORE read-tree to a sibling commit with an unrelated committed file and identical protected
    # blobs as picked_sw must restore the sibling checkout cleanly (zero unintended staged edits on sibling-branch).
    git(primary, "checkout", "-q", "-b", "sibling-branch", picked_sw)
    (primary / "sibling_only.txt").write_text("sibling commit\n")
    git(primary, "add", "sibling_only.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "sibling unrelated commit")
    git(primary, "checkout", "-q", "main")
    git(primary, "checkout", picked_sw, "--", "todo/imports.json")
    sib_sw = {"done": False}

    def _switch_to_sibling_before_read_tree(cmd, *a, **kw):
        if not sib_sw["done"] and isinstance(cmd, list) and "read-tree" in cmd and "-m" in cmd:
            sib_sw["done"] = True
            git(primary, "checkout", "-q", "sibling-branch")
        return orig_sub_run(cmd, *a, **kw)

    monkeypatch.setattr(bus.subprocess, "run", _switch_to_sibling_before_read_tree)
    assert bus.cmd_integrate_apply_protected(ns_rec, primary) == 0 and sib_sw["done"]
    assert (primary / "todo" / "imports.json").read_text() == imp_orig
    assert not git(primary, "diff", "--cached", "--name-only").stdout.strip()
    assert not git(primary, "diff", "--name-only").stdout.strip()
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    # 4e-2. Double-switch race: switch to sibling-branch before forward read-tree, then switch BACK to main right
    # before reverse read-tree -> main MUST NOT be reversed (zero staged reversal, imp_new intact).
    git(primary, "checkout", "-q", "main")
    git(primary, "checkout", picked_sw, "--", "todo/imports.json")
    with lanes.bus_lock():
        hd_ds = bus._load_handoffs()
        hd_ds["handoffs"][hid_sw].pop("protected_applied_at", None)
        hd_ds["handoffs"][hid_sw].pop("protected_commit", None)
        hd_ds["handoffs"][hid_sw]["protected_apply_intent"] = {
            "attempt": str(hd_ds["handoffs"][hid_sw].get("attempt") or "runner"),
            "prepared_commit": prot_sw,
            "integration_base": picked_sw,
            "targets": {
                "todo/imports.json": {
                    "base_sha256": hashlib.sha256(imp_orig.encode("utf-8")).hexdigest(),
                    "target_sha256": hashlib.sha256(imp_new.encode("utf-8")).hexdigest(),
                }
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd_ds)
    ds_state = {"stage": 0}

    def _double_switch_hook(cmd, *a, **kw):
        if ds_state["stage"] == 0 and isinstance(cmd, list) and "read-tree" in cmd and "-m" in cmd:
            ds_state["stage"] = 1
            git(primary, "checkout", "-q", "sibling-branch")
            return orig_sub_run(cmd, *a, **kw)
        if ds_state["stage"] == 1 and isinstance(cmd, list) and "read-tree" in cmd and "-m" in cmd:
            # Switch back to main AFTER pre_head has returned, immediately before reverse read-tree executes.
            ds_state["stage"] = 2
            git(primary, "checkout", "-q", "-f", "main")
            return orig_sub_run(cmd, *a, **kw)
        return orig_sub_run(cmd, *a, **kw)

    monkeypatch.setattr(bus.subprocess, "run", _double_switch_hook)
    with pytest.raises(bus.BusError, match="switched back to"):
        bus.cmd_integrate_apply_protected(ns_rec, primary)
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    assert ds_state["stage"] == 2
    assert (primary / "todo" / "imports.json").read_text() == imp_new
    assert not git(primary, "diff", "--cached", "--name-only").stdout.strip()
    assert not git(primary, "diff", "--name-only").stdout.strip()
    # 4e-3. Exact-tip recovery where prot_sw is concurrently reverted immediately before checkout reconciliation
    # MUST refuse success and retain protected_apply_intent.
    git(primary, "checkout", picked_sw, "--", "todo/imports.json")
    with lanes.bus_lock():
        hd_ex = bus._load_handoffs()
        hd_ex["handoffs"][hid_sw].pop("protected_applied_at", None)
        hd_ex["handoffs"][hid_sw].pop("protected_commit", None)
        hd_ex["handoffs"][hid_sw]["protected_apply_intent"] = {
            "attempt": str(hd_ex["handoffs"][hid_sw].get("attempt") or "runner"),
            "prepared_commit": prot_sw,
            "integration_base": picked_sw,
            "targets": {
                "todo/imports.json": {
                    "base_sha256": hashlib.sha256(imp_orig.encode("utf-8")).hexdigest(),
                    "target_sha256": hashlib.sha256(imp_new.encode("utf-8")).hexdigest(),
                }
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd_ex)
    ex_reverted = {"done": False}

    def _revert_before_exact_reconcile(cmd, *a, **kw):
        if not ex_reverted["done"] and isinstance(cmd, list) and "read-tree" in cmd and "-m" in cmd:
            ex_reverted["done"] = True
            git(primary, "checkout", prot_sw, "--", "todo/imports.json")
            git(primary, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", prot_sw)
        return orig_sub_run(cmd, *a, **kw)

    monkeypatch.setattr(bus.subprocess, "run", _revert_before_exact_reconcile)
    with pytest.raises(bus.BusError, match="moved during checkout reconcile|moved during protected recovery"):
        bus.cmd_integrate_apply_protected(ns_rec, primary)
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    assert ex_reverted["done"]
    # Reverted content and clean index + working tree MUST survive the refusal (no staged re-application).
    assert (primary / "todo" / "imports.json").read_text() == imp_orig
    assert not git(primary, "diff", "--cached", "--name-only").stdout.strip()
    assert not git(primary, "diff", "--name-only").stdout.strip()
    hos_ex, _ = _records(four_repo)
    assert not hos_ex[hid_sw].get("protected_applied_at") and hos_ex[hid_sw].get("protected_apply_intent")
    git(primary, "reset", "--hard", prot_sw)
    git(primary, "checkout", "-q", "main")
    # 4f. Descendant recovery where main concurrently reverts prot_sw between survival validation and checkout
    # verification MUST refuse success and retain protected_apply_intent.
    (primary / "later_desc.txt").write_text("descendant\n")
    git(primary, "add", "later_desc.txt")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "descendant commit")
    with lanes.bus_lock():
        hd_d = bus._load_handoffs()
        hd_d["handoffs"][hid_sw].pop("protected_applied_at", None)
        hd_d["handoffs"][hid_sw].pop("protected_commit", None)
        hd_d["handoffs"][hid_sw]["protected_apply_intent"] = {
            "attempt": str(hd_d["handoffs"][hid_sw].get("attempt") or "runner"),
            "prepared_commit": prot_sw,
            "integration_base": picked_sw,
            "targets": {
                "todo/imports.json": {
                    "base_sha256": hashlib.sha256(imp_orig.encode("utf-8")).hexdigest(),
                    "target_sha256": hashlib.sha256(imp_new.encode("utf-8")).hexdigest(),
                }
            },
            "started_at": 1.0,
        }
        bus._atomic_write_json(bus._handoffs_path(), hd_d)
    reverted_mid = {"done": False}

    def _revert_before_desc_diff(cmd, *a, **kw):
        if (not reverted_mid["done"] and isinstance(cmd, list)
                and "diff" in cmd and "--cached" in cmd and "--quiet" in cmd):
            reverted_mid["done"] = True
            git(primary, "-c", "core.hooksPath=/dev/null", "revert", "--no-edit", prot_sw)
        return orig_sub_run(cmd, *a, **kw)

    monkeypatch.setattr(bus.subprocess, "run", _revert_before_desc_diff)
    with pytest.raises(bus.BusError, match="uncommitted/stale|moved during descendant"):
        bus.cmd_integrate_apply_protected(ns_rec, primary)
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    assert reverted_mid["done"]
    hos_d, _ = _records(four_repo)
    assert not hos_d[hid_sw].get("protected_applied_at") and hos_d[hid_sw].get("protected_apply_intent")
    # 4g. Restore clean pre-publication snapshot (stale index+worktree at picked_sw) -> recovery reconciles BOTH!
    git(primary, "reset", "--hard", picked_sw)
    git(primary, "update-ref", "refs/heads/main", prot_sw, picked_sw)
    rec_res = json.loads(bus_cmd(primary, "integrate-apply-protected", hid_sw).stdout)
    assert rec_res["status"] == "applied" and rec_res["commit"] == prot_sw
    assert (primary / "todo" / "imports.json").read_text() == imp_new
    assert not git(primary, "diff", "--cached", "--name-only").stdout.strip()
    assert not git(primary, "diff", "--name-only").stdout.strip()

    # 5. Failed candidate-index ls-files discovery AND removal of previously tracked todo/imports.json
    # both fail closed before publication and leave no applied receipt.
    git(primary, "reset", "--hard", base)
    bus_cmd(primary, "integrate-reject", hid_sw, "--stage", "protected-apply", "--reason", "cleanup")
    hid_gate = json.loads(bus_cmd(
        primary, "handoff", "lane-14", "--base", base, "--head", head, "--astra-receipts", rec,
        "--summary", "gate fail-closed", "--protected-edits", imp_req,
    ).stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid_gate)
    picked_gate = _pick(primary, head)

    def _fail_ls_files(cmd, *a, **kw):
        if isinstance(cmd, list) and "ls-files" in cmd and "todo/imports.json" in cmd:
            return subprocess.CompletedProcess(cmd, 128, "", "fatal: corrupt index\n")
        return orig_sub_run(cmd, *a, **kw)

    monkeypatch.setattr(bus.subprocess, "run", _fail_ls_files)
    ns_gate = argparse.Namespace(handoff_id=hid_gate, tree=None, attempt=None, message=None)
    with pytest.raises(bus.BusError, match="failed to inspect candidate index"):
        bus.cmd_integrate_apply_protected(ns_gate, primary)
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    assert git(primary, "rev-parse", "main").stdout.strip() == picked_gate
    hos_g, _ = _records(four_repo)
    assert not hos_g[hid_gate].get("protected_applied_at")

    # Removal of previously tracked todo/imports.json in candidate index fails closed (no silent Check 42 skip).
    def _empty_ls_files(cmd, *a, **kw):
        if isinstance(cmd, list) and "ls-files" in cmd and "todo/imports.json" in cmd:
            return subprocess.CompletedProcess(cmd, 0, "", "")
        return orig_sub_run(cmd, *a, **kw)

    monkeypatch.setattr(bus.subprocess, "run", _empty_ls_files)
    with pytest.raises(bus.BusError, match="removed previously tracked"):
        bus.cmd_integrate_apply_protected(ns_gate, primary)
    monkeypatch.setattr(bus.subprocess, "run", orig_sub_run)
    assert git(primary, "rev-parse", "main").stdout.strip() == picked_gate
    hos_g2, _ = _records(four_repo)
    assert not hos_g2[hid_gate].get("protected_applied_at")

    # 6. Performance regressions: _ledger_tx_lock enforces a bounded shared deadline for every snapshot/write,
    # and SIGTERM to integrate-apply-protected kills and reaps a detached candidate gate and its nested child.
    sys.path.insert(0, str(primary / "scripts"))
    import importlib as _il
    imp_mod = _il.import_module("imports")
    import time as _t
    with imp_mod._ledger_tx_lock(primary):
        assert imp_mod._DEADLINE is not None and 0 < (imp_mod._DEADLINE - _t.monotonic()) <= 10.5
    assert imp_mod._DEADLINE is None

    # Stall Check 42 with a nested child process, send SIGTERM to integrate-apply-protected, and assert the child exits.
    child_pid_f = four_repo["tmp"] / "gate-child.pid"
    saved_imp_src = (primary / "scripts" / "imports.py").read_text()
    (primary / "scripts" / "imports.py").write_text(
        "#!/usr/bin/env python3\nimport subprocess, sys, time\nfrom pathlib import Path\n"
        "p = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
        f"Path({str(child_pid_f)!r}).write_text(str(p.pid))\n"
        "p.wait()\n"
    )
    git(primary, "add", "scripts/imports.py")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "stalling check42")
    p_term = subprocess.Popen(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"),
         "--repo-root", str(primary), "integrate-apply-protected", hid_gate],
        cwd=primary, env=os.environ.copy(), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, start_new_session=True,
    )
    child_pid = None
    try:
        dl = _t.monotonic() + 15
        while not child_pid_f.exists() and p_term.poll() is None and _t.monotonic() < dl:
            _t.sleep(0.05)
        assert child_pid_f.exists(), "stalling candidate gate did not spawn nested child"
        child_pid = int(child_pid_f.read_text().strip())
        p_term.terminate()
        p_term.wait(timeout=10)
        # Confirm nested child was killed by process-group SIGKILL (not orphaned!).
        dl_dead = _t.monotonic() + 5
        alive = True
        while _t.monotonic() < dl_dead:
            try:
                os.kill(child_pid, 0)
                _t.sleep(0.05)
            except ProcessLookupError:
                alive = False
                break
        assert not alive, f"nested gate child {child_pid} survived SIGTERM of integrate-apply-protected"
    finally:
        if p_term.poll() is None:
            os.killpg(p_term.pid, 9)
            p_term.wait(timeout=5)
        if child_pid is not None:
            with contextlib.suppress(ProcessLookupError, OSError):
                os.kill(child_pid, 9)
        (primary / "scripts" / "imports.py").write_text(saved_imp_src)
        git(primary, "reset", "--hard", picked_gate)
    # 7. Completion regressions: --file-needs is refused in worker checkouts without mutating index/worktree,
    # and protected publication serializes on primary's imports-ledger.lock.
    r_fn = subprocess.run(
        [sys.executable, str(wt14 / "scripts" / "imports.py"), "--root", str(wt14), "--file-needs"],
        capture_output=True, text=True, env={**os.environ, "XDG_STATE_HOME": str(four_repo["state"])},
    )
    assert r_fn.returncode != 0 and "main-only and refused in worker checkout" in (r_fn.stdout + r_fn.stderr), (
        r_fn.stdout + r_fn.stderr
    )
    assert not git(wt14, "status", "--porcelain", "--", "todo/").stdout.strip()
    assert not git(wt14, "diff", "--cached", "--name-only").stdout.strip()

    import fcntl as _fc
    ledg_lock_p = primary / ".git" / "imports-ledger.lock"
    lfd = os.open(str(ledg_lock_p), os.O_CREAT | os.O_RDWR, 0o600)
    _fc.flock(lfd, _fc.LOCK_EX | _fc.LOCK_NB)
    p_ser = None
    try:
        p_ser = subprocess.Popen(
            [sys.executable, str(primary / "scripts" / "lane_bus.py"),
             "--repo-root", str(primary), "integrate-apply-protected", hid_gate],
            cwd=primary, env=os.environ.copy(), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, start_new_session=True,
        )
        _t.sleep(0.35)
        assert p_ser.poll() is None, "protected publication must wait for primary imports-ledger.lock"
    finally:
        _fc.flock(lfd, _fc.LOCK_UN)
        os.close(lfd)
        if p_ser is not None:
            o_s, e_s = p_ser.communicate(timeout=30)
            assert p_ser.returncode == 0, o_s + e_s
    bus_cmd(primary, "release", "lane-14", "--force")




def test_adapted_integrate_done_accepts_earlier_commit_landed_before_pre_integration_main(four_repo, monkeypatch):
    """Watcher finding 2026-12-14 (e545a571f3 shape): when a follow-up handoff's worker range carries
    an earlier commit already landed on main before pre_integration_main_sha (under a prior/superseding
    handoff) plus a new commit landed after pre_integration_main_sha, integrate-done --adapted succeeds,
    while a handoff with zero post-pre_sha coverage is still refused."""
    primary = four_repo["primary"]
    wt1 = four_repo["lane-1"]
    base = git(primary, "rev-parse", "main").stdout.strip()
    bus_cmd(primary, "assign", "lane-1", "--todo", TODO, "--section", "1", "--paths", "src/part_a.c,src/part_b.c")
    # Worker makes commit A (part_a.c) and commit B (part_b.c).
    (wt1 / "src").mkdir(exist_ok=True)
    (wt1 / "src/part_a.c").write_text("int part_a(void) { return 1; }\n")
    git(wt1, "add", "src/part_a.c")
    git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "worker part A")
    (wt1 / "src/part_b.c").write_text("int part_b(void) { return 2; }\n")
    git(wt1, "add", "src/part_b.c")
    git(wt1, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "worker part B")
    head = git(wt1, "rev-parse", "HEAD").stdout.strip()

    # Main already landed an adapted version of part A BEFORE integrate-begin (prior/superseding handoff).
    (primary / "src").mkdir(exist_ok=True)
    (primary / "src/part_a.c").write_text("int part_a(void) { return 1; } /* adapted */\n")
    git(primary, "add", "src/part_a.c")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "main: prior landing of part A")
    pre_sha = git(primary, "rev-parse", "main").stdout.strip()

    rec = fl.write_astra_receipts(wt1, TODO, 1, base, head, prefix="sup", absolute_logs=True)
    r_ho = subprocess.run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "handoff", "lane-1", "--base", base, "--head", head, "--astra-receipts", rec, "--summary", "part A + part B"],
        cwd=wt1, check=False, text=True, capture_output=True,
    )
    assert r_ho.returncode == 0, r_ho.stdout + r_ho.stderr
    hid = json.loads(r_ho.stdout)["handoff"]["handoff_id"]
    bus_cmd(primary, "integrate-begin", hid)

    # Without landing part B after pre_sha, --adapted must STILL refuse (even after an unrelated main commit).
    (primary / "src/unrelated.c").write_text("int u(void) { return 0; }\n")
    git(primary, "add", "src/unrelated.c")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "main: unrelated")
    unrel_tip = git(primary, "rev-parse", "main").stdout.strip()
    monkeypatch.chdir(primary)
    assert bus.main(["--repo-root", str(primary), "integrate-done", hid, "--main-sha", unrel_tip, "--adapted"]) != 0

    # Now main lands part B after pre_sha -> integrate-done --adapted succeeds and frees lane-1.
    (primary / "src/part_b.c").write_text("int part_b(void) { return 2; } /* adapted */\n")
    git(primary, "add", "src/part_b.c")
    git(primary, "-c", "core.hooksPath=/dev/null", "commit", "-qm", "main: land part B")
    tip = git(primary, "rev-parse", "main").stdout.strip()
    assert pre_sha != tip
    r_done = bus_cmd(primary, "integrate-done", hid, "--main-sha", tip, "--adapted", "--note", "superseded part A + part B")
    res = json.loads(r_done.stdout)
    assert res["handoff"]["state"] == "landed"
    assert res["handoff"]["main_sha"] == tip


def test_lane_bus_message_and_poll_accept_mechanics_session(four_repo, monkeypatch):
    """main can send bus messages to lane-10 / mechanics, and lane-10 can poll/ack and reply to main."""
    primary = four_repo["primary"]
    mech_repo = primary.parent / "impossible-os-mechanics"
    git(primary.parent, "clone", "-q", str(primary), str(mech_repo))
    (primary / ".conclave" / "registry.toml").write_text(
        '[[entry]]\nnumber = 10\nname = "mechanics"\nkind = "session"\n'
        'engine = "agy"\nrepository = "../impossible-os-mechanics"\nsession = "impossible-os-mechanics"\n',
        encoding="utf-8",
    )
    # 1. main messages lane-10 and mechanics alias -> both land in lane-10's inbox.
    r1 = bus_cmd(primary, "message", "main", "--to", "lane-10", "--kind", "note", "--summary", "bug from main")
    assert json.loads(r1.stdout)["messages"][0]["to"] == "lane-10"
    r2 = bus_cmd(primary, "message", "main", "--to", "mechanics", "--kind", "note", "--summary", "alias note")
    assert json.loads(r2.stdout)["messages"][0]["to"] == "lane-10"

    # 2. lane-10 polls and acks from its own checkout.
    r_poll = subprocess.run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "poll", "lane-10", "--ack"],
        cwd=mech_repo, check=False, text=True, capture_output=True,
    )
    assert r_poll.returncode == 0, r_poll.stdout + r_poll.stderr
    polled = json.loads(r_poll.stdout)
    assert polled["lane"] == "lane-10" and polled["unread_count"] == 2
    assert [m["payload"]["summary"] for m in polled["messages"]] == ["bug from main", "alias note"]

    r_after = subprocess.run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary), "poll", "mechanics"],
        cwd=mech_repo, check=False, text=True, capture_output=True,
    )
    assert r_after.returncode == 0, r_after.stdout + r_after.stderr
    polled_after = json.loads(r_after.stdout)
    assert polled_after["lane"] == "lane-10" and polled_after["unread_count"] == 0

    # 3. lane-10 replies to main from its checkout.
    r_reply = subprocess.run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "message", "lane-10", "--to", "main", "--kind", "note", "--summary", "fixed on lane-10"],
        cwd=mech_repo, check=False, text=True, capture_output=True,
    )
    assert r_reply.returncode == 0, r_reply.stdout + r_reply.stderr
    reply = json.loads(r_reply.stdout)
    assert reply["messages"][0]["from"] == "lane-10" and reply["messages"][0]["to"] == "main"

    # 4. Spoofing lane-10 from an unrelated worker checkout is refused.
    r_spoof = subprocess.run(
        [sys.executable, str(primary / "scripts" / "lane_bus.py"), "--repo-root", str(primary),
         "message", "lane-10", "--to", "main", "--kind", "note", "--summary", "spoof"],
        cwd=four_repo["lane-1"], check=False, text=True, capture_output=True,
    )
    assert r_spoof.returncode != 0
