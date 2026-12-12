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
    on it nor keeps another lane off it (todo/answers.md Q146)."""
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
    with explicit paths, claim-section with --paths, and assign all refuse it (Q146)."""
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
