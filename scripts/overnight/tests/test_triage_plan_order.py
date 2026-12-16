#!/usr/bin/env python3
"""The triage oracle follows the implementation plan (developer tooling stack,
section 18).

`--next` keeps the live cursor file while it has a section the run can start,
then opens the owner of the first plan row that can be built, and falls back
to traversal order when the plan cannot answer. `runnable_sections` decides
which open sections the run may start: a shipped section owes only its review
and is always runnable; one not yet shipped must be on the plan's buildable
list. The plan answer is injected (`ready=`) so the order logic is tested
without building a graph; `plan_ready` itself is tested for its refusal
direction, where a missing tool means "no answer", never "nothing is ready".
"""
import contextlib
import io
import json
import os
import pathlib
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / ".claude/hooks"))
import sequencer_triage as st  # noqa: E402

A = "todo/00-alpha/TODO-01-alpha.md"
B = "todo/01-beta/TODO-01-beta.md"
C = "todo/01-beta/TODO-02-gamma.md"


def write(root, rel, text):
    p = pathlib.Path(root) / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text)


def entry(path, domain, statuses):
    return {"file_path": path, "domain": domain,
            "sections": [{"n": n, "status": s, "deliverable": f"s{n}", "depends_on": []}
                         for n, s in statuses]}


def body(ns):
    return "# T\n\n" + "".join(f"## {n}. S{n}\n\n- [ ] item\n\n" for n in ns)


def corpus(root):
    write(root, A, body([1, 2]))
    write(root, B, body([1, 2]))
    write(root, C, body([1]))
    return [entry(A, "00-alpha", [(1, " "), (2, " ")]),
            entry(B, "01-beta", [(1, " "), (2, "x")]),
            entry(C, "01-beta", [(1, " ")])]


def set_cursor(root, path, active=True):
    write(root, st.RUN_STATE, json.dumps({"active": active, "file": path}))


def test_the_first_buildable_plan_row_picks_the_file():
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        # Traversal order would open A; the plan says only gamma 1 can be built.
        e, cls = st.next_file(cache, root, ready=[(C, 1)])
        assert cls == st.NEEDS_WORK and e["file_path"] == C, e


def test_the_cursor_file_is_kept_while_it_has_a_runnable_section():
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        set_cursor(root, B)
        # B 2 shipped and owes its review: runnable even though no B row is ready.
        e, _ = st.next_file(cache, root, ready=[(C, 1)])
        assert e["file_path"] == B, e
        # A stopped run's cursor does not hold the run.
        set_cursor(root, B, active=False)
        e, _ = st.next_file(cache, root, ready=[(C, 1)])
        assert e["file_path"] == C, e


def test_a_pinned_row_leads_the_cursor_file_but_not_its_owed_review():
    """The plan's Pinned first line is the operator's build order, so it crosses files: the rest of the cursor's
    file waits. A built section's review is still finished first."""
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        ready = st.PlanRows([(C, 1), (A, 1), (A, 2)])
        ready.pinned = frozenset({(C, 1)})
        set_cursor(root, A)
        assert st.next_file(cache, root, ready=ready)[0]["file_path"] == C
        real, st.owed_reviews = st.owed_reviews, lambda *a: (frozenset({(B, 2)}), [])
        try:                                           # a pin whose review waits for the reviewer is passed over
            held = st.PlanRows([(B, 2), (C, 1), (B, 1)])
            held.pinned = frozenset({(B, 2), (C, 1)})
            assert st.next_file(cache, root, ready=held)[0]["file_path"] == C
        finally:
            st.owed_reviews = real
        set_cursor(root, B)                            # B 2 is built and owes its review
        assert st.next_file(cache, root, ready=ready)[0]["file_path"] == B


def test_the_planner_lists_pinned_rows_first():
    """Pins in their own order, ahead of every other row, infrastructure included; one not buildable is passed over."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("todo_plan", HERE.parents[2] / "scripts" / "todo-plan.py")
    tp = importlib.util.module_from_spec(spec)
    sys.modules["todo_plan"] = tp
    spec.loader.exec_module(tp)
    refs = [f"D0{i} T01 \u00a71" for i in range(5)]

    class FakePlan:
        lines = [f"> **Pinned first:** `{refs[3]}`, `{refs[4]}`, `{refs[2]}`"]
        rows = {r: i for i, r in enumerate(refs)}

        def order(self):
            return list(refs)
    real, tp.buildable = tp.buildable, lambda s: s != refs[4]
    try:
        assert tp.build_order(FakePlan(), {r: r for r in refs}) == [refs[3], refs[2], refs[0], refs[1]]
    finally:
        tp.buildable = real


def test_plan_ready_carries_the_pins():
    with tempfile.TemporaryDirectory() as root:
        write(root, st.PLAN_TOOL, "class R(list):\n    pinned = 1\n\n\ndef ready_rows(root, nodes=None):\n"
                                  "    return R([('x', 3), ('y', 1)])\n")
        assert st.plan_ready(root).pinned == {("x", 3)}


def test_the_cursor_file_is_left_when_nothing_in_it_can_start():
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        set_cursor(root, A)
        e, _ = st.next_file(cache, root, ready=[(C, 1)])
        assert e["file_path"] == C, e


def test_no_plan_answer_falls_back_to_traversal_order():
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        set_cursor(root, C)
        e, _ = st.next_file(cache, root, ready=None)
        assert e["file_path"] == A, e
        # An empty plan answer (nothing buildable) still never stops the run:
        # the shipped B 2 is the runnable work.
        e, _ = st.next_file(cache, root, ready=[])
        assert e["file_path"] == B, e


def test_a_runnable_review_beats_an_earlier_waiting_file():
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        # Nothing buildable, no cursor: A waits, B 2 owes its review.
        e, cls, waiting = st.pick_next(cache, root, ready=[])
        assert e["file_path"] == B and not waiting, e
        # With nothing runnable anywhere the first open file is named, flagged.
        cache[1]["sections"][1]["status"] = " "
        e, cls, waiting = st.pick_next(cache, root, ready=[])
        assert cls == st.NEEDS_WORK and e["file_path"] == A and waiting, e


def test_runnable_sections_skip_a_section_whose_dependencies_are_open():
    with tempfile.TemporaryDirectory() as root:
        cache = corpus(root)
        a, b = cache[0], cache[1]
        _, per_a = st.classify_file(a, root)
        _, per_b = st.classify_file(b, root)
        assert st.runnable_sections(a, per_a, [(A, 2)]) == [2]
        assert st.runnable_sections(a, per_a, []) == []
        assert st.runnable_sections(a, per_a, None) == [1, 2]
        # Shipped and unreviewed: runnable whatever the plan says.
        assert st.runnable_sections(b, per_b, []) == [2]
        # In progress is not shipped: it can still hold implementation work,
        # so it waits for its dependencies like any unbuilt section.
        b["sections"][1]["status"] = "/"
        assert st.runnable_sections(b, per_b, []) == []
        assert st.runnable_sections(b, per_b, [(B, 2)]) == [2]


def plan_stub(rows):
    return f"def ready_rows(root, nodes=None):\n    return {rows!r}\n"


def test_plan_ready_with_no_tool_is_no_answer():
    with tempfile.TemporaryDirectory() as root:
        assert st.plan_ready(root) is None
        write(root, st.PLAN_TOOL, "raise SystemExit(2)\n")
        assert st.plan_ready(root) is None
        write(root, st.PLAN_TOOL, "def ready_rows(root, nodes=None):\n    raise RuntimeError('no plan')\n")
        assert st.plan_ready(root) is None
        write(root, st.PLAN_TOOL, plan_stub([("x", 3), ("bad",), ("y", "4")]))
        assert st.plan_ready(root) == [("x", 3)]


def test_the_planner_gets_the_certified_nodes_not_the_classified_ones():
    # The stub reports what it was handed: the freshly validated nodes, or
    # None (rebuild) when the cache is not fresh; never the oracle's own list.
    with tempfile.TemporaryDirectory() as root:
        write(root, st.PLAN_TOOL, "def ready_rows(root, nodes=None):\n    return [(repr(nodes), 0)]\n")
        real = st._fresh_nodes
        try:
            st._fresh_nodes = lambda r: None
            assert st.plan_ready(root, ["classified"]) == [("None", 0)]
            st._fresh_nodes = lambda r: ["certified"]
            assert st.plan_ready(root, ["classified"]) == [("['certified']", 0)]
        finally:
            st._fresh_nodes = real
        st._LOADED_FROM = None
        assert st._fresh_nodes(root) is None


def test_a_replaced_cache_is_read_again_not_trusted():
    import shutil
    import subprocess
    repo = HERE.parents[2]
    with tempfile.TemporaryDirectory() as root:
        shutil.copytree(repo / "todo", pathlib.Path(root) / "todo")
        shutil.copytree(repo / "scripts" / "todo-graph", pathlib.Path(root) / "scripts" / "todo-graph",
                        ignore=shutil.ignore_patterns("tests", "__pycache__"))
        cache = pathlib.Path(root) / "build" / "todo-cache.json"
        cache.parent.mkdir()

        def build():
            subprocess.run([sys.executable, str(pathlib.Path(root) / "scripts/todo-graph/build.py"), "--quiet",
                            "--root", str(pathlib.Path(root) / "todo"), "--repo-root", root, "--output", str(cache)],
                           check=True, timeout=120)
        build()
        st._LOADED_FROM = str(cache)
        try:
            first = st._fresh_nodes(root)
            assert first is not None
            f = pathlib.Path(root) / "todo/00-infrastructure/TODO-01-developer-tooling-stack.md"
            f.write_text(f.read_text() + "\n")
            assert st._fresh_nodes(root) is None  # edited, not rebuilt: stale
            build()  # the cache file is replaced after the oracle's first load
            assert st._fresh_nodes(root) is not None  # the replacement is read and certified
        finally:
            st._LOADED_FROM = None


def test_a_finished_queue_never_consults_the_plan():
    # A planner that would raise proves it is not called: DONE and BLOCKED
    # come from classification alone, so a slow or broken plan cannot keep a
    # finished run alive.
    with tempfile.TemporaryDirectory() as root:
        write(root, st.PLAN_TOOL, "raise AssertionError('the plan was consulted')\n")
        write(root, A, "# T\n\n## 1. S1\n\n- [x] item\n\n> **Verified:** x\n> **Quality reviewed:** y\n")
        cache = [entry(A, "00-alpha", [(1, "x")])]
        calls = []
        real = st.plan_ready
        st.plan_ready = lambda *a: calls.append(a) or real(*a)
        try:
            e, cls = st.next_file(cache, root)
        finally:
            st.plan_ready = real
        assert e is None and cls is None and not calls, (e, cls, calls)
        # The CLI path too, for a finished and for a blocked queue.
        import io
        st.plan_ready = lambda *a: calls.append(a) or real(*a)
        try:
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                assert st.cmd_next(cache, root) == 0
            assert json.loads(out.getvalue()) == {"status": "DONE", "file": None}
            write(root, A, "# T\n\n## 1. S1\n\n- [x] item\n\n> **Deferred:** awaiting-hardware\n")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                assert st.cmd_next(cache, root) == 0
            assert json.loads(out.getvalue())["status"] == st.BLOCKED
        finally:
            st.plan_ready = real
        assert not calls, calls


def test_plan_ready_reads_the_real_plan():
    root = str(HERE.parents[2])
    rows = st.plan_ready(root)
    assert rows is not None and rows, "the repository's plan gave no answer"
    assert all(os.path.isfile(os.path.join(root, f)) for f, _ in rows[:20])


def test_the_packet_skips_waiting_and_blocked_sections_end_to_end():
    """cmd_classify on a fixture feeds advance-work's main: section 1 waits on
    a dependency, section 2 is parked (BLOCKED), section 3 is buildable. The
    packet must name 3. Only the subprocess seam is replaced."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("advance_work", HERE.parent / "advance-work.py")
    aw = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(aw)
    with tempfile.TemporaryDirectory() as root:
        write(root, A, "# T\n\n## 1. S1\n\n- [ ] item\n\n## 2. S2\n\n- [x] item\n\n"
                       "> **Deferred:** awaiting-hardware\n\n## 3. S3\n\n- [ ] item\n")
        write(root, st.PLAN_TOOL, plan_stub([(A, 3)]))
        cache = [entry(A, "00-alpha", [(1, " "), (2, "x"), (3, " ")])]
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            st.cmd_classify(cache, root, A)
        classified = json.loads(out.getvalue())
        by_n = {s["n"]: s for s in classified["sections"]}
        assert by_n[1].get("waiting") and by_n[2]["class"] == st.BLOCKED and not by_n[3].get("waiting"), by_n

        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            st.cmd_next(cache, root)
        nxt = json.loads(out.getvalue())
        assert nxt["file"] == A and nxt["sections"] == classified["sections"], nxt

        def fake(cmd, cwd, timeout=120):
            if "--next" in cmd:
                return nxt
            assert "--classify" not in cmd, "one advance must not classify twice"
            return None
        aw._json_out = fake
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            aw.main(["--project", root, "--no-pack"])
        packet = json.loads(out.getvalue())
        assert packet["next_section"]["n"] == 3, packet
        # Every open section waiting: the packet names the first, flagged.
        stalled = dict(nxt, sections=[{"n": 1, "class": "NEEDS_WORK", "waiting": True}, {"n": 2, "class": "BLOCKED"}])
        aw._json_out = lambda cmd, cwd, timeout=120: stalled if "--next" in cmd else None
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            aw.main(["--project", root, "--no-pack"])
        packet2 = json.loads(out.getvalue())
        assert packet2["action"] == "work" and packet2["next_section"] == {"n": 1, "class": "NEEDS_WORK", "waiting": True}, packet2
        assert packet["sections_summary"]["waiting"] == 1 and packet["sections_summary"]["deferred"] == 1, packet



def stale_cache(root, builder, nodes, fresh=None):
    """Run current_nodes on a root whose cache (NODES) no longer matches its files, with BUILDER as build.py."""
    write(root, "scripts/todo-graph/build.py", builder)
    write(root, "build/todo-cache.json", json.dumps(nodes))
    saved = {k: getattr(st, k) for k in ("_fresh_nodes", "load_cache", "_LOADED_FROM", "_LOADED_KEY", "_STALE")}

    def load(path, _root):
        st._LOADED_FROM, st._LOADED_KEY = path, st._cache_key(path)
        return json.loads(pathlib.Path(path).read_text())
    st.load_cache, st._fresh_nodes, st._STALE = load, fresh or (lambda _root: None), False
    return saved, load(os.path.join(root, "build/todo-cache.json"), root)


def restore(saved):
    for k, v in saved.items():
        setattr(st, k, v)


def writes(nodes):
    return "import sys\nopen(sys.argv[sys.argv.index('--output') + 1], 'w').write(" + repr(json.dumps(nodes)) + ")\n"


def test_a_section_added_after_the_cache_was_built_is_picked():
    """2026-12-16: a pull pinned a new section first; the cache predated it and the run opened the next file."""
    with tempfile.TemporaryDirectory() as root, tempfile.TemporaryDirectory() as tmp:
        old = corpus(root)
        new = [*old[:2], entry(C, "01-beta", [(1, "x"), (2, " ")])]
        saved, cache = stale_cache(root, writes(new), old)
        try:
            assert st.current_nodes(cache, root, tmp) == new
            assert st._LOADED_FROM.startswith(tmp) and not st._STALE      # the planner reads the rebuilt one too
        finally:
            restore(saved)


def test_a_fresh_cache_is_not_rebuilt_but_one_replaced_since_is():
    with tempfile.TemporaryDirectory() as root, tempfile.TemporaryDirectory() as tmp:
        old = corpus(root)
        new = [entry(C, "01-beta", [(1, "x"), (2, " ")])]
        saved, cache = stale_cache(root, writes(new), old, fresh=lambda _root: old)
        try:
            assert st.current_nodes(cache, root, tmp) is cache
            write(root, "build/new.json", "[]")                          # what replaced it is not trusted either
            os.replace(os.path.join(root, "build/new.json"), os.path.join(root, "build/todo-cache.json"))
            assert st.current_nodes(cache, root, tmp) == new
        finally:
            restore(saved)


def test_without_a_rebuild_the_queue_is_never_called_done():
    """The stale nodes are all complete, and a section they do not know is open."""
    with tempfile.TemporaryDirectory() as root, tempfile.TemporaryDirectory() as tmp:
        corpus(root)
        saved, cache = stale_cache(root, "raise SystemExit(1)\n", [])
        out, err = io.StringIO(), io.StringIO()
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                nodes = st.current_nodes(cache, root, tmp)
                assert nodes is cache and st.plan_ready(root, nodes) is None    # and no second build
                assert st.cmd_next(nodes, root) == 2
            assert "DONE" not in out.getvalue() and "REFUSING" in err.getvalue()
        finally:
            restore(saved)


def gone(pid):
    """Whether process PID has ended (or is a zombie nobody reaped). It may vanish between any two looks at it."""
    try:
        return pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] == "Z"
    except (FileNotFoundError, ProcessLookupError):
        return True


def test_a_build_that_runs_over_leaves_no_child():
    with tempfile.TemporaryDirectory() as root, tempfile.TemporaryDirectory() as tmp:
        pidfile = os.path.join(root, "child")
        saved, cache = stale_cache(root, "import subprocess\np = subprocess.Popen(['sleep', '30'])\n"
                                   f"open({pidfile!r}, 'w').write(str(p.pid))\np.wait()\n", [])
        limit, st.REBUILD_SECS = st.REBUILD_SECS, 1.0
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                assert st.current_nodes(cache, root, tmp) is cache and st._STALE
            pid = pathlib.Path(pidfile).read_text()
            for _ in range(40):
                if gone(pid):
                    break
                time.sleep(0.05)
            else:
                raise AssertionError("the build's child outlived it")
        finally:
            st.REBUILD_SECS = limit
            restore(saved)


if __name__ == "__main__":
    fails = []
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            try:
                fn()
                print(f"  PASS {name}")
            except Exception as exc:
                fails.append(name)
                print(f"  FAIL {name}: {exc!r}")
    print(f"triage plan order: {len(fails)} failed, {sum(1 for n in globals() if n.startswith('test_'))} tests")
    sys.exit(1 if fails else 0)
