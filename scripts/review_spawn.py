#!/usr/bin/env python3
"""File review findings in the roadmap, so nothing a review found is held only in a transcript.

Operator, 2026-12-02, two rules:

1. Cap (`--cap`): when a section has spent its review passes (pass_cap, or deep_pass_cap for kernel and boot) and
   its last passes still report P1 or P2 findings, those findings go to a NEW section in the same TODO file
   (`> **Spawned-by:** section N (review)`, next free number, an Implementation Order row depending on section N),
   which the plan then schedules. Each file holds 99 sections, so there is room. Until this script the stamp gate
   demanded that section but a writer had to write it by hand, so a writer at the cap kept patching instead
   (the PE loader core section: 53 passes, the last 11 rounds all P1). The dispatcher calls this when it refuses a round
   at the cap; it reads the newest complete round and every complete pass after it, and files a pass's findings
   only when no later pass of the lens that re-checks them (the same lens, or the reconciliation after a
   completion) read a newer candidate: what that pass did not repeat is closed, and filing it again duplicated
   37 fixed findings into one follow-up on 2026-12-05.

2. Gaps (`--gaps KIND --transcript FILE --head SHA`): no plan foresees everything a complete section needs, and
   the plan, completion and reconciliation passes exist to find it. Every finding (P1 to P3) such a pass reports
   is filed as a `- [ ]` item: in the section itself while an open item there is reachable, in its open follow-up
   once the section is stamped (where lint Check 23 would call the item an orphan). The dispatcher calls this
   with the pass's own transcript before it releases the writer (the receipt is not complete until then).

A finding counts as filed only when an unchecked item with its title is already there; running again files
nothing twice. The Implementation Order row is read and checked with the graph builder's own table parser, and
"stamped" is the orphan check's own rule, so neither can drift from the lint that polices them.

    python3 scripts/review_spawn.py TODO N --manifest FILE --cap [--root DIR] [--dry-run]
    python3 scripts/review_spawn.py TODO N --manifest FILE --gaps KIND --transcript FILE --head SHA [--root DIR]

A TODO file holds 99 sections. Before it fills, it declares its successor with a proper subject name on a
`> **Continued in:**` line (`TODO-11-review-pipeline.md (Review Pipeline)`); past the cap a follow-up is filed
there. The successor is created on first need at exactly that name, then linked from the parent and added to the
parent's docs page; its section links the parent in its Spawned-by line. A full file with no declared successor
is refused (exit 4): this script never invents a file name.

Exit 0: filed, or nothing to file; 4: the file is full and declares no successor with room; 2: the manifest, the TODO, its table or the section could not be read or written.
"""
from __future__ import annotations

import argparse
import fcntl
import functools
import hashlib
import os
import importlib.util
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
for _p in (HERE, HERE / "todo-graph"):
    if str(_p) not in sys.path:
        sys.path.insert(0, str(_p))
review_pin = __import__("review_pin")
review_gates = __import__("review_gates")
todo_fence = __import__("todo_fence")
mechanics = __import__("mechanics")          # the one heading and boundary rule (section 43 of the tooling pack)
graph_build = __import__("build")

HARD_CAP = 99
GAP_KINDS = ("plan", "completion", "reconciliation")
# A finding's scope tag, which the reviewer writes before the title on a scoped pass.
SCOPE_TAG = re.compile(r"^\[(?:fix-range|settled)\]\s*")  # parser-allow: the reviewer's own scope tag
# The repository's provenance grammar (section-manifest.py, todo-staged-check.py): `§N` or `section N`.
SPAWNED = r"^>\s*\*\*Spawned-by:\*\*\s*(?:\u00a7|section\s*)0*%d\s*\(review\)"  # parser-allow: provenance line
OPEN_ITEM = re.compile(r"^\s*- \[ \]\s+(.*\S)\s*$")  # parser-allow: this repo's own checklist items
LEAD_CAP = 200
BODY_CAP = 900


class FileError(Exception):
    """The TODO cannot take the filing as asked; nothing was written."""


# ------------------------------------------------------------------------------------------------ findings

def _receipts(manifest, todo, section):
    """The section's complete passes, oldest first."""
    rows = []
    root = review_pin._checkout_of(manifest)
    for line in review_pin._newest_first(manifest):
        try:
            e = json.loads(line)
        except ValueError:
            continue
        if (isinstance(e, dict) and e.get("todo") == todo
                and review_pin.section_key(e.get("section", "")) == review_pin.section_key(section)
                and e.get("kind") in review_pin.PASS_KINDS):
            e = review_pin._located(e, root)
            if review_pin.receipt_complete(e):
                rows.append(e)
    rows.reverse()
    return rows


def _findings(receipt, levels):
    """[(title, priority, kind, head, location, recommendation)] of one pass, read with the review gates' own
    strict parser: a response that is cut, has no HIGHEST line, renders a finding the parser cannot read, or
    whose worst finding is not the one declared raises review_gates.Indeterminate (nothing is filed from it)."""
    out = []
    for f in review_gates.findings_strict(receipt):
        if f["level"] not in levels:
            continue
        title = SCOPE_TAG.sub("", f["title"]).rstrip(".").strip()
        loc = ", ".join(f"{p}:{a}" + (f"-{b}" if b != a else "") for p, a, b in f["locs"])
        body = f["body"]
        rec = body[body.index("Recommendation:") + len("Recommendation:"):].strip() if "Recommendation:" in body else ""
        out.append((title, f["level"], receipt.get("kind", ""), str(receipt.get("head", ""))[:9], loc, rec))
    return out


# The later pass that re-checks a pass's findings: the same lens, or the reconciliation that follows a completion.
ANSWERED_BY = {"plan": {"plan"}, "round": {"round"}, "performance": {"performance"},
               "completion": {"reconciliation"}, "reconciliation": {"reconciliation"}}


def cap_findings(manifest, todo, section):
    """The P1/P2 findings still open at the cap: those of every pass that no later pass of the answering lens
    re-checked on a newer candidate. A later pass reviews the fix range and reports what is still open, so what it
    does not repeat is closed (convergent review); filing it again would duplicate work the section already
    finished. A round never answers a performance pass, so a performance finding followed only by rounds stays
    open. Plan findings are filed as items by the plan pass itself (`--gaps`)."""
    rows = _receipts(manifest, todo, section)
    out = []
    for i, e in enumerate(rows):
        if e.get("kind") == "plan":
            continue
        answers = ANSWERED_BY.get(e.get("kind"), set())
        if any(r.get("kind") in answers and review_gates.candidate_of(r) != review_gates.candidate_of(e)
               for r in rows[i + 1:]):
            continue
        # Each finding carries whether its own pass read exactly its head (a seventh field, for attribution only):
        # a clean and a dirty pass can share one commit.
        clean = _clean_candidate(None, e)
        out += [f + (clean,) for f in _findings(e, ("P1", "P2"))]
    return _dedupe(out)


def stop_findings(manifest, todo, section, root=".", at_stop=False, lifted=None):
    """What the spiral detector's stops oblige the section to file (review_pin.stop_required), as finding tuples,
    for every recorded stop. Every stop carries its findings: the ledger was born with them, and a wave that
    cannot be read records no stop (review_gates._with_exit raises). `lifted` keeps only the stops a cleared
    redesign lifted (True) or only those still holding (False): a lifted stop's findings go into the reopened
    section itself, a holding stop's into its follow-up. `at_stop` files for the moment the newest stop was
    raised (review_pin.stop_required `first`): its mechanism findings wait for the writer's exit. The
    dispatcher's filing and the stamp both read this list."""
    own = pathlib.Path(root) / ".conclave" / "reviewers.toml"
    pin = review_pin.load_pin(own) if own.exists() else review_pin.load_pin()
    out = []
    found = review_pin.stop_obligations(manifest, todo, section, pin)
    for i, (stop, was_lifted) in enumerate(found):
        if lifted is not None and bool(was_lifted) != lifted:
            continue
        for f in review_pin.stop_required(stop, first=at_stop and i == len(found) - 1):
            out.append((f["title"], f.get("level", ""), f.get("kind", ""), f.get("head", ""), f.get("loc", ""),
                        f.get("rec", "")))
    return _dedupe(out)


def _loc_ranges(loc):
    """[(path, first, last)] of a finding's `path:a-b, path:c` location."""
    out = []
    for part in loc.split(", "):
        m = re.match(r"^(.+):(\d+)(?:-(\d+))?$", part.strip())
        if m:
            out.append((m[1], int(m[2]), int(m[3] or m[2])))
    return out


def in_fix_lines(root, manifest, todo, section, findings):
    """The indices of the findings with a location in lines the section's own commits wrote (its oldest complete
    pass's head to its newest): for a follow-up, the lines its fixes added. A blame that cannot run counts as no
    hit (the findings are filed as findings)."""
    rows = _receipts(manifest, todo, section)
    heads = [str(r.get("head", "")) for r in rows if r.get("head")]
    if len(heads) < 2 or heads[0] == heads[-1]:
        return set()
    # A pass that read staged or working changes gave line numbers of bytes no commit holds: those are left
    # unattributed (counted as no hit), never blamed at the commit.
    dirty = {str(r.get("head", "")) for r in rows if not _clean_candidate(root, r)}
    # One blame per (candidate, path) for every range asked of it, under the cap's one deadline
    # (review_gates._GATE_DEADLINE, set by cap_sort): a blame that cannot finish in time ends attribution, and
    # every finding is then filed as a finding.
    wanted = {}
    for i, f in enumerate(findings):
        # A finding's line numbers are those of the candidate its pass read (its receipt head), not the newest.
        at = next((h for h in heads if f[3] and h.startswith(f[3])), None)
        clean = f[6] if len(f) > 6 else at not in dirty      # the finding's own pass, where it is known
        if at is None or at == heads[0] or not clean:
            continue
        for path, a, b in _loc_ranges(f[4]):
            wanted.setdefault((at, path), []).append((i, a, b))
    hits = set()
    for (at, path), asks in wanted.items():
        try:
            lines = review_gates.last_fix_lines_many(root, heads[0], at, path, [(a, b) for _i, a, b in asks])
        except review_gates.Indeterminate:  # fail-direction: out of time, no redesign is called on part of a set
            return set()
        except Exception:  # noqa: BLE001  fail-direction: an unread blame files the finding as a finding
            continue
        hits.update(i for i, a, b in asks if any(a <= n <= b for n in lines))
    return hits


def _clean_candidate(root, receipt):
    """Whether a pass read exactly its head commit. The dispatcher's digest is of `git status --porcelain`, which
    lists staged and unstaged changes alike, so CLEAN_WORKTREE means the index and the working tree both equal
    HEAD (review_candidate.launch)."""
    return review_pin.worktree_is_clean(receipt)


def sort_digest(findings, context=()):
    """A short digest that binds a recorded smart exit to exactly what it decided: each finding's title, level,
    location and body, and the todo/answers.md decisions recorded against the section (the context excerpts
    from that file). The section's own text is left out: the filer and the stamps write into it, and a digest
    over it broke on each of their edits (performance passes of the lineage rule, 2026-12-06; Q115)."""
    parts = sorted("\x1f".join((f[0].lower(), f[1], f[4], f[5])) for f in findings)
    # Whitespace around a decision is no decision: an answer appended after it adds a separator to its excerpt.
    parts += ["\n".join(line.rstrip() for line in str(item.get("text", "")).strip().splitlines())
              for item in context or () if str(item.get("source", "")).startswith("todo/answers.md:")]
    return hashlib.sha1("\n".join(parts).encode("utf-8")).hexdigest()[:12]


def exit_digest(root, todo, section, findings, read=None):
    """sort_digest under the section's decision context as `read` gives the files (default: the working tree;
    the stamp gate reads the index)."""
    return sort_digest(findings, review_gates.exit_context(root, todo, section, read))


def cap_sort(root, manifest, todo, section, findings, ask=None, parent=None):
    """(findings to file, note) at the cap, after the smart exit's sort (review_gates.classify, the stop route's
    judge question). Every open finding rated nit-picking, none a declared P1, files nothing once the smart-exit
    use acts, and the note records it for the stamp. Most findings in the lines a follow-up's own fixes wrote add
    a `Redesign of:` item to its successor (the cap admits no pass of its own). A judge failure files every
    finding (today's rule)."""
    if not findings:
        return findings, None
    outer = review_gates._GATE_DEADLINE
    review_gates._GATE_DEADLINE = time.monotonic() + CAP_SORT_SECS     # the judge and every blame share it
    try:
        return _cap_sort(root, manifest, todo, section, findings, ask, parent)
    finally:
        review_gates._GATE_DEADLINE = outer


def _cap_sort(root, manifest, todo, section, findings, ask, parent):
    dicts = [{"level": f[1], "title": f[0], "body": f"{f[4]} {f[5]}".strip()} for f in findings]
    try:
        context = review_gates.exit_context(root, todo, section)
        sorted_ = review_gates.classify(dicts, root, ask, deadline=review_gates._GATE_DEADLINE, context=context,
                                        log_as="smart-exit")
    except Exception:  # noqa: BLE001  fail-direction: an unsorted set is filed whole
        sorted_ = None
    if not sorted_:
        return findings, None                  # no judgment: today's rule, every finding filed as it is
    if all(d["verdict"] == "nit" and d["level"] != "P1" for d in sorted_):
        detail = {"todo": todo, "section": section, "findings": [d["title"] for d in sorted_]}
        if mechanics.decide("smart-exit", "cap files nothing: every open finding is nit-picking", detail, root=root):
            return [], (f"{SORTED} the judge rated all {len(findings)} findings open at the cap nit-picking "
                        f"(digest {sort_digest(findings, context)}), so none is filed.")
    if parent is not None:
        fixed = in_fix_lines(root, manifest, todo, section, findings)
        if 2 * len(fixed) > len(findings) and mechanics.decide(
                "smart-exit", "cap calls a redesign", {"todo": todo, "section": section, "in_fix_lines": len(fixed)},
                root=root):
            heads = [str(r.get("head", ""))[:9] for r in _receipts(manifest, todo, section)]
            redesign = (f"Redesign of: what section {section} added; {len(fixed)} of {len(findings)} findings open at "
                        "its cap sit in its own fix lines", REDESIGN, "cap", heads[-1] if heads else "", "",
                        "Run a plan pass naming the mechanism on a `Redesign of:` line before fixing any finding")
            return [redesign] + list(findings), None
    return findings, None


def smart_exit_recorded(root, todo, section, findings):
    """Whether the section records the judge's all-nit verdict on exactly this open set (its digest), none a P1,
    while the smart-exit use acts: a retry then asks the judge nothing (the stamp gate reads the same note)."""
    if any(f[1] == "P1" for f in findings) or not mechanics.may_act("smart-exit", root=root):
        return False
    try:
        lines = (pathlib.Path(root) / todo).read_text(encoding="utf-8").splitlines()
    except OSError:
        return False
    own = next(((s, e) for k, s, e in _bounds(lines) if str(k) == str(int(section))), None)
    try:
        want = f"(digest {exit_digest(root, todo, section, findings)})"
    except Exception:  # noqa: BLE001  fail-direction: an unread context is no recorded exit, the judge is asked
        return False
    return own is not None and any(b.startswith(SORTED) and want in b for b in lines[own[0]:own[1]])


def section_deep(root, manifest, todo, section):
    """Whether the section is on the deep tier (DEEP_PATHS, read through the review pin's own rule): its lineage
    then has the longer allowance. A pin that cannot be read gives the longer allowance (it files more)."""
    own = pathlib.Path(root) / ".conclave" / "reviewers.toml"
    try:
        pin = review_pin.load_pin(own) if own.exists() else review_pin.load_pin()
        return bool(review_pin.section_is_deep(pin, manifest, todo, section))
    except Exception:
        return True


def gap_findings(transcript, kind, head):
    receipt = {"logFile": transcript, "kind": kind, "head": head, "jobId": pathlib.Path(transcript).name}
    return _dedupe(_findings(receipt, ("P1", "P2", "P3")))


LEVEL_RANK = {"P1": 0, "P2": 1, "P3": 2}


def _dedupe(findings):
    """One entry per finding (by its item lead), at the strongest level any pass declared it (a finding first
    reported as P2 and later as P1 is a P1, so no retention rule can drop it) and naming every file any pass did."""
    at, out = {}, []
    for f in findings:
        key = _lead(f).lower()
        if key not in at:
            at[key] = len(out)
            out.append(f)
            continue
        best, other = out[at[key]], f
        if LEVEL_RANK.get(f[1], 9) < LEVEL_RANK.get(best[1], 9):
            best, other = f, best
        have = _places(best[4])
        more = [loc for place, loc in _places(other[4]).items() if place not in have]
        out[at[key]] = (*best[:4], ", ".join(filter(None, [best[4], *more])), *best[5:])
    return out


def _clip(s, n):
    return s if len(s) <= n else s[: n - 3].rstrip() + "..."


def _lead(f):
    return _clip(f[0], LEAD_CAP)


def _item(f):
    title, p, kind, head, loc, rec = f[:6]
    where = f", `{loc}`" if loc else ""
    at = f" at `{head}`" if head else ""
    out = [f"- [ ] {_lead(f)}", f"  - {p}, {kind} pass{at}{where}"]
    if rec:
        out.append(f"  - {_clip('Recommendation: ' + rec, BODY_CAP)}")
    return out


# ------------------------------------------------------------------------------------------------ the TODO

# Follow-up lineages (operator, 2026-12-05, todo/answers.md Q115). A follow-up spawned by a follow-up is the next
# generation of one piece of work. A generation shrinks when its blocking (P1 and P2) count is at most SHRINK of its
# parent's; after ALLOWANCE generations in a row that did not (DEEP_ALLOWANCE on DEEP_PATHS) the lineage ends: only
# a P1 is still filed, and with none the section stamps with no successor.
SHRINK = 0.8
ALLOWANCE = 2
DEEP_ALLOWANCE = 4
LEVEL_LINE = re.compile(r"^\s+- (P[0-3]|redesign),")  # parser-allow: the level sub-bullet this script writes
ENDED = "**Lineage ended:**"
SORTED = "**Smart exit:**"
CAP_SORT_SECS = 90  # the judge's sort budget: inside the dispatcher's 150 s, so the unsorted fallback still files
REDESIGN = "redesign"
# Follow-ups converge (operator, 2026-12-23; the smart mechanics roadmap, "Review Follow-ups Converge"): a file has
# one open follow-up that takes the P2 and P3 findings of all its sections, up to FOLLOW_ROOM open items, so a review
# adds work to a section that is due anyway and not a section each time. From generation REPLACE_AT on, the follow-up
# replaces the mechanism.
FOLLOW_ROOM = 8
REPLACE_AT = 3
RELEASE = "**Release:**"


def _parent(lines, s, e, mask=None):
    """The first of a section's _parents: the one it was opened for; None for a root section."""
    return next(iter(_parents(lines, s, e, mask)), None)


def _parents(lines, s, e, mask=None):
    """[(section number, file or None)] of a section's `Spawned-by: section M (review)` lines, the file being the
    parent's sibling file when the follow-up was filed past the file's cap (`... (review) of [..](file.md#..)`).
    A shared follow-up has a line for each section whose findings it holds; a root section has none."""
    out = []
    mask = mask if mask is not None else todo_fence.scan_text("\n".join(lines)).mask
    for i in range(s, e):
        m = re.match(r"^>\s*\*\*Spawned-by:\*\*\s*(?:\u00a7|section\s*)0*(\d+)\s*\(review\)", lines[i])
        if not m or mask[i]:
            continue
        if not todo_fence.spawned_from_elsewhere(lines[i]):
            out.append((int(m.group(1)), None))
            continue
        link = re.search(r"\) of \[[^\]]*\]\(([^)#]+\.md)", lines[i])
        if link:
            out.append((int(m.group(1)), link.group(1)))
    return out


def _levels(lines, i, e):
    """The levels under the item at line i: its own, then any a later pass gave the same finding."""
    out = []
    for line in lines[i + 1:e]:
        if not re.match(r"^\s+\S", line):
            break
        m = LEVEL_LINE.match(line)
        if m:
            out.append(m.group(1))
    return out


def _blocking_items(lines, s, e, mask=None):
    """The blocking items of a follow-up section: those whose level sub-bullet is P1 or P2, and those with none
    (filed by hand, an owed pass), which count as blocking so the lineage is never ended on an undercount."""
    mask = mask if mask is not None else todo_fence.scan_text("\n".join(lines)).mask
    count = 0
    for i in range(s, e):
        if mask[i] or not re.match(r"^- \[[ x/]\] ", lines[i]):
            continue
        levels = _levels(lines, i, e)
        count += not levels or bool({"P1", "P2"} & set(levels))       # a redesign item is no finding
    return count


def generations(lines, n, load=None):
    """[(section, blocking count)] of the follow-up generations that lead to section n, oldest first (the root,
    which no review spawned, is not a generation: its findings are the first generation's items). `load(name)`
    gives a sibling file's lines, so a follow-up filed in the file its parent continues in keeps its ancestry;
    without it, or when the file cannot be read, the walk stops there (the lineage then files more, never less).
    A shared follow-up continues the lineage of every section it holds findings of: its longest line counts. Its own
    count is None: findings of several sections together say nothing about how one lineage shrinks."""
    files, done = {}, {}

    def scan(name, text):                      # once per file visited, not per ancestor
        mask = todo_fence.fence_scan(text).mask
        files[name] = (text, {j: (s, e) for j, s, e in _bounds(text, mask)}, mask)

    def line(name, k):
        if (name, k) in done:
            return done[(name, k)]
        done[(name, k)] = []                   # a section that names itself, directly or not, ends the walk
        if name not in files:
            try:
                scan(name, load(name) if load else [])
            except (OSError, ValueError):
                scan(name, [])
        text, bounds, mask = files[name]
        parents = _parents(text, *bounds[k], mask=mask) if k in bounds else []
        if parents:
            longest = max((line(name if f is None else f, m) for m, f in parents), key=len)
            count = None if len(parents) > 1 else _blocking_items(text, *bounds[k], mask=mask)
            done[(name, k)] = longest + [(k, count)]
        return done[(name, k)]

    scan(None, lines)
    return line(None, n)


def _replacement(lines, n, new, load):
    """The item that tells a follow-up of section n to replace the mechanism, once the lineage is in its generation
    REPLACE_AT; None before that, or when the findings already ask for a redesign."""
    line = [k for k, _c in generations(lines, n, load)] + ["the next"]
    if len(line) < REPLACE_AT or any(f[1] == REDESIGN for f in new):
        return None
    return (f"Redesign of: the mechanism the findings below share, in generation {len(line)} of its follow-ups",
            REDESIGN, "lineage", "", "", "Replace what keeps producing them, and send the design to a plan pass that "
            "opens with a `Redesign of:` line, before fixing any finding by itself")


def _open_count(lines, s, e):
    """The open work items of a section, its Commit item left out."""
    mask = todo_fence.scan_text("\n".join(lines)).mask
    return sum(1 for i in range(s, e) if not mask[i] and re.match(r"^- \[ \] (?!Commit:\s*[\"`])", lines[i]))


def _release(lines, s, e):
    return todo_fence.release_of(lines[s:e], todo_fence.scan_text("\n".join(lines)).mask[s:e])


def _needed_by(root, todo, n):
    """The sections of `todo` that its section n waits for or continues, directly or not and through any file, by the
    plan's own graph. A follow-up among them cannot take section n's findings, or each waits for the other. None when
    the graph cannot be read: the filing then joins nothing."""
    try:
        sections = _plan().load_sections(pathlib.Path(root))
    except Exception as exc:                          # fail-direction: a section of its own is always sound
        print(f"review_spawn: the dependency graph could not be read, so nothing is joined: {exc}", file=sys.stderr)
        return None
    at = {(s.path, s.n): s for s in sections.values()}
    out, ahead = set(), [at[(todo, n)]] if (todo, n) in at else []
    while ahead:
        s = ahead.pop()
        parents = [(s.spawned_path or s.path, s.spawned)] + [(s.path, k) for k in s.spawned_too]
        for nxt in [sections.get(d) for d in s.deps] + [at.get(p) for p in parents]:
            if nxt is not None and (nxt.path, nxt.n) not in out:
                out.add((nxt.path, nxt.n))
                ahead.append(nxt)
    return {k for path, k in out if path == todo}


@functools.lru_cache(maxsize=1)
def _plan():
    spec = importlib.util.spec_from_file_location("todo_plan", pathlib.Path(__file__).with_name("todo-plan.py"))
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


def _alone(findings, mode):
    """True for findings that are work of their own and never wait behind another section's: a P1, a parity gap, a
    redesign."""
    return mode == "gaps" or any(f[1] in ("P1", REDESIGN) for f in findings)


def _takes(lines, bounds, k, due, findings, mode, reviewed):
    """THE RULE for section k taking `findings` of a section due for release `due` beside another section's: they need no section of their
    own, neither does anything k holds (a P1, a redesign, or the gap a plan, completion or reconciliation pass named),
    k is due for the same release, its work has not begun, and no pass has read it (its review would begin again)."""
    s, e = next((s, e) for j, s, e in bounds if j == k)
    mask = todo_fence.scan_text("\n".join(lines)).mask
    table = _table(lines)
    begun = table is None or any(r.get("n") == k and r.get("status") in ("x", "/") for r in table[2])
    held = [m for i in range(s, e) if not mask[i] for m in [re.match(r"^\s+- (\w+), (\w+) pass", lines[i])] if m]
    return (not begun and not _alone(findings, mode)
            and not any(m.group(1) in ("P1", REDESIGN) or m.group(2) in GAP_KINDS for m in held)
            and _release(lines, s, e) == due and not reviewed(k))


def _room(lines, s, e, findings):
    """The findings section (s, e) does not hold yet when it has room for them, else None."""
    have = _unchecked(lines, [(s, e)])
    new = [f for f in findings if _lead(f).lower() not in have]
    return new if _open_count(lines, s, e) + len(new) <= FOLLOW_ROOM else None


def _own_follow_up(lines, bounds, follow, due, findings, mode, reviewed):
    """The open follow-up of a section due for release `due` that takes its findings: one it shares with another
    section only by _takes, and never one put off to a later release than the section itself."""
    return next(((k, s, e) for k, s, e in reversed(follow) if _room(lines, s, e, findings) is not None
                 and (_release(lines, s, e) == "1" or due != "1")
                 and (len(_parents(lines, s, e)) < 2 or _takes(lines, bounds, k, due, findings, mode, reviewed))), None)


def _shared_follow_up(lines, bounds, n, findings, mode, reviewed, needed):
    """The file's open follow-up of other sections that takes section n's findings: not started, with room, by _takes,
    and nothing section n waits for (`needed()`, asked only when there is one). None without one."""
    table = _table(lines)
    if table is None:
        return None
    due = _release(lines, *next((s, e) for k, s, e in bounds if k == n))
    waiting = {r.get("n") for r in table[2] if r.get("status") not in ("x", "/")}
    fit = [(k, s, e) for k, s, e in reversed(bounds)
           if k != n and k in waiting and _parents(lines, s, e) and _room(lines, s, e, findings) is not None
           and _takes(lines, bounds, k, due, findings, mode, reviewed) and not _stamped(lines, k, s, e)]
    never = needed() if fit else None
    return next((c for c in fit if never is not None and c[0] not in never), None)


def _join(lines, n, k):
    """Record in section k that it holds findings of section n too: a provenance line beside its own, which the
    stamp gate and a retry read, and section n in its row's dependencies."""
    s, e = next((s, e) for j, s, e in _bounds(lines) if j == k)
    mask = todo_fence.scan_text("\n".join(lines)).mask
    at = max(i for i in range(s, e) if not mask[i] and re.match(r"^>\s*\*\*Spawned-by:\*\*", lines[i]))
    lines.insert(at + 1, f"> **Spawned-by:** section {n} (review)")
    header, body, parsed = _table(lines)
    row, was = next((body[i], r) for i, r in enumerate(parsed) if r.get("n") == k)
    if any(d.get("target") == "self" and n in d.get("sections", []) for d in was.get("depends_on") or []):
        return
    cells = _cells(lines[row])
    c = next(c for c, name in enumerate(_cells(lines[header])) if "depend" in name.lower())
    cells[c] = f"\u00a7{n}, {cells[c]}" if cells[c].strip("- ") else f"\u00a7{n}"
    lines[row] = "| " + " | ".join(cells) + " |"


def sibling_loader(root, todo):
    """`load` for generations: a file beside `todo`, read from disk."""
    folder = (pathlib.Path(root) / todo).parent
    return lambda name: (folder / pathlib.Path(name).name).read_text(encoding="utf-8").splitlines()


def lineage_verdict(lines, n, findings, deep=False, load=None):
    """(findings to file, note) for a new follow-up generation of section n. The note is None while the lineage
    may grow; otherwise it records why it ended, and only the P1 findings are kept (a P1 always files). Owed
    passes are the stamp gate's own items, apart from findings."""
    counts = [c for _k, c in generations(lines, n, load)]
    counts.append(sum(1 for f in findings if f[1] in ("P1", "P2", "")))       # a redesign item is no finding
    streak = 0
    for prev, cur in zip(counts, counts[1:]):
        if prev is None or cur is None:
            continue                       # a shared generation neither shrinks nor grows its parents' lineages
        streak = streak + 1 if cur > SHRINK * prev else 0
    allowance = DEEP_ALLOWANCE if deep else ALLOWANCE
    if streak <= allowance:
        return findings, None
    kept = [f for f in findings if f[1] == "P1"]
    note = (f"{ENDED} generations {' > '.join('shared' if c is None else str(c) for c in counts)} blocking findings; {streak} in a row did not "
            f"shrink by {round((1 - SHRINK) * 100)}% (allowance {allowance}), so only P1 findings file "
            f"({len(kept)} of {len(findings)}).")
    return kept, note


def _heads(lines, mask=None):
    """[(index, classified heading or None)] for every `## ` boundary line outside a code fence or comment, by the
    shared rule (todo_fence.is_h2 / classify_heading), which a fenced `## 3.` never satisfies. `mask` is the
    file's fence mask when the caller already has it."""
    mask = mask if mask is not None else todo_fence.fence_scan(lines).mask
    return [(i, todo_fence.classify_heading(line)) for i, (line, masked) in enumerate(zip(lines, mask))
            if not masked and todo_fence.is_h2(line)]


def _bounds(lines, mask=None):
    """[(number, start, end)] of every numbered section, end exclusive at the next boundary heading."""
    heads = _heads(lines, mask)
    out = []
    for k, (i, head) in enumerate(heads):
        if head.kind == "ok":
            out.append((head.n, i, heads[k + 1][0] if k + 1 < len(heads) else len(lines)))
    return out


def _table(lines):
    """(header index, body row indexes, parsed rows) of the Implementation Order table. The rows are the graph
    builder's own parse (every layout the corpus uses), paired with the lines in order; None when they disagree."""
    heads = _heads(lines)
    k = next((k for k, (i, _h) in enumerate(heads) if todo_fence.is_order_heading(lines[i])), None)
    if k is None:
        return None
    start, stop = heads[k][0], heads[k + 1][0] if k + 1 < len(heads) else len(lines)
    idx = []
    for i in range(start + 1, stop):
        if lines[i].strip().startswith("|"):
            idx.append(i)
        elif idx:
            break
    body = [i for i in idx[1:] if not set(lines[i].strip()) <= set("|-: ")]
    parsed = graph_build.extract_implementation_order("\n".join(lines) + "\n")
    if not idx or len(parsed) != len(body):
        return None
    return idx[0], body, parsed


def _cells(line):
    return [c.strip() for c in line.strip().strip("|").split("|")]


# Why a follow-up holds open findings, by filing mode: (the row title's words, the body's).
WHY = {"cap": ("left at the review cap", "reached its review cap"),
       "stop": ("left when its review chain stopped", "stopped its review chain (the spiral detector)")}
WHY["reopen"] = WHY["stop"]


# A follow-up is named after the work it continues, never after a bare section number (operator, 2026-12-08:
# "Section 24's open findings" said nothing in the plan). A follow-up of a follow-up counts up.
FOLLOW_RE = re.compile(r"^Review follow-up(?: (?P<gen>\d+))?: (?P<base>.+)$")  # parser-allow: our own heading text


def follow_up_title(parent_title):
    """The heading text of a follow-up of the section titled `parent_title`."""
    m = FOLLOW_RE.match(parent_title.strip())
    if m:
        return f"Review follow-up {int(m.group('gen') or 1) + 1}: {m.group('base')}"
    return f"Review follow-up: {parent_title.strip()}"


def _new_row(lines, table, n, number, count, mode="cap", parent_title=""):
    """The follow-up's row in the parent row's shape, by the header's column names; checked by re-parsing."""
    header, body, parsed = table
    names = [c.lower() for c in _cells(lines[header])]
    pos = next((k for k, r in enumerate(parsed) if r.get("n") == n), len(parsed) - 1)
    cells = _cells(lines[body[pos]])
    if len(cells) != len(names):
        raise FileError("the Implementation Order row of section %d does not match its header" % n)
    title = f"{follow_up_title(parent_title or f'Section {n}')} -- {count} {WHY.get(mode, WHY['cap'])[0]}"
    orders = [int(c) for i in body for c in [_cells(lines[i])[k] for k, nm in enumerate(names)
                                             if nm in ("order", "step")][:1] if c.isdigit()]
    for k, nm in enumerate(names):
        if nm in ("order", "step"):
            cells[k] = str(max(orders, default=number - 1) + 1)
        elif nm == "status":
            cells[k] = "[ ]"
        elif "depend" in nm:
            cells[k] = f"§{n}"
        elif nm in ("§", "sec", "section") and re.fullmatch(r"§\s*\d+", cells[k] or ""):  # parser-allow: a §N cell
            cells[k] = f"§{number}"
        elif nm in ("deliverable", "section", "title"):
            cells[k] = (f"§{number} {title}" if cells[k].startswith(f"§{n} ") else title)
    row = "| " + " | ".join(cells) + " |"
    probe = lines[:body[-1] + 1] + [row] + lines[body[-1] + 1:]
    got = {r.get("n"): r for r in graph_build.extract_implementation_order("\n".join(probe) + "\n")}
    if number not in got:
        # A layout whose section number is its Order/Step: the new row's step is the section number.
        for k, nm in enumerate(names):
            if nm in ("order", "step"):
                cells[k] = str(number)
        row = "| " + " | ".join(cells) + " |"
        probe = lines[:body[-1] + 1] + [row] + lines[body[-1] + 1:]
        got = {r.get("n"): r for r in graph_build.extract_implementation_order("\n".join(probe) + "\n")}
    if number not in got or got[number].get("status") in ("x", "/"):
        raise FileError("the Implementation Order table cannot hold a row for section %d" % number)
    return body[-1] + 1, row


@functools.lru_cache(maxsize=1)
def _orphans():
    spec = importlib.util.spec_from_file_location("todo_orphan_check", HERE / "todo-orphan-check.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod, mod._triage(HERE.parent)


def _stamped(lines, n, start, end):
    """True when an open item in section n is an orphan by lint Check 23's own rule (todo-orphan-check.py)."""
    mod, tri = _orphans()
    probe = lines[:end] + ["- [ ] review_spawn probe", ""] + lines[end:]
    with tempfile.TemporaryDirectory(prefix="review-spawn-") as tmp:
        path = pathlib.Path(tmp) / "TODO-probe.md"
        path.write_text("\n".join(probe) + "\n", encoding="utf-8")
        return any(sec == n for sec, _head, _items in mod.scan_file(path, tri))


def _insert_items(lines, start, end, items):
    """Append item lines at the end of a section body, before its closing rule and trailing blank lines, after
    everything the section already holds. Rounds 4 to 7 of the review of this script each found another way an
    insertion point after "the last item" misread a section (a fenced example, its continuation, a blank line,
    mixed indentation); appending at the end has no such point to misread. The text before `end` that is not blank
    or a rule ends at a line outside any open fence, so the appended items are never fenced."""
    at = end
    while at - 1 > start and not lines[at - 1].strip():
        at -= 1
    if at - 1 > start and lines[at - 1].rstrip(" \t") == "---":   # the section's own rule, never an indented one
        at -= 1
        while at - 1 > start and not lines[at - 1].strip():
            at -= 1
    lines[at:at] = [""] + items


def _whole_fences(lines, name):
    """Refuse a document with a fence or comment left open: a finding appended after it would be hidden inside an
    example, where neither the stamp gate nor a retry's de-duplication sees it."""
    why = todo_fence.scan_text("\n".join(lines)).unclosed_reason()
    if why:
        raise FileError(f"{name} has {why}; close it, then file again")


def _items(lines, ranges):
    """The leads of every item, ticked or not, in `ranges`, fenced examples left out: what the stamp gate counts
    as a filed stop finding (section_commit_gate._stop_filing_issue)."""
    mask = todo_fence.scan_text("\n".join(lines)).mask
    return {_clip(re.sub(r"^\s*- \[[ x/]\] ", "", lines[i]).strip(), LEAD_CAP).lower()
            for s, e in ranges for i in range(s, e) if not mask[i] and re.match(r"^\s*- \[[ x/]\] ", lines[i])}


def _unchecked(lines, ranges):
    """The leads of the open items in `ranges`, fenced examples left out (the stamp gate's own reading)."""
    mask = todo_fence.scan_text("\n".join(lines)).mask
    return {_clip(m.group(1), LEAD_CAP).lower() for s, e in ranges for i in range(s, e) if not mask[i]
            for m in [OPEN_ITEM.match(lines[i])] if m}


def _place(loc):
    """The file a finding's place names, without its lines, which move from pass to pass."""
    return re.sub(r"(:[\d,\s-]+)+$", "", loc or "").strip()


def _places(loc):
    """{file: the place as written} for a finding's comma-joined places; a bare line number belongs to the one before."""
    out = {}
    for part in re.split(r",\s+(?=[^\s,]*[^\d\s,-])", loc or ""):
        if _place(part):
            out.setdefault(_place(part), part.strip())
    return out


def _note_again(lines, ranges, findings):
    """A finding whose title an open item already has is that item, for the stamp gate too. What the item does not
    say yet goes under it: another file, or a higher level. An item with no level counts as blocking
    (_blocking_items), so only a P1 is higher than it. True when a line was added."""
    mask = todo_fence.scan_text("\n".join(lines)).mask
    notes = []
    for f in findings:
        for s, e in ranges:
            i = next((i for i in range(s, e) if not mask[i] and (m := OPEN_ITEM.match(lines[i]))
                      and _clip(m.group(1), LEAD_CAP).lower() == _lead(f).lower()), None)
            if i is None:
                continue
            j = i + 1
            while j < e and re.match(r"^\s+\S", lines[j]):
                j += 1
            said = [m.group(1) for b in lines[i + 1:j] for m in [re.match(r"^\s+- \w+, .*`([^`]+)`\s*$", b)] if m]
            known = {place for loc in said for place in _places(loc)}
            rank = min((LEVEL_RANK.get(p, 0) for p in _levels(lines, i, e)), default=LEVEL_RANK["P2"])
            if set(_places(f[4])) - known or LEVEL_RANK.get(f[1], 9) < rank:
                notes.append((j, _item(f)[1]))
            break
    for j, note in sorted(set(notes), reverse=True):
        lines.insert(j, note)
    return bool(notes)


class _Rejoin(Exception):
    """The open continuation follow-up a filing joined was closed under the successor's lock (file_findings
    decides again)."""


class _Locked:
    """One filer at a time per TODO file: the read, the section number it allocates and the write happen under
    an exclusive lock keyed by the file's real path, so two dispatchers filing for different sections of one TODO
    never write over each other (round 2 of the review of this script)."""

    def __init__(self, path):
        # In the checkout's own git directory, never TMPDIR: two filers with different temporary directories
        # must take the same lock (round 3 of the review of this script).
        key = hashlib.sha256(str(path.resolve()).encode()).hexdigest()[:24]
        r = subprocess.run(["git", "-C", str(path.parent), "rev-parse", "--absolute-git-dir"], capture_output=True,
                           text=True, timeout=30)  # deadline: one local rev-parse
        if r.returncode != 0 or not r.stdout.strip():
            raise FileError(f"{path} is not in a git checkout, so no lock can serialize its filings")
        self.lock = pathlib.Path(r.stdout.strip()) / f"review-spawn-{key}.lock"

    def __enter__(self):
        self.fd = os.open(self.lock, os.O_CREAT | os.O_RDWR, 0o600)
        fcntl.flock(self.fd, fcntl.LOCK_EX)     # deadline: held only for one read-modify-write, no wait inside
        return self

    def __exit__(self, *exc):
        os.close(self.fd)


@functools.lru_cache(maxsize=1)
def _tables():
    spec = importlib.util.spec_from_file_location("format_md_tables", HERE / "format-md-tables.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _publish(path, before, lines):
    """Replace the TODO atomically (todo_fence.replace_atomically: temp file, fsync, rename), and only if nobody
    else edited it since it was read. Its tables are aligned first (format-md-tables.py), so the row a filing
    adds passes lint Check 17 as written."""
    lines = _tables().align_lines(lines)
    try:
        todo_fence.replace_atomically(path, "\n".join(lines) + "\n", before)
    except OSError as exc:
        raise FileError(f"{path.name} changed while the findings were being filed, or could not be written ({exc}); "
                        "dispatch the filing again") from exc


def _sync(root):
    """Re-sync the implementation plan; raises FileError (exit 3) with the planner's own reason on failure.
    Run on every filing, also one that found every item already filed, so a retry repairs a stale plan."""
    plan = pathlib.Path(root) / "scripts" / "todo-plan.py"
    if not plan.is_file():
        raise FileError(f"the TODO holds the findings but the planner {plan} is missing, so the plan was not synced", 3)
    # deadline: 300 s, the planner's own graph build is bounded inside it
    r = subprocess.run([sys.executable, str(plan), "--sync"], cwd=root, capture_output=True, text=True, timeout=300)
    if r.returncode != 0:
        tail = " | ".join((r.stderr or r.stdout).strip().splitlines()[-3:])
        raise FileError(f"the TODO holds the findings but the plan sync failed (run todo-plan.py --sync): {tail}", 3)


def _follow_up_body(number, n, provenance, parent_name, design, new, items, mode="cap", parent_title="", release=""):
    body = [f"## {number}. {follow_up_title(parent_title or f'Section {n}')}", "", f"> **Spawned-by:** {provenance}", ""]
    if design:
        body += [design, ""]
    if release:
        body += [release, ""]
    body += [f"> **User impact:** {_clip(new[0][0], 300)}, and the other findings below, stay in the shipped "
             "code until this section lands.", "",
             f"{parent_name} {WHY.get(mode, WHY['cap'])[1]} with these findings open. Filed by "
             "`scripts/review_spawn.py`; fix them as one change, not case by case.", ""]
    return body + items + ["", "---", ""]


def _slug(title):
    """GitHub's heading anchor, the rule the repository's link checker uses (todo-graph validate.py
    _slugify_heading): lowercase, drop all but word characters, spaces and hyphens, each space a hyphen."""
    return re.sub(r"[^\w\s-]", "", title.strip().lower(), flags=re.UNICODE).replace(" ", "-")


def _provenance(n, todo, parent_title):
    """The Spawned-by line of a follow-up filed in the file `todo` continues in: names the parent file and links it."""
    name = os.path.basename(todo)
    return f"section {n} (review) of [{name[:-3]} section {n}]({name}#{_slug(f'{n}. {parent_title}')})"


def _spawned_here(lines, n, todo, open_only=True):
    """[(number, start, end)] of the open sections (every section, without `open_only`) of a continuation file
    spawned by section n of `todo`; a provenance line inside a code fence is an example and never counts."""
    spawn = re.compile(SPAWNED % n)
    link = f"]({os.path.basename(todo)}"
    mask = todo_fence.scan_text("\n".join(lines)).mask
    return [(k, s, e) for k, s, e in _bounds(lines)
            if any(spawn.match(lines[i]) and link in lines[i] and not mask[i] for i in range(s, e))
            and not (open_only and _stamped(lines, k, s, e))]


def _continued_items(path, todo, text, n):
    """The leads of every item, in any state, of the sections of `todo`'s continuation files that its section n
    spawned: where the stamp also looks for a filed stop finding."""
    out = set()
    for cp, _t, _l, ok in _successors(path, todo, text):
        if ok:
            lines = cp.read_text(encoding="utf-8").splitlines()
            out |= _items(lines, [(s, e) for _k, s, e in _spawned_here(lines, n, todo, open_only=False)])
    return out


def _successors(path, todo, text):
    """[(path, title, linked, exists)] of the files `todo` continues in, as its pointer lines declare them."""
    return [(path.parent / os.path.basename(c), title, linked, (path.parent / os.path.basename(c)).is_file())
            for c, title, linked in todo_fence.successors(text, todo)]


def _continued_follow_up(path, todo, text, n):
    """True when a file `todo` continues in holds an open follow-up of its section n."""
    return any(ok and _spawned_here(cp.read_text(encoding="utf-8").splitlines(), n, todo)
               for cp, _t, _l, ok in _successors(path, todo, text))


def _front(text):
    lines = text.splitlines()
    meta = {}
    if lines and lines[0] == "---" and "---" in lines[1:]:
        for line in lines[1:lines.index("---", 1)]:
            if ":" in line and not line.startswith(" "):
                key, val = line.split(":", 1)
                meta[key.strip()] = val.strip()
    return meta


def _title_of(target, declared):
    """`TODO-NN -- <declared subject>` for a successor declared by name; the declared title as is when it already
    carries its TODO number."""
    num = re.match(r"TODO-(\d+)-", target.name).group(1)
    subject = re.sub(r"^TODO-\d+\s*--\s*", "", declared).strip() or target.stem.split("-", 2)[-1].replace("-", " ")
    return f"TODO-{num} -- {subject}"


def _skeleton(path, todo, text, target, title):
    """The skeleton of successor `target`: front matter and Implementation Order header in the parent's shape."""
    meta = _front(text)
    lines = text.splitlines()
    table = _table(lines)
    if table is None:
        raise FileError(f"{todo}'s Implementation Order table could not be read, so its successor has no header")
    parent_name = os.path.basename(todo)
    parent_title = meta.get("title", "").strip('"') or parent_name
    return ["---", f"schema_version: {meta.get('schema_version', '1')}",
            f"id: {re.sub(r'^TODO-[0-9]+-', '', target.stem)}",
            f"domain: {meta.get('domain', path.parent.name)}", "status: active", f'title: "{title}"', "---", "",
            f"# {title}", "",
            f"> **Goal:** The work that continues [{parent_title}]({parent_name}) past its {HARD_CAP}-section cap "
            "(CLAUDE.md, the section limits). A section filed from it names the section it continues in its "
            "Spawned-by line.", "",
            "## Inputs", "", f"- [{parent_name}]({parent_name}) -- the full file this one continues", "",
            "## Implementation Order", "", lines[table[0]], lines[table[0] + 1], ""]


def _docs_page(root, todo):
    """The docs page whose `covers=` list starts with `todo` (else the first that names it), or None."""
    first = None
    for page in sorted(pathlib.Path(root, "docs").rglob("*.md")):
        try:
            head = page.read_text(encoding="utf-8").split("\n", 12)[:12]
        except OSError:
            continue
        for line in head:
            m = re.search(r"<!-- docs:.*?covers=(\S+)", line)  # parser-allow: this repo's own docs directive
            if m and todo in m.group(1).split(","):
                if m.group(1).split(",")[0] == todo:
                    return page
                first = first or page
    return first


def _wire(root, todo, path, dry_run):
    """Every existing file `todo` continues in is linked from `todo` and is on `todo`'s docs page (Check 30).
    Idempotent: a filing interrupted after the successor was written repairs both on its next run, even when it
    files nothing."""
    with _Locked(path):
        before = path.read_text(encoding="utf-8")
        lines = before.splitlines()
        changed = False
        for c, title, linked, i in todo_fence.successors(before, todo, with_line=True):
            cp = path.parent / os.path.basename(c)
            if cp.is_file() and not linked:
                lines[i] = f"{todo_fence.CONTINUED_PREFIX}[{_title_of(cp, title)}]({cp.name}) -- the sections past " \
                           f"this file's {HARD_CAP}-section cap"
                changed = True
        if changed and not dry_run:
            _publish(path, before, lines)
    conts = [os.path.relpath(cp, root) for cp, _t, _l, ok in _successors(path, todo, path.read_text(encoding="utf-8"))
             if ok]
    if not conts:
        return
    page = _docs_page(root, todo)
    if page is None:
        raise FileError(f"no docs page covers {todo}, so its successor would fail Check 30", 3)
    with _Locked(page):
        text = page.read_text(encoding="utf-8")
        m = re.search(r"(<!-- docs:.*?covers=)(\S+)", text)  # parser-allow: this repo's own docs directive
        have = m.group(2).split(",")
        missing = [c for c in conts if c not in have]
        if missing and not dry_run:
            todo_fence.replace_atomically(page, text[:m.start(2)] + ",".join(have + missing) + text[m.end(2):], text)


def _role(name, dnames):
    """A column's role by the graph parser's own header keys and precedence (todo-graph build.py IO_HEADER_KEYS_*),
    so a row is written in exactly the layout the parser will read it in."""
    k = name.lower().strip()
    if any(key == k or key in k for key in graph_build.IO_HEADER_KEYS_DELIVERABLE):
        return "deliverable"
    if any(key == k for key in graph_build.IO_HEADER_KEYS_SECTION):
        return "section"
    if any(key == k or key in k for key in graph_build.IO_HEADER_KEYS_DEPS):
        return "deps"
    if any(key == k or key in k for key in graph_build.IO_HEADER_KEYS_STATUS):
        return "status"
    if any(key == k for key in graph_build.IO_HEADER_KEYS_ORDER):
        return "order"
    return None


def _template_row(lines, table, n, number, count, dest, todo, mode="cap", parent_title=""):
    """Section `number`'s row in the successor `dest`, written column by column in `dest`'s own layout by the graph
    parser's roles: its order, an open status, a dependency on section n of `todo` across the file boundary
    (`TODO-NN section`), and its title (with `section number` where the layout carries the number in the title
    column). Other columns take the parent row's value for the same header. The inserted row is reparsed and must
    read back as exactly that before it is accepted."""
    header, body, parsed = table
    pnames = [c.lower() for c in _cells(lines[header])]
    pos = next((k for k, r in enumerate(parsed) if r.get("n") == n), len(parsed) - 1)
    parent = dict(zip(pnames, _cells(lines[body[pos]])))
    dt = _table(dest)
    if dt is None:
        raise FileError("the successor's Implementation Order table could not be read")
    dnames = _cells(dest[dt[0]])
    roles = [_role(c, dnames) for c in dnames]
    if "deps" not in roles or "status" not in roles:
        raise FileError("the successor's Implementation Order table has no Depends or Status column, so it cannot "
                        f"hold a follow-up that waits on {os.path.basename(todo)} section {n}", 4)
    title = f"{follow_up_title(parent_title or f'Section {n}')} -- {count} {WHY.get(mode, WHY['cap'])[0]}"
    short = re.match(r"(TODO-\d+)-", os.path.basename(todo)).group(1)
    cells = []
    for name, role in zip(dnames, roles):
        if role == "order":
            cells.append(str(number))
        elif role == "status":
            cells.append("[ ]")
        elif role == "deps":
            cells.append(f"{short} \u00a7{n}")
        elif role == "section":
            cells.append(f"\u00a7{number}" if "deliverable" in roles else f"\u00a7{number} {title}")
        elif role == "deliverable":
            cells.append(title if "section" in roles or any(c.strip().lower() in ("\u00a7", "sec") for c in dnames)
                         else f"\u00a7{number} {title}")
        elif name.strip().lower() in ("\u00a7", "sec"):
            cells.append(f"\u00a7{number}")              # a display column of the section number: this file's
        else:
            cells.append(parent.get(name.lower(), ""))
    row = "| " + " | ".join(cells) + " |"
    at = (dt[1][-1] if dt[1] else dt[0] + 1) + 1
    probe = dest[:at] + [row] + dest[at:]
    got = {r.get("n"): r for r in graph_build.extract_implementation_order("\n".join(probe) + "\n")}
    r = got.get(number) or {}
    deps = r.get("depends_on") or []
    shown = [c for c, nm in zip(cells, dnames) if nm.strip().lower() in ("\u00a7", "sec")]
    ok = (title in str(r.get("deliverable") or "") and deps == [{"target": short, "sections": [n]}]
          and str(r.get("status") or "").strip() == "" and all(c == f"\u00a7{number}" for c in shown))
    if not ok:
        raise FileError("the successor's Implementation Order table cannot hold an open row for section %d that "
                        "depends on %s section %d" % (number, short, n))
    return at, row


def _next_in(text):
    """The number the next section of a TODO's text takes: above every heading and every moved number."""
    return max([k for k, _, _ in _bounds(text.splitlines())] + list(todo_fence.reserved_numbers(text)), default=0) + 1


def _next_number(domain):
    taken = {int(m.group(1)) for f in domain.glob("TODO-*.md") for m in [re.match(r"TODO-(\d+)-", f.name)] if m}
    return next((k for k in range(max(taken, default=0) + 1, HARD_CAP + 1)), None) or \
        next((k for k in range(1, HARD_CAP + 1) if k not in taken), None)


def _note_continued(path, todo, text, n, findings, dry_run):
    """_note_again for section n's open items in the files `todo` continues in, each under its own lock."""
    for cp, _t, _l, ok in _successors(path, todo, text) if findings else ():
        if ok:
            with _Locked(cp):
                before = cp.read_text(encoding="utf-8")
                lines = before.splitlines()
                if _note_again(lines, [(s, e) for _k, s, e in _spawned_here(lines, n, todo)], findings) and not dry_run:
                    _publish(cp, before, lines)


def _overflow(root, path, todo, before, lines, n, parent_title, design, new, dry_run, mode="cap", joined=False,
              manifest=None):
    """File section n's findings in the file `todo` continues in: the one holding an open follow-up of section n,
    else the first declared successor with room (created at its declared name when it does not exist yet). A full
    file with no declared successor is refused (exit 4): the successor is named by a person or writer with a
    proper subject name, never invented here."""
    due = _release(lines, *next((s, e) for k, s, e in _bounds(lines) if k == n))
    succ = _successors(path, todo, before)
    target = next((cp for cp, _t, _l, ok in succ
                   if ok and _spawned_here(cp.read_text(encoding="utf-8").splitlines(), n, todo)), None)
    title = ""
    if target is None and joined:
        raise _Rejoin()                              # the child this filing counted as joined closed meanwhile
    if target is None:
        for cp, declared, _l, ok in succ:
            # The same next number the locked allocation computes: headings and moved (reserved) numbers alike.
            if not ok or _next_in(cp.read_text(encoding="utf-8")) <= HARD_CAP:
                target, title = cp, declared
                break
    if target is None:
        num = _next_number(path.parent)
        raise FileError(f"{todo} holds {HARD_CAP} sections and declares no successor with room: add "
                        f"`{todo_fence.CONTINUED_PREFIX}TODO-{f'{num:02d}' if num else 'NN'}-<subject>.md (<Subject>)` before its first "
                        "section, naming the subject of the work that continues it, then file again", 4)
    rel = os.path.relpath(target, root)
    number_id = int(target.name.split("-", 2)[1])
    # One filer per domain TODO number at a time: two full parents may declare successors that share a number, or
    # the same successor; under this lock and the target's, whether the file exists is decided afresh. The number
    # is compared as an integer, so `TODO-2-` and `TODO-02-` are one number.
    with _Locked(target.parent / f".todo-number-{number_id}"), _Locked(target):
        created = not target.is_file()
        clash = [f.name for f in target.parent.glob("TODO-*.md") if f != target
                 and (m := re.match(r"TODO-(\d+)-", f.name)) and int(m.group(1)) == number_id]
        if clash:
            raise FileError(f"the declared successor {target.name} reuses the number of {clash[0]}; declare a free "
                            "number", 4)
        if created:
            title = _title_of(target, title)
            clines = _skeleton(path, todo, before, target, title)
            cbefore = None
        else:
            cbefore = target.read_text(encoding="utf-8")
            clines = cbefore.splitlines()
            _whole_fences(clines, rel)
        wait = _spawned_here(clines, n, todo)
        ranges = [(s, e) for _k, s, e in wait]
        have = _unchecked(clines, ranges)
        noted = _note_again(clines, ranges, [f for f in new if _lead(f).lower() in have])
        new = [f for f in new if _lead(f).lower() not in have]
        if not new:
            if noted and not dry_run:
                _publish(target, cbefore, clines)
            return "nothing to file: every finding is already an open item"
        items = [x for f in new for x in _item(f)]
        wait = _spawned_here(clines, n, todo)
        into = _own_follow_up(clines, _bounds(clines), wait, due, new, mode, _reviewed(manifest, rel))
        if wait and _next_in("\n".join(clines)) > HARD_CAP:
            into = into or wait[-1]                  # a full file: past its room is better than not filed
        if into:
            k, s, e = into
            _insert_items(clines, s, e, items)
            where = f"section {k} of {rel} (section {n}'s open follow-up)"
        elif joined and not wait:
            raise _Rejoin()                          # the child this filing counted as joined closed meanwhile
        else:
            bounds = _bounds(clines)
            number = _next_in("\n".join(clines))
            if number > HARD_CAP:                     # filled by another filer since it was chosen
                raise FileError(f"{rel} filled up while this filing waited; declare the next successor and file "
                                "again", 4)
            ptable = _table(lines)
            if ptable is None:
                raise FileError(f"{todo}'s Implementation Order table could not be read, so the follow-up has no row")
            at, row = _template_row(lines, ptable, n, number, len(new), clines, todo, mode, parent_title)
            clines.insert(at, row)
            swap = _replacement(lines, n, new, sibling_loader(root, todo))
            items = (_item(swap) if swap else []) + items
            body = _follow_up_body(number, n, _provenance(n, todo, parent_title),
                                   f"Section {n} of [{os.path.basename(todo)[:-3]}]({os.path.basename(todo)}) "
                                   f"({parent_title})", design, new, items, mode, parent_title,
                                   _release_line(lines, n))
            bounds = _bounds(clines)
            end = bounds[-1][2] if bounds else len(clines)
            clines[end:end] = ([""] if end and clines[end - 1].strip() else []) + body
            where = f"new section {number} of {rel} (Spawned-by: section {n} of {todo})"
        if dry_run:
            return f"would file {len(new)} finding(s) in {where}"
        if created:
            # Rendered and synced in a sibling first, then linked into place (link never overwrites): an interrupted
            # filing leaves no partial successor for the next one to trip on, only a stray temporary file.
            tmp = target.with_name(f".{target.name}.{os.getpid()}.tmp")
            with open(tmp, "w", encoding="utf-8") as fh:
                fh.write("\n".join(_tables().align_lines(clines)) + "\n")
                fh.flush()
                os.fsync(fh.fileno())
            try:
                os.link(tmp, target)
            finally:
                os.unlink(tmp)
        else:
            _publish(target, cbefore, clines)
    return f"filed {len(new)} finding(s) in {where}"


def _release_line(lines, n):
    """The Release line of the follow-up that continues section n: n's own, or `1` when n has none (it shipped
    before the line existed), the reading `_release` gives it."""
    s, e = next((s, e) for k, s, e in _bounds(lines) if k == n)
    return f"{RELEASE} {_release(lines, s, e)}"


def section_parent(root, todo, section):
    """The section number that spawned `section` by review (its Spawned-by line, in this file or the one it
    continues), None for a root section."""
    lines = (pathlib.Path(root) / todo).read_text(encoding="utf-8").splitlines()
    own = next(((s, e) for k, s, e in _bounds(lines) if k == int(section)), None)
    parent = _parent(lines, *own) if own else None
    return parent[0] if parent else None


def note_section(root, todo, section, note, dry_run=False):
    """Record `note` (a decision line) in the section once, under the filer's lock."""
    path = pathlib.Path(root) / todo
    with _Locked(path):
        before = path.read_text(encoding="utf-8")
        lines = before.splitlines()
        _whole_fences(lines, todo)
        own = next(((s, e) for k, s, e in _bounds(lines) if k == int(section)), None)
        if own is None:
            raise FileError(f"section {section} is not in {todo}")
        if any(b == note for b in lines[own[0]:own[1]]):
            return
        _insert_items(lines, own[0], own[1], [note])
        if not dry_run:
            _publish(path, before, lines)


def _reviewed(manifest, todo):
    """`reviewed(k)`: a pass of the manifest has read section k of `todo`."""
    path = pathlib.Path(manifest)
    return lambda k: path.exists() and bool(_receipts(path, todo, k))


def file_findings(root, todo, section, findings, mode, dry_run=False, deep=False, manifest=None):
    """File `findings` for section `section` of `todo`; `deep` is the section's tier (DEEP_PATHS), which gives a
    follow-up lineage its longer allowance, and `manifest` the receipts that say which section a pass has read."""
    path = pathlib.Path(root) / todo
    manifest = manifest or pathlib.Path(root) / ".claude/overnight/reviews/manifest.jsonl"
    for attempt in range(3):
        try:
            with _Locked(path):
                msg = _file_locked(root, path, todo, section, findings, mode, dry_run, manifest, deep)
            break
        except _Rejoin:
            # The open follow-up this filing joined in a continuation closed before the successor's lock was
            # taken: decide again from the files as they are now (the lineage verdict then runs).
            if attempt == 2:
                raise FileError(f"section {section}'s follow-up in the continuation kept changing while this "
                                "filing waited; file again")
    if not dry_run:
        _wire(root, todo, path, dry_run)      # after the filer's lock: _wire takes the parent's and the page's own
        _sync(root)
    return msg


def _file_locked(root, path, todo, section, findings, mode, dry_run, manifest, deep=False):
    before = path.read_text(encoding="utf-8")
    lines = before.splitlines()
    _whole_fences(lines, todo)
    n = int(section)
    bounds = _bounds(lines)
    own = next(((s, e) for k, s, e in bounds if k == n), None)
    if own is None:
        raise FileError(f"section {n} is not in {todo}")
    # A provenance line naming another file belongs to that file's numbering (a successor file's section spawned
    # by its parent's section n), never to this file's own section n; one inside a fence is an example (_parents).
    follow = [(k, s, e) for k, s, e in bounds if (n, None) in _parents(lines, s, e) and not _stamped(lines, k, s, e)]
    into_section = mode in ("gaps", "reopen") and not _stamped(lines, n, *own)
    # A finding is filed only where an unchecked item with its title already waits: at the cap, in an open
    # follow-up (a parent item, ticked or not, does not hold what the follow-up owes); for gaps, there too or in
    # the section itself.
    ranges = [(s, e) for _, s, e in follow] + ([own] if into_section else [])
    if mode in ("stop", "reopen"):
        # A stop finding counts as filed the way the stamp counts it: an item in any state, in the section or in
        # any section it spawned, so a retry or a later stop never reopens a finding the writer already ticked.
        spawned = [(s, e) for _k, s, e in bounds if (n, None) in _parents(lines, s, e)]
        have = _items(lines, spawned + [own])
        there = _continued_items(path, todo, before, n) - have
        _note_continued(path, todo, before, n, [f for f in findings if _lead(f).lower() in there], dry_run)
        have |= there
    else:
        have = _unchecked(lines, ranges)
    new = [f for f in findings if _lead(f).lower() not in have]
    # A lifted stop filed into the section itself, so a later stop looks for the open item there too.
    noted = _note_again(lines, ranges if own in ranges or mode != "stop" else ranges + [own],
                        [f for f in findings if _lead(f).lower() in have])
    if not new:
        if noted and not dry_run:
            _publish(path, before, lines)
        return "nothing to file: every finding is already an open item"
    if noted:                                      # the notes moved every later line down
        bounds = _bounds(lines)
        own = next((s, e) for k, s, e in bounds if k == n)
        follow = [(k, s, e) for k, s, e in bounds if k in {f[0] for f in follow}]
    recorded = any(b.startswith(ENDED) for b in lines[own[0]:own[1]])
    # One read of the continuation decides both whether this filing joins an open follow-up there (no new
    # generation) and where it goes; the successor's lock rechecks it (_overflow raises _Rejoin).
    continued = not follow and not into_section and _continued_follow_up(path, todo, before, n)
    joined = continued
    if not into_section and recorded:
        # The lineage already ended here: any filing past the section (a cap, a stop, or gaps of a stamped
        # section) adds only what the end keeps (a P1), wherever its terminal follow-up is or whether there is
        # one, and never recounts the streak.
        new = [f for f in new if f[1] == "P1"]
        if not new:
            if noted and not dry_run:
                _publish(path, before, lines)
            return f"nothing filed: the lineage of section {n} ended, so only a P1 is still filed"
    elif not follow and not into_section and not joined:
        # A new follow-up is a new generation of the lineage, whichever filing creates it (a cap, a stop, or gaps
        # of a stamped section); joining an open one is not, in this file or a continuation (a stop and a cap
        # filing into the same child are one generation).
        new, ended = lineage_verdict(lines, n, new, deep, sibling_loader(root, todo))
        if ended is not None:
            if not any(b.startswith(ENDED) for b in lines[own[0]:own[1]]):
                _insert_items(lines, own[0], own[1], [ended])
                noted = True
                bounds = _bounds(lines)            # the note moved every later section down
                own = next((s, e) for k, s, e in bounds if k == n)
            if not new:
                if not dry_run:
                    _publish(path, before, lines)
                return f"nothing filed: the lineage of section {n} ended ({ended[len(ENDED):].strip()})"
    items = [x for f in new for x in _item(f)]
    parent_title = lines[own[0]][len(f"## {n}. "):].strip()
    design = next((b for b in lines[own[0]:own[1]] if b.startswith("**Design:**")), "")
    # Section n's own follow-up takes them while it has room, else the file's; a third generation is asked to replace
    # its own mechanism, which no section holding another section's findings can be.
    reviewed = _reviewed(manifest, todo)
    into = _own_follow_up(lines, bounds, follow, _release(lines, *own), new, mode, reviewed)
    shared = None
    if not follow and not into_section and not continued and not _replacement(lines, n, new, sibling_loader(root, todo)):
        shared = _shared_follow_up(lines, bounds, n, new, mode, reviewed, lambda: _needed_by(root, todo, n))
    if into_section:
        _insert_items(lines, own[0], own[1], items)
        where = f"section {n}"
    elif shared:
        k, s, e = shared
        add = _room(lines, s, e, new)
        if add:
            _insert_items(lines, s, e, [x for f in add for x in _item(f)])
        _note_again(lines, [(s, e)], [f for f in new if f not in add])
        _join(lines, n, k)
        where = f"section {k} (the file's open follow-up)"
    elif not into and (max([k for k, _, _ in bounds] + list(todo_fence.reserved_numbers(before))) + 1 > HARD_CAP
                         or continued):
        # The file is full, or a follow-up of this section already waits in the file it continues in.
        msg = _overflow(root, path, todo, before, lines, n, parent_title, design, new, dry_run, mode, joined, manifest)
        if noted and not dry_run:
            _publish(path, before, lines)          # the lineage note stays with the section that ended it
        return msg
    elif into:
        k, s, e = into
        _insert_items(lines, s, e, items)
        where = f"section {k} (section {n}'s open follow-up)"
    else:
        number = max([k for k, _, _ in bounds] + list(todo_fence.reserved_numbers(before))) + 1
        table = _table(lines)
        if table is None:
            raise FileError(f"{todo}'s Implementation Order table could not be read, so the follow-up would have no row")
        row_at, row = _new_row(lines, table, n, number, len(new), mode, parent_title)
        swap = _replacement(lines, n, new, sibling_loader(root, todo))
        items = (_item(swap) if swap else []) + items
        body = _follow_up_body(number, n, f"section {n} (review)", f"Section {n} ({parent_title})", design, new, items,
                               mode, parent_title, _release_line(lines, n))
        last_end = bounds[-1][2]
        lines[last_end:last_end] = body
        lines.insert(row_at, row)                 # the table is above every section body, so row_at is unmoved
        where = f"new section {number} (Spawned-by: section {n})"
    if not dry_run:
        _publish(path, before, lines)
    return f"filed {len(new)} finding(s) in {where} of {todo}"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("todo")
    ap.add_argument("section")
    ap.add_argument("--manifest", required=True)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--cap", action="store_true", help="the section's review cap is spent: file open P1/P2 in a follow-up")
    mode.add_argument("--stop", action="store_true",
                      help="the spiral detector stopped the chain: file what its stops oblige (outside findings "
                           "always, mechanism findings too: a redesign lifts only the round loop)")
    mode.add_argument("--gaps", choices=GAP_KINDS, help="file what this plan/completion/reconciliation pass found")
    ap.add_argument("--transcript", help="with --gaps: the pass's own transcript")
    ap.add_argument("--head", default="", help="with --gaps: the candidate the pass read")
    ap.add_argument("--root", default=".")
    ap.add_argument("--at-stop", action="store_true",
                    help="with --stop: the dispatcher files as the stop is raised; the newest stop's mechanism "
                         "findings wait for the writer's exit")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    if a.gaps and not a.transcript:
        ap.error("--gaps needs --transcript")
    try:
        if a.stop:
            # A redesign reopened the section, so a lifted stop's findings are items of the section itself, ticked
            # as the redesign fixes them; a holding stop's go to the follow-up the stamp needs.
            msgs = []
            reopened = stop_findings(a.manifest, a.todo, a.section, a.root, at_stop=a.at_stop, lifted=True)
            if reopened:
                msgs.append(file_findings(a.root, a.todo, a.section, reopened, "reopen", a.dry_run, manifest=a.manifest))
            findings = stop_findings(a.manifest, a.todo, a.section, a.root, at_stop=a.at_stop, lifted=False)
            if findings or not msgs:
                deep = section_deep(a.root, a.manifest, a.todo, a.section) if findings else False
                msgs.append(file_findings(a.root, a.todo, a.section, findings, "stop", a.dry_run, deep, a.manifest)
                            if findings else "no open finding to file")
            print(f"review_spawn: {'; '.join(msgs)}")
            return 0
        elif a.cap:
            findings = cap_findings(a.manifest, a.todo, a.section)
            sorted_note = None
            if findings and smart_exit_recorded(a.root, a.todo, a.section, findings):
                print("review_spawn: the smart exit recorded for exactly this open set stands; nothing to file")
                return 0
            deep = section_deep(a.root, a.manifest, a.todo, a.section) if findings else False
            # A retry over a set already filed, or one the filer would not take, asks the judge nothing: its
            # answer cannot change the filing (performance pass of section 9).
            idle = findings and file_findings(a.root, a.todo, a.section, findings, "cap", True, deep, a.manifest).startswith(
                "nothing")
            if findings and not idle:
                findings, sorted_note = cap_sort(a.root, a.manifest, a.todo, a.section, findings,
                                                 parent=section_parent(a.root, a.todo, a.section))
            if sorted_note:
                note_section(a.root, a.todo, a.section, sorted_note, a.dry_run)
                print(f"review_spawn: {sorted_note}")
            if sorted_note:
                return 0
        else:
            findings = gap_findings(a.transcript, a.gaps, a.head)
            deep = section_deep(a.root, a.manifest, a.todo, a.section) if findings else False
        msg = file_findings(a.root, a.todo, a.section, findings,
                            "cap" if a.cap else "stop" if a.stop else "gaps", a.dry_run, deep, a.manifest) \
            if findings else "no open finding to file"
        rc = 0
    except review_gates.Indeterminate as exc:
        rc, msg = 2, f"the findings could not all be read, so none were filed: {exc}"
    except FileError as exc:
        rc, msg = (exc.args[1] if len(exc.args) > 1 else 2), exc.args[0]
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        rc, msg = 2, f"could not read or write: {exc}"
    print(f"review_spawn: {msg}", file=sys.stderr if rc else sys.stdout)
    return rc


if __name__ == "__main__":
    sys.exit(main())
