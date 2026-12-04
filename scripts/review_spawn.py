#!/usr/bin/env python3
"""File review findings in the roadmap, so nothing a review found is held only in a transcript.

Operator, 2026-12-02, two rules:

1. Cap (`--cap`): when a section has spent its review passes (pass_cap, or deep_pass_cap for kernel and boot) and
   its last passes still report P1 or P2 findings, those findings go to a NEW section in the same TODO file
   (`> **Spawned-by:** section N (review)`, next free number, an Implementation Order row depending on section N),
   which the plan then schedules. Each file holds 99 sections, so there is room. Until this script the stamp gate
   demanded that section but a writer had to write it by hand, so a writer at the cap kept patching instead
   (the PE loader core section: 53 passes, the last 11 rounds all P1). The dispatcher calls this when it refuses a round
   at the cap; it reads the newest complete round and every complete pass after it.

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

Exit 0: filed, or nothing to file; 4: the file holds 99 sections, so the follow-up needs a new file in the same
domain (named on stderr); 2: the manifest, the TODO, its table or the section could not be read or written.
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

HERE = pathlib.Path(__file__).resolve().parent
for _p in (HERE, HERE / "todo-graph"):
    if str(_p) not in sys.path:
        sys.path.insert(0, str(_p))
review_pin = __import__("review_pin")
review_gates = __import__("review_gates")
todo_fence = __import__("todo_fence")          # the one heading and boundary rule (section 43 of the tooling pack)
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
    for line in review_pin._newest_first(manifest):
        try:
            e = json.loads(line)
        except ValueError:
            continue
        if isinstance(e, dict) and e.get("todo") == todo and review_pin.section_key(e.get("section", "")) == \
                review_pin.section_key(section) and e.get("kind") in review_pin.PASS_KINDS and review_pin.receipt_complete(e):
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


def cap_findings(manifest, todo, section):
    rows = _receipts(manifest, todo, section)
    last_round = max((i for i, e in enumerate(rows) if e.get("kind") == "round"), default=None)
    if last_round is None:
        return []
    out = []
    for e in rows[last_round:]:
        out += _findings(e, ("P1", "P2"))
    return _dedupe(out)


def gap_findings(transcript, kind, head):
    receipt = {"logFile": transcript, "kind": kind, "head": head, "jobId": pathlib.Path(transcript).name}
    return _dedupe(_findings(receipt, ("P1", "P2", "P3")))


def _dedupe(findings):
    seen, out = set(), []
    for f in findings:
        if _lead(f).lower() not in seen:
            seen.add(_lead(f).lower())
            out.append(f)
    return out


def _clip(s, n):
    return s if len(s) <= n else s[: n - 3].rstrip() + "..."


def _lead(f):
    return _clip(f[0], LEAD_CAP)


def _item(f):
    title, p, kind, head, loc, rec = f
    where = f", `{loc}`" if loc else ""
    out = [f"- [ ] {_lead(f)}", f"  - {p}, {kind} pass at `{head}`{where}"]
    if rec:
        out.append(f"  - {_clip('Recommendation: ' + rec, BODY_CAP)}")
    return out


# ------------------------------------------------------------------------------------------------ the TODO

def _heads(lines):
    """[(index, classified heading or None)] for every `## ` boundary line outside a code fence or comment, by the
    shared rule (todo_fence.is_h2 / classify_heading), which a fenced `## 3.` never satisfies."""
    scan = todo_fence.fence_scan(lines)
    return [(i, todo_fence.classify_heading(line)) for i, (line, masked) in enumerate(zip(lines, scan.mask))
            if not masked and todo_fence.is_h2(line)]


def _bounds(lines):
    """[(number, start, end)] of every numbered section, end exclusive at the next boundary heading."""
    heads = _heads(lines)
    out = []
    for k, (i, head) in enumerate(heads):
        if head.kind == "ok":
            out.append((head.n, i, heads[k + 1][0] if k + 1 < len(heads) else len(lines)))
    return out


def _table(lines):
    """(header index, body row indexes, parsed rows) of the Implementation Order table. The rows are the graph
    builder's own parse (every layout the corpus uses), paired with the lines in order; None when they disagree."""
    heads = _heads(lines)
    k = next((k for k, (i, _h) in enumerate(heads) if todo_fence.h2_title(lines[i]) == "Implementation Order"), None)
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


def _new_row(lines, table, n, number, count):
    """The follow-up's row in the parent row's shape, by the header's column names; checked by re-parsing."""
    header, body, parsed = table
    names = [c.lower() for c in _cells(lines[header])]
    pos = next((k for k, r in enumerate(parsed) if r.get("n") == n), len(parsed) - 1)
    cells = _cells(lines[body[pos]])
    if len(cells) != len(names):
        raise FileError("the Implementation Order row of section %d does not match its header" % n)
    title = f"Section {n}'s open findings -- {count} left at the review cap"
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
    """Insert item lines after the last item of a section body (or at its end, before a closing rule)."""
    last = None
    for i in range(start + 1, end):
        s = lines[i]
        if s.lstrip().startswith("- [") and not s.startswith("  "):
            last = i
        elif last is not None and i == last + 1 and s.startswith("  ") and s.strip():
            last = i
    if last is not None:
        lines[last + 1:last + 1] = items
        return
    at = end
    while at - 1 > start and lines[at - 1].strip() in ("", "---"):
        at -= 1
    lines[at:at] = [""] + items


def _unchecked(lines, ranges):
    return {_clip(m.group(1), LEAD_CAP).lower() for s, e in ranges for line in lines[s:e]
            for m in [OPEN_ITEM.match(line)] if m}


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


@functools.lru_cache(maxsize=1)
def _lanes():
    spec = importlib.util.spec_from_file_location("lanes_for_spawn", HERE / "lanes.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _worker_tree(root):
    """True when `root` is a worker lane's worktree. The implementation plan is the orchestrator's alone there
    (lanes.ORCHESTRATOR_ONLY_PATHS: a handoff touching it is refused), so a worker's filing leaves it to main,
    which syncs it when it stamps the integrated section (section 91 of the automation-hardening TODO).
    A checkout with no lane map is no lane's; one whose map or lane cannot be read (a map that is a directory
    or a dangling link, a git call that stalled) is not guessed either way: the filing is refused as a
    plan-sync failure, which a retry repairs."""
    lanes = _lanes()
    root = pathlib.Path(root)
    try:
        os.lstat(root / lanes.MAP)
    except FileNotFoundError:
        return False                                # absent; anything else there is read (and refused) below
    except OSError:
        pass                                        # cannot be looked at (EACCES): working_map says why
    try:
        lane_map = lanes.working_map(root)
        name = lanes.committer(lane_map, root)
    except (lanes.LaneError, OSError) as exc:
        raise FileError(f"the TODO holds the findings, but whether {root} is a worker lane's tree could not be "
                        f"read ({exc}), so the plan was not synced; dispatch the filing again", 3) from exc
    return bool(name) and name != lanes.MAIN and lane_map["lanes"][name].get("role") == "worker"


def _sync(root):
    """Re-sync the implementation plan; raises FileError (exit 3) with the planner's own reason on failure.
    Run on every filing, also one that found every item already filed, so a retry repairs a stale plan; never
    in a worker lane's tree, whose plan main syncs."""
    if _worker_tree(root):
        return
    plan = pathlib.Path(root) / "scripts" / "todo-plan.py"
    if not plan.is_file():
        raise FileError(f"the TODO holds the findings but the planner {plan} is missing, so the plan was not synced", 3)
    # deadline: 300 s, the planner's own graph build is bounded inside it
    r = subprocess.run([sys.executable, str(plan), "--sync"], cwd=root, capture_output=True, text=True, timeout=300)
    if r.returncode != 0:
        tail = " | ".join((r.stderr or r.stdout).strip().splitlines()[-3:])
        raise FileError(f"the TODO holds the findings but the plan sync failed (run todo-plan.py --sync): {tail}", 3)


def file_findings(root, todo, section, findings, mode, dry_run=False):
    path = pathlib.Path(root) / todo
    with _Locked(path):
        msg = _file_locked(path, todo, section, findings, mode, dry_run)
    if not dry_run:
        _sync(root)
    return msg


def _file_locked(path, todo, section, findings, mode, dry_run):
    before = path.read_text(encoding="utf-8")
    lines = before.splitlines()
    n = int(section)
    bounds = _bounds(lines)
    own = next(((s, e) for k, s, e in bounds if k == n), None)
    if own is None:
        raise FileError(f"section {n} is not in {todo}")
    spawn_re = re.compile(SPAWNED % n)
    follow = [(k, s, e) for k, s, e in bounds
              if any(spawn_re.match(b) for b in lines[s:e]) and not _stamped(lines, k, s, e)]
    into_section = mode == "gaps" and not _stamped(lines, n, *own)
    # A finding is filed only where an unchecked item with its title already waits: at the cap, in an open
    # follow-up (a parent item, ticked or not, does not hold what the follow-up owes); for gaps, there too or in
    # the section itself.
    ranges = [(s, e) for _, s, e in follow] + ([own] if into_section else [])
    have = _unchecked(lines, ranges)
    new = [f for f in findings if _lead(f).lower() not in have]
    if not new:
        return "nothing to file: every finding is already an open item"
    items = [x for f in new for x in _item(f)]
    if into_section:
        _insert_items(lines, own[0], own[1], items)
        where = f"section {n}"
    elif follow:
        k, s, e = follow[-1]
        _insert_items(lines, s, e, items)
        where = f"section {k} (section {n}'s open follow-up)"
    else:
        number = max(k for k, _, _ in bounds) + 1
        if number > HARD_CAP:
            raise FileError(f"{todo} holds {HARD_CAP} sections: file section {n}'s open findings in a new TODO file in "
                            f"the same domain with `> **Spawned-by:** section {n} (review)` and a reciprocal XREF", 4)
        table = _table(lines)
        if table is None:
            raise FileError(f"{todo}'s Implementation Order table could not be read, so the follow-up would have no row")
        row_at, row = _new_row(lines, table, n, number, len(new))
        parent = lines[own[0]:own[1]]
        parent_title = lines[own[0]][len(f"## {n}. "):].strip()
        design = next((b for b in parent if b.startswith("**Design:**")), "")
        body = [f"## {number}. Section {n}'s open findings", "", f"> **Spawned-by:** section {n} (review)", ""]
        if design:
            body += [design, ""]
        body += [f"> **User impact:** {_clip(new[0][0], 300)}, and the other findings below, stay in the shipped "
                 "code until this section lands.", "",
                 f"Section {n} ({parent_title}) reached its review cap with these findings open. Filed by "
                 "`scripts/review_spawn.py`; fix them as one change, not case by case.", ""]
        body += items + ["", "---", ""]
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
    mode.add_argument("--gaps", choices=GAP_KINDS, help="file what this plan/completion/reconciliation pass found")
    ap.add_argument("--transcript", help="with --gaps: the pass's own transcript")
    ap.add_argument("--head", default="", help="with --gaps: the candidate the pass read")
    ap.add_argument("--root", default=".")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    if a.gaps and not a.transcript:
        ap.error("--gaps needs --transcript")
    try:
        if a.cap:
            findings = cap_findings(a.manifest, a.todo, a.section)
        else:
            findings = gap_findings(a.transcript, a.gaps, a.head)
        msg = file_findings(a.root, a.todo, a.section, findings, "cap" if a.cap else "gaps", a.dry_run) \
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
