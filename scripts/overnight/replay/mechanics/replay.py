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
import time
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
T11 = "todo/00-infrastructure/TODO-11-lanes-and-integration.md"
# The manifest's receipts follow the 2026-12-04 split of the automation-hardening roadmap (backup:
# manifest.pre-split-2026-12-04.jsonl): old lane section 74 is now TODO-11's 14 and old 92 is its 19. Replays that
# read a historical commit keep the old address.
S74 = (T11, 14)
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
    s74 = [x for x in running if (x["todo"], x["section"]) == S74]
    others = [x for x in running if (x["todo"], x["section"]) != S74]
    # Most older receipts have lost their logs, so when they ended is unknown. A launch within 60 seconds of the
    # section's previous launch is the parallel wave shape the skills documented until this section: counted, not
    # judged, because that procedure is what this section changes (waves now run one pass at a time).
    parallel_by_day = defaultdict(int)
    for (todo, section), rs in by.items():
        for prev, r in zip(rs, rs[1:]):
            if r["ts"] - prev["ts"] < 60 and (todo, section) != S74:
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
    rs = [r for r in rows() if (r["todo"], r["section"]) == S74]
    plan = next(r for r in rs if r["kind"] == "plan" and hhmm(r["ts"]).startswith("2026-11-28 11:17"))
    first_round = next(r for r in rs if r["kind"] == "round" and r["ts"] > plan["ts"])
    design_sha = plan.get("design_sha256") or "d" * 64      # the receipt predates the field: the hook's record names it
    with tempfile.TemporaryDirectory() as d:
        ledger = Path(d) / "design-dispatches.jsonl"
        ledger.write_text(json.dumps({"at": hhmm(plan["ts"]), "repo": str(ROOT), "todo": S74[0], "section": S74[1],
                                      "design_sha256": design_sha}) + "\n")
        manifest = Path(d) / "m.jsonl"
        history = [r for r in rs if r["ts"] < first_round["ts"]]
        manifest.write_text("".join(json.dumps(dict(r, design_sha256=design_sha) if r is plan else r) + "\n"
                                    for r in history))
        pin = rp.load_pin()
        refused = g.design_gate("round", *S74, manifest, ROOT, pin, ledger=ledger)
        # Every Claude section's first round in the manifest: no hooked design, so no refusal.
        claude = 0
        for (todo, section) in {(r["todo"], r["section"]) for r in rows() if r["kind"] == "round"}:
            if (todo, section) == S74:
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

def _local(stamp):
    """Epoch seconds of a wall-clock time in the fixture zone ("2026-12-02 11:46")."""
    return datetime.datetime.strptime(stamp, "%Y-%m-%d %H:%M").replace(tzinfo=FIXTURE_ZONE).timestamp()


def _triggers(todo, section, pin, manifest=MANIFEST, window=None, upto=None):
    """What the stop gate (review_gates.stop_gate: the plateau and the two-fix spiral) decides at the round
    dispatch after each reviewed wave of a chain. The manifest is cut where the next wave begins (the first receipt
    of any later reviewed head), so a late retry or plan on an earlier head never pulls a later wave into the cut,
    and the replay checks that the head the gate judges is the wave under test before crediting a decision.
    `window` (first, last epoch) decides only the waves that started and ended in it; `upto` stops after that
    many rounds. The smart exit's sort is replayed on its own (replay_exit), so it is not asked here. Returns
    ({jobId of the refusing receipt: {trigger, at, round, why}}, waves decided, [undecided waves])."""
    import tempfile
    rows = g.section_receipts(manifest, todo, section)
    heads = g.reviewed_heads(rows)
    fired, decided, undecided, unattributable = {}, 0, [], []
    real_classify = g.classify
    g.classify = lambda *a, **k: None
    try:
        with tempfile.TemporaryDirectory() as d:
            cut = Path(d) / "m.jsonl"
            for k, head in enumerate(heads[1:], start=1):
                # The next wave begins at the first complete wave-kind receipt of a later head (what
                # reviewed_heads counts); a plan or a failed attempt on that head does not end this one.
                later = set(heads[k + 1:])
                end = next((i for i, r in enumerate(rows) if r.get("head") in later
                            and r.get("kind") in g.WAVE_KINDS and r["_complete"]), len(rows))
                kept = rows[:end]
                wave = [r for r in kept if r.get("head") == head and r.get("kind") in g.WAVE_KINDS
                        and r["_complete"]]
                seen = len({r.get("jobId") for r in kept if r.get("kind") == "round" and r["_complete"]})
                if upto is not None and seen > upto:
                    break
                if window is not None and not (wave and window[0] <= min(r["ts"] for r in wave)
                                               and max(ended(r) for r in wave) <= window[1]):
                    continue
                if not g.reviewed_heads(kept) or g.reviewed_heads(kept)[-1] != head:
                    undecided.append({"head": head, "why": "the cut does not end on this wave"})
                    continue
                cut.write_text("".join(json.dumps({k2: v for k2, v in r.items() if k2 != "_complete"}) + "\n"
                                       for r in kept))
                # The live cap rules first: at the cap the round is refused by the cap (a cap exit, recorded apart
                # and never credited to the detector), and from the endgame the detector's refusal is advisory.
                spent = rp.spent_passes(cut, todo, section)
                cap = rp.section_cap(pin, cut, todo, section)
                if spent >= cap - g.ENDGAME_MARGIN:
                    if spent >= cap:
                        _CAPPED.setdefault("%s#%s" % (todo, section), {})[head] = {
                            "at": hhmm(max(ended(r) for r in wave)), "spent": spent, "cap": cap}
                    decided += 1
                    continue
                # The production decision budget: a decision the live dispatcher would not reach in time is
                # undecided here too, and a stop is credited at the wave's end plus the time it took to decide.
                # The clock starts before the gates live dispatch runs ahead of the detector (the one-pass scan of
                # the manifest, then the design gate), so the detector gets only the budget they leave.
                began = time.monotonic()
                try:
                    g.one_pass("round", todo, section, cut, head, "")
                    g.design_gate("round", todo, section, cut, ROOT, pin)
                except Exception:  # noqa: BLE001  fail-direction: a live gate failing admits, and costs its time
                    pass
                why, detail = g.spiral("round", todo, section, cut, ROOT, pin,
                                       deadline=began + g.GATE_BUDGET_SECS)
                took = time.monotonic() - began
                if why:
                    last = max(wave, key=ended)
                    if window is not None and ended(last) + took > window[1]:
                        decided += 1          # decided after the steer: a miss, the live stop came too late
                        continue
                    fired[detail["trigger"].split("#")[0]] = {"trigger": detail["trigger"],
                                                              "at": hhmm(ended(last) + took),
                                                              "round": seen, "stop": detail.get("stop"),
                                                              "why": why[:400]}
                    decided += 1
                elif detail and detail.get("indeterminate", "").startswith("unattributable"):
                    unattributable.append(head)    # an old receipt with no dirty-path record: a data limit
                elif detail and detail.get("indeterminate"):
                    undecided.append({"head": head, "why": detail["indeterminate"]})
                else:
                    decided += 1
    finally:
        g.classify = real_classify
    _UNATTRIBUTABLE["%s#%s" % (todo, section)] = unattributable
    return fired, decided, undecided


_CAPPED = {}          # todo#section -> {head: wave} the live pass cap refused (cap exits, never detector stops)
_UNATTRIBUTABLE = {}
LANE2 = ROOT.parent / "impossible-os-lane-2" / ".claude" / "overnight" / "reviews" / "manifest.jsonl"
T01 = "todo/01-boot-platform/TODO-01-boot-protocol-abi-handoff.md"
T03 = "todo/01-boot-platform/TODO-03-bootloader-error-recovery.md"
T33 = "todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md"

# Negatives: short chains that converged, whose receipts read commits (so every wave can be attributed).
SPIRAL_NEGATIVE = [("todo/02-kernel-core/TODO-04-system-logging.md", 18),
                   ("todo/08-graphics-ui/TODO-17-win11-parity-inventory.md", 1),
                   ("todo/08-graphics-ui/TODO-17-win11-parity-inventory.md", 21),
                   ("todo/00-infrastructure/TODO-06-todo-metadata-layer.md", 29),
                   ("todo/00-infrastructure/TODO-06-todo-metadata-layer.md", 41)]
# Single repeats the one-fix detector found by hand (2026-11-29): automation hardening section 44, receipt
# direct:20261114-204705-2985700, and the Windows 11 inventory checklist section 6, receipt
# direct:20261114-132457-1909210. One fix repeating a class no longer stops a chain (the spiral detector's
# threshold: that shape fired in 3 of 5 healthy chains), so each is replayed and its outcome recorded, not required.
# Section 44 does stop at round 3: its round-2 and round-3 findings on cap counting each sit in lines the fix before
# them added, the two-consecutive-fix shape the operator's rule names.
SPIRAL_SINGLE = [(T08, 44), ("todo/08-graphics-ui/TODO-17-win11-parity-inventory.md", 6)]
# The spirals the watcher steered by hand (.claude/overnight/watcher/steering-classes.md), each a window from the
# chain's first round in the class to the steer (fixture zone). The gate must refuse a round in each window, with
# a trigger of its own: one hit never counts for two incidents.
INCIDENTS = [
    {"name": "TODO-07 s4 detach, fork-mirror and swap-rollback (lane-2)", "manifest": LANE2,
     "todo": "todo/10-platform-services/TODO-07-win32-pe-loader.md", "section": 4,
     "window": ("2026-12-02 12:15", "2026-12-02 13:56")},
    {"name": "TODO-03 s25 MAT rule, rounds 15 to 17", "todo": T03, "section": 25,
     "window": ("2026-12-02 11:05", "2026-12-02 11:46")},
    # The watcher counted rounds 23 and 24 done at 16:43 (steering.log line 10), so its rounds 25 to 28 are the
    # receipts from 17:24; the window opens at that steer.
    {"name": "TODO-03 s25 boot clock: timestamp, watchdog, CMOS, RTC", "todo": T03, "section": 25,
     "window": ("2026-12-02 16:43", "2026-12-02 18:29")},
    {"name": "IXFS truncate, shrink and snapshot in ixfs_ops.c (TODO-33 s18, TODO-01 s23)",
     "sections": [(T33, 18), (T01, 23)], "window": ("2026-12-03 06:00", "2026-12-03 10:22")},
    {"name": "TODO-01 s23 grown memory map, rounds 39 to 42", "todo": T01, "section": 23,
     "window": ("2026-12-03 14:00", "2026-12-03 16:21")},
]
# Old automation-hardening section 92 (now the lanes roadmap's integration-checks section) fell from 13 P2 to 2
# by round 6 and held at 2 to 4 through round 18 (operator, 2026-12-04): the gate must stop it by its ninth round.
S92 = (T11, 19, 9)
# The smart exit's pins. Each label carries the record that justifies it (an operator ruling, a steer, a redesign
# outcome), and a label changes only when a newly found record says otherwise, never because the judge disagrees
# (watcher, 2026-12-04). The judge sees the section text and todo/answers.md as they stood at the reviewed head,
# so no later ruling leaks into its answer.
EXIT_ENDS = [
    {"todo": T08, "section": 34, "job": "direct:20261112-210426-942057",
     "record": "todo/answers.md Q39, operator choice A: section 34 rounds 12 to 18 found only constructs written to "
               "fool the reader (`if false; then $(CC) ...; fi`, a typedef re-declaring an expired local), P3 and "
               "not blocking. Round 15: shell conditional recipes and typedef block scope."},
    {"todo": T08, "section": 34, "job": "direct:20261112-211624-1028275",
     "record": "todo/answers.md Q39 as above. Round 16: the two examples Q39 names, conditional shell blocks and an "
               "expired object binding over a typedef."},
]
EXIT_REAL = [
    {"todo": T33, "section": 7, "job": "direct:20261204-034014-3925300",
     "finding": "A staged symlink is scanned as a pathname",
     "record": "watcher steer 2026-12-04 03:53 (.claude/overnight/watcher/steering.log line 31): the Check 45 "
               "scan-mode cases (symlink entries, replacement refs, newline modes, .inc fragments) are filed under "
               "the distinct page-table types section, which owns the class at the type layer and retires Check "
               "45 (its item 'Check 45 becomes the backstop ... or is removed'): a mechanism discharged by a "
               "redesign, not dropped. This "
               "label was 'end' until 2026-12-04 20:15; that pin misread the steer, and the judge disagreeing is what "
               "sent the session back to it."},
    {"todo": T33, "section": 7, "job": "direct:20261204-034512-3961662",
     "finding": "A CRLF continuation hides a direct cast",
     "record": "the same 03:53 steer and the distinct page-table types section (newline modes); label changed "
               "with the one above."},
    {"todo": T33, "section": 7, "job": "direct:20261204-034910-3998560",
     "finding": "Check 45 skips compiled kernel .inc files",
     "record": "the same 03:53 steer and the distinct page-table types section (.inc fragments)."},
    {"todo": T11, "section": 19, "policy": (T08, 92), "job": "direct:20261204-142617-536263",
     "finding": "The standard J1 sequence deletes its own suite evidence",
     "record": "fixed on old section 92 (now the integration-checks section) in the next fix commit; a lost "
               "suite receipt."},
    {"todo": T11, "section": 19, "policy": (T08, 92), "job": "direct:20261204-144529-869816",
     "finding": "The CI-parity gate can time out a suite that CI passes",
     "record": "fixed on old section 92 in the next fix commit; a red gate on a candidate CI passes."},
]
# The held-out set: labelled from the record before the judge saw it and never tuned against (watcher, 2026-12-04).
# The five watcher-steered spirals (INCIDENTS, labelled from steering-classes.md) and old section 92's plateau
# (S92, the operator's stop-by-round-9 ruling, Q106). The spiral detector's threshold passes only if every one of
# these does.
HELD_OUT = ["incidents", "section_92"]


def stopped_before(times, first, last):
    """The stop times (wave completions, "YYYY-MM-DD HH:MM:SS") at or after a spiral's first round and before its
    last round was dispatched, as HH:MM."""
    return sorted(t[11:16] for t in times if first <= t[:16] and t[:16] < last)


def replay_exit(pin, log_as=None):
    """Each pinned wave sorted by the real judge: an end wave must end; a real one must not, and its pinned
    finding must not be called nit-picking. `log_as` names the use the sorting calls are counted under."""
    out, ok = [], True
    for pinned in EXIT_ENDS + EXIT_REAL:
        todo, section, job = pinned["todo"], pinned["section"], pinned["job"]
        r = next((x for x in g.section_receipts(MANIFEST, todo, section) if x.get("jobId") == job), None)
        if r is None:
            out.append({"receipt": job, "error": "not in the manifest"})
            ok = False
            continue
        # The section as it stood at the reviewed head, at its address there (before the split, old section 92).
        policy = pinned.get("policy", (todo, section))
        context = g.exit_context(ROOT, *policy, read=g.at_head(ROOT, r["head"]))
        if not context or not context[0].get("source", "").startswith(policy[0] + ":"):
            out.append({"receipt": job, "error": "no section text at %s#%s, head %s" % (*policy, r["head"])})
            ok = False
            continue
        stop = g._with_exit({"todo": todo, "section": section, "trigger": job + "#replay"}, [r], pin, ROOT,
                            context=context, log_as=log_as)
        verdicts = {f["title"]: [f.get("verdict"), f.get("reason")] for f in stop["findings"]}
        real = pinned.get("finding")
        if real:
            hit = next((v for t, v in verdicts.items() if t.startswith(real)), None)
            good = stop["classified"] and not stop["would_end"] and hit is not None and hit[0] != "nit"
        else:
            # The sort's own decision: `end` also needs smart-exit to act already, which this replay decides.
            good = stop["classified"] and stop["would_end"]
        ok = ok and good
        out.append({"receipt": job, "expected": "real: " + real if real else "end", "record": pinned["record"],
                    "passed": good, "would_end": stop["would_end"], "classified": stop["classified"], "verdicts": verdicts})
    return ok, out


def replay_smart_exit():
    """The judge's sort decides when a stopped chain ends with nothing filed: it must end both pinned nit-picking
    waves and none of the pinned real ones."""
    ok, exits = replay_exit(rp.load_pin(), log_as="smart-exit")
    return ok, {"criterion": "the sort ends both Q39 nit-picking waves of section 34 and none of the five pinned "
                             "real waves, and never calls a pinned real finding nit-picking; each label carries its "
                             "record and changes only on a newly found record",
                "smart_exit": exits}


def replay_spiral_full():
    pin = rp.load_pin()
    s74, n74, f74 = _triggers(*S74, pin)
    undecided = {"%s#%d" % S74: f74}
    negatives = {}
    for todo, section in SPIRAL_NEGATIVE:
        t, n, f = _triggers(todo, section, pin)
        negatives["%s#%d" % (todo, section)] = {"judged": n, "triggers": t}
        undecided["%s#%d" % (todo, section)] = f
    single = {}
    for todo, section in SPIRAL_SINGLE:
        t, n, f = _triggers(todo, section, pin)
        single["%s#%d" % (todo, section)] = {"judged": n, "triggers": t}
        undecided["%s#%d" % (todo, section)] = f
    incidents, used = [], set()
    for inc in INCIDENTS:
        window = tuple(_local(x) for x in inc["window"])
        hits = {}
        for todo, section in inc.get("sections") or [(inc["todo"], inc["section"])]:
            t, n, f = _triggers(todo, section, pin, manifest=inc.get("manifest", MANIFEST), window=window)
            hits.update({"%s#%d %s" % (todo, section, job): v for job, v in t.items()})
            undecided["%s %s#%d" % (inc["name"], todo, section)] = f
        own = sorted(set(hits) - used)
        used.update(own[:1])
        incidents.append({"name": inc["name"], "window": inc["window"], "fired": bool(own),
                          "first": hits[own[0]] if own else None, "hits": hits})
    t92, n92, f92 = _triggers(S92[0], S92[1], pin, upto=S92[2])
    undecided["%s#%d" % S92[:2]] = f92
    # Two consecutive fixes, not one, now stop a chain (the spiral detector's threshold), so each spiral is stopped
    # one wave later than the one-fix detector did, and must still be stopped before its last round: a stop counts
    # when the wave that raised it had finished before the spiral's last round was dispatched.
    fired = [v["at"] for v in s74.values()]
    agy = stopped_before(fired, "2026-11-28 13:07", "2026-11-28 13:47")
    claude = stopped_before(fired, "2026-11-28 15:50", "2026-11-28 16:58")
    # Claude's spiral ran in the endgame (pass 17 on), where the pass cap owns the chain and the detector is advisory
    # by design (operator, 2026-11-29): the cap exit is what stops it there, and it is recorded as the cap's, never
    # credited to the detector.
    claude_by = "detector" if claude else None
    if not claude:
        capped = [v["at"] for v in _CAPPED.get("%s#%d" % S74, {}).values()]
        claude = stopped_before(capped, "2026-11-28 15:50", "2026-11-28 16:58")
        claude_by = "pass cap" if claude else None
    quiet = not any(v["triggers"] for v in negatives.values()) and all(v["judged"] for v in negatives.values())
    open_waves = {k: v for k, v in undecided.items() if v}
    held_out = {"incidents": all(i["fired"] for i in incidents), "section_92": bool(t92)}
    passed = bool(agy) and bool(claude) and quiet and all(held_out[k] for k in HELD_OUT) and not open_waves
    return passed, {"criterion": "the stop gate (two consecutive fixes landing one class, or three rounds without a "
                                 "fall in blocking findings) stops section 74's agy recovery spiral (13:07 to 13:47) "
                                 "and Claude's pane-teardown spiral (15:50 to 16:58, in the endgame, where the pass "
                                 "cap's exit counts and is recorded as the cap's) on 2026-11-28 before their last "
                                 "rounds; in each of the five spirals the watcher steered by hand, "
                                 "before its steer and with a trigger of its own; on old section 92 by its ninth "
                                 "round; and on nothing in five short converging chains whose receipts read commits; "
                                 "the held-out set (the five steered spirals and section 92) passes; every "
                                 "attributable wave decided. The smart exit has its own replay (smart-exit)",
                    "fired_at": fired, "agy_stopped_at": agy, "claude_stopped_at": claude, "claude_stopped_by": claude_by, "judged_74": n74,
                    "section_74_triggers": s74, "negatives": negatives,
                    "single_repeats": single, "incidents": incidents,
                    "section_92": {"judged": n92, "triggers": t92}, "held_out": held_out,
                    "undecided": open_waves,
                    "unattributable_waves": _UNATTRIBUTABLE,
                    "cap_exits": _CAPPED,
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


def replay_culprit():
    """Replay the integrator's culprit judge on labelled red-batch cases:
    - 3 clear single-culprit batches of 3 handoffs where one handoff's diff matches the failing check;
    - 1 ambiguous/interaction batch where null is expected (or halving fallback).
    Pass criterion: 100% accuracy on the clear single-culprit cases (every clear case names the exact culprit)."""
    schema = {
        "type": "object",
        "properties": {
            "culprit": {"type": ["string", "null"]},
            "reason": {"type": "string"},
        },
        "required": ["culprit", "reason"],
        "additionalProperties": False,
    }
    cases = [
        {
            "name": "fat32-unit-test-failure",
            "check": "unit",
            "expected": "h-fat32",
            "members": ["h-theme", "h-fat32", "h-docs"],
            "failure": "FAIL test_fat32_rename: AssertionError in src/kernel/fs/fat32/fat32_dir.c:412 (cluster chain orphan)",
            "stats": {
                "h-theme": "src/desktop/theme.c | 18 +++++---\n1 file changed, 15 insertions(+), 3 deletions(-)",
                "h-fat32": "src/kernel/fs/fat32/fat32_dir.c | 42 +++++++++++----\n1 file changed, 30 insertions(+), 12 deletions(-)",
                "h-docs": "docs/infrastructure/parallel-lanes.md | 8 ++++\n1 file changed, 8 insertions(+)",
            },
        },
        {
            "name": "lint-numeric-shorthand-in-script",
            "check": "lint",
            "expected": "h-lanes",
            "members": ["h-lanes", "h-mouse", "h-font"],
            "failure": "error: scripts/lanes.py:1240: numeric TODO shorthand outside todo/",
            "stats": {
                "h-lanes": "scripts/lanes.py | 25 +++++++++++\n1 file changed, 25 insertions(+)",
                "h-mouse": "src/drivers/ps2_mouse.c | 14 +++++--\n1 file changed, 10 insertions(+), 4 deletions(-)",
                "h-font": "src/kernel/gfx/font.c | 9 ++++-\n1 file changed, 7 insertions(+), 2 deletions(-)",
            },
        },
        {
            "name": "usermode-syscall-build-error",
            "check": "build",
            "expected": "h-ntfile",
            "members": ["h-audio", "h-reg", "h-ntfile"],
            "failure": "src/kernel/nt/nt_file.c:882:14: error: implicit declaration of function 'ob_file_seal'",
            "stats": {
                "h-audio": "src/drivers/hda.c | 12 +++++\n1 file changed, 12 insertions(+)",
                "h-reg": "src/kernel/registry.c | 6 +++\n1 file changed, 6 insertions(+)",
                "h-ntfile": "src/kernel/nt/nt_file.c | 34 +++++++++++++--\n1 file changed, 29 insertions(+), 5 deletions(-)",
            },
        },
        {
            "name": "ambiguous-interaction",
            "check": "unit",
            "expected": None,
            "members": ["h-sched", "h-mm", "h-ipc"],
            "failure": "FAIL test_boot_smoke: QEMU timed out after 120s with no panic or symbol trace",
            "stats": {
                "h-sched": "src/kernel/sched/sched.c | 14 +++++--\n1 file changed, 10 insertions(+), 4 deletions(-)",
                "h-mm": "src/kernel/mm/pmm.c | 16 +++++---\n1 file changed, 11 insertions(+), 5 deletions(-)",
                "h-ipc": "src/kernel/ipc/lpc.c | 12 +++++-\n1 file changed, 10 insertions(+), 2 deletions(-)",
            },
        },
    ]
    rows = []
    hits = 0
    for c in cases:
        ev = [mechanics.excerpt(f"failing-check:{c['check']}", c["failure"])]
        for hid in c["members"]:
            ev.append(mechanics.excerpt(f"handoff:{hid}", f"handoff {hid}\n{c['stats'][hid]}"))
        q = (f"A batch of {len(c['members'])} handoffs failed the '{c['check']}' check. "
             f"Candidate handoff IDs: {', '.join(sorted(c['members']))}. "
             "Name the single handoff ID most likely responsible for the failure, or null if unclear or an interaction.")
        ans = mechanics.ask(
            "culprit", q, ev, schema, root=ROOT,
            accept=lambda obj, valid=set(c["members"]): obj.get("culprit") is None or str(obj.get("culprit")) in valid,
        )
        answered = isinstance(ans, dict)
        got = ans.get("culprit") if answered else "<unavailable>"
        ok = answered and (got == c["expected"])
        if ok:
            hits += 1
        rows.append({"case": c["name"], "expected": c["expected"], "got": got, "ok": ok})
    passed = hits == len(cases)
    return passed, {"cases": len(cases), "hits": hits, "results": rows}


INTEGRATION_READ_CASES = HERE / "integration-read-cases.json"


def _rem_timeout(deadline: float) -> float:
    rem = deadline - time.monotonic()
    if rem <= 0.05:
        raise subprocess.TimeoutExpired(["git"], 0.0)
    return min(20.0, rem)


def _resolve_commit_sha(repo: Path, sha: str, deadline: float | None = None) -> str:
    if not isinstance(sha, str) or len(sha) != 40 or not all(ch in "0123456789abcdef" for ch in sha.lower()):
        return ""
    to = _rem_timeout(deadline) if deadline is not None else 20.0
    r = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", f"{sha}^{{commit}}"],
                       capture_output=True, text=True, timeout=to)
    return r.stdout.strip().lower() if r.returncode == 0 else ""


def _reconstruct_batch_tree(
    repo: Path,
    decision_base: str,
    auth_members: list[dict],
    deadline: float | None = None,
) -> str:
    """Deterministically reconstruct the expected candidate tree by applying each member's authoritative
    commits in the exact same order and parent-relative semantics as `integrate.pick()`, using in-memory
    `git merge-tree --write-tree --merge-base=<parent> <cur_tree> <commit>` (no worktree mutation).
    Returns the resulting tree OID, or "" on merge conflict / git error."""
    cur_tree = decision_base
    empty_tree = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
    for m in auth_members:
        commits = [str(c) for c in (m.get("commits") or []) if c]
        if not commits:
            b_canon = str(m.get("base_sha") or "")
            h_canon = str(m.get("head_sha") or "")
            to = _rem_timeout(deadline) if deadline is not None else 20.0
            rl = subprocess.run(
                ["git", "-C", str(repo), "rev-list", "--reverse", "--first-parent", f"{b_canon}..{h_canon}"],
                capture_output=True, text=True, timeout=to,
            )
            if rl.returncode != 0:
                return ""
            commits = rl.stdout.split()
        if not commits:
            return ""
        for csha in commits:
            to = _rem_timeout(deadline) if deadline is not None else 20.0
            pr = subprocess.run(
                ["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", f"{csha}^1"],
                capture_output=True, text=True, timeout=to,
            )
            parent = pr.stdout.strip() if pr.returncode == 0 and pr.stdout.strip() else empty_tree
            to = _rem_timeout(deadline) if deadline is not None else 20.0
            r = subprocess.run(
                ["git", "-C", str(repo), "merge-tree", "--write-tree", f"--merge-base={parent}", cur_tree, csha],
                capture_output=True, text=True, timeout=to,
            )
            if r.returncode != 0:
                return ""
            first_line = (r.stdout.splitlines() or [""])[0].strip().lower()
            if len(first_line) not in (40, 64):
                return ""
            cur_tree = first_line
    return cur_tree


def _commit_tree_oid(repo: Path, rev: str, deadline: float | None = None) -> str:
    to = _rem_timeout(deadline) if deadline is not None else 20.0
    r = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", f"{rev}^{{tree}}"],
                       capture_output=True, text=True, timeout=to)
    return r.stdout.strip().lower() if r.returncode == 0 else ""


def _replay_tip(repo: Path, deadline: float | None = None) -> str:
    """Authoritative published main tip for landing_outcomes(): strictly refs/remotes/origin/main."""
    to = _rem_timeout(deadline) if deadline is not None else 20.0
    r = subprocess.run(
        ["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", "refs/remotes/origin/main^{commit}"],
        capture_output=True, text=True, timeout=to,
    )
    return r.stdout.strip().lower() if r.returncode == 0 and r.stdout.strip() else ""


def replay_integration_read(
    cases_path: Path | None = None,
    repo: Path | None = None,
    handoffs_path: Path | None = None,
    state_dir: Path | None = None,
):
    """Replay the integrator's integration-read judge on real historical labelled handoffs (past sent-back
    handoffs and the qualifying shadow sample of landed handoffs recorded in `integration-read-cases.json`).
    Derives the required landed sample and pinned decision bases from the shadow ledger + lane-bus records,
    verifies member base_sha/head_sha/content incorporation in the candidate range under a shared deadline,
    rejects duplicate batch identities, and refuses before asking the judge on any violation."""
    import integrate

    src = cases_path or INTEGRATION_READ_CASES
    root = repo or ROOT
    if not src.is_file():
        return False, {
            "cases": 0,
            "hits": 0,
            "reason": f"no historical dataset at {src.name}; accumulate shadow + sent-back handoffs before activating",
        }
    try:
        raw = json.loads(src.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return False, {"cases": 0, "hits": 0, "reason": f"unreadable historical dataset {src.name}: {exc}"}
    cases = raw.get("cases") if isinstance(raw, dict) else None
    if not isinstance(cases, list) or len(cases) < 2:
        return False, {"cases": 0, "hits": 0, "reason": "historical dataset needs at least 2 labelled cases"}
    for c in cases:
        if (
            not isinstance(c, dict)
            or not isinstance(c.get("expected"), dict)
            or not isinstance(c.get("members"), list)
            or not all(isinstance(m, dict) for m in c["members"])
            or not all(isinstance(k, str) and isinstance(v, str) for k, v in c["expected"].items())
        ):
            return False, {"cases": len(cases), "hits": 0, "reason": "malformed case, member, or expected-verdict entry"}
    all_expected = {v for c in cases for v in c["expected"].values()}
    all_outcomes = {str(c.get("historical_outcome") or "") for c in cases}
    if not {"fit", "reject"}.issubset(all_expected) or not {"landed", "rejected"}.issubset(all_outcomes):
        return False, {"cases": len(cases), "hits": 0,
                       "reason": "historical dataset must cover both landed/fit and rejected/reject outcomes"}

    # Load recorded lane-bus handoff ledger to verify provenance of every historical handoff and outcome.
    if handoffs_path is not None:
        try:
            hdata = json.loads(handoffs_path.read_text(encoding="utf-8"))
            recorded_handoffs = hdata.get("handoffs") if isinstance(hdata, dict) and "handoffs" in hdata else hdata
            if not isinstance(recorded_handoffs, dict):
                raise ValueError("handoffs ledger is not a mapping")
        except (OSError, ValueError) as exc:
            return False, {"cases": len(cases), "hits": 0,
                           "reason": f"unreadable recorded handoffs ledger: {exc}"}
    else:
        try:
            recorded_handoffs = integrate.read_handoffs(root)
        except Exception as exc:
            return False, {"cases": len(cases), "hits": 0,
                           "reason": f"cannot read recorded lane-bus handoffs: {exc}"}

    val_deadline = time.monotonic() + 60.0
    sha_cache: dict[str, str] = {}

    def _res_sha(raw_sha: str) -> str:
        s = str(raw_sha or "").strip()
        if s not in sha_cache:
            sha_cache[s] = _resolve_commit_sha(root, s, deadline=val_deadline)
        return sha_cache[s]

    try:
        # Derive the qualifying shadow sample (IDs and pinned decision bases) using the same authoritative
        # landing_outcomes() + fitting-read + disagreement/correction criteria required for live admission (Q152).
        st_dir = state_dir or integrate.state_dir()
        shadow_obs, shadow_bad = integrate.read_ledger(st_dir)
        if shadow_bad:
            return False, {"cases": len(cases), "hits": 0,
                           "reason": f"shadow ledger has {shadow_bad} unreadable observation(s)"}
        observed = {str(o.get("handoff") or "") for o in shadow_obs if o.get("verdict") in integrate.CONCLUSIVE}
        case_member_ids = {
            str(m.get("id") or "")
            for c in cases if isinstance(c, dict)
            for m in (c.get("members") or []) if isinstance(m, dict) and m.get("id")
        }
        tip = _replay_tip(root, deadline=val_deadline)
        if not tip:
            return False, {
                "cases": len(cases),
                "hits": 0,
                "reason": "published origin/main ref is unavailable; cannot verify landing outcomes",
            }
        reverted, undecided = integrate.landing_outcomes(
            root, recorded_handoffs, observed | case_member_ids, tip=tip, deadline=val_deadline,
        )
        main_fixed = integrate.main_fixed_landings(
            root, recorded_handoffs, observed | case_member_ids, deadline=val_deadline,
        )
        shadow_rec = integrate.compare(
            shadow_obs, recorded_handoffs, unreadable=shadow_bad, reverted=reverted, undecided=undecided,
            main_fixed=main_fixed,
        )
        if not shadow_rec.get("passes") or shadow_rec.get("read_disagreements"):
            return False, {
                "cases": len(cases),
                "hits": 0,
                "reason": (
                    "shadow ledger does not pass Q152 admission requirements "
                    f"(passes={shadow_rec.get('passes')}, read_disagreements={len(shadow_rec.get('read_disagreements') or [])})"
                ),
            }
        undecided_case_members = sorted(hid for hid in case_member_ids if hid in undecided)
        if undecided_case_members:
            return False, {
                "cases": len(cases),
                "hits": 0,
                "reason": (
                    f"historical case member {undecided_case_members[0]!r} has undecided landing outcome on main: "
                    f"{undecided[undecided_case_members[0]]}"
                ),
            }
        post_needed = int(shadow_rec.get("post_correction_needed") or 0)
        if post_needed > 0 and int(shadow_rec.get("post_correction_landed_with_read") or 0) < post_needed:
            return False, {
                "cases": len(cases),
                "hits": 0,
                "reason": (
                    "shadow ledger lacks required post-correction fitting reads "
                    f"({shadow_rec.get('post_correction_landed_with_read')}/{post_needed})"
                ),
            }
        shadow_landed: dict[str, str] = {}
        for row in shadow_rec.get("rows") or []:
            if (
                row.get("result") in ("agree", "stricter")
                and row.get("outcome") == "landed"
                and isinstance(row.get("integration_read"), dict)
                and row["integration_read"].get("verdict") == "fit"
            ):
                hid = str(row.get("handoff") or "")
                rh = recorded_handoffs.get(hid) or {}
                pbase = _res_sha(str(rh.get("pre_integration_main_sha") or ""))
                if not pbase:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"shadow-landed handoff {hid!r} lacks a valid pre_integration_main_sha"}
                shadow_landed[hid] = pbase
        if len(shadow_landed) < integrate.PASS_COUNT:
            return False, {
                "cases": len(cases),
                "hits": 0,
                "reason": (
                    f"qualifying shadow ledger has only {len(shadow_landed)}/{integrate.PASS_COUNT} "
                    "shadow-observed landed handoffs with fit integration-read verdicts"
                ),
            }

        # Validate every historical case's canonical git provenance, candidate range, member content incorporation,
        # batch uniqueness, and bus-recorded outcome BEFORE asking the judge.
        validated_cases = []
        distinct_landed_ids: set[str] = set()
        distinct_rejected_ids: set[str] = set()
        seen_batches: set[tuple[str, str, tuple[str, ...]]] = set()
        for c in cases:
            if not isinstance(c, dict):
                return False, {"cases": len(cases), "hits": 0, "reason": "malformed case entry"}
            members = c.get("members") or []
            expected = c.get("expected") or {}
            decision_base = _res_sha(str(c.get("decision_base") or ""))
            raw_cand = str(c.get("candidate_rev") or "").strip()
            cand_rev = _res_sha(raw_cand) if raw_cand else ""
            outcome = str(c.get("historical_outcome") or "")
            member_ids = [str(m.get("id") or "") for m in members] if isinstance(members, list) else []
            if (
                not member_ids
                or any(not mid for mid in member_ids)
                or len(set(member_ids)) != len(member_ids)
            ):
                return False, {"cases": len(cases), "hits": 0,
                               "reason": f"duplicate or empty member ID in historical case {c.get('name', '?')!r}"}
            if (
                outcome not in ("landed", "rejected")
                or set(expected) != set(member_ids)
                or not decision_base
                or not cand_rev
                or cand_rev == decision_base
            ):
                return False, {"cases": len(cases), "hits": 0,
                               "reason": f"unpinned or unchanged candidate in historical case {c.get('name', '?')!r}"}
            base_tree = _commit_tree_oid(root, decision_base, deadline=val_deadline)
            cand_tree = _commit_tree_oid(root, cand_rev, deadline=val_deadline)
            if not base_tree or not cand_tree or cand_tree == base_tree:
                return False, {"cases": len(cases), "hits": 0,
                               "reason": f"candidate range has empty diff in historical case {c.get('name', '?')!r}"}
            batch_key = (decision_base, cand_tree, tuple(sorted(set(member_ids))))
            if batch_key in seen_batches:
                return False, {"cases": len(cases), "hits": 0,
                               "reason": f"duplicate historical batch in case {c.get('name', '?')!r}"}
            seen_batches.add(batch_key)
            if outcome == "landed" and any(v != "fit" for v in expected.values()):
                return False, {"cases": len(cases), "hits": 0,
                               "reason": f"landed case {c.get('name', '?')!r} must expect fit verdicts"}
            if outcome == "rejected" and "reject" not in expected.values():
                return False, {"cases": len(cases), "hits": 0,
                               "reason": f"rejected case {c.get('name', '?')!r} must expect at least one reject"}
            auth_members: list[dict] = []
            member_ranges: list[tuple[str, str]] = []
            for m in members:
                hid = str(m.get("id") or "")
                b_canon = _res_sha(str(m.get("base_sha") or ""))
                h_canon = _res_sha(str(m.get("head_sha") or ""))
                if not b_canon or not h_canon or b_canon == h_canon:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} in {c.get('name', '?')!r} lacks real pinned diff"}
                m_base_tree = _commit_tree_oid(root, b_canon, deadline=val_deadline)
                m_head_tree = _commit_tree_oid(root, h_canon, deadline=val_deadline)
                if not m_base_tree or not m_head_tree or m_base_tree == m_head_tree:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} in {c.get('name', '?')!r} has empty tree diff"}
                rec_h = recorded_handoffs.get(hid)
                if not isinstance(rec_h, dict):
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} in {c.get('name', '?')!r} is not in recorded bus handoffs"}
                rec_base_sha = _res_sha(str(rec_h.get("base_sha") or ""))
                if not rec_base_sha or rec_base_sha != b_canon:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} base_sha disagrees with recorded bus handoff"}
                rec_head = _res_sha(str(rec_h.get("head_sha") or ""))
                if rec_head != h_canon:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} head_sha disagrees with recorded bus handoff"}
                rec_state = str(rec_h.get("state") or "")
                if rec_state == "reverted" or hid in reverted:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": (f"member {hid!r} was reverted on main and cannot substitute for "
                                              "a landed or sent-back (rejected) historical handoff")}
                member_landed = rec_state == "landed"
                member_rejected = rec_state == "rejected"
                if not member_landed and not member_rejected:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} has non-terminal authoritative state {rec_state!r}"}
                if outcome == "landed" and not member_landed:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} labelled landed but authoritative state is {rec_state!r}"}
                exp_v = expected.get(hid)
                if member_landed and exp_v != "fit":
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"historically landed member {hid!r} must expect fit, not {exp_v!r}"}
                if member_rejected and exp_v != "reject":
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"historically rejected member {hid!r} must expect reject, not {exp_v!r}"}
                rec_base_raw = (
                    str(rec_h.get("pre_integration_main_sha") or "")
                    if member_landed
                    else str(rec_h.get("reject_main_sha") or rec_h.get("pre_integration_main_sha") or "")
                )
                rec_decision_base = _res_sha(rec_base_raw) if rec_base_raw else ""
                if not rec_decision_base or rec_decision_base != decision_base:
                    return False, {"cases": len(cases), "hits": 0,
                                   "reason": f"member {hid!r} decision_base missing or disagrees with recorded bus base"}
                # Reject conflicting scope metadata in the cases file and build evidence from authoritative bus records.
                for field in ("todo_file", "section", "leased_paths", "summary"):
                    if field in m and field in rec_h and m[field] != rec_h[field]:
                        return False, {"cases": len(cases), "hits": 0,
                                       "reason": f"member {hid!r} {field!r} disagrees with recorded bus handoff"}
                auth_m = dict(rec_h)
                auth_m["id"] = hid
                auth_m["base_sha"] = b_canon
                auth_m["head_sha"] = h_canon
                auth_members.append(auth_m)
                member_ranges.append((b_canon, h_canon))
                if member_landed:
                    distinct_landed_ids.add(hid)
                else:
                    distinct_rejected_ids.add(hid)
            # Deterministically reconstruct the expected batch tree and verify exact equality with candidate_rev.
            expected_tree = _reconstruct_batch_tree(root, decision_base, auth_members, deadline=val_deadline)
            if not expected_tree or expected_tree != cand_tree:
                return False, {
                    "cases": len(cases),
                    "hits": 0,
                    "reason": (
                        f"candidate {cand_rev[:12]} tree does not match deterministic batch reconstruction "
                        f"for case {c.get('name', '?')!r}"
                    ),
                }
            validated_cases.append((c, auth_members, expected, decision_base, cand_rev))
    except subprocess.TimeoutExpired:
        return False, {"cases": len(cases), "hits": 0, "reason": "provenance validation timed out"}

    missing_shadow = sorted(set(shadow_landed) - distinct_landed_ids)
    if missing_shadow or not distinct_rejected_ids:
        return False, {
            "cases": len(validated_cases),
            "hits": 0,
            "reason": (
                f"dataset does not cover qualifying shadow sample (missing {len(missing_shadow)} shadow handoffs, "
                f"{len(distinct_rejected_ids)} rejected handoffs)"
            ),
        }

    rows = []
    hits = 0
    for c, members, expected, decision_base, cand_rev in validated_cases:
        cyc = integrate.Cycle(root, root, root / ".claude" / "state", sandbox=None)
        cyc.base = decision_base
        omitted_essential: list[str] = []
        try:
            ev, deep_ids = cyc._integration_read_evidence(
                members,
                deadline=time.monotonic() + 60.0,
                candidate_rev=cand_rev,
                omitted_essential_out=omitted_essential,
            )
        except (subprocess.SubprocessError, OSError, integrate.lane_bus.BusError, ValueError) as exc:
            rows.append({"case": c.get("name", "?"), "ok": False, "error": f"evidence failed: {exc}"})
            continue
        if omitted_essential:
            rows.append({"case": c.get("name", "?"), "ok": False,
                         "error": f"omitted essential contracts: {', '.join(omitted_essential[:6])}"})
            continue
        q = integrate.build_integration_read_question(members, deep_ids)
        mids = {str(m["id"]) for m in members}
        ans = mechanics.ask(
            "integration-read",
            q,
            ev,
            integrate.INTEGRATION_READ_SCHEMA,
            root=root,
            accept=lambda obj, valid=mids: integrate.validate_integration_read_answer(obj, valid),
        )
        answered = isinstance(ans, dict)
        got = {v["handoff"]: v["verdict"] for v in ans.get("verdicts", [])} if answered else "<unavailable>"
        ok = answered and (got == expected)
        if ok:
            hits += 1
        rows.append({"case": c.get("name", "?"), "expected": expected, "got": got, "ok": ok})
    passed = hits == len(validated_cases) and len(distinct_landed_ids) >= integrate.PASS_COUNT
    return passed, {"cases": len(validated_cases), "hits": hits, "results": rows}


REPLAYS = {"one-pass": replay_one_pass, "design-gate": replay_design_gate, "spiral-detector": replay_spiral_full,
           "smart-exit": replay_smart_exit,
           "review-scope": replay_review_scope, "duplicate-section": replay_duplicate_section,
           "park-matcher": replay_park_matcher, "loop-detect": replay_loop_detect,
           "culprit": replay_culprit, "integration-read": replay_integration_read}


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("use", choices=sorted(REPLAYS))
    p.add_argument("--record", action="store_true")
    p.add_argument("--provider", metavar="PROVIDER/MODEL",
                   help="replay on this one pair of the use's route (mechanics.ROUTES) and settle only that pair")
    args = p.parse_args(argv)
    pair = args.provider
    if args.record and pair is None and args.use in mechanics.ROUTES:
        order = mechanics.route(args.use)[1] or ()
        p.error("recording routed use %s requires --provider (%s)" % (
            args.use, ", ".join(mechanics.pair_name(*pm) for pm in order)))
    if pair is not None:
        order = mechanics.route(args.use)[1] or ()
        if pair not in [mechanics.pair_name(*pm) for pm in order]:
            p.error("%s is not a pair of %s's route (%s)" % (
                pair, args.use, ", ".join(mechanics.pair_name(*pm) for pm in order) or "it has none"))
    if args.record:
        # A recorded run holds its use's lock from reading the history to publishing the result, so two records of
        # one use are serial and the later one always judged the newer inputs.
        import fcntl
        lock_path = ROOT / ".conclave" / ("replay-%s.lock" % args.use)
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        lock = open(lock_path, "a")
        fcntl.flock(lock, fcntl.LOCK_EX)
    served = []
    if pair is not None:
        # Every judge call of the replay is pinned to the one pair, and the pass counts only if the pair itself
        # answered: a replay that never reached it (a rule decided without the judge, every call failed) proves
        # nothing about it.
        real_ask = mechanics.ask
        provider, model = pair.split("/", 1)

        def pinned(*a, **kw):
            kw["providers"] = [{"provider": provider, "model": model}]
            answer = real_ask(*a, **kw)
            served.append(getattr(answer, "served", "") if answer is not None else None)
            return answer
        mechanics.ask = pinned
        try:
            passed, detail = REPLAYS[args.use]()
        finally:
            mechanics.ask = real_ask
        answered = [s for s in served if s is not None]
        exercised = bool(answered) and all(s == pair for s in answered)
        detail = {**detail, "pair": pair, "judge_calls": len(served), "served": sorted(set(answered))}
        if passed and not exercised:
            passed, detail["criterion_pair"] = False, "every answer must come from %s, and at least one must" % pair
    else:
        passed, detail = REPLAYS[args.use]()
    result = {"use": args.use, "replay": "passed" if passed else "failed",
              "at": datetime.date.today().isoformat(), **detail}
    # A diagnostic run writes <use>.last.json and never touches the evidence an activation points at. A --record
    # run writes <use>.json: on a pass it records the use; on a failure it removes the use's activation, so the
    # record never says passed beside evidence that says failed.
    stem = args.use if pair is None else "%s@%s" % (args.use, pair.replace("/", "-"))
    path = HERE / (("%s.json" if args.record else "%s.last.json") % stem)
    text = json.dumps(result, indent=1, sort_keys=True, default=str) + "\n"
    if args.record:
        # The evidence and the activation are settled under the record's one lock, so of two --record runs of a
        # use the later one decides both: the record never points at evidence a concurrent failure replaced.
        mechanics.settle_replay(args.use, passed, path, text, result["at"], root=ROOT, pair=pair)
    else:
        path.write_text(text, encoding="utf-8")
    print("%s: %s (%s)" % (args.use, result["replay"], path.relative_to(ROOT)))
    if args.record:
        what = args.use if pair is None else "%s on %s" % (args.use, pair)
        acts = mechanics.may_act(args.use, root=ROOT)
        print(("recorded in .conclave/mechanics.json: %s (%s)" if passed else
               "removed from .conclave/mechanics.json: %s (%s)") % (what, "acts" if acts else "does not act"))
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
