#!/usr/bin/env python3
"""What became of every roadmap item that stopped being open work, and whether the evidence supports it.

`deferral_owners.py` sees that an unfinished item has an open owner. It cannot see a wrong judgment: an item ticked that
is not done, one whose text was dropped or cut short, one excused with a need it does not have, one handed to a section that does not
list it. This script compares the roadmap of two commits, takes each item that left the open work in one of those ways, and
asks the smart mechanics judge one question a section: does this evidence support it? The evidence is looked up, not
claimed: where the names in the item stand in the tree, and whether anything but a test uses them. On 2026-12-19 the
registry's finished `registry_load_hives()` was found with no caller at all, after its section had closed.

Nothing is refused or edited here. A doubt, and any item that could not be judged, becomes an `ALERT item` line the watcher
settles against the code (`.claude/skills/watch-lanes/SKILL.md`).

  item_fates.py --since-last [--state DIR]    judge what main gained since the last run, and remember where it stopped
  item_fates.py OLD NEW [--dry]               the same for two commits; --dry lists the fates and asks nobody
"""
import argparse
import collections
import contextlib
import datetime
import difflib
import functools
import io
import json
import os
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import deferral_owners as own  # noqa: E402
import mechanics  # noqa: E402

USE = "item-fate"
BATCH, BUDGET, ROOM = 6, 900, 56000      # items a question, seconds in which one may begin, characters the judge takes
PRODUCT = ("src", "include", "user", "resources", "scripts", "tools", "Makefile", ".githooks", ".github",
           "gh-pages", "project.json", "README.md")         # the website and its facts: 2026-12-24, four false doubts
NAME = re.compile(r"`([A-Za-z_.][\w./-]{3,}?)(?:\(\))?`")
TICKED = re.compile(r"^\s*- \[x\]\s+(.*)")
TEST = re.compile(r"(^|/)tests?(/|_)|test_")
CODE = mechanics.EXCERPT_CHARS - 100
TESTS_FROM = "\n=== tests ===\n"
STEP = 40                                                  # commits a run
SCHEMA = {"type": "object", "additionalProperties": False, "required": ["items"], "properties": {"items": {
    "type": "array", "items": {"type": "object", "additionalProperties": False, "required": ["n", "verdict", "why", "look"],
                               "properties": {"n": {"type": "integer"}, "verdict": {"enum": ["holds", "doubt"]},
                                              "why": {"type": "string"},
                                              "look": {"type": "array", "items": {"type": "string"}}}}}}}
QUESTION = """Each numbered item below stopped being open work in an operating system's roadmap, in the way its FATE says. For \
each, decide from the evidence alone whether that holds. A wrong "holds" loses the work for good; a wrong "doubt" costs a \
short look. So when the evidence does not show it, answer doubt.
- ticked: holds when the tree shows the work the item describes. Names it says exist must exist. Something the running system \
must do has to be used outside tests: a function with no product use, or used only by tests, is not switched on, so doubt it, \
unless the item asks only for the function or for a test. Work of other kinds (a document, a decision, a tool) holds when its \
file or text is shown.
- gone: the item's words left the roadmap, often because a finished item is rewritten as one short line. Holds when the new text \
carries the work in another item, drops it with a reason, or calls it done and the tree bears that out as for ticked.
- reworded: the item is still open in other words. Holds when no part of the work it described is missing from the new text and \
its section; a dropped explanation or a changed line number is no loss.
- excused: it is now said to need something no session has (real hardware, a person, a third party). Holds only when that need \
is real for this item. What an emulator, a fixture or a host tool could build or prove does not need it.
- handed: another section is named as its owner. Holds when that section's text lists this work or plainly includes it.
Give one entry for every n, with a reason of at most 25 words naming what is missing or what shows it. With a \
doubt, list in look up to four names (functions, macros or files) whose code would settle it; otherwise leave look empty."""


@functools.lru_cache(maxsize=4096)                         # one run reads two fixed commits, and asks the same thing often
def git(root, *args, check=True):
    return subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True, check=check, timeout=60).stdout


class Roadmap:
    """The roadmap's files under BASE, each read when it is asked for: {path: (File, its lines by section, text)}."""

    def __init__(self, base):
        self.paths = {path.resolve() for path in own.stranded._impl_todos(base)}
        self.read = {}

    def __contains__(self, path):
        return path in self.paths

    def __getitem__(self, path):
        if path not in self.read:
            text = path.read_text(encoding="utf-8")
            self.read[path] = (own.File(path), sections(text), text)
        return self.read[path]

    def get(self, path):
        return self[path] if path in self.paths else None

    def items(self):
        return [(path, self[path]) for path in sorted(self.paths)]


@contextlib.contextmanager
def roadmap(root, commit):
    with tempfile.TemporaryDirectory(prefix="item-fates-") as folder:
        tar = subprocess.run(["git", "-C", str(root), "archive", commit, "todo"], capture_output=True, check=True, timeout=60).stdout
        tarfile.open(fileobj=io.BytesIO(tar)).extractall(folder, filter="data")
        base = pathlib.Path(folder).resolve()
        yield base, Roadmap(base)


def sections(text):
    """{section: its lines}"""
    return {n: lines for n, _, lines in own.load("todo_fence", HERE / "todo_fence.py").section_blocks(text, unmasked=True)}


def ticked(lines):
    """The text of each finished item, with the lines that belong to it."""
    out, open_ = [], False
    for line in lines:
        if m := TICKED.match(line):
            out.append(m[1])
            open_ = True
        elif not line.strip() or not line[0].isspace() or re.match(r"^\s*- \[.\]", line):
            open_ = False
        elif open_:
            out[-1] += "\n" + line
    return out


def plain(text):
    return re.sub(r"[\s`*]+", " ", text.splitlines()[0]).strip().lower()


def like(a, b):
    names = set(NAME.findall(a)) & set(NAME.findall(b))
    return difflib.SequenceMatcher(None, plain(a)[:240], plain(b)[:240]).ratio() + 0.15 * min(len(names), 3)


def filed_between(root, old, new, folder):
    """({(file, section, words): text}, [the same keys of one file at one commit]) for each item that was open at some commit after OLD, which a comparison of the two
    ends misses: a review files findings and their fix ticks them before the section is pushed."""
    out, together = {}, []
    for commit in git(root, "rev-list", "--reverse", "--full-history", f"{old}..{new}", "--", "todo").split():
        for rel in git(root, "diff-tree", "-m", "--no-commit-id", "--name-only", "-r", "--diff-filter=AM", commit, "--", "todo").splitlines():
            if not re.search(r"/TODO-\d\d-[^/]+\.md$", rel):
                continue
            path = folder / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(git(root, "show", f"{commit}:{rel}"), encoding="utf-8")
            here = {(rel, n, plain(text)): text for _, n, _, text in own.File(path).items}
            together.append(set(here))
            out |= here
    return out, together


def fates(root, old, new):
    """[{file, n, fate, text, now}] for each item that was open work at OLD, or at a commit since, and is not at NEW.

    Only the files that changed are read, the owners they name, and the files that name a section which closed. The whole
    roadmap is read only to look for the words of an item that left its place."""
    changed, out = git(root, "diff", "--name-only", old, new, "--", "todo").splitlines(), []
    if not changed and not git(root, "rev-list", "--full-history", f"{old}..{new}", "--", "todo").strip():
        return out
    with roadmap(root, old) as (base0, was), roadmap(root, new) as (base1, now), tempfile.TemporaryDirectory() as folder:
        open_now, ticked_now, before = {}, {}, set()

        def elsewhere():
            for path, (one, parts, _) in now.items() if not open_now else []:
                rel = path.relative_to(base1).as_posix()
                for _, n, _, text in one.items:
                    open_now.setdefault(plain(text), []).append((rel, n, text, one, path))
                for n, lines in parts.items():
                    for text in ticked(lines):
                        ticked_now.setdefault(plain(text), []).append((rel, n, text))
        (seen, together), waited = filed_between(root, old, new, pathlib.Path(folder)), {}
        read = {(base0 / rel).resolve() for rel in changed} & was.paths
        for path in [*read]:
            after = now.get(base1 / path.relative_to(base0))
            if after is None or any(shut and not was[path][0].closed.get(n) for n, shut in after[0].closed.items()):
                number = re.search(r"TODO-(\d\d)-", path.name)
                read |= {p for p in was.paths if number and re.search(rf"\bT(?:ODO-)?{number[1]}\b", p.read_text(encoding="utf-8"))}
        for path in sorted(read):
            (one, parts, _), rel = was[path], path.relative_to(base0).as_posix()
            before |= {(rel, n, plain(text)) for n, lines in parts.items() for text in ticked(lines)}
            for _, n, _, text in one.items:
                seen[(rel, n, plain(text))] = text
                waited[(rel, n, plain(text))] = waits((rel, n, text, one, path), was, base0)
            together.append({(rel, n, plain(text)) for _, n, _, text in one.items})
        for (rel, n, key), text in seen.items():
            mine, row = now.get(base1 / rel), {"file": rel, "n": n, "text": text, "now": ""}
            # Still open only where it stood, in its own words or reworded. A twin elsewhere is another item, and so is a
            # neighbour that reads alike when the two were ever open together.
            here = [(rel, m, t, mine[0], base1 / rel) for _, m, _, t in (mine[0].items if mine else []) if m == n]
            still = [s for s in here if plain(s[2]) == key] or [s for s in here if like(text, s[2]) >= 0.75 and not any(
                {(rel, n, key), (rel, n, plain(s[2]))} <= keys for keys in together)]
            if still:
                at = still[0]
                owner = waits(at, now, base1)
                if owner and same(owner) != same(waited.get((rel, n, key))):
                    out.append({**row, "fate": owner[0], "now": owner[1], "text": at[2]})
                section = "\n".join(mine[1].get(n, []))
                if len(words(text) - words(section)) >= 3:     # words the whole section no longer has: part of it may be gone
                    out.append({**row, "fate": "reworded", "now": f"The item now: {at[2]}\n\nIts section:\n{section}"})
                continue
            new_ticks = [t for t in ticked(mine[1].get(n, []) if mine else []) if (rel, n, plain(t)) not in before]
            best = max(new_ticks, key=lambda t: like(text, t), default="")
            if not (best and plain(best) == key):
                elsewhere()
            if key in ticked_now or (best and like(text, best) >= 0.5):
                out.append({**row, "fate": "ticked", "now": ticked_now[key][0][2] if key in ticked_now else best})
            else:
                twins = "".join(f"The same words are an open item in {s[0]} section {s[1]}: {s[2][:500]}\n" for s in open_now.get(key, [])[:3])
                out.append({**row, "fate": "gone", "now": twins + ("\n".join(mine[1].get(n, [])) if mine else "(the file is gone)")})
    unique = {(one["file"], one["n"], one["fate"], one["text"] if one["fate"] == "gone" else one["now"] + plain(one["text"])): one for one in out}
    return list(unique.values())


def same(owner):
    """What makes two answers of `waits()` one: the need, or the section named. Its text may change under it, and an item that
    leaves that text is a fate of its own."""
    return owner and (owner[0], owner[1].splitlines()[0])


def waits(at, files, base):
    """("excused", the need) or ("handed", the owner's text, or that there is none) when the item at AT is left in a closed section."""
    rel, n, text, one, path = at
    if not one.closed.get(n):
        return None
    for part in [text, *one.note.get(n, "").splitlines()]:
        if own.NEEDS.search(part):
            return "excused", part[:600]
    for part in [text, *one.note.get(n, "").splitlines()]:
        for target, s in own.targets(part, path, base, n):
            if target in files and files[target][0].closed.get(s) is False:
                return "handed", f"{target.relative_to(base).as_posix()} section {s}:\n" + "\n".join(files[target][1].get(s, []))
    return "handed", "its section is closed, and it names no open section and no need"


def where(root, commit, text, shown=""):
    """What the tree at COMMIT knows of each name in the item, and of each function the SHOWN changes define or their tests call: its
    product and test lines, so a function nothing calls is seen."""
    rows, defined = [], re.findall(r"^\+(?:[a-z][\w ]*[ *])(\w{4,})\([^;]*$", shown, re.M)
    defined += [name for name in re.findall(r"\b(\w+_\w+)\(", shown.partition(TESTS_FROM)[2]) if not name.startswith(("test_", "TEST_"))]
    names = list(dict.fromkeys([*NAME.findall(text)[:6], *defined]))[:16]
    every = git(root, "grep", "-nwF", *[a for name in names for a in ("-e", name)], commit, "--", *PRODUCT, check=False).splitlines() if names else []
    every = [line.split(":", 1)[1] for line in every if ":" in line]
    for name in names:
        if "/" in name and git(root, "ls-tree", "--name-only", commit, "--", name, check=False).strip():
            rows.append(f"{name}: the file exists")
            continue
        whole = re.compile(r"(?<!\w)" + re.escape(name) + r"(?!\w)")
        lines = [line[:120] for line in every if name in line and whole.search(line.split(":", 2)[-1])]
        tests = [line for line in lines if TEST.search(line.split(":")[0])]
        product = [line for line in lines if line not in tests]
        rows.append(f"{name}: {len(product)} product line(s), {len(tests)} test line(s)")
        rows += [f"    {line}" for line in sorted(product, key=lambda at: "src/" not in at[:4] or bool(re.search(r":\s*(/?\*|//|#include)", at)))[:4] + tests[:1]]
    return "\n".join(rows) or "the item names nothing that can be looked up"


def hunks(root, old, new):
    """The product's changes between the two commits: the subjects of the commits, and [(words, the hunk's text)]."""
    subjects = git(root, "log", "--no-merges", "--format=%s", f"{old}..{new}", "--", *PRODUCT, check=False)
    out, file = [], ""
    for line in git(root, "diff", "-U1", old, new, "--", *PRODUCT, check=False).splitlines():
        if line.startswith(("diff ", "index ", "--- ")):
            continue
        if line.startswith("+++ "):
            file = line[6:]
        elif line.startswith("@@"):
            out.append([f"{file} {line.split('@@', 2)[2].strip()[:90]}"])
        elif out:
            out[-1].append(line[:200])
    texts = ["\n".join(lines) for lines in out]
    return subjects[:2500], [(words(t), t) for t in texts]


def words(text):
    return set(re.findall(r"[a-z]{4,}", text.replace("_", " ").lower()))


def nearest(text, found):
    """The hunks that share most with the item, rare words first, as much as one excerpt holds."""
    mine, rows = words(text), []
    often = collections.Counter(w for ws, _ in found for w in ws)
    for ws, hunk in found:
        score = sum(1 / often[w] for w in mine & ws)
        if score:
            rows.append((score, hunk[:1800]))
    out = ""
    for _, hunk in sorted(rows, key=lambda r: -r[0]):
        if len(out) + len(hunk) > mechanics.EXCERPT_CHARS - 100:
            break
        out += hunk + "\n\n"
    return out or "no such change touches anything the item names"


def fitting(one):
    """What the roadmap says now, cut to one excerpt by leaving out the paragraphs furthest from the item, never the end."""
    lines, limit = one["now"].splitlines(), mechanics.EXCERPT_CHARS - 200
    if len(one["now"]) <= limit:
        return one["now"]
    mine, room, keep = words(one["text"]), limit - len(lines[0]), {0}
    for i in sorted(range(1, len(lines)), key=lambda i: -len(mine & words(lines[i]))):
        if len(lines[i]) < room:
            keep.add(i)
            room -= len(lines[i]) + 1
    return "\n".join(lines[i] for i in sorted(keep)) + "\n(lines that share no words with the item are left out)"


def code(root, commit, names, files=()):
    """The lines around each name the judge asked to see: the function of that name first, then its uses, those in FILES, which
    the item's own changes touch, before the rest."""
    out = ""
    for name in [n.strip("`() ") for n in names[:4]]:
        if not re.fullmatch(r"[\w./-]{3,120}", name):
            continue
        if "/" in name or name.endswith((".c", ".h", ".py", ".sh")):
            found = git(root, "grep", "-nE", "^[a-zA-Z].*\\(", commit, "--", f"*{name.rsplit('/', 1)[-1]}", check=False)
        else:
            body = git(root, "grep", "-hWE", f"^[a-zA-Z].*\\b{re.escape(name)}\\(", commit, "--", "src/*.c", "scripts/*.py", "tools/*.c", check=False)
            near = git(root, "grep", "-nwF", "-C3", name, commit, "--", *files, check=False) if files else ""
            found = body[:2600] + "\n-- used at --\n" + near[:900] + "\n" + git(root, "grep", "-nwF", name, commit, "--", *PRODUCT, check=False)
        out += f"=== {name} ===\n" + (found.replace(commit + ":", "").replace(commit + "-", "")[:4200] or "nowhere in the product") + "\n"
    return out[:3 * CODE]


def evidence(root, commit, one, k, product, tests):
    """The excerpts the judge reads for one item, numbered K."""
    said = one["text"] + " " + one["now"][:800]
    out = [mechanics.excerpt(f"item {k} ({one['file']} section {one['n']})", f"FATE: {one['fate']}\nITEM: {one['text'][:3000]}"),
           mechanics.excerpt(f"what the roadmap says now for item {k}", fitting(one) or "the same text")]
    shown = ""
    if one["fate"] in ("ticked", "gone"):
        shown, tested = nearest(said, product), nearest(said, tests)
        out += [mechanics.excerpt(f"nearest product changes for item {k}", shown), mechanics.excerpt(f"nearest test changes for item {k}", tested)]
        shown += TESTS_FROM + tested
    return [*out, mechanics.excerpt(f"tree for item {k}", where(root, commit, said, shown))]


def judge(root, old, commit, items, ask=None, deadline=None):
    """Adds `verdict` and `why` to each item; None where there was no answer. Items share a question while the evidence fits
    what the judge takes."""
    ask = ask or mechanics.ask
    subjects, found = hunks(root, old, commit) if items else ("", [])
    tests = [h for h in found if TEST.search(h[1].split()[0])]
    product = [h for h in found if h not in tests]
    intro = mechanics.excerpt("commits that changed the product", subjects or "none")

    def put(rows):
        """Asks about ROWS of (item, its excerpts as a function of its number), and returns what each doubt wants to see."""
        asked, wanted = [], {}
        for one, shown in rows:
            for fresh in (False, True):
                if fresh or not asked:
                    asked.append(([], [intro]))
                part, held = asked[-1]
                more = shown(len(part) + 1)
                if not part or (len(part) < BATCH and sum(len(e["text"]) for e in held + more) <= ROOM):
                    part.append(one)
                    held += more
                    break
        for part, held in asked:
            want = list(range(1, len(part) + 1))
            # A question that has begun is never cut short: killed half way, a paid call stays open in the judge's ledger and
            # the judge refuses every use until it is settled by hand (2026-12-19, 35 minutes).
            answer = None if deadline and time.monotonic() > deadline else ask(USE, QUESTION, held, SCHEMA, root=root,
                         accept=lambda a, want=want: sorted(e["n"] for e in a["items"]) == want and all(e["why"].strip() for e in a["items"]))
            said = {e["n"]: e for e in answer["items"]} if answer else {}
            for k, one in enumerate(part, 1):
                if k in said:
                    one["verdict"], one["why"] = said[k]["verdict"], said[k]["why"]
                    wanted[id(one)] = said[k]["look"] if said[k]["verdict"] == "doubt" else []
                else:
                    one.setdefault("verdict", None)
                    one.setdefault("why", "no answer from the judge")
        return wanted

    wanted = put([(one, lambda k, one=one: evidence(root, commit, one, k, product, tests)) for one in items])
    files = {id(one): list(dict.fromkeys(h.split()[0] for h in nearest(one["text"] + one["now"][:800], product).split("\n\n") if h.startswith(PRODUCT)))
             for one in items if wanted.get(id(one))}
    again = [(one, code(root, commit, wanted.get(id(one), []), files.get(id(one), []))) for one in items]
    put([(one, lambda k, one=one, seen=seen: [*evidence(root, commit, one, k, product, tests),
                                              *[mechanics.excerpt(f"code you asked to see for item {k}", seen[at:at + CODE])
                                                for at in range(0, len(seen), CODE)]]) for one, seen in again if seen])
    return items


def report(root, old, new, state=None, ask=None):
    items = judge(root, old, new, fates(root, old, new), ask, time.monotonic() + BUDGET)
    approved, alerts = mechanics.may_act(USE, root=root), []
    for one in items:
        line = f"{one['file']} section {one['n']}: {one['fate']}: {one['text'].splitlines()[0][:110]} ({one['why'][:200]})"
        if state:
            with open(state / "item-fates.jsonl", "a", encoding="utf-8") as log:
                log.write(json.dumps({"at": int(time.time()), "commit": new, **{k: one[k] for k in ("file", "n", "fate", "verdict", "why")},
                                      "text": one["text"][:300]}) + "\n")
        if one["verdict"] is None or not approved:
            alerts.append(f"ALERT item not judged, read it yourself: {line}")
        elif one["verdict"] == "doubt":
            mechanics.decide(USE, "named a doubtful item", line, root=root)
            alerts.append(f"ALERT item doubtful: {line}")
    for alert in alerts:
        print(alert)
    if state and alerts:                                   # on disk before the mark moves, so a stop loses none
        now = datetime.datetime.now().astimezone().isoformat(timespec="seconds")      # the form check.sh cuts off
        with open(state / "alerts.log", "a", encoding="utf-8") as log:
            log.writelines(f"{now} {alert}\n" for alert in alerts)
            log.flush()
            os.fsync(log.fileno())
    return items


def main(argv=None):
    ap = argparse.ArgumentParser(description="whether each item that left the open work is done, carried or rightly excused")
    ap.add_argument("commits", nargs="*")
    ap.add_argument("--root", type=pathlib.Path, default=HERE.parent)
    ap.add_argument("--since-last", action="store_true")
    ap.add_argument("--state", type=pathlib.Path)
    ap.add_argument("--dry", action="store_true")
    args = ap.parse_args(argv)
    if not args.since_last:
        if len(args.commits) != 2:
            ap.error("two commits, or --since-last")
        if args.dry:
            for one in fates(args.root, *args.commits):
                print(f"{one['fate']:8} {one['file']} section {one['n']}: {one['text'].splitlines()[0][:130]}")
            return 0
        report(args.root, *args.commits, args.state)
        return 0
    state = args.state or args.root / ".claude/overnight/watcher"
    mark, new = state / "item-fates.last", git.__wrapped__(args.root, "rev-parse", "origin/main").strip()   # never remembered: it moves
    old = mark.read_text().strip() if mark.is_file() else ""
    if old and old != new:
        behind = git(args.root, "rev-list", "--reverse", "--first-parent", f"{old}..{new}").split()
        new = behind[:STEP][-1] if behind else new         # a long backlog is read a step a run, and each step is kept
        report(args.root, old, new, state)                 # a run cut short leaves the mark, so nothing is passed over
    mark.write_text(new + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
