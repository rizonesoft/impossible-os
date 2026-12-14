#!/usr/bin/env python3
"""The candidate a review pass reads: one fingerprint of the working tree against HEAD, and the files the pass
covers. Each is read whole or refused (exit 2), never returned partly read.

    python3 scripts/review_candidate.py snapshot [--exclude DIR]
    python3 scripts/review_candidate.py prepare --base OID --head OID [--exclude DIR] --out FILE --untracked-out FILE

`snapshot` prints a sha256 over the tracked changes (a binary patch against HEAD, or the empty tree in a
repository with no commit yet), every status record, and each
untracked entry read without following links: a symlink by its target text, a regular file by its mode and the
bytes it held when the read began, anything else by its type alone, never opened (a FIFO would block the read).
A clean tree hashes nothing, so its digest is the sha256 of empty input, which review_pin.py checks a
reconciliation start against.

`prepare` is the dispatcher's one read before a pass: it prints the same fingerprint and, from the same status
walk, writes the files the pass covers to FILE, NUL-separated (the section's change BASE..HEAD and the working
tree's against HEAD, both sides of every rename, every untracked entry), and lists the untracked entries for the
reviewer's prompt, one per line, a link shown with its target and a non-file with its type, since neither diff
shows them.

DIR (the dispatcher's own reviews directory) is left out of every read when it sits inside the tree, matched
literally: its transcript appears before the reviewer starts and grows while it runs. Pathspec settings from the
environment (GIT_LITERAL_PATHSPECS and its siblings) are dropped, so the exclusion and every path read the same
everywhere.
"""
import argparse
import hashlib
import json
import os
import stat
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import bounded_run                                         # the shared bounded runner beside this script
import generated_files                                     # shared generated-stat file classification

TIMEOUT = 120
CHUNK = 1 << 20
DIRTY_CAP = 200
README_MAX = 4 << 20
EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
PATHSPEC_ENV = ("GIT_LITERAL_PATHSPECS", "GIT_GLOB_PATHSPECS", "GIT_NOGLOB_PATHSPECS", "GIT_ICASE_PATHSPECS")
KINDS = {stat.S_IFIFO: "named pipe", stat.S_IFSOCK: "socket", stat.S_IFCHR: "character device",
         stat.S_IFBLK: "block device", stat.S_IFDIR: "directory"}


class Refused(Exception):
    """The candidate could not be read whole; the dispatcher refuses the pass."""


def _env():
    # Stored objects only: a replacement ref would let the review read other bytes than the commit it names
    # and a push sends (the dash check reads stored history the same way).
    return {**{k: v for k, v in os.environ.items() if k not in PATHSPEC_ENV}, "GIT_NO_REPLACE_OBJECTS": "1"}


def _run(top, args, sink=None):
    """(exit status, stdout, stderr) of one git command, bounded as a process group (scripts/bounded_run.py):
    a helper git starts (a clean filter, a monitor hook) holding its pipes past the deadline is ended with it."""
    cmd = ["git", "--no-optional-locks", *(["-C", top] if top else []), *args]
    try:
        return bounded_run.run(cmd, f"git {args[0]}", timeout=TIMEOUT, env=_env(), sink=sink, keep_stderr=True)
    except (OSError, ValueError) as exc:
        raise Refused(f"git {args[0]} could not run: {exc}") from None


def _git(top, *args, sink=None):
    rc, out, err = _run(top, args, sink)
    if rc != 0:
        raise Refused(f"git {args[0]} exited {rc}: {err.decode(errors='replace').strip()}")
    return out


def _top():
    rc, out, _err = _run("", ("rev-parse", "--show-toplevel"))
    # git ends the path with one LF; a directory name can itself end in LF, so exactly that one is taken off.
    if rc != 0 or not out.endswith(b"\n") or len(out) < 2:
        raise Refused("not inside a git work tree")
    return os.path.realpath(os.fsdecode(out[:-1]))


def _scope(top, exclude):
    """The pathspec for the whole tree, less the reviews directory (matched literally) when it sits inside."""
    spec = [":(top)"]
    if exclude:
        rel = os.path.relpath(os.path.realpath(exclude), top)
        if rel != "." and rel != ".." and not rel.startswith(".." + os.sep):
            spec.append(f":(top,exclude,literal){rel}")
    return ["--", *spec]


def _status(top, scope):
    """(raw status bytes, untracked paths as bytes, tracked changed paths as bytes). git status exits 0 after a
    directory it could not open, leaving that directory's files out and saying so only on stderr; so any
    message from it refuses, rather than certify a tree with entries missing."""
    args = ("status", "--porcelain=v1", "-z", "--untracked-files=all", "--no-renames", *scope)
    rc, raw, err = _run(top, args)
    if rc != 0 or err:
        raise Refused(f"git status could not read the whole working tree (exit {rc}): "
                      f"{err.decode(errors='replace').strip()}")
    records = [rec for rec in raw.split(b"\0") if rec]
    untracked = [rec[3:] for rec in records if rec[:3] == b"?? "]
    return raw, untracked, [rec[3:] for rec in records if rec[:3] != b"?? "]


def _parent(top_fd, rel):
    """(descriptor of the directory holding `rel`, its last name), reached one component at a time from the
    checkout's own descriptor and never through a link: a directory replaced by a link after the status walk
    refuses instead of leading the read outside the checkout."""
    *dirs, name = rel.split(b"/")
    fd = os.dup(top_fd)
    try:
        for part in dirs:
            step = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            os.close(fd)
            fd = step
    except BaseException:
        os.close(fd)
        raise
    return fd, name


def _entry(top_fd, rel):
    """(record, note) for one untracked entry, read without following a link (the entry's own, or any
    directory above it) and without opening anything but a regular file. A regular file is read to the size it
    had when opened and refused if it changed meanwhile, so a file still being written can neither stall the
    read nor be half-read. `note` describes a non-file for the reviewer, or is None."""
    # git lists a directory it does not descend into (a nested repository) with a trailing slash: the entry
    # is that directory itself, recorded by its type.
    rel = rel[:-1] if rel.endswith(b"/") and len(rel) > 1 else rel
    try:
        pfd, name = _parent(top_fd, rel)
    except OSError as exc:
        raise Refused(f"the untracked entry {os.fsdecode(rel)} could not be reached: {exc.strerror}") from None
    try:
        return _entry_in(pfd, name, rel)
    finally:
        os.close(pfd)


def _entry_in(pfd, name, rel):
    try:
        st = os.stat(name, dir_fd=pfd, follow_symlinks=False)
        if stat.S_ISLNK(st.st_mode):
            target = os.readlink(name, dir_fd=pfd)
            return b"L\0" + target, f"a symbolic link to {shown(target)}: review the link text, not what it points at"
        if not stat.S_ISREG(st.st_mode):
            kind = KINDS.get(stat.S_IFMT(st.st_mode), "special file")
            return b"T\0" + str(stat.S_IFMT(st.st_mode)).encode(), f"a {kind}, not a file: nothing to read"
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=pfd)
        try:
            opened = os.fstat(fd)
            if not stat.S_ISREG(opened.st_mode) or (opened.st_dev, opened.st_ino) != (st.st_dev, st.st_ino):
                raise Refused(f"{os.fsdecode(rel)} was replaced while it was read")
            h, left = hashlib.sha256(), opened.st_size
            while left:
                chunk = os.read(fd, min(left, CHUNK))
                if not chunk:
                    break
                h.update(chunk)
                left -= len(chunk)
            after = os.fstat(fd)
        finally:
            os.close(fd)
        # The mode is part of the record (the execute bit), so a chmod meanwhile changes the candidate too.
        if left or (after.st_size, after.st_mtime_ns, after.st_mode) != (opened.st_size, opened.st_mtime_ns,
                                                                         opened.st_mode):
            raise Refused(f"{os.fsdecode(rel)} changed while it was read")
        # An editor that saves by renaming a new file over this one leaves the open descriptor on the old
        # bytes: the name must still lead to the file that was read.
        now = os.stat(name, dir_fd=pfd, follow_symlinks=False)
        if (now.st_dev, now.st_ino) != (opened.st_dev, opened.st_ino):
            raise Refused(f"{os.fsdecode(rel)} was replaced while it was read")
        if now.st_mode != opened.st_mode:
            raise Refused(f"{os.fsdecode(rel)} changed while it was read")
        # The owner's execute bit is the one git stages (core.fileMode): 0755 and 0655 stage differently.
        return b"F\0" + (b"x" if opened.st_mode & stat.S_IXUSR else b"-") + b"\0" + h.hexdigest().encode(), None
    except OSError as exc:
        raise Refused(f"the untracked entry {os.fsdecode(rel)} could not be read: {exc.strerror}") from None


def _head(top):
    """The commit the tracked changes are taken against: HEAD's object id, or the empty tree while HEAD names
    a branch with no commit yet (a new repository). A HEAD that names nothing readable refuses."""
    rc, out, _err = _run(top, ("rev-parse", "-q", "--verify", "HEAD^{commit}"))
    if rc == 0:
        return out.decode("ascii", "replace").strip()
    rc, _out, _err = _run(top, ("symbolic-ref", "-q", "HEAD"))
    if rc == 0:
        return EMPTY_TREE
    raise Refused("HEAD names no commit and no branch")


def _fingerprint(top, scope, status, head):
    """(digest, HEAD's object id, [(path, note)] for the untracked entries), the tracked changes taken
    against `head`, the HEAD read before the status walk. A status with no tracked change has no patch to
    take."""
    h = hashlib.sha256()
    raw, untracked, tracked = status
    if tracked:
        _git(top, "diff", head, "--binary", "--no-ext-diff", "--no-textconv", "--no-renames", *scope,
             sink=h.update)
    h.update(raw)
    notes = []
    if untracked:
        top_fd = os.open(top, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            for rel in untracked:
                record, note = _entry(top_fd, rel)
                h.update(rel + b"\0" + record + b"\0")
                notes.append((rel, note))
        finally:
            os.close(top_fd)
    return h.hexdigest(), head, notes


def _read(top, scope):
    """(digest, HEAD, notes, status) of one candidate. HEAD is read before the status walk and again after
    the digest: a commit or a reset meanwhile would pair a status taken against one commit with another, so
    it refuses."""
    grafts = os.environ.get("GIT_GRAFT_FILE") or os.fsdecode(
        _git(top, "rev-parse", "--path-format=absolute", "--git-path", "info/grafts").strip())
    if os.path.lexists(grafts):
        raise Refused(f"a graft file ({grafts}) rewrites the history git shows, so the review could read other "
                      "commits than the push sends; convert it (git replace --convert-graft-file) or remove it")
    head = _head(top)
    status = _status(top, scope)
    digest, _head_used, notes = _fingerprint(top, scope, status, head)
    if _head(top) != head:
        raise Refused("the candidate changed while it was read (a commit, or a change to the index); run again")
    return digest, head, notes, status


def snapshot(exclude=""):
    top = _top()
    scope = _scope(top, exclude)
    return _read(top, scope)[0]


def _read_regular_bytes(top_fd, rel: bytes, max_bytes: int = README_MAX) -> bytes | None:
    """Read a regular working-tree file without following links, verifying stability. Returns None on any
    non-regular entry, link, oversized file, or concurrent change."""
    try:
        pfd, name = _parent(top_fd, rel)
    except OSError:
        return None
    try:
        st = os.stat(name, dir_fd=pfd, follow_symlinks=False)
        if not stat.S_ISREG(st.st_mode) or st.st_size > max_bytes:
            return None
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=pfd)
        try:
            opened = os.fstat(fd)
            if not stat.S_ISREG(opened.st_mode) or (opened.st_dev, opened.st_ino) != (st.st_dev, st.st_ino):
                return None
            if opened.st_size > max_bytes:
                return None
            chunks = []
            left = opened.st_size
            while left:
                chunk = os.read(fd, min(left, CHUNK))
                if not chunk:
                    return None
                chunks.append(chunk)
                left -= len(chunk)
            after = os.fstat(fd)
        finally:
            os.close(fd)
        if (after.st_size, after.st_mtime_ns, after.st_mode) != (
            opened.st_size, opened.st_mtime_ns, opened.st_mode,
        ):
            return None
        now = os.stat(name, dir_fd=pfd, follow_symlinks=False)
        if (now.st_dev, now.st_ino) != (opened.st_dev, opened.st_ino) or now.st_mode != opened.st_mode:
            return None
        return b"".join(chunks)
    except OSError:
        return None
    finally:
        os.close(pfd)


def _classify_dirty(top, status, head):
    """Classify working-tree dirt from the same `_status` walk that produced `worktree_sha256`.
    Returns `(dirty_paths, dirty_overflow, generated_only_dirty)`."""
    raw, untracked, _tracked = status
    records = [rec for rec in raw.split(b"\0") if rec]
    all_paths = sorted({os.fsdecode(rec[3:]) for rec in records if len(rec) > 3})
    overflow = len(all_paths) > DIRTY_CAP
    dirty_paths = all_paths[:DIRTY_CAP]
    if not records or overflow or head == EMPTY_TREE or untracked:
        return dirty_paths, overflow, False
    need_readme = False
    for rec in records:
        if len(rec) <= 3:
            return dirty_paths, overflow, False
        # Only unstaged regular modifications (` M`) are eligible: reject staged divergence,
        # deletions (` D`), type changes (` T`), renames, or unmerged states.
        if rec[:3] != b" M ":
            return dirty_paths, overflow, False
        path = os.fsdecode(rec[3:])
        if generated_files.is_pure_generated_path(path):
            continue
        if path == "README.md":
            need_readme = True
            continue
        return dirty_paths, overflow, False
    if need_readme:
        rc, head_bytes, _err = _run(top, ("show", f"{head}:README.md"))
        if rc != 0:
            return dirty_paths, overflow, False
        top_fd = os.open(top, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            work_bytes = _read_regular_bytes(top_fd, b"README.md")
        finally:
            os.close(top_fd)
        if work_bytes is None or not generated_files.readme_only_regenerated_bytes(head_bytes, work_bytes):
            return dirty_paths, overflow, False
    return dirty_paths, overflow, True


def _stat_sig(top, rel: bytes):
    """Targeted non-following stat signature `(dev, ino, size, mtime_ns, mode)` for one path, or None."""
    try:
        st = os.lstat(os.path.join(os.fsencode(top), rel))
    except OSError:
        return None
    return (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_mode)


def launch(exclude="", meta_out=""):
    """(HEAD, index, digest) of one candidate, for a launch row: HEAD and the index are read before and after
    the digest, and a commit or an index change meanwhile refuses, so the three name one candidate. HEAD is
    "unknown" before the first commit. The index is named by a digest of every staged entry (`git ls-files -s`:
    mode, object id, stage and path), a read that takes no lock: `git write-tree` locks the index and writes
    tree objects, so two passes launched together refused each other, and a conflicted index has no tree
    while its stages still identify it."""
    top = _top()
    scope = _scope(top, exclude)

    def index():
        h = hashlib.sha256()
        rc, _out, err = _run(top, ("ls-files", "-s", "-z"), sink=h.update)
        if rc != 0:
            raise Refused(f"the index could not be read (git ls-files exited {rc}: "
                          f"{err.decode(errors='replace').strip()})")
        return "staged-" + h.hexdigest()
    before = index()
    readme_before = _stat_sig(top, b"README.md") if meta_out else None
    digest, head, _notes, status_read = _read(top, scope)
    meta = None
    if meta_out:
        dirty_paths, dirty_overflow, gen_only = _classify_dirty(top, status_read, head)
        # Targeted stability check without repeating the full candidate walk: _classify_dirty only
        # reads README.md beyond status_read, so verify README.md's stat signature matches before
        # _read and HEAD did not move.
        if gen_only:
            if "README.md" in dirty_paths and _stat_sig(top, b"README.md") != readme_before:
                raise Refused("README.md changed while generated-only dirt was classified; run again")
            if _head(top) != head:
                raise Refused("HEAD changed while generated-only dirt was classified; run again")
        meta = {
            "dirty_paths": dirty_paths,
            "dirty_overflow": dirty_overflow,
            "generated_only_dirty": gen_only,
        }
    if index() != before:
        raise Refused("the candidate changed while it was read (a commit, or a change to the index); run again")
    if meta_out and meta is not None:
        with open(meta_out, "w", encoding="utf-8") as mf:
            json.dump(meta, mf)
    return ("unknown" if head == EMPTY_TREE else head), before, digest


def prepare(base, head, exclude="", committed_only=False):
    """(digest, sorted covered paths, [(untracked path, note)]) from one status walk. The working tree's own
    changes are listed against `head` (the candidate); when that is HEAD and the status is clean there are
    none to list. With `committed_only=True` (used for historical reconciliation against an earlier commit),
    only paths changed in `base..head` are returned and untracked/current-tree edits are excluded from the
    covered path set."""
    top = _top()
    scope = _scope(top, exclude)
    digest, current, notes, status = _read(top, scope)
    if committed_only:
        found = {p for p in _git(top, "diff", "--name-only", "-z", "--no-renames", base, head, *scope).split(b"\0")
                 if p}
        return digest, sorted(found), []
    found = {rel for rel, _note in notes}
    found.update(p for p in _git(top, "diff", "--name-only", "-z", "--no-renames", base, head, *scope).split(b"\0")
                 if p)
    if head != current:
        found.update(p for p in _git(top, "diff", "--name-only", "-z", "--no-renames", head, *scope).split(b"\0")
                     if p)
    else:
        # Against HEAD, the status walk already names every tracked path that differs (a staged change the
        # working file undoes included, which only widens the lenses), so no second diff is taken.
        found.update(status[2])
    return digest, sorted(found), sorted(notes)


def commit_index(commit: str) -> str:
    """Compute the exact `staged-<sha256>` index identity that `launch()` produces for a clean index
    at `commit` (matching `lane_bus._clean_index_name`)."""
    top = _top()
    raw = _git(top, "ls-tree", "-r", "-z", "--full-tree", commit)
    entries = []
    for entry in raw.split(b"\0"):
        if entry:
            meta, path = entry.split(b"\t", 1)
            mode, _kind, obj = meta.split(b" ")
            entries.append((path, mode, obj))
    entries.sort(key=lambda e: e[0])
    h = hashlib.sha256()
    for path, mode, obj in entries:
        h.update(mode + b" " + obj + b" 0\t" + path + b"\0")
    return "staged-" + h.hexdigest()


def shown(path: bytes) -> str:
    """A path for a person to read: as it is when plain, JSON-quoted when it holds a byte a line would hide."""
    text = path.decode("utf-8", "surrogateescape")
    return text if text.isprintable() and text.strip() == text and '"' not in text else json.dumps(text)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("snapshot")
    s.add_argument("--exclude", default="")
    s = sub.add_parser("launch")
    s.add_argument("--exclude", default="")
    s.add_argument("--meta-out", default="")
    ci = sub.add_parser("commit-index")
    ci.add_argument("commit")
    p = sub.add_parser("prepare")
    p.add_argument("--base", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--exclude", default="")
    p.add_argument("--out", required=True)
    p.add_argument("--untracked-out", required=True)
    p.add_argument("--committed-only", action="store_true", default=False)
    args = parser.parse_args(argv)
    try:
        if args.cmd == "snapshot":
            print(snapshot(args.exclude))
            return 0
        if args.cmd == "launch":
            print(*launch(args.exclude, args.meta_out))
            return 0
        if args.cmd == "commit-index":
            print(commit_index(args.commit))
            return 0
        digest, covered, notes = prepare(
            args.base, args.head, args.exclude, committed_only=args.committed_only,
        )
        with open(args.out, "wb") as f:
            f.write(b"".join(c + b"\0" for c in covered))
        with open(args.untracked_out, "w", encoding="utf-8") as f:
            f.write("".join(shown(rel) + (f" ({note})" if note else "") + "\n" for rel, note in notes))
        print(digest)
        return 0
    except (Refused, OSError) as exc:
        print(f"review_candidate: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
