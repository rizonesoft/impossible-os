#!/usr/bin/env python3
"""
sequencer_triage.py -- triage/traversal oracle for the overnight sequencer.

Pure read-only classifier over the todo-graph cache (build/todo-cache.json)
plus a markdown scan for section review stamps. The overnight-sequencer skill
and run_phase_guard.py use it to decide, deterministically:

  * which TODO file to work next (full-repo numeric traversal), and
  * for a given file, which sections are DONE / NEEDS_WORK.

A section is DONE only if it is genuinely finished by the operator's definition:
either fully shipped-AND-reviewed (BOTH a `> **Verified:**` stamp AND a
`> **Quality reviewed:**` stamp), or naturally deferred (a `> **Deferred:**`
stamp parks it -- a deferred section legitimately carries neither Verified nor
Quality-reviewed). Everything else is NEEDS_WORK.

Classes
  DONE        shipped [x]/[/] with BOTH Verified AND Quality-reviewed stamps,
              OR a [x]/[/] section carrying a TERMINAL Deferred stamp (parked).
  BLOCKED     a [x]/[/] section whose Deferred stamp carries an `awaiting-*`
              token (recoverable: operator answer, hardware, infra). A stamp
              that waits only on questions answered in todo/answers.md is no
              longer a park: the section reads NEEDS_WORK. The run
              stays armed; fixpoint refuses (3-state oracle, runner-kit
              2026-07-03 -- prevents a mass recoverable-park reading as DONE).
  NEEDS_WORK  anything else -- [ ]/blank, an in-progress [/], OR a shipped [x]
              that is missing either stamp (shipped-but-unreviewed is NOT done).

There is deliberately no "DONE_UNSTAMPED" class: a shipped section with no
review stamps is unreviewed work, not done. (Removed 2026-06-16 -- the prior
oracle trusted unstamped [x] as "old-system work" and silently skipped its
review; the operator's bar is shipped AND reviewed.)

File class = DONE if every section is DONE; else NEEDS_WORK.

Which file and section come next follows the implementation plan
(scripts/todo-plan.py, todo/implementation-plan.md). A NEEDS_WORK section is
RUNNABLE when it has shipped and owes only its review, or when the plan says it
can be built now (every section it depends on is done). `--next` opens the
first pinned row that can be built (the plan's Pinned first line), across files,
once the cursor file owes no review; with none, it keeps the run's cursor file while that file has a runnable section, so the run finishes a
file before it moves; then it opens the owner of the first plan row that can be
built. `--classify` marks every other NEEDS_WORK section `waiting`, and the
packet builder skips those while anything else can start; when every open
section waits it names the first, which the run works as far as its finished
dependencies allow. Readiness is computed in-process from this oracle's own
cache, and only once a file has to be chosen. When the plan cannot answer (no tool, no plan, a
graph error) every NEEDS_WORK section counts as runnable and `--next` falls back
to traversal order: the run keeps working rather than stopping on a planning
fault. Blocked-with-XREF items inside a section are still deferred by the
implement/review skills and retried by the fixpoint loop.

CLI
  sequencer_triage.py --next            -> next file to work (path + class), or DONE
  sequencer_triage.py --classify PATH   -> JSON: per-section classes for a file
  sequencer_triage.py --summary         -> table: every file + class
  sequencer_triage.py --selftest        -> structural self-checks, exit 0/1

Honors --cache PATH (default build/todo-cache.json) and --repo-root.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

VERIFIED_RE = re.compile(r"^>\s*\*\*Verified:\*\*")
QUALITY_RE = re.compile(r"^>\s*\*\*Quality reviewed:\*\*")
DEFERRED_RE = re.compile(r"^>\s*\*\*Deferred:\*\*")
# File-level lifecycle stamps -- live in the preamble (before the first
# `## N.` section) and record that the per-file pipeline Stages 1-2 ran:
# validate-todo-file and gap-audit-todo (+ its mandatory codex-gap-audit).
VALIDATED_RE = re.compile(r"^>\s*\*\*Validated:\*\*")
GAP_AUDITED_RE = re.compile(r"^>\s*\*\*Gap-audited:\*\*")
TODO_NUM_RE = re.compile(r"/TODO-(\d+)-")
# An implementation TODO lives in a numbered domain dir and is named TODO-NN-*.
# This excludes INDEX.md and non-TODO doctrine files (e.g. the runner-doctrine
# TODO-Claude-Overnight-Runner.md), which the runner must never "work".
IMPL_TODO_RE = re.compile(r"(?:^|/)todo/\d\d-[^/]+/TODO-\d+-[^/]*\.md$")

# THE SHARED PARSER (TODO-06 consolidation). This hook is the triage oracle --
# the authority every sequencer phase classifies from -- and it kept a private
# column-zero `## N.` grammar after the producer and gates moved onto the
# shared projection. Measured consequence (v14 finding, 2026-08-12): for
# `## 1. Root` / `- ## 2. Nested` / stamps under the nested heading, this walk
# never advanced past section 1 and assigned BOTH stamps to it, so an
# unstamped shipped root read DONE (unreviewed work skipped) while the stamped
# nested section read NEEDS_WORK (completed work looped).
#
# LOADED LAZILY, not at module import. `run_phase_guard.py` imports this module
# for verbs that never touch section parsing (cursor/phase/rotation), and the
# runner suite copies this file ALONE into stripped fixtures; a top-level
# `import todo_fence` would make the whole module unimportable there. The
# import happens inside `_scan_sections`, so only the stamp/lifecycle walks
# require the parser. Failure raises loudly -- a silent fallback to a private
# grammar would be the exact drift this consolidation removes.
_fence = None


def _load_fence():
    global _fence
    if _fence is None:
        scripts_dir = str(Path(__file__).resolve().parents[2] / "scripts")
        if scripts_dir not in sys.path:
            sys.path.insert(0, scripts_dir)
        import todo_fence as _f
        _fence = _f
    return _fence


def is_impl_todo(file_path):
    return bool(IMPL_TODO_RE.search(file_path.replace("\\", "/")))

DONE = "DONE"
NEEDS_WORK = "NEEDS_WORK"
BLOCKED = "BLOCKED"

# Recoverable-vs-terminal deferral split (runner-kit 3-state oracle, adopted
# 2026-07-03). A `> **Deferred:**` stamp carrying an `awaiting-<token>` word
# (awaiting-answer, awaiting-hardware, awaiting-infra, ...) marks a blocker
# that is expected to CLEAR (operator answers todo/answers.md, hardware
# arrives, infra lands) -- the section reads BLOCKED, the file can never
# reach DONE through it, and the run stays armed instead of reporting a
# false fixpoint. A Deferred stamp WITHOUT the token is terminal-parked
# (resolved out-of-band via its XREF owner) and stays DONE-equivalent,
# preserving the pre-2026-07-03 behavior for every existing stamp.
DEFERRED_RECOVERABLE_RE = re.compile(r"\bawaiting-[a-z0-9-]+\b", re.I)
# A stamp that waits on an ANSWER stops waiting when the answer exists. Until
# 2026-11-11 nothing read todo/answers.md back: all 37 questions had an answer
# and 36 sections still read BLOCKED on them, so the run would never return to
# work whose decision had been made. Such a stamp now counts as no stamp, and
# the section is open work: the answer is the instruction.
AWAITING_ANSWER_RE = re.compile(r"\bawaiting-answer\b", re.I)
_ANSWERED_CACHE = {}


def _questions_module():
    """scripts/overnight/collect-questions.py, the owner of the answer-reading rules."""
    import importlib.util
    src = Path(__file__).resolve().parents[2] / "scripts" / "overnight" / "collect-questions.py"
    spec = importlib.util.spec_from_file_location("_collect_questions_for_triage", str(src))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _answered_questions(md_path, answers_text=None):
    """The numbers of the answered questions in `answers_text`, or else in the
    todo/answers.md above `md_path`.

    A caller judging a snapshot other than the working tree (the staged-commit
    check reads the index) passes that snapshot's answers.md text, so a park and
    its answer are judged from the same generation. The reading rules are
    scripts/overnight/collect-questions.py's own (what counts as a question block
    and as an answer), loaded from it, never copied. Any failure reads as
    "nothing answered": the park then holds, as before."""
    try:
        if answers_text is not None:
            mod = _questions_module()
            return mod, mod.answered_question_numbers(answers_text)
        answers = Path(md_path).resolve().parents[1] / "answers.md"
        stat = answers.stat()
        key = (str(answers), stat.st_mtime_ns, stat.st_size)
        if key not in _ANSWERED_CACHE:
            mod = _questions_module()
            _ANSWERED_CACHE.clear()
            _ANSWERED_CACHE[key] = (mod, mod.answered_question_numbers(answers.read_text(encoding="utf-8")))
        return _ANSWERED_CACHE[key]
    except Exception:  # noqa: BLE001 -- an unreadable answers file must not open a park
        return None, set()


def park_is_answered(stamp_line, md_path, answers_text=None):
    """True when a Deferred stamp waits only on questions that have an answer
    (in `answers_text` when given, else in the answers.md beside `md_path`'s TODO tree)."""
    if not AWAITING_ANSWER_RE.search(stamp_line):
        return False
    waits_on_other = [m for m in DEFERRED_RECOVERABLE_RE.findall(stamp_line) if m.lower() != "awaiting-answer"]
    if waits_on_other:
        return False  # it also waits on hardware, an operator action or the like
    mod, answered = _answered_questions(md_path, answers_text)
    return bool(mod) and mod._waits_only_on_answered(stamp_line, answered)


def repo_root(override=None):
    if override:
        return os.path.abspath(override)
    # walk up from cwd looking for a .git dir
    d = os.path.abspath(os.getcwd())
    while d != "/":
        if os.path.isdir(os.path.join(d, ".git")):
            return d
        d = os.path.dirname(d)
    return os.path.abspath(os.getcwd())


# The file the oracle's nodes were loaded from, so readiness can tell whether
# those nodes are fresh enough to plan from (see plan_ready).
_LOADED_FROM = None


def load_cache(cache_path, root):
    global _LOADED_FROM
    path = cache_path if os.path.isabs(cache_path) else os.path.join(root, cache_path)
    _LOADED_FROM = path
    if not os.path.exists(path):
        raise FileNotFoundError(
            f"todo-graph cache not found: {path} "
            "(run: bash scripts/todo-graph/build-and-validate.sh --keep-cache)"
        )
    # VALIDATE, do not merely parse. A raw `json.load` accepts `[]` and any
    # half-written array, and an EMPTY cache makes every file classify DONE --
    # so `--next` answers {"status":"DONE","file":null} and the runner declares
    # the entire queue finished over work it simply could not see. Reproduced
    # 2026-08-06 (Codex review of the todo-metadata-layer section 17) and again
    # 2026-08-07 before this fix. A truncated cache is reachable in ordinary
    # operation: a concurrent build, a killed rebuild, a full disk.
    #
    # `cache_schema.load_and_validate` already rejects `[]` and malformed nodes,
    # and is what the other readers were routed through. Routing this one too
    # makes a corrupt cache an ERROR the run stops on, instead of a silent
    # completion verdict -- the difference between refusing and lying.
    #
    # Falls back to the raw parse ONLY if the validator cannot be imported, so a
    # missing scripts/ tree degrades to previous behaviour rather than wedging.
    try:
        sys.path.insert(0, os.path.join(root, "scripts", "todo-graph"))
        import cache_schema  # noqa: E402
        nodes, _info = cache_schema.load_and_validate(
            Path(path), Path(root) / "todo",
            check_stale=False, profile=cache_schema.PROFILE_SECTIONS)
        return nodes
    except ImportError:
        with open(path, encoding="utf-8") as fh:
            data = json.load(fh)
        if not isinstance(data, list):
            raise ValueError("unexpected cache shape: expected a top-level list")
        return data


_SCAN_MEMO = {}                                        # one entry: holding the corpus cost 167 MB a pick


def _file_key(md_path, st):
    """One file's identity for a memo: a replacement (a rename over it) is another inode."""
    return (os.path.abspath(md_path), st.st_dev, st.st_ino, st.st_mtime_ns, st.st_size)


def _read_scan(md_path):
    """(text, scan, sections) of one TODO. The last file read is kept (_file_key): classification and
    the lane reservations read a file one straight after the other."""
    st = os.stat(md_path)
    key = _file_key(md_path, st)
    hit = _SCAN_MEMO.get(key)
    if hit is None:
        with open(md_path, encoding="utf-8") as fh:
            text = fh.read()
        hit = (text, *_scan_sections(text))
        _SCAN_MEMO.clear()
        _SCAN_MEMO[key] = hit
    return hit


def _scan_sections(text):
    """(scan, [(n_or_None, heading_line, body_start, body_end)]) -- shared walk.

    Mirrors `todo-reachability.py:_sections`, the projection the producer and
    gates already share: headings come from `leaf_views` (so `- ## 2. Nested`
    is a real section), fenced and blockquoted lines are never boundaries, and
    a body ends at the next `## ` of ANY kind -- closing matter such as
    `## Unit Tests` ends the last numbered section rather than inheriting its
    stamps. An over-long heading still delimits its section but has no usable
    number, so it yields None and nothing attributes to it.
    """
    fence = _load_fence()
    scan = fence.scan_text(text)
    mask, leaves = scan.mask, scan.leaf_views
    in_bq = scan.in_blockquote
    starts = [(i, h) for i, l in enumerate(leaves)
              if not mask[i] and not in_bq(i)
              and (h := fence.classify_heading(l)).kind != "none"]
    total = len(scan.lines)
    out = []
    for ln, head in starts:
        end = total
        for j in range(ln + 1, total):
            if not mask[j] and not in_bq(j) and fence.is_h2(leaves[j]):
                end = j
                break
        out.append((head.n if head.kind == "ok" else None, ln, ln + 1, end))
    return scan, out


# section_stamps' and file_lifecycle's results in a one-shot run of this script: the planner asks for the whole
# corpus a second time, and --next asks for the chosen file's lifecycle after it.
# None in every other process: one that lives longer would keep a park's verdict past an edit of answers.md.
_STAMP_MEMO = None


def section_stamps(md_path):
    """Map section number -> set of stamp kinds present: 'V', 'Q', 'D'.

    V = `> **Verified:**`, Q = `> **Quality reviewed:**`, D = `> **Deferred:**`.
    Stamps are attributed through the SHARED projection (`_scan_sections`), so
    a nested heading owns the stamps under it and a fenced example never
    stamps. The stamp lines themselves stay PHYSICAL: every pattern anchors on
    `> ` and the projection strips that marker from a blockquote's
    continuation lines (see the measured failure in `todo-reachability.py`'s
    section walk), so matching projected lines would drop `Quality reviewed`
    from an ordinary two-line stamp block.
    """
    out = {}
    if not os.path.exists(md_path):
        return out
    if _STAMP_MEMO is not None:
        return {n: set(kinds) for n, kinds in _memo(md_path)[0].items()}
    return _stamps_of(md_path)


def _memo(md_path):
    key = _file_key(md_path, os.stat(md_path))
    if key not in _STAMP_MEMO:
        _STAMP_MEMO[key] = _stamps_of(md_path), _lifecycle_of(md_path)
    return _STAMP_MEMO[key]


def _stamps_of(md_path):
    out = {}
    _text, scan, sections = _read_scan(md_path)
    mask, lines = scan.mask, scan.lines
    for num, _ln, start, end in sections:
        if num is None:
            continue
        kinds = out.setdefault(num, set())
        for j in range(start, end):
            if mask[j]:
                continue
            phys = lines[j]
            if phys[:1] != ">":
                continue
            if VERIFIED_RE.match(phys):
                kinds.add("V")
            elif QUALITY_RE.match(phys):
                kinds.add("Q")
            elif DEFERRED_RE.match(phys):
                if park_is_answered(phys, md_path):
                    # The question it waited on is answered: open work again, even in a
                    # section that also carries Verified and Quality-reviewed. Dropping
                    # the stamp instead left such a section DONE, so the reopened
                    # residual was never read again (the closed-park re-judge, 2026-11-13).
                    kinds.add("DA")
                    continue
                kinds.add("D")
                if DEFERRED_RECOVERABLE_RE.search(phys):
                    kinds.add("DR")  # recoverable deferral (awaiting-*)
    return out


def file_lifecycle(md_path, root=None, rel_path=None):
    """File-level lifecycle: did the per-file pipeline Stages 1-2 run?

    Scans only the preamble (everything before the first `## N.` section
    heading) for `> **Validated:**` and `> **Gap-audited:**` stamps. Returns
    {'validated': bool, 'gap_audited': bool}. The sequencer uses this to SKIP
    re-running validate-todo-file / gap-audit-todo on a file that already
    carries both stamps -- the root-cause guard against the fixpoint loop
    re-auditing a mature file every sweep. Orthogonal to section DONE-ness:
    a file can be validated+gap-audited while sections are still in progress.
    """
    if not os.path.exists(md_path):
        return {"validated": False, "gap_audited": False}
    return dict(_memo(md_path)[1]) if _STAMP_MEMO is not None else _lifecycle_of(md_path)


def _lifecycle_of(md_path):
    out = {"validated": False, "gap_audited": False}
    _text, scan, sections = _read_scan(md_path)
    # lifecycle stamps live in the preamble only -- before the first section
    # heading of any kind (numbered or over-long), per the shared projection.
    bound = sections[0][1] if sections else len(scan.lines)
    for j in range(bound):
        if scan.mask[j]:
            continue
        line = scan.lines[j]
        if VALIDATED_RE.match(line):
            out["validated"] = True
        elif GAP_AUDITED_RE.match(line):
            out["gap_audited"] = True
    return out


def classify_section(section, stamps):
    """DONE iff shipped AND (Verified AND Quality-reviewed) OR Deferred-parked.

    `stamps` maps section number -> set of stamp kinds (see section_stamps).
    A bare [ ] is never done. A shipped [x]/[/] is done only with BOTH the
    Verified and Quality-reviewed stamps; either alone (or none) is NEEDS_WORK.
    A Deferred stamp parks a [x]/[/] section as done-for-now (it legitimately
    carries neither Verified nor Quality-reviewed).
    """
    st = (section.get("status") or "").strip()
    n = section.get("n")
    if st not in ("x", "/"):
        return NEEDS_WORK
    kinds = stamps.get(n, frozenset())
    if "DR" in kinds:
        return BLOCKED  # still waits on something unresolved, answered stamps or not
    if "DA" in kinds:
        return NEEDS_WORK  # a park whose question is answered: the answer is the instruction
    if "D" in kinds:
        return DONE
    if "V" in kinds and "Q" in kinds:
        return DONE
    return NEEDS_WORK


def classify_file(entry, root):
    md_path = os.path.join(root, entry["file_path"])
    stamps = section_stamps(md_path)
    sections = entry.get("sections") or []
    if not sections:
        return NEEDS_WORK, []
    per = [(s.get("n"), classify_section(s, stamps)) for s in sections]
    classes = {c for _, c in per}
    if classes == {DONE}:
        cls = DONE
    elif NEEDS_WORK in classes:
        cls = NEEDS_WORK
    else:
        cls = BLOCKED  # only DONE + recoverable-deferred sections remain
    return cls, per


def _todo_num(file_path):
    m = TODO_NUM_RE.search(file_path)
    return int(m.group(1)) if m else 9999


def traversal_order(cache):
    """Implementation TODOs only, domains numeric, files numeric within a domain.

    Non-TODO doctrine files (INDEX.md, the runner-doctrine file) are excluded:
    the runner never validates/gap-audits/implements them.
    """
    impl = [e for e in cache if is_impl_todo(e["file_path"])]
    return sorted(impl, key=lambda e: (e.get("domain", ""), _todo_num(e["file_path"])))


PLAN_TOOL = os.path.join("scripts", "todo-plan.py")
RUN_STATE = os.path.join(".claude", "state", "sequencer-run.json")


class PlanRows(list):
    """`plan_ready`'s answer; `pinned` holds the rows on the plan's Pinned first line."""
    pinned = frozenset()


def plan_ready(root, cache=None):
    """List of (file, section) the implementation plan says can be built now,
    in plan order, or None when the plan cannot answer (the caller then treats
    every open section as runnable, which is the pre-plan behaviour).

    Computed IN-PROCESS by the planner's module (loaded from the repository
    root, so a root without one has no plan), with no subprocess timeout a
    hook's own deadline could undercut. The planner gets the oracle's cache
    file re-read under the strict freshness check (_fresh_nodes), which is a
    separate read from the nodes classification used; when that check fails
    it builds its own graph in a private temporary directory (about a second)
    instead."""
    tool = os.path.join(root, PLAN_TOOL)
    if not os.path.isfile(tool):
        return None
    try:
        import importlib.util
        spec = importlib.util.spec_from_file_location("_todo_plan_for_triage", tool)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        rows = mod.ready_rows(Path(root), _fresh_nodes(root) if cache is not None else None)
    except (Exception, SystemExit):  # fail-direction: None means "every open section is runnable", never "none is"
        return None
    if not isinstance(rows, list):
        return None
    out = PlanRows((f, n) for f, n in (r for r in rows if isinstance(r, (list, tuple)) and len(r) == 2)
                   if isinstance(f, str) and isinstance(n, int))
    out.pinned = frozenset(tuple(r) for r in rows[:getattr(rows, "pinned", 0)])
    return out


def _fresh_nodes(root):
    """The planner's nodes, read from the cache this oracle loaded, or None.

    Classification tolerates a stale cache (it loads with check_stale=False),
    but readiness must not: a TODO edit that adds an unfinished prerequisite
    would otherwise read as buildable. So the cache is read again under the
    strict corpus-freshness check, with the planner's own validation profile,
    and THOSE nodes are what the planner gets: the snapshot that was certified
    is the snapshot that is planned from, even if the file was replaced since
    the first load. None (stale, unreadable, nothing loaded) means the planner
    rebuilds its own graph, about a second slower, never that old nodes are
    used."""
    if not _LOADED_FROM:
        return None
    try:
        sys.path.insert(0, os.path.join(root, "scripts", "todo-graph"))
        import cache_schema  # noqa: E402
        nodes, _ = cache_schema.load_and_validate(Path(_LOADED_FROM), Path(root) / "todo",
                                                  check_stale=True, profile=cache_schema.PROFILE_QUERY)
        return nodes
    except Exception:  # fail-direction: None -> the planner rebuilds, slower but correct
        return None


OUTAGE_TOOL = os.path.join("scripts", "overnight", "codex-outage-check.py")
OUTAGE_MANIFEST = os.path.join(".claude", "overnight", "reviews", "manifest.jsonl")
OWED_STATE = os.path.join(".claude", "state", "review-owed.json")
# This oracle answers inside the Stop hook, which has five seconds in all. The probe is one process (the outage
# check itself, the same answer `review_owed.py probe` gives) and is given less than that; one that does not
# answer in time is an unknown, and an unknown changes nothing.
OUTAGE_PROBE_TIMEOUT = 2.0


_OWED_MEMO = {}


def owed_reviews(root, deadline=None):
    """One answer an invocation: the reviewer is probed once, however many callers ask. `deadline`
    (time.monotonic()) bounds the probe when a caller shares a budget."""
    key = os.path.abspath(str(root))
    if key not in _OWED_MEMO:
        _OWED_MEMO[key] = _owed_reviews(root, deadline)
    return _OWED_MEMO[key]


def _owed_reviews(root, deadline=None):
    """(blocked, recovered) for the sections whose review is owed (scripts/overnight/review_owed.py).

    `blocked` is the set of (file, n) that must not be picked: the reviewer is still down, so picking one
    would only fail its review again. `recovered` lists (file, n) oldest first once the reviewer answers:
    they are reviewed before anything else, because nothing can be pushed while one is open. With no record
    both are empty and nothing is probed. A record or a probe that cannot be read blocks nothing and recovers
    nothing: the run then meets the owed section in the ordinary order, as before this existed.
    """
    try:
        with open(os.path.join(root, OWED_STATE), encoding="utf-8") as fh:
            records = json.load(fh)
        owed = [(e["todo"], e["section"]) for e in records]
    except (OSError, ValueError, TypeError, KeyError):  # fail-direction: no record -> the ordinary order
        return frozenset(), []
    if not owed:
        return frozenset(), []
    import subprocess
    secs = OUTAGE_PROBE_TIMEOUT if deadline is None else min(OUTAGE_PROBE_TIMEOUT, deadline - time.monotonic())
    if secs <= 0:  # fail-direction: unknown -> the ordinary order
        return frozenset(), []
    try:
        done = subprocess.run([sys.executable, os.path.join(root, OUTAGE_TOOL), "--manifest",
                               os.path.join(root, OUTAGE_MANIFEST)],
                              capture_output=True, text=True, timeout=secs)
    except (OSError, subprocess.SubprocessError):  # fail-direction: unknown -> the ordinary order
        return frozenset(), []
    if done.returncode == 75:
        return frozenset(owed), []
    return (frozenset(), owed) if done.returncode == 0 else (frozenset(), [])


def _plan_view(entry, ready):
    """(status by section, this file's ready sections in plan order or None
    when the plan cannot answer), read once for a file."""
    status = {s.get("n"): (s.get("status") or "").strip() for s in entry.get("sections") or []}
    if ready is None:
        return status, None
    return status, [n for f, n in ready if f == entry["file_path"]]


def runnable_sections(entry, per, ready, blocked=frozenset(), view=None):
    """NEEDS_WORK sections of one file that the run may start now, in file order.

    `blocked` holds (file, n) of built sections whose review is owed while the reviewer is down: not runnable.

    A shipped section ([x] in its Implementation Order row) owes only its
    review, which no dependency can block, so it is always runnable. Any other
    section, an in-progress [/] included (it can still hold implementation
    work), is runnable only when the plan lists it as buildable. With no plan
    answer, every NEEDS_WORK section is runnable."""
    status, ordered = view or _plan_view(entry, ready)
    ready_here = None if ordered is None else set(ordered)
    out = []
    for n, cls in per:
        if cls != NEEDS_WORK:
            continue
        if status.get(n) == "x" and (entry["file_path"], n) in blocked:
            continue
        if ready_here is None or status.get(n) == "x" or n in ready_here:
            out.append(n)
    return out


def _cursor_file(root):
    """The live run's cursor file, or None when no run is active."""
    try:
        with open(os.path.join(root, RUN_STATE), encoding="utf-8") as fh:
            state = json.load(fh)
    except (OSError, ValueError):
        return None
    if not isinstance(state, dict) or not state.get("active"):
        return None
    f = state.get("file")
    return f if isinstance(f, str) else None


def next_file(cache, root, ready="unset"):
    """(entry, class) of the next file to work; see `pick_next`."""
    entry, cls, _waiting = pick_next(cache, root, ready)
    return entry, cls


def section_list(entry, per, ready, owed=None):
    """The `sections` array `--classify` and `--next` print: each section's
    class, plus `waiting` on a NEEDS_WORK section that cannot start yet.

    `owed` is `owed_reviews()`'s answer. A built section whose review waits for
    the reviewer to come back carries `review_owed`: no consumer may pick it,
    not even as the fallback when everything else waits. Once the reviewer
    answers, the oldest owed section of this file carries `review_first`: it is
    the section to work, ahead of every other runnable one.

    A section the plan lists as buildable now carries `plan_order`, its place
    among this file's plan rows: the plan's hand-written row order is the build
    order inside a file too. The array is in work order, so its first open
    section is the one to work, for every reader (the packet, and the run
    cursor run_phase_guard derives): the `review_first` debt, then the
    runnable sections (a shipped one owing only its review first, marked
    `shipped` so it leads even with no plan answer, then the rest by plan row), then the waiting ones, then the owed ones, then the
    sections with nothing to do, each group in file order."""
    blocked, recovered = owed or (frozenset(), [])
    view = _plan_view(entry, ready)
    status, ordered = view
    rank = {n: i for i, n in enumerate(ordered or [])}
    built = {n for n, st in status.items() if st == "x"}
    runnable = set(runnable_sections(entry, per, ready, blocked, view))
    first = next((n for f, n in recovered if f == entry["file_path"] and (n, NEEDS_WORK) in per), None)
    out = [{"n": n, "class": c, **({"waiting": True} if c == NEEDS_WORK and n not in runnable else {}),
             **({"review_owed": True} if c == NEEDS_WORK and n in built and (entry["file_path"], n) in blocked else {}),
             **({"review_first": True} if n == first else {}),
             **({"shipped": True} if c == NEEDS_WORK and n in built and n in runnable else {}),
             **({"plan_order": rank[n]} if c == NEEDS_WORK and n in runnable and n in rank and n not in built else {})}
            for n, c in per]
    return sorted(out, key=_work_order)


def _work_order(s):
    """Sort key putting `section_list`'s array in the order sections are worked (sorted() keeps file order
    within a group). A shipped section owing only its review comes first among the runnable ones whether or
    not the plan could be read; a runnable section with no plan row follows the plan-ordered ones."""
    if s["class"] != NEEDS_WORK:
        return (5, 0)
    if s.get("review_first"):
        return (0, 0)
    if s.get("review_owed"):
        return (4, 0)
    if s.get("waiting"):
        return (3, 0)
    if s.get("shipped"):
        return (1, 0)
    return (2, s["plan_order"]) if "plan_order" in s else (2, float("inf"))


LANE_MAP_SECS = 2                                      # inside the Stop hook's 5 s, beside the classification


def _has_lane_map(root, deadline):
    """Whether this checkout has a lane map, in its working tree or at HEAD: a working tree missing it (and the
    reader) is still the committed map's. Only a git that answers "absent" counts as no."""
    if os.path.exists(os.path.join(root, ".conclave", "lanes.toml")):
        return True
    if not os.path.exists(os.path.join(root, ".git")):
        return False                                   # no checkout, so no commits and no lanes
    left = (deadline - time.monotonic()) if deadline else LANE_MAP_SECS
    if left <= 0:
        return True
    try:
        done = subprocess.run(["git", "--no-replace-objects", "-C", root, "ls-tree", "--name-only", "HEAD", "--", ".conclave/lanes.toml"],
                              capture_output=True, timeout=left)
    except (subprocess.TimeoutExpired, OSError):
        return True
    return done.returncode != 0 or bool(done.stdout.strip())


def _lane_context(root, deadline=None):
    """(context, error text): the context is (module, committed map, lane states, leases, claims), None when
    no lane holds anything, and has no map (every open section is then held, and the packet says why) when
    ownership cannot be read: the reader does not load, or the map is unreadable while a lane has a record."""
    try:
        import importlib.util
        spec = importlib.util.spec_from_file_location("lanes_for_triage", os.path.join(root, "scripts", "lanes.py"))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        # No record and no active claim: no lane is live, damaged, or holding a handoff, so skip git reads.
        try:
            has_claims = (mod.bus_dir() / "claims.json").exists()
            if not mod.has_records() and not has_claims:
                return None, ""
        except OSError as exc:
            why = f"the lane records cannot be listed: {type(exc).__name__}"
            return (mod, None, why), why
        # The map the commit check judges by, read within a budget the Stop hook can afford. A lane has a
        # record, so ownership that cannot be read must never read as nothing held: every open section is held
        # until it can (lane_reservations), and the packet says why.
        try:
            lane_map = mod.committed_map(Path(root), deadline=deadline or time.monotonic() + LANE_MAP_SECS)
        except mod.LaneError as exc:
            why = f"the committed lane map cannot be read: {exc}"
            return (mod, None, why), why
        lane_states = mod.states(lane_map)
        leases = mod.dynamic_leases(lane_map, lane_states)
        claims = mod.active_section_claims()
        claim_leases, claims_bad = mod.active_claim_leases()
        if claims_bad:
            why = "bus/claims.json cannot be read"
            return (mod, None, why), why
        other_claims = {k: v for k, v in claims.items() if v != mod.MAIN}
        other_claim_leases = {k: v for k, v in claim_leases.items() if k != mod.MAIN}
        if not mod.any_reserving(lane_map, lane_states, leases=leases, claim_leases=other_claim_leases) and not other_claims:
            return None, ""                            # no lane holds anything: no file needs a second read
        return (mod, lane_map, lane_states, leases, other_claims, other_claim_leases), ""
    except Exception as exc:                           # fail-direction: a tree with no map has no lanes
        why = f"{type(exc).__name__}: {exc}"
        mapped = _has_lane_map(root, deadline)
        return ((None, None, why) if mapped else None), why     # mapped: ownership unknown, so nothing is free


def lane_reservations(entry, per, root, ctx):
    """(per with every section a live lane holds turned BLOCKED, [{file, section, lane}] for each). A section
    is held when its TODO file is a live lane's, or its text names a path in one (it cannot be finished outside
    that lane). `ctx` is _lane_context's value; None reserves nothing."""
    if ctx is None or not any(c == NEEDS_WORK for _n, c in per):
        return per, []
    if len(ctx) == 3:
        mod, lane_map, lane_states = ctx
        leases, claims, claim_leases = None, {}, None
    elif len(ctx) == 5:
        mod, lane_map, lane_states, leases, claims = ctx
        claim_leases = None
    else:
        mod, lane_map, lane_states, leases, claims, claim_leases = ctx
    file_path = entry["file_path"]
    if lane_map is None or ("", -1) in claims:         # ownership unknown while a lane record or claim exists
        held = [{"file": file_path, "section": n, "lane": "unknown"} for n, c in per if c == NEEDS_WORK]
        return [(n, BLOCKED if c == NEEDS_WORK else c) for n, c in per], held
    whole = mod.reserved_by(lane_map, lane_states, file_path, leases=leases, claim_leases=claim_leases, exclude=mod.MAIN)
    texts = {}
    if not whole:
        open_work = {n for n, c in per if c == NEEDS_WORK}
        try:
            _text, scan, sections = _read_scan(os.path.join(root, file_path))
            # The heading counts too: a path named only in the title is still the section's work.
            texts = {num: "\n".join(scan.lines[ln:end]) for num, ln, _start, end in sections
                     if num in open_work}
        except OSError:
            texts = {}
    out, held = [], []
    for n, c in per:
        claimed_by = claims.get((file_path, n)) if c == NEEDS_WORK else None
        lane = claimed_by or whole or (
            mod.names_reserved_path(lane_map, lane_states, texts.get(n, ""),
                                    os.path.dirname(file_path), leases=leases, claim_leases=claim_leases)
            if c == NEEDS_WORK else None
        )
        if c == NEEDS_WORK and lane:
            out.append((n, BLOCKED))
            held.append({"file": file_path, "section": n, "lane": lane})
        else:
            out.append((n, c))
    return out, held


def pick_next(cache, root, ready="unset", want_ready=False, reserved=None, blockers=None):
    """The next file to work, else (None, BLOCKED) when only recoverable-deferred
    files remain, else (None, None) at true DONE. Returns (entry, class, waiting).

    Order: the live cursor file while it owes a review; then the owner of the first
    pinned row that can be built (the plan's Pinned first line, in its order); then
    the live cursor file while it has a runnable section; then the owner of the first plan row that can be built; then the first file in traversal
    order that has a runnable section (a shipped section owing review can sit
    outside the plan's buildable rows when its own dependencies are open); then
    the first NEEDS_WORK file, with `waiting` true because nothing in it can
    start yet. That last case does not stop the run: a dependency named in
    prose ("ACPI", "VFS") can stay unsatisfied for good, and the section's own
    skills defer the items that are genuinely blocked. With no plan answer the
    first NEEDS_WORK file is the answer and `waiting` is false."""
    saw_blocked = False
    needs = {}
    order = []
    # One budget for both lookups. The lane map goes first: its read is a few milliseconds, and an unread map holds
    # every section, while an outage probe left without time changes nothing.
    deadline = time.monotonic() + LANE_MAP_SECS
    ctx, lane_err = _lane_context(root, deadline)
    blocked, recovered = owed_reviews(root, deadline)
    held_all = [] if reserved is None else reserved
    if lane_err:
        held_all.append({"lanes_error": lane_err})     # the packet says why no lane reservation was applied
    for entry in traversal_order(cache):
        cls, per = classify_file(entry, root)
        if blockers is not None:                       # while the file's scan is in hand
            blockers += _blocked_sections(entry, per, root)
        if cls == NEEDS_WORK:
            per, held = lane_reservations(entry, per, root, ctx)
            held_all.extend(held)
            if held and not any(c == NEEDS_WORK for _n, c in per):
                saw_blocked = True                     # every open section waits on a live lane: never DONE
                continue
            built = {s.get("n") for s in entry.get("sections") or [] if (s.get("status") or "").strip() == "x"}
            if all((entry["file_path"], n) in blocked and n in built for n, c in per if c == NEEDS_WORK):
                # Everything this file still owes is a review the reviewer cannot give yet.
                saw_blocked = True
                continue
            needs[entry["file_path"]] = (entry, per)
            order.append(entry["file_path"])
        elif cls == BLOCKED:
            saw_blocked = True
    # The reviewer is back: an owed section is reviewed before anything else, oldest first, whichever file the
    # run moved on to. Nothing can be pushed while one is open.
    for file_path, n in recovered:
        if file_path in needs and (n, NEEDS_WORK) in needs[file_path][1]:
            res = (needs[file_path][0], NEEDS_WORK, False)
            if not want_ready:
                return res
            ready = plan_ready(root, cache) if ready == "unset" else ready
            return (*res, ready, needs[file_path][1])
    if not order:
        res = (None, (BLOCKED if saw_blocked else None), False)
        return (*res, None, []) if want_ready else res
    # Only now is there a choice to make, so only now is the plan consulted:
    # a DONE or BLOCKED answer never pays for it.
    if ready == "unset":
        ready = plan_ready(root, cache)
    if ready is None:
        res = (needs[order[0]][0], NEEDS_WORK, False)
    else:
        cur = _cursor_file(root)
        here = [cur] if cur in needs else []
        # A built section awaiting its review is finished before anything else; then the pinned rows lead, across files.
        owing = [f for f in here if any(c == NEEDS_WORK and (f, n) not in blocked and s.get("n") == n
                                        and (s.get("status") or "").strip() == "x"
                                        for n, c in needs[f][1] for s in needs[f][0].get("sections") or [])]
        lead = [f for f, n in ready if (f, n) in getattr(ready, "pinned", ())
                and f in needs and n in runnable_sections(*needs[f], ready, blocked)]
        candidates = owing + lead + here + [f for f, _n in ready if f in needs] + order
        res = next(((needs[f][0], NEEDS_WORK, False) for f in candidates
                    if runnable_sections(*needs[f], ready, blocked)),
                   (needs[order[0]][0], NEEDS_WORK, True))
    return (*res, ready, needs[res[0]["file_path"]][1]) if want_ready else res


def _blocked_sections(entry, per, root):
    """Each recoverable-deferred section of one classified file: (file, section n, awaiting token)."""
    waiting = {n for n, c in per if c == BLOCKED}
    if not waiting:
        return []
    tokens = {}
    try:
        _text, scan, sections = _read_scan(os.path.join(root, entry["file_path"]))
    except OSError:
        sections = []
    for num, _ln, start, end in sections:
        if num not in waiting or num in tokens:
            continue
        tokens[num] = ""
        for j in range(start, end):
            if not scan.mask[j] and DEFERRED_RE.match(scan.lines[j]):
                mm = DEFERRED_RECOVERABLE_RE.search(scan.lines[j])
                tokens[num] = mm.group(0).lower() if mm else ""
                break
    return [{"file": entry["file_path"], "section": n, "awaiting": tokens.get(n, "")}
            for n, c in per if c == BLOCKED]


def collect_blockers(cache, root):
    """All recoverable-deferred sections: (file, section n, awaiting token)."""
    out = []
    for entry in traversal_order(cache):
        out += _blocked_sections(entry, classify_file(entry, root)[1], root)
    return out


def cmd_blockers(cache, root):
    print(json.dumps({"blockers": collect_blockers(cache, root)}))
    return 0


def cmd_next(cache, root):
    reserved, blockers = [], []
    entry, cls, waiting, ready, per = pick_next(cache, root, want_ready=True, reserved=reserved, blockers=blockers)
    lanes = {"lane_reserved": reserved} if reserved else {}
    if entry is None:
        if cls == BLOCKED:
            print(json.dumps({"status": BLOCKED, "file": None,
                              "blockers": blockers, **lanes}))
            return 0
        print(json.dumps({"status": "DONE", "file": None}))
        return 0
    lc = file_lifecycle(os.path.join(root, entry["file_path"]), root, entry["file_path"])
    print(json.dumps({
        "status": cls,
        "file": entry["file_path"],
        "domain": entry["domain"],
        "lifecycle": lc,
        "stages_1_2_done": lc["validated"] and lc["gap_audited"],
        # true: no open section anywhere can start (every one waits on an
        # unfinished dependency); the run still works this file.
        **({"waiting": True} if waiting else {}),
        # The chosen file's sections from the same plan snapshot, so a caller
        # needs no second `--classify` (and no second plan computation).
        "sections": section_list(entry, per, ready, owed_reviews(root)),
        **lanes,
    }))
    return 0


def classify_reserved(entry, root, ctx):
    """classify_file under the reservations --next applies (a section a live lane holds is never offered), plus
    what is held: (class, per, held). A file whose open sections are all held is BLOCKED."""
    cls, per = classify_file(entry, root)
    per, held = lane_reservations(entry, per, root, ctx)
    if held and cls == NEEDS_WORK and not any(c == NEEDS_WORK for _n, c in per):
        cls = BLOCKED
    return cls, per, held


def cmd_classify(cache, root, target):
    target = target.replace("\\", "/")
    match = [e for e in cache if e["file_path"].endswith(target) or target.endswith(e["file_path"])]
    if not match:
        print(json.dumps({"error": f"file not in cache: {target}"}))
        return 1
    entry = match[0]
    ctx, lane_err = _lane_context(root)
    cls, per, held = classify_reserved(entry, root, ctx)
    lc = file_lifecycle(os.path.join(root, entry["file_path"]), root, entry["file_path"])
    print(json.dumps({
        "file": entry["file_path"],
        "file_class": cls,
        "lifecycle": lc,
        "stages_1_2_done": lc["validated"] and lc["gap_audited"],
        # `waiting`: still needs work, but a section it depends on is not done.
        "sections": section_list(entry, per, plan_ready(root, cache), owed_reviews(root)),
        "lane_reserved": held,
        **({"lanes_error": lane_err} if lane_err else {}),
    }, indent=1))
    return 0


def cmd_summary(cache, root):
    # All THREE classes must be seeded: classify_file returns BLOCKED for a file
    # whose remaining sections are all DONE-or-recoverably-deferred, and the
    # two-key dict crashed with KeyError('BLOCKED') the moment one existed
    # (found 2026-07-27 -- the live tree has such files, so --summary was dead
    # for the operator while --next, a separate path, kept working).
    counts = {DONE: 0, NEEDS_WORK: 0, BLOCKED: 0}
    ctx, lane_err = _lane_context(root)
    for entry in traversal_order(cache):
        cls, _per, _held = classify_reserved(entry, root, ctx)
        counts[cls] = counts.get(cls, 0) + 1
        print(f"{cls:14s} {entry['file_path']}")
    print(f"\n-- {counts[DONE]} DONE | {counts[NEEDS_WORK]} NEEDS_WORK "
          f"| {counts[BLOCKED]} BLOCKED --")
    if lane_err:
        print(f"-- {lane_err} --")
    return 0


def cmd_selftest(cache, root):
    failures = []
    # 1. every entry classifies without raising and yields a known class.
    valid = {DONE, NEEDS_WORK, BLOCKED}
    for entry in cache:
        cls, per = classify_file(entry, root)
        if cls not in valid:
            failures.append(f"{entry['file_path']}: bad file class {cls!r}")
        for n, c in per:
            if c not in valid:
                failures.append(f"{entry['file_path']} sec {n}: bad class {c!r}")
    # 2. traversal covers exactly the implementation TODOs, no dupes, and
    #    excludes non-TODO doctrine files.
    order = traversal_order(cache)
    impl_count = sum(1 for e in cache if is_impl_todo(e["file_path"]))
    if len(order) != impl_count:
        failures.append("traversal dropped/added impl entries")
    if len({e["file_path"] for e in order}) != len(order):
        failures.append("traversal has duplicate entries")
    if any("TODO-Claude-Overnight-Runner" in e["file_path"] for e in order):
        failures.append("traversal included the runner-doctrine file")
    # 3. next_file is either None or a non-DONE file in the cache.
    entry, cls = next_file(cache, root)
    if entry is not None and cls == DONE:
        failures.append("next_file returned a DONE file")
    # 4. classify_section truth table. stamps maps n -> set of 'V'/'Q'/'D'.
    tt = [
        # shipped [x] needs BOTH stamps to be DONE
        ({"n": 1, "status": "x"}, {1: {"V", "Q"}}, DONE),
        ({"n": 1, "status": "x"}, {1: {"V"}}, NEEDS_WORK),       # verified-only is NOT done
        ({"n": 1, "status": "x"}, {1: {"Q"}}, NEEDS_WORK),       # quality-only is NOT done
        ({"n": 1, "status": "x"}, {}, NEEDS_WORK),               # unstamped shipped is NOT done
        # shipped-with-deferral [/] needs both stamps too
        ({"n": 2, "status": "/"}, {2: {"V", "Q"}}, DONE),
        ({"n": 2, "status": "/"}, {2: {"V"}}, NEEDS_WORK),
        ({"n": 2, "status": "/"}, {}, NEEDS_WORK),
        # naturally-deferred section: TERMINAL Deferred stamp parks it, no V/Q needed
        ({"n": 4, "status": "/"}, {4: {"D"}}, DONE),
        ({"n": 4, "status": "x"}, {4: {"D"}}, DONE),
        # recoverable deferral (awaiting-*): BLOCKED, never DONE (3-state oracle)
        ({"n": 5, "status": "/"}, {5: {"D", "DR"}}, BLOCKED),
        ({"n": 5, "status": "x"}, {5: {"D", "DR"}}, BLOCKED),
        # bare [ ]/blank is never done, even with stray stamps
        ({"n": 3, "status": ""}, {3: {"V", "Q"}}, NEEDS_WORK),
        ({"n": 3, "status": " "}, {}, NEEDS_WORK),
    ]
    for sec, st, want in tt:
        got = classify_section(sec, st)
        if got != want:
            failures.append(f"truth-table {sec} stamps={st}: want {want} got {got}")
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(f"sequencer_triage selftest: {len(failures)} failure(s)", file=sys.stderr)
        return 1
    print(f"sequencer_triage selftest OK ({len(cache)} files classified)")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="overnight-sequencer triage oracle")
    ap.add_argument("--cache", default="build/todo-cache.json")
    ap.add_argument("--repo-root", default=None)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--next", action="store_true")
    g.add_argument("--classify", metavar="PATH")
    g.add_argument("--summary", action="store_true")
    g.add_argument("--blockers", action="store_true")
    g.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    root = repo_root(args.repo_root)
    try:
        cache = load_cache(args.cache, root)
    except Exception as exc:
        # A cache this reader cannot trust must STOP the run, with a diagnosis.
        # The failure mode being guarded is not a crash -- it is the opposite: a
        # corrupt cache used to classify every file DONE, so `--next` answered
        # "the queue is finished" over work it could not see. Refusing loudly is
        # the whole point, so the message has to say what to do about it.
        name = type(exc).__name__
        sys.stderr.write(
            f"[sequencer_triage] REFUSING to classify: the todo-graph cache is "
            f"unusable ({name}: {str(exc)[:200]}).\n"
            f"  This is NOT 'the queue is done' -- it is 'the queue cannot be "
            f"read'. Treating it as DONE would silently complete unfinished work.\n"
            f"  Rebuild: bash scripts/todo-graph/build-and-validate.sh --keep-cache\n")
        return 2
    if args.next:
        return cmd_next(cache, root)
    if args.blockers:
        return cmd_blockers(cache, root)
    if args.classify:
        return cmd_classify(cache, root, args.classify)
    if args.summary:
        return cmd_summary(cache, root)
    if args.selftest:
        return cmd_selftest(cache, root)
    return 2


if __name__ == "__main__":
    _STAMP_MEMO = {}
    sys.modules.setdefault("sequencer_triage", sys.modules["__main__"])   # the planner imports this oracle by name
    sys.exit(main())
