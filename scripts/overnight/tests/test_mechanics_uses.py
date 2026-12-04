"""The smart-mechanics uses outside the review dispatcher (the smart-mechanics work): lifecycle routing, the loop
check, the duplicate-section warning and the park matcher. The judge is a fake; nothing reads the operator's
checkout except the tracked lane map."""
import json
import os
import pathlib
import subprocess
import sys
import time

import pytest

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(REPO / "scripts" / "overnight"))
import lane_bus  # noqa: E402
import lanes  # noqa: E402
import loop_detect as ld  # noqa: E402
import mechanics  # noqa: E402
import todo_judge as tj  # noqa: E402


def via(answer):
    """A fake judge returning `answer` through the use's own accept(), as mechanics.ask does."""
    return lambda *a, **k: answer if answer is not None and k.get("accept", lambda x: True)(answer) else None


# ---------------------------------------------------------------------------------------------- routing

def test_the_tracked_map_routes_lifecycle_code_to_claude():
    lane_map = lanes.working_map(REPO)
    assert "scripts/lanes.py" in lane_map["claude_paths"]
    assert lanes.routed_to_claude(lane_map, "scripts/lanes.py") == "scripts/lanes.py"
    assert lanes.routed_to_claude(lane_map, "scripts/") == "scripts/lanes.py"       # a directory lease holding it
    assert lanes.routed_to_claude(lane_map, "src/kernel/") is None


def test_no_worker_grant_holds_a_routed_path_but_main_may():
    lane_map = lanes.working_map(REPO)
    assert "Claude Orchestrator" in lane_bus._refuse_claude_routed(lane_map, ["scripts/lane_bus.py"], False)
    assert "Claude Orchestrator" in lane_bus._refuse_claude_routed(lane_map, ["scripts/overnight/"], False)
    assert lane_bus._refuse_claude_routed(lane_map, ["scripts/lane_bus.py"], True) is None
    assert lane_bus._refuse_claude_routed(lane_map, ["src/desktop/"], False) is None


def test_a_bad_routing_table_is_refused():
    text = (REPO / ".conclave" / "lanes.toml").read_text()
    with pytest.raises(lanes.LaneError, match="routing"):
        lanes.parse_map(text.replace("[routing]\nclaude = [", "[routing]\nother = [", 1))
    with pytest.raises(lanes.LaneError, match="routing"):
        lanes.parse_map(text.replace('"scripts/lanes.py",', '"../escape.py",', 1))


# ---------------------------------------------------------------------------------------------- loop check

SENTINEL = "zq7credentialsentinel42"


def write_transcript(path, calls, start=None):
    """A Claude Code transcript with one tool_use (and its result) per call."""
    start = start or time.time() - 3000
    lines = []
    for i, (name, inp) in enumerate(calls):
        ts = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(start + i * 30)) + ".000Z"
        lines.append(json.dumps({"type": "assistant", "timestamp": ts, "message": {"content": [
            {"type": "tool_use", "id": "t%d" % i, "name": name, "input": inp}]}}))
        lines.append(json.dumps({"type": "user", "timestamp": ts, "message": {"content": [
            {"type": "tool_result", "tool_use_id": "t%d" % i, "content": "out " + SENTINEL, "is_error": i % 7 == 0}]}}))
    path.write_text("\n".join(lines) + "\n")
    return path


def test_no_argument_path_or_output_text_reaches_the_judge(tmp_path):
    (tmp_path / "scripts").mkdir()
    secret_file = tmp_path / "scripts" / (SENTINEL + ".py")
    secret_file.write_text("print(1)\n")
    calls = [("Bash", {"command": "printf %s" % SENTINEL}), ("Bash", {"command": "git %s" % SENTINEL}),
             ("Bash", {"command": "python3 %s" % SENTINEL}), ("Bash", {"command": "python3 scripts/%s.py" % SENTINEL}),
             ("Bash", {"command": "git status && export TOKEN=%s" % SENTINEL}),
             ("Read", {"file_path": str(secret_file)}), ("Read", {"file_path": "/nowhere/%s" % SENTINEL}),
             ("Edit", {"file_path": "scripts/%s.py" % SENTINEL, "old_string": SENTINEL}),
             ("Grep", {"pattern": SENTINEL})] * 3
    tr = write_transcript(tmp_path / "t.jsonl", calls)
    lines = ld.tail_lines(tr)
    got = ld.tool_calls(lines, tmp_path)
    evidence = ld.evidence_for(got, ld.stop_bounces(lines), time.time())
    request = json.dumps({"question": ld.QUESTION, "evidence": evidence})
    assert SENTINEL not in request
    shapes = [s for _t, s, _ok in got]
    assert "Bash: git status" in shapes and "Read f1" in shapes and "Bash: python3 s1" in shapes
    assert shapes.count("Read f1") == 3                                       # repeats stay visible


def busy_root(tmp_path, quiet_for=4000):
    """A repository whose last commit is `quiet_for` seconds old."""
    root = tmp_path / "repo"
    root.mkdir(parents=True)
    when = "@%d +0000" % (time.time() - quiet_for)
    subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=60)
    subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q",
                    "--allow-empty", "-m", "x"], check=True, timeout=60,
                   env={**os.environ, "GIT_COMMITTER_DATE": when, "GIT_AUTHOR_DATE": when})
    return root


def test_a_repeating_busy_session_is_nudged_by_name_only_once_the_use_may_act(tmp_path, monkeypatch):
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "until grep -q x f; do sleep 5; done"})] * 20)
    ask = lambda *a, **k: {"verdict": "repeating", "loop": "the same capture wait ended and resent by the stop hook"}
    out = ld.check(tr, root, time.time(), ask=ask)
    assert out == {"verdict": "repeating", "loop": "the same capture wait ended and resent by the stop hook",
                   "nudge": ""}                                                  # report-only
    (root / ld.STATE).unlink()
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: use == "loop-detect")
    out = ld.check(tr, root, time.time(), ask=ask)
    assert "the same capture wait" in out["nudge"]
    assert ld.check(tr, root, time.time(), ask=lambda *a, **k: pytest.fail("asked twice in 30 minutes")) is None


@pytest.mark.parametrize("answer", [{"verdict": "waiting", "loop": ""}, {"verdict": "working", "loop": ""}, None])
def test_waiting_working_or_no_answer_gets_no_nudge(tmp_path, monkeypatch, answer):
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "python3 scripts/overnight/ci-wait.py ."})] * 20)
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    out = ld.check(tr, root, time.time(), ask=lambda *a, **k: answer)
    assert not (out or {}).get("nudge")


def test_recent_progress_or_an_idle_session_is_not_asked(tmp_path):
    root = busy_root(tmp_path, quiet_for=60)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "git status"})] * 20)
    never = lambda *a, **k: pytest.fail("asked")
    assert ld.check(tr, root, time.time(), ask=never) is None                   # committed a minute ago
    root = busy_root(tmp_path / "b")
    os.utime(tr, (time.time() - 1200, time.time() - 1200))
    assert ld.check(tr, root, time.time(), ask=never) is None                   # idle: the ordinary nudge's case


# ---------------------------------------------------------------------------------------------- duplicates and parks

def cache_root(tmp_path):
    root = tmp_path / "r"
    (root / "build").mkdir(parents=True)
    (root / "todo" / "d").mkdir(parents=True)
    (root / "todo" / "d" / "TODO-01-a.md").write_text(
        "# A\n\n## 3. KASLR random kernel load address\n\n- [ ] pick the slide from RDRAND\n\n## 4. Other\n")
    (root / "build" / "todo-cache.json").write_text(json.dumps([{"file_path": "todo/d/TODO-01-a.md", "section_headings": [
        {"n": 3, "title": "KASLR random kernel load address"}, {"n": 4, "title": "Other"}]}]))
    return root


def test_a_likely_duplicate_section_is_a_warning_never_a_refusal(tmp_path, monkeypatch):
    root = cache_root(tmp_path)
    new = [("todo/d/TODO-02-b.md", 7, "## 7. Randomise the kernel load address (KASLR)\n\n- [ ] RDRAND slide")]
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    out = []

    class W:
        write = out.append
    assert tj.warn_duplicates(new, root, ask=lambda *a, **k: {"covered_by": 0, "why": "same KASLR work"}, out=W) == 1
    assert "todo/d/TODO-01-a.md section 3" in out[0] and "may duplicate" in out[0]
    out.clear()
    assert tj.warn_duplicates(new, root, ask=lambda *a, **k: {"covered_by": None, "why": ""}, out=W) == 0
    assert tj.warn_duplicates(new, root, ask=lambda *a, **k: None, out=W) == 0
    assert tj.warn_duplicates(new, root, ask=via({"covered_by": 99, "why": "x"}), out=W) == 0
    assert out == []


def park_root(tmp_path):
    root = tmp_path / "p"
    (root / "todo" / "d").mkdir(parents=True)
    (root / "todo" / "answers.md").write_text(
        "# Answers\n\n## Q7 (d/TODO-01, part 2): may the run vendor ACPICA?\n\nA: (operator, 2026-11-07) yes, vendor it; BSD-3 arm.\n\n"
        "## Q8 (d/TODO-01, part 5): which font?\n\nA: (operator, 2026-11-07) Inter.\n")
    (root / "todo" / "d" / "TODO-01-a.md").write_text(
        "# A\n\n## 2. AML interpreter\n\n- [ ] build it\n\n"
        "> **Deferred:** operator decision on whether to vendor the ACPI interpreter\n\n"
        "## 3. Device probe\n\n- [ ] probe\n\n> **Deferred:** operator decision awaiting-hardware on the AMD board\n")
    return root


def test_a_matched_park_is_proposed_with_its_edit_only_when_it_may_act_and_nothing_is_written(tmp_path, monkeypatch):
    root = park_root(tmp_path)
    path = root / "todo/d/TODO-01-a.md"
    before = path.read_text()
    ask = lambda *a, **k: {"answered_by": 7, "why": "Q7 decides the vendoring"}
    rows = tj.parks(root, ask=ask)
    assert [(r["section"], r["answered_by"]) for r in rows] == [(2, 7)]         # the hardware park is not asked
    assert "proposed" not in rows[0]                                            # report-only
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    rows = tj.parks(root, ask=ask)
    assert rows[0]["proposed"].startswith("> **Deferred:** awaiting-answer (Q7) operator decision")
    assert path.read_text() == before                                           # the session applies it, not the script
    sys.path.insert(0, str(REPO / ".claude" / "hooks"))
    import sequencer_triage
    assert sequencer_triage.park_is_answered(rows[0]["proposed"], str(path))


def test_a_park_the_judge_cannot_place_is_left_alone(tmp_path, monkeypatch):
    root = park_root(tmp_path)
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    for answer in ({"answered_by": None, "why": ""}, {"answered_by": 99, "why": "not offered"}, None):
        assert tj.parks(root, ask=via(answer)) == []


# ---------------------------------------------------------------------------------------------- review round 1

def test_the_judge_never_sees_the_parks_own_question_numbers(tmp_path):
    root = park_root(tmp_path)
    seen = []
    tj.match_park("> **Deferred:** awaiting-answer Q7 and Q8: vendor the interpreter?",
                  (root / "todo/answers.md").read_text(), root,
                  ask=lambda use, q, ev, sch, **k: seen.extend(ev) or None)
    assert "Q7" not in seen[0]["text"] and "Q8" not in seen[0]["text"] and "Q?" in seen[0]["text"]


def test_a_match_that_would_not_open_the_park_is_skipped_and_never_repeats(tmp_path, monkeypatch):
    root = park_root(tmp_path)
    path = root / "todo/d/TODO-01-a.md"
    path.write_text(path.read_text().replace(
        "> **Deferred:** operator decision on whether", "> **Deferred:** awaiting-answer Q9 operator decision on whether"))
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    for _ in range(2):
        rows = tj.parks(root, ask=lambda *a, **k: {"answered_by": 7, "why": "Q7"})
        assert rows and "skipped" in rows[0] and "proposed" not in rows[0]


def test_a_short_whole_file_is_never_sent(tmp_path):
    (tmp_path / "one.txt").write_text("a single line\n")
    item = mechanics.lines_excerpt("one.txt", 1, 1, root=tmp_path)
    assert "whole file" in mechanics.check_request("loop-detect", "q", [item], {"type": "object"}, root=tmp_path)


def test_a_stage_during_the_duplicate_check_is_caught_by_the_generation_check(tmp_path, monkeypatch):
    """Review round 1: the judge call ran after the index-generation check, so a `git add` during it went unseen."""
    import importlib.util
    repo = tmp_path / "g"
    (repo / "todo" / "00-x").mkdir(parents=True)
    git = lambda *a: subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                                     "-c", "core.hooksPath=/dev/null", *a], check=True, capture_output=True, timeout=60)
    git("init", "-q")
    todo = repo / "todo" / "00-x" / "TODO-01-y.md"
    todo.write_text("# Y\n\n## 1. One\n\n> **Spawned-by:** root\n> **User impact:** x\n\n- [ ] a\n")
    git("add", ".")
    git("commit", "-q", "-m", "one")
    todo.write_text(todo.read_text() + "\n## 2. Two\n\n> **Spawned-by:** root\n> **User impact:** y\n\n- [ ] b\n")
    git("add", ".")
    spec = importlib.util.spec_from_file_location("tsc_for_test", str(REPO / "scripts" / "todo-staged-check.py"))
    tsc = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tsc)
    staged = []

    def stage_meanwhile(sections, docs=None):
        staged.append(sections)
        (repo / "other.txt").write_text("x")
        git("add", "other.txt")
    monkeypatch.setattr(tsc, "_warn_duplicate_sections", stage_meanwhile)
    monkeypatch.chdir(repo)
    assert tsc.main([]) == 1 and staged and staged[0][0][1] == 2



# ---------------------------------------------------------------------------------------------- review round 2

def test_no_caller_credential_reaches_the_judge(tmp_path, monkeypatch):
    judge = tmp_path / "judge.py"
    judge.write_text("import json, os, sys\nsys.stdin.read()\nprint(json.dumps({'verdict': 'yes' if not any("
                     "k in os.environ for k in ('OVERNIGHT_NOTIFY_URL', 'GH_TOKEN', 'ANTHROPIC_API_KEY')) else 'no'}))\n")
    monkeypatch.setenv("OVERNIGHT_NOTIFY_URL", "https://hooks.example.invalid/secret-token")
    monkeypatch.setenv("GH_TOKEN", "ghp_x")
    monkeypatch.setenv("ANTHROPIC_API_KEY", "sk-x")
    monkeypatch.setenv("CONCLAVE_JUDGE", str(judge))
    schema = {"type": "object", "additionalProperties": False, "required": ["verdict"],
              "properties": {"verdict": {"type": "string"}}}
    assert mechanics.ask("loop-detect", "q", [mechanics.excerpt("x", "y")], schema, root=tmp_path) == {"verdict": "yes"}


def test_progress_reports_none_as_3_and_a_failed_probe_as_something_else(tmp_path):
    root = busy_root(tmp_path)
    run = lambda r: subprocess.run([sys.executable, str(REPO / "scripts/overnight/loop_detect.py"), "progress",
                                    "--root", str(r)], capture_output=True, timeout=60).returncode
    assert run(root) == 3
    assert run(busy_root(tmp_path / "b", quiet_for=10)) == 0
    assert run(tmp_path / "missing") not in (0, 3)


def test_the_duplicate_check_sends_the_new_sections_lead_not_its_body(tmp_path):
    root = cache_root(tmp_path)
    body = "## 7. Randomise the load address\n\n> **User impact:** x\n\n- [ ] RDRAND slide\n\nLong prose " + "z" * 900
    seen = []
    tj.find_duplicate("todo/d/TODO-02-b.md", body, root, ask=lambda u, q, ev, sc, **k: seen.extend(ev) or None)
    assert "zzzz" not in seen[0]["text"] and "RDRAND slide" in seen[0]["text"]



# ---------------------------------------------------------------------------------------------- review round 3

def test_a_git_failure_is_unknown_progress_never_none(tmp_path):
    plain = tmp_path / "not-a-repo"
    plain.mkdir()
    rc = subprocess.run([sys.executable, str(REPO / "scripts/overnight/loop_detect.py"), "progress", "--root",
                         str(plain)], capture_output=True, timeout=60).returncode
    assert rc not in (0, 3)


def test_the_tail_is_read_once_and_bounded(tmp_path):
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "git status"})] * 50)
    with open(tr, "a") as fh:
        fh.write("Stop hook feedback\n" * 3)
    lines = ld.tail_lines(tr, max_bytes=2000)
    assert len("\n".join(lines)) <= 2000 and ld.stop_bounces(lines) == 3
    assert not lines[0].startswith("e\"") and lines[-1] == "Stop hook feedback"


def test_a_one_section_file_never_goes_to_the_judge_whole(tmp_path):
    root = cache_root(tmp_path)
    seen = []
    spy = lambda u, q, ev, sc, **k: seen.extend(ev) or None
    two = "## 7. Randomise the load address\n- [ ] RDRAND slide\n"
    tj.find_duplicate("todo/d/TODO-09-new.md", two, root, ask=spy, file_text=two)
    assert seen[0]["text"] == "## 7. Randomise the load address"
    seen.clear()
    one = "## 7. Randomise the load address\n"
    assert tj.find_duplicate("todo/d/TODO-09-new.md", one, root, ask=spy, file_text=one) is None and not seen


# ---------------------------------------------------------------------------------------------- section 78 round

def test_the_duplicate_check_works_without_a_todo_graph_cache(tmp_path, monkeypatch):
    root = cache_root(tmp_path)
    (root / "build" / "todo-cache.json").unlink()
    tj._LEADS.clear()
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    out = []

    class W:
        write = out.append
    new = [("todo/d/TODO-02-b.md", 7, "## 7. Randomise the kernel load address (KASLR)\n\n- [ ] RDRAND slide")]
    assert tj.warn_duplicates(new, root, ask=via({"covered_by": 0, "why": "same"}), out=W) == 1


def test_an_uncommitted_deletion_is_not_progress(tmp_path):
    root = busy_root(tmp_path)
    (root / "todo").mkdir()
    (root / "todo" / "gone.md").write_text("x")
    when = "@%d +0000" % (time.time() - 4000)
    subprocess.run(["git", "-C", str(root), "add", "."], check=True, timeout=60)
    subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q",
                    "-m", "y"], check=True, timeout=60, env={**os.environ, "GIT_COMMITTER_DATE": when,
                                                              "GIT_AUTHOR_DATE": when})
    (root / "todo" / "gone.md").unlink()
    now = time.time()
    # The first poll that sees the deletion stamps it: fresh roadmap progress, so no nudge right after it.
    assert now - ld.last_progress(root, now) < ld.NO_PROGRESS_SECS
    # The same deletion left pending ages from that stamp, never from the poll.
    later = now + ld.NO_PROGRESS_SECS + 60
    assert later - ld.last_progress(root, later) > ld.NO_PROGRESS_SECS
    # Once it is restored the stamp goes, so a second deletion of the same path is fresh again.
    (root / "todo" / "gone.md").write_text("x")
    import os as _os
    _os.utime(root / "todo" / "gone.md", (now - 4000, now - 4000))
    ld.last_progress(root, later)
    (root / "todo" / "gone.md").unlink()
    assert later - ld.last_progress(root, later) < ld.NO_PROGRESS_SECS


def test_a_verdict_is_logged_unacted_and_a_delivery_acted(tmp_path, monkeypatch):
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 20)
    monkeypatch.setattr(mechanics, "may_act", lambda use, root=None: True)
    out = ld.check(tr, root, time.time(), ask=via({"verdict": "repeating", "loop": "the same wait"}))
    assert out["nudge"]
    log = [json.loads(line) for line in (root / mechanics.REPORT_LOG).read_text().splitlines()]
    assert [(e["action"].split(":")[0], e["acted"]) for e in log] == [("verdict", False)]
    subprocess.run([sys.executable, str(REPO / "scripts/overnight/loop_detect.py"), "delivered", "--loop", "x",
                    "--root", str(root)], check=True, timeout=60)
    log = [json.loads(line) for line in (root / mechanics.REPORT_LOG).read_text().splitlines()]
    assert log[-1]["acted"] is True and log[-1]["action"].startswith("nudge delivered")


def test_the_scope_criterion_is_a_structured_classification():
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    asked = []

    def judge(status):
        def ask(use, question, evidence, schema, **kw):
            asked.append(evidence[0]["text"])
            answer = {"status": status, "why": "w"}
            return answer if status is None or kw["accept"](answer) else None
        return ask
    # The two answers keyword matching misread (section 78 round 3): an exclusion worded without the class's words
    # and a mention of "contrived" that leaves writer evasion undecided. The classification is what decides.
    excluded = "Threat model: C or Make constructs written to fool the reader are out of scope."
    undecided = "Rejected: broken link recipes in contrived build configurations. Writer evasion: not settled."
    assert rpl.scope_excludes_evasion(excluded, ask=judge("excluded")) == "excluded" and excluded in asked[-1]
    assert rpl.scope_excludes_evasion(undecided, ask=judge("undecided")) == "undecided"
    assert rpl.scope_excludes_evasion(undecided, ask=judge("included")) == "included"
    assert rpl.scope_excludes_evasion(excluded, ask=lambda *a, **k: None) is None
    assert rpl.scope_excludes_evasion("", ask=judge("excluded")) is None

def test_a_failed_record_run_withdraws_the_activation(tmp_path):
    mechanics.record_replay("loop-detect", "e.json", "2026-11-29", root=tmp_path)
    mechanics.record_replay("park-matcher", "e.json", "2026-11-29", root=tmp_path)
    mechanics.withdraw_replay("loop-detect", root=tmp_path)
    assert not mechanics.may_act("loop-detect", tmp_path) and mechanics.may_act("park-matcher", tmp_path)


# ---------------------------------------------------------------------------------------------- section 78 round 2

def _git(root, *args):
    subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                   check=True, timeout=60, capture_output=True)


def test_the_duplicate_check_judges_the_roadmap_the_commit_carries(tmp_path):
    root = tmp_path / "r"
    (root / "todo" / "d").mkdir(parents=True)
    _git(root, "init", "-q")
    cover = root / "todo" / "d" / "TODO-01-a.md"
    cover.write_text("# A\n\n## 3. Kernel address randomisation (KASLR)\n\n- [ ] RDRAND slide for the load address\n")
    _git(root, "add", ".")
    # The covering section is staged; the working copy undoes it, and an unstaged section appears in its place.
    cover.write_text("# A\n\n## 4. Unrelated working-tree draft about KASLR load address slides\n\n- [ ] x\n")
    sys.path.insert(0, str(REPO / "scripts"))
    import todo_fence
    files = todo_fence.staged_docs(str(root))[0]            # the hook's pinned index snapshot
    assert set(files) == {"todo/d/TODO-01-a.md"} and "## 3. Kernel address" in files["todo/d/TODO-01-a.md"]
    seen = []

    def spy(u, q, ev, sc, **k):
        seen.extend(e["text"] for e in ev[1:])
        return {"covered_by": 0, "why": "same"}
    new = "## 7. Randomise the kernel load address (KASLR)\n\n- [ ] RDRAND slide"
    hit = tj.find_duplicate("todo/d/TODO-02-b.md", new, root, ask=spy, files=files)
    assert hit[:2] == ("todo/d/TODO-01-a.md", 3)
    assert seen and all("working-tree draft" not in t for t in seen)


def test_a_record_settles_evidence_and_activation_under_one_lock(tmp_path):
    import fcntl
    import threading
    ev = tmp_path / "use.json"
    mechanics.settle_replay("loop-detect", True, ev, '{"replay": "passed"}\n', "2026-11-29", root=tmp_path)
    assert mechanics.may_act("loop-detect", root=tmp_path) and "passed" in ev.read_text()
    lock_path = (tmp_path / mechanics.MECHANICS_JSON).with_suffix(".json.lock")
    with open(lock_path, "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        t = threading.Thread(target=mechanics.settle_replay,
                             args=("loop-detect", False, ev, '{"replay": "failed"}\n', "2026-11-29"),
                             kwargs={"root": tmp_path})
        t.start()
        t.join(0.5)
        # A concurrent run holding the record cannot see its evidence replaced underneath it.
        assert t.is_alive() and "passed" in ev.read_text()
    t.join(10)
    assert "failed" in ev.read_text() and not mechanics.may_act("loop-detect", root=tmp_path)


def test_an_interrupted_failed_record_never_leaves_the_use_acting(tmp_path, monkeypatch):
    ev = tmp_path / "use.json"
    mechanics.settle_replay("loop-detect", True, ev, '{"replay": "passed"}\n', "2026-11-29", root=tmp_path)
    real = os.replace
    calls = []

    def stop_after_first(src, dst):
        calls.append(str(dst))
        real(src, dst)
        if len(calls) == 1:
            raise KeyboardInterrupt  # cancelled at the publication boundary
    monkeypatch.setattr(mechanics.os, "replace", stop_after_first)
    try:
        mechanics.settle_replay("loop-detect", False, ev, '{"replay": "failed"}\n', "2026-11-29", root=tmp_path)
    except KeyboardInterrupt:
        pass
    monkeypatch.setattr(mechanics.os, "replace", real)
    # Stopped after its first write, a failure has withdrawn the use; the evidence it names is never "failed".
    assert not mechanics.may_act("loop-detect", root=tmp_path)


# ---------------------------------------------------------------------------------------------- section 78 round 4

def test_a_fresh_session_on_a_quiet_checkout_is_not_busy_for_45_minutes(tmp_path):
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 20, start=time.time() - 60)
    asked = []
    assert ld.check(tr, root, time.time(), ask=lambda *a, **k: asked.append(1) or None) is None and not asked


def test_an_unfinished_call_is_pending_not_ok(tmp_path):
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 3)
    lines = tr.read_text().splitlines()[:-1]          # the last call's result has not arrived
    calls = ld.tool_calls(lines, tmp_path)
    assert calls[-1][2] is None and calls[0][2] is False
    rows = ld.evidence_for(calls, 0, time.time())[0]["text"].splitlines()
    assert rows[-1].endswith("pending") and rows[0].endswith("error")


def test_progress_reads_the_configured_reviews_directory(tmp_path, monkeypatch):
    root = busy_root(tmp_path)
    now = time.time()
    assert now - ld.last_progress(root, now) > ld.NO_PROGRESS_SECS
    elsewhere = tmp_path / "reviews"
    elsewhere.mkdir()
    (elsewhere / "manifest.jsonl").write_text("{}\n")      # a receipt just landed in the configured directory
    monkeypatch.setenv("CODEX_REVIEWS_DIR", str(elsewhere))
    assert now - ld.last_progress(root, now) < ld.NO_PROGRESS_SECS
    monkeypatch.setenv("CODEX_REVIEWS_DIR", "rel/reviews")
    assert ld.manifest_paths(root)[-1] == root / "rel/reviews/manifest.jsonl"


def test_a_fresh_broker_receipt_counts_beside_a_stale_override(tmp_path, monkeypatch):
    root = busy_root(tmp_path)
    stale = tmp_path / "override"
    stale.mkdir()
    (stale / "manifest.jsonl").write_text("{}\n")
    os.utime(stale / "manifest.jsonl", (time.time() - 9000, time.time() - 9000))
    monkeypatch.setenv("CODEX_REVIEWS_DIR", str(stale))
    default = root / ld.MANIFEST
    default.parent.mkdir(parents=True, exist_ok=True)
    default.write_text("{}\n")                          # the broker's receipt, just written
    now = time.time()
    assert now - ld.last_progress(root, now) < ld.NO_PROGRESS_SECS


def test_the_commit_hook_skips_the_duplicate_check_without_an_index_snapshot(monkeypatch, capsys):
    import importlib.util
    spec = importlib.util.spec_from_file_location("todo_staged_check", REPO / "scripts" / "todo-staged-check.py")
    tsc = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tsc)
    called = []
    monkeypatch.setattr(tj, "warn_duplicates", lambda *a, **k: called.append(k))
    monkeypatch.delenv("SKIP_DUPLICATE_SECTION_CHECK", raising=False)
    tsc._warn_duplicate_sections([("todo/d/TODO-02-b.md", 7, "## 7. x")], None)
    assert not called and "index could not be read" in capsys.readouterr().err
    # With the run's snapshot, only its roadmap files are judged.
    tsc._warn_duplicate_sections([("todo/d/TODO-02-b.md", 7, "## 7. x")],
                                 {"todo/d/TODO-02-b.md": "x", "todo/README.md": "y"})
    assert list(called[-1]["files"]) == ["todo/d/TODO-02-b.md"]


def test_one_roadmap_index_and_one_budget_serve_every_new_section(tmp_path, monkeypatch):
    built = []
    real = tj.Roadmap.__init__

    def counting(self, *a, **k):
        built.append(1)
        real(self, *a, **k)
    monkeypatch.setattr(tj.Roadmap, "__init__", counting)
    files = {"todo/d/TODO-01-a.md": "# A\n\n## 3. KASLR load address\n\n- [ ] RDRAND slide\n"}
    deadlines = []

    def ask(u, q, ev, sc, **k):
        deadlines.append(k["deadline"])
        return None
    new = [("todo/d/TODO-02-b.md", n, "## %d. KASLR load slide %d\n\n- [ ] x" % (n, n)) for n in (7, 8, 9)]
    tj.warn_duplicates(new, tmp_path, ask=ask, files=files)
    assert built == [1] and len(deadlines) == 3 and len(set(deadlines)) == 1
    deadlines.clear()
    tj.warn_duplicates(new, tmp_path, ask=ask, files=files, budget=0)       # spent: nothing more is judged
    assert deadlines == []
    assert tj.warn_duplicates(new, tmp_path, files=files) == 0               # no judge configured: nothing prepared


def test_the_loop_judge_is_held_inside_one_heartbeat_tick(tmp_path):
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 20)
    seen = {}

    def ask(*a, **k):
        seen.update(k)
        return None
    ld.check(tr, root, time.time(), ask=ask)
    assert seen["timeout"] == ld.JUDGE_SECS and ld.JUDGE_SECS < 300
    seen.clear()
    ld.check(tr, root, time.time() + 1, ask=ask, judge_secs=40)       # what the heartbeat's tick has left
    assert seen.get("timeout") in (None, 40)



def test_a_terminated_loop_check_leaves_no_judge_running(tmp_path):
    """The heartbeat's outer timeout terminates loop_detect.py mid-judgment: the judge, in its own session, is
    killed and reaped with it, and the question was already recorded as asked."""
    import signal as sig
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 20)
    pidfile = tmp_path / "judge.pid"
    judge = tmp_path / "judge.py"
    judge.write_text("import os, sys, time\nsys.stdin.read()\nopen(%r, 'w').write(str(os.getpid()))\ntime.sleep(120)\n"
                     % str(pidfile))
    (root / ".conclave").mkdir(exist_ok=True)
    (root / ".conclave" / "local.toml").write_text('[mechanics]\njudge = "%s"\n' % judge)
    proc = subprocess.Popen([sys.executable, str(REPO / "scripts/overnight/loop_detect.py"), "check", "--transcript",
                             str(tr), "--root", str(root), "--judge-secs", "100"], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        deadline = time.time() + 30
        while not pidfile.exists() and time.time() < deadline:
            time.sleep(0.1)
        assert pidfile.exists(), "the judge never started"
        jpid = int(pidfile.read_text())
        fd = os.pidfd_open(jpid)
        proc.send_signal(sig.SIGTERM)
        proc.wait(timeout=30)
        import select
        assert select.select([fd], [], [], 10)[0], "the judge outlived the terminated loop check"
        os.close(fd)
        assert json.loads((root / ld.STATE).read_text())["asked_at"]
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, sig.SIGKILL)
            proc.wait()
        if pidfile.exists():
            try:
                os.kill(int(pidfile.read_text()), sig.SIGKILL)
            except (ProcessLookupError, ValueError):
                pass


def test_a_terminated_loop_check_stops_a_worker_its_judge_left_behind(tmp_path):
    """The judge starts a worker that holds its output pipe and exits at once; terminating the loop check still
    stops the worker (the group is killed whatever the leader's state)."""
    import signal as sig
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 20)
    pidfile = tmp_path / "worker.pid"
    judge = tmp_path / "judge.py"
    judge.write_text("import subprocess, sys\nsys.stdin.read()\n"
                     "w = subprocess.Popen(['sleep', '120'])\nopen(%r, 'w').write(str(w.pid))\n" % str(pidfile))
    (root / ".conclave").mkdir(exist_ok=True)
    (root / ".conclave" / "local.toml").write_text('[mechanics]\njudge = "%s"\n' % judge)
    proc = subprocess.Popen([sys.executable, str(REPO / "scripts/overnight/loop_detect.py"), "check", "--transcript",
                             str(tr), "--root", str(root), "--judge-secs", "100"], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        deadline = time.time() + 30
        while not pidfile.exists() and time.time() < deadline:
            time.sleep(0.1)
        assert pidfile.exists(), "the judge never started its worker"
        wpid = int(pidfile.read_text())
        try:
            fd = os.pidfd_open(wpid)          # opened before the cancellation, so the exit is seen when it happens
        except ProcessLookupError:
            fd = None                         # already stopped: the runner stops the group as soon as the judge exits
        time.sleep(0.5)
        proc.send_signal(sig.SIGTERM)
        proc.wait(timeout=30)
        if fd is not None:
            import select
            assert select.select([fd], [], [], 10)[0], "the judge's worker outlived the terminated loop check"
            os.close(fd)
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, sig.SIGKILL)
            proc.wait()
        if pidfile.exists():
            try:
                os.kill(int(pidfile.read_text()), sig.SIGKILL)
            except (ProcessLookupError, ValueError):
                pass


def test_a_cancellation_while_the_judge_starts_up_still_stops_it(tmp_path, monkeypatch):
    """The caller unwinds (an interrupt raised by its signal handler) while the selector is being built, just after
    the judge started: the cleanup already owns the judge and stops it."""
    import selectors
    pidfile = tmp_path / "judge.pid"
    judge = [sys.executable, "-c", "import os, sys, time; open(%r, 'w').write(str(os.getpid())); time.sleep(120)"
             % str(pidfile)]
    real = selectors.DefaultSelector
    seen = {}

    def interrupted():
        deadline = time.time() + 20
        while not pidfile.exists() and time.time() < deadline:
            time.sleep(0.05)
        seen["pid"] = int(pidfile.read_text())
        seen["fd"] = os.pidfd_open(seen["pid"])
        raise KeyboardInterrupt
    monkeypatch.setattr(selectors, "DefaultSelector", interrupted)
    try:
        mechanics._run_judge(judge, b"", str(tmp_path), dict(os.environ), 60)
    except KeyboardInterrupt:
        pass
    monkeypatch.setattr(selectors, "DefaultSelector", real)
    import select
    assert select.select([seen["fd"]], [], [], 10)[0], "the judge survived a cancellation during its start-up"
    os.close(seen["fd"])



def test_a_preparation_that_spends_the_budget_leaves_the_cooldown_alone(tmp_path, monkeypatch):
    root = busy_root(tmp_path)
    tr = write_transcript(tmp_path / "t.jsonl", [("Bash", {"command": "sleep 5"})] * 20)
    real = ld.last_progress

    def slow(root_, now=None, deadline=None):
        time.sleep(1.2)                       # the progress probe takes the whole 1 s budget
        return real(root_, now)
    monkeypatch.setattr(ld, "last_progress", slow)
    asked = []
    assert ld.check(tr, root, time.time(), ask=lambda *a, **k: asked.append(1), judge_secs=1) is None
    assert not asked and not (root / ld.STATE).exists(), "no cooldown: the next tick may ask"
    monkeypatch.setattr(ld, "last_progress", real)
    ld.check(tr, root, time.time(), ask=lambda *a, **k: asked.append(1), judge_secs=60)
    assert asked == [1]


def test_a_replay_window_may_end_at_the_last_line(tmp_path):
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    t = tmp_path / "t.jsonl"
    t.write_text("a\nb\nc\n")
    w, at = rpl._window(t, 3)                  # the third line is the last: the window is all three
    assert at == 3 and w.read_text() == "a\nb\nc\n"
    w.unlink()
    with pytest.raises(SystemExit):
        rpl._window(t, lambda line: "never" in line)
    with pytest.raises(SystemExit):
        rpl._window(t, 5)
    t.write_text("a\nb")                       # the final record has no newline: still the second record
    w, at = rpl._window(t, 2)
    assert at == 2 and w.read_text() == "a\nb\n"
    w.unlink()
    with pytest.raises(SystemExit):
        rpl._window(t, 3)


def test_the_replay_window_never_holds_an_oversized_record_whole(tmp_path, monkeypatch):
    import tracemalloc
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    monkeypatch.setattr(ld, "TAIL_BYTES", 1 << 20)
    t = tmp_path / "t.jsonl"
    with open(t, "wb") as fh:
        fh.write(b"first\n" + ("\u00e9" * (6 << 20)).encode() + b"\nnear the end\nMARKER here\nafter\n")
    tracemalloc.start()
    w, at = rpl._window(t, lambda line: line.startswith("MARKER"))
    peak = tracemalloc.get_traced_memory()[1]
    tracemalloc.stop()
    assert at == 3 and peak < 8 << 20, peak               # a 12 MB record, read a piece at a time
    data = w.read_bytes()
    w.unlink()
    assert data.endswith(b"near the end\n") and len(data) <= (1 << 20) + 64



def test_the_replay_window_is_exactly_the_live_tail_before_the_stop(tmp_path, monkeypatch):
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    t = tmp_path / "t.jsonl"
    records = [b"aaaa\n", b"bbbbbbbbb\n", b"cccc\n", b"STOP\n", b"after\n"]
    t.write_bytes(b"".join(records))
    for tail in (10, 9, 6, 1000):
        monkeypatch.setattr(ld, "TAIL_BYTES", tail)
        prefix = tmp_path / "prefix.jsonl"
        prefix.write_bytes(b"".join(records[:3]))
        live = ld.tail_lines(prefix, max_bytes=tail)
        w, at = rpl._window(t, lambda line: line.startswith("STOP"))
        got = w.read_text().splitlines()
        w.unlink()
        assert at == 3 and got == live, (tail, got, live)


def test_a_spiral_stop_counts_only_when_its_wave_finished_before_the_last_round():
    """Round 2 of the spiral detector's threshold: the replay credited a stop by its wave's dispatch time, so a wave
    dispatched before a spiral's last round but finished after it counted as a stop in time."""
    sys.path.insert(0, str(REPO / "scripts" / "overnight" / "replay" / "mechanics"))
    import replay as rpl
    times = ["2026-11-28 13:09:36", "2026-11-28 13:47:10", "2026-11-28 13:06:59", "2026-11-28 13:46:59"]
    assert rpl.stopped_before(times, "2026-11-28 13:07", "2026-11-28 13:47") == ["13:09", "13:46"]
