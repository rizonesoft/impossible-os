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
- spiral-detector (judge, and a count): a round is refused when two consecutive fixes landed the same finding
  class (a blocking finding in lines the newest fix added repeats one the wave before raised in lines its own fix
  added), when three rounds passed without a fall in blocking findings (the plateau), or while such a stop is in
  force (the ledger beside the manifest, review_pin.active_stop, which the stamp gate reads too). A first stop
  admits a plan pass opening `Redesign of: <trigger>` with `Replaces:`, `Class:` and `Regression:` lines, or a
  filed follow-up; a stop after a cleared redesign (its class back, or a second plateau) admits only the
  follow-up, which the dispatcher files.

Nothing here writes a receipt or counts a pass. The judge only matches findings into classes; it never grades,
sorts or drops one.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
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
FINDING_RE = re.compile(r"^- \[(?P<sev>[a-z]+)\] \[?(?P<level>P[123])\]?"
                        r"(?:\[(?!fix-range\]|settled\])[a-z-]+\])?:? ?(?P<title>.+?)"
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


def git(root, *args, timeout=60, env=None):
    if _GATE_DEADLINE is not None:
        left = _GATE_DEADLINE - time.monotonic()
        if left <= 0:
            return None                   # the gate budget is spent: an unread answer, as for a failed git
        timeout = min(timeout, left)
    try:
        out = subprocess.run(["git", *args], cwd=str(root), capture_output=True, text=True, timeout=timeout,
                             env=env)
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
        _refresh_complete(rows, strict, review_pin._checkout_of(manifest))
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
    _refresh_complete(rows, strict, review_pin._checkout_of(manifest))
    return rows


_SECTION_ROWS = {}


def _refresh_complete(rows, strict, root=None):
    for idx, e in enumerate(rows):
        e = review_pin._located(e, root)
        e.pop("_complete", None)
        try:
            e["_complete"] = review_pin.receipt_complete(e)
        except review_pin.Refused as exc:
            if strict:
                raise Indeterminate(str(exc)) from exc
            e["_complete"] = False
        rows[idx] = e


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
        return parse_findings(review_pin.read_final_response(review_pin.receipt_log(receipt)))
    except (OSError, review_pin.Refused):
        return []


def findings_strict(receipt):
    """The receipt's findings from a final response read to its end that declares its HIGHEST level; an
    unreadable, absent or cut response raises Indeterminate (no evidence is not a clean verdict)."""
    try:
        text, cut = review_pin.read_final_response_complete(review_pin.receipt_log(receipt))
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
FILE_BUDGET_SECS = 120      # at most this long for the stop's filing, and never past the dispatch budget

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


def repo_path(root, head, path):
    """The repository path a finding cites: a relative path as written; an absolute one (the reviewer's own
    checkout, which may since have moved) as its longest suffix that exists at head, or None when no suffix does
    (a file outside the repository, which no fix in it can have added)."""
    if not path.startswith("/"):
        return path
    parts = [x for x in path.split("/") if x]
    for i in range(len(parts)):
        candidate = "/".join(parts[i:])
        if path_at(root, head, candidate):
            return candidate
    return None


def blocking_findings(receipt, pin):
    """Every blocking finding of the receipt, each with `fixed` set to the lines it cites, attributed or not."""
    return [dict(f, fixed=[(p, a) for p, a, _b in f["locs"]], body=f["body"][:BODY_CHARS])
            for f in findings_strict(receipt) if review_pin.blocks(pin, f["level"])]


def attributable(receipt, prev_head, root, pin):
    """The receipt's blocking findings that sit in lines the fix prev_head..its head added, each with `fixed`
    [(path, line)]. Raises Indeterminate when that cannot be told (an unreadable transcript, a git failure, or a
    blocking finding in a receipt that reviewed uncommitted changes with no record of which paths)."""
    dirty = dirty_paths(receipt)
    if dirty is None:
        if any(review_pin.blocks(pin, f["level"]) and f["locs"] for f in findings_strict(receipt)):
            raise Indeterminate("unattributable: %s reviewed uncommitted changes with no record of which paths"
                                % receipt.get("jobId"))
        return []                         # nothing blocking to attribute: a checked negative
    blocking = []
    for f in findings_strict(receipt):
        if not (review_pin.blocks(pin, f["level"]) and f["locs"]):
            continue
        locs = [(q, a, b) for q, a, b in ((repo_path(root, receipt["head"], p), a, b) for p, a, b in f["locs"]) if q]
        if locs and not any(p in dirty for p, _a, _b in locs):
            blocking.append(dict(f, locs=locs))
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
    return new


def evaluate_receipt(receipt, prev_head, earlier, root, pin, ask, deadline=None, new=None):
    """The trigger this receipt raises ({"version", "pairs", "repeats"}) or {} for a clean verdict. Raises
    Indeterminate when any evidence is incomplete or any judge batch fails: nothing is decided then.
    `earlier` is [(jobId, ordinal, title, body)] (or a callable returning it), the findings a repeat may match."""
    if new is None:                       # `new`: this receipt's attributable findings, when already read
        new = attributable(receipt, prev_head, root, pin)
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
    """Trigger ids a complete plan pass ended below blocking with `Redesign of: <id>` has cleared, each with the
    index of that plan in `rows` (the newest one for a trigger)."""
    out = {}
    for i, r in enumerate(rows):
        if (r.get("kind") == "plan" and r["_complete"] and r.get("redesign_of") and r.get("highest")
                and not review_pin.blocks(pin, r["highest"])):
            out[r["redesign_of"]] = i
    return out


def _ancestor_before(heads, k, root):
    """The newest reviewed head before heads[k] that is its ancestor, or None."""
    for h in reversed(heads[:k]):
        if is_ancestor(root, h, heads[k]):
            return h
    return None


def latest_candidate(rows, head):
    """The complete wave-kind receipts on `head` that reviewed its newest candidate (head, index tree and working
    tree): an earlier revision reviewed on the same head was fixed in the tree before the next pass, so its
    findings are superseded and never compared (completion pass of the spiral detector's threshold)."""
    on = [r for r in rows if r.get("head") == head and r.get("kind") in WAVE_KINDS and r["_complete"]]
    return [r for r in on if candidate_of(r) == candidate_of(on[-1])] if on else []


# Three rounds in a row that do not lower the section's fewest blocking findings stop the chain (operator,
# 2026-12-04: section 92 fell from 13 P2 to 2 by round 6 and held at 2 to 4 through round 18).
PLATEAU_ROUNDS = 3


def round_counts(rows, pin):
    """[(receipt, blocking findings)] of the complete round receipts in `rows`, in order, one per job. A round
    whose recorded HIGHEST does not block counts 0 unread, and when the newest round is such a round nothing is
    read at all (a chain whose last round is clean cannot be on a plateau)."""
    rounds, seen = [], set()
    for r in rows:
        if r.get("kind") == "round" and r["_complete"] and r.get("jobId") not in seen:
            seen.add(r.get("jobId"))
            rounds.append(r)

    def clean(r):
        return bool(r.get("highest")) and not review_pin.blocks(pin, r["highest"])
    if not rounds or clean(rounds[-1]):
        return []
    return [(r, 0 if clean(r) else sum(1 for f in findings_strict(r) if review_pin.blocks(pin, f["level"])))
            for r in rounds]


def plateau(counts, rounds=PLATEAU_ROUNDS):
    """The newest round receipt when it still has a blocking finding and `rounds` rounds have passed since the
    first round that reached the fewest blocking findings so far, else None. A clean round starts the count again:
    blocking findings after it are a new run of fixes, which may still be falling (0, 8, 5, 2 is no plateau)."""
    last_clean = max((i for i, (_r, b) in enumerate(counts) if b == 0), default=-1)
    counts = counts[last_clean + 1:]
    best, at = None, None
    for i, (_r, b) in enumerate(counts):
        if best is None or b < best:
            best, at = b, i
    if not counts or counts[-1][1] == 0 or len(counts) - 1 - at < rounds:
        return None
    return counts[-1][0]


def redesign_claims(manifest, todo, section):
    """{trigger: {class, replaces, regression}} from the newest redesign record of each trigger."""
    out = {}
    for r in review_pin.stop_records(manifest, todo, section):
        if r.get("type") == "redesign" and r.get("trigger"):
            out[r["trigger"]] = r
    return out


REDESIGN_FIELDS = ("Replaces", "Class", "Regression")


def redesign_fields(prompt):
    """{field: value} of the `Replaces:`, `Class:` and `Regression:` lines a redesign plan carries (first of each)."""
    out = {}
    for line in (prompt or "").splitlines():
        m = re.match(r"^\s*(Replaces|Class|Regression):\s*(\S.*?)\s*$", line)
        if m and m[1] not in out:
            out[m[1]] = m[2]
    return out


# The smart exit (operator, 2026-12-04): when a chain stops, the judge sorts each open blocking finding. A chain
# whose open findings are all nit-picking has ended: its rounds stop and it stamps with nothing filed.
VERDICTS = ("mechanism", "outside", "nit")
EXIT_SCHEMA = {
    "type": "object", "additionalProperties": False, "required": ["verdicts", "reasons"],
    "properties": {"verdicts": {"type": "array", "items": {"type": "string", "enum": list(VERDICTS)}},
                   "reasons": {"type": "array", "items": {"type": "string"}}}}
EXIT_ENTRY_CHARS = 1500       # one finding as the sort shows it: title plus the start of its body
EXIT_QUESTION = ("A review chain for one roadmap section stopped: its fixes kept landing the same kind of finding, or "
                 "its blocking findings stopped falling. Sort each OPEN finding below, one entry per finding in order. "
                 "verdicts[i] is 'mechanism' when it is a real defect in a mechanism this section builds (a user or "
                 "the system would hit it, and ending it needs that mechanism changed), 'outside' when it is a real "
                 "defect that belongs to other code or another section, and 'nit' when there is no real defect: "
                 "wording, style, naming, or a contrived sequence nothing in the system produces. This repository's "
                 "rule for heuristic text checks (todo/answers.md Q39): they guard against honest mistakes, and a "
                 "finding that needs input written on purpose to fool the check is nit-picking. The section's own "
                 "text and its recorded decisions, when given, set its threat model. reasons[i] says why in one "
                 "sentence. When unsure between nit and a real defect, it is a real defect.")


SCOPE_TAG_RE = re.compile(r"^\[(?:fix-range|settled)\]\s*")  # parser-allow: the reviewer's own scope tag


def stop_findings(receipts, pin):
    """The open blocking findings a stop leaves, one per title across `receipts` (the wave that stopped), each a
    dict with the fields review_spawn files: title, level, kind, head, loc, rec. Raises Indeterminate when a
    receipt cannot be read."""
    out, at = [], {}
    rank = {"P1": 0, "P2": 1, "P3": 2}
    for r in receipts:
        for f in findings_strict(r):
            title = SCOPE_TAG_RE.sub("", f["title"]).rstrip(".").strip()
            if not review_pin.blocks(pin, f["level"]):
                continue
            # One entry per title, at the strongest level any pass of the wave declared it.
            if title.lower() in at and rank.get(f["level"], 9) >= rank.get(out[at[title.lower()]]["level"], 9):
                continue
            body = f["body"]
            rec = body[body.index("Recommendation:") + len("Recommendation:"):].strip() \
                if "Recommendation:" in body else ""
            loc = ", ".join("%s:%d" % (p, a) + ("-%d" % b if b != a else "") for p, a, b in f["locs"])
            entry = {"title": title, "level": f["level"], "kind": r.get("kind", ""),
                     "head": str(r.get("head", ""))[:9], "loc": loc, "rec": rec[:600], "body": body[:BODY_CHARS * 3]}
            if title.lower() in at:
                out[at[title.lower()]] = entry
            else:
                at[title.lower()] = len(out)
                out.append(entry)
    return out


def _worktree_read(root, path):
    try:
        return (Path(root) / path).read_text(encoding="utf-8")
    except OSError:
        return None


def at_head(root, head):
    """A reader of repository files as they stood at `head` (None for a path git cannot show there)."""
    def read(path):
        try:
            return git_strict(root, "show", "%s:%s" % (head, path))
        except Indeterminate:
            return None
    return read


def exit_context(root, todo, section, read=None):
    """The excerpts that set a section's threat model for the sort: its own text and the todo/answers.md
    decisions recorded against it (a `## Qn (<domain>/<TODO-NN> \u00a7<section>...)` heading). `read(path)` gives a
    file's text (default: the working tree; the replay reads both as they stood at the reviewed head)."""
    read = read or (lambda path: _worktree_read(root, path))
    out = []
    body = read(str(todo))
    if body is not None:
        # The shared heading and boundary rules (todo_fence), with the line numbers kept for the excerpt's label.
        scan = todo_fence.scan_text(body)
        lines, heads = scan.lines, [i for i, (l, masked) in enumerate(zip(scan.lines, scan.mask))
                                    if not masked and todo_fence.is_h2(l)]
        start = next((i for i in heads if (lambda h: h.kind == "ok" and str(h.n) == str(section))(
            todo_fence.classify_heading(lines[i]))), None)
        if start is not None:
            end = next((i for i in heads if i > start), len(body.splitlines()))
            out.append(mechanics.excerpt("%s:%d-%d" % (todo, start + 1, end), "\n".join(lines[start:end])[:8000]))
    m = re.match(r"^todo/([^/]+/TODO-\d+)", str(todo))
    answers = read("todo/answers.md")
    if answers is None or not m:
        return out
    scan = todo_fence.scan_text(answers)
    lines = scan.lines
    heads = [i for i, (l, masked) in enumerate(zip(lines, scan.mask)) if not masked and todo_fence.is_h2(l)]
    own = re.compile(r"Q\d+ \(%s\b[^)]*\u00a7%s\b" % (re.escape(m[1]), re.escape(str(section))))
    for i in heads:
        if own.match(todo_fence.h2_title(lines[i]) or "") and len(out) < 4:
            end = next((k for k in heads if k > i), len(answers.splitlines()))
            out.append(mechanics.excerpt("todo/answers.md:%d-%d" % (i + 1, end), "\n".join(lines[i:end])[:4000]))
    return out


def classify(findings, root, ask=None, deadline=None, context=(), log_as=None):
    """Each finding with its `verdict` and `reason` added, or None when the judge gave no valid answer (the stop
    then has no end: every finding is filed, never dropped unjudged). `context` is exit_context(). The request is
    the spiral detector's (its replay and the judge's cache key); `log_as` names the use the call is counted under
    when another use is the one deciding (the cap's smart exit)."""
    if not findings:
        return []
    # Each finding is shown whole (title and a bounded body), in batches that fit one excerpt, and each answer is
    # bound to its own batch: a finding the judge never saw is never given a verdict.
    room = mechanics.EXCERPT_CHARS - 40
    entries = [("[%s] %s: %s" % (f["level"], f["title"][:300], f["body"]))[:EXIT_ENTRY_CHARS] for f in findings]
    batches, cur, size = [], [], 0
    for i, e in enumerate(entries):
        if cur and size + len(e) + 8 > room:
            batches.append(cur)
            cur, size = [], 0
        cur.append(i)
        size += len(e) + 8
    batches.append(cur)
    verdicts = {}
    for batch in batches:
        n = len(batch)
        text = "\n".join("%d. %s" % (k, entries[i]) for k, i in enumerate(batch))

        def accept(answer, n=n):
            v, why = answer["verdicts"], answer["reasons"]
            return (len(v) == n and len(why) == n and all(x in VERDICTS for x in v)
                    and all(isinstance(x, str) and x.strip() for x in why))
        try:
            answer = (ask or mechanics.ask)("spiral-detector", EXIT_QUESTION,
                                            [mechanics.excerpt("open-findings", text)] + list(context), EXIT_SCHEMA,
                                            root=root, accept=accept, deadline=deadline,
                                            **({"log_as": log_as} if log_as else {}))
        except Exception as exc:  # noqa: BLE001  fail-direction: no verdict files every finding
            print("review_gates: the stop's findings could not be sorted (%s)" % exc, file=sys.stderr)
            return None
        if not answer:
            return None                       # one unsorted batch leaves the whole stop unsorted: all are filed
        for k, i in enumerate(batch):
            verdicts[i] = (answer["verdicts"][k], answer["reasons"][k])
    return [dict(f, verdict=verdicts[i][0], reason=verdicts[i][1].strip()[:300]) for i, f in enumerate(findings)]


def _with_exit(stop, receipts, pin, root, ask=None, deadline=None, context=None, log_as=None):
    """The stop with its open findings and their verdicts: `findings`, `classified`, and `end` when every open
    finding is nit-picking (the chain is over and nothing is filed). `log_as` is classify()'s: the smart-exit
    replay counts its sorting under smart-exit."""
    # A finding that cannot be read raises Indeterminate to the gate, which admits the round: a stop is recorded
    # only with every finding it obliges the section to file.
    found = stop_findings(receipts, pin)
    if found and context is None:
        read = at_head(root, stop["head"]) if stop.get("head") else None
        context = exit_context(root, stop["todo"], stop["section"], read=read)
    sorted_ = classify(found, root, ask, deadline, context, log_as=log_as) if found else None
    stop["findings"] = sorted_ if sorted_ is not None else found
    stop["classified"] = sorted_ is not None
    # Dropping nit-picking (filing nothing for it) is its own use: until the smart-exit replay passes, a nit
    # finding is filed like any other and an all-nit stop is logged as `would_end` (the spiral detector's threshold).
    # A declared P1 is never nit-picking, whatever the judge says (operator, 2026-12-05): it keeps the chain open.
    stop["would_end"] = bool(sorted_) and all(f["verdict"] == "nit" and f.get("level") != "P1" for f in sorted_)
    stop["nit_acts"] = bool(sorted_) and mechanics.may_act("smart-exit", root=root)
    stop["end"] = stop["would_end"] and stop["nit_acts"]
    return stop


def _stop_message(stop, lines=""):
    """The refusal for a stop, naming its only exits."""
    trigger, todo, section = stop["trigger"], stop["todo"], stop["section"]
    follow = ("file the open findings as a follow-up (`python3 scripts/review_spawn.py --manifest "
              ".claude/overnight/reviews/manifest.jsonl --stop %s %s`) and stamp" % (todo, section))
    if stop.get("end"):
        return ("the review chain ended (%s%s): every open finding is nit-picking (%s). No round runs and nothing is "
                "filed: run the closing passes and stamp" % (
                    stop.get("why", "a repeated class"), lines,
                    "; ".join("%s: %s" % (f["title"][:80], f.get("reason", "")) for f in stop["findings"][:4])))
    outside = [f["title"][:80] for f in stop.get("findings") or () if f.get("verdict") == "outside"]
    if outside:
        lines += (". The findings outside this section's mechanisms are filed whatever the exit (%s)"
                  % "; ".join(outside))
    if stop.get("follow_up_only"):
        return ("the review chain stopped again after a redesign (%s%s); a second redesign is not admitted: %s"
                % (stop.get("why", "a repeat of the redesigned class"), lines, follow))
    return ("the review chain stopped (%s%s). Either write a replacement design and send it to a plan pass whose "
            "body opens with `Redesign of: %s` and carries `Replaces: <the mechanism>`, `Class: <the finding "
            "class it kept producing>` and `Regression: <the test for the class>` lines, or %s"
            % (stop.get("why", "a repeated class"), lines, trigger, follow))


def stop_gate(kind, todo, section, manifest, root, pin, prompt="", ask=None, deadline=None, late=False):
    """(refusal or None, detail) for a round or a redesign plan. A round is refused while a stop is in force (the
    ledger, review_pin.active_stop) or when the newest round raises one:

    - plateau (no model): PLATEAU_ROUNDS rounds since the fewest blocking findings, counted from the newest
      cleared redesign;
    - spiral (judge): a blocking finding of the newest wave in lines the previous fix added repeats the class of
      a blocking finding the wave before raised in lines ITS fix added (two consecutive fixes landed one class),
      or repeats the class a cleared redesign named (the class survived the redesign).

    A first stop admits a redesign plan or a filed follow-up; a stop after a cleared redesign (the redesigned
    class again, or a second plateau) admits only the follow-up. A redesign plan is refused without its
    `Replaces:`, `Class:` and `Regression:` lines, for a trigger already redesigned, or while a follow-up-only
    stop is in force. Any failure to read an input admits, as before this gate existed (the operator rule for
    every smart mechanic). `late`: the section is in its endgame, where the cap rules decide and a fresh refusal
    would only be advisory, so a recorded stop is still enforced but nothing new is judged under the lock."""
    if kind == "plan":
        return _redesign_plan(todo, section, manifest, pin, prompt, root)
    if kind != "round":
        return None, None
    global _GATE_DEADLINE
    outer = _GATE_DEADLINE
    if deadline is not None:
        _GATE_DEADLINE = deadline if outer is None else min(deadline, outer)
    try:
        active = review_pin.active_stop(manifest, todo, section, pin)
        if active:
            return _stop_message(active), {"trigger": active.get("trigger"), "recorded": True}
        if late:
            return None, None
        rows = section_receipts(manifest, todo, section, strict=True)
        done = cleared(rows, pin)
        since = max(done.values()) + 1 if done else 0
        counted = round_counts(rows[since:], pin)
        top = plateau(counted)
        if top is not None:
            stop = {"todo": todo, "section": section, "head": top.get("head"), "stop": "plateau",
                    "trigger": "%s#plateau" % top.get("jobId", ""), "follow_up_only": bool(done),
                    "why": "%d rounds without a fall in blocking findings" % PLATEAU_ROUNDS}
            if stop["trigger"] not in done:
                # Every complete pass on the stopped candidate (its head, index and working tree: an earlier
                # revision's findings on the same head are superseded), not only the round that tipped the count.
                stopped = [r for r in rows if candidate_of(r) == candidate_of(top) and r.get("kind") in WAVE_KINDS
                           and r["_complete"]] or [top]
                stop = _with_exit(stop, stopped, pin, root, ask, deadline)
                return _stop_message(stop), stop
        # The newest candidate is judged even with no reviewed ancestor (a rewritten section): the redesigned
        # class is matched without one, and only the ordinary two-fix comparison needs the ancestral wave.
        heads = reviewed_heads(rows)
        if not heads:
            return None, None
        head = heads[-1]
        wave = latest_candidate(rows, head)
        prev = _ancestor_before(heads, len(heads) - 1, root) if len(heads) > 1 else None
        prevprev = _ancestor_before(heads, heads.index(prev), root) if prev is not None else None
        prev_wave = latest_candidate(rows, prev) if prev is not None else []
        claims = {t: c for t, c in redesign_claims(manifest, todo, section).items() if t in done}
        # The redesigned class is asked first and alone: when a finding matches both it and an earlier finding,
        # the survival decides (a follow-up), never the ordinary repeat (another redesign).
        survivors = [("redesign:" + t, 0, "Class: " + str(c.get("class", "")),
                      "the class a redesign replaced %s to end" % str(c.get("replaces", "a mechanism")))
                     for t, c in claims.items()]
        loaded = []

        def earlier():
            """The previous wave's blocking findings in lines ITS fix added, read only when the newest wave has
            an attributable blocking finding."""
            if not loaded:
                out = []
                if prevprev is not None:
                    for o in prev_wave:
                        if _GATE_DEADLINE is not None and time.monotonic() >= _GATE_DEADLINE:
                            raise Indeterminate("the gate budget is spent")
                        out += [(o["jobId"], f["ordinal"], f["title"], f["body"])
                                for f in attributable(o, prevprev, root, pin)]
                loaded.append(out)
            return loaded[0]
        # The redesigned class can survive only in a wave reviewed after the plan that cleared it: the wave that
        # prompted the redesign is the evidence it answered, never proof it failed.
        after = {id(r) for r in rows[since:]}
        fresh = all(id(r) in after for r in wave)
        attributed = {}                       # one blame per receipt, shared by both comparisons
        for survived, pool in ((True, survivors), (False, earlier)):
            if (survived and not (survivors and fresh)) or (not survived and prev is None):
                continue
            for r in wave:
                if survived:
                    # The redesigned class is matched wherever it survives, in lines the fix left alone too (a
                    # sibling path the redesign missed); the ordinary two-fix comparison keeps to fix-added lines.
                    new = blocking_findings(r, pin)
                else:
                    if id(r) not in attributed:
                        attributed[id(r)] = attributable(r, prev, root, pin)
                    new = attributed[id(r)]
                result = evaluate_receipt(r, prev, pool, root, pin, ask, deadline, new=new)
                if not result:
                    continue
                trigger = "%s#%s" % (r.get("jobId", ""), result["version"])
                if trigger in done:
                    continue
                lines = ": " + "; ".join(
                    "%s (%s) repeats \"%s\" at %s" % (new, cls, old, ", ".join("%s:%d" % tuple(x) for x in fixed[:4]))
                    for new, old, cls, fixed in result["repeats"])
                stop = {"todo": todo, "section": section, "head": head, "stop": "spiral", "trigger": trigger,
                        "follow_up_only": survived,
                        "why": "the redesigned class came back" if survived
                        else "two consecutive fixes landed the same finding class"}
                stop = _with_exit(stop, wave, pin, root, ask, deadline)
                return _stop_message(stop, lines), stop
    except Indeterminate as exc:
        print("review_gates: spiral-detector could not decide (%s); the round runs as before" % exc,
              file=sys.stderr)
        return None, {"indeterminate": str(exc)}       # admitted, but undecided: a replay must not count it clean
    finally:
        _GATE_DEADLINE = outer
    return None, None


def spiral(kind, todo, section, manifest, root, pin, ask=None, deadline=None):
    """The round side of stop_gate (the replay and older callers use this name)."""
    if kind != "round":
        return None, None
    return stop_gate(kind, todo, section, manifest, root, pin, ask=ask, deadline=deadline)


def _redesign_plan(todo, section, manifest, pin, prompt, root="."):
    """(refusal or None, detail) for a plan pass: only a redesign plan is judged."""
    trigger = redesign_of(prompt)
    if not trigger:
        return None, None
    fields = redesign_fields(prompt)
    missing = [k for k in REDESIGN_FIELDS if k not in fields]
    if missing:
        return ("a redesign plan names the mechanism it replaces, the class of findings it kept producing and a "
                "regression test for the class; this one has no %s line" % ", ".join("`%s:`" % k for k in missing),
                {"trigger": trigger})
    if lineage_ended(root, todo, section):
        return ("section %s's follow-up lineage has ended (its `Lineage ended` line): a repeat of the class is filed "
                "as a follow-up, never redesigned" % section, {"trigger": trigger})
    active = review_pin.active_stop(manifest, todo, section, pin)
    if active and active.get("follow_up_only"):
        return (_stop_message(active), {"trigger": active.get("trigger"), "recorded": True})
    if trigger in review_pin.cleared_redesigns(manifest, todo, section, pin):
        return ("`%s` was already redesigned and cleared; a repeat of its class is filed as a follow-up, not "
                "redesigned again" % trigger, {"trigger": trigger})
    return None, {"redesign": {"type": "redesign", "todo": todo, "section": section, "trigger": trigger,
                               "class": fields["Class"], "replaces": fields["Replaces"],
                               "regression": fields["Regression"]}}


# ---------------------------------------------------------------------------- review-scope

SCOPE_SCHEMA = {
    "type": "object", "additionalProperties": False, "required": ["threat_model", "rejected_classes"],
    "properties": {"threat_model": {"type": "string"},
                   "rejected_classes": {"type": "array", "items": {"type": "string"}}}}


NARROW_SCHEMA = {
    "type": "object", "additionalProperties": False, "required": ["narrow", "reason"],
    "properties": {"narrow": {"type": "boolean"}, "reason": {"type": "string"}}}
NARROW_QUESTION = ("A convergent code review pass of this roadmap section reviews only its fix range (the diff stat "
                   "below); outside the deep kernel, boot, storage, security and compositor paths a finding in code "
                   "outside the fix range then counts only when it is a P1. narrow: true only when that is safe here, "
                   "because the fix range shares no state, contract, ABI or format with the code it leaves settled; "
                   "false when a P2 in the settled code could follow from these fixes. reason: one sentence.")


EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"


def _numstat(root, *args):
    """{path: (added, deleted)} of one `git diff --numstat -z`, a binary file as (None, None); None when git fails."""
    out = git(root, "diff", "--numstat", "-z", "--no-renames", "--no-ext-diff", *args)
    if out is None:
        return None
    found = {}
    for rec in out.split("\0"):
        if rec.count("\t") >= 2:
            a, d, path = rec.split("\t", 2)
            found[path] = (None, None) if a == "-" or d == "-" else (int(a), int(d))
    return found


# Patch headers that mean a file is not an in-place text edit (added, deleted, retyped, renamed, copied, binary).
_NOT_IN_PLACE = ("new file mode", "deleted file mode", "old mode", "new mode", "similarity index", "rename ",
                 "copy ", "dissimilarity index", "Binary files", "GIT binary patch")


def _frozen_trees(root):
    """Immutable tree ids of the index and of the tracked working files, or None. The index and the working
    files can change while the evidence is read, a tree cannot. Built in a private copy of the index
    (GIT_INDEX_FILE): the copy is frozen as a tree first, then the working files are added to it and frozen
    again, so a staged change and its unstaged reversal are two layers, as the dispatcher shows them. The real
    index is only read and never locked; only unreferenced objects are written."""
    real = git(root, "rev-parse", "--git-path", "index")
    if real is None:
        return None
    src = Path(real.strip()) if os.path.isabs(real.strip()) else Path(root) / real.strip()
    with tempfile.TemporaryDirectory(prefix="narrow-index-") as tmp:
        copy = Path(tmp) / "index"
        try:
            shutil.copy2(src, copy)           # with its time, by which git finds an edit made in that second
        except OSError:
            return None
        env = dict(os.environ, GIT_INDEX_FILE=str(copy))
        index = git(root, "write-tree", env=env)
        if index is None or git(root, "add", "-u", env=env) is None:
            return None
        work = git(root, "write-tree", env=env)
    return (index.strip(), work.strip()) if work else None


def _layer_evidence(root, old, new):
    """(the +/- records of one layer, the paths they cover); old and new are immutable revisions or trees. None
    when that layer cannot be shown without a whole file or cannot be read (see _narrow_evidence)."""
    patch = git(root, "-c", "diff.interHunkContext=0", "-c", "diff.noprefix=false", "diff", "-U0", "--no-renames",
                "--no-ext-diff", "--no-textconv", "--no-color", old, new)
    if patch is None:
        return None
    files, cur, in_hunk = {}, None, False
    for line in patch.splitlines():
        if line.startswith("diff --git "):
            cur, in_hunk = {"path": None, "out": [], "added": 0, "deleted": 0}, False
            files[len(files)] = cur
        elif cur is None:
            return None
        elif not in_hunk:
            if line.startswith(_NOT_IN_PLACE):
                return None
            if line.startswith("+++ "):
                cur["path"] = line[6:] if line.startswith("+++ b/") else None
            elif line.startswith("@@ "):
                in_hunk = True
        if in_hunk and cur is not None:
            if line.startswith("@@ "):
                rng = line.split(" @@", 1)[0]                 # the ranges only, never git's function text
                cur["out"].append(rng + " @@")
            elif line.startswith("+"):
                cur["added"] += 1
                cur["out"].append(line)
            elif line.startswith("-"):
                cur["deleted"] += 1
                cur["out"].append(line)
            elif not line.startswith("\\"):
                return None                                  # an unchanged line: never sent
    if any(f["path"] is None for f in files.values()):
        return None
    paths = sorted(f["path"] for f in files.values())
    if not paths:
        return "", set()
    before = _numstat(root, EMPTY_TREE, old, "--", *paths)
    after = _numstat(root, EMPTY_TREE, new, "--", *paths)
    if before is None or after is None:
        return None
    shown = []
    for f in files.values():
        b, a = before.get(f["path"]), after.get(f["path"])
        if not b or not a or b[0] is None or a[0] is None:
            return None
        if f["added"] >= a[0] or f["deleted"] >= b[0]:
            return None                                      # every line of one side is in the diff: a whole file
        shown.append("\n".join([f["path"]] + f["out"]))
    return "\n".join(shown), set(paths)


def _narrow_evidence(root, fix_from, head):
    """The changed lines of the fix range, layer by layer as the dispatcher shows them to the reviewer (the fix
    base to HEAD, HEAD to the frozen index, the frozen index to the frozen working files, _frozen_trees), each
    rendered from its added and deleted records only (path, hunk range, the +/- lines: no context, no function
    text, whatever the diff settings), or None when any layer cannot be shown without a whole file or cannot
    be read; None keeps the full scope without asking. Only an in-place edit of a tracked text file with its
    mode unchanged is shown: an untracked file, any file whose patch headers say it was added, deleted,
    renamed, copied, retyped or is binary, and an edit whose changed lines are every line of the file before or
    after it keep the full scope. Reconciliation passes of the lineage rule, 2026-12-06: each narrower rule
    before this one leaked a file whole or hid a layer."""
    if git(root, "ls-files", "--others", "--exclude-standard", "-z") != "":
        return None
    frozen = _frozen_trees(root)
    if not frozen:
        return None
    index, work = frozen
    shown, seen = [], set()
    for old, new in ((fix_from, head), (head, index), (index, work)):
        layer = _layer_evidence(root, old, new)
        if layer is None or layer[1] & seen:
            # Any layer that cannot be shown keeps the full scope, and so does a file edited in two layers:
            # each partial edit passes alone, but together they can be every line of it.
            return None
        shown.append(layer[0])
        seen |= layer[1]
    return "\n".join(x for x in shown if x)


def narrow(kind, todo, section, root, fix_from, head, ask=None, deadline=None):
    """Whether a scoped pass outside DEEP_PATHS (the caller never asks for a deep section) may count a finding in
    settled code only as a P1 (operator, 2026-12-05). While the narrow-scope use is report-only, today's rule holds
    (narrow) and no judge is asked; once it acts, only a judge yes narrows, and any failure keeps the full scope."""
    if not mechanics.may_act("narrow-scope", root=root):
        return True
    text = section_text(root, todo, section)
    if text is None or not fix_from or not head:
        return False
    stat = _narrow_evidence(root, fix_from, head)
    if stat is None:
        return False
    if not stat or len(stat) > mechanics.EXCERPT_CHARS:
        return False                           # nothing to judge, or more than the judge can be shown
    answer = (ask or mechanics.ask)("narrow-scope", NARROW_QUESTION,
                                    [text, mechanics.excerpt("fix-range", stat)],
                                    NARROW_SCHEMA, root=root, deadline=deadline,
                                    accept=lambda a: isinstance(a["narrow"], bool) and bool(a["reason"].strip()))
    ok = bool(answer and answer["narrow"])
    mechanics.decide("narrow-scope", "narrow" if ok else "full scope",
                     {"todo": todo, "section": section, "kind": kind, "fix_from": fix_from, "head": head,
                      "reason": (answer or {}).get("reason", "no answer")}, root=root, log=_log(root))
    return ok


def lineage_ended(root, todo, section):
    """Whether the section records that its follow-up lineage ended (review_spawn writes the line): no redesign
    may then restart its review chain (operator, 2026-12-05). An unreadable TODO is no recorded end."""
    try:
        lines = (Path(root) / todo).read_text(encoding="utf-8").splitlines()
    except OSError:
        return False
    start = next((i for i, l in enumerate(lines) if re.match(r"^## %s\. " % re.escape(str(section)), l)), None)
    if start is None:
        return False
    end = next((i for i in range(start + 1, len(lines)) if re.match(r"^## ", lines[i])), len(lines))
    return any(l.startswith("**Lineage ended:**") for l in lines[start + 1:end])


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
            for line in review_pin._transcript_lines(review_pin.receipt_log(r)):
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
    n = sub.add_parser("narrow")
    n.add_argument("kind"); n.add_argument("todo"); n.add_argument("section")
    n.add_argument("--fix-from", required=True); n.add_argument("--head", required=True)
    b = sub.add_parser("busy")
    b.add_argument("todo"); b.add_argument("section"); b.add_argument("--manifest", required=True)
    d = sub.add_parser("dirty")
    d.add_argument("--exclude", default="")
    for sp in (c, s, b, n):
        sp.add_argument("--state-dir", default="")
    args = p.parse_args(argv)
    global STATE_DIR
    STATE_DIR = getattr(args, "state_dir", "") or None
    if args.cmd in ("check", "scope", "narrow"):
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
    if args.cmd == "narrow":
        try:
            ok = narrow(args.kind, args.todo, args.section, root, args.fix_from, args.head, deadline=_GATE_DEADLINE)
        except Exception as exc:  # noqa: BLE001  fail-direction: an unanswered judgment keeps the full scope
            print("review_gates: narrowing not judged (%s); full scope" % exc, file=sys.stderr)
            ok = not mechanics.may_act("narrow-scope", root=root)
        print("narrow" if ok else "full")
        return 0
    return check(args, root)


def _record(manifest, record):
    """Append to the stop ledger; True once it is saved."""
    try:
        review_pin.append_stop_record(manifest, record)
        return True
    except (OSError, review_pin.Refused) as exc:  # fail-direction: an unrecorded stop leaves the section on the normal stamp rules
        print("review_gates: the stop ledger could not be written (%s)" % exc, file=sys.stderr)
        return False


def _act_on_stop(manifest, root, stop):
    """Record a stop the dispatcher acted on (the stamp gate reads it), and file at once what the stop obliges
    the section to file whatever exit it takes (review_pin.stop_required): the findings outside its mechanisms,
    every finding of a follow-up-only or unsorted stop, nothing when its findings are all nit-picking."""
    _record(manifest, {k: stop.get(k) for k in ("todo", "section", "head", "trigger", "stop", "follow_up_only",
                                                 "findings", "classified", "end", "would_end", "nit_acts")}
            | {"type": "stop"})
    if not review_pin.stop_required(stop, first=True):
        return
    # The filing runs inside the dispatch's one budget (it holds the section lock), in its own process group so a
    # timeout ends the filer and its plan sync together; what it could not file the stamp still asks for, and
    # the refusal names the command.
    left = FILE_BUDGET_SECS if _GATE_DEADLINE is None else min(FILE_BUDGET_SECS, _GATE_DEADLINE - time.monotonic())
    if left < 1:
        print("review_gates: no time left to file the stop's findings; run review_spawn.py --stop", file=sys.stderr)
        return
    try:
        proc = subprocess.Popen([sys.executable, str(HERE / "review_spawn.py"), "--manifest", str(manifest),
                                 "--root", str(root), "--stop", "--at-stop", stop["todo"], str(stop["section"])],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
    except OSError as exc:  # fail-direction: the refusal names the command to run
        print("review_gates: review_spawn --stop did not run (%s)" % exc, file=sys.stderr)
        return
    try:
        out, err = proc.communicate(timeout=left)  # deadline: the dispatch's remaining budget
        print((out or err).strip(), file=sys.stderr)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.communicate()
        print("review_gates: review_spawn --stop ran out of the dispatch budget; run it again", file=sys.stderr)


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
             ("spiral-detector", lambda: stop_gate(args.kind, args.todo, args.section, args.manifest, root, pin,
                                                    prompt=prompt, deadline=_GATE_DEADLINE, late=late))]
    for use, gate in gates:
        try:
            why, detail = gate()
        except Exception as exc:  # noqa: BLE001  fail-direction: a gate that fails keeps today's behaviour
            print("review_gates: %s skipped (%s)" % (use, exc), file=sys.stderr)
            continue
        if why is None:
            # The class a later repeat is compared with. Only a redesign whose fields were checked and whose class
            # was saved names its trigger on the receipt, so only it can clear the stop (cleared_redesigns).
            if detail and detail.get("redesign") and _record(args.manifest, detail["redesign"]):
                fields["redesign_of"] = detail["redesign"]["trigger"]
            continue
        detail = dict(detail or {}, todo=args.todo, section=args.section, kind=args.kind)
        # A stop already recorded holds in the endgame too: the stamp no longer reads the rounds after it, so a
        # round admitted there could find a blocker nothing files.
        if late and not (use == "spiral-detector" and detail.get("recorded")):
            mechanics.report_only(use, "endgame, admitted: " + why, detail, root=root, log=_log(root))
            print("review_gates: %s would refuse this pass, but the section has spent %d passes, so the cap "
                  "rules decide: %s" % (use, endgame_from if endgame_from is not None
                                        else endgame_at(args.manifest, args.todo, args.section), why), file=sys.stderr)
            continue
        # A recorded stop holds whatever the replay record now says: it was decided while the use acted, and the
        # stamp takes it as the chain's round evidence, so a round admitted after it would find what nothing files.
        recorded = use == "spiral-detector" and detail.get("recorded")
        if recorded or mechanics.decide(use, why, detail, root=root, log=_log(root)):
            print("review_gates: BLOCK (%s) -- %s" % (use, why), file=sys.stderr)
            if use == "spiral-detector" and detail.get("stop") and not detail.get("recorded"):
                _act_on_stop(args.manifest, root, detail)
            return REFUSED
        print("review_gates: %s would refuse this pass (report-only until its replay passes): %s" % (use, why),
              file=sys.stderr)
    for key, value in fields.items():
        print("%s=%s" % (key, value))
    return 0


if __name__ == "__main__":
    sys.exit(main())
