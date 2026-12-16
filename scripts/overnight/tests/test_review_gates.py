"""The smart-mechanics review gates (scripts/review_gates.py, the smart-mechanics work, which delivers the redesign-pass detector).

Each gate is exercised on a manifest of receipts built here and, where it reads history, on a small git
repository built here; the judge is a fake `ask`. The operator's checkout is never read or written."""
import hashlib
import json
import time
import os
import pathlib
import subprocess
import sys

import re

import pytest

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import review_gates as g  # noqa: E402
import review_pin as rp  # noqa: E402
import test_review_pin as trp  # noqa: E402

TODO = "todo/x.md"
PIN = {"blocking": ["P1", "P2", "P3"], "pass_cap": 20, "deep_pass_cap": 55}   # the caps every loaded pin has


@pytest.fixture(autouse=True)
def _isolated(tmp_path, monkeypatch):
    monkeypatch.setattr(g, "STATE_DIR", str(tmp_path / "state"))
    monkeypatch.setattr(g, "DESIGN_LEDGER", tmp_path / "design-dispatches.jsonl")
    monkeypatch.delenv("CONCLAVE_JUDGE", raising=False)
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)      # a budget one test spent is never the next one's
    monkeypatch.setattr(g, "classify", lambda *a, **k: None)   # the smart exit's sort: its own tests ask for it


def receipt(kind, head, job, *, rc=0, highest="none", log="", worktree=rp.CLEAN_WORKTREE, index="staged-1", **extra):
    return dict({"ts": 1795170000 + int(hashlib.sha256(job.encode()).hexdigest()[:6], 16) % 1000,
                 "kind": kind, "todo": TODO, "section": 9, "jobId": job, "logFile": log, "head": head,
                 "index_tree": index, "worktree_sha256": worktree, "route": "codex-dispatch.sh", "rc": rc,
                 "pass_checked": True, "highest": highest}, **extra)


def write_manifest(path, rows):
    for i, r in enumerate(rows):
        r["ts"] = 1795170000 + i                    # the order written is the order dispatched
    path.write_text("".join(json.dumps(r) + "\n" for r in rows))
    return path


def transcript(tmp_path, name, findings, highest=None):
    """A transcript as the dispatcher keeps it: progress, the review heading, the findings, HIGHEST (the worst
    finding's level unless given)."""
    if highest is None:
        highest = min((lvl for lvl, _t, _l in findings), default="none")
    body = "".join("- [high] %s: %s (%s)\n  %s\n" % (lvl, title, loc, "because") for lvl, title, loc in findings)
    path = tmp_path / (name + ".out")
    path.write_text("[codex] progress\n%s\n%sHIGHEST: %s\n" % (rp.REVIEW_HEADER, body, highest))
    return str(path)


# ---------------------------------------------------------------------------------------------- one-pass

def test_a_creditable_same_kind_pass_on_an_identical_candidate_is_refused(tmp_path):
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1", prompt_sha256="p1")])
    cand = ("a" * 40, "staged-1", rp.CLEAN_WORKTREE)
    assert "already returned" in g.one_pass("round", TODO, 9, m, cand, "body", "p2")
    assert g.one_pass("performance", TODO, 9, m, cand, "body", "p2") is None       # the next kind runs
    assert g.one_pass("plan", TODO, 9, m, cand, "body", "p2") is None              # plans re-run freely
    # An unstaged repair is another candidate.
    assert g.one_pass("round", TODO, 9, m, ("a" * 40, "staged-1", "f" * 64), "body", "p2") is None


def test_a_rejected_finding_is_judged_again_on_unchanged_code_but_not_the_same_prompt(tmp_path):
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1", prompt_sha256="p1")])
    cand = ("a" * 40, "staged-1", rp.CLEAN_WORKTREE)
    prompt = "[review-kind: round] todo/x.md section 9\nrejected: the lock race because the caller holds it"
    assert g.one_pass("round", TODO, 9, m, cand, prompt, "p2") is None
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1", prompt_sha256="p2")])
    assert "same prompt" in g.one_pass("round", TODO, 9, m, cand, prompt, "p2")


def test_an_incomplete_pass_never_blocks_its_retry(tmp_path):
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1", rc=3)])
    assert g.one_pass("round", TODO, 9, m, ("a" * 40, "staged-1", rp.CLEAN_WORKTREE), "x", "p") is None


# ---------------------------------------------------------------------------------------------- design

def hook_record(tmp_path, repo, sha, at="2026-11-28T11:00:00Z"):
    with open(g.DESIGN_LEDGER, "a") as fh:
        fh.write(json.dumps({"at": at, "repo": str(repo), "todo": TODO, "section": 9, "design_sha256": sha}) + "\n")


def test_a_round_waits_for_a_clean_plan_of_the_newest_hooked_design(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    d1, d2 = "1" * 64, "2" * 64
    m = tmp_path / "m.jsonl"
    write_manifest(m, [])
    assert g.design_gate("round", TODO, 9, m, repo, PIN) is None                  # no hooked design: no refusal
    hook_record(tmp_path, repo, d1)
    assert "no plan pass has reviewed it" in g.design_gate("round", TODO, 9, m, repo, PIN)
    write_manifest(m, [receipt("plan", "a" * 40, "p1", highest="P1", design_sha256=d1)])
    assert "ended at P1" in g.design_gate("round", TODO, 9, m, repo, PIN)
    write_manifest(m, [receipt("plan", "a" * 40, "p1", highest="P1", design_sha256=d1),
                       receipt("plan", "a" * 40, "p2", highest="none", design_sha256=d1)])
    assert g.design_gate("round", TODO, 9, m, repo, PIN) is None
    assert g.design_gate("performance", TODO, 9, m, repo, PIN) is None
    hook_record(tmp_path, repo, d2)                                              # a later design reopens it
    assert "design 222222222222" in g.design_gate("round", TODO, 9, m, repo, PIN)


def test_another_repositorys_design_is_not_this_ones(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    other = tmp_path / "other"
    other.mkdir()
    subprocess.run(["git", "init", "-q", str(other)], check=True, timeout=60)
    hook_record(tmp_path, other, "1" * 64)
    assert g.design_gate("round", TODO, 9, write_manifest(tmp_path / "m.jsonl", []), repo, PIN) is None


def test_the_design_digest_is_of_the_bytes_the_reviewer_is_pointed_at(tmp_path):
    designs = tmp_path / "base" / "designs"
    designs.mkdir(parents=True)
    a, b = b"design A\n", b"design B\n"
    sha_a, sha_b = hashlib.sha256(a).hexdigest(), hashlib.sha256(b).hexdigest()
    (designs / (sha_a + ".md")).write_bytes(a)
    (designs / (sha_b + ".md")).write_bytes(b)
    prompt = lambda sha: "Read the design from %s/%s.md (outside the repository). Design sha256: %s\n" % (designs, sha, sha)
    why, snap = g.verify_design(sha_b, prompt(sha_b), tmp_path)
    assert why is None and pathlib.Path(snap).read_bytes() == b
    # A stale prompt (design A) paired with the current digest (design B) is refused.
    assert "does not name" in g.verify_design(sha_b, prompt(sha_a), tmp_path)[0]
    # A design file edited after the hook hashed it is refused.
    (designs / (sha_b + ".md")).write_bytes(b"edited\n")
    assert "hashes to" in g.verify_design(sha_b, prompt(sha_b), tmp_path)[0]
    assert "64 lowercase" in g.verify_design("XYZ", prompt(sha_b), tmp_path)[0]


def test_the_stamp_waits_on_the_design_until_the_endgame_follow_up_names_it(tmp_path, monkeypatch):
    repo, _git = trp._tmp_repo(tmp_path)
    d = "3" * 64
    hook_record(tmp_path, repo, d)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("plan", "a" * 40, "p1", highest="P2", design_sha256=d)])
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: use == "design-gate")
    assert "design 333333333333" in g.stamp_design_issue(TODO, 9, m, repo, PIN, "")
    rows = [receipt("plan", "a" * 40, "p1", highest="P2", design_sha256=d)] + [
        receipt("round", "a" * 40, "r%d" % i, highest="P2") for i in range(g.review_pin.load_pin()["pass_cap"] - g.ENDGAME_MARGIN)]
    m = write_manifest(tmp_path / "m.jsonl", rows)
    unrelated = "## 10. Follow-up\n\n> **Spawned-by:** section 9 (review)\n\n- [ ] an unrelated round finding\n"
    assert "Spawned-by" in g.stamp_design_issue(TODO, 9, m, repo, PIN, unrelated)
    filed = unrelated + "- [ ] design %s: the open plan findings (p1)\n" % d[:12]
    assert g.stamp_design_issue(TODO, 9, m, repo, PIN, filed) is None


def test_the_stamp_design_predicate_is_report_only_until_its_replay_passes(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    hook_record(tmp_path, repo, "4" * 64)
    m = write_manifest(tmp_path / "m.jsonl", [])
    assert g.stamp_design_issue(TODO, 9, m, repo, PIN, "") is None
    log = (tmp_path / "state" / "mechanics-report.jsonl").read_text()
    assert "design-gate" in log and "refuse stamp" in log


# ---------------------------------------------------------------------------------------------- section base

def test_a_redesign_or_hooked_plan_keeps_the_section_start(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    a = git("rev-parse", "HEAD")
    git("commit", "-q", "--allow-empty", "-m", "code")
    m = write_manifest(tmp_path / "m.jsonl", [receipt("plan", a, "p1")])
    os.chdir(repo)
    assert g.inherit_base(repo, TODO, 9, m, "[review-kind: plan] todo/x.md section 9\nRedesign of: r1\nthe design", "", "") == (a, None)
    assert g.inherit_base(repo, TODO, 9, m, "[review-kind: plan] todo/x.md section 9\nplain replan", "5" * 64, "") == (a, None)
    assert g.inherit_base(repo, TODO, 9, m, "[review-kind: plan] todo/x.md section 9\nplain replan", "", "") == ("", None)   # today's rule, untouched
    # The receipt it writes is what every reader then returns.
    rows = [receipt("plan", a, "p1"), receipt("plan", git("rev-parse", "HEAD"), "p2", inherit_base=a)]
    write_manifest(m, rows)
    assert rp.section_start(m, TODO, 9) == a
    assert rp.plan_start(rows[1]) == a and rp.plan_start(rows[0]) == a


def test_a_redesign_after_a_rewrite_names_its_base(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    git("checkout", "-q", "-b", "old")
    git("commit", "-q", "--allow-empty", "-m", "A")
    stale = git("rev-parse", "HEAD")
    git("checkout", "-q", "-")
    a2 = git("rev-parse", "HEAD")
    m = write_manifest(tmp_path / "m.jsonl", [receipt("plan", stale, "p1")])
    os.chdir(repo)
    base, why = g.inherit_base(repo, TODO, 9, m, "[review-kind: plan] todo/x.md section 9\nRedesign of: r1", "", "")
    assert base == "" and "rewritten" in why
    assert g.inherit_base(repo, TODO, 9, m, "[review-kind: plan] todo/x.md section 9\nRedesign of: r1", "", a2) == (a2, None)


# ---------------------------------------------------------------------------------------------- spiral

def spiral_repo(tmp_path):
    """A: the section starts. B: a fix adds lines 1-3 of lock.py. C: the next fix adds lines 4-6. Each repository
    gets its own gate state, as each section does."""
    tmp_path.mkdir(parents=True, exist_ok=True)
    g.STATE_DIR = str(tmp_path / "state")
    repo, git = trp._tmp_repo(tmp_path)
    heads = Heads()
    for step, lines in enumerate((["a = 1"], ["def stop():", "    kill_pane()", "    return 0"],
                                  ["def rollback():", "    kill_session()", "    return 1"])):
        if step == 1:
            # The section's first reviewed candidate (round r0): the fixes the chain is judged on come after it,
            # so B..C is the second consecutive fix and A'..B the first.
            (repo / "notes.txt").write_text("the section's first candidate\n")
            git("add", "notes.txt")
            git("commit", "-q", "-m", "first candidate")
            heads.pre = git("rev-parse", "HEAD")
        path = repo / "lock.py"
        path.write_text((path.read_text() if path.exists() else "") + "\n".join(lines) + "\n")
        git("add", "lock.py")
        git("commit", "-q", "-m", "step %d" % step)
        heads.append(git("rev-parse", "HEAD"))
    return repo, heads


class Heads(list):
    """The three heads tests name, and `pre`, the first reviewed candidate before the first fix."""
    pre = ""


def judged(fn):
    """A fake judge answering positionally, one entry per new finding sent, through the use's own accept()."""
    def ask(_use, _q, evidence, _schema, root=None, accept=None, **_kw):
        n = sum(1 for line in evidence[0]["text"].splitlines() if re.match(r"^\d+\. ", line))
        answer = fn(n)
        return answer if answer is not None and (accept is None or accept(answer)) else None
    return ask


REAL_CLASSIFY = g.classify
repeats_first = judged(lambda n: {"repeats": [0] * n, "classes": ["a stop kills a pane it did not create"] * n})
new_class = judged(lambda n: {"repeats": [None] * n, "classes": ["a new class"] * n})


def chain(tmp_path, heads, last=("P1", "rollback kills every window", "lock.py:5-5"), **extra):
    t1 = transcript(tmp_path, "w1", [("P1", "stopping a lane kills the operator's pane", "lock.py:2-2")])
    t2 = transcript(tmp_path, "w2", [last])
    first = [receipt("round", heads.pre, "r0", log=transcript(tmp_path, "w0", []))] if getattr(heads, "pre", "") \
        else []
    return [receipt("plan", heads[0], "plan")] + first + [
            receipt("round", heads[1], "r1", highest="P1", log=t1),
            receipt("round", heads[2], "r2", highest="P1", log=t2, **extra)]


def test_a_class_repeated_in_lines_the_last_fix_added_refuses_the_next_round(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)
    assert "two consecutive fixes landed the same finding class" in why and "lock.py:5" in why
    assert "Redesign of: r2" in why and "Replaces:" in why and "--stop" in why
    assert detail["trigger"].startswith("r2#")
    # Stateless: every later round dispatch decides again from the receipts and refuses again.
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]


def test_a_new_class_or_a_repeat_in_older_lines_does_not(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=new_class)[0] is None
    repo, heads = spiral_repo(tmp_path / "b")
    m = write_manifest(tmp_path / "b" / "m.jsonl",
                       chain(tmp_path / "b", heads, last=("P1", "stopping kills the pane", "lock.py:2-2")))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=lambda *a, **k: pytest.fail("no last-fix line: no judge"))\
        == (None, None)


def test_a_judge_failure_leaves_the_receipt_pending_and_admits_the_round(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=lambda *a, **k: None)[0] is None
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]       # judged at the next dispatch


def test_only_a_clean_redesign_plan_for_the_trigger_clears_it(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads)
    m = write_manifest(tmp_path / "m.jsonl", rows)
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)
    tid = detail["trigger"]
    write_manifest(m, rows + [receipt("plan", heads[2], "p2", highest="P1", redesign_of=tid)])
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]        # a blocking redesign: still open
    write_manifest(m, rows + [receipt("plan", heads[2], "p3", highest="none", redesign_of="r2")])
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]        # an unversioned id clears nothing
    write_manifest(m, rows + [receipt("plan", heads[2], "p4", highest="none", redesign_of=tid)])
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None


def test_a_repeat_only_in_the_second_receipt_on_one_head_is_found(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads, last=("P3", "a style note", "lock.py:5-5"))
    rows.append(receipt("performance", heads[2], "perf", highest="P2",
                        log=transcript(tmp_path, "w4", [("P2", "rollback kills every window", "lock.py:5-5")])))
    m = write_manifest(tmp_path / "m.jsonl", rows)

    def by_title(_u, _q, ev, _s, root=None, accept=None, **_k):
        lines = [x for x in ev[0]["text"].splitlines() if re.match(r"^\d+\. ", x)]
        answer = {"repeats": [0 if "rollback kills" in x else None for x in lines], "classes": ["c"] * len(lines)}
        return answer if accept(answer) else None
    assert "Redesign of: perf#" in g.spiral("round", TODO, 9, m, repo, PIN, ask=by_title)[0]


def test_findings_on_dirty_paths_are_never_blamed_and_the_rest_still_are(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    dirty = {"worktree": "d" * 64, "dirty_paths": ["notes\nlock.py", "other.txt"], "dirty_overflow": False}
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads, **dirty))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]       # a newline name is one path
    repo, heads = spiral_repo(tmp_path / "b")
    dirty = {"worktree": "d" * 64, "dirty_paths": ["lock.py"], "dirty_overflow": False}
    m = write_manifest(tmp_path / "b" / "m.jsonl", chain(tmp_path / "b", heads, **dirty))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None
    repo, heads = spiral_repo(tmp_path / "c")
    m = write_manifest(tmp_path / "c" / "m.jsonl", chain(tmp_path / "c", heads, worktree="d" * 64))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None  # no list: unknown


def test_the_judge_sees_titles_only_never_a_file(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    seen = []

    def spy(use, question, evidence, schema, root=None, **kw):
        seen.extend(evidence)
        assert g.mechanics.check_request(use, question, evidence, schema, root) is None
        return repeats_first(use, question, evidence, schema)
    g.spiral("round", TODO, 9, m, repo, PIN, ask=spy)
    assert seen and all("def stop" not in e["text"] for e in seen)


# ---------------------------------------------------------------------------------------------- endgame and CLI

def run_check(tmp_path, repo, manifest, kind, prompt="[review-kind: round] todo/x.md section 9\nbody", act=(),
              extra=()):
    (repo / ".conclave").mkdir(exist_ok=True)
    (repo / ".conclave" / "mechanics.json").write_text(json.dumps(
        {"uses": {u: {"replay": "passed", "evidence": "test", "at": "2026-11-29"} for u in act}}))
    pf = tmp_path / "prompt.txt"
    pf.write_text(prompt)
    env = dict(os.environ, CONCLAVE_DESIGN_LEDGER=str(g.DESIGN_LEDGER))
    env.pop("CONCLAVE_JUDGE", None)
    return subprocess.run([sys.executable, str(REPO / "scripts" / "review_gates.py"), "check", kind, TODO, "9",
                           "--manifest", str(manifest), "--candidate", "%s staged-1 %s" % ("a" * 40, rp.CLEAN_WORKTREE),
                           "--prompt-file", str(pf), "--state-dir", str(tmp_path / "state"), *extra],
                          cwd=str(repo), env=env, capture_output=True, text=True, timeout=120)


def test_a_gate_refuses_only_once_its_replay_is_recorded(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1")])
    done = run_check(tmp_path, repo, m, "round")
    assert done.returncode == 0 and "report-only" in done.stderr
    done = run_check(tmp_path, repo, m, "round", act=("one-pass",))
    assert done.returncode == g.REFUSED and "BLOCK (one-pass)" in done.stderr


def test_from_three_passes_before_the_cap_every_new_refusal_steps_aside(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    rows = [receipt("round", "a" * 40, "r%d" % i) for i in range(g.review_pin.load_pin()["pass_cap"] - g.ENDGAME_MARGIN)]
    m = write_manifest(tmp_path / "m.jsonl", rows)
    done = run_check(tmp_path, repo, m, "round", act=("one-pass", "design-gate", "spiral-detector"))
    assert done.returncode == 0 and "cap rules decide" in done.stderr


def test_a_redesign_plan_reports_its_fields_for_the_receipt(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    a = git("rev-parse", "HEAD")
    m = write_manifest(tmp_path / "m.jsonl", [receipt("plan", a, "p1")])
    done = run_check(tmp_path, repo, m, "plan", prompt="[review-kind: plan] todo/x.md section 9\nRedesign of: r7\n"
                     "Replaces: the cache\nClass: stale handles\nRegression: test_the_cache\nx")
    assert done.returncode == 0, done.stderr
    assert "redesign_of=r7" in done.stdout and ("inherit_base=" + a) in done.stdout


def test_dirty_paths_are_decoded_one_by_one(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    (repo / "a\nb.txt").write_text("x")
    (repo / "c.txt").write_text("y")
    paths, overflow = g.dirty_list(repo)
    assert sorted(paths) == ["a\nb.txt", "c.txt"] and overflow is False


# ---------------------------------------------------------------------------------------------- review scope

def test_the_scope_is_prepended_only_once_its_replay_is_recorded_and_never_drops_a_lens(tmp_path, monkeypatch):
    root = tmp_path / "r"
    (root / "todo").mkdir(parents=True)
    (root / TODO).write_text("# T\n\n## 9. A heuristic gate\n\n- [ ] refuse a shell shape\n\n## 10. Next\n")
    m = write_manifest(tmp_path / "m.jsonl", [])
    answer = {"threat_model": "The writer is not an adversary.", "rejected_classes": ["contrived evasions"]}
    assert g.scope("round", TODO, 9, m, root, ["scripts/x.py"], ask=lambda *a, **k: answer) == ""
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: True)
    text = g.scope("round", TODO, 9, m, root, ["scripts/x.py"], ask=lambda *a, **k: answer)
    assert "Threat model: The writer is not an adversary." in text and "- contrived evasions" in text
    assert "skip" not in text.lower()
    assert g.scope("round", TODO, 9, m, root, [], ask=lambda *a, **k: None) == ""


# ---------------------------------------------------------------------------------------------- dispatcher

def test_the_dispatcher_records_the_new_fields_and_refuses_a_parallel_pass(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    (repo / "untracked.txt").write_text("x")
    done, _prompt = trp._dispatch_in(repo, tmp_path, "round", "HIGHEST: none\n", git("rev-parse", "HEAD"))
    rows = [json.loads(l) for l in (tmp_path / "reviews" / "manifest.jsonl").read_text().splitlines()]
    assert rows[-1]["dirty_paths"] == ["untracked.txt"] and rows[-1]["dirty_overflow"] is False, done.stderr
    # A held section lock is another pass running: report-only here (no replay recorded in the fixture).
    lock_dir = repo / ".git" / "review-locks"        # the section lock lives under git-common-dir
    lock_dir.mkdir(parents=True, exist_ok=True)
    name = hashlib.sha256(b"todo/x.md#9").hexdigest()[:24] + ".lock"
    holder = subprocess.Popen(["flock", str(lock_dir / name), "sleep", "30"])
    try:
        import time
        time.sleep(0.5)
        done, _prompt = trp._dispatch_in(repo, tmp_path, "performance", "HIGHEST: none\n", git("rev-parse", "HEAD"))
        assert "one-pass would refuse" in done.stderr, done.stderr
        (repo / ".conclave").mkdir(exist_ok=True)
        (repo / ".conclave" / "mechanics.json").write_text(json.dumps(
            {"uses": {"one-pass": {"replay": "passed", "evidence": "t", "at": "2026-11-29"}}}))
        git("add", ".conclave/mechanics.json")
        git("commit", "-q", "-m", "act")
        done, _prompt = trp._dispatch_in(repo, tmp_path, "performance", "HIGHEST: none\n", git("rev-parse", "HEAD"))
        assert done.returncode == 2 and "another pass of todo/x.md section 9 is running" in done.stderr
    finally:
        holder.kill()
        holder.wait()


# ---------------------------------------------------------------------------------------------- review round 1

def test_an_explicit_base_never_moves_a_start_that_is_still_on_history(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    a = git("rev-parse", "HEAD")
    git("commit", "-q", "--allow-empty", "-m", "code 1")
    git("commit", "-q", "--allow-empty", "-m", "code 2")
    m = write_manifest(tmp_path / "m.jsonl", [receipt("plan", a, "p1")])
    os.chdir(repo)
    assert g.inherit_base(repo, TODO, 9, m, "[review-kind: plan] todo/x.md section 9\nRedesign of: r1", "", "HEAD") == (a, None)


def test_another_clones_later_design_does_not_hide_this_ones(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    other = tmp_path / "other"
    other.mkdir()
    subprocess.run(["git", "init", "-q", str(other)], check=True, timeout=60)
    hook_record(tmp_path, repo, "6" * 64)
    hook_record(tmp_path, other, "7" * 64)
    m = write_manifest(tmp_path / "m.jsonl", [])
    assert "design 666666666666" in g.design_gate("round", TODO, 9, m, repo, PIN)


def test_a_rejection_in_another_section_is_not_this_sections(tmp_path):
    root = tmp_path / "r"
    (root / ".claude" / "state").mkdir(parents=True)
    (root / ".claude" / "state" / "finding-triage.jsonl").write_text("\n".join(json.dumps(e) for e in [
        {"todo": TODO, "section": 9, "decision": "reject", "title": "nine's", "evidence": "e"},
        {"todo": TODO, "section": 10, "decision": "reject", "title": "ten's", "evidence": "e"},
        {"todo": TODO, "decision": "reject", "title": "no section", "evidence": "e"}]) + "\n")
    got = g.rejected_lines([], TODO, root, 9)
    assert got == ["rejected: nine's because e"]


# ---------------------------------------------------------------------------------------------- review round 2

def test_a_partly_invalid_judge_answer_is_a_failure_not_a_trigger(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    bad = judged(lambda n: {"repeats": [0] * n + [7], "classes": ["a"] * (n + 1)})      # one extra entry
    out_of_range = judged(lambda n: {"repeats": [99] * n, "classes": ["a"] * n})
    blank = judged(lambda n: {"repeats": [0] * n, "classes": [" "] * n})
    for answer in (bad, out_of_range, blank):
        assert g.spiral("round", TODO, 9, m, repo, PIN, ask=answer)[0] is None
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]       # left pending, judged again


def test_past_the_endgame_a_redesign_after_a_rewrite_keeps_the_recorded_start(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    git("checkout", "-q", "-b", "old")
    git("commit", "-q", "--allow-empty", "-m", "A")
    stale = git("rev-parse", "HEAD")
    git("checkout", "-q", "-")
    rows = [receipt("plan", stale, "p1")] + [receipt("round", "a" * 40, "r%d" % i) for i in range(g.review_pin.load_pin()["pass_cap"] - g.ENDGAME_MARGIN)]
    m = write_manifest(tmp_path / "m.jsonl", rows)
    done = run_check(tmp_path, repo, m, "plan", prompt="[review-kind: plan] todo/x.md section 9\nRedesign of: r1\nx")
    assert done.returncode == 0 and ("inherit_base=" + stale) in done.stdout, done.stderr


def test_the_stamp_design_predicate_also_holds_on_the_legacy_route(monkeypatch, tmp_path):
    sys.path.insert(0, str(REPO / ".claude" / "hooks"))
    import section_commit_gate as scg
    monkeypatch.setattr(scg, "_stamped_sections", lambda root, todo: {"9"})
    monkeypatch.setattr(scg, "_design_issue", lambda root, todo, section: ["the newest design is open"])
    monkeypatch.setattr(scg, "_pass_receipts", lambda root, todo, section, kinds=None: ({}, True))
    monkeypatch.setattr(scg, "_legacy_dispatch_evidence", lambda root, todos: (True, ""))
    ok, why = scg._four_dispatch_evidence(tmp_path, [TODO])
    assert ok is False and "the newest design is open" in why


# ---------------------------------------------------------------------------------------------- review round 3

def test_an_answer_that_skips_a_finding_is_a_failure(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    t2 = transcript(tmp_path, "w2b", [("P1", "rollback kills every window", "lock.py:5-5"),
                                      ("P1", "rollback leaks a pane", "lock.py:6-6")])
    rows = chain(tmp_path, heads)
    rows[-1]["logFile"] = t2
    m = write_manifest(tmp_path / "m.jsonl", rows)
    partial = judged(lambda n: {"repeats": [None] * (n - 1), "classes": ["new"] * (n - 1)})   # skips one
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=partial)[0] is None
    both = judged(lambda n: {"repeats": [None, 0], "classes": ["new", "kills a pane"]})
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=both)[0]                 # retried, then judged


def test_the_wave_reader_finds_a_moved_transcript(tmp_path, monkeypatch):
    import importlib.util
    reviews = tmp_path / rp.REVIEWS_TAIL
    reviews.mkdir(parents=True)
    log = reviews / "20261120-101010-1-round-direct.out"
    log.write_text("x\n# Codex Adversarial Review\n- [high] P1: a (a.py:1)\nHIGHEST: P1\nTurn completed (rc=0)\n")
    (reviews / (log.name + ".done")).write_text("0\n")
    monkeypatch.setattr(rp, "REPO", tmp_path)
    spec = importlib.util.spec_from_file_location("env_for_test", str(REPO / "scripts/overnight/review-envelope.py"))
    env = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(env)
    monkeypatch.setattr(env, "_review_pin", lambda: rp)
    out = env.leg_summary({"kind": "round", "jobId": "j", "logFile": "/old/projects/impossible-os/" + rp.REVIEWS_TAIL + log.name})
    assert out["artifact"] == str(log) and out["complete"] is True


def test_a_failed_gate_refuses_a_redesign_plan_but_not_a_round(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    crash = tmp_path / "crash"
    crash.mkdir()
    (crash / "sitecustomize.py").write_text(
        "import sys\nif sys.argv and sys.argv[0].endswith('review_gates.py') and 'check' in sys.argv:\n"
        "    raise SystemExit(7)\n")
    env = {"PYTHONPATH": str(crash)}
    head = git("rev-parse", "HEAD")
    import pathlib as _p
    fake = tmp_path / "companion.js"
    fake.write_text(trp.FAKE_COMPANION)
    (tmp_path / "review.txt").write_text("- LENS plan: clean\nHIGHEST: none\n")
    base = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_REVIEWS_DIR": str(tmp_path / "reviews"),
            "FAKE_PROMPT_OUT": str(tmp_path / "prompt.txt"), "FAKE_REVIEW": str(tmp_path / "review.txt"),
            "REVIEW_BASE": head, **env}
    run = lambda prompt: subprocess.run(["bash", str(REPO / "scripts/codex-dispatch.sh"), prompt], cwd=str(repo),
                                        env=base, capture_output=True, text=True, timeout=120)
    done = run("[review-kind: plan] todo/x.md section 9\nRedesign of: r1\nthe new design")
    assert done.returncode == 2 and "keeps the section start failed" in done.stderr, done.stderr
    done = run("[review-kind: plan] todo/x.md section 9\nan ordinary plan")
    assert "keeps the section start failed" not in done.stderr, done.stderr
    assert _p.Path(tmp_path / "prompt.txt").exists()                            # the ordinary plan ran


# ---------------------------------------------------------------------------------------------- the redesign

def test_a_receipt_longer_than_one_batch_is_judged_in_full(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    many = [("P2", "finding %d %s" % (i, "x" * 400), "lock.py:5-5") for i in range(20)]
    many.append(("P1", "rollback kills every window", "lock.py:5-5"))
    rows = chain(tmp_path, heads)
    rows[-1]["logFile"] = transcript(tmp_path, "long", many)
    m = write_manifest(tmp_path / "m.jsonl", rows)
    batches = []

    def only_last(_u, _q, ev, _s, root=None, accept=None, **_k):
        lines = [x for x in ev[0]["text"].splitlines() if re.match(r"^\d+\. ", x)]
        batches.append(len(lines))
        answer = {"repeats": [0 if "rollback kills" in x else None for x in lines], "classes": ["c"] * len(lines)}
        return answer if accept(answer) else None
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=only_last)[0]
    assert len(batches) > 1 and sum(batches) == 21


def test_an_unreadable_transcript_is_pending_and_its_restoration_finds_the_trigger(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads)
    real = rows[-1]["logFile"]
    rows[-1]["logFile"] = str(tmp_path / "gone.out")
    m = write_manifest(tmp_path / "m.jsonl", rows)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None
    rows[-1]["logFile"] = real
    write_manifest(m, rows)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]


def test_a_cut_response_is_not_a_clean_verdict(tmp_path, monkeypatch):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    monkeypatch.setattr(rp, "read_final_response_complete", lambda path: ("- [high] P1: x (lock.py:5-5)", True))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None    # undecided: admitted




def test_a_receipt_judged_before_an_earlier_one_published_is_judged_again(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    full = chain(tmp_path, heads)
    early = [full[0], full[2]]                                                           # r1 has not published
    m = write_manifest(tmp_path / "m.jsonl", early)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None  # no predecessor yet
    write_manifest(m, full)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]


def test_the_version_follows_the_matched_findings_not_their_wording(tmp_path):
    a = g._version([[["r2", 0], ["r1", 0]]])
    assert a == g._version([[["r2", 0], ["r1", 0]]])
    assert a != g._version([[["r2", 1], ["r1", 0]]])                                   # moved to a same-title twin
    assert a != g._version([[["r2", 0], ["r1", 0]], [["r2", 1], ["r1", 0]]])           # an added match


def test_an_unknown_spend_is_no_endgame(tmp_path):
    bad = tmp_path / "dir.jsonl"
    bad.mkdir()
    assert g.endgame_or_false(bad, TODO, 9) is False


def test_the_backward_search_skips_a_divergent_head_to_a_shared_ancestor(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    shared = git("rev-parse", "HEAD")
    git("checkout", "-q", "-b", "side")
    git("commit", "-q", "--allow-empty", "-m", "divergent")
    side = git("rev-parse", "HEAD")
    git("checkout", "-q", "-")
    git("commit", "-q", "--allow-empty", "-m", "main")
    assert g.is_ancestor(repo, shared, "HEAD") is True and g.is_ancestor(repo, side, "HEAD") is False
    with pytest.raises(g.Indeterminate):
        g.is_ancestor(repo, "f" * 40, "HEAD")


def test_earlier_findings_reach_the_judge_with_their_descriptions(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    seen = []

    def spy(u, q, ev, s, root=None, accept=None, **k):
        seen.extend(ev)
        return repeats_first(u, q, ev, s, root=root, accept=accept)
    g.spiral("round", TODO, 9, m, repo, PIN, ask=spy)
    assert any("stopping a lane kills the operator's pane -- because" in e["text"] for e in seen)


# ---------------------------------------------------------------------------------------------- redesign review


def test_a_failed_save_still_enforces_the_refusal_just_reached(tmp_path, monkeypatch):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    real = os.replace
    monkeypatch.setattr(os, "replace", lambda a, b: (_ for _ in ()).throw(OSError("disk full")))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]
    monkeypatch.setattr(os, "replace", real)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]       # judged again, saved now




def test_a_match_beyond_the_first_group_of_earlier_findings_is_found(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    t1 = transcript(tmp_path, "w1big", [("P2", "earlier finding %d %s" % (i, "y" * 150), "lock.py:2-2")
                                        for i in range(400)] + [("P1", "THE MATCH", "lock.py:2-2")])
    rows = chain(tmp_path, heads)
    rows[2]["logFile"] = t1
    m = write_manifest(tmp_path / "m.jsonl", rows)
    groups = []

    def finds_the_match(_u, _q, ev, _s, root=None, accept=None, **_k):
        groups.append(1)
        n = sum(1 for x in ev[0]["text"].splitlines() if re.match(r"^\d+\. ", x))
        idx = None
        for e in ev[1:]:
            for line in e["text"].splitlines():
                if "THE MATCH" in line:
                    idx = int(line.split(".", 1)[0])
        answer = {"repeats": [idx] * n, "classes": ["c"] * n}
        return answer if accept(answer) else None
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=finds_the_match)[0]
    assert len(groups) > 1


def test_an_unreadable_tree_is_indeterminate_not_an_absent_path(tmp_path, monkeypatch):
    repo, heads = spiral_repo(tmp_path)
    real = g.git_strict

    def broken(root, *args, **k):
        if args[0] == "ls-tree":
            raise g.Indeterminate("tree object missing")
        return real(root, *args, **k)
    monkeypatch.setattr(g, "git_strict", broken)
    with pytest.raises(g.Indeterminate):
        g.last_fix_lines(repo, heads[1], heads[2], "lock.py", 5, 5)
    monkeypatch.setattr(g, "git_strict", real)
    assert g.last_fix_lines(repo, heads[1], heads[2], "absent.py", 1, 1) == []





def test_the_judges_output_files_failing_is_a_failed_call(tmp_path, monkeypatch):
    import tempfile as tf
    monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "judge.py"))
    (tmp_path / "judge.py").write_text("print('{}')\n")
    monkeypatch.setattr(tf, "TemporaryFile", lambda *a, **k: (_ for _ in ()).throw(OSError("no space")))
    assert g.mechanics.ask("spiral-detector", "q", [g.mechanics.excerpt("x", "y")], g.SPIRAL_SCHEMA,
                           root=tmp_path) is None


def test_one_section_spelt_two_ways_shares_one_lock(tmp_path):
    repo, git = trp._tmp_repo(tmp_path)
    lock_dir = repo / ".git" / "review-locks"        # the section lock lives under git-common-dir
    lock_dir.mkdir(parents=True, exist_ok=True)
    name = hashlib.sha256(b"todo/x.md#9").hexdigest()[:24] + ".lock"
    holder = subprocess.Popen(["flock", str(lock_dir / name), "sleep", "30"])
    try:
        import time as _t
        _t.sleep(0.5)
        fake = tmp_path / "companion.js"
        fake.write_text(trp.FAKE_COMPANION)
        (tmp_path / "review.txt").write_text("HIGHEST: none\n")
        env = {**os.environ, "CODEX_COMPANION_PATH": str(fake), "CODEX_REVIEWS_DIR": str(tmp_path / "reviews"),
               "FAKE_PROMPT_OUT": str(tmp_path / "prompt.txt"), "FAKE_REVIEW": str(tmp_path / "review.txt"),
               "REVIEW_BASE": git("rev-parse", "HEAD")}
        done = subprocess.run(["bash", str(REPO / "scripts/codex-dispatch.sh"),
                               "[review-kind: round] todo/x.md section 09\nReview it."], cwd=str(repo), env=env,
                              capture_output=True, text=True, timeout=120)
        assert "one-pass would refuse" in done.stderr, done.stderr
    finally:
        holder.kill()
        holder.wait()


def test_judge_output_that_is_not_utf8_or_too_long_is_a_failed_call(tmp_path, monkeypatch):
    schema = {"type": "object", "additionalProperties": False, "required": ["v"], "properties": {"v": {"type": "string"}}}
    for body in ("import sys; sys.stdout.buffer.write(b'{\\\"v\\\": \\\"a\\xff\\\"}')",
                 "import sys; sys.stdout.write('{\"v\": \"a\"}' + ' ' * (1 << 20))"):
        (tmp_path / "judge.py").write_text("import sys\nsys.stdin.read()\n" + body + "\n")
        monkeypatch.setenv("CONCLAVE_JUDGE", str(tmp_path / "judge.py"))
        assert g.mechanics.ask("spiral-detector", "q", [g.mechanics.excerpt("x", "y")], schema, root=tmp_path) is None


def test_any_failure_admits_the_round_as_before_the_gate(tmp_path, monkeypatch):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=judged(lambda n: None))[0] is None   # judge failed
    monkeypatch.setattr(g, "git_strict", lambda *a, **k: (_ for _ in ()).throw(g.Indeterminate("git down")))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None         # git failed
    assert g.spiral("performance", TODO, 9, m, repo, PIN, ask=repeats_first)[0] is None   # only rounds


def test_an_undecided_wave_is_admitted_but_reported_undecided(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=judged(lambda n: None))
    assert why is None and detail["indeterminate"]
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=new_class) == (None, None)   # decided: clean


def test_the_replay_fails_when_a_negative_wave_goes_undecided(monkeypatch):
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    monkeypatch.setattr(rpl.g, "spiral", lambda *a, **k: (None, {"indeterminate": "judge failed"}))
    monkeypatch.setattr(rpl.g, "section_receipts", lambda *a, **k: [
        {"head": h, "kind": "round", "_complete": True, "jobId": h} for h in ("a", "b", "c")])
    fired, decided_waves, undecided = rpl._triggers("todo/x.md", 9, PIN)
    # An undecided wave is never credited as judged (section 78 round 4): nothing decided, both waves undecided.
    assert fired == {} and decided_waves == 0 and [u["head"] for u in undecided] == ["b", "c"]


def test_the_spiral_replay_cuts_each_wave_where_the_next_begins(monkeypatch):
    """A late retry on an earlier head (A, B, C, then B again) never pulls C into B's cut: each cut ends on its own
    wave, and every wave is decided once."""
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    judged = []

    def spiral(kind, todo, section, cut, root, pin, deadline=None):
        rows = [json.loads(line) for line in open(cut)]
        incomplete = {"c-failed"}               # the failed attempt below; every other fixture row is complete
        judged.append(rpl.g.reviewed_heads([dict(r, _complete=r["jobId"] not in incomplete) for r in rows])[-1])
        return None, None
    monkeypatch.setattr(rpl.g, "spiral", spiral)
    monkeypatch.setattr(rpl.g, "section_receipts", lambda *a, **k: [
        {"head": h, "kind": "round", "_complete": True, "jobId": j} for h, j in
        (("a", "1"), ("b", "2"), ("c", "3"), ("b", "4"))])
    fired, decided_waves, undecided = rpl._triggers("todo/x.md", 9, PIN)
    assert judged == ["b", "c"] and decided_waves == 2 and undecided == []
    # A plan and a failed attempt on C before B's round do not cut B's wave short.
    judged.clear()
    monkeypatch.setattr(rpl.g, "section_receipts", lambda *a, **k: [
        {"head": "a", "kind": "round", "_complete": True, "jobId": "1"},
        {"head": "c", "kind": "plan", "_complete": True, "jobId": "2"},
        {"head": "c", "kind": "round", "_complete": False, "jobId": "c-failed"},
        {"head": "b", "kind": "round", "_complete": True, "jobId": "4"},
        {"head": "c", "kind": "round", "_complete": True, "jobId": "5"}])
    fired, decided_waves, undecided = rpl._triggers("todo/x.md", 9, PIN)
    assert judged == ["b", "c"] and decided_waves == 2 and undecided == []


def test_an_unattributable_blocking_receipt_is_undecided_not_clean(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads, worktree="d" * 64))   # dirty, no list
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)
    assert why is None and detail["indeterminate"].startswith("unattributable")


def test_a_bracketed_severity_is_read_and_an_unreadable_blocking_response_is_undecided(tmp_path):
    assert g.parse_findings("- [medium] [P2] a thing (a.py:1-2)")[0]["level"] == "P2"
    log = tmp_path / "odd.out"
    log.write_text("%s\n- a finding in no known shape\nHIGHEST: P2\n" % rp.REVIEW_HEADER)
    with pytest.raises(g.Indeterminate):
        g.findings_strict({"jobId": "x", "logFile": str(log)})


def test_a_concurrent_pass_is_refused_even_in_the_endgame(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    rows = [receipt("round", "a" * 40, "r%d" % i) for i in range(30)]       # past any cap
    m = write_manifest(tmp_path / "m.jsonl", rows)
    (repo / ".conclave").mkdir(exist_ok=True)
    (repo / ".conclave" / "mechanics.json").write_text(json.dumps(
        {"uses": {"one-pass": {"replay": "passed", "evidence": "t", "at": "2026-11-29"}}}))
    done = subprocess.run([sys.executable, str(REPO / "scripts" / "review_gates.py"), "busy", TODO, "9",
                           "--manifest", str(m), "--state-dir", str(tmp_path / "state")], cwd=str(repo),
                          capture_output=True, text=True, timeout=60)
    assert done.returncode == g.REFUSED and "BLOCK (one-pass)" in done.stderr


# ---------------------------------------------------------------------------------------------- section 78 round

def test_a_lens_named_after_the_level_is_no_part_of_the_title():
    """2026-12-16: a completion pass wrote "[P3][plan-delivery]", none of its findings could be read, and none was
    filed. The scope tag the spawner strips stays in the title."""
    found = g.parse_findings("- [low] [P3][plan-delivery] Late (a/b.c:2-4)\n  why\n"
                                  "- [medium] [P2] Plain (a/b.c:5)\n- [high] P1 [settled] Old (a/b.c:6)\n"
                                  "- [low] [P3][settled] Older (a/b.c:7)\n")
    assert [(f["level"], f["title"], f["locs"]) for f in found] == [
        ("P3", "Late", [("a/b.c", 2, 4)]), ("P2", "Plain", [("a/b.c", 5, 5)]),
        ("P1", "[settled] Old", [("a/b.c", 6, 6)]), ("P3", "[settled] Older", [("a/b.c", 7, 7)])]


def test_a_finding_the_parser_cannot_read_makes_the_receipt_undecided(tmp_path):
    log = tmp_path / "mixed.out"
    log.write_text("%s\n- [medium] a P2 finding tagged at its end P2\n- [low] P3: a small one (a.py:1)\n"
                   "HIGHEST: P2\n" % rp.REVIEW_HEADER)
    with pytest.raises(g.Indeterminate):
        g.findings_strict({"jobId": "x", "logFile": str(log)})
    log.write_text("%s\n- [high] P1: one (a.py:1)\n- [low] P3: two (a.py:2)\nHIGHEST: P1\n" % rp.REVIEW_HEADER)
    assert [f["ordinal"] for f in g.findings_strict({"jobId": "x", "logFile": str(log)})] == [0, 1]


def test_only_the_first_body_line_declares_a_redesign():
    assert g.redesign_of("[review-kind: plan] t section 9\nRedesign of: r1#abc\nthe design") == "r1#abc"
    assert g.redesign_of("[review-kind: plan] t section 9\n\nRedesign of: r1#abc\n") == "r1#abc"
    assert g.redesign_of("[review-kind: plan] t section 9\nan ordinary plan\nhistory:\nRedesign of: r1#abc\n") is None


# ---------------------------------------------------------------------------------------------- section 78 round 4

def test_a_pass_still_publishing_its_success_holds_off_its_retry(tmp_path, monkeypatch):
    cand = ("a" * 40, "staged-1", rp.CLEAN_WORKTREE)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1", parent="broker-1", done_file=True)])
    monkeypatch.setattr(rp, "receipt_complete", lambda r: False)          # the broker has not published yet
    monkeypatch.setattr(rp, "_pending_success", lambda r: r.get("jobId") == "r1")
    assert "still publishing" in g.one_pass("round", TODO, 9, m, cand, "x", "p")
    monkeypatch.setattr(rp, "_pending_success", lambda r: False)         # published as a failure: the retry runs
    assert g.one_pass("round", TODO, 9, m, cand, "x", "p") is None


def test_a_success_published_between_the_two_reads_still_refuses_the_retry(tmp_path, monkeypatch):
    """Broker status absent when the reservation is read, published before completion is read: the fresh
    completion read sees it (the cached value from the manifest read would not)."""
    cand = ("a" * 40, "staged-1", rp.CLEAN_WORKTREE)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1", parent="broker-1", done_file=True)])
    published = {"done": False}

    def pending(r):
        published["done"] = True              # the broker publishes right after this read
        return False
    monkeypatch.setattr(rp, "_pending_success", pending)
    monkeypatch.setattr(rp, "receipt_complete", lambda r: published["done"])
    assert "already returned" in g.one_pass("round", TODO, 9, m, cand, "x", "p")


def test_a_design_from_a_removed_worktree_still_gates_its_clone(tmp_path):
    repo, _git = trp._tmp_repo(tmp_path)
    common = subprocess.run(["git", "-C", str(repo), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                            capture_output=True, text=True, check=True, timeout=60).stdout.strip()
    with open(g.DESIGN_LEDGER, "a") as fh:        # written by a linked worktree that has since been removed
        fh.write(json.dumps({"at": "2026-11-28T11:00:00Z", "repo": str(tmp_path / "gone-worktree"),
                             "repo_common_dir": common, "todo": TODO, "section": 9, "design_sha256": "1" * 64}) + "\n")
    assert "no plan pass has reviewed it" in g.design_gate("round", TODO, 9, write_manifest(tmp_path / "m.jsonl", []),
                                                           repo, PIN)
    other = tmp_path / "other"
    subprocess.run(["git", "init", "-q", str(other)], check=True, timeout=60)
    assert not g.same_repository(repo, str(tmp_path / "gone"), str(other / ".git"))


# ---------------------------------------------------------------------------------------------- section 78 performance

def test_spiral_attribution_blames_each_path_once_and_stops_judging_once_all_match(tmp_path, monkeypatch):
    repo, heads = spiral_repo(tmp_path)
    t1 = transcript(tmp_path, "w1", [("P1", "stopping a lane kills the operator's pane", "lock.py:2-2"),
                                     ("P1", "stopping leaks the pane", "lock.py:3-3")])
    t2 = transcript(tmp_path, "w2", [("P1", "rollback kills every window", "lock.py:5-5"),
                                     ("P1", "rollback leaks the session", "lock.py:4-6")])
    m = write_manifest(tmp_path / "m.jsonl", [receipt("plan", heads[0], "plan"),
                                              receipt("round", heads[1], "r1", highest="P1", log=t1),
                                              receipt("round", heads[2], "r2", highest="P1", log=t2)])
    g._FIX_COMMITS.clear(); g._PATH_AT.clear()
    calls = []
    real = g.git_strict
    monkeypatch.setattr(g, "git_strict", lambda root, *a, **k: calls.append(a[0]) or real(root, *a, **k))
    monkeypatch.setattr(g, "EARLIER_CHUNK_CHARS", 10)          # one earlier finding per chunk
    monkeypatch.setattr(g, "EARLIER_CHUNKS", 1)                # and one chunk per group: two groups below
    asked = []

    def ask(*a, **k):
        asked.append(k.get("deadline"))
        return repeats_first(*a, **k)
    earlier_extra = transcript(tmp_path, "w0", [("P1", "an older finding", "lock.py:1-1")])
    rows = [json.loads(line) for line in open(m)]
    rows.insert(1, receipt("round", heads.pre, "r0", highest="P1", log=earlier_extra))
    write_manifest(m, rows)
    budget = time.monotonic() + 600
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=ask, deadline=budget)
    # One blame, one rev-list and one ls-tree per wave: the newest wave's fix, and the fix before it.
    assert why and calls.count("blame") == 2 and calls.count("rev-list") == 2 and calls.count("ls-tree") == 2
    assert len(asked) == 1 and asked[0] == budget, "the second group is not asked once every finding matched"


def test_rejected_lines_stop_at_the_first_heading(tmp_path):
    log = tmp_path / "t.out"
    log.write_text("prompt\nrejected: x because y\n# Codex Adversarial Review\nrejected: not from the prompt\n"
                   + "z" * 100000 + "\n")
    rows = [receipt("round", "a" * 40, "r1", log=str(log))]
    assert g.rejected_lines(rows, TODO, tmp_path, 9) == ["rejected: x because y"]


def test_one_manifest_read_serves_every_gate_but_completion_is_read_fresh(tmp_path, monkeypatch):
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1")])
    opened = []
    real_open = open
    monkeypatch.setattr("builtins.open", lambda f, *a, **k: (opened.append(str(f)) if str(f) == str(m) else None)
                        or real_open(f, *a, **k))
    g._SECTION_ROWS.clear()
    state = {"done": False}
    monkeypatch.setattr(rp, "receipt_complete", lambda r: state["done"])
    assert not g.section_receipts(m, TODO, 9)[0]["_complete"]
    state["done"] = True
    assert g.section_receipts(m, TODO, 9)[0]["_complete"] and opened.count(str(m)) == 1


def test_spiral_git_reads_share_the_gate_deadline(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    g._FIX_COMMITS.clear(); g._PATH_AT.clear(); g._SECTION_ROWS.clear()
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first, deadline=time.monotonic() - 1)
    assert why is None and "budget" in detail["indeterminate"]
    assert g._GATE_DEADLINE is None, "the deadline ends with the decision"
    why, _ = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first, deadline=time.monotonic() + 60)
    assert why


def test_a_damaged_line_is_cached_with_the_rows_and_refuses_only_strict_reads(tmp_path):
    m = tmp_path / "m.jsonl"
    good = json.dumps(receipt("round", "a" * 40, "r1"))
    m.write_text(good + "\n" + '{"todo": "%s", "section": 9, "kind": "rou' % TODO + "\n")
    g._SECTION_ROWS.clear()
    assert len(g.section_receipts(m, TODO, 9)) == 1
    with pytest.raises(g.Indeterminate):
        g.section_receipts(m, TODO, 9, strict=True)
    assert len(g._SECTION_ROWS) == 1, "one cached read serves both"


def test_the_dispatchers_spend_and_cap_decide_the_endgame_without_a_rescan(tmp_path):
    """Given --spent and --cap (the locked admission's own numbers), check takes the endgame from them: a manifest
    holding no passes at all still reads as past the endgame, and one short of it does not."""
    repo, _git = trp._tmp_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1")])   # one pass: one-pass refuses
    cap = g.review_pin.load_pin()["pass_cap"]
    late = run_check(tmp_path, repo, m, "round", act=("one-pass",),
                     extra=("--spent", str(cap - g.ENDGAME_MARGIN), "--cap", str(cap)))
    assert late.returncode == 0 and "cap rules decide" in late.stderr, late.stderr
    early = run_check(tmp_path, repo, m, "round", act=("one-pass",),
                      extra=("--spent", str(cap - g.ENDGAME_MARGIN - 1), "--cap", str(cap)))
    assert early.returncode == g.REFUSED and "already returned" in early.stderr, early.stderr


# ---------------------------------------------------------------------------------------------- section 84 round

def test_one_gate_budget_from_entry_covers_every_gate(tmp_path, monkeypatch):
    """A slow earlier gate spends the shared budget: the spiral detector inherits what is left (nothing), takes its
    undecided path, and plain git reads return nothing once the budget is spent."""
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    g._FIX_COMMITS.clear(); g._PATH_AT.clear(); g._SECTION_ROWS.clear()
    monkeypatch.setattr(g, "_GATE_DEADLINE", time.monotonic() - 1)        # set at entry, spent by an earlier gate
    assert g.git(repo, "rev-parse", "HEAD") is None
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)
    assert why is None and "budget" in detail["indeterminate"]
    assert g._GATE_DEADLINE is not None and g._GATE_DEADLINE < time.monotonic(), "the outer budget is kept"
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)
    assert g.git(repo, "rev-parse", "HEAD")


def test_check_starts_the_gate_budget_at_entry(tmp_path, monkeypatch):
    seen = {}
    monkeypatch.setattr(g, "GATE_BUDGET_SECS", 0.2)
    monkeypatch.setattr(g, "design_gate", lambda *a, **k: time.sleep(0.3))          # a slow earlier gate
    monkeypatch.setattr(g, "stop_gate", lambda *a, **k: seen.update(left=k["deadline"] - time.monotonic()) or (None, None))
    monkeypatch.setattr(g.review_pin, "load_pin", lambda: PIN)
    pf = tmp_path / "p.txt"
    pf.write_text("[review-kind: round] todo/x.md section 9\nbody")
    m = write_manifest(tmp_path / "m.jsonl", [])
    args = type("A", (), {"kind": "round", "todo": TODO, "section": "9", "manifest": m, "candidate": "a b c",
                          "prompt_file": str(pf), "prompt_sha": "", "design_sha": "", "explicit_base": "",
                          "spent": 0, "cap": 20})()
    g.check(args, tmp_path)
    assert seen["left"] <= 0, "the spiral detector does not get a fresh budget after a slow earlier gate"
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)


def test_repository_discovery_counts_against_the_gate_budget(tmp_path, monkeypatch):
    seen = {}
    real_git = g.git
    monkeypatch.setattr(g, "GATE_BUDGET_SECS", 0.3)
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)

    def slow_git(root, *a, **k):
        if a[:2] == ("rev-parse", "--show-toplevel"):
            time.sleep(0.4)                               # a slow repository discovery
        return real_git(root, *a, **k)
    monkeypatch.setattr(g, "git", slow_git)
    monkeypatch.setattr(g, "stop_gate", lambda *a, **k: seen.update(left=k["deadline"] - time.monotonic()) or (None, None))
    monkeypatch.setattr(g.review_pin, "load_pin", lambda: PIN)
    pf = tmp_path / "p.txt"
    pf.write_text("[review-kind: round] todo/x.md section 9\nbody")
    m = write_manifest(tmp_path / "m.jsonl", [])
    g.main(["check", "round", TODO, "9", "--manifest", str(m), "--candidate", "a b c", "--prompt-file", str(pf),
            "--spent", "0", "--cap", "20", "--state-dir", str(tmp_path / "state")])
    assert seen["left"] <= 0, "discovery is inside the one budget"
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)


def test_scope_stops_reading_transcripts_once_the_budget_is_spent(tmp_path, monkeypatch):
    root = tmp_path
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r%d" % i) for i in range(5)])
    read = []
    monkeypatch.setattr(g, "section_text", lambda *a: g.mechanics.excerpt("s", "x"))
    monkeypatch.setattr(g, "findings_of", lambda r: read.append(r["jobId"]) or [])
    monkeypatch.setattr(g.review_pin, "receipt_complete", lambda r: True)
    monkeypatch.setattr(g, "_GATE_DEADLINE", time.monotonic() - 1)
    g.scope("round", TODO, 9, m, root, [], ask=lambda *a, **k: None)
    assert read == [], "no transcript is opened after the budget is spent"
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)


def test_an_unknown_ancestry_answer_never_lets_an_override_replace_the_start(tmp_path, monkeypatch):
    monkeypatch.setattr(g.review_pin, "section_start", lambda *a: "s" * 40)
    monkeypatch.setattr(g.review_pin, "section_base", lambda root, todo, section, start: start)
    calls = []

    def ancestry(root, a, b):
        calls.append(a)
        raise g.Indeterminate("git merge-base timed out")
    monkeypatch.setattr(g, "is_ancestor", ancestry)
    base, why = g.inherit_base(tmp_path, TODO, 9, tmp_path / "m.jsonl", "[review-kind: plan] x\nRedesign of: t#v",
                               "", "o" * 40)
    assert base == "" and "could not be read" in why and calls == ["s" * 40]


# ---------------------------------------------------------------------------------------------- section 84 performance

def test_a_clean_wave_reads_none_of_the_sections_history(tmp_path, monkeypatch):
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads, last=("P3", "a note", "lock.py:5-5"))
    rows[-1]["highest"] = "P3"
    m = write_manifest(tmp_path / "m.jsonl", rows)
    g._FIX_COMMITS.clear(); g._PATH_AT.clear(); g._SECTION_ROWS.clear()
    read = []
    real = g.findings_strict
    monkeypatch.setattr(g, "findings_strict", lambda r: read.append(r["jobId"]) or real(r))
    why, _ = g.spiral("round", TODO, 9, m, repo, {"blocking": ["P1", "P2"]}, ask=repeats_first,
                      deadline=time.monotonic() + 60)
    assert why is None and "r1" not in read, "the earlier wave's transcript is never read for a clean wave"


def test_an_expired_scope_never_opens_the_ledger(tmp_path, monkeypatch):
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", "a" * 40, "r1")])
    monkeypatch.setattr(g, "section_text", lambda *a: g.mechanics.excerpt("s", "x"))
    monkeypatch.setattr(g, "_GATE_DEADLINE", time.monotonic() - 1)
    opened = []
    real_open = open
    monkeypatch.setattr("builtins.open", lambda f, *a, **k: (opened.append(str(f)) if "finding-triage" in str(f)
                                                                else None) or real_open(f, *a, **k))
    assert g.scope("round", TODO, 9, m, tmp_path, [], ask=lambda *a, **k: pytest.fail("no judge once expired")) == ""
    assert opened == []
    monkeypatch.setattr(g, "_GATE_DEADLINE", None)


def test_a_fifo_in_place_of_the_ledger_never_blocks_scope(tmp_path):
    state = tmp_path / ".claude" / "state"
    state.mkdir(parents=True)
    os.mkfifo(state / "finding-triage.jsonl")                    # no writer: a blocking open would wait forever
    started = time.monotonic()
    assert g.rejected_lines([], TODO, tmp_path, 9) == []
    assert time.monotonic() - started < 2


# ---------------------------------------------------------------------------------------------- section 81

def test_one_fix_repeating_a_class_no_longer_stops_the_chain(tmp_path):
    """The spiral detector's threshold: one repeat in one fix fired in 3 of 5 healthy chains, so a stop needs
    two consecutive fixes to land the class. With r1 on the section's first candidate there is one fix only."""
    repo, heads = spiral_repo(tmp_path)
    heads.pre = ""
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=lambda *a, **k: pytest.fail("nothing eligible: no judge")) \
        == (None, None)


def test_the_judge_sees_only_the_previous_fixs_findings(tmp_path):
    """An older match must not hide or fake a consecutive repeat: the earlier set is the wave before's findings
    in lines its own fix added, nothing older."""
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads)
    rows[1]["logFile"] = transcript(tmp_path, "w0x", [("P1", "AN OLDER FINDING", "lock.py:1-1")])
    m = write_manifest(tmp_path / "m.jsonl", rows)
    seen = []

    def spy(use, question, evidence, schema, root=None, **kw):
        seen.extend(e["text"] for e in evidence[1:])
        return repeats_first(use, question, evidence, schema, root=root, **kw)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=spy)[0]
    assert seen and not any("AN OLDER FINDING" in t for t in seen) and any("operator's pane" in t for t in seen)


def test_the_plateau_counts_rounds_since_the_fewest_blocking_findings():
    def rounds(*counts):
        return [({"jobId": "r%d" % i}, b) for i, b in enumerate(counts, 1)]
    s92 = (13, 8, 5, 5, 3, 2, 3, 3, 4)                    # section 92, rounds 1-9 (operator, 2026-12-04)
    assert g.plateau(rounds(*s92[:8])) is None
    assert g.plateau(rounds(*s92))["jobId"] == "r9"        # round 10 is refused: stopped by round 9
    assert g.plateau(rounds(13, 8, 5, 5, 3, 2, 3, 3, 1)) is None   # a new low resets it
    assert g.plateau(rounds(2, 2, 2, 0)) is None           # a clean round is never a plateau
    assert g.plateau(rounds(2, 2, 2, 2))["jobId"] == "r4"


def plateau_rows(tmp_path, heads, n=4, **extra):
    rows = [receipt("plan", heads[0], "plan")]
    for i in range(n):
        log = transcript(tmp_path, "pl%d" % i, [("P2", "a %d" % i, "x.c:1-1"), ("P2", "b %d" % i, "x.c:2-2")])
        rows.append(receipt("round", heads[min(i, 2)], "q%d" % i, highest="P2", log=log))
    return rows


def test_a_plateau_stops_the_chain_and_the_ledger_holds_it(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", plateau_rows(tmp_path, heads))
    no_judge = lambda *a, **k: pytest.fail("the plateau is counted, never judged")   # noqa: E731
    why, stop = g.stop_gate("round", TODO, 9, m, repo, PIN, ask=no_judge)
    assert "3 rounds without a fall" in why and stop["trigger"] == "q3#plateau" and not stop["follow_up_only"]
    assert g.stop_gate("round", TODO, 9, write_manifest(m, plateau_rows(tmp_path, heads, 3)), repo, PIN,
                       ask=no_judge) == (None, None)
    rp.append_stop_record(m, dict(stop, type="stop"))
    why, detail = g.stop_gate("round", TODO, 9, m, repo, PIN, ask=no_judge)
    assert why and detail["recorded"]                     # in force from the ledger, before any receipt is read
    plan = receipt("plan", heads[2], "p", redesign_of="q3#plateau")
    write_manifest(m, plateau_rows(tmp_path, heads, 3) + [plan])
    assert rp.active_stop(m, TODO, 9, PIN) is None        # a cleared redesign lifts a first stop
    (tmp_path / "x").mkdir()
    rows = plateau_rows(tmp_path, heads, 3) + [plan] + plateau_rows(tmp_path / "x", heads, 4)[1:]
    for r in rows[-4:]:
        r["jobId"] = "after-" + r["jobId"]
    why, stop = g.stop_gate("round", TODO, 9, write_manifest(m, rows), repo, PIN, ask=no_judge)
    assert stop["follow_up_only"] and "a second redesign is not admitted" in why   # counted from the redesign


def test_a_redesign_plan_names_what_it_replaces_and_is_admitted_once(tmp_path):
    m = write_manifest(tmp_path / "m.jsonl", [])
    head = "[review-kind: plan] todo/x.md section 9\nRedesign of: r2#abc\n"
    why, _ = g.stop_gate("plan", TODO, 9, m, tmp_path, PIN, prompt=head + "Class: kills panes it did not make\n")
    assert "`Replaces:`, `Regression:`" in why
    full = head + "Replaces: pane bookkeeping\nClass: kills panes it did not make\nRegression: test_owned_panes\n"
    why, detail = g.stop_gate("plan", TODO, 9, m, tmp_path, PIN, prompt=full)
    assert why is None and detail["redesign"]["class"] == "kills panes it did not make"
    write_manifest(m, [receipt("plan", "a" * 40, "p", redesign_of="r2#abc")])
    assert "already redesigned" in g.stop_gate("plan", TODO, 9, m, tmp_path, PIN, prompt=full)[0]
    repo, heads = spiral_repo(tmp_path / "r")                   # a stop counts only when its head is on the history
    rp.append_stop_record(m, {"type": "stop", "todo": TODO, "section": 9, "head": heads[2], "trigger": "r3#x",
                              "stop": "spiral", "follow_up_only": True})
    assert "not admitted" in g.stop_gate("plan", TODO, 9, m, repo, PIN, prompt=full.replace("r2#abc", "r3#x"))[0]
    assert g.stop_gate("plan", TODO, 9, m, tmp_path, PIN, prompt="[review-kind: plan] x\nbody") == (None, None)


def test_the_redesigned_class_coming_back_admits_only_the_follow_up(tmp_path):
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads)
    rows.insert(-1, receipt("plan", heads[1], "p", redesign_of="r1#old"))
    m = write_manifest(tmp_path / "m.jsonl", rows)
    rp.append_stop_record(m, {"type": "redesign", "todo": TODO, "section": 9, "trigger": "r1#old",
                              "class": "rollback kills what it did not start", "replaces": "rollback by name",
                              "regression": "test_rollback"})

    def to_the_class(_u, _q, ev, _s, root=None, accept=None, **_k):
        n = sum(1 for x in ev[0]["text"].splitlines() if re.match(r"^\d+\. ", x))
        idx = next(int(line.split(".", 1)[0]) for e in ev[1:] for line in e["text"].splitlines()
                   if "Class: rollback" in line)
        answer = {"repeats": [idx] * n, "classes": ["c"] * n}
        return answer if accept(answer) else None
    why, stop = g.spiral("round", TODO, 9, m, repo, PIN, ask=to_the_class)
    assert stop["follow_up_only"] and "redesigned class came back" in why and "--stop" in why
    # A finding matching both the redesigned class and the previous fix's finding: the survival is asked first and
    # alone, so the tie is a follow-up, never a second redesign under a new trigger (plan pass, 2026-12-04).
    asked = []

    def both(u, q, ev, sch, root=None, accept=None, **k):
        asked.append(any("Class: rollback" in e["text"] for e in ev[1:]))
        return repeats_first(u, q, ev, sch, root=root, accept=accept, **k)
    why, stop = g.spiral("round", TODO, 9, m, repo, PIN, ask=both)
    assert stop["follow_up_only"] and asked == [True]

    def other_class(u, q, ev, sch, root=None, accept=None, **k):
        if any("Class: rollback" in e["text"] for e in ev[1:]):
            return new_class(u, q, ev, sch, root=root, accept=accept, **k)
        return repeats_first(u, q, ev, sch, root=root, accept=accept, **k)
    why, stop = g.spiral("round", TODO, 9, m, repo, PIN, ask=other_class)          # another class: a redesign
    assert not stop["follow_up_only"] and "Redesign of:" in why


def test_the_redesigned_class_in_a_line_the_fix_left_alone_still_stops(tmp_path):
    """Completion pass of the spiral detector's threshold: a redesign that replaced one path but left a sibling
    with the same defect. The finding cites the untouched sibling (lock.py:2, an older line), and the redesigned
    class is still matched there: a follow-up-only stop, where the fix-added-line rule alone admitted the round."""
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads, last=("P1", "stopping a lane kills a pane it did not start", "lock.py:2-2"))
    rows.insert(-1, receipt("plan", heads[1], "p", redesign_of="r1#old"))
    m = write_manifest(tmp_path / "m.jsonl", rows)
    rp.append_stop_record(m, {"type": "redesign", "todo": TODO, "section": 9, "trigger": "r1#old",
                              "class": "rollback kills what it did not start", "replaces": "rollback by name",
                              "regression": "test_rollback"})

    def to_the_class(_u, _q, ev, _s, root=None, accept=None, **_k):
        n = sum(1 for x in ev[0]["text"].splitlines() if re.match(r"^\d+\. ", x))
        idx = next(int(line.split(".", 1)[0]) for e in ev[1:] for line in e["text"].splitlines()
                   if "Class: rollback" in line)
        answer = {"repeats": [idx] * n, "classes": ["c"] * n}
        return answer if accept(answer) else None
    why, stop = g.spiral("round", TODO, 9, m, repo, PIN, ask=to_the_class)
    assert stop and stop["follow_up_only"] and "redesigned class came back" in why


def test_the_redesigned_class_on_a_rewritten_head_with_no_reviewed_ancestor_still_stops(tmp_path):
    """Reconciliation of the spiral detector's threshold: after a redesign plan clears a stop, the section is
    rewritten so the newly reviewed head has no reviewed ancestor. The redesigned class coming back there is
    still a follow-up-only stop; only the ordinary two-fix comparison needs the ancestral wave."""
    repo, heads = spiral_repo(tmp_path)
    git = lambda *a: subprocess.run(["git", *a], cwd=repo, check=True, capture_output=True, text=True).stdout.strip()
    git("checkout", "-q", "--orphan", "rewritten")
    git("commit", "-q", "-m", "rewritten section")
    rewritten = git("rev-parse", "HEAD")
    rows = chain(tmp_path, heads)[:-1]                   # the chain up to the round the redesign answered
    rows.append(receipt("plan", heads[1], "p", redesign_of="r1#old"))
    rows.append(receipt("performance", rewritten, "r9", highest="P1",
                        log=transcript(tmp_path, "w9", [("P1", "a stop kills a pane it did not start",
                                                         "lock.py:2-2")])))
    m = write_manifest(tmp_path / "m.jsonl", rows)
    rp.append_stop_record(m, {"type": "redesign", "todo": TODO, "section": 9, "trigger": "r1#old",
                              "class": "rollback kills what it did not start", "replaces": "rollback by name",
                              "regression": "test_rollback"})

    def to_the_class(_u, _q, ev, _s, root=None, accept=None, **_k):
        n = sum(1 for x in ev[0]["text"].splitlines() if re.match(r"^\d+\. ", x))
        idx = next(int(line.split(".", 1)[0]) for e in ev[1:] for line in e["text"].splitlines()
                   if "Class: rollback" in line)
        answer = {"repeats": [idx] * n, "classes": ["c"] * n}
        return answer if accept(answer) else None
    why, stop = g.spiral("round", TODO, 9, m, repo, PIN, ask=to_the_class)
    assert stop and stop["follow_up_only"] and "redesigned class came back" in why


def test_a_superseded_review_on_the_same_head_never_stops_the_chain(tmp_path):
    """Completion pass of the spiral detector's threshold: a performance pass on the head reports the repeat, the
    writer fixes it in the tree, and a round reviews the corrected candidate on the same head clean. Only the
    newest candidate's receipts are compared, so the resolved finding cannot stop the chain."""
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads)
    stale = rows.pop()                                  # r2: the repeat, on the head's first candidate
    stale["kind"] = "performance"
    rows += [stale, receipt("round", heads[2], "r3", log=transcript(tmp_path, "w3", []), worktree="d" * 64,
                            dirty_paths=["lock.py"], dirty_overflow=False)]
    m = write_manifest(tmp_path / "m.jsonl", rows)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first) == (None, None)
    # The same performance receipt with no later candidate on its head still stops the chain.
    m = write_manifest(tmp_path / "m2.jsonl", rows[:-1])
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]


class _Filer:
    """A stand-in for the review_spawn process _act_on_stop starts."""
    def __init__(self, out):
        self.out, self.pid = out, 0

    def communicate(self, timeout=None):
        return self.out, ""


def test_an_acted_stop_is_recorded_and_a_final_one_files_its_follow_up(tmp_path, monkeypatch):
    m = write_manifest(tmp_path / "m.jsonl", [])
    ran = []
    monkeypatch.setattr(g.subprocess, "Popen", lambda cmd, **k: ran.append(cmd) or _Filer("review_spawn: filed 2"))
    stop = {"todo": TODO, "section": 9, "head": "a" * 40, "trigger": "r#plateau", "stop": "plateau",
            "follow_up_only": False, "why": "x"}
    g._act_on_stop(m, tmp_path, stop)
    assert not ran and rp.active_stop(m, TODO, 9, PIN)["trigger"] == "r#plateau"
    g._act_on_stop(m, tmp_path, dict(stop, trigger="r2#plateau", follow_up_only=True, classified=True,
                                     findings=[{"title": "The pane survives a crash", "verdict": "mechanism"}]))
    assert ran and "--stop" in ran[0] and rp.active_stop(m, TODO, 9, PIN)["follow_up_only"]


def test_a_clean_round_starts_the_plateau_count_again():
    def rounds(*counts):
        return [({"jobId": "r%d" % i}, b) for i, b in enumerate(counts, 1)]
    assert g.plateau(rounds(0, 8, 5, 2)) is None            # both fixes after the clean round lowered the count
    assert g.plateau(rounds(0, 8, 5, 5, 5, 5))["jobId"] == "r6"
    assert g.plateau(rounds(13, 8, 5, 5, 3, 2, 3, 3, 4))["jobId"] == "r9"


def sorter(*verdicts):
    """A fake judge for the smart exit's sort only: verdicts in order, one reason each."""
    def ask(_u, _q, ev, schema, root=None, accept=None, **_k):
        assert schema is g.EXIT_SCHEMA
        answer = {"verdicts": list(verdicts), "reasons": ["because %d" % i for i in range(len(verdicts))]}
        return answer if accept(answer) else None
    return ask


def test_the_smart_exit_sorts_each_open_finding_and_an_all_nit_stop_is_an_end(tmp_path, monkeypatch):
    monkeypatch.setattr(g, "classify", REAL_CLASSIFY)
    log = transcript(tmp_path, "s", [("P2", "the label reads stop, not halt", "a.py:1-1"),
                                     ("P2", "a stop after a crash leaves the pane", "a.py:2-2")])
    r = receipt("round", "a" * 40, "q", highest="P2", log=log)
    # Until the smart-exit replay passes, an all-nit stop only says it would end, and files its nit findings.
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: False)
    stop = g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau"}, [r], PIN, tmp_path,
                        sorter("nit", "nit"), None)
    assert stop["would_end"] and not stop["end"] and len(rp.stop_required(stop)) == 2
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: use == "smart-exit")
    stop = g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau"}, [r], PIN, tmp_path,
                        sorter("nit", "nit"), None)
    assert stop["classified"] and stop["end"] and [f["verdict"] for f in stop["findings"]] == ["nit", "nit"]
    assert rp.stop_required(stop) == [] and "ended" in g._stop_message(stop)
    stop = g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau"}, [r], PIN, tmp_path,
                        sorter("nit", "outside"), None)
    assert not stop["end"] and "filed whatever the exit" in g._stop_message(stop)
    # A judge that gives no valid answer leaves the stop unsorted: every finding is filed, none dropped unjudged.
    stop = g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau"}, [r], PIN, tmp_path,
                        sorter("nit"), None)
    assert not stop["classified"] and not stop["end"] and len(rp.stop_required(stop)) == 2


def test_what_a_stop_obliges_the_section_to_file():
    def f(title, verdict):
        return {"title": title, "verdict": verdict}
    found = [f("m", "mechanism"), f("o", "outside"), f("n", "nit")]
    first = {"findings": found, "classified": True}
    first_acting = dict(first, nit_acts=True)
    titles = lambda xs: [x["title"] for x in xs]                       # noqa: E731
    assert titles(rp.stop_required(first_acting, first=True)) == ["o"]   # a redesign may come
    assert titles(rp.stop_required(first_acting)) == ["m", "o"]          # filed whatever the exit
    assert titles(rp.stop_required(dict(first_acting, follow_up_only=True), first=True)) == ["m", "o"]
    assert rp.stop_required(dict(first, end=True)) == []
    assert titles(rp.stop_required({"findings": found})) == ["m", "o", "n"]   # never sorted
    # Nit-picking is dropped only once the smart-exit use acts; before that it is filed as a mechanism finding.
    acting = dict(first, nit_acts=True)
    assert titles(rp.stop_required(acting)) == ["m", "o"]
    assert titles(rp.stop_required(first)) == ["m", "o", "n"]


def test_an_acted_stop_files_its_outside_findings_at_once(tmp_path, monkeypatch):
    m = write_manifest(tmp_path / "m.jsonl", [])
    ran = []
    monkeypatch.setattr(g.subprocess, "Popen", lambda cmd, **k: ran.append(cmd) or _Filer(""))
    base = {"todo": TODO, "section": 9, "head": "a" * 40, "stop": "plateau", "follow_up_only": False, "why": "x",
            "classified": True}
    g._act_on_stop(m, tmp_path, dict(base, trigger="a#plateau",
                                     findings=[{"title": "m", "verdict": "mechanism"}]))
    assert not ran                                                     # a mechanism finding waits for the exit
    g._act_on_stop(m, tmp_path, dict(base, trigger="b#plateau", findings=[{"title": "o", "verdict": "outside"}]))
    assert len(ran) == 1 and "--stop" in ran[0]
    g._act_on_stop(m, tmp_path, dict(base, trigger="c#plateau", end=True,
                                     findings=[{"title": "n", "verdict": "nit"}]))
    assert len(ran) == 1 and rp.stop_records(m, TODO, 9)[-1]["end"]   # an end files nothing


def test_an_absolute_path_from_a_moved_checkout_is_attributed_by_its_repository_suffix(tmp_path):
    """Receipts from before the repository moved cite /home/<user>/projects/impossible-os/<path>; ls-tree refused
    them (exit 128) and left two replay waves undecided (the spiral detector's threshold)."""
    repo, heads = spiral_repo(tmp_path)
    moved = chain(tmp_path, heads, last=("P1", "rollback kills every window", "/old/checkout/lock.py:5-5"))
    m = write_manifest(tmp_path / "m.jsonl", moved)
    assert g.repo_path(repo, heads[2], "/old/checkout/lock.py") == "lock.py"
    assert g.repo_path(repo, heads[2], "/etc/hosts") is None
    why, detail = g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first)
    assert why and "lock.py:5" in why, detail
    outside = chain(tmp_path, heads, last=("P1", "rollback kills every window", "/etc/hosts:5-5"))
    write_manifest(m, outside)
    assert g.spiral("round", TODO, 9, m, repo, PIN, ask=repeats_first) == (None, None)


def test_the_sort_shows_every_finding_it_gives_a_verdict(tmp_path):
    """Round 1 of the spiral detector's threshold: fifteen long findings overflowed the one 6,000-character
    excerpt, and finding 15 got a verdict the judge never saw. Each batch now fits and binds its own answers."""
    findings = [{"level": "P2", "title": "finding %d" % i, "body": "x" * 600} for i in range(15)]
    seen = []

    def ask(use, question, evidence, schema, root=None, accept=None, deadline=None, **kw):
        text = evidence[0]["text"]
        assert "[... cut ...]" not in text and len(text) <= g.mechanics.EXCERPT_CHARS
        n = text.count("finding ")
        seen.extend(int(m) for m in re.findall(r"finding (\d+)", text))
        answer = {"verdicts": ["mechanism"] * n, "reasons": ["r"] * n}
        assert accept(answer)
        return answer
    out = REAL_CLASSIFY(findings, tmp_path, ask=ask)
    assert sorted(seen) == list(range(15)) and [f["verdict"] for f in out] == ["mechanism"] * 15
    calls = []

    def second_fails(use, question, evidence, schema, root=None, accept=None, deadline=None, **kw):
        calls.append(1)
        n = evidence[0]["text"].count("finding ")
        return {"verdicts": ["nit"] * n, "reasons": ["r"] * n} if len(calls) == 1 else None
    assert REAL_CLASSIFY(findings, tmp_path, ask=second_fails) is None      # one unsorted batch: every one is filed


def test_a_stop_whose_findings_cannot_be_read_is_not_recorded(tmp_path, monkeypatch):
    """Round 1: an unreadable transcript emptied the stop's findings and left a bare, actionable stop. The gate
    now admits the round instead (Indeterminate), as for any other read failure."""
    def unreadable(receipts, pin):
        raise g.Indeterminate("transcript unreadable")
    monkeypatch.setattr(g, "stop_findings", unreadable)
    with pytest.raises(g.Indeterminate):
        g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau", "head": "a" * 40}, [], PIN, tmp_path)


def test_the_live_sort_reads_the_section_as_it_stood_at_the_stop(tmp_path, monkeypatch):
    """Round 1: the live sort read the working tree, the replay the reviewed head; both now read the head."""
    repo, heads = spiral_repo(tmp_path)
    (repo / "lock.py").write_text("changed after the review\n")
    assert g.at_head(repo, heads[1])("lock.py") != "changed after the review\n"
    assert g.at_head(repo, heads[1])("no-such-file") is None
    used = []
    monkeypatch.setattr(g, "stop_findings", lambda receipts, pin: [{"title": "t", "level": "P2", "body": "b"}])
    monkeypatch.setattr(g, "exit_context", lambda root, todo, section, read=None: used.append(read("lock.py")) or [])
    g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau", "head": heads[1]}, [], PIN, repo)
    assert used == [g.at_head(repo, heads[1])("lock.py")]


def test_inactive_smart_exit_files_nits_even_after_a_redesign():
    """Round 2 of the spiral detector's threshold: a cleared redesign dropped the nits of an inactive smart exit."""
    found = [{"title": "m", "verdict": "mechanism"}, {"title": "n", "verdict": "nit"}]
    stop = {"findings": found, "classified": True, "nit_acts": False}
    assert [x["title"] for x in rp.stop_required(stop)] == ["m", "n"]
    assert [x["title"] for x in rp.stop_required(stop, first=True)] == ["n"]
    assert [x["title"] for x in rp.stop_required(dict(stop, nit_acts=True))] == ["m"]


def test_the_redesigned_class_needs_a_wave_after_the_clearing_plan(tmp_path):
    """Round 2: the wave that prompted a redesign matched the class just recorded, so the first dispatch after the
    redesign stopped before the replacement was ever reviewed."""
    repo, heads = spiral_repo(tmp_path)
    rows = chain(tmp_path, heads) + [receipt("plan", heads[2], "p", redesign_of="r1#old")]
    m = write_manifest(tmp_path / "m.jsonl", rows)
    rp.append_stop_record(m, {"type": "redesign", "todo": TODO, "section": 9, "trigger": "r1#old",
                              "class": "rollback kills what it did not start", "replaces": "rollback by name",
                              "regression": "test_rollback"})
    asked = []

    def judge(u, q, ev, sch, root=None, accept=None, **k):
        asked.append(any("Class: rollback" in e["text"] for e in ev[1:]))
        return new_class(u, q, ev, sch, root=root, accept=accept, **k)
    why, _stop = g.spiral("round", TODO, 9, m, repo, PIN, ask=judge)
    assert why is None and True not in asked


def test_a_plateau_collects_every_pass_on_the_stopped_candidate(tmp_path, monkeypatch):
    """Round 2: the plateau sorted only its round, so a performance pass's distinct blocker on the same head was
    never filed."""
    repo, heads = spiral_repo(tmp_path)
    perf = receipt("performance", heads[2], "perf", highest="P2",
                   log=transcript(tmp_path, "pf", [("P2", "the hot loop allocates per item", "x.c:9-9")]))
    m = write_manifest(tmp_path / "m.jsonl", plateau_rows(tmp_path, heads) + [perf])
    _why, stop = g.stop_gate("round", TODO, 9, m, repo, PIN, ask=lambda *a, **k: None)
    assert "the hot loop allocates per item" in [f["title"] for f in stop["findings"]]


def test_every_recorded_stop_counts_whatever_its_history(tmp_path):
    """Round 3 of the spiral detector's threshold replaced the round 2 history filter: three filters (dispatch,
    filing, stamp) disagreed about an abandoned stop. Now every recorded stop counts; none is ever dropped."""
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", [])
    gone = {"type": "stop", "todo": TODO, "section": 9, "head": "e" * 40, "trigger": "r#x", "stop": "spiral",
            "follow_up_only": True}
    rp.append_stop_record(m, gone)
    assert rp.active_stop(m, TODO, 9, PIN)["trigger"] == "r#x"
    assert [s["trigger"] for s, _ in rp.stop_obligations(m, TODO, 9, PIN)] == ["r#x"]
    why, detail = g.stop_gate("round", TODO, 9, m, repo, PIN, ask=lambda *a, **k: None)
    assert why and detail["recorded"]


def test_a_plateau_reads_only_the_stopped_revision_of_its_head(tmp_path):
    """Round 3: the plateau collected every pass on the head, so findings of superseded working trees on that
    head were filed as open."""
    repo, heads = spiral_repo(tmp_path)
    old = receipt("performance", heads[2], "perf0", highest="P2", worktree="d" * 64, dirty_paths=[],
                  log=transcript(tmp_path, "pf0", [("P2", "a superseded revision's finding", "x.c:7-7")]))
    m = write_manifest(tmp_path / "m.jsonl", plateau_rows(tmp_path, heads)[:-1] + [old] + plateau_rows(tmp_path, heads)[-1:])
    _why, stop = g.stop_gate("round", TODO, 9, m, repo, PIN, ask=lambda *a, **k: None)
    assert "a superseded revision's finding" not in [f["title"] for f in stop["findings"]]


def test_a_recorded_stop_holds_in_the_endgame(tmp_path):
    """Redesign plan of the spiral detector's threshold: past the endgame margin the gates turn report-only, and a
    round admitted after a recorded stop could find a blocker the stamp no longer reads."""
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", heads[2], "r1")])
    rp.append_stop_record(m, {"type": "stop", "todo": TODO, "section": 9, "head": heads[2], "trigger": "r1#x",
                              "stop": "spiral", "follow_up_only": True, "classified": True, "findings": []})
    cap = g.review_pin.load_pin()["pass_cap"]
    late = run_check(tmp_path, repo, m, "round", act=("spiral-detector",),
                     extra=("--spent", str(cap - g.ENDGAME_MARGIN), "--cap", str(cap)))
    assert late.returncode == g.REFUSED and "BLOCK (spiral-detector)" in late.stderr, late.stderr
    # Withdrawing the use's replay record (Q107's rollback) does not reopen a stop already recorded.
    early = run_check(tmp_path, repo, m, "round", act=())
    assert early.returncode == g.REFUSED and "BLOCK (spiral-detector)" in early.stderr, early.stderr


def test_only_a_checked_redesign_names_its_trigger_on_the_receipt(tmp_path):
    """Third redesign plan of the spiral detector's threshold: a plan missing `Regression:` was refused, but past
    the endgame (or with the use's replay withdrawn) it ran with `redesign_of` set, so a clean verdict lifted the
    stop with no class recorded. Only a redesign whose fields were checked and recorded names the trigger."""
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", heads[2], "r1")])
    rp.append_stop_record(m, {"type": "stop", "todo": TODO, "section": 9, "head": heads[2], "trigger": "r1#x",
                              "stop": "plateau", "follow_up_only": False, "classified": True, "findings": []})
    cap = g.review_pin.load_pin()["pass_cap"]
    late = ("--spent", str(cap - g.ENDGAME_MARGIN), "--cap", str(cap))
    bad = "[review-kind: plan] todo/x.md section 9\nRedesign of: r1#x\nReplaces: the cache\nClass: stale handles\n"
    for act, extra in (((), ()), (("spiral-detector",), late)):
        done = run_check(tmp_path, repo, m, "plan", prompt=bad, act=act, extra=extra)
        assert "redesign_of=" not in done.stdout, (done.stdout, done.stderr)
    good = bad + "Regression: test_the_cache_drops_stale_handles\n"
    done = run_check(tmp_path, repo, m, "plan", prompt=good, act=("spiral-detector",))
    assert done.returncode == 0 and "redesign_of=r1#x" in done.stdout, (done.stdout, done.stderr)


def test_a_redesign_whose_class_was_not_saved_does_not_name_its_trigger(tmp_path):
    """Fourth redesign plan of the spiral detector's threshold: a failed ledger append was swallowed and the receipt
    still named the trigger, so a clean plan cleared the stop with no class to compare a recurrence with."""
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", [receipt("round", heads[2], "r1")])
    rp.append_stop_record(m, {"type": "stop", "todo": TODO, "section": 9, "head": heads[2], "trigger": "r1#x",
                              "stop": "plateau", "follow_up_only": False, "classified": True, "findings": []})
    good = ("[review-kind: plan] todo/x.md section 9\nRedesign of: r1#x\nReplaces: the cache\n"
            "Class: stale handles\nRegression: test_the_cache\n")
    stops = pathlib.Path(rp.stops_path(m))                              # readable, but no append lands
    stops.chmod(0o444)
    try:
        done = run_check(tmp_path, repo, m, "plan", prompt=good, act=("spiral-detector",))
    finally:
        stops.chmod(0o644)
    assert done.returncode == 0 and "redesign_of=" not in done.stdout, (done.stdout, done.stderr)


def test_filing_a_stop_never_outlasts_the_dispatch_budget(tmp_path, monkeypatch):
    """Performance pass of the spiral detector's threshold: the stop's filing started a fresh 120-second wait under
    the dispatch lock after classification had spent the budget. It now runs only in the time left."""
    m = write_manifest(tmp_path / "m.jsonl", [])
    stop = {"todo": TODO, "section": 9, "head": "a" * 40, "trigger": "r1#x", "stop": "plateau",
            "follow_up_only": True, "classified": True,
            "findings": [{"title": "The pane survives a crash", "verdict": "outside"}]}

    def never(*_a, **_k):
        raise AssertionError("the filer started with no budget left")
    monkeypatch.setattr(g.subprocess, "Popen", never)
    monkeypatch.setattr(g, "_GATE_DEADLINE", time.monotonic() - 1)
    g._act_on_stop(m, tmp_path, stop)
    assert rp.stop_records(m, TODO, 9), "the stop is still recorded"


def test_the_replay_credits_a_stop_only_when_its_decision_beats_the_steer(monkeypatch):
    """Second performance pass of the spiral detector's threshold: the window was checked on the wave's end, then
    the decision's latency was added, so a wave ending 5 s before the steer and decided in 10 s counted as a hit.
    The design gate also runs inside the replay's clock, as it does before the detector live."""
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    clock = [1000.0]
    order = []
    monkeypatch.setattr(rpl.time, "monotonic", lambda: clock[0])

    def one_pass(*_a, **_k):
        order.append("one-pass")
        clock[0] += 1

    def design_gate(*_a, **_k):
        order.append("design")
        clock[0] += 3

    def spiral(kind, todo, section, cut, root, pin, deadline=None):
        order.append(("spiral", deadline))
        clock[0] += 10
        return "stop", {"trigger": "1#x", "stop": "spiral"}
    monkeypatch.setattr(rpl.g, "one_pass", one_pass)
    monkeypatch.setattr(rpl.g, "design_gate", design_gate)
    monkeypatch.setattr(rpl.g, "spiral", spiral)
    monkeypatch.setattr(rpl, "ended", lambda r: 500.0)
    monkeypatch.setattr(rpl.g, "section_receipts", lambda *a, **k: [
        {"head": "z", "kind": "round", "_complete": True, "jobId": "0", "ts": 350.0},
        {"head": "a", "kind": "round", "_complete": True, "jobId": "1", "ts": 400.0}])
    fired, decided, undecided = rpl._triggers("todo/x.md", 9, PIN, window=(380.0, 505.0))
    assert fired == {} and decided == 1 and undecided == []             # decided at 514, past the steer at 505
    assert order == ["one-pass", "design", ("spiral", 1000.0 + rpl.g.GATE_BUDGET_SECS)]
    clock[0] = 1000.0
    fired, decided, undecided = rpl._triggers("todo/x.md", 9, PIN, window=(380.0, 515.0))
    assert list(fired) == ["1"] and decided == 1


def test_the_replay_never_credits_the_detector_past_the_endgame(monkeypatch):
    """Completion pass of the spiral detector's threshold: a stop the replay credited at pass 22, where live
    dispatch had already capped the section at 20 (and made the detector advisory from 17). At the cap the wave is
    a cap exit, recorded apart; in the endgame it is decided with no detector credit."""
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    monkeypatch.setattr(rpl.g, "one_pass", lambda *a, **k: None)
    monkeypatch.setattr(rpl.g, "design_gate", lambda *a, **k: None)
    monkeypatch.setattr(rpl.g, "spiral", lambda *a, **k: ("stop", {"trigger": "1#x", "stop": "spiral"}))
    monkeypatch.setattr(rpl, "ended", lambda r: 500.0)
    monkeypatch.setattr(rpl.rp, "section_cap", lambda *a, **k: 20)
    monkeypatch.setattr(rpl.g, "section_receipts", lambda *a, **k: [
        {"head": "z", "kind": "round", "_complete": True, "jobId": "0", "ts": 350.0},
        {"head": "a", "kind": "round", "_complete": True, "jobId": "1", "ts": 400.0}])
    rpl._CAPPED.clear()
    for spent, capped in ((22, True), (17, False)):
        rpl._CAPPED.clear()
        monkeypatch.setattr(rpl.rp, "spent_passes", lambda *a, _s=spent, **k: _s)
        fired, decided, undecided = rpl._triggers("todo/x.md", 9, PIN)
        assert fired == {} and decided == 1 and undecided == []
        assert bool(rpl._CAPPED.get("todo/x.md#9")) == capped
    monkeypatch.setattr(rpl.rp, "spent_passes", lambda *a, **k: 16)
    assert list(rpl._triggers("todo/x.md", 9, PIN)[0]) == ["1"]
    rpl._CAPPED.clear()


def test_an_endgame_round_judges_nothing_new_under_the_lock(tmp_path):
    """Sixth performance pass of the spiral detector's threshold: in the endgame a fresh refusal is only advisory,
    so the gate must not spend the dispatch budget asking the judge while the section lock is held. A recorded stop
    still holds there (test_a_recorded_stop_holds_in_the_endgame)."""
    repo, heads = spiral_repo(tmp_path)
    m = write_manifest(tmp_path / "m.jsonl", chain(tmp_path, heads))
    never = lambda *a, **k: pytest.fail("the judge was asked in the endgame")    # noqa: E731
    assert g.stop_gate("round", TODO, 9, m, repo, PIN, ask=never, late=True) == (None, None)
    assert g.stop_gate("round", TODO, 9, m, repo, PIN, ask=repeats_first)[0]     # before the endgame it judges


def test_a_declared_p1_survives_the_smart_exit_on_the_stop_route(tmp_path, monkeypatch):
    """The follow-up lineage rule (operator, 2026-12-05): a P1 always files. A judge that rates a P1 nit-picking neither
    ends the chain nor drops the P1, alone or beside a P2, whether or not a redesign may still come."""
    monkeypatch.setattr(g, "classify", REAL_CLASSIFY)
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: use == "smart-exit")
    log = transcript(tmp_path, "p1", [("P1", "the lock is dropped before the write", "a.py:1-1"),
                                      ("P2", "the label reads stop, not halt", "a.py:2-2")])
    r = receipt("round", "a" * 40, "q", highest="P1", log=log)
    stop = g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau"}, [r], PIN, tmp_path,
                        sorter("nit", "nit"), None)
    assert not stop["would_end"] and not stop["end"]
    assert [f["title"] for f in rp.stop_required(stop)] == ["the lock is dropped before the write"]
    assert [f["title"] for f in rp.stop_required(stop, first=True)] == ["the lock is dropped before the write"]
    alone = transcript(tmp_path, "p1b", [("P1", "the lock is dropped before the write", "a.py:1-1")])
    stop = g._with_exit({"todo": TODO, "section": 9, "trigger": "q#plateau"},
                        [receipt("round", "a" * 40, "q", highest="P1", log=alone)], PIN, tmp_path, sorter("nit"), None)
    assert not stop["end"] and len(rp.stop_required(stop)) == 1
    # Even a stop recorded as ended (an older ledger) keeps a P1 it holds.
    assert [f["title"] for f in rp.stop_required({"end": True, "findings": [
        {"title": "x", "level": "P1", "verdict": "nit"}, {"title": "y", "level": "P2", "verdict": "nit"}]})] == ["x"]


def test_narrowing_is_judged_only_once_its_use_acts_and_a_failure_keeps_the_full_scope(tmp_path, monkeypatch):
    asked = []

    def ask(answer):
        def _ask(use, question, evidence, schema, **kw):
            asked.append(use)
            return answer if answer is None or kw["accept"](answer) else None
        return _ask
    monkeypatch.setattr(g, "section_text", lambda root, todo, section: g.mechanics.excerpt("s", "## 9. Nine"))
    monkeypatch.setattr(g, "_narrow_evidence", lambda root, a, b: "+++ b/src/a.c\n+x\n")
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: False)
    assert g.narrow("round", TODO, 9, tmp_path, "a" * 40, "b" * 40, ask=ask(None)) is True and asked == []
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: use == "narrow-scope")
    assert g.narrow("round", TODO, 9, tmp_path, "a" * 40, "b" * 40, ask=ask({"narrow": True, "reason": "x"}))
    assert not g.narrow("round", TODO, 9, tmp_path, "a" * 40, "b" * 40, ask=ask({"narrow": False, "reason": "x"}))
    assert not g.narrow("round", TODO, 9, tmp_path, "a" * 40, "b" * 40, ask=ask(None))
    assert asked == ["narrow-scope"] * 3



def _evidence_repo(tmp_path):
    def run(*a):
        subprocess.run(["git", *a], cwd=tmp_path, check=True, capture_output=True, timeout=60)

    def commit(msg):
        run("add", "-A")
        run("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", msg)
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=tmp_path, capture_output=True, text=True,
                              timeout=60).stdout.strip()
    run("init", "-q")
    (tmp_path / "big.c").write_text("".join("line %d\n" % i for i in range(40)))
    (tmp_path / "small.c").write_text("one\ntwo\n")
    return run, commit, commit("base")


def test_an_edit_in_the_second_the_index_was_written_is_still_frozen(tmp_path):
    """git finds an edit that kept a file's size and second only by the index's own time. The private copy of the
    index keeps that time: stamped a second later it hid the edit, and the reviewer was shown one file too few."""
    run, commit, base = _evidence_repo(tmp_path)
    run("config", "core.trustctime", "false")                  # a test can set a file's mtime, never its ctime
    small, then = tmp_path / "small.c", time.time_ns() // 10**9 * 10**9 - 10 * 10**9
    os.utime(small, ns=(then, then))
    run("update-index", "--refresh")
    os.utime(tmp_path / ".git" / "index", ns=(then, then))
    small.write_text("uno\ntwo\n")
    os.utime(small, ns=(then, then))
    index, work = g._frozen_trees(tmp_path)
    assert index != work and "+uno" in g._narrow_evidence(tmp_path, base, base)


def test_narrowing_shows_only_in_place_edits_and_never_a_whole_file(tmp_path):
    """Reconciliation passes of the lineage rule: in a real repository, only an in-place edit of a tracked text
    file with its mode unchanged is shown, as +/- records with no context and no function text, whatever the
    diff settings; an added, deleted, binary, retyped or untracked file, and an edit that rewrites every line,
    keep the full scope."""
    run, commit, base = _evidence_repo(tmp_path)
    run("config", "diff.interHunkContext", "250")               # would merge the hunks over unchanged lines
    text = (tmp_path / "big.c").read_text()
    (tmp_path / "big.c").write_text(text.replace("line 0\n", "line zero\n").replace("line 39\n", "line end\n"))
    head = commit("edit")
    shown = g._narrow_evidence(tmp_path, base, head)
    assert shown and "+line zero" in shown and "+line end" in shown
    assert set(re.findall(r"line (\d+)", shown)) == {"0", "39"}       # no unchanged line, context or function text
    (tmp_path / "new.c").write_text("int fresh;\n")
    assert g._narrow_evidence(tmp_path, base, head) is None                 # untracked
    run("add", "new.c")
    assert g._narrow_evidence(tmp_path, base, head) is None                 # staged addition
    added = commit("add")
    assert g._narrow_evidence(tmp_path, base, added) is None                # committed addition
    run("rm", "-q", "new.c")
    gone = commit("delete")
    assert g._narrow_evidence(tmp_path, added, gone) is None                # deletion
    (tmp_path / "small.c").write_text("uno\ndos\n")
    assert g._narrow_evidence(tmp_path, gone, gone) is None                 # every line rewritten
    run("checkout", "-q", "--", "small.c")
    os.chmod(tmp_path / "big.c", 0o755)
    assert g._narrow_evidence(tmp_path, gone, gone) is None                 # a mode change alone
    (tmp_path / "big.c").write_text((tmp_path / "big.c").read_text().replace("line 5\n", "line five\n"))
    assert g._narrow_evidence(tmp_path, gone, gone) is None                 # a mode change with its own edit
    os.chmod(tmp_path / "big.c", 0o644)
    assert g._narrow_evidence(tmp_path, gone, gone)                         # the edit alone is shown
    (tmp_path / "big.c").write_bytes(b"\x00\x01binary\n" * 50)
    assert g._narrow_evidence(tmp_path, gone, gone) is None                 # binary


def test_a_staged_change_reversed_in_the_working_tree_keeps_the_full_scope(tmp_path):
    """Reconciliation pass of the lineage rule: the index and the working files are separate layers, so a staged
    mode change whose working copy is reverted still keeps the full scope."""
    run, commit, base = _evidence_repo(tmp_path)
    head = base
    os.chmod(tmp_path / "small.c", 0o755)
    run("add", "small.c")                                           # staged: an executable-bit change
    os.chmod(tmp_path / "small.c", 0o644)                           # reverted in the working tree, unstaged
    (tmp_path / "big.c").write_text((tmp_path / "big.c").read_text().replace("line 3\n", "line three\n"))
    assert g._narrow_evidence(tmp_path, base, head) is None


def test_a_file_edited_in_two_layers_keeps_the_full_scope_without_a_judge(tmp_path, monkeypatch):
    """Reconciliation pass of the lineage rule: a staged edit to line 1 and an unstaged edit to line 2 of a
    two-line file each pass alone, but together are the whole file; no judge is asked."""
    run, commit, base = _evidence_repo(tmp_path)
    (tmp_path / "small.c").write_text("uno\ntwo\n")
    run("add", "small.c")
    (tmp_path / "small.c").write_text("uno\ndos\n")
    asked = []
    monkeypatch.setattr(g, "section_text", lambda root, todo, section: g.mechanics.excerpt("s", "## 9. Nine"))
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: True)
    assert not g.narrow("round", TODO, 9, tmp_path, base, base,
                        ask=lambda *a, **k: asked.append(1) or {"narrow": True, "reason": "x"})
    assert asked == []


def test_narrowing_evidence_comes_from_one_frozen_snapshot(tmp_path, monkeypatch):
    """Reconciliation pass of the lineage rule: a file staged while the evidence is read never reaches it, and
    the real index is only read (the snapshot is built in a private copy)."""
    run, commit, base = _evidence_repo(tmp_path)
    (tmp_path / "big.c").write_text((tmp_path / "big.c").read_text().replace("line 7\n", "line seven\n"))
    head = commit("edit")
    (tmp_path / "small.c").write_text("uno\ntwo\n")
    real, done = g.git, []

    def git(root, *args, **k):
        out = real(root, *args, **k)
        if "write-tree" in args and not done:                       # another writer stages a new file now
            done.append(1)
            (tmp_path / "late.c").write_text("int late_secret;\n")
            subprocess.run(["git", "add", "late.c"], cwd=tmp_path, check=True, capture_output=True, timeout=60)
        return out
    monkeypatch.setattr(g, "git", git)
    index = (tmp_path / ".git" / "index").read_bytes()
    shown = g._narrow_evidence(tmp_path, base, head)
    assert done and shown and "late_secret" not in shown and "+line seven" in shown and "+uno" in shown
    unstaged = subprocess.run(["git", "diff", "--quiet", "--", "small.c"], cwd=tmp_path, timeout=60).returncode
    assert unstaged == 1                                            # the working edit is still unstaged
    assert b"late.c" not in index and b"late.c" in (tmp_path / ".git" / "index").read_bytes()  # only theirs


def test_an_ended_lineage_admits_no_redesign(tmp_path):
    todo = tmp_path / TODO
    todo.parent.mkdir(parents=True, exist_ok=True)
    todo.write_text("# x\n\n## 9. Nine\n\n**Lineage ended:** generations 10 > 9 > 9 > 9\n\n## 10. Ten\n")
    prompt = ("[review-kind: plan] %s 9\nRedesign of: q#plateau\nReplaces: x\nClass: y\nRegression: z\n" % TODO)
    why, _detail = g._redesign_plan(TODO, 9, tmp_path / "m.jsonl", PIN, prompt, root=tmp_path)
    assert why and "lineage has ended" in why
    assert g.lineage_ended(tmp_path, TODO, 9) and not g.lineage_ended(tmp_path, TODO, 10)


def test_unshowable_or_oversized_evidence_keeps_the_full_scope_without_a_judge(tmp_path, monkeypatch):
    shown = []

    def ask(use, question, evidence, schema, **kw):
        shown.append(evidence[1])
        return {"narrow": True, "reason": "x"}
    monkeypatch.setattr(g, "section_text", lambda root, todo, section: g.mechanics.excerpt("s", "## 9. Nine"))
    monkeypatch.setattr(g.mechanics, "may_act", lambda use, root=None: True)
    evidence = {"v": "@@ -3 +3 @@\n-    return 0;\n+    return 1;\n"}
    monkeypatch.setattr(g, "_narrow_evidence", lambda root, a, b: evidence["v"])
    assert g.narrow("round", TODO, 9, tmp_path, "a", "b", ask=ask) and "return 1;" in str(shown[0])
    for v in (None, "", "+x\n" * 5000):                 # unshowable, nothing changed, more than fits
        evidence["v"] = v
        assert not g.narrow("round", TODO, 9, tmp_path, "a", "b", ask=ask) and len(shown) == 1


def test_the_stop_ledger_keeps_the_strongest_level_in_either_order(tmp_path):
    a = transcript(tmp_path, "a", [("P2", "the same finding", "a.py:1-1")])
    b = transcript(tmp_path, "b", [("P1", "the same finding", "a.py:1-1")])
    ra = receipt("round", "a" * 40, "qa", highest="P2", log=a)
    rb = receipt("round", "a" * 40, "qb", highest="P1", log=b)
    for wave in ([ra, rb], [rb, ra]):
        out = g.stop_findings(wave, PIN)
        assert [(f["title"], f["level"]) for f in out] == [("the same finding", "P1")]
