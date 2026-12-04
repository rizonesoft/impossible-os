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
  lock that refuses a parallel pass is taken by codex-dispatch.sh itself (flock on
  $(git rev-parse --git-common-dir)/review-locks/<sha24 of todo#section>.lock, shared by every worktree and route).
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
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import mechanics  # noqa: E402
import review_pin  # noqa: E402
import todo_fence  # noqa: E402  (the one rule for what a `## N.` heading is)

REFUSED = 4
NON_PLAN = ("round", "performance", "completion", "reconciliation")
WAVE_KINDS = NON_PLAN
FINDING_RE = re.compile(r"^- \[(?P<sev>[a-z]+)\] \[?(?P<level>P[123])\]?:? (?P<title>.+?)"
                        r"(?: \((?P<loc>[^()]*?:\d+(?:-\d+)?(?:, *[^()]*?:\d+(?:-\d+)?)*)\))?\s*$")
LOC_RE = re.compile(r"(?P<path>[^,:\s][^,:]*?):(?P<a>\d+)(?:-(?P<b>\d+))?")
REJECTED_RE = re.compile(r"^\s*rejected:", re.I | re.M)
REDESIGN_RE = re.compile(r"^Redesign of: (?P<trigger>\S+)\s*$")
RENDERED_RE = re.compile(r"^- \[(?:critical|high|medium|low)\] ")
DESIGN_LINE_RE = re.compile(r"Design sha256: (?P<sha>[0-9a-f]{64})\b")
DESIGN_PATH_RE = re.compile(r"(?P<path>/\S*/designs/(?P<sha>[0-9a-f]{64})\.md)")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
MAX_EARLIER = 120        # earlier finding titles the judge sees, newest first
DESIGN_LEDGER = Path(os.environ.get("CONCLAVE_DESIGN_LEDGER") or Path.home() / ".conclave" / "design-dispatches.jsonl")


def git(root, *args, timeout=60):
    if _GATE_DEADLINE is not None:
        left = _GATE_DEADLINE - time.monotonic()
        if left <= 0:
            return None                   # the gate budget is spent: an unread answer, as for a failed git
        timeout = min(timeout, left)
    try:
        out = subprocess.run(["git", *args], cwd=str(root), capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None
    return out.stdout if out.returncode == 0 else None


class Indeterminate(Exception):
    """An input a spiral decision rests on could not be read completely. The decision it would change stays as it
    is, and the receipt is judged again at the next dispatch."""


# The deadline (time.monotonic()) the running gate decision must finish by, or None: spiral() sets it for its
# whole run, so its git reads (ancestry, the fix's commits, ls-tree, blame) share the gate budget with its judge
# calls, and one that would pass it is undecided, like any other unread input.
_GATE_DEADLINE = None


def _git_timeout(timeout):
    if _GATE_DEADLINE is None:
        return timeout
    left = _GATE_DEADLINE - time.monotonic()
    if left <= 0:
        raise Indeterminate("the gate budget is spent")
    return min(timeout, left)


def git_strict(root, *args, timeout=60):
    """git's output on exit 0; any other exit, or no git, raises Indeterminate."""
    timeout = _git_timeout(timeout)
    try:
        out = subprocess.run(["git", *args], cwd=str(root), capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.SubprocessError) as exc:
        raise Indeterminate("git %s: %s" % (args[0], exc)) from exc
    if out.returncode != 0:
        raise Indeterminate("git %s exited %d" % (args[0], out.returncode))
    return out.stdout


def is_ancestor(root, a, b):
    """True or False from `merge-base --is-ancestor` (exit 0 or 1); any other exit raises Indeterminate."""
    try:
        out = subprocess.run(["git", "merge-base", "--is-ancestor", a, b], cwd=str(root), capture_output=True,
                             timeout=_git_timeout(60))
    except (OSError, subprocess.SubprocessError) as exc:
        raise Indeterminate("git merge-base: %s" % exc) from exc
    if out.returncode in (0, 1):
        return out.returncode == 0
    raise Indeterminate("git merge-base exited %d" % out.returncode)


# ---------------------------------------------------------------------------- manifest reads

def section_receipts(manifest, todo, section, strict=False):
    """Every receipt of one section, oldest first, with receipt_complete computed once. With `strict`, a manifest
    or a published status that cannot be read raises Indeterminate (the spiral detector must not judge a receipt
    against a history shortened by a read failure); otherwise such a receipt reads as incomplete."""
    try:
        st = os.stat(manifest)
        key = (str(manifest), st.st_ino, st.st_mtime_ns, st.st_ctime_ns, st.st_size, todo,
               review_pin.section_key(section))
    except OSError:
        key = None
    if key is not None and key in _SECTION_ROWS:
        # One read per dispatch for every gate, strict or not: the manifest is unchanged (same size and mtime), so
        # its rows and its damaged-line diagnostic are; each caller gets its own copies, and completion is read
        # again (it can be published meanwhile).
        cached, damaged = _SECTION_ROWS[key]
        if strict and damaged:
            raise Indeterminate("a damaged manifest line may be a receipt of %s" % todo)
        rows = [dict(e) for e in cached]
        _refresh_complete(rows, strict)
        return rows
    rows, damaged = [], False
    try:
        with open(manifest, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                try:
                    e = json.loads(line)
                except ValueError:
                    if line.strip() and review_pin.unreadable_line_may_be(line.rstrip("\n"), todo):
                        damaged = True
                    continue
                if (isinstance(e, dict) and e.get("todo") == todo
                        and review_pin.section_key(e.get("section", "")) == review_pin.section_key(section)):
                    rows.append(e)
    except FileNotFoundError:
        return []
    except OSError as exc:
        if strict:
            raise Indeterminate("the reviews manifest cannot be read: %s" % exc) from exc
        return []
    rows.sort(key=lambda e: e.get("ts", 0))
    if key is not None:
        _SECTION_ROWS[key] = ([dict(e) for e in rows], damaged)
    if strict and damaged:
        raise Indeterminate("a damaged manifest line may be a receipt of %s" % todo)
    _refresh_complete(rows, strict)
    return rows


_SECTION_ROWS = {}


def _refresh_complete(rows, strict):
    for e in rows:
        e.pop("_complete", None)
        try:
            e["_complete"] = review_pin.receipt_complete(e)
        except review_pin.Refused as exc:
            if strict:
                raise Indeterminate(str(exc)) from exc
            e["_complete"] = False


def candidate_of(receipt):
    return (receipt.get("head"), receipt.get("index_tree"), receipt.get("worktree_sha256"))


def parse_findings(text):
    """[{ordinal, level, title, locs: [(path, a, b)], body}] from a review's final response; `ordinal` is the
    finding's place in the response, assigned before anything is filtered or sorted."""
    out = []
    for line in text.splitlines():
        m = FINDING_RE.match(line.strip())
        if m:
            locs = [(lm["path"].strip(), int(lm["a"]), int(lm["b"] or lm["a"]))
                    for lm in LOC_RE.finditer(m["loc"] or "")]
            out.append({"ordinal": len(out), "level": m["level"], "title": m["title"].strip(), "locs": locs,
                        "body": ""})
        elif out and line.startswith("  ") and len(out[-1]["body"]) < 600:
            out[-1]["body"] += line.strip() + " "
    return out


def findings_of(receipt):
    try:
        return parse_findings(review_pin.read_final_response(review_pin.resolve_log(receipt.get("logFile"))))
    except (OSError, review_pin.Refused):
        return []


def findings_strict(receipt):
    """The receipt's findings from a final response read to its end that declares its HIGHEST level; an
    unreadable, absent or cut response raises Indeterminate (no evidence is not a clean verdict)."""
    try:
        text, cut = review_pin.read_final_response_complete(review_pin.resolve_log(receipt.get("logFile")))
    except (OSError, review_pin.Refused) as exc:
        raise Indeterminate("the transcript of %s cannot be read: %s" % (receipt.get("jobId"), exc)) from exc
    if cut or not text.strip() or not review_pin.highest(text):
        raise Indeterminate("the review response of %s is absent, cut or has no HIGHEST line" % receipt.get("jobId"))
    found = parse_findings(text)
    declared = review_pin.highest(text)
    # Every rendered finding must be accounted for, and the worst one read must be the one declared: a finding in a
    # shape the parser cannot read would otherwise vanish and shift every later ordinal.
    rendered = sum(1 for line in text.splitlines() if RENDERED_RE.match(line.strip()))
    worst = min((f["level"] for f in found), default="none")
    if rendered != len(found) or worst != declared:
        raise Indeterminate("the review response of %s renders %d findings, %d could be read, worst %s against "
                            "HIGHEST %s" % (receipt.get("jobId"), rendered, len(found), worst, declared))
    return found


# ---------------------------------------------------------------------------- one-pass

def one_pass(kind, todo, section, manifest, candidate, prompt, prompt_sha=""):
    """A refusal reason, or None. Only a creditable earlier pass (receipt_complete) counts: an incomplete one
    never blocks its retry. A prompt carrying `rejected: <finding> because <evidence>` is the adjudication of
    a rejected finding on unchanged code and runs, unless it is the same prompt sent again."""
    if kind not in NON_PLAN:
        return None
    rejected = bool(REJECTED_RE.search(prompt or ""))
    for r in section_receipts(manifest, todo, section):
        if r.get("kind") != kind or candidate_of(r) != tuple(candidate):
            continue
        # The pending reservation is read before completion, and completion is read fresh (not the value cached
        # when the manifest was read), as spent_passes does: a broker that publishes success between the two reads
        # is then seen by the second, so a pass that will count is never missed by both.
        if review_pin._pending_success(r):
            return ("a %s pass on this candidate (%s) succeeded and is still publishing its status; wait for it "
                    "instead of running it again" % (kind, r.get("jobId")))
        if not review_pin.receipt_complete({k: v for k, v in r.items() if k != "_complete"}):
            continue
        if rejected and r.get("prompt_sha256") != prompt_sha:
            continue
        return ("a %s pass already returned on this candidate (%s, HEAD %s)%s; change the candidate, or name "
                "each finding you reject as `rejected: <finding> because <evidence>` to have it judged again"
                % (kind, r.get("jobId"), str(r.get("head"))[:10],
                   " with this same prompt" if rejected else ""))
    return None


# ---------------------------------------------------------------------------- design-gate

def common_dir(root):
    out = git(root, "rev-parse", "--path-format=absolute", "--git-common-dir")
    return os.path.realpath(out.strip()) if out and out.strip() else None


def same_repository(root, other, other_common=None):
    """Whether a ledger row's repository is this one: by the git common directory the design hook recorded
    (`repo_common_dir`, which survives removing the worktree that wrote the row), else by asking git in its path."""
    mine = common_dir(root)
    if mine is None:
        return False
    if other_common:
        return os.path.realpath(other_common) == mine
    return os.path.isdir(other) and common_dir(other) == mine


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
                repo = (str(e.get("repo", "")), str(e.get("repo_common_dir") or ""))
                if repo not in mine:
                    mine[repo] = same_repository(root, repo[0], repo[1])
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


def follow_up_names_design(text, section, sha, continued=(), parent=""):
    """True when a section spawned by `section` holds an open item naming `design <sha12>`: a section of `text`,
    or of a file it continues in (`continued`: (name, text) pairs) whose provenance line links `parent`, the file
    name of `text`."""
    spawn = re.compile(r"^>\s*\*\*Spawned-by:\*\*\s*section\s+0*%s\b" % re.escape(str(section)))
    blocks = [(lines, None) for _n, _t, lines in todo_fence.section_blocks(text, unmasked=True)]
    blocks += [(lines, name) for name, cont in continued
               for _n, _t, lines in todo_fence.section_blocks(cont, unmasked=True)]
    for lines, name in blocks:
        own = [l for l in lines if spawn.match(l) and (todo_fence.spawned_from_elsewhere(l) == (name is not None))
               and (name is None or (parent and "](%s" % parent in l))]
        if own and any(
                l.lstrip().startswith("- [ ]") and ("design %s" % sha[:12]) in l for l in lines):
            return True
    return False


def stamp_design_issue(todo, section, manifest, root, pin, staged_text, ledger=None, continued=()):
    """The stamp's design predicate: None, or why the stamp is refused. Report-only until design-gate's replay
    is recorded. In the endgame (the section's cap minus ENDGAME_MARGIN passes spent) a staged follow-up naming the design meets it."""
    found = design_open(todo, section, manifest, root, pin, ledger)
    if found is None:
        return None
    design, why = found
    if endgame_or_false(manifest, todo, section) and follow_up_names_design(staged_text, section, design["design_sha256"], continued,
                                                                                os.path.basename(todo)):
        return None
    if not mechanics.decide("design-gate", "refuse stamp: " + why, {"todo": todo, "section": section},
                            root=root, log=_log(root)):
        return None
    hint = (" (past %d passes: file it as a `- [ ]` item naming `design %s` in a `Spawned-by: section %s (review)` "
            "section)" % (endgame_at(manifest, todo, section), design["design_sha256"][:12], section)) if endgame_or_false(manifest, todo, section) else ""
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

ENDGAME_MARGIN = 3   # from the section's cap minus this the cap rules own the section and the new refusals step aside


def endgame_at(manifest, todo, section):
    """The spend from which the cap rules own the section: its own cap (20, or 55 on the kernel and boot tier;
    operator, 2026-11-29) minus ENDGAME_MARGIN."""
    return review_pin.section_cap(review_pin.load_pin(), manifest, todo, section) - ENDGAME_MARGIN


def endgame(manifest, todo, section):
    """True only for a verified spend at or past the section's endgame. An unknown spend or cap raises
    Indeterminate: callers that refuse keep their refusals (no waiver on an unknown count)."""
    try:
        return review_pin.spent_passes(manifest, todo, section) >= endgame_at(manifest, todo, section)
    except (review_pin.Refused, OSError) as exc:
        raise Indeterminate("the spend cannot be read: %s" % exc) from exc


def endgame_or_false(manifest, todo, section):
    try:
        return endgame(manifest, todo, section)
    except Indeterminate:
        return False


def redesign_of(prompt):
    """The trigger a plan names on the first non-blank line of its body (after the marker line), or None. A
    `Redesign of:` line quoted later in a plan's history is not a declaration."""
    lines = (prompt or "").splitlines()[1:]
    first = next((ln.strip() for ln in lines if ln.strip()), "")
    m = REDESIGN_RE.match(first)
    return m["trigger"] if m else None


def inherit_base(root, todo, section, manifest, prompt, design_sha, explicit_base):
    """(base or "", refusal or None) for a plan dispatch. Only a redesign plan or a hooked design plan that is
    not the section's first inherits: the start it finds (review_pin.section_start, with the owed base winning),
    which must be on the candidate's history, or an explicit REVIEW_BASE that is."""
    if not (redesign_of(prompt) or design_sha):
        return "", None
    start = review_pin.section_start(manifest, todo, section)
    if not start:
        return "", None              # the section's first plan: it opens the section as today
    start = review_pin.section_base(root, todo, section, start)
    # Ancestry has three answers: on history, off history (git exits 1), or unknown (a timeout or another exit),
    # and only "off" lets an override replace the start; an unknown answer is reported, never read as "off".
    try:
        if is_ancestor(root, start, "HEAD"):
            return start, None         # the start stands while it is on the candidate's history, whatever is given
    except Indeterminate as exc:
        return "", "whether the section's start %s is on the candidate's history could not be read (%s)" % (
            start[:10], exc)
    oid = (git(root, "rev-parse", "--quiet", "--verify", "%s^{commit}" % explicit_base) or "").strip() \
        if explicit_base else ""
    try:
        if oid and is_ancestor(root, oid, "HEAD"):
            return oid, None           # history was rewritten: the writer names the start again
    except Indeterminate as exc:
        return "", "whether REVIEW_BASE %s is on the candidate's history could not be read (%s)" % (oid[:10], exc)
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


# Every judge call of one gate subcommand (`check`'s spiral batches, `scope`) shares this budget: the dispatcher
# holds the section lock meanwhile, so a slow or uncached judge costs at most this before the gate takes its
# undecided path (admit, as before the gate existed). Cached answers return at once.
GATE_BUDGET_SECS = 90

_FIX_COMMITS, _PATH_AT = {}, {}


def fix_commits(root, prev_head, head):
    """The commits prev_head..head, read once per wave."""
    key = (str(root), prev_head, head)
    if key not in _FIX_COMMITS:
        _FIX_COMMITS[key] = set(git_strict(root, "rev-list", "%s..%s" % (prev_head, head)).split())
    return _FIX_COMMITS[key]


def path_at(root, head, path):
    """Whether path exists at head. ls-tree exits 0 with nothing for an absent path, and non-zero when a tree
    cannot be read (Indeterminate)."""
    key = (str(root), head, path)
    if key not in _PATH_AT:
        _PATH_AT[key] = bool(git_strict(root, "ls-tree", "--name-only", head, "--", ":(literal)" + path).strip())
    return _PATH_AT[key]


def last_fix_lines_many(root, prev_head, head, path, ranges):
    """The lines within `ranges` [(a, b)] of path at head whose commit is in prev_head..head, from ONE blame of
    every range (git blame takes several -L). A git failure raises Indeterminate; a path absent at head is no
    attributable line."""
    if not ranges or not path_at(root, head, path):
        return set()
    commits = fix_commits(root, prev_head, head)
    args = []
    for a, b in sorted(set(ranges)):
        args += ["-L", "%d,%d" % (a, b)]
    blame = git_strict(root, "blame", "--porcelain", *args, head, "--", path)
    hits = set()
    for line in blame.splitlines():
        parts = line.split()
        if len(parts) >= 3 and len(parts[0]) == 40 and parts[1].isdigit() and parts[0] in commits:
            hits.add(int(parts[2]))
    return hits


def last_fix_lines(root, prev_head, head, path, a, b):
    """Line numbers a..b of path at head whose commit is in prev_head..head."""
    return sorted(n for n in last_fix_lines_many(root, prev_head, head, path, [(a, b)]) if a <= n <= b)


# The judge answers positionally: entry i of each list answers new finding i of the request, so an answer that
# skips, repeats or adds a finding cannot be expressed; the validator checks the lengths and indices.
SPIRAL_SCHEMA = {
    "type": "object", "additionalProperties": False, "required": ["repeats", "classes"],
    "properties": {"repeats": {"type": "array", "items": {"type": ["integer", "null"]}},
                   "classes": {"type": "array", "items": {"type": "string"}}}}
SPIRAL_QUESTION = ("A review chain for one roadmap section. Each NEW finding sits in lines the previous fix added. "
                   "Answer with two lists, one entry per NEW finding in order: repeats[i] is the index of the EARLIER "
                   "finding whose defect class NEW finding i repeats (the same kind of mistake, even in different "
                   "words or a different function), or null when it is a new class; classes[i] names its class in a "
                   "few words. Do not grade, rank or drop findings.")
NEW_BATCH_CHARS = 5000
EARLIER_CHUNK_CHARS = 5000
EARLIER_CHUNKS = 10            # per request, with one new-findings batch: under the judge's 40-excerpt, 60,000-character limit
BODY_CHARS = 200
# Where the gates keep their own files when the dispatcher runs them (the mechanics report): the reviews directory,
# which no review candidate covers, so a gate's files never change the candidate it judges (set by --state-dir).
STATE_DIR = None


def _state_path(root, name):
    return Path(STATE_DIR) / name if STATE_DIR else Path(root) / ".claude" / "state" / name


def _log(root):
    return _state_path(root, "mechanics-report.jsonl")


def dirty_paths(receipt):
    """The paths that differed from the receipt's head when it launched, or None when that is unknown (an
    overflowed list, or a dirty receipt from before the field existed). A clean receipt has none."""
    if receipt.get("worktree_sha256") == review_pin.CLEAN_WORKTREE:
        return set()
    value = receipt.get("dirty_paths")
    if receipt.get("dirty_overflow") is not False or not isinstance(value, list):
        return None
    return {p for p in value if isinstance(p, str)}


def _version(pairs):
    """A trigger's version: the sorted (new end, earlier end) pairs, each end (receipt jobId, finding ordinal).
    Titles, paths and the judge's class names never enter it, so rewording keeps the version."""
    return hashlib.sha256(json.dumps(sorted(pairs)).encode()).hexdigest()[:12]


def _batches(items, limit, render):
    """Split items into consecutive batches whose rendered text stays under `limit`; every item is in one."""
    out, cur, size = [], [], 0
    for it in items:
        text = render(len(cur), it)
        if cur and size + len(text) + 1 > limit:
            out.append(cur)
            cur, size = [], 0
            text = render(0, it)
        cur.append(it)
        size += len(text) + 1
    if cur:
        out.append(cur)
    return out


def _render_new(i, f):
    return ("%d. %s (%s)" % (i, f["title"], f["body"]))[:NEW_BATCH_CHARS // 2]


def evaluate_receipt(receipt, prev_head, earlier, root, pin, ask, deadline=None):
    """The trigger this receipt raises ({"version", "pairs", "repeats"}) or {} for a clean verdict. Raises
    Indeterminate when any evidence is incomplete or any judge batch fails: nothing is decided then.
    `earlier` is [(jobId, ordinal, title, body)], newest first."""
    dirty = dirty_paths(receipt)
    if dirty is None:
        if any(review_pin.blocks(pin, f["level"]) and f["locs"] for f in findings_strict(receipt)):
            raise Indeterminate("unattributable: %s reviewed uncommitted changes with no record of which paths"
                                % receipt.get("jobId"))
        return {}                         # nothing blocking to attribute: a checked negative
    blocking = [f for f in findings_strict(receipt) if review_pin.blocks(pin, f["level"]) and f["locs"]
                and not any(p in dirty for p, _a, _b in f["locs"])]
    # One blame per path for every range the findings cite, then each finding takes its own lines back.
    by_path = {}
    for f in blocking:
        for p, a, b in f["locs"]:
            by_path.setdefault(p, []).append((a, b))
    blamed = {p: last_fix_lines_many(root, prev_head, receipt["head"], p, rs) for p, rs in by_path.items()}
    new = []
    for f in blocking:
        fixed = [(p, n) for p, a, b in f["locs"] for n in sorted(blamed[p]) if a <= n <= b]
        if fixed:
            new.append(dict(f, fixed=fixed, body=f["body"][:BODY_CHARS]))
    if not new:
        return {}                         # nothing attributable: the section's history is never read
    if callable(earlier):
        earlier = earlier()
    if not earlier:
        return {}
    # The earlier findings go in groups of up to EARLIER_CHUNKS excerpts, every one of them sent: a new finding is
    # a repeat when any group names its match, and "no repeat" needs every group to have answered.
    groups, chunks, chunk = [], [], []
    for item in earlier:
        text = "%s -- %s" % (item[2][:300], item[3][:BODY_CHARS])
        if chunk and sum(len(c[1]) + 8 for c in chunk) + len(text) > EARLIER_CHUNK_CHARS:
            chunks.append(chunk)
            chunk = []
            if len(chunks) == EARLIER_CHUNKS:
                groups.append(chunks)
                chunks = []
        chunk.append((item, text))
    if chunk:
        chunks.append(chunk)
    if chunks:
        groups.append(chunks)
    pairs, repeats = [], []
    for batch in _batches(new, NEW_BATCH_CHARS, _render_new):
        text = "\n".join(_render_new(i, f) for i, f in enumerate(batch))
        n = len(batch)
        matched = [None] * n
        for group in groups:
            if all(m is not None for m in matched):
                break              # every finding of this batch has its match: later groups cannot change one
            flat = [it for c in group for it in c]
            shown = len(flat)
            earlier_ev, k = [], 0
            for ci, c in enumerate(group):
                earlier_ev.append(mechanics.excerpt("earlier-findings-%d" % ci,
                                                    "\n".join("%d. %s" % (k + j, t) for j, (_it, t) in enumerate(c))))
                k += len(c)

            def accept(answer, n=n, shown=shown):
                r, cl = answer["repeats"], answer["classes"]
                return (len(r) == n and len(cl) == n and all(x is None or 0 <= x < shown for x in r)
                        and all(isinstance(x, str) and x.strip() for x in cl))
            answer = (ask or mechanics.ask)("spiral-detector", SPIRAL_QUESTION,
                                            [mechanics.excerpt("new-findings", text)] + earlier_ev, SPIRAL_SCHEMA,
                                            root=root, accept=accept, deadline=deadline)
            if answer is None:
                raise Indeterminate("the judge gave no valid answer for %s" % receipt.get("jobId"))
            for i, (x, cls) in enumerate(zip(answer["repeats"], answer["classes"])):
                if x is not None and matched[i] is None:
                    matched[i] = (flat[x][0], cls)
        for f, m in zip(batch, matched):
            if m is None:
                continue
            old, cls = m
            pairs.append([[receipt.get("jobId", ""), f["ordinal"]], [old[0], old[1]]])
            repeats.append([f["title"], old[2], cls, f["fixed"][:6]])
    if not pairs:
        return {}
    return {"version": _version(pairs), "pairs": pairs, "repeats": repeats}


def cleared(rows, pin):
    """Trigger ids a complete plan pass ended below blocking with `Redesign of: <id>` has cleared."""
    return {r.get("redesign_of") for r in rows if r.get("kind") == "plan" and r["_complete"]
            and r.get("redesign_of") and r.get("highest") and not review_pin.blocks(pin, r["highest"])}


def newest_wave(rows, root):
    """(head, its complete non-plan receipts, the previous reviewed head that is its ancestor), or None."""
    heads = reviewed_heads(rows)
    if len(heads) < 2:
        return None
    head = heads[-1]
    prev = None
    for h in reversed(heads[:-1]):
        if is_ancestor(root, h, head):
            prev = h
            break
    if prev is None:
        return None
    wave = [r for r in rows if r.get("head") == head and r.get("kind") in WAVE_KINDS and r["_complete"]]
    return head, wave, prev


def spiral(kind, todo, section, manifest, root, pin, ask=None, deadline=None):
    """(refusal or None, detail) for a round dispatch. Stateless: the newest reviewed head's blocking findings in
    lines the fix before it added are matched against every earlier finding of the section, and a valid answer
    naming a repeat refuses until a clean plan pass opens `Redesign of: <trigger id>`. Nothing is stored: the
    decision is made again from the receipts at every round dispatch (the judge's cache makes a repeat free), and
    any failure (an unreadable input, a git error, a failed or invalid judge answer) admits the round, as before
    this gate existed (the operator rule for every smart mechanic)."""
    if kind != "round":
        return None, None
    global _GATE_DEADLINE
    outer = _GATE_DEADLINE
    if deadline is not None:
        _GATE_DEADLINE = deadline if outer is None else min(deadline, outer)
    try:
        rows = section_receipts(manifest, todo, section, strict=True)
        found = newest_wave(rows, root)
        if found is None:
            return None, None
        head, wave, prev = found
        heads = reviewed_heads(rows)
        earlier_rows = [o for o in rows if o.get("head") in heads[:heads.index(head)] and o["_complete"]
                        and o.get("kind") in WAVE_KINDS]
        loaded = []

        def earlier():
            """Every earlier finding of the section, newest first, read only when a receipt of this wave has a
            blocking finding to compare (a clean wave reads no history), once, and within the gate budget."""
            if not loaded:
                out = []
                for o in reversed(earlier_rows):
                    if _GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE:
                        raise Indeterminate("the gate budget is spent")
                    out += [(o["jobId"], f["ordinal"], f["title"], f["body"]) for f in findings_strict(o)]
                loaded.append(out)
            return loaded[0]
        done = cleared(rows, pin)
        for r in wave:
            result = evaluate_receipt(r, prev, earlier, root, pin, ask, deadline)
            if not result:
                continue
            trigger = "%s#%s" % (r.get("jobId", ""), result["version"])
            if trigger in done:
                continue
            lines = "; ".join("%s (%s) repeats \"%s\" at %s" % (new, cls, old,
                                                               ", ".join("%s:%d" % tuple(x) for x in fixed[:4]))
                              for new, old, cls, fixed in result["repeats"])
            return ("the previous fix repeated an earlier finding class: %s. Write a replacement design and send "
                    "it to a plan pass whose body opens with `Redesign of: %s` before the next round"
                    % (lines, trigger), {"trigger": trigger})
    except Indeterminate as exc:
        print("review_gates: spiral-detector could not decide (%s); the round runs as before" % exc,
              file=sys.stderr)
        return None, {"indeterminate": str(exc)}       # admitted, but undecided: a replay must not count it clean
    finally:
        _GATE_DEADLINE = outer
    return None, None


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
        if _GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE:
            break                         # the gate budget is spent: the rejections read so far are the evidence
        # Only the prompt, before the first heading, can hold the writer's `rejected:` lines: the transcript is
        # streamed and left at that heading, never read whole.
        try:
            for line in review_pin._transcript_lines(review_pin.resolve_log(r.get("logFile"))):
                if line.startswith("# ") or (_GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE):
                    break
                if REJECTED_RE.match(line):
                    out.append(line.strip())
        except (OSError, review_pin.Refused):
            continue
    # The ledger is opened only with budget left, without blocking (a FIFO or device in its place fails at once), and
    # only as a regular file; its lines are read under the same deadline.
    if _GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE:
        return list(dict.fromkeys(out))
    try:
        import stat as _stat
        fd = os.open(Path(root) / ".claude" / "state" / "finding-triage.jsonl", os.O_RDONLY | os.O_NONBLOCK)
        if not _stat.S_ISREG(os.fstat(fd).st_mode):
            os.close(fd)
            return list(dict.fromkeys(out))
        os.set_blocking(fd, True)
        with os.fdopen(fd, encoding="utf-8") as fh:
            for line in fh:
                if _GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE:
                    break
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


def scope(kind, todo, section, manifest, root, paths, ask=None, deadline=None):
    """The preamble the dispatcher prepends to the prompt, or ""."""
    text = section_text(root, todo, section)
    if text is None:
        return ""
    rows = section_receipts(manifest, todo, section)
    # Titles are collected receipt by receipt and the reading stops at MAX_EARLIER or the gate budget, so a long
    # chain never has every transcript scanned after the scope judge could no longer run.
    earlier = []
    for r in rows:
        if len(earlier) >= MAX_EARLIER or (_GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE):
            break
        if r["_complete"]:
            for f in findings_of(r):
                if f["title"] not in earlier:
                    earlier.append(f["title"])
    earlier = earlier[:MAX_EARLIER]
    if _GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE:
        return ""                         # the budget is spent: no scope, and no more evidence is read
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
    answer = (ask or mechanics.ask)("review-scope", question, evidence, SCOPE_SCHEMA, root=root, deadline=deadline,
                                    accept=lambda a: bool(a["threat_model"].strip())
                                    and all(isinstance(c, str) and c.strip() for c in a["rejected_classes"]))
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
    global _GATE_DEADLINE
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check")
    c.add_argument("kind"); c.add_argument("todo"); c.add_argument("section")
    c.add_argument("--manifest", required=True); c.add_argument("--candidate", required=True)
    c.add_argument("--prompt-file", required=True); c.add_argument("--prompt-sha", default="")
    c.add_argument("--design-sha", default=""); c.add_argument("--explicit-base", default="")
    # The spend and cap the dispatcher's locked admission already computed: given, check takes the endgame
    # decision from them instead of scanning the whole manifest again under the section lock.
    c.add_argument("--spent", type=int, default=None); c.add_argument("--cap", type=int, default=None)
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
    if args.cmd in ("check", "scope"):
        # One budget from here, repository discovery included, for everything the subcommand does.
        _GATE_DEADLINE = time.monotonic() + GATE_BUDGET_SECS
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
        # No endgame step-aside here: refusing a concurrent pass costs nothing and is always right, and near the
        # cap two admitted callers could both spend the last slot (round review of section 77, 2026-11-29).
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
            sys.stdout.write(scope(args.kind, args.todo, args.section, args.manifest, root, paths,
                                   deadline=_GATE_DEADLINE))
        except Exception as exc:  # noqa: BLE001  fail-direction: no scope is today's prompt
            print("review_gates: scope skipped (%s)" % exc, file=sys.stderr)
        return 0
    return check(args, root)


def check(args, root):
    """Prints the receipt fields this pass records (key=value lines) and exits 0, or exits 4 refused. One budget,
    GATE_BUDGET_SECS from entry, bounds every gate's git reads and judge calls together."""
    global _GATE_DEADLINE
    if _GATE_DEADLINE is None:          # called directly (tests); the CLI set it before repository discovery
        _GATE_DEADLINE = time.monotonic() + GATE_BUDGET_SECS
    try:
        pin = review_pin.load_pin()
    except Exception as exc:  # noqa: BLE001  fail-direction: the pin check before this already refuses a bad pin
        print("review_gates: gates skipped, the pin cannot be read (%s)" % exc, file=sys.stderr)
        return 0
    prompt = _read(args.prompt_file)
    if args.spent is not None and args.cap is not None:
        endgame_from = args.cap - ENDGAME_MARGIN
        late = args.spent >= endgame_from
    else:
        endgame_from = None
        late = endgame_or_false(args.manifest, args.todo, args.section)
    fields = {}
    if args.kind == "plan":
        trigger = redesign_of(prompt)
        if trigger:
            fields["redesign_of"] = trigger
        base, why = inherit_base(root, args.todo, args.section, args.manifest, prompt, args.design_sha,
                                 args.explicit_base)
        if why and late:
            # Past the endgame the refusal steps aside, but the plan still records the start it found, so no reader
            # falls back to this plan's head; the next pass meets the existing rewritten-history refusal instead.
            base = review_pin.section_base(root, args.todo, args.section,
                                           review_pin.section_start(args.manifest, args.todo, args.section))
            print("review_gates: %s; past %d passes the plan runs, keeping the recorded start" % (
                why, endgame_from if endgame_from is not None else endgame_at(args.manifest, args.todo, args.section)),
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
             ("spiral-detector", lambda: spiral(args.kind, args.todo, args.section, args.manifest, root, pin,
                                                deadline=_GATE_DEADLINE))]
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
                  "rules decide: %s" % (use, endgame_from if endgame_from is not None
                                        else endgame_at(args.manifest, args.todo, args.section), why), file=sys.stderr)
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
