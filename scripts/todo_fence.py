#!/usr/bin/env python3
"""One fence tracker for every TODO GATE parser, wrapping the section-36 primitive.

WHY A SHIM AND NOT FOUR IMPORTS. `cache_schema.fence_scan` lives under
`scripts/todo-graph/`, whose directory name is not a legal Python identifier, so
every caller outside that directory has to load it by path. Four copies of an
`importlib.util.spec_from_file_location` dance is four places to get the path
wrong and four places a later move has to be repeated -- and the whole point of
section 36 was ONE tracker rather than one per parser. The import lives here.

WHY THE SURFACE IS `fence_scan` AND NOT A MASK. A mask alone is NOT enough for a
gate. `cache_schema.fence_mask` is fail-closed about emitting wrong structure --
an unclosed fence masks its opener through EOF -- but for a parser whose output
REFUSES a commit or a fixpoint that same rule is fail-OPEN: every later item,
heading, row and stamp disappears, so the gate goes quiet on exactly the
malformed document it should be loudest about. `build.py:1030` already consumes
`fence_scan` and REFUSES rather than publishing the erasure; a gate that took
only the mask would silently disagree with the producer about the same file.
So the terminal flags are part of this module's surface, the shared
`ScanResult.unclosed_reason()` gives all four gates one wording, and each of
them turns a truthy reason into a visible refusal (Codex design review, section
38, [high]). The mask-only wrapper this module once exported was retired in
section 49 having never acquired a caller -- see the note below `__all__`.

Measured 2026-08-11 across all 281 files under `todo/`: ZERO carry an unclosed
fence and ZERO carry an unclosed HTML comment, so the refusal costs nothing
today. That is the argument for adding it now rather than when it first fires.
"""
from __future__ import annotations

import importlib.util
import os
import re
import subprocess
import sys
from pathlib import Path

__all__ = [
    "fence_scan", "scan_text",
    "terminal_category", "classify_heading", "heading_report", "is_h2",
    "h2_title",
    "mask_text", "replace_atomically",
    "StagedSnapshotError", "index_tree", "staged_docs",
]

# RETIRED 2026-08-17 by `scripts/lint/check_alias_staleness.py`, the promotion of
# the `alias-staleness` finding class: `fence_step`, `fence_mask`, `unmasked` and
# `unclosed_reason`. The first two had no reference anywhere in the tracked tree,
# and the last two were reached only by their own tests. Production callers of
# the last one were never using this function at all -- they call the
# `ScanResult.unclosed_reason()` METHOD, which shares the name and nothing else,
# and is exactly why a textual scan reported 22 healthy references to a wrapper
# no gate calls. Re-add any of them WITH a caller, never ahead of one.

_CS = None


def _cache_schema():
    """The section-36 tracker, loaded by path and memoised.

    Loaded by path rather than by `sys.path` insertion on purpose: prepending
    `scripts/todo-graph/` to the global path makes every later plain-name import
    in the calling process resolve against that directory too, and these four
    callers are pre-commit gates running inside other tools' processes.

    AN ALREADY-IMPORTED COPY WINS. `todo-reachability.py:49` puts
    `scripts/todo-graph/` on `sys.path` and imports `cache_schema` for the
    shared cache validator, so a by-path load here would give that process a
    SECOND module object for the same source -- two sets of compiled regexes
    and two of every module-level constant, differing by identity even when
    they agree by value. Reusing the live one keeps `is` comparisons and
    `isinstance` checks against its types meaningful.
    """
    global _CS
    if _CS is None:
        _CS = sys.modules.get("cache_schema")
    if _CS is None:
        src = Path(__file__).resolve().parent / "todo-graph" / "cache_schema.py"
        spec = importlib.util.spec_from_file_location("_todo_cache_schema", src)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _CS = mod
    return _CS


def fence_scan(lines):
    """A `ScanResult` -- see `cache_schema.fence_scan`.

    NOT A TUPLE since section 42. A gate takes `.mask` and calls
    `.require_closed()` (or reads `.terminal`); the old positional unpack now
    raises `TypeError` rather than silently reading the terminal object as a
    boolean flag.
    """
    return _cache_schema().fence_scan(list(lines))


def scan_text(text: str):
    """A `ScanResult` for a whole document, `lines` included.

    THE SHARED NORMALISER, same as the producer and the validator. This split
    on `"\\n"` alone so a line number indexed the caller's own
    `read_text().split("\\n")`, and once `cache_schema.scan_text` began folding
    every `splitlines()` break the two disagreed about the same document: a
    valid CRLF file with a CLOSED fence reported `unclosed_fence=True` through
    this shim while the producer reported False, so the gates would refuse a
    file the builder accepts (Codex adversarial, section 39 round 3, [medium]).
    That is exactly the producer/gate split this module exists to end, so the
    shim adopts the contract rather than keeping its own.

    The coordinate promise still holds where it matters: normalisation only
    REPLACES a separator with `\\n`, never inserts or removes one, so the line
    COUNT and every line INDEX are unchanged.
    """
    return _cache_schema().scan_text(text)


def terminal_category(terminal) -> str:
    """The producer error category for a `Terminal` -- see `cache_schema`.

    Shared so a gate reporting an unreadable document labels it exactly as
    `build.py` does; a local two-flag ternary would call an unclosed `<script>`
    a comment.
    """
    return _cache_schema().terminal_category(terminal)


def classify_heading(line: str):
    """The ONE `## N.` rule -- see `cache_schema.classify_heading`.

    Here for the same reason the terminal helpers are: the gates reach the
    tracker through this shim and should not each learn where the rule lives.
    Section 43 routed `todo-reachability.py` and `todo-section-order.py` here,
    which is what let their two private grammars be deleted rather than merely
    documented as divergent.
    """
    return _cache_schema().classify_heading(line)


def is_h2(line: str) -> bool:
    """The BOUNDARY rule -- see `cache_schema.is_h2`.

    Paired with `classify_heading` deliberately: a consumer that takes one from
    here and hand-rolls the other is how section 43's walks desynchronised.
    """
    return _cache_schema().is_h2(line)


def section_blocks(text: str, unmasked: bool = False) -> list:
    """[(n, title, lines)] for every `## N.` section of a roadmap document, in file order.

    THE ONE SPLITTER for consumers that want a section's own lines: a section
    starts at a heading `classify_heading` accepts and ends at the next line
    `is_h2` accepts, and a line inside a code fence is neither. `lines` holds
    the heading line first; with `unmasked`, the lines inside a code fence (examples) are left out, so a
    provenance line or checkbox shown in an example is never read as the section's own. Hand-written `re.split` / `startswith("## ")`
    splitters were what the section 43 AST check kept finding (TODO-08
    section 84's judge and replay, 2026-12-01).
    """
    scan = scan_text(text)
    out = []
    cur = None
    for line, masked in zip(scan.lines, scan.mask):
        if not masked and is_h2(line):
            head = classify_heading(line)
            cur = (head.n, head.title, [line]) if head.kind == "ok" else None
            if cur is not None:
                out.append(cur)
            continue
        if cur is not None and not (unmasked and masked):
            cur[2].append(line)
    return out


def is_order_heading(line) -> bool:
    """The `## Implementation Order` heading, with or without words after it, as the graph parser takes it."""
    return (h2_title(line) or "").startswith("Implementation Order")


RELEASE_RE = re.compile(r"^\*\*Release:\*\*[ \t]*(?P<value>.*?)\s*$")   # parser-allow: this repo's own line


def release_of(lines, mask=None) -> str:
    """What a section's `**Release:**` line says, by the plan's own grammar and never from a fenced example; `1` when
    it says nothing the plan accepts, because a section without the line counts as needed for the first release."""
    mask = mask if mask is not None else [False] * len(lines)
    got = next((m.group("value") for b, masked in zip(lines, mask) if not masked for m in [RELEASE_RE.match(b)] if m), "")
    return got if got in ("1", "later") else "1"


CONTINUED_PREFIX = "> **Continued in:** "
# A successor is named with the repository's two-digit TODO number (`TODO-11-`), so one number has one spelling.
# Every repeat is bounded (a title 200 characters, a file name 120, a plain-text name 200), so each match attempt
# scans a fixed span and a malformed line (thousands of `[`, or of `TODO-11-`) reads in linear time.
_SUCCESSOR = re.compile(r"\[(?P<title>[^\]\[]{1,200})\]\((?P<link>TODO-\d\d-[A-Za-z0-9-]{1,120}\.md)\)"   # parser-allow: own pointer
                        r"|(?P<bare>TODO-\d\d-[A-Za-z0-9-]{1,120}\.md)(?:\s*\((?P<named>[^)(]{1,200})\))?")


def successors(text: str, todo: str, with_line: bool = False) -> list:
    """[(repository path, title, linked)] of the files `todo` continues in, from its `> **Continued in:**` lines
    before its first section. A TODO file holds 99 sections; before it fills, the file names its successor with a
    proper subject name, as plain text (`TODO-11-review-pipeline.md (Review Pipeline)`) until the file exists and
    as a link (`[TODO-11 -- Review Pipeline](TODO-11-review-pipeline.md)`) once it does. Lines inside a code fence
    are examples, never declarations, and never end the scan. With `with_line`, each tuple also carries the line
    index the declaration was read from."""
    base = os.path.dirname(todo)
    scan = scan_text(text)
    out = []
    for i, (line, masked) in enumerate(zip(scan.lines, scan.mask)):
        if masked:
            continue
        if is_h2(line) and classify_heading(line).kind == "ok":
            break
        if line.startswith(CONTINUED_PREFIX):
            m = _SUCCESSOR.search(line[len(CONTINUED_PREFIX):])
            if m:
                name = m.group("link") or m.group("bare")
                title = (m.group("title") or m.group("named") or "").strip()
                item = (os.path.normpath(os.path.join(base, name)), title, bool(m.group("link")))
                out.append(item + (i,) if with_line else item)
    return out


RESERVED_PREFIX = "> **Moved numbers:** "


def reserved_numbers(text: str) -> set:
    """The section numbers a TODO file gave up when its sections moved to other files (its `> **Moved numbers:**`
    line before the first section, `48-59, 63, 71` style). They are never reused: a receipt or a link written under
    the old number now names the moved section, so a new section there would inherit another section's history."""
    scan = scan_text(text)
    out = set()
    for line, masked in zip(scan.lines, scan.mask):
        if masked:
            continue
        if is_h2(line) and classify_heading(line).kind == "ok":
            break
        if line.startswith(RESERVED_PREFIX):
            for a, b in re.findall(r"(\d+)(?:-(\d+))?", line[len(RESERVED_PREFIX):].split("(", 1)[0]):
                out.update(range(int(a), int(b or a) + 1))
    return out


def continued_in(text: str, todo: str) -> list:
    """The repository paths of the files `todo` continues in (`successors`)."""
    return [path for path, _title, _linked in successors(text, todo)]


def spawned_from_elsewhere(line: str) -> bool:
    """True for a provenance line naming a section of another file (`... (review) of [TODO-NN](...)`): that line
    belongs to the parent's numbering, never to the file it sits in."""
    return line.startswith("> **Spawned-by:**") and ") of [" in line


def h2_title(line: str):
    """The title of any `## ` heading -- see `cache_schema.h2_title`."""
    return _cache_schema().h2_title(line)


def heading_report(line_no: int, result) -> str:
    """The shared wording for an unrepresentable heading -- see `cache_schema`.

    Paired with `classify_heading` for the same reason `terminal_category` is
    paired with the scan's own terminal wording: a gate and the producer
    disagreeing about how to describe one malformed heading reads as two
    separate defects.
    """
    return _cache_schema().heading_report(line_no, result)


def replace_atomically(path, text: str, expect: str) -> None:
    """Rewrite `path` with `text`, or raise having changed nothing.

    THE OBVIOUS SPELLING DESTROYS DATA. `open(path, "w")` TRUNCATES before the
    new bytes are committed, so a full disk, an interruption, or a killed
    process leaves a TODO empty or half-written -- and both repair tools that
    call this run unattended, where a truncated roadmap is not noticed until
    something else refuses to parse it (Codex adversarial, section 41
    post-commit, [high]). Writing a sibling temp file, flushing it to disk and
    then `os.replace`-ing means the file is either the old bytes or the new
    ones, never neither.

    `expect` closes the read-modify-write race the same way: these tools read a
    document, compute a rewrite, and only then write. An edit landing in that
    window would be silently overwritten by a rewrite of the version we read,
    so the bytes on disk are re-checked immediately before the swap. It is not
    a lock -- a writer between this check and the replace still wins -- but it
    turns the common case (an editor save, an operator repair, a concurrent
    hook) from silent loss into a refusal the caller reports.

    The directory fsync is what makes the RENAME durable rather than merely the
    file contents; without it a crash can leave the directory entry pointing at
    the old inode with the new data already on disk.
    """
    path = Path(path)
    current = path.read_text(encoding="utf-8")
    if current != expect:
        raise OSError(f"{path}: changed on disk since it was read; not rewritten")
    tmp = path.with_name(f".{path.name}.todo-tmp-{os.getpid()}")
    try:
        with open(tmp, "w", encoding="utf-8") as fh:
            fh.write(text)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp, path)
    except BaseException:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise
    dir_fd = os.open(path.parent or ".", os.O_RDONLY)
    try:
        os.fsync(dir_fd)
    finally:
        os.close(dir_fd)


class StagedSnapshotError(RuntimeError):
    """The staged index could not be read as one coherent generation.

    An EXCEPTION rather than a None return, because every caller here is a GATE:
    silently degrading to the working tree is the exact failure this helper
    exists to remove, and a return value invites exactly that.
    """


def _git(root, *args, **kw):
    return subprocess.run(["git", "-C", str(root)] + list(args),
                          capture_output=True, check=False, **kw)


def index_tree(root) -> str:
    """The tree id of the CURRENT index -- a generation fingerprint.

    `git write-tree` also REFUSES an index with unmerged paths, so a conflicted
    tree is rejected here rather than each caller inventing its own check.
    """
    r = _git(root, "write-tree")
    if r.returncode != 0:
        raise StagedSnapshotError(
            "cannot pin the index (unmerged paths, or git refused write-tree): "
            + r.stderr.decode("utf-8", "replace").strip()[:200])
    return r.stdout.decode("ascii").strip()


# Git object modes that are a readable text document. A symlink (120000) is
# ALSO reported as a blob by `cat-file`, but its content is the link TARGET
# PATHNAME -- scanning that as Markdown finds no headings, no rows and no
# stamps, so a symlinked TODO would sail through a gate that a worktree
# `read_text()` (which follows the link) would have judged on the real file.
# A gitlink (160000) refuses only incidentally, because its object type is
# `commit` rather than `blob`. Both are named here instead (Codex adversarial,
# section 38 review, [high]).
_TEXT_MODES = (b"100644", b"100755")


def staged_docs(root):
    """`(docs, tree_id)` for every `todo/**.md` IN THE INDEX.

    `docs` maps a repo-relative path to its staged text. Raises
    `StagedSnapshotError` on anything that would make the answer partial or
    ambiguous -- an unmerged index, a non-regular entry, malformed `cat-file`
    framing, an undecodable blob, or an index that MOVED while being read.

    ONE SNAPSHOT, SHARED BY BOTH STAGED GATES. `lint.sh` Checks 10/11 and
    `todo-staged-check.py` were each enumerating the index their own way and
    disagreed about three real cases: git C-QUOTES a non-ASCII or newline path
    in `--name-only` output so one gate never saw such a file at all, an
    unmerged entry fell back to worktree bytes in one and refused in the other,
    and an undecodable blob raised in one and was skipped in the other. Two
    mechanisms for one invariant is the drift this module exists to end
    (Codex consistency, section 38 review, [medium]).

    GENERATION-BOUND. The tree id is taken before AND after the read and must
    match, so a `git add` landing mid-read cannot hand a caller a mask from one
    generation and line numbers from another. Callers that derive anything
    ELSE from the index (a diff, say) re-check `index_tree()` against the
    returned id afterwards.
    """
    tree_before = index_tree(root)
    ls = _git(root, "ls-files", "-z", "-s", "--", "todo")
    if ls.returncode != 0:
        raise StagedSnapshotError("git ls-files failed on todo/")
    entries = []
    for rec in ls.stdout.split(b"\0"):
        if not rec:
            continue
        meta, sep, path = rec.partition(b"\t")
        parts = meta.split()
        if not sep or len(parts) != 3:
            raise StagedSnapshotError("unparseable ls-files record")
        mode, sha, stage = parts
        if stage != b"0":
            raise StagedSnapshotError(
                "unmerged index entry: " + path.decode("utf-8", "replace"))
        if not path.endswith(b".md"):
            continue
        if mode not in _TEXT_MODES:
            raise StagedSnapshotError(
                "non-regular index entry (mode %s): %s -- a symlink or gitlink "
                "is not a document this gate can read"
                % (mode.decode(), path.decode("utf-8", "replace")))
        entries.append((sha.decode("ascii"), path))
    docs = {}
    if entries:
        batch = _git(root, "cat-file", "--batch",
                     input=b"\n".join(s.encode() for s, _ in entries) + b"\n")
        if batch.returncode != 0:
            raise StagedSnapshotError("git cat-file --batch failed")
        out, pos = batch.stdout, 0
        # STRICT FRAMING. Every field is checked because none of them is free:
        # an unchecked size desynchronises the walk so one file's content is
        # attributed to another path, and an unchecked response id means a
        # `missing`/`ambiguous` reply is silently consumed as the next blob
        # (Codex adversarial, section 38 review, [medium]).
        for want_sha, path in entries:
            nl = out.find(b"\n", pos)
            if nl < 0:
                raise StagedSnapshotError("truncated cat-file response")
            hdr = out[pos:nl].split()
            if len(hdr) != 3 or hdr[1] != b"blob":
                raise StagedSnapshotError(
                    "unexpected cat-file response: "
                    + out[pos:nl].decode("utf-8", "replace")[:120])
            if hdr[0].decode("ascii") != want_sha:
                raise StagedSnapshotError("cat-file returned a different object")
            try:
                size = int(hdr[2])
            except ValueError:
                raise StagedSnapshotError("non-numeric cat-file size")
            body_start = nl + 1
            if size < 0 or body_start + size + 1 > len(out):
                raise StagedSnapshotError("cat-file size out of range")
            body = out[body_start:body_start + size]
            if out[body_start + size:body_start + size + 1] != b"\n":
                raise StagedSnapshotError("missing cat-file record separator")
            pos = body_start + size + 1
            try:
                docs[path.decode("utf-8")] = body.decode("utf-8")
            except UnicodeDecodeError:
                raise StagedSnapshotError(
                    "undecodable staged blob: "
                    + path.decode("utf-8", "replace"))
        if pos != len(out):
            raise StagedSnapshotError("trailing bytes after the last cat-file record")
    tree_after = index_tree(root)
    if tree_after != tree_before:
        raise StagedSnapshotError(
            "the index changed while it was being read (a concurrent `git add`) "
            "-- refusing rather than mixing two generations")
    return docs, tree_before


def mask_text(text: str) -> str:
    """`text` with every fenced/commented line blanked to same-length spaces.

    Same length LINE FOR LINE, so a whole-text regex caller keeps its
    coordinates within the returned string and can still slice it.

    THE COORDINATE BASE IS THE RETURNED TEXT, not the argument, and saying so
    is the honest version of the older promise. `scan_text` now applies the
    shared newline normaliser, which strips a BOM and folds CRLF -- both change
    the byte length -- so an offset here indexes the NORMALISED document. Every
    caller works entirely within this result (`lint.sh:991` regexes the
    returned string and never mixes it with the raw bytes), which is the usage
    the guarantee is written for; a caller needing raw-byte offsets must
    normalise first and use that as its own base (Codex adversarial, section 39
    round 3, [medium]).

    ONLY SAFE WITH LINE-LOCAL PATTERNS, and that is not a style preference.
    `\\s` and a negated class like `[^|]` both match a newline, so blanking the
    lines between two real ones lets a pattern spanning `\\s+` JOIN them.
    Reproduced 2026-08-11: a bare `##` line, a fenced block, then a `12. Title`
    line matches `^##\\s+12\\.\\s+(.+?)$` after masking though it matches nothing
    before, fabricating a section the file does not have; `| a | b` followed by
    a real row likewise satisfies an `[^|]*`-based Implementation Order pattern
    across the newline. Callers must use `[ \\t]` and `[^|\\n]`
    (Codex design review, section 38, [medium]). `scripts/tests/test_todo_fence.py`
    pins both the fabrication and its line-local suppression.
    """
    r = scan_text(text)
    return "\n".join(" " * len(l) if r.mask[i] else l
                     for i, l in enumerate(r.lines))
