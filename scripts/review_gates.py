#!/usr/bin/env python3
"""Dispatcher gates for the reviewer pin's passes, and the review-prompt scope (the smart-mechanics work).

Called by scripts/codex-dispatch.sh for every pinned pass, after the cap check and before the pass runs:

    review_gates.py check KIND TODO SECTION --manifest M --candidate "HEAD INDEX WORK" --prompt-file F
        exit 0 the pass may run; exit 4 refused (the reason on stderr). Every other failure exits 0: a gate
        that cannot read its inputs keeps today's behaviour and says so on stderr.
    review_gates.py verify-design --sha HEX --prompt-file F
        exit 0 when the prompt's `Design sha256:` line and the design file it names both match HEX; exit 2.
    review_gates.py scope KIND TODO SECTION --manifest M --paths-file0 P
        prints the review-scope preamble (threat model, rejected classes), or nothing.

The gates, each acting only once its replay is recorded in .conclave/mechanics.json (report-only before):

- one-pass (no model): a non-plan kind already returned on this exact candidate is refused, unless the new
  prompt carries a `rejected:` line (the adjudication of a rejected finding on unchanged code). The section
  lock that refuses a parallel pass is taken by codex-dispatch.sh itself (flock on reviews/.running/).
- design-gate (no model): a round is refused while the newest design the Conclave design hook dispatched for
  this section has no complete plan receipt below blocking carrying its design_sha256.
- spiral-detector (judge): a round is refused when a blocking finding of the newest reviewed candidate sits in
  lines the previous fix added and repeats an earlier finding class, until a plan pass whose body opens with
  `Redesign of: <trigger>` returns complete.

Nothing here writes a receipt or counts a pass. The judge only matches findings into classes; it never grades,
sorts or drops one.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import mechanics  # noqa: E402
import review_pin  # noqa: E402

REFUSED = 4
NON_PLAN = ("round", "performance", "completion", "reconciliation")
WAVE_KINDS = NON_PLAN
FINDING_RE = re.compile(r"^- \[(?P<sev>[a-z]+)\] (?P<level>P[123]): (?P<title>.+?)"
                        r"(?: \((?P<loc>[^()]*?:\d+(?:-\d+)?(?:, *[^()]*?:\d+(?:-\d+)?)*)\))?\s*$")
LOC_RE = re.compile(r"(?P<path>[^,:\s][^,:]*?):(?P<a>\d+)(?:-(?P<b>\d+))?")
REJECTED_RE = re.compile(r"^\s*rejected:", re.I | re.M)
REDESIGN_RE = re.compile(r"^Redesign of: (?P<trigger>\S+)\s*$", re.M)
DESIGN_LINE_RE = re.compile(r"Design sha256: (?P<sha>[0-9a-f]{64})\b")
DESIGN_PATH_RE = re.compile(r"(?P<path>/\S*/designs/(?P<sha>[0-9a-f]{64})\.md)")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
MAX_EARLIER = 120        # earlier finding titles the judge sees, newest first
DESIGN_LEDGER = Path(os.environ.get("CONCLAVE_DESIGN_LEDGER") or Path.home() / ".conclave" / "design-dispatches.jsonl")


def git(root, *args, timeout=60):
    out = subprocess.run(["git", *args], cwd=str(root), capture_output=True, text=True, timeout=timeout)
    return out.stdout if out.returncode == 0 else None


# ---------------------------------------------------------------------------- manifest reads

def section_receipts(manifest, todo, section):
    """Every receipt of one section, oldest first, with receipt_complete computed once."""
    rows = []
    try:
        with open(manifest, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if (isinstance(e, dict) and e.get("todo") == todo
                        and review_pin.section_key(e.get("section", "")) == review_pin.section_key(section)):
                    rows.append(e)
    except OSError:
        return []
    for e in rows:
        try:
            e["_complete"] = review_pin.receipt_complete(e)
        except review_pin.Refused:
            e["_complete"] = False
    rows.sort(key=lambda e: e.get("ts", 0))
    return rows


def candidate_of(receipt):
    return (receipt.get("head"), receipt.get("index_tree"), receipt.get("worktree_sha256"))


def parse_findings(text):
    """[{level, title, locs: [(path, a, b)], body}] from a review's final response."""
    out = []
    for line in text.splitlines():
        m = FINDING_RE.match(line.strip())
        if m:
            locs = [(lm["path"].strip(), int(lm["a"]), int(lm["b"] or lm["a"]))
                    for lm in LOC_RE.finditer(m["loc"] or "")]
            out.append({"level": m["level"], "title": m["title"].strip(), "locs": locs, "body": ""})
        elif out and line.startswith("  ") and len(out[-1]["body"]) < 600:
            out[-1]["body"] += line.strip() + " "
    return out


def findings_of(receipt):
    try:
        return parse_findings(review_pin.read_final_response(review_pin.resolve_log(receipt.get("logFile"))))
    except (OSError, review_pin.Refused):
        return []


# ---------------------------------------------------------------------------- one-pass

def one_pass(kind, todo, section, manifest, candidate, prompt, prompt_sha=""):
    """A refusal reason, or None. Only a creditable earlier pass (receipt_complete) counts: an incomplete one
    never blocks its retry. A prompt carrying `rejected: <finding> because <evidence>` is the adjudication of
    a rejected finding on unchanged code and runs, unless it is the same prompt sent again."""
    if kind not in NON_PLAN:
        return None
    rejected = bool(REJECTED_RE.search(prompt or ""))
    for r in section_receipts(manifest, todo, section):
        if r.get("kind") != kind or not r["_complete"] or candidate_of(r) != tuple(candidate):
            continue
        if rejected and r.get("prompt_sha256") != prompt_sha:
            continue
        return ("a %s pass already returned on this candidate (%s, HEAD %s)%s; change the candidate, or name "
                "each finding you reject as `rejected: <finding> because <evidence>` to have it judged again"
                % (kind, r.get("jobId"), str(r.get("head"))[:10],
                   " with this same prompt" if rejected else ""))
    return None


# ---------------------------------------------------------------------------- design-gate

def same_repository(root, other):
    mine = git(root, "rev-parse", "--path-format=absolute", "--git-common-dir")
    theirs = git(other, "rev-parse", "--path-format=absolute", "--git-common-dir") if os.path.isdir(other) else None
    return mine is not None and theirs is not None and mine.strip() == theirs.strip()


def newest_design(root, todo, section, ledger=None):
    """The newest record the design hook wrote for this section of this repository (the ledger is machine-wide,
    so another clone's rows are skipped, not taken as newest), or None."""
    newest, mine = None, {}
    try:
        with open(ledger or DESIGN_LEDGER, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if not (isinstance(e, dict) and e.get("todo") == todo and HEX64.match(str(e.get("design_sha256", "")))
                        and review_pin.section_key(e.get("section", "")) == review_pin.section_key(section)):
                    continue
                repo = str(e.get("repo", ""))
                if repo not in mine:
                    mine[repo] = same_repository(root, repo)
                if mine[repo]:
                    newest = e
    except OSError:
        return None
    return newest


def design_open(todo, section, manifest, root, pin, ledger=None):
    """The newest hooked design of the section when no complete plan receipt carrying its digest ended below
    blocking, as (record, why), else None. The one predicate round dispatch and the stamp share."""
    design = newest_design(root, todo, section, ledger)
    if design is None:
        return None
    sha = design["design_sha256"]
    rows = section_receipts(manifest, todo, section)
    if any(r.get("kind") == "plan" and r["_complete"] and r.get("design_sha256") == sha
           and r.get("highest") and not review_pin.blocks(pin, r["highest"]) for r in rows):
        return None
    plans = [r for r in rows if r.get("kind") == "plan" and r.get("design_sha256") == sha]
    note = ("its plan pass %s ended at %s" % (plans[-1].get("jobId"), plans[-1].get("highest") or "no verdict")
            if plans else "no plan pass has reviewed it")
    return design, ("the newest design for this section (design %s, recorded %s) has no plan pass that ended "
                    "below blocking: %s" % (sha[:12], design.get("at", "?"), note))


def design_gate(kind, todo, section, manifest, root, pin, ledger=None):
    if kind != "round":
        return None
    found = design_open(todo, section, manifest, root, pin, ledger)
    return None if found is None else found[1] + ". Fix the design and send it to a plan pass before a round"


def follow_up_names_design(text, section, sha):
    """True when a section of `text` spawned by `section` holds an open item naming `design <sha12>`."""
    spawn = re.compile(r"^>\s*\*\*Spawned-by:\*\*\s*section\s+0*%s\b" % re.escape(str(section)))
    for block in re.split(r"(?m)^(?=## \d+\.)", text):  # parser-allow: this repo's own TODO section headings
        lines = block.splitlines()
        if any(spawn.match(l) for l in lines) and any(
                l.lstrip().startswith("- [ ]") and ("design %s" % sha[:12]) in l for l in lines):
            return True
    return False


def stamp_design_issue(todo, section, manifest, root, pin, staged_text, ledger=None):
    """The stamp's design predicate: None, or why the stamp is refused. Report-only until design-gate's replay
    is recorded. In the endgame (ENDGAME passes spent) a staged follow-up naming the design meets it."""
    found = design_open(todo, section, manifest, root, pin, ledger)
    if found is None:
        return None
    design, why = found
    if endgame(manifest, todo, section) and follow_up_names_design(staged_text, section, design["design_sha256"]):
        return None
    if not mechanics.decide("design-gate", "refuse stamp: " + why, {"todo": todo, "section": section},
                            root=root, log=_log(root)):
        return None
    hint = (" (past %d passes: file it as a `- [ ]` item naming `design %s` in a `Spawned-by: section %s (review)` "
            "section)" % (ENDGAME, design["design_sha256"][:12], section)) if endgame(manifest, todo, section) else ""
    return why + hint


def verify_design(sha, prompt, snapshot_dir):
    """(None, snapshot path) when the prompt names this design and the design file it names holds bytes that
    hash to it; the same bytes are then written to <snapshot_dir>/design-<sha>.md, the copy the reviewer is
    pointed at, so the receipt's digest is of what the reviewer read. Otherwise (reason, None)."""
    if not HEX64.match(sha or ""):
        return "CONCLAVE_DESIGN_SHA256 is not 64 lowercase hex digits", None
    line = DESIGN_LINE_RE.search(prompt or "")
    if line is None or line["sha"] != sha:
        return "the prompt's Design sha256: line does not name %s" % sha[:12], None
    path = next((m["path"] for m in DESIGN_PATH_RE.finditer(prompt) if m["sha"] == sha), None)
    if path is None:
        return "the prompt names no design file for %s" % sha[:12], None
    try:
        with open(path, "rb") as fh:
            data = fh.read(4 << 20)
    except OSError as exc:
        return "the design file %s cannot be read: %s" % (path, exc.strerror), None
    digest = hashlib.sha256(data).hexdigest()
    if digest != sha:
        return "the design file %s hashes to %s, not %s" % (path, digest[:12], sha[:12]), None
    snap = Path(snapshot_dir) / ("design-%s.md" % sha)
    tmp = snap.with_suffix(".md.tmp%d" % os.getpid())
    try:
        tmp.write_bytes(data)
        os.replace(tmp, snap)
    except OSError as exc:
        return "the design snapshot could not be written: %s" % exc.strerror, None
    return None, str(snap)


# ---------------------------------------------------------------------------- endgame and plan bases

ENDGAME = 52      # pass_cap - 3: from here the cap rules own the section and the new refusals step aside


def endgame(manifest, todo, section):
    try:
        return review_pin.spent_passes(manifest, todo, section) >= ENDGAME
    except review_pin.Refused:
        return True                 # fail-direction: an unknown spend never adds a refusal


def inherit_base(root, todo, section, manifest, prompt, design_sha, explicit_base):
    """(base or "", refusal or None) for a plan dispatch. Only a redesign plan or a hooked design plan that is
    not the section's first inherits: the start it finds (review_pin.section_start, with the owed base winning),
    which must be on the candidate's history, or an explicit REVIEW_BASE that is."""
    if not (REDESIGN_RE.search(prompt or "") or design_sha):
        return "", None
    start = review_pin.section_start(manifest, todo, section)
    if not start:
        return "", None              # the section's first plan: it opens the section as today
    start = review_pin.section_base(root, todo, section, start)
    if git(root, "merge-base", "--is-ancestor", start, "HEAD") is not None:
        return start, None             # the start stands while it is on the candidate's history, whatever is given
    oid = (git(root, "rev-parse", "--quiet", "--verify", "%s^{commit}" % explicit_base) or "").strip() \
        if explicit_base else ""
    if oid and git(root, "merge-base", "--is-ancestor", oid, "HEAD") is not None:
        return oid, None               # history was rewritten: the writer names the start again
    return "", ("this plan keeps the section's start %s, which is not on the candidate's history (it was "
                "rewritten); set REVIEW_BASE to the commit before the section's code" % start[:10])


# ---------------------------------------------------------------------------- spiral-detector

DIRTY_MAX = 400


def dirty_list(root, exclude=""):
    """([path], overflow): every path `git status` reports against HEAD at launch (staged, unstaged, untracked),
    decoded one by one from the NUL-separated output, outside `exclude`."""
    out = subprocess.run(["git", "status", "--porcelain=v1", "-z", "--no-renames", "--untracked-files=all"],
                         cwd=str(root), capture_output=True, timeout=60)
    if out.returncode != 0:
        return [], True
    excl = exclude.rstrip("/") + "/" if exclude else ""
    paths = []
    for rec in out.stdout.split(b"\0"):
        if len(rec) < 4:
            continue
        path = rec[3:].decode("utf-8", "surrogateescape")
        if excl and (path + "/").startswith(excl):
            continue
        paths.append(path)
    return (paths, False) if len(paths) <= DIRTY_MAX else ([], True)


def reviewed_heads(rows):
    """Distinct heads of complete non-plan receipts, in the order each was first reviewed."""
    order = []
    for r in rows:
        if r.get("kind") in WAVE_KINDS and r["_complete"] and r.get("head") not in order:
            order.append(r.get("head"))
    return order


def last_fix_lines(root, prev_head, head, path, a, b):
    """Line numbers a..b of path at head whose commit is in prev_head..head."""
    fix = git(root, "rev-list", "%s..%s" % (prev_head, head))
    blame = git(root, "blame", "--porcelain", "-L", "%d,%d" % (a, b), head, "--", path)
    if fix is None or blame is None:
        return []
    commits = set(fix.split())
    hits = []
    for line in blame.splitlines():
        parts = line.split()
        if len(parts) >= 3 and len(parts[0]) == 40 and parts[1].isdigit() and parts[0] in commits:
            hits.append(int(parts[2]))
    return hits


SPIRAL_SCHEMA = {
    "type": "object", "additionalProperties": False, "required": ["matches"],
    "properties": {"matches": {"type": "array", "items": {
        "type": "object", "additionalProperties": False, "required": ["finding", "repeats", "class"],
        "properties": {"finding": {"type": "integer"}, "repeats": {"type": ["integer", "null"]},
                       "class": {"type": "string"}}}}}}
SPIRAL_QUESTION = ("A review chain for one roadmap section. Each NEW finding sits in lines the previous fix added. "
                   "For each new finding, give the index of the EARLIER finding whose defect class it repeats (the "
                   "same kind of mistake, even in different words or a different function), or null when it is a "
                   "new class, and name the class in a few words. Do not grade, rank or drop findings.")
# Where the gates keep their own files when the dispatcher runs them: the reviews directory, which no review
# candidate covers, so a gate's state never changes the candidate it judges (set by --state-dir).
STATE_DIR = None


def _state_path(root, name):
    return Path(STATE_DIR) / name if STATE_DIR else Path(root) / ".claude" / "state" / name


def _log(root):
    return _state_path(root, "mechanics-report.jsonl")


def _state_file(root, key):
    return _state_path(root, "spiral-%s.json" % hashlib.sha256(key.encode()).hexdigest()[:24])


def _load_state(root, key):
    """One section's spiral state: its own file, so dispatchers of different sections never share a write."""
    try:
        data = json.loads(_state_file(root, key).read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _save_state(root, key, entry):
    """Write one section's state atomically (a fresh temporary name per writer). A failed write is reported and
    the decision already reached still stands: an unsaved trigger is found again at the next dispatch."""
    import tempfile
    path = _state_file(root, key)
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix="." + path.name + ".", dir=str(path.parent))
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, indent=1, sort_keys=True))
        os.replace(tmp, path)
    except OSError as exc:
        print("review_gates: the spiral state could not be saved (%s); it is derived again next time" % exc,
              file=sys.stderr)


def dirty_paths(receipt):
    """The paths that differed from the receipt's head when it launched, or None when that is unknown (an
    overflowed list, or a dirty receipt from before the field existed). A clean receipt has none."""
    if receipt.get("worktree_sha256") == review_pin.CLEAN_WORKTREE:
        return set()
    value = receipt.get("dirty_paths")
    if receipt.get("dirty_overflow") is not False or not isinstance(value, list):
        return None
    return {p for p in value if isinstance(p, str)}


def evaluate_receipt(receipt, prev_head, earlier_titles, root, pin, ask):
    """The trigger this receipt raises ({trigger, repeats}), {} for none, or None when the judge failed."""
    new = []
    dirty = dirty_paths(receipt)
    if dirty is None:
        return {}
    for f in findings_of(receipt):
        if not review_pin.blocks(pin, f["level"]) or not f["locs"] or any(p in dirty for p, _a, _b in f["locs"]):
            continue
        fixed = [(p, n) for p, a, b in f["locs"] for n in last_fix_lines(root, prev_head, receipt["head"], p, a, b)]
        if fixed:
            new.append(dict(f, fixed=fixed))
    if not new or not earlier_titles:
        return {}
    evidence = [mechanics.excerpt("new-findings", "\n".join("%d. %s (%s)" % (i, f["title"], f["body"][:300])
                                                            for i, f in enumerate(new)))]
    chunk, chunks = [], []
    for i, title in enumerate(earlier_titles):
        chunk.append("%d. %s" % (i, title[:300]))
        if sum(len(c) + 1 for c in chunk) > 5000:
            chunks.append(chunk)
            chunk = []
    if chunk:
        chunks.append(chunk)
    evidence += [mechanics.excerpt("earlier-findings-%d" % i, "\n".join(c)) for i, c in enumerate(chunks[:30])]
    answer = (ask or mechanics.ask)("spiral-detector", SPIRAL_QUESTION, evidence, SPIRAL_SCHEMA, root=root)
    if answer is None:
        return None
    matches = answer["matches"]
    # The whole answer is checked against what was asked: every finding answered exactly once, every index inside
    # the request, every class named; anything else is an invalid answer (a judge failure, retried), never a
    # partial verdict.
    if (sorted(m["finding"] for m in matches) != list(range(len(new)))
            or any(not 0 <= m["finding"] < len(new) or not m["class"].strip()
                   or (m["repeats"] is not None and not 0 <= m["repeats"] < len(earlier_titles)) for m in matches)):
        return None
    repeats = [[new[m["finding"]]["title"], earlier_titles[m["repeats"]], m["class"], new[m["finding"]]["fixed"][:6]]
               for m in matches if m["repeats"] is not None]
    return {"trigger": receipt.get("jobId", ""), "repeats": repeats} if repeats else {}


def drain(todo, section, manifest, root, pin, ask=None, state=None):
    """Evaluate every complete, clean-worktree, non-plan receipt of the section not evaluated yet. Returns the
    section's state entry {evaluated: [jobId], triggers: {jobId: repeats}}. A judge failure leaves the receipt
    pending for the next dispatch. On a section's first evaluation, receipts on heads before its newest two are
    recorded as before-deployment (triggers start when this mechanic is deployed)."""
    rows = section_receipts(manifest, todo, section)
    heads = reviewed_heads(rows)
    key = "%s#%s" % (todo, review_pin.section_key(section))
    data = {key: _load_state(root, key)} if state is None else state
    entry = data.setdefault(key, {})
    entry.setdefault("evaluated", [])
    entry.setdefault("triggers", {})
    seen = set(entry["evaluated"])
    if not entry.get("initialised"):
        old = set(heads[:-2])
        for r in rows:
            if r.get("head") in old and r.get("jobId"):
                seen.add(r["jobId"])
        entry["initialised"] = True
    for r in rows:
        if r.get("jobId") in seen or r.get("kind") not in WAVE_KINDS or not r["_complete"]:
            continue
        i = heads.index(r["head"])
        prev = next((h for h in reversed(heads[:i])
                     if git(root, "merge-base", "--is-ancestor", h, r["head"]) is not None), None)
        if prev is None:
            seen.add(r.get("jobId"))
            continue
        earlier = list(dict.fromkeys(f["title"] for o in rows if o.get("head") in heads[:i] and o["_complete"]
                                     and o.get("kind") in WAVE_KINDS for f in findings_of(o)))[::-1][:MAX_EARLIER]
        result = evaluate_receipt(r, prev, earlier, root, pin, ask)
        if result is None:
            continue                       # the judge failed: evaluated again at the next dispatch
        seen.add(r.get("jobId"))
        if result:
            entry["triggers"][result["trigger"]] = result["repeats"]
    entry["evaluated"] = sorted(x for x in seen if x)
    if state is None:
        _save_state(root, key, entry)
    return entry


def outstanding(entry, rows, pin):
    """Triggers no complete, non-blocking plan receipt with redesign_of has cleared."""
    cleared = {r.get("redesign_of") for r in rows if r.get("kind") == "plan" and r["_complete"]
               and r.get("redesign_of") and not review_pin.blocks(pin, r.get("highest") or "P1")}
    return {t: rep for t, rep in entry.get("triggers", {}).items() if t not in cleared}


def spiral(kind, todo, section, manifest, root, pin, ask=None):
    """(refusal or None, detail). Drains at every pinned dispatch; refuses only a round."""
    entry = drain(todo, section, manifest, root, pin, ask)
    if kind != "round":
        return None, None
    open_ = outstanding(entry, section_receipts(manifest, todo, section), pin)
    if not open_:
        return None, None
    trigger, repeats = sorted(open_.items())[-1]
    lines = "; ".join("%s (%s) repeats \"%s\" at %s" % (new, cls, old, ", ".join("%s:%d" % tuple(x) for x in fixed[:4]))
                      for new, old, cls, fixed in repeats)
    return ("the previous fix repeated an earlier finding class: %s. Write a replacement design and send it to a "
            "plan pass whose body opens with `Redesign of: %s` before the next round" % (lines, trigger),
            {"trigger": trigger, "open": sorted(open_)})


# ---------------------------------------------------------------------------- review-scope

SCOPE_SCHEMA = {
    "type": "object", "additionalProperties": False, "required": ["threat_model", "rejected_classes"],
    "properties": {"threat_model": {"type": "string"},
                   "rejected_classes": {"type": "array", "items": {"type": "string"}}}}


def section_text(root, todo, section):
    """The section's own lines (heading to the next section heading), as one excerpt."""
    try:
        lines = (Path(root) / todo).read_text(encoding="utf-8").splitlines()
    except OSError:
        return None
    start = next((i for i, l in enumerate(lines) if re.match(r"^## %s\. " % re.escape(str(section)), l)), None)
    if start is None:
        return None
    end = next((i for i in range(start + 1, len(lines)) if re.match(r"^## ", lines[i])), len(lines))
    return mechanics.lines_excerpt(todo, start + 1, end, root=root)


def rejected_lines(rows, todo, root, section=None):
    """`rejected:` lines the writer put in earlier prompts of this section, plus finding-ledger rejections."""
    out = []
    for r in rows:
        try:
            text = review_pin.read_transcript(review_pin.resolve_log(r.get("logFile")))
        except (OSError, review_pin.Refused):
            continue
        head = text.split("\n# ", 1)[0]
        out += [l.strip() for l in head.splitlines() if REJECTED_RE.match(l)]
    try:
        with open(Path(root) / ".claude" / "state" / "finding-triage.jsonl", encoding="utf-8") as fh:
            for line in fh:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if (e.get("todo") == todo and e.get("decision") == "reject" and section is not None
                        and review_pin.section_key(e.get("section", "")) == review_pin.section_key(section)):
                    out.append("rejected: %s because %s" % (e.get("title", ""), e.get("evidence", "")))
    except OSError:
        pass
    return list(dict.fromkeys(out))


def scope(kind, todo, section, manifest, root, paths, ask=None):
    """The preamble the dispatcher prepends to the prompt, or ""."""
    text = section_text(root, todo, section)
    if text is None:
        return ""
    rows = section_receipts(manifest, todo, section)
    earlier = list(dict.fromkeys(f["title"] for r in rows if r["_complete"] for f in findings_of(r)))[:MAX_EARLIER]
    rejected = rejected_lines(rows, todo, root, section)
    evidence = [text, mechanics.excerpt("changed-paths", "\n".join(paths[:200]))]
    if earlier:
        evidence.append(mechanics.excerpt("earlier-findings", "\n".join(earlier)))
    if rejected:
        evidence.append(mechanics.excerpt("rejected-by-writer", "\n".join(rejected)))
    question = ("Write the scope for an adversarial code review of this roadmap section. threat_model: one short "
                "paragraph naming who or what the code defends against and what is out of its threat model (for "
                "example contrived evasions of a heuristic text gate by its own writer). rejected_classes: the "
                "finding classes earlier passes raised that the writer rejected with evidence, or that fall "
                "outside the threat model, each one line. Never tell the reviewer to skip a lens or a file.")
    answer = (ask or mechanics.ask)("review-scope", question, evidence, SCOPE_SCHEMA, root=root)
    if answer is None:
        return ""
    if not mechanics.decide("review-scope", "prepend scope", {"todo": todo, "section": section, "kind": kind,
                                                               "scope": answer}, root=root, log=_log(root)):
        return ""
    block = "Scope (generated by the review-scope mechanic; the writer may edit it):\nThreat model: %s\n" % (
        answer["threat_model"].strip())
    if answer["rejected_classes"]:
        block += ("Rejected classes, do not raise again without new evidence:\n"
                  + "".join("- %s\n" % c.strip() for c in answer["rejected_classes"][:20]))
    return block


# ---------------------------------------------------------------------------- CLI

def _read(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check")
    c.add_argument("kind"); c.add_argument("todo"); c.add_argument("section")
    c.add_argument("--manifest", required=True); c.add_argument("--candidate", required=True)
    c.add_argument("--prompt-file", required=True); c.add_argument("--prompt-sha", default="")
    c.add_argument("--design-sha", default=""); c.add_argument("--explicit-base", default="")
    v = sub.add_parser("verify-design")
    v.add_argument("--sha", required=True); v.add_argument("--prompt-file", required=True)
    v.add_argument("--snapshot-dir", required=True)
    s = sub.add_parser("scope")
    s.add_argument("kind"); s.add_argument("todo"); s.add_argument("section")
    s.add_argument("--manifest", required=True); s.add_argument("--paths-file0", required=True)
    b = sub.add_parser("busy")
    b.add_argument("todo"); b.add_argument("section"); b.add_argument("--manifest", required=True)
    d = sub.add_parser("dirty")
    d.add_argument("--exclude", default="")
    for sp in (c, s, b):
        sp.add_argument("--state-dir", default="")
    args = p.parse_args(argv)
    global STATE_DIR
    STATE_DIR = getattr(args, "state_dir", "") or None
    top = git(".", "rev-parse", "--show-toplevel")
    root = Path(top.strip()) if top else Path(".")
    if args.cmd == "verify-design":
        why, snap = verify_design(args.sha, _read(args.prompt_file), args.snapshot_dir)
        if why:
            print("review_gates: " + why, file=sys.stderr)
            return 2
        print(snap)
        return 0
    if args.cmd == "busy":
        why = "another pass of this section is running; one pass at a time (wait for it, then dispatch this one)"
        detail = {"todo": args.todo, "section": args.section}
        if endgame(args.manifest, args.todo, args.section):
            mechanics.report_only("one-pass", "endgame, admitted: " + why, detail, root=root, log=_log(root))
            return 0
        if mechanics.decide("one-pass", why, detail, root=root, log=_log(root)):
            print("review_gates: BLOCK (one-pass) -- " + why, file=sys.stderr)
            return REFUSED
        print("review_gates: one-pass would refuse this pass (report-only until its replay passes): " + why,
              file=sys.stderr)
        return 0
    if args.cmd == "dirty":
        paths, overflow = dirty_list(root, args.exclude)
        print(json.dumps(paths))
        print("true" if overflow else "false")
        return 0
    if args.cmd == "scope":
        paths = [x for x in _read(args.paths_file0).split("\0") if x]
        try:
            sys.stdout.write(scope(args.kind, args.todo, args.section, args.manifest, root, paths))
        except Exception as exc:  # noqa: BLE001  fail-direction: no scope is today's prompt
            print("review_gates: scope skipped (%s)" % exc, file=sys.stderr)
        return 0
    return check(args, root)


def check(args, root):
    """Prints the receipt fields this pass records (key=value lines) and exits 0, or exits 4 refused."""
    try:
        pin = review_pin.load_pin()
    except Exception as exc:  # noqa: BLE001  fail-direction: the pin check before this already refuses a bad pin
        print("review_gates: gates skipped, the pin cannot be read (%s)" % exc, file=sys.stderr)
        return 0
    prompt = _read(args.prompt_file)
    late = endgame(args.manifest, args.todo, args.section)
    fields = {}
    if args.kind == "plan":
        m = REDESIGN_RE.search(prompt)
        if m:
            fields["redesign_of"] = m["trigger"]
        base, why = inherit_base(root, args.todo, args.section, args.manifest, prompt, args.design_sha,
                                 args.explicit_base)
        if why and late:
            # Past the endgame the refusal steps aside, but the plan still records the start it found, so no reader
            # falls back to this plan's head; the next pass meets the existing rewritten-history refusal instead.
            base = review_pin.section_base(root, args.todo, args.section,
                                           review_pin.section_start(args.manifest, args.todo, args.section))
            print("review_gates: %s; past %d passes the plan runs, keeping the recorded start" % (why, ENDGAME),
                  file=sys.stderr)
        elif why:
            print("review_gates: BLOCK (plan base) -- " + why, file=sys.stderr)
            return REFUSED
        if base:
            fields["inherit_base"] = base
    gates = [("one-pass", lambda: (one_pass(args.kind, args.todo, args.section, args.manifest,
                                            args.candidate.split(), prompt, args.prompt_sha), None)),
             ("design-gate", lambda: (design_gate(args.kind, args.todo, args.section, args.manifest, root, pin),
                                      None)),
             ("spiral-detector", lambda: spiral(args.kind, args.todo, args.section, args.manifest, root, pin))]
    for use, gate in gates:
        try:
            why, detail = gate()
        except Exception as exc:  # noqa: BLE001  fail-direction: a gate that fails keeps today's behaviour
            print("review_gates: %s skipped (%s)" % (use, exc), file=sys.stderr)
            continue
        if why is None:
            continue
        detail = dict(detail or {}, todo=args.todo, section=args.section, kind=args.kind)
        if late:
            mechanics.report_only(use, "endgame, admitted: " + why, detail, root=root, log=_log(root))
            print("review_gates: %s would refuse this pass, but the section has spent %d passes, so the cap "
                  "rules decide: %s" % (use, ENDGAME, why), file=sys.stderr)
            continue
        if mechanics.decide(use, why, detail, root=root, log=_log(root)):
            print("review_gates: BLOCK (%s) -- %s" % (use, why), file=sys.stderr)
            return REFUSED
        print("review_gates: %s would refuse this pass (report-only until its replay passes): %s" % (use, why),
              file=sys.stderr)
    for key, value in fields.items():
        print("%s=%s" % (key, value))
    return 0


if __name__ == "__main__":
    sys.exit(main())
