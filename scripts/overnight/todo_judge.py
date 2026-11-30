#!/usr/bin/env python3
"""The roadmap uses of the mechanics judge (the smart-mechanics roadmap uses): duplicate sections and answered parks.

    todo_judge.py duplicates FILE...           (staged-check entry point: warns on stderr, always exits 0)
    todo_judge.py parks                        (park matcher over todo/: prints each match and the stamp edit)

Duplicate check. Before a commit adds a `## N.` section, the cheapest lexical search picks the 20 existing
section headings across the roadmap most like it (word overlap against build/todo-cache.json's
section_headings, every state: stamped, parked, deferred, any domain), and the judge says whether any already
covers the new work. A match is a warning naming the section, never a refusal (CLAUDE.md: never create a second
section for work that already exists; a false refusal would block real work).

Park matcher. A `> **Deferred:**` stamp that waits on a person (the staged check's words) or on an answer
whose cited questions are not all answered is matched lexically against todo/answers.md's question blocks
(top 20 by overlap) and the judge says which block, if any, answers it. Once the park-matcher replay is recorded
in .conclave/mechanics.json, each match comes with the stamp edit that names the answer, `awaiting-answer (Qn)`;
the session that owns todo/ applies it, and the triage oracle's existing exact rule
(`sequencer_triage.park_is_answered`) then opens the park. A stamp that also waits on hardware or anything else
stays BLOCKED by that same rule. Report-only otherwise.
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import mechanics  # noqa: E402

WORD = re.compile(r"[a-z][a-z0-9]{2,}")
STOP = set("the and for with that this from into are not its was has have one any all per can its out "
           "when then than them they their which while where what who how why each only more most also must "
           "section item items done test tests todo".split())
TOP = 20
Q_HEAD = re.compile(r"^## Q(\d+)\b.*$", re.M)
Q_CITE = re.compile(r"\bQ(\d+)\b")


def _stem(w: str) -> str:
    for suffix in ("ing", "ed", "es", "s"):
        if len(w) > len(suffix) + 3 and w.endswith(suffix):
            return w[:-len(suffix)]
    return w


def words(text: str) -> set:
    return {_stem(w) for w in WORD.findall(text.lower()) if w not in STOP}


def overlap(a: set, b: set) -> float:
    return len(a & b) / (len(a | b) or 1)


class Index:
    """The ranking index over a candidate list, built once: each item's word bag and the words' document
    frequencies. A commit that adds several sections ranks every one against the same index."""

    def __init__(self, items: list, text_of):
        self.items = items
        self.bags = [words(text_of(it)) for it in items]
        self.df = {}
        for bag in self.bags:
            for w in bag:
                self.df[w] = self.df.get(w, 0) + 1

    def rank(self, new_text: str, top: int = TOP, skip=None) -> list:
        import math
        new = words(new_text)
        n = len(self.items) or 1

        def score(i):
            bag = self.bags[i]
            hit = sum(math.log(1 + n / self.df[w]) for w in bag & new)
            return hit / math.sqrt(len(bag) or 1)
        order = sorted((i for i in range(len(self.items)) if skip is None or not skip(self.items[i])), key=score,
                       reverse=True)
        return [self.items[i] for i in order[:top]]


def rank(new_text: str, items: list, text_of, top: int = TOP) -> list:
    """The `top` items whose words the new text contains most, each word weighted by how rare it is across the
    items (a heading is short, so containment, not similarity, finds it)."""
    return Index(items, text_of).rank(new_text, top)


# ---------------------------------------------------------------------------- duplicate sections

def headings(root: Path) -> list:
    """[(path, n, title)] for every section in the roadmap, from the todo-graph cache."""
    try:
        nodes = json.loads((root / "build" / "todo-cache.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return []
    out = []
    for node in nodes if isinstance(nodes, list) else []:
        for h in node.get("section_headings") or []:
            if isinstance(h, dict) and "n" in h:
                out.append((node.get("file_path", ""), h["n"], str(h.get("title", ""))))
    return out


def lead_of(text: str) -> str:
    """A section's heading, its user-impact line and its first three checklist leads: what it is about."""
    keep = []
    for line in text.splitlines():
        if line.startswith("## ") or "**User impact:**" in line or (line.startswith("- [") and len(keep) < 5):
            keep.append(line[:300])
    return "\n".join(keep) or text[:1500]


_LEADS = {}


def _roadmap_texts(root: Path, files) -> dict:
    if files is not None:
        return files
    out = {}
    for path in (root / "todo").rglob("TODO-*.md"):
        try:
            out[path.relative_to(root).as_posix()] = path.read_text(encoding="utf-8")
        except OSError:
            continue
    return out


def section_leads(root: Path, files=None) -> dict:
    """{(path, n): lead_of(section)} for every section of every roadmap file: from `files` ({path: text}, the
    index at commit time) when given, else from the working files, read once per process."""
    key = str(root)
    if files is None and key in _LEADS:
        return _LEADS[key]
    out = {}
    for rel, text in _roadmap_texts(root, files).items():
        for block in re.split(r"(?m)^(?=## \d+\. )", text):  # parser-allow: this repo's own TODO section headings
            m = re.match(r"## (\d+)\. ", block)
            if m:
                out[(rel, int(m.group(1)))] = lead_of(block)
    if files is None:
        _LEADS[key] = out
    return out


def section_lead(root: Path, path: str, n: int, files=None) -> str:
    """The heading and first three checklist lines of a section (an excerpt, never the file)."""
    if files is not None:
        text = files.get(path)
        if text is None:
            return ""
    else:
        try:
            text = (root / path).read_text(encoding="utf-8")
        except OSError:
            return ""
    lines = text.splitlines()
    start = next((i for i, l in enumerate(lines) if l.startswith("## %d. " % n)), None)
    if start is None:
        return ""
    body = [lines[start]]
    for l in lines[start + 1:start + 60]:
        if l.startswith("## "):
            break
        if l.startswith("- [") and len(body) < 4:
            body.append(l[:300])
    return "\n".join(body)


DUP_SCHEMA = {"type": "object", "additionalProperties": False, "required": ["covered_by", "why"],
              "properties": {"covered_by": {"type": ["integer", "null"]}, "why": {"type": "string"}}}
DUP_QUESTION = ("A new roadmap section is about to be added. Does any EXISTING section below already own the same "
                "capability (whatever its state: done, parked, deferred, superseded, or in another domain)? A new "
                "section that redoes, redesigns or replaces an existing one counts: the writer should reopen or "
                "supersede that one instead. A section that only touches the same files, or is a follow-up filed "
                "from it for the next piece of work, does not. Give the index of the covering section, or null, "
                "and one short reason.")


class Roadmap:
    """The duplicate check's view of the roadmap, built once per commit: every section's lead and a ranking index
    over them. `files` ({path: text}, the index the commit carries) or, without it, the working files."""

    def __init__(self, root: Path, files=None):
        self.root, self.files = root, files
        self.leads = section_leads(root, files)
        # The judge-facing excerpt of every section, cut once here (section_lead's rule), not by re-splitting a
        # whole roadmap file for each ranked candidate.
        self.excerpts = {}
        for rel, text in _roadmap_texts(root, files).items():
            lines = text.splitlines()
            for i, line in enumerate(lines):
                m = re.match(r"## (\d+)\. ", line)  # parser-allow: this repo's own TODO section headings
                if m and (rel, int(m.group(1))) not in self.excerpts:
                    body = [line]
                    for later in lines[i + 1:i + 60]:
                        if later.startswith("## "):
                            break
                        if later.startswith("- [") and len(body) < 4:
                            body.append(later[:300])
                    self.excerpts[(rel, int(m.group(1)))] = "\n".join(body)
        pool = [(path, n, lead.split("\n", 1)[0].split(". ", 1)[-1]) for (path, n), lead in sorted(self.leads.items())]
        self.index = Index(pool, lambda h: self.leads.get((h[0], h[1]), h[2]))


def find_duplicate(new_path: str, new_text: str, root: Path, ask=None, exclude=None, file_text=None, files=None,
                   roadmap=None, deadline=None):
    """(path, n, title, why) of an existing section the judge says covers the new one, or None. `roadmap` is the
    prepared Roadmap (built from `files` when absent); `deadline` (time.monotonic()) bounds the judge call."""
    # The candidates are the roadmap's own sections, read from the files the commit carries (the generated
    # todo-graph cache is absent in a fresh checkout and stale after an edit).
    roadmap = roadmap or Roadmap(root, files)
    ranked = roadmap.index.rank(lead_of(new_text), skip=lambda h: (h[0], h[1]) == exclude)
    if not ranked:
        return None
    leads = [mechanics.excerpt("%s section %d" % (p, n), "%d. %s" % (i, roadmap.excerpts.get((p, n)) or t)[:1500])
             for i, (p, n, t) in enumerate(ranked)]
    lead = lead_of(new_text)
    whole = [ln.strip() for ln in (file_text if file_text is not None else new_text).splitlines() if ln.strip()]
    sent = [ln.strip() for ln in lead.splitlines() if ln.strip()]
    if len(sent) >= len(whole):
        # The lead would carry the whole staged file (a new file holding one short section): send its heading
        # alone, and nothing at all when the heading is the whole file.
        sent = sent[:1] if len(whole) > 1 else []
        if not sent:
            return None
        lead = sent[0]
    evidence = [mechanics.excerpt("new section in %s (heading and leads)" % new_path, lead[:3000])] + leads
    answer = (ask or mechanics.ask)("duplicate-section", DUP_QUESTION, evidence, DUP_SCHEMA, root=root,
                                    timeout=240, deadline=deadline, accept=lambda a: a["covered_by"] is None
                                    or (isinstance(a["covered_by"], int) and 0 <= a["covered_by"] < len(ranked)))
    if not answer or answer["covered_by"] is None:
        return None
    p, n, t = ranked[answer["covered_by"]]
    return p, n, t, answer["why"]


# One budget for the whole advisory check of a commit, however many sections it adds: cached answers return at
# once, and an uncached one (the judge takes tens of seconds) fits; past it the remaining sections are not judged.
DUPLICATE_BUDGET_SECS = 60


def warn_duplicates(new_sections: list, root: Path, ask=None, out=sys.stderr, files=None,
                    budget: float = DUPLICATE_BUDGET_SECS) -> int:
    """new_sections: [(path, n, text)] or [(path, n, text, staged file text)]. Prints one warning per likely
    duplicate; returns how many. `files` is the roadmap to judge against ({path: text}); the commit hook passes
    the index's, so a working-tree edit neither hides nor invents a covering section. Nothing is prepared when no
    judge is configured, the roadmap index is built once, and `budget` seconds bound every judge call together."""
    import time
    if ask is None and not mechanics.judge_path(root):
        return 0
    deadline = time.monotonic() + budget
    roadmap = Roadmap(root, files)
    found = 0
    for item in new_sections:
        if time.monotonic() >= deadline:
            break
        path, n, text = item[:3]
        hit = find_duplicate(path, text, root, ask, exclude=(path, n), file_text=item[3] if len(item) > 3 else None,
                             roadmap=roadmap, deadline=deadline)
        if hit is None:
            continue
        found += 1
        msg = ("%s section %d may duplicate %s section %d (%s): %s. Reopen or extend that section instead "
               "of filing a second one, unless the work genuinely has no home there."
               % (path, n, hit[0], hit[1], hit[2], hit[3]))
        if mechanics.decide("duplicate-section", msg, {"new": [path, n], "existing": [hit[0], hit[1]]}, root=root):
            out.write("[todo-staged-check WARN] " + msg + "\n")
    return found


# ---------------------------------------------------------------------------- park matcher

def answer_blocks(answers_text: str) -> list:
    """[(qn, block text)] of todo/answers.md's question blocks."""
    heads = list(Q_HEAD.finditer(answers_text))
    out = []
    for i, m in enumerate(heads):
        end = heads[i + 1].start() if i + 1 < len(heads) else len(answers_text)
        out.append((int(m.group(1)), answers_text[m.start():end].strip()))
    return out


PARK_SCHEMA = {"type": "object", "additionalProperties": False, "required": ["answered_by", "why"],
               "properties": {"answered_by": {"type": ["integer", "null"]}, "why": {"type": "string"}}}
PARK_QUESTION = ("A roadmap item is parked waiting on a decision. Do any of the recorded decisions below answer the "
                 "question it waits on, fully enough that the work can go ahead? Give the question number (the N of "
                 "QN) of the answering decision, or null if none does, and one short reason. A decision about a "
                 "neighbouring topic does not count.")


def match_park(stamp: str, answers_text: str, root: Path, ask=None):
    """(qn, why) of the recorded decision the judge says answers this park, or None."""
    blocks = answer_blocks(answers_text)
    ranked = rank(Q_CITE.sub(" ", stamp), blocks, lambda b: b[1][:2500])
    if not ranked:
        return None
    # The stamp's own question numbers are not shown: the judge matches on what the park waits for, and a cited
    # number would hand it the answer (an unanswered cited question is the exact rule's business, not this one's).
    evidence = [mechanics.excerpt("parked stamp", Q_CITE.sub("Q?", stamp)[:3000])]
    evidence += [mechanics.excerpt("todo/answers.md Q%d" % q, text[:2500]) for q, text in ranked]
    offered = {q for q, _ in ranked}
    answer = (ask or mechanics.ask)("park-matcher", PARK_QUESTION, evidence, PARK_SCHEMA, root=root, timeout=240,
                                    accept=lambda a: a["answered_by"] is None or a["answered_by"] in offered)
    if not answer or answer["answered_by"] is None:
        return None
    return answer["answered_by"], answer["why"]


def _triage():
    import importlib.util
    spec = importlib.util.spec_from_file_location("_triage_for_todo_judge",
                                                  str(ROOT / ".claude" / "hooks" / "sequencer_triage.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def parks(root: Path, ask=None) -> list:
    """Every unanswered person or answer park the judge matches to a recorded decision, each with the stamp edit
    that opens it (`proposed`). Nothing here writes a roadmap file: the session that owns todo/ applies the edit
    (a script replacing a file another writer may be editing loses that writer's change, review 2026-11-29), and
    the fixpoint refusal on closed parks points it here. Report-only until park-matcher's replay is recorded: the
    match is then logged, not offered."""
    sys.path.insert(0, str(root / "scripts" / "overnight"))
    import stale_parks
    triage = _triage()
    answers_text = (root / "todo" / "answers.md").read_text(encoding="utf-8")
    out = []
    for path in sorted((root / "todo").rglob("TODO-*.md")):
        rel = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8")
        for lineno, sec, stamp in stale_parks.stamps(text):
            if sec is None or not stamp.lstrip().startswith("> **Deferred:**"):
                continue
            if not ("awaiting-answer" in stamp or stale_parks._WAITS_ON_PERSON_RE.search(stamp)):
                continue
            if triage.park_is_answered(stamp, str(path), answers_text):
                continue  # the exact rule already opens it
            if [m for m in triage.DEFERRED_RECOVERABLE_RE.findall(stamp) if m.lower() != "awaiting-answer"]:
                continue  # it also waits on something an answer cannot give
            hit = match_park(stamp, answers_text, root, ask)
            if hit is None:
                continue
            qn, why = hit
            proposed = stamp.replace("> **Deferred:**", "> **Deferred:** awaiting-answer (Q%d)" % qn, 1)
            row = {"file": rel, "line": lineno, "section": sec, "answered_by": qn, "why": why}
            if not triage.park_is_answered(proposed, str(path), answers_text):
                row["skipped"] = "it also cites a question that has no answer, so naming Q%d would not open it" % qn
            elif mechanics.decide("park-matcher", "open %s:%d by Q%d" % (rel, lineno, qn), row, root=root):
                row["proposed"] = proposed
            out.append(row)
    return out


def main(argv: list) -> int:
    if argv[:1] == ["duplicates"]:
        # Called by todo-staged-check.py with the staged sections on stdin: [[path, n, text], ...]
        try:
            items = json.loads(sys.stdin.read() or "[]")
            warn_duplicates([tuple(i) for i in items], ROOT)
        except (ValueError, OSError, subprocess.SubprocessError) as exc:
            sys.stderr.write("[todo-staged-check] duplicate check skipped (%s)\n" % exc)
        return 0
    if argv[:1] == ["parks"]:
        for row in parks(ROOT):
            print(json.dumps(row, sort_keys=True))
        return 0
    sys.stderr.write(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
