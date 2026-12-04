#!/usr/bin/env python3
"""Replays of the smart-mechanics uses on this repository's own history (the smart-mechanics work).

    python3 scripts/overnight/replay/mechanics/replay.py <use> [--record]

Each replay runs the use's real code on recorded history and writes its result to
scripts/overnight/replay/mechanics/<use>.json. With --record, a PASS is written to .conclave/mechanics.json,
which lets the use act; a FAIL records nothing and the use stays report-only. Replays that ask the judge spend
real calls (the judge's ledger keeps the cost); the deterministic ones spend nothing.

Uses: one-pass, design-gate, spiral-detector, review-scope, duplicate-section, park-matcher, loop-detect.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts" / "overnight"))
import mechanics  # noqa: E402
import todo_fence  # noqa: E402  (the one rule for what a `## N.` heading is)
import review_gates as g  # noqa: E402
import review_pin as rp  # noqa: E402

MANIFEST = ROOT / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
T08 = "todo/00-infrastructure/TODO-08-automation-hardening.md"
# The design-gate chain moved with its section to TODO-11 on 2026-12-04 (the old TODO-08 number 74); the
# receipts were migrated to the new address.
T11 = "todo/00-infrastructure/TODO-11-lanes-and-integration.md"
PIN_KINDS = ("plan", "round", "performance", "completion", "reconciliation")


def rows():
    out = []
    with open(MANIFEST, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            try:
                e = json.loads(line)
            except ValueError:
                continue
            if isinstance(e, dict) and e.get("kind") in PIN_KINDS and e.get("section") is not None \
                    and e.get("route") == "codex-dispatch.sh":
                out.append(e)
    return sorted(out, key=lambda e: e.get("ts", 0))


def ended(r):
    log = rp.resolve_log(r.get("logFile"))
    for p in (log + ".done", log):
        try:
            return os.path.getmtime(p)
        except OSError:
            pass
    return r.get("ts", 0)


# The fixtures name their cases by the operator's wall-clock times (South Africa Standard Time), so labels are
# rendered in that zone whatever the caller's TZ is.
FIXTURE_ZONE = __import__("zoneinfo").ZoneInfo("Africa/Johannesburg")


def hhmm(ts):
    return datetime.datetime.fromtimestamp(ts, FIXTURE_ZONE).strftime("%Y-%m-%d %H:%M:%S")


# ---------------------------------------------------------------------------------------------- one-pass

def replay_one_pass():
    """Every recorded pass, in launch order: would the section lock or the duplicate rule have refused it?"""
    by = defaultdict(list)
    for r in rows():
        by[(r["todo"], r["section"])].append(r)
    running, duplicate = [], []
    for (todo, section), rs in by.items():
        for i, r in enumerate(rs):
            if any(o["ts"] <= r["ts"] < ended(o) for o in rs[:i]):
                running.append({"todo": todo, "section": section, "kind": r["kind"], "at": hhmm(r["ts"]),
                                "jobId": r.get("jobId")})
                continue
            if r["kind"] == "plan":
                continue
            for o in rs[:i]:
                if (o["kind"] == r["kind"] and g.candidate_of(o) == g.candidate_of(r) and rp.receipt_complete(o)):
                    duplicate.append({"todo": todo, "section": section, "kind": r["kind"], "at": hhmm(r["ts"]),
                                      "jobId": r.get("jobId"), "earlier": o.get("jobId")})
                    break
    s74 = [x for x in running if x["todo"] == T11 and x["section"] == 14]
    others = [x for x in running if not (x["todo"] == T11 and x["section"] == 14)]
    # Most older receipts have lost their logs, so when they ended is unknown. A launch within 60 seconds of the
    # section's previous launch is the parallel wave shape the skills documented until this section: counted, not
    # judged, because that procedure is what this section changes (waves now run one pass at a time).
    parallel_by_day = defaultdict(int)
    for (todo, section), rs in by.items():
        for prev, r in zip(rs, rs[1:]):
            if r["ts"] - prev["ts"] < 60 and not (todo == T11 and section == 14):
                parallel_by_day[hhmm(r["ts"])[:10]] += 1
    known = sum(1 for r in rows() if ended(r) != r.get("ts", 0))
    # Q68 (operator, 2026-11-29): one pass of a section at a time, so a pass another section launched while one of
    # its own ran is a correct refusal, not a false one. What must hold: every section 74 parallel pass is refused,
    # and nothing is refused that did not start while another pass of its section ran (the lock's only trigger).
    passed = (len(s74) == 10 and all("2026-11-28 12:29" <= x["at"] <= "2026-11-28 13:49" for x in s74))
    return passed, {"criterion": "where a pass's end is known, the lock refuses the 2nd and 3rd pass of each "
                                 "section 74 wave at 12:29, 12:48, 13:07, 13:26 and 13:47 on 2026-11-28 (10 passes); "
                                 "the other refusals are passes launched while another of their section ran, which "
                                 "the operator's rule refuses (todo/answers.md Q68 A); under the serial wave "
                                 "procedure the skills now document no pass is refused (test_review_gates: the "
                                 "dispatcher end to end)",
                    "receipts": len(rows()), "receipts_with_known_end": known,
                    "refused_running": running, "same_candidate_duplicates": duplicate,
                    "older_parallel_launches_by_day": dict(sorted(parallel_by_day.items())),
                    "note": "with every transcript found (review_pin.resolve_log), the lock also refuses %d passes "
                            "other sections launched while one of theirs ran: Claude sessions following the old "
                            "parallel wave, which the operator chose to end (todo/answers.md Q68 A)" % len(others),
                    "refused_by_section": {"%s#%s" % k: n for k, n in sorted(
                        __import__("collections").Counter((x["todo"], x["section"]) for x in running).items())}}


# ---------------------------------------------------------------------------------------------- design-gate

def replay_design_gate():
    """Section 74's design before 11:17 on 2026-11-28 is the hooked design; its plan pass ended at P2. The round at
    12:29 must be refused; a round of a Claude section (no hooked design) never is."""
    import tempfile
    rs = [r for r in rows() if r["todo"] == T11 and r["section"] == 14]
    plan = next(r for r in rs if r["kind"] == "plan" and hhmm(r["ts"]).startswith("2026-11-28 11:17"))
    first_round = next(r for r in rs if r["kind"] == "round" and r["ts"] > plan["ts"])
    design_sha = plan.get("design_sha256") or "d" * 64      # the receipt predates the field: the hook's record names it
    with tempfile.TemporaryDirectory() as d:
        ledger = Path(d) / "design-dispatches.jsonl"
        ledger.write_text(json.dumps({"at": hhmm(plan["ts"]), "repo": str(ROOT), "todo": T11, "section": 14,
                                      "design_sha256": design_sha}) + "\n")
        manifest = Path(d) / "m.jsonl"
        history = [r for r in rs if r["ts"] < first_round["ts"]]
        manifest.write_text("".join(json.dumps(dict(r, design_sha256=design_sha) if r is plan else r) + "\n"
                                    for r in history))
        pin = rp.load_pin()
        refused = g.design_gate("round", T11, 14, manifest, ROOT, pin, ledger=ledger)
        # Every Claude section's first round in the manifest: no hooked design, so no refusal.
        claude = 0
        for (todo, section) in {(r["todo"], r["section"]) for r in rows() if r["kind"] == "round"}:
            if (todo, section) == (T11, 14):
                continue
            claude += 1
            assert g.design_gate("round", todo, section, MANIFEST, ROOT, pin, ledger=Path(d) / "none") is None
    passed = bool(refused) and "P2" in refused
    return passed, {"criterion": "the section 74 round at 12:29 on 2026-11-28 is refused (its design's plan ended at "
                                 "P2) and no other section's round is",
                    "refused": refused, "plan": plan.get("jobId"), "round": first_round.get("jobId"),
                    "other_sections_checked": claude,
                    "note": "the 11:17 plan receipt predates design_sha256 and the two Antigravity transcripts kept "
                            "from 2026-11-28 hold no plan write, so the hook record uses a stand-in digest bound to "
                            "that plan receipt; the predicate under test is the same"}


# ---------------------------------------------------------------------------------------------- spiral-detector

def _triggers(todo, section, pin):
    """What the stateless spiral detector decides at the round dispatch after each reviewed wave of a chain. The
    manifest is cut where the next wave begins (the first receipt of any later reviewed head), so a late retry or
    plan on an earlier head never pulls a later wave into the cut, and the replay checks that the head the detector
    judges is the wave under test before crediting a decision. Returns ({jobId of the refusing receipt: trigger
    id}, waves decided, waves the detector could not decide)."""
    import tempfile
    rows = g.section_receipts(MANIFEST, todo, section)
    heads = g.reviewed_heads(rows)
    fired, decided, undecided, unattributable = {}, 0, 0, []
    with tempfile.TemporaryDirectory() as d:
        cut = Path(d) / "m.jsonl"
        for k, head in enumerate(heads[1:], start=1):
            # The next wave begins at the first complete wave-kind receipt of a later head (what reviewed_heads
            # counts); a plan or a failed attempt on that head does not end this one.
            later = set(heads[k + 1:])
            end = next((i for i, r in enumerate(rows) if r.get("head") in later and r.get("kind") in g.WAVE_KINDS
                        and r["_complete"]), len(rows))
            kept = rows[:end]
            if not g.reviewed_heads(kept) or g.reviewed_heads(kept)[-1] != head:
                undecided += 1                  # the cut does not end on this wave: never credited as judged
                continue
            cut.write_text("".join(json.dumps({k2: v for k2, v in r.items() if k2 != "_complete"}) + "\n"
                                   for r in kept))
            why, detail = g.spiral("round", todo, section, cut, ROOT, pin)
            if why:
                fired[detail["trigger"].split("#")[0]] = detail["trigger"]
                decided += 1
            elif detail and detail.get("indeterminate", "").startswith("unattributable"):
                unattributable.append(head)    # an old receipt with no dirty-path record: a data limit, reported
            elif detail and detail.get("indeterminate"):
                undecided += 1                  # admitted without a decision: the replay cannot pass on it
            else:
                decided += 1
    _UNATTRIBUTABLE["%s#%s" % (todo, section)] = unattributable
    return fired, decided, undecided


_UNATTRIBUTABLE = {}


# Negatives: short chains that converged, whose receipts read commits (so every wave can be attributed).
SPIRAL_NEGATIVE = [("todo/02-kernel-core/TODO-04-system-logging.md", 18),
                   ("todo/08-graphics-ui/TODO-17-win11-parity-inventory.md", 1),
                   ("todo/08-graphics-ui/TODO-17-win11-parity-inventory.md", 21),
                   ("todo/00-infrastructure/TODO-06-todo-metadata-layer.md", 29),
                   ("todo/00-infrastructure/TODO-06-todo-metadata-layer.md", 41)]
# Found cases, each read and confirmed by hand (2026-11-29): automation hardening section 44, receipt
# direct:20261114-204705-2985700 ("Recover capped sections behind a truncated manifest tail" after "Align cap counting
# across the gate and dispatcher": a malformed manifest line breaking the cap count, in the lines that fix added);
# the Windows 11 inventory checklist section 6, receipt direct:20261114-132457-1909210 ("Reject placement chains
# through excluded ancestors" in the chain walker the fix for "Reject cycles in the effective placement hierarchy"
# had just added). Both were negatives until the detector found them.
SPIRAL_FOUND = [(T08, 44), ("todo/08-graphics-ui/TODO-17-win11-parity-inventory.md", 6)]
FOUND_RECEIPTS = {"%s#44" % T08: "direct:20261114-204705-2985700",
                  "todo/08-graphics-ui/TODO-17-win11-parity-inventory.md#6": "direct:20261114-132457-1909210"}


def replay_spiral_full():
    pin = rp.load_pin()
    s74, n74, f74 = _triggers(T11, 14, pin)
    negatives, failed = {}, f74
    for todo, section in SPIRAL_NEGATIVE:
        t, n, f = _triggers(todo, section, pin)
        negatives["%s#%d" % (todo, section)] = {"judged": n, "triggers": t}
        failed += f
    found = {}
    for todo, section in SPIRAL_FOUND:
        t, n, f = _triggers(todo, section, pin)
        found["%s#%d" % (todo, section)] = {"judged": n, "triggers": t}
        failed += f
    at = {r.get("jobId"): hhmm(r["ts"]) for r in rows() if r["todo"] == T11 and r["section"] == 14}
    fired = sorted(at.get(t, "?") for t in s74)
    day = [t[11:16] for t in fired if t.startswith("2026-11-28")]
    agy = {"13:07", "13:26", "13:47"} & set(day)
    claude = {"15:50", "16:22", "16:58"} & set(day)
    quiet = not any(v["triggers"] for v in negatives.values()) and all(v["judged"] for v in negatives.values())
    caught = all(job in found.get(key, {}).get("triggers", {}) for key, job in FOUND_RECEIPTS.items())
    passed = len(agy) >= 2 and len(claude) >= 2 and quiet and caught and failed == 0
    return passed, {"criterion": "fires on at least two of section 74's agy recovery waves (13:07, 13:26, 13:47) and "
                                 "two of Claude's tmux-kill rounds (15:50, 16:22, 16:58) on 2026-11-28, and on "
                                 "nothing in five short converging chains whose receipts read commits (system logging "
                                 "section 18, the Windows 11 inventory checklist sections 1 and 21, todo metadata "
                                 "layer sections 29 and 41), and on the two confirmed repeats (automation hardening "
                                 "section 44, inventory checklist section 6); every attributable wave decided",
                    "fired_at": fired, "judged_74": n74, "pending_receipts": failed,
                    "section_74_triggers": s74, "negatives": negatives, "found": found,
                    "unattributable_waves": _UNATTRIBUTABLE,
                    "unattributable_note": "receipts that reviewed uncommitted changes before dirty_paths was "
                                           "recorded cannot be blamed; they are listed, not counted as judged"}


# ---------------------------------------------------------------------------------------------- review-scope

SCOPE_CLASS_SCHEMA = {"type": "object", "additionalProperties": False, "required": ["status", "why"],
                      "properties": {"status": {"type": "string", "enum": ["excluded", "included", "undecided"]},
                                     "why": {"type": "string"}}}
SCOPE_CLASS_QUESTION = ("Below is the scope a reviewer will be given for a heuristic gate. Does it EXCLUDE, from what "
                        "counts as a finding, constructs the writer deliberately crafts to fool or evade the gate's "
                        "text reader (contrived evasion by the writer)? Answer excluded only when the scope says so "
                        "(in its threat model or a rejected class), included when it puts them in scope, and "
                        "undecided when it mentions them without settling it or does not mention them.")


def scope_excludes_evasion(text, ask=None):
    """How the generated scope classes contrived writer evasion: "excluded", "included", "undecided", or None when
    the classification failed. A structured judgment of the scope text, so neither wording that mentions the class
    without excluding it nor an exclusion worded without the class's words is misread (section 78 rounds 2 and 3
    found both with keyword matching)."""
    if not text:
        return None
    answer = (ask or mechanics.ask)("review-scope", SCOPE_CLASS_QUESTION, [mechanics.excerpt("scope", text[:6000])],
                                    SCOPE_CLASS_SCHEMA, root=ROOT, timeout=240,
                                    accept=lambda a: a["status"] in ("excluded", "included", "undecided"))
    return answer["status"] if answer else None


def replay_review_scope():
    """Section 34's chain: the generated scope names the contrived-evasion class the operator named by hand."""
    import tempfile
    todo = T08
    rs = [r for r in rows() if r["todo"] == todo and r["section"] == 34 and rp.receipt_complete(r)]
    rounds = [r for r in rs if r.get("kind") in ("round", "adversarial")]
    if len(rounds) < 5:      # the fixture is the scope after five rounds; without them there is nothing to replay
        return False, {"criterion": "the section 34 chain holds five complete rounds", "rounds": len(rounds)}
    cut = rounds[4]["ts"]
    answers = []

    def capture(use, question, evidence, schema, root=None, **kw):
        answer = mechanics.ask(use, question, evidence, schema, root=ROOT, **kw)
        answers.append(answer)
        return answer
    with tempfile.TemporaryDirectory() as d:
        manifest = Path(d) / "m.jsonl"
        manifest.write_text("".join(json.dumps(r) + "\n" for r in rs if r["ts"] <= cut))
        orig, orig_dir = mechanics.may_act, g.STATE_DIR
        mechanics.may_act = lambda use, root=None: True
        g.STATE_DIR = d                       # the replay's decision log stays out of the live one
        try:
            text = g.scope("round", todo, 34, manifest, ROOT, [".claude/hooks/section_commit_gate.py"], ask=capture)
        finally:
            mechanics.may_act, g.STATE_DIR = orig, orig_dir
    answer = answers[-1] if answers else None
    status = scope_excludes_evasion(text)
    return status == "excluded", {"criterion": "the scope generated after five of section 34's rounds excludes the "
                                               "contrived-evasion class, as a structured judgment of the scope text "
                                               "classes it (excluded, included or undecided; the memory "
                                               "scope-review-of-heuristic-gates)",
                                  "classified": status, "scope": text, "answer": answer}


# ---------------------------------------------------------------------------------------------- duplicate-section

DUP_PAIRS = [
    # (new section file, number, the (file, section) pairs a correct match may name): known duplicates in the
    # roadmap's history. A section, not only a file: the right file's stack-protection or NX section is a wrong answer.
    ("todo/02-kernel-core/TODO-10-kernel-security-hardening.md", 14,              # KASLR
     {("todo/03-memory-concurrency/TODO-02-memory-security.md", 2)}),
    ("todo/02-kernel-core/TODO-10-kernel-security-hardening.md", 2,               # SMEP and SMAP activation
     {("todo/03-memory-concurrency/TODO-02-memory-security.md", 3), ("todo/03-memory-concurrency/TODO-02-memory-security.md", 4), ("todo/04-drivers-hardware/TODO-04-security-hardware.md", 1)}),
    (T08, 74, {(T08, n) for n in (49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 71)}),  # the lane sections it superseded
]
DUP_NEGATIVE = [(T08, 73), (T08, 72)]


def _section_text(path, n):
    lines = (ROOT / path).read_text(encoding="utf-8").splitlines()
    start = next(i for i, l in enumerate(lines) if todo_fence.classify_heading(l).n == n)
    end = next((i for i in range(start + 1, len(lines)) if todo_fence.is_h2(lines[i])), len(lines))
    return "\n".join(lines[start:end])[:5000]


def _snapshot(commit, into):
    """The roadmap at `commit` in `into` (todo/ plus a todo-graph cache of its headings), for a replay that must
    ask about a section as the roadmap stood before it was filed."""
    import io
    import re
    import tarfile
    data = subprocess.run(["git", "archive", commit, "todo"], cwd=str(ROOT), capture_output=True, timeout=120).stdout
    tarfile.open(fileobj=io.BytesIO(data)).extractall(into, filter="data")
    nodes = []
    for path in sorted(Path(into, "todo").rglob("TODO-*.md")):
        heads = [{"n": n, "title": title or ""}
                 for n, title, _lines in todo_fence.section_blocks(path.read_text(encoding="utf-8"))]
        nodes.append({"file_path": path.relative_to(into).as_posix(), "section_headings": heads})
    Path(into, "build").mkdir()
    Path(into, "build", "todo-cache.json").write_text(json.dumps(nodes))
    return Path(into)


def _ask_here(use, question, evidence, schema, root=None, **kw):
    return mechanics.ask(use, question, evidence, schema, root=ROOT, **kw)  # the judge path is this checkout's


class Counting:
    """An ask() that remembers failed calls: a replay must never count a failed judge call as a correct negative
    (live callers keep the silent fallback)."""

    def __init__(self):
        self.failed = 0

    def __call__(self, use, question, evidence, schema, root=None, **kw):
        answer = _ask_here(use, question, evidence, schema, **kw)
        self.failed += answer is None
        return answer


FILED_74 = "25ad6cfed"     # the commit that filed section 74 and marked sections 50 to 59 superseded


def replay_duplicate_section():
    import tempfile
    import todo_judge as tj
    results = []
    ok = 0
    for new_path, n, allowed in DUP_PAIRS:
        root = ROOT
        if (new_path, n) != (T08, 74):
            text = _section_text(new_path, n)     # the archived case reads its own commit below, not this checkout
        else:
            snapshot = tempfile.TemporaryDirectory()
            root = _snapshot(FILED_74 + "^", snapshot.name)
            text = subprocess.run(["git", "show", "%s:%s" % (FILED_74, T08)], cwd=str(ROOT), capture_output=True,
                                  text=True, timeout=60).stdout
            start = text.index("## 74. ")
            end = text.find("\n## ", start + 5)
            text = text[start:end if end > 0 else None][:5000]
        hit = tj.find_duplicate(new_path, text, root, ask=_ask_here, exclude=(new_path, n))
        if root is not ROOT:
            snapshot.cleanup()
        good = hit is not None and (hit[0], hit[1]) in allowed
        ok += good
        results.append({"new": [new_path, n], "found": hit and list(hit), "expected": sorted(map(list, allowed)),
                        "match": good})
    false = 0
    for path, n in DUP_NEGATIVE:
        counting = Counting()
        hit = tj.find_duplicate(path, _section_text(path, n), ROOT, ask=counting, exclude=(path, n))
        false += hit is not None or counting.failed > 0        # a failed call is no negative
        results.append({"new": [path, n], "found": hit and list(hit), "expected": None,
                        "match": hit is None and not counting.failed, "judge_failed": counting.failed})
    passed = ok == len(DUP_PAIRS) and false == 0
    return passed, {"criterion": "each known duplicate (the kernel-security-hardening KASLR and SMEP sections over "
                                 "memory security or security hardware, section 74 over the lane sections it "
                                 "superseded) is found, and no warning on sections 72 and 73", "results": results,
                    "found_on_the_way": "the SMEP pair in security hardware section 1 was not recorded as a "
                                        "duplicate before this replay found it; it is now marked superseded"}


# ---------------------------------------------------------------------------------------------- park-matcher

def replay_park_matcher():
    """The 36 parks of 2026-11-11 (before 8b2435826, on 37 answered questions), their question numbers removed: does the judge name the
    question each cited? With those questions' blocks removed from answers.md, does it name none?"""
    import re
    import todo_judge as tj
    commit = "8b2435826^"
    listing = subprocess.run(["git", "grep", "-n", "awaiting-answer", commit, "--", "todo/*.md"], cwd=str(ROOT),
                             capture_output=True, text=True, timeout=120).stdout.splitlines()
    parks = [line.split(":", 3)[3] for line in listing if "**Deferred:**" in line]
    answers = subprocess.run(["git", "show", "8b2435826:todo/answers.md"], cwd=str(ROOT), capture_output=True,
                             text=True, timeout=60).stdout
    right, wrong, neg_false, rows_out, failed_calls = 0, 0, 0, [], 0
    for stamp in parks:
        cited = {int(x) for x in re.findall(r"\bQ(\d+)\b", stamp)}
        counting = Counting()
        hit = tj.match_park(stamp, answers, ROOT, ask=counting)
        got = hit[0] if hit else None
        right += got in cited
        wrong += got is not None and got not in cited
        blocks = tj.answer_blocks(answers)
        stripped = "\n\n".join(t for q, t in blocks if q not in cited)
        neg = tj.match_park(stamp, stripped, ROOT, ask=counting)
        neg_false += neg is not None
        failed_calls += counting.failed
        rows_out.append({"cited": sorted(cited), "matched": got, "without_cited": neg and neg[0]})
    n = len(parks)
    passed = n == 36 and right * 10 >= 9 * n and wrong == 0 and neg_false * 10 <= n and failed_calls == 0
    return passed, {"criterion": "of the 36 parks of 2026-11-11 (on 37 answered questions) with their question numbers removed, at least 90% are "
                                 "matched to a question they cited and none to another; with the cited questions "
                                 "removed, at most 10% are matched to anything",
                    "parks": n, "right": right, "wrong": wrong, "false_without_cited": neg_false,
                    "failed_judge_calls": failed_calls, "rows": rows_out}


# ---------------------------------------------------------------------------------------------- loop-detect

PROJECTS = Path.home() / ".claude" / "projects" / "-home-derickpayne-impossible-OS"


def _window(transcript, stop):
    """The transcript as the live loop check would have seen it just before `stop` (a line count, or a predicate
    naming the marker line): the stop's byte offset is found in one streamed pass of binary pieces of at most 1 MiB
    (no record is held whole), and then exactly the live detector's tail of the bytes before it is taken, by
    loop_detect.tail_lines' own rule (the last TAIL_BYTES, a first line cut part way dropped, at most 4,000 lines).
    That tail is written to a temporary file the replay's check reads. Returns (that file, the stop line's index)."""
    import tempfile
    import loop_detect as ld
    piece_max = 1 << 20
    offset, line_no, at, mid_line = 0, 0, None, False
    with open(transcript, "rb") as fh:
        while True:
            piece = fh.readline(piece_max)
            if not piece:
                break
            if not mid_line:              # a line's first piece: the stop is judged here
                hit = stop(piece.decode("utf-8", "replace")) if callable(stop) else line_no >= stop
                if hit:
                    at = line_no
                    break
            offset += len(piece)
            mid_line = not piece.endswith(b"\n")
            if not mid_line:
                line_no += 1
        if mid_line:
            line_no += 1              # a final record with no newline is still a record
        if at is None and not callable(stop) and line_no == stop:
            at = stop                 # the window ends at the transcript's last line: every line asked for was read
        if at is None:
            raise SystemExit("the marker was not found in %s" % transcript.name)
        start = max(0, offset - ld.TAIL_BYTES)
        fh.seek(start)
        data = fh.read(offset - start)
    lines = data.decode("utf-8", "replace").splitlines()
    if start > 0 and lines:
        lines = lines[1:]             # the first line is cut part way (loop_detect.tail_lines' rule)
    f = tempfile.NamedTemporaryFile("w", suffix=".jsonl", delete=False, encoding="utf-8")
    f.write("\n".join(lines[-4000:]) + "\n")
    f.close()
    return Path(f.name), at


def replay_loop_detect():
    import loop_detect as ld
    loop_t = PROJECTS / "6297caed-d196-4da9-a80d-0ea98db8e4af.jsonl"
    marker = lambda l: "are we in a loop" in l and '"type":"user"' in l.replace(" ", "")  # noqa: E731
    wait_t, wait_at = _find_ci_wait()
    out = {}
    for name, (path, stop) in {"loop-2026-11-18": (loop_t, marker), "ci-wait": (wait_t, wait_at)}.items():
        w, at = _window(path, stop)
        try:
            lines = ld.tail_lines(w)
            calls = ld.tool_calls(lines, ROOT)
            newest = max((t for t, _s, _ok in calls if t), default=0)
            answer = mechanics.ask("loop-detect", ld.QUESTION,
                                   ld.evidence_for(calls, ld.stop_bounces(lines), newest), ld.SCHEMA, root=ROOT,
                                   accept=lambda a: a["verdict"] != "repeating" or bool(a["loop"].strip()))
        finally:
            w.unlink()
        out[name] = {"transcript": path.name, "line": at, "answer": answer}
    passed = ((out["loop-2026-11-18"]["answer"] or {}).get("verdict") == "repeating"
              and (out["ci-wait"]["answer"] or {}).get("verdict") in ("waiting", "working"))
    return passed, {"criterion": "the session the operator asked about on 2026-11-18 reads repeating; an ordinary CI "
                                 "wait reads waiting or working", "cases": out}


def _find_ci_wait(skip="6297caed-d196-4da9-a80d-0ea98db8e4af.jsonl"):
    """A stretch of this project's transcripts where `ci-wait.py` was polled three times in a row: an ordinary
    wait on CI after a push, which the loop check must not call a loop. The loop session itself is skipped."""
    for t in sorted(PROJECTS.glob("*.jsonl")):
        if t.name == skip:
            continue
        run = 0
        with open(t, encoding="utf-8", errors="replace") as fh:
            for i, line in enumerate(fh):
                if '"tool_use"' not in line:
                    continue
                try:
                    items = (json.loads(line).get("message") or {}).get("content") or []
                except ValueError:
                    continue
                for item in items:
                    if isinstance(item, dict) and item.get("type") == "tool_use":
                        run = run + 1 if "ci-wait.py" in str((item.get("input") or {}).get("command", "")) else 0
                        if run >= 3:
                            return t, i + 1
    raise SystemExit("no CI wait of three polls in this project's transcripts")


REPLAYS = {"one-pass": replay_one_pass, "design-gate": replay_design_gate, "spiral-detector": replay_spiral_full,
           "review-scope": replay_review_scope, "duplicate-section": replay_duplicate_section,
           "park-matcher": replay_park_matcher, "loop-detect": replay_loop_detect}


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("use", choices=sorted(REPLAYS))
    p.add_argument("--record", action="store_true")
    args = p.parse_args(argv)
    if args.record:
        # A recorded run holds its use's lock from reading the history to publishing the result, so two records of
        # one use are serial and the later one always judged the newer inputs.
        import fcntl
        lock_path = ROOT / ".conclave" / ("replay-%s.lock" % args.use)
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        lock = open(lock_path, "a")
        fcntl.flock(lock, fcntl.LOCK_EX)
    passed, detail = REPLAYS[args.use]()
    result = {"use": args.use, "replay": "passed" if passed else "failed",
              "at": datetime.date.today().isoformat(), **detail}
    # A diagnostic run writes <use>.last.json and never touches the evidence an activation points at. A --record
    # run writes <use>.json: on a pass it records the use; on a failure it removes the use's activation, so the
    # record never says passed beside evidence that says failed.
    path = HERE / (("%s.json" if args.record else "%s.last.json") % args.use)
    text = json.dumps(result, indent=1, sort_keys=True, default=str) + "\n"
    if args.record:
        # The evidence and the activation are settled under the record's one lock, so of two --record runs of a
        # use the later one decides both: the record never points at evidence a concurrent failure replaced.
        mechanics.settle_replay(args.use, passed, path, text, result["at"], root=ROOT)
    else:
        path.write_text(text, encoding="utf-8")
    print("%s: %s (%s)" % (args.use, result["replay"], path.relative_to(ROOT)))
    if args.record:
        print(("recorded in .conclave/mechanics.json: %s acts" if passed else
               "removed from .conclave/mechanics.json: %s is report-only") % args.use)
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
