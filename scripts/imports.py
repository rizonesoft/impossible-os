#!/usr/bin/env python3
"""What Impossible OS imports from the repositories beside it (todo/imports.json).

    python3 scripts/imports.py --check    lint Check 42: judges the git index
    python3 scripts/imports.py --list     every source and where it is imported
    python3 scripts/imports.py --needs    what the programs beside this repository need and no section builds yet
    python3 scripts/imports.py --file-needs   write a section for each of them, and stage it
    python3 scripts/imports.py --pull <source> [--to <commit>]
                                          bring the copy to that commit (default: its main)
    python3 scripts/imports.py --propose <source> --title <text>
                                          send the staged change to its repository as a pull request

A source is a part or a program developed in its own repository (Impossible SDK,
Calculator and so on). One roadmap section imports it and carries the line
`**Import:** <source>`. A section that is built elsewhere keeps its address,
carries `**Moved:** <source>` and has a row in the ledger. The check refuses:

- one of the three without the others;
- a copy that is neither the pinned one nor the one that was proposed: its
  identity is git's tree id, which is the same in the repository it came from,
  so names, bytes, modes and links count. With IMPOSSIBLE_REPOS naming the
  folder of those repositories, the pinned commit is asked too;
- an import section marked done with nothing imported;
- a need without its section: what a program needs of this OS is a row under
  "needs" and the line `**Need:** <id>` in the section that builds it;
- an entry that ever left the ledger, in its committed history or now, without
  its own reason under "removed". A shallow clone is judged on what it has.

It cannot see work that is described as moved in prose and never declared: the
staged TODO checks guard the checklist items themselves. Decision:
todo/answers.md Q56 and Q57.
"""
import argparse
import contextlib
import fcntl
import hashlib
import json
import os
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import todo_fence

LEDGER = "todo/imports.json"
NEEDS = "todo/10-platform-services/TODO-13-program-needs.md"
PLAN = "todo/implementation-plan.md"
SIGN = "§"
MARK = re.compile(r"^\*\*(Import|Moved|Need):\*\*[ \t]*(.*?)[ \t]*$")  # any name: a wrong one has no row and is refused
ADDRESS = re.compile(r"^(todo/(\d\d)-[a-z0-9-]+/TODO-(\d\d)-[a-z0-9-]+\.md) " + SIGN + r"(\d{1,5})$")
HASH = re.compile(r"[0-9a-f]{40}")
SOURCE = {"repository": str, "from": list, "kind": str, "path": str, "section": str, "commit": (str, type(None)), "tree": (str, type(None)),
          "open": (dict, type(None))}
OPEN = {"tree": str, "proposal": str, "head": str}
FOLDER = re.compile(r"src(/[a-z0-9][a-z0-9-]*)+")
NAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9._-]*")
# Agent kits, lists and documents of a repository: never imported.
LEFT = {".agents", ".claude", ".codex", ".conclave", ".gitattributes", ".gitignore", ".github", "AGENTS.md", "CLAUDE.md", "CODEX.md", "GEMINI.md",
        "README.md", "docs", "helio.conf", "scripts", "todo"}
# What the functions of a DLL stand on, as the dependencies of a new section; a DLL that is not here waits for the tier alone.
UNDER = {"winmm.dll": f"`TODO-01` {SIGN}1, {SIGN}2", "ws2_32.dll": f"`07-networking/TODO-02` {SIGN}5, {SIGN}8", "user32.dll": f"`08-graphics-ui/TODO-14` {SIGN}5, {SIGN}6", "gdi32.dll": f"`08-graphics-ui/TODO-14` {SIGN}2, {SIGN}3",
         "dwmapi.dll": f"`08-graphics-ui/TODO-08` {SIGN}8", "kernel32.dll": f"`TODO-08` {SIGN}2, {SIGN}5, {SIGN}6", "shell32.dll": f"`TODO-08` {SIGN}12", "ntdll.dll": f"`TODO-08` {SIGN}4"}
REMOTE = "https://github.com/rizonesoft"
ROW = {"section": str, "source": str, "to": str}
GONE = {"name": str, "reason": str}
NEED = {"id": str, "source": str, "what": str, "section": str}
EMPTY = {"schema": 1, "sources": {}, "moved": [], "needs": [], "removed": []}


_DEADLINE = None


@contextlib.contextmanager
def with_deadline(deadline):
    """Bound every imports.git() call inside the block by monotonic deadline (seconds)."""
    global _DEADLINE
    prev = _DEADLINE
    _DEADLINE = deadline if prev is None else (min(prev, deadline) if deadline is not None else prev)
    try:
        yield
    finally:
        _DEADLINE = prev


@contextlib.contextmanager
def suspend_deadline():
    """Temporarily suspend any active execution deadline for bounded best-effort cleanup."""
    global _DEADLINE
    prev = _DEADLINE
    _DEADLINE = None
    try:
        yield
    finally:
        _DEADLINE = prev


def git(root, *arguments, check=True, **more):
    timeout = more.pop("timeout", 120)
    if _DEADLINE is not None:
        left = _DEADLINE - time.monotonic()
        if left <= 0:
            raise SystemExit("imports: execution deadline expired")
        timeout = min(timeout, left)
    return subprocess.run(["git", "-C", str(root), *arguments], capture_output=True, check=check, timeout=timeout, **more)


def typed(value, shape, where):
    if not isinstance(value, dict) or set(value) != set(shape):
        return [f"{where}: needs exactly {', '.join(sorted(shape))}"]
    return [f"{where}: {key} has the wrong type or is empty" for key, kind in shape.items()
            if not isinstance(value[key], kind) or (isinstance(value[key], str) and not value[key].strip())]


def load(data):
    """(ledger, faults): never a ledger with a fault in its shape."""
    try:
        ledger = json.loads(data)
    except (ValueError, UnicodeDecodeError, RecursionError) as error:
        return None, [f"{LEDGER}: not JSON ({error})"]
    if isinstance(ledger, dict):
        ledger.setdefault("needs", [])  # ledgers of before 2026-11-23 have none
    if not isinstance(ledger, dict) or set(ledger) != set(EMPTY) or ledger["schema"] != 1:
        return None, [f"{LEDGER}: needs schema 1, sources, moved, needs and removed"]
    if not isinstance(ledger["sources"], dict) or not all(isinstance(ledger[key], list) for key in ("moved", "needs", "removed")):
        return None, [f"{LEDGER}: sources is an object, moved, needs and removed are lists"]
    faults = []
    for name, source in ledger["sources"].items():
        if not re.fullmatch(r"[a-z0-9-]+", name):
            faults.append(f"source {name}: a name is small letters, digits and dashes")
        wrong = typed(source, SOURCE, f"source {name}")
        if not wrong:
            listed = source["from"]
            if not listed or not all(isinstance(n, str) and NAME.fullmatch(n) for n in listed) or len(set(listed)) != len(listed):
                wrong.append(f"source {name}: from lists files and folders at the top of its repository, each once")
            if not FOLDER.fullmatch(source["path"]):
                wrong.append(f"source {name}: {source['path']} is not a folder under src/")
            if not NAME.fullmatch(source["repository"]):
                wrong.append(f"source {name}: {source['repository']} is not a repository's name")
            if source["open"] is not None:
                shape = typed(source["open"], OPEN, f"source {name}: open")
                if not shape and not re.fullmatch(re.escape(f"{REMOTE}/{source['repository']}/pull/") + r"[1-9]\d*", source["open"]["proposal"]):
                    shape.append(f"source {name}: the proposal is not a pull request of {source['repository']}")
                wrong += shape
        faults += wrong
    for key, shape in (("moved", ROW), ("needs", NEED), ("removed", GONE)):
        for number, row in enumerate(ledger[key], 1):
            faults += typed(row, shape, f"{key} row {number}")
    return (None, faults) if faults else (ledger, [])


def entries(ledger):
    return {f"source {n}" for n in ledger["sources"]} | {f"moved {r['section']}" for r in ledger["moved"]} | {f"need {r['id']}" for r in ledger["needs"]}


def history(root):
    """Every ledger that was committed on this line of history, oldest first. A
    commit that deleted it had an empty one; one that cannot be read is None."""
    if git(root, "rev-parse", "--verify", "-q", "HEAD", check=False).returncode:
        return []
    commits = git(root, "log", "--first-parent", "--reverse", "--format=%H", "--", LEDGER).stdout.decode().split()
    ledgers = []
    for commit in commits:
        shown = git(root, "show", f"{commit}:{LEDGER}", check=False)
        ledgers.append(EMPTY if shown.returncode else load(shown.stdout)[0])
    return ledgers


def lost(past, now):
    """Faults for entries that left without a reason of their own."""
    faults, left, reasons, last = [], Counter(), Counter(), set()
    for ledger in [*[p for p in past if p is not None], now]:
        here = entries(ledger)
        left.update(last - here)
        last = here
        reasons |= Counter((r["name"], r["reason"]) for r in ledger["removed"])
    kept = Counter((r["name"], r["reason"]) for r in now["removed"])
    if reasons - kept:
        faults.append("a reason under removed is kept for good")
    given = Counter(r["name"] for r in now["removed"])
    for name, times in sorted(left.items()):
        if given[name] < times:
            faults.append(f"{name} left {LEDGER} {times} time(s) and has {given[name]} reason(s) under removed")
    return faults


def sections(text):
    """{number: {"Import": [names], "Moved": [names], "Need": [ids]}} as the roadmap's own parser sees the file."""
    found, current = {}, None
    for line in todo_fence.mask_text(text).split("\n"):
        heading = todo_fence.classify_heading(line)
        if heading.kind == "ok":
            current = found.setdefault(heading.n, {"Import": [], "Moved": [], "Need": []})
        elif todo_fence.is_h2(line):
            current = None
        elif current is not None and (mark := MARK.match(line)):
            current[mark[1]].append(mark[2])
    return found


def order(text):
    """{section number: what its row in the Implementation Order table depends on}."""
    start = text.find("## Implementation Order")
    table = re.search(r"(?:^\|.*\n)+", text[start:], re.M) if start >= 0 else None
    rows = [re.split(r"(?<!\\)\|", line)[1:-1] for line in (table[0].splitlines() if table else [])]
    head = [cell.strip() for cell in rows[0]] if rows else []
    end = next((k for k, name in enumerate(head) if name in ("Depends On", "Dep", "Dependency")), len(head))
    named = {int(m[1]): row for row in rows for cell in row[:end] if (m := re.match(rf"\s*{SIGN}(\d+)\b", cell))}
    named = named or {int(row[0]): row for row in rows if row and row[0].strip().isdigit()}
    return {number: row[end] if end < len(row) else "" for number, row in named.items()}


def copy_of(root, tree, path):
    """git's tree id for a folder, or None when it has no files."""
    asked = git(root, "rev-parse", "--verify", "-q", f"{tree}:{path}", check=False)
    return asked.stdout.decode().strip() if asked.returncode == 0 else None


def picked(root, commit, names, **more):
    """git's id for a tree of these entries of a commit's top, or None when one is not there."""
    listed = git(root, "ls-tree", "-z", "--full-tree", commit, check=False, **more)
    found = [line.split(b"\t", 1) for line in listed.stdout.split(b"\0") if line] if listed.returncode == 0 else []
    chosen = [(head.split(), name) for head, name in found if name.decode("utf-8", "replace") in names]
    if len(chosen) != len(names):
        return None
    chosen.sort(key=lambda entry: entry[1] + (b"/" if entry[0][1] == b"tree" else b""))  # git's own order
    body = b"".join(mode.lstrip(b"0") + b" " + name + b"\0" + bytes.fromhex(sha.decode()) for (mode, _, sha), name in chosen)
    return hashlib.sha1(b"tree %d\0" % len(body) + body).hexdigest()


def upstream(source):
    """The tree id the pinned commit has; None when nobody said where to ask."""
    folder = os.environ.get("IMPOSSIBLE_REPOS")
    if not folder:
        return None
    there = checkout(folder, source["repository"])
    if not there.is_dir():
        return "of a repository that is not there"
    def ask(what):
        asked = git(there, "rev-parse", "--verify", "-q", what, check=False, env=clean())
        return asked.stdout.decode().strip() if asked.returncode == 0 else "unknown"

    if ask(source["commit"] + "^{commit}") != source["commit"]:  # a tree or a tag has files too
        return "of something that is not a commit"
    return picked(there, source["commit"], source["from"], env=clean()) or "unknown"


def _common_git_dir(path):
    res = git(path, "rev-parse", "--path-format=absolute", "--git-common-dir", check=False, env=clean())
    return Path(res.stdout.decode().strip()).resolve() if res.returncode == 0 and res.stdout.strip() else None


def _origin_index(folder):
    """Map lowercased rizonesoft repo name -> list of matching sibling directories in folder (one scan)."""
    host, owner = REMOTE.split("://", 1)[1].split("/", 1)
    pat = re.compile(rf"(?:^|[@/]){re.escape(host)}[/:]{re.escape(owner)}/([^/]+?)(?:\.git)?/?$", re.IGNORECASE)
    index = {}
    folders = sorted(Path(folder).iterdir()) if Path(folder).is_dir() else []
    for there in folders:
        if not os.path.exists(there / ".git"):  # False, not an error, for a folder it may not read
            continue
        url = git(there, "remote", "get-url", "origin", check=False, env=clean()).stdout.decode().strip()
        match = pat.search(url)
        if match:
            index.setdefault(match[1].lower(), []).append(there)
    return index


def find_checkouts(folder, repository, *, allow_tempdir=True, strict=False, index=None):
    """Matching checkouts of that repository in folder.

    When strict is False, an exact-name folder wins immediately (preserving historical
    checkout() preference); otherwise exact-name and origin matches are grouped by Git
    common directory so linked worktrees collapse to their primary checkout while
    independent matching clones remain distinct."""
    named = Path(folder) / repository
    if not strict and named.is_dir():
        return [named]
    if not allow_tempdir and Path(folder).resolve() == Path(tempfile.gettempdir()).resolve():
        return [named] if (strict and named.is_dir() and os.path.exists(named / ".git")) else []
    if index is None:
        index = _origin_index(folder)
    found = list(index.get(repository.lower(), []))
    if strict and named.is_dir() and os.path.exists(named / ".git") and named not in found:
        found.insert(0, named)
    if len(found) <= 1:
        return found
    groups = {}
    for there in found:
        key = _common_git_dir(there) or there.resolve()
        groups.setdefault(key, []).append(there)
    resolved = []
    for members in groups.values():
        primary = [m for m in members if os.path.isdir(m / ".git")]
        if len(primary) == 1:
            resolved.append(primary[0])
        elif named in members:
            resolved.append(named)
        else:
            resolved.append(members[0])
    return resolved


def checkout(folder, repository, *, allow_tempdir=True, index=None):
    """The checkout of that repository in folder: the folder of its name, else the one folder whose origin is it.

    A checkout may be named apart from its repository (SDK holds rizonesoft/ImpossibleSDK). When none or
    several match, the folder of its name is returned, and it is not there."""
    found = find_checkouts(folder, repository, allow_tempdir=allow_tempdir, strict=False, index=index)
    return found[0] if len(found) == 1 else Path(folder) / repository


_PROPOSAL_JOURNAL_MAX_BYTES = 65_536


def _git_dirs(root):
    timeout = 5.0
    if _DEADLINE is not None:
        left = _DEADLINE - time.monotonic()
        if left <= 0:
            raise SystemExit("imports: execution deadline expired")
        timeout = min(timeout, left)
    else:
        lanes = _import_lanes()
        if lanes is not None and hasattr(lanes, "_git_dirs"):
            return lanes._git_dirs(Path(root))
    try:
        r = subprocess.run(["git", "-C", str(root), "rev-parse", "--git-dir", "--git-common-dir"],
                           capture_output=True, text=True, timeout=timeout)
    except (subprocess.TimeoutExpired, OSError):
        return None
    lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
    if r.returncode != 0 or len(lines) < 2:
        return None
    gd = Path(lines[0])
    cd = Path(lines[1])
    gd = gd.resolve() if gd.is_absolute() else (Path(root) / gd).resolve()
    cd = cd.resolve() if cd.is_absolute() else (Path(root) / cd).resolve()
    return (gd, cd)


def _worker_git_dir(root):
    dirs = _git_dirs(root)
    return dirs[0] if dirs is not None else None


def _import_lanes():
    scripts_dir = str(Path(__file__).resolve().parent)
    if scripts_dir not in sys.path:
        sys.path.insert(0, scripts_dir)
    try:
        import lanes
        return lanes
    except Exception:
        return None


def _worker_ledger_auth(root, *, git_dirs=None):
    """Return ('main', None), ('authorized', (lane, claim_id, base_sha)), or ('unauthorized', None)."""
    lanes = _import_lanes()
    dirs = git_dirs if git_dirs is not None else _git_dirs(root)
    if lanes is None:
        if dirs is None:
            resolved = Path(root).resolve()
            in_repo = bool(os.environ.get("GIT_DIR")) or (resolved / ".conclave" / "lanes.toml").exists() or any(
                (p / ".git").exists() for p in (resolved, *resolved.parents)
            )
            return ("unauthorized", None) if in_repo else ("main", None)
        gd, cd = dirs
        if gd != cd or cd.name != ".git" or Path(root).resolve() != cd.parent.resolve():
            return ("unauthorized", None)
        return ("main", None)
    return lanes.worker_protected_auth(Path(root), LEDGER, git_dirs=dirs)


def _worker_lane_authorized_for_ledger(root, *, git_dirs=None):
    """Return (lane_name, claim_id, base_sha) when ROOT is an authorized worker worktree; otherwise None."""
    state, info = _worker_ledger_auth(root, git_dirs=git_dirs)
    return info if state == "authorized" else None


def _worker_pending_ledger(root, staged_bytes, *, auth=None, gdir=None):
    """When ROOT is an authorized worker worktree with a pending protected-edit request for todo/imports.json
    scoped to the active claim and matching staged_bytes's SHA-256, return the requested ledger bytes so Check 42
    validates the combined candidate. Pass auth=False when main is already confirmed to skip redundant discovery."""
    if auth is False:
        return None
    if auth is None or gdir is None:
        dirs = _git_dirs(root)
        if auth is None:
            auth = _worker_lane_authorized_for_ledger(root, git_dirs=dirs)
        if gdir is None and dirs is not None:
            gdir = dirs[0]
    if not auth or gdir is None:
        return None
    _lane_name, claim_id, _base_sha = auth
    req_path = gdir / "protected-edits.json"
    lanes = _import_lanes()
    try:
        if lanes is not None:
            items = lanes.read_protected_edits(req_path)
        else:
            if req_path.is_symlink() or not req_path.is_file() or req_path.stat().st_size > 1024 * 1024:
                return None
            items = json.loads(req_path.read_text(encoding="utf-8"))
    except Exception:
        return None
    if not isinstance(items, list):
        return None
    staged_sha = hashlib.sha256(staged_bytes).hexdigest()
    for item in items:
        if (isinstance(item, dict) and item.get("path") == LEDGER
                and item.get("base_sha256") == staged_sha
                and (not claim_id or item.get("claim_id") in (None, "", claim_id))
                and isinstance(item.get("content"), str) and "\x00" not in item["content"]):
            return item["content"].encode("utf-8")
    return None


def _validate_protected_dest(path, *, gdir=None):
    """Ensure `path` and its parent directory are writable, do not alias internal locks, and hold valid JSON."""
    if path is None:
        return
    if gdir is not None:
        resolved_dest = path.resolve()
        derived_lock = path.with_name(f"{path.name}.lock").resolve()
        resolved_gdir = gdir.resolve()
        reserved_locks = {resolved_gdir / "imports-ledger.lock", resolved_gdir / "imports-needs.lock"}
        for candidate in (resolved_dest, derived_lock):
            if candidate in reserved_locks or (
                candidate.parent == resolved_gdir
                and candidate.name.startswith("imports-")
                and candidate.name.endswith(".lock")
            ):
                raise SystemExit(
                    f"imports: protected-edits destination {path} aliases internal lock {candidate}; refusing"
                )
    if path.exists():
        if path.is_symlink() or not path.is_file():
            raise SystemExit(f"imports: protected-edits destination {path} is not a regular file")
        lanes = _import_lanes()
        try:
            if lanes is not None:
                lanes.read_protected_edits(path)
            else:
                if path.stat().st_size > 1024 * 1024:
                    raise ValueError("exceeds 1 MiB limit")
                loaded = json.loads(path.read_text(encoding="utf-8"))
                if not isinstance(loaded, list) or not all(isinstance(e, dict) for e in loaded):
                    raise ValueError("not a JSON list of objects")
        except Exception as exc:
            raise SystemExit(f"imports: existing protected-edits file {path} is unreadable or malformed: {exc}") from None
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        fd, probe = tempfile.mkstemp(prefix=f".{path.name}.probe-", dir=path.parent)
        os.close(fd)
        Path(probe).unlink(missing_ok=True)
    except OSError as exc:
        raise SystemExit(f"imports: protected-edits destination {path} is not writable: {exc}") from None


def _write_protected_edit_file(path, entry, *, timeout_s=4.0):
    lanes = _import_lanes()
    if lanes is not None:
        return lanes.update_protected_edits(path, entry, timeout_s=timeout_s)
    if path.exists() and (path.is_symlink() or not path.is_file()):
        raise ValueError(f"protected-edits destination {path} is not a regular file")
    existing = []
    if path.exists():
        loaded = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(loaded, list) or not all(isinstance(e, dict) for e in loaded):
            raise ValueError(f"protected-edits file {path} is malformed; refusing to overwrite")
        existing = loaded
    previous = next((e for e in existing if e.get("path") == entry["path"]), None)
    kept = [e for e in existing if e.get("path") != entry["path"]]
    kept.append(entry)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(kept, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.replace(tmp, path)
    return previous


def _restore_protected_edit_file(path, path_key, written_entry, previous_entry, *, timeout_s=4.0):
    lanes = _import_lanes()
    if lanes is not None:
        lanes.restore_protected_edit(path, path_key, written_entry, previous_entry, timeout_s=timeout_s)
        return
    if not path.exists() or path.is_symlink() or not path.is_file():
        return
    existing = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(existing, list):
        return
    cur = next((e for e in existing if isinstance(e, dict) and e.get("path") == path_key), None)
    if cur != written_entry:
        return
    kept = [e for e in existing if not (isinstance(e, dict) and e.get("path") == path_key)]
    if previous_entry is not None:
        kept.append(previous_entry)
    if kept:
        tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
        tmp.write_text(json.dumps(kept, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        os.replace(tmp, path)
    else:
        path.unlink(missing_ok=True)


def check(root):
    docs, tree = todo_fence.staged_docs(root)  # everything below is read from this one tree
    past = history(root)
    staged = git(root, "show", f"{tree}:{LEDGER}", check=False)
    if staged.returncode:
        return [f"{LEDGER} is missing"] if past else []
    effective_ledger = _worker_pending_ledger(root, staged.stdout) or staged.stdout
    ledger, faults = load(effective_ledger)
    if faults:
        return faults
    faults += lost(past, ledger)

    parsed, marks = {}, {"Import": {}, "Moved": {}, "Need": {}}
    for path, text in docs.items():
        if not re.fullmatch(r"todo/\d\d-[^/]+/TODO-[^/]+\.md", path):
            continue
        parsed[path] = sections(text)
        for number, section in parsed[path].items():
            for kind, found in section.items():
                if found:
                    marks[kind][f"{path} {SIGN}{number}"] = found

    def exists(address):
        match = ADDRESS.match(address)
        return bool(match) and int(match[4]) in parsed.get(match[1], {})

    def done(address):
        match = ADDRESS.match(address)
        row = re.compile(rf"^\|[ \t]*\[x\][ \t]*\|[ \t]*`D{match[2]} T{match[3]} {SIGN}{match[4]}`[ \t]*\|", re.M)
        return bool(row.search(docs.get(PLAN, "")))

    for name, source in ledger["sources"].items():
        where, at, path = f"source {name}", source["section"], source["path"]
        if not exists(at):
            faults.append(f"{where}: {at} is not a roadmap section")
        elif marks["Import"].get(at) != [name]:
            faults.append(f"{where}: {at} does not carry the one line **Import:** {name}")
        elif source["commit"] is None and done(at):
            faults.append(f"{where}: {at} is done, and nothing was imported")
        copy = copy_of(root, tree, path)
        if source["commit"] is None:
            if copy or source["tree"] is not None:
                faults.append(f"{where}: {path} is not imported yet, but it has files or a tree id")
        elif not HASH.fullmatch(source["commit"]) or not HASH.fullmatch(source["tree"] or ""):
            faults.append(f"{where}: the commit and the tree are not full hashes")
        elif copy is None:
            faults.append(f"{where}: pinned at {source['commit'][:12]}, but {path} has no files")
        elif source["open"] is None and copy != source["tree"]:
            faults.append(f"{where}: {path} is not the pinned copy (its tree is {copy}): propose the change with --propose {name}")
        elif source["open"] is not None and copy != source["open"]["tree"]:
            faults.append(f"{where}: {path} is not the proposed copy (its tree is {copy}): propose it again with --propose {name}")
        elif source["open"] is not None and copy == source["tree"]:
            faults.append(f"{where}: {path} is the pinned copy, so nothing is open")
        elif (theirs := upstream(source)) not in (None, source["tree"]):
            faults.append(f"{where}: {source['repository']} at {source['commit'][:12]} has the tree {theirs}, and the ledger has {source['tree']}")
        if source["open"] is not None and source["commit"] is None:
            faults.append(f"{where}: a change is open and nothing was imported")
    for at, found in marks["Import"].items():
        for name in found:
            if ledger["sources"].get(name, {}).get("section") != at:
                faults.append(f"{at}: **Import:** {name} has no source with this section")

    rows = Counter(row["section"] for row in ledger["moved"])
    faults += [f"{at}: moved twice" for at, times in rows.items() if times > 1]
    for row in ledger["moved"]:
        at = row["section"]
        if row["source"] not in ledger["sources"]:
            faults.append(f"{at}: there is no source {row['source']}")
        if not exists(at):
            faults.append(f"{at}: a moved section keeps its address, and this one is gone")
        elif marks["Moved"].get(at) != [row["source"]]:
            faults.append(f"{at}: does not carry the one line **Moved:** {row['source']}")
        else:
            home = ledger["sources"].get(row["source"], {}).get("section", "")
            if done(at) and not done(home):
                faults.append(f"{at}: is done in the plan, and its import {home} is not")
            mine, theirs = ADDRESS.match(at), ADDRESS.match(home)
            if mine and theirs:
                # The way this roadmap names a section: in its own file, its own domain, or any.
                told, token = order(docs.get(mine[1], "")).get(int(mine[4]), ""), rf"{theirs[1].split('/')[1]}/TODO-{theirs[3]}\b|D{theirs[2]} T{theirs[3]}\b"
                if mine[2] == theirs[2]:
                    token += rf"|(?<![/\d])TODO-{theirs[3]}\b|(?<!D\d\d )\bT{theirs[3]}\b"
                tail = rf"[^A-Z]*?{SIGN}{theirs[4]}(?!\d)"
                if not re.search(rf"^[^A-Za-z]*?{SIGN}{theirs[4]}(?!\d)" if mine[1] == theirs[1] else rf"(?:{token}){tail}", told):
                    faults.append(f"{at}: does not depend on its import {home}")
    faults += [f"{at}: **Moved:** {found[0]} has no row in {LEDGER}" for at, found in marks["Moved"].items() if at not in rows]
    needs = {row["id"]: row for row in ledger["needs"]}
    if len(needs) != len(ledger["needs"]):
        faults.append("a need is there twice")
    for name, row in needs.items():
        if row["source"] not in ledger["sources"]:
            faults.append(f"need {name}: there is no source {row['source']}")
        if name not in marks["Need"].get(row["section"], []):
            faults.append(f"need {name}: {row['section']} does not carry the line **Need:** {name}")
    faults += [f"{at}: **Need:** {name} has no row in {LEDGER}" for at, found in marks["Need"].items() for name in found
               if needs.get(name, {}).get("section") != at]
    return faults


def functions_of(line):
    """(dll, function) pairs of a checklist item: `dll`: `f`, `g` or `f` of `dll`."""
    names = re.findall(r"`([^`]+)`", line)
    dlls = [n for n in names if n.lower().endswith(".dll")]
    return [(dlls[0].lower(), n) for n in names if n not in dlls] if len(dlls) == 1 else []


def unanswered(root, *, ref="", sdk_ref="HEAD", strict_sdk=False, sdk_only=False, sdk_dir=None):
    """[(source, id, what, [(dll, function)])] that the programs beside this repository declare, committed there, and no row answers yet."""
    prefix = f"{ref}:" if ref else ":"
    ledger, faults = load(git(root, "show", f"{prefix}{LEDGER}").stdout)  # what would be committed (or the named ref)
    if faults:
        raise SystemExit("\n".join(f"imports: {f}" for f in faults))
    explicit_repos = bool(os.environ.get("IMPOSSIBLE_REPOS"))
    beside = Path(os.environ.get("IMPOSSIBLE_REPOS") or Path(root).resolve().parent)  # the folder this checkout sits in
    known, missing = {row["id"] for row in ledger["needs"]}, []
    used_ids = set(known)
    sibling_index = None

    def get_index():
        nonlocal sibling_index
        if sibling_index is None:
            sibling_index = _origin_index(beside)
        return sibling_index

    if not sdk_only:
        for name, source in ledger["sources"].items():
            if source["kind"] != "app":
                continue
            named = Path(beside) / source["repository"]
            if named.is_dir():
                repo_dir = named
            elif not explicit_repos and beside.resolve() == Path(tempfile.gettempdir()).resolve():
                repo_dir = named
            else:
                repo_dir = checkout(beside, source["repository"], allow_tempdir=explicit_repos, index=get_index())
            shown = git(repo_dir, "show", "HEAD:app.json", check=False, env=clean())
            try:
                needs = json.loads(shown.stdout)["needs"] if shown.returncode == 0 else []
                for need in needs:
                    if not re.fullmatch(r"[a-z0-9-]+", need["id"]) or not re.fullmatch(r"[^\n|`]{4,120}", need["what"]):
                        raise ValueError(need)
                    if need["id"] not in known:
                        missing.append((name, need["id"], need["what"], []))
                        used_ids.add(need["id"])
            except (ValueError, KeyError, TypeError, RecursionError):
                raise SystemExit(f"imports: {name}: the needs in its app.json cannot be read") from None
    if sdk_dir is not None:
        resolved_sdk_dir = Path(sdk_dir)
    else:
        allow_scan = explicit_repos or beside.resolve() != Path(tempfile.gettempdir()).resolve()
        sdk_index = get_index() if (strict_sdk or (allow_scan and not (Path(beside) / "ImpossibleSDK").is_dir())) else {}
        sdk_matches = find_checkouts(beside, "ImpossibleSDK", allow_tempdir=explicit_repos, strict=strict_sdk, index=sdk_index)
        if strict_sdk:
            if not sdk_matches:
                raise SystemExit(f"imports: impossible-sdk: checkout not found in {beside}")
            if len(sdk_matches) > 1:
                names = ", ".join(m.name for m in sdk_matches)
                raise SystemExit(f"imports: impossible-sdk: ambiguous checkouts in {beside}: {names}")
        resolved_sdk_dir = sdk_matches[0] if len(sdk_matches) == 1 else Path(beside) / "ImpossibleSDK"
    tiers = git(resolved_sdk_dir, "show", f"{sdk_ref}:abi/tiers.json", check=False, env=clean())
    if tiers.returncode != 0:
        if strict_sdk:
            raise SystemExit(f"imports: impossible-sdk: {sdk_ref}:abi/tiers.json cannot be read in {resolved_sdk_dir}")
    else:
        try:
            raw_tiers = json.loads(tiers.stdout)
            if not isinstance(raw_tiers, dict) or not isinstance(raw_tiers.get("tiers"), list):
                raise TypeError("tiers")
            tier_rows = raw_tiers["tiers"]
            seen_tiers = set()
            for tier in tier_rows:
                if not isinstance(tier, dict):
                    raise TypeError("tier")
                tier_num = tier.get("tier")
                if isinstance(tier_num, bool) or not isinstance(tier_num, int) or tier_num < 0 or tier_num in seen_tiers:
                    raise TypeError("tier number")
                seen_tiers.add(tier_num)
                funcs = tier.get("functions")
                if not isinstance(funcs, dict):
                    raise TypeError("functions")
                for dll, names_list in funcs.items():
                    if not isinstance(dll, str) or not re.fullmatch(r"[A-Za-z0-9_.-]+\.dll", dll.strip(), re.IGNORECASE) or not isinstance(names_list, list):
                        raise TypeError("dll functions")
                    if not all(isinstance(fn, str) and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", fn.strip()) for fn in names_list):
                        raise TypeError("function name")
        except (ValueError, KeyError, TypeError, RecursionError):
            raise SystemExit("imports: impossible-sdk: abi/tiers.json cannot be read") from None
        def read_roadmap_items(doc_path):
            shown = git(root, "show", f"{prefix}{doc_path}", check=False)
            if shown.returncode != 0:
                raise SystemExit(f"imports: {doc_path} cannot be read from {ref or 'index'}")
            doc_items, current = {}, None
            for line in todo_fence.mask_text(shown.stdout.decode()).split("\n"):
                heading = todo_fence.classify_heading(line)
                current = heading.n if heading.kind == "ok" else None if todo_fence.is_h2(line) else current
                if line.startswith("- ["):
                    doc_items.setdefault(current, set()).update(functions_of(line))
            return doc_items

        items_by_file = {NEEDS: read_roadmap_items(NEEDS)}
        for tier in tier_rows:
            # A function is answered by its own tier's section or by one that was added for that tier,
            # whether in TODO-13 or in another owning roadmap file named in the ledger.
            own = []
            for row in ledger["needs"]:
                if not re.match(rf"impossible-sdk-tier-{tier['tier']}(-|$)", row["id"]):
                    continue
                match = ADDRESS.match(row["section"])
                if not match:
                    continue
                doc_path, sec_num = match[1], int(match[4])
                if doc_path not in items_by_file:
                    items_by_file[doc_path] = read_roadmap_items(doc_path)
                own.append((doc_path, sec_num))
            answered = set().union(*(items_by_file[doc_path].get(sec_num, set()) for doc_path, sec_num in own))
            normalized = {}
            for dll, found in tier["functions"].items():
                dll_key = dll.strip().lower()
                normalized.setdefault(dll_key, set()).update(fn.strip() for fn in found)
            new = [(dll, f) for dll, found in sorted(normalized.items()) for f in sorted(found) if (dll, f) not in answered]
            if new:
                first = re.sub(r"[^a-z0-9]", "", new[0][1].lower()) or "fn"
                base_id = f"impossible-sdk-tier-{tier['tier']}-{first}"
                need_id = base_id
                if need_id in used_ids:
                    dll_slug = re.sub(r"[^a-z0-9]", "", new[0][0].removesuffix(".dll")) or "dll"
                    need_id = f"{base_id}-{dll_slug}"
                    suffix = 2
                    while need_id in used_ids:
                        need_id = f"{base_id}-{dll_slug}-{suffix}"
                        suffix += 1
                used_ids.add(need_id)
                missing.append(("impossible-sdk", need_id, f"{len(new)} more Windows function(s) of tier {tier['tier']}", new))
    return missing


def wanted(root, *, ref="", sdk_ref="HEAD", strict_sdk=False, sdk_only=False, sdk_dir=None):
    return [f"{source} needs {what}" + (": " + ", ".join(f for _, f in new) if new else f" ({name})")
            for source, name, what, new in unanswered(root, ref=ref, sdk_ref=sdk_ref, strict_sdk=strict_sdk, sdk_only=sdk_only, sdk_dir=sdk_dir)]


def ahead(plan, number, home):
    """The plan with the row of one section of NEEDS put before another's, where it is after it."""
    lines, (domain, file) = plan.split("\n"), re.search(r"/?(\d\d)-[^/]+/TODO-(\d\d)", NEEDS).groups()
    if isinstance(home, tuple):
        home_domain, home_file, home_num = home
    else:
        home_domain, home_file, home_num = domain, file, home
    at_new = next((k for k, line in enumerate(lines) if re.match(rf"\|[^|]*\| *`D{domain} T{file} {SIGN}{number}` *\|", line)), None)
    at_home = next((k for k, line in enumerate(lines) if re.match(rf"\|[^|]*\| *`D{home_domain} T{home_file} {SIGN}{home_num}` *\|", line)), None)
    if at_new is not None and at_home is not None and at_new > at_home:
        lines.insert(at_home, lines.pop(at_new))
    return "\n".join(lines)


def _load_todo_graph_build():
    graph_dir = str(Path(__file__).resolve().parent / "todo-graph")
    if graph_dir not in sys.path:
        sys.path.insert(0, graph_dir)
    import build as todo_graph_build
    return todo_graph_build


def _add_io_dependency(text, section_num, dep_ref, *, append):
    """Add dep_ref to the dependency cell of section_num using the repository's todo-graph parser."""
    tg = _load_todo_graph_build()
    raw_lines = text.splitlines(keepends=True)
    plain_lines = [line.rstrip("\r\n") for line in raw_lines]
    entries = tg.extract_implementation_order(text, include_source=True)
    matches = [e for e in entries if e.get("n") == section_num and e.get("line") is not None]
    if len(matches) != 1:
        raise SystemExit(f"imports: expected exactly 1 Implementation Order row for {SIGN}{section_num}, found {len(matches)}")
    row_i = matches[0]["line"]
    # Locate the header row of the table containing row_i using the same column priority as todo-graph/build.py.
    table_top = row_i
    while table_top > 0 and plain_lines[table_top - 1].lstrip().startswith("|"):
        table_top -= 1
    headers = [c.strip().lower() for c in plain_lines[table_top].strip().strip("|").split("|")]
    dep_col = None
    for idx, k in enumerate(headers):
        if any(key == k or key in k for key in tg.IO_HEADER_KEYS_DELIVERABLE):
            continue
        if any(key == k for key in tg.IO_HEADER_KEYS_SECTION):
            continue
        if any(key == k or key in k for key in tg.IO_HEADER_KEYS_DEPS):
            dep_col = idx
            break
    if dep_col is None:
        raise SystemExit(f"imports: unrecognized Implementation Order columns for {SIGN}{section_num}: {headers}")
    ending = "\r\n" if raw_lines[row_i].endswith("\r\n") else ("\n" if raw_lines[row_i].endswith("\n") else "")
    raw_cells = raw_lines[row_i].rstrip("\r\n").split("|")
    if len(raw_cells) <= 2 + dep_col:
        raise SystemExit(f"imports: Implementation Order row for {SIGN}{section_num} is missing its dependency cell")
    old_dep = raw_cells[1 + dep_col].strip()
    if append:
        new_dep = dep_ref if (not old_dep or old_dep in ("--", "\u2014")) else f"{old_dep}, {dep_ref}"
    else:
        new_dep = f"{dep_ref}, {old_dep}"
    raw_cells[1 + dep_col] = f" {new_dep} "
    raw_lines[row_i] = "|".join(raw_cells) + ending
    return "".join(raw_lines)


def _acquire_flock(fd, timeout_s=30.0):
    lanes = _import_lanes()
    if lanes is not None and hasattr(lanes, "acquire_flock"):
        lanes.acquire_flock(fd, timeout_s=timeout_s)
        return
    deadline = time.monotonic() + max(0.0, float(timeout_s))
    while True:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return
        except BlockingIOError:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"timed out after {timeout_s:.1f}s waiting for file lock")
            time.sleep(0.01)


@contextlib.contextmanager
def _named_tx_lock(root, filename, *, gdir=None, timeout_s=30.0):
    gdir_lock = gdir if gdir is not None else _worker_git_dir(root)
    if gdir_lock is None:
        yield
        return
    lock_path = gdir_lock / filename
    lock_fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        _acquire_flock(lock_fd, timeout_s=timeout_s)
        yield
    finally:
        with contextlib.suppress(OSError):
            fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)


@contextlib.contextmanager
def _ledger_tx_lock(root, *, gdir=None, timeout_s=15.0, hold_deadline_s=10.0):
    """Short atomic lock for ledger read-modify-write commits (never held across remote network/graph ops)."""
    with _named_tx_lock(root, "imports-ledger.lock", gdir=gdir, timeout_s=timeout_s):
        if hold_deadline_s is None:
            yield
        else:
            with with_deadline(time.monotonic() + hold_deadline_s):
                yield


@contextlib.contextmanager
def _source_tx_lock(root, name, *, gdir=None, timeout_s=600.0):
    """Per-source lock serializing remote operations and proposal identity for one source without blocking other sources."""
    safe = re.sub(r"[^A-Za-z0-9._-]", "_", str(name))
    with _named_tx_lock(root, f"imports-source-{safe}.lock", gdir=gdir, timeout_s=timeout_s):
        yield


def _read_pending_proposal_raw(pending_prop_path):
    """Read a pending proposal journal with O_NOFOLLOW|O_NONBLOCK, regular-file check, and bounded byte cap."""
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    try:
        fd = os.open(str(pending_prop_path), flags)
    except OSError as exc:
        raise SystemExit(
            f"imports: pending proposal journal {pending_prop_path} is not a readable regular file ({exc}); "
            "inspect or remove it"
        ) from None
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise SystemExit(
                f"imports: pending proposal journal {pending_prop_path} is not a regular file; inspect or remove it"
            )
        if st.st_size > _PROPOSAL_JOURNAL_MAX_BYTES:
            raise SystemExit(
                f"imports: pending proposal journal {pending_prop_path} exceeds {_PROPOSAL_JOURNAL_MAX_BYTES} byte limit; "
                "inspect or remove it"
            )
        with os.fdopen(fd, "rb") as fh:
            fd = -1
            raw = fh.read(_PROPOSAL_JOURNAL_MAX_BYTES + 1)
    finally:
        if fd >= 0:
            os.close(fd)
    if len(raw) > _PROPOSAL_JOURNAL_MAX_BYTES:
        raise SystemExit(
            f"imports: pending proposal journal {pending_prop_path} exceeds {_PROPOSAL_JOURNAL_MAX_BYTES} byte limit; "
            "inspect or remove it"
        )
    try:
        return json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SystemExit(
            f"imports: pending proposal journal {pending_prop_path} is unreadable or malformed ({exc}); "
            "inspect or remove it before retrying"
        ) from None


def _assert_file_needs_allowed(root):
    """Verify ROOT is positively authorized for --file-needs (main or a non-worker detached checkout) and return gdir.
    Fails closed on configured worker checkouts, failed Git discovery, or unreadable/malformed lane maps."""
    dirs = _git_dirs(root)
    if dirs is None:
        raise SystemExit("imports: --file-needs refused: cannot resolve git directory")
    gd, common = dirs
    if common.name != ".git":
        raise SystemExit("imports: --file-needs refused: unexpected git common directory")
    primary = common.parent
    resolved_root = Path(root).resolve()
    if gd == common and resolved_root == primary.resolve():
        return gd
    # Linked worktree: inspect authoritative tracked git metadata via a verified ls-tree on primary HEAD.
    # Any Git error fails closed so an unresolved primary HEAD never authorizes a linked worker checkout.
    map_path = primary / ".conclave" / "lanes.toml"
    ls_primary = git(primary, "ls-tree", "-z", "--name-only", "HEAD", "--", ".conclave/lanes.toml", "scripts/lanes.py", check=False)
    ls_self = git(root, "ls-tree", "-z", "--name-only", "HEAD", "--", ".conclave/lanes.toml", "scripts/lanes.py", check=False)
    if ls_primary.returncode != 0 or ls_self.returncode != 0:
        raise SystemExit("imports: --file-needs refused: cannot inspect HEAD tree for worker map")
    tracked_lane_managed = bool(ls_primary.stdout.strip() or ls_self.stdout.strip())
    lane_managed = tracked_lane_managed or map_path.exists() or map_path.is_symlink() or (primary / "scripts" / "lanes.py").exists()
    if not lane_managed:
        return gd
    lanes_mod = _import_lanes()
    if lanes_mod is None or not map_path.is_file() or map_path.is_symlink():
        raise SystemExit("imports: --file-needs refused: cannot verify worker map for linked worktree")
    try:
        lane_map = lanes_mod.parse_map(map_path.read_text(encoding="utf-8"))
    except Exception as exc:
        raise SystemExit(f"imports: --file-needs refused: cannot parse lane map ({exc})") from None
    gd_link = gd / "gitdir"
    if not gd_link.is_file() or gd_link.is_symlink():
        raise SystemExit("imports: --file-needs refused: cannot resolve linked worktree root")
    raw = gd_link.read_text(encoding="utf-8").strip()
    if not raw:
        raise SystemExit("imports: --file-needs refused: empty linked worktree gitdir")
    wt_root = Path(raw).resolve().parent
    for name, cfg in (lane_map.get("lanes") or {}).items():
        if name == lanes_mod.MAIN:
            continue
        wt = cfg.get("worktree")
        if wt and (primary / wt).resolve() == wt_root:
            raise SystemExit(f"imports: --file-needs is main-only and refused in worker checkout ({name})")
    return gd


def file_needs(root, *, sdk_ref="HEAD", strict_sdk=False, sdk_only=False, sdk_dir=None):
    """One section in NEEDS for each, with its row there, in the ledger and in the plan; staged."""
    gdir = _assert_file_needs_allowed(root)
    # Fast pre-check outside lock; if anything is unanswered, recompute under _ledger_tx_lock against live state.
    if not unanswered(root, sdk_ref=sdk_ref, strict_sdk=strict_sdk, sdk_only=sdk_only, sdk_dir=sdk_dir):
        return
    with _ledger_tx_lock(root, gdir=gdir, hold_deadline_s=None):
        found = unanswered(root, sdk_ref=sdk_ref, strict_sdk=strict_sdk, sdk_only=sdk_only, sdk_dir=sdk_dir)
        if not found:
            return
        _file_needs_locked(root, found)


def _file_needs_locked(root, found):
    path = root / NEEDS
    if git(root, "diff", "--name-only", "--", "todo").stdout or git(root, "ls-files", "-o", "--exclude-standard", "--", "todo").stdout:
        raise SystemExit("imports: todo has changes that are not staged, and the plan is made from all of it")
    text = path.read_text(encoding="utf-8")
    ledger = load(git(root, "show", f":{LEDGER}").stdout)[0]
    existing_ids = {n["id"] for n in ledger["needs"]}
    found = [item for item in found if item[1] not in existing_ids]
    if not found:
        return
    before = []
    extra_texts = {}
    needs_rel = re.sub(r"^todo/([^/]+/TODO-\d\d).*$", r"\1", NEEDS)
    for source, name, what, new in found:
        number = max(sections(text)) + 1
        tier = re.match(r"impossible-sdk-tier-(\d+)-", name)
        home_match = next((ADDRESS.match(n["section"]) for n in ledger["needs"] if tier and n["id"] == f"impossible-sdk-tier-{tier[1]}"), None)
        home_file = home_match[1] if home_match else None
        home_num = int(home_match[4]) if home_match else None
        own = [f"{SIGN}1"] if not (home_file == NEEDS and home_num == 1) else []
        stands = ", ".join(dict.fromkeys([*own, *(UNDER[dll] for dll, _ in new if dll in UNDER)])) or "--"
        if home_match:  # the tier is not complete without it
            before.append((number, (home_match[2], home_match[3], home_num)))
            if home_file == NEEDS:
                text = _add_io_dependency(text, home_num, f"{SIGN}{number}", append=False)
            else:
                owner_path = root / home_file
                if not owner_path.is_file():
                    raise SystemExit(f"imports: relocated tier owner file missing: {home_file}")
                owner_text = extra_texts.get(home_file)
                if owner_text is None:
                    owner_text = owner_path.read_text(encoding="utf-8")
                dep_ref = f"`{needs_rel}` {SIGN}{number}"
                extra_texts[home_file] = _add_io_dependency(owner_text, home_num, dep_ref, append=True)
        items = ["- [ ] Name what it stands on (a driver, a protocol, an engine, a file system) and the section that builds that; add it to this row's dependencies, and file a section where there is none"]
        items += [f"- [ ] `{f}` of `{dll}` acts as on Windows, whichever section builds it" for dll, f in new] or [f"- [ ] {what[0].upper()}{what[1:]}, as {source} declares it"]
        table = list(re.finditer(r"^\|[^\n]*\n", text[text.index("## Implementation Order"):], re.M))
        rows = text.index("## Implementation Order") + next(m.end() for k, m in enumerate(table) if k + 1 == len(table) or table[k + 1].start() != m.end())
        row = f"| 💎 | {number} | {SIGN}{number} {what[0].upper()}{what[1:]} | {stands} | [ ] |\n"
        body = "\n".join([f"## {number}. {what[0].upper()}{what[1:]}", "", "> **Spawned-by:** root", "", "**Design:** n/a -- declared by a program; the session that builds it names its design", "",
                          f"**Need:** {name}", "", *items, f"- [ ] Show it on this OS and on Windows with {source}'s own test, and compare", f'- [ ] Commit: `"needs: {name}"`', ""])
        text = text[:rows] + row + text[rows:]
        end = text.index("\n---\n", text.index(f"## {number - 1}. "))
        text = text[:end].rstrip("\n") + "\n\n" + body + text[end:]
        ledger["needs"].append({"id": name, "source": source, "what": what, "section": f"{NEEDS} {SIGN}{number}"})
        print(f"{NEEDS} {SIGN}{number}: {what}")
    if found:
        path.write_text(text, encoding="utf-8")
        for extra_file, extra_text in extra_texts.items():
            (root / extra_file).write_text(extra_text, encoding="utf-8")
        (root / LEDGER).write_bytes(written(ledger))
        touched = [NEEDS, *sorted(extra_texts), LEDGER, *([PLAN] if (root / PLAN).is_file() else [])]
        try:
            if (root / "scripts/todo-plan.py").is_file():
                sync = ["python3", "scripts/todo-plan.py", "--sync"]
                subprocess.run(["python3", "scripts/format-md-tables.py", NEEDS, *sorted(extra_texts)], cwd=root, check=True, stdout=subprocess.DEVNULL, timeout=60)
                subprocess.run(["bash", "scripts/todo-graph/build-and-validate.sh"], cwd=root, check=True, stdout=subprocess.DEVNULL, timeout=600)
                subprocess.run(sync, cwd=root, capture_output=True, timeout=600)  # places the new rows, last in their phase
                for number, home in before:
                    (root / PLAN).write_text(ahead((root / PLAN).read_text(encoding="utf-8"), number, home), encoding="utf-8")
                subprocess.run(sync, cwd=root, check=True, stdout=subprocess.DEVNULL, timeout=600)
        except BaseException:  # nothing is half filed: the files are as they were staged
            git(root, "checkout-index", "-f", "--", *touched)
            raise
        git(root, "add", "--", *touched)


def clean():
    """A hook's git variables name this repository and not another one."""
    return {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}


def outside(*command, data=None, **more):
    """A command about another repository; its text answer."""
    done = subprocess.run([str(c) for c in command], input=data, capture_output=True, timeout=600, env={**clean(), **more.pop("env", {})}, **more)
    if done.returncode:
        raise SystemExit(f"imports: {command[0]} {command[1]}: {(done.stderr or done.stdout).decode(errors='replace').strip()}")
    return done.stdout.decode().strip()


def _remote_url(source):
    return f"{os.environ.get('IMPOSSIBLE_REMOTE', REMOTE)}/{source['repository']}.git"


def cloned(source, folder):
    there = Path(folder, source["repository"])
    outside("git", "clone", "-q", _remote_url(source), there)
    return there


def files(root, tree, names, **more):
    """[(mode, blob, path)] of these entries of a tree: git's own objects, so no attribute or filter can change or leave out one."""
    listed = git(root, "ls-tree", "-r", "-z", "--full-tree", tree, **more).stdout.split(b"\0")
    found = [(head.split()[0].decode(), head.split()[2].decode(), path) for head, path in (line.split(b"\t", 1) for line in listed if line)]
    if any(mode == "160000" for mode, _, _ in found):
        raise SystemExit("imports: a submodule cannot be imported")
    return [entry for entry in found if entry[2].split(b"/")[0].decode("utf-8", "replace") in names]


def holds(proposal, head):
    """(the pull request, whether it is this repository's own and holds that commit)."""
    seen = json.loads(outside("gh", "pr", "view", proposal, "--json", "state,mergeCommit,isCrossRepository,commits"))
    return seen, not seen["isCrossRepository"] and any(c["oid"] == head for c in seen["commits"])


def staged(root, name, *, auth=None, gdir=None, return_staged_bytes=False):
    """(ledger, source, tree id of the staged copy); what is not staged would be lost or left out."""
    shown = git(root, "show", f":{LEDGER}", check=False)
    staged_bytes = shown.stdout if shown.returncode == 0 else b""
    effective = (_worker_pending_ledger(root, staged_bytes, auth=auth, gdir=gdir) or staged_bytes) if shown.returncode == 0 else b""
    ledger, faults = load(effective) if shown.returncode == 0 else (None, [f"{LEDGER} is not there"])
    if faults or name not in ledger["sources"]:
        raise SystemExit("\n".join(f"imports: {f}" for f in faults or [f"there is no source {name}"]))
    source = ledger["sources"][name]
    for path in (source["path"], LEDGER):
        # A lower-case letter or S: git was told not to look at the file, so it cannot say that nothing changed.
        unseen = any(line[:1] == b"S" or line[:1].islower() for line in git(root, "ls-files", "-v", "-z", "--", path).stdout.split(b"\0"))
        if unseen or git(root, "diff", "--name-only", "--", path).stdout or git(root, "ls-files", "-o", "--", path).stdout:
            raise SystemExit(f"imports: {path} has changes that are not staged")
    copy = copy_of(root, git(root, "write-tree").stdout.decode().strip(), source["path"])
    if return_staged_bytes:
        return ledger, source, copy, staged_bytes
    return ledger, source, copy


def written(ledger):
    return (json.dumps(ledger, indent=2, ensure_ascii=False) + "\n").encode()


def blob(root, content):
    return git(root, "hash-object", "-w", "--stdin", input=content).stdout.decode().strip()


def index(root, lines):
    git(root, "update-index", "-z", "--index-info", input=b"\0".join(lines) + b"\0")  # one step: all of it or none


def keep(root, ledger, lines=()):
    """The ledger, and what belongs to it, in the index in one step; then the file."""
    index(root, [*lines, f"100644 {blob(root, written(ledger))}\t{LEDGER}".encode()])
    (root / LEDGER).write_bytes(written(ledger))


def pull(root, name, to, *, protected_out=None):
    dirs = _git_dirs(root)
    gdir = dirs[0] if dirs is not None else None
    auth_state, auth = _worker_ledger_auth(root, git_dirs=dirs)
    if auth_state == "unauthorized":
        raise SystemExit(f"imports: worker checkout lacks an active claim authorizing {LEDGER}; refusing direct write")
    if protected_out is not None and auth_state != "authorized":
        raise SystemExit("imports: --protected-out is only allowed in an authorized worker checkout (not on main)")
    worker_mode = auth_state == "authorized"
    with _source_tx_lock(root, name, gdir=gdir):
        return _pull_locked(root, name, to, protected_out=protected_out, worker_mode=worker_mode, auth=auth, gdir=gdir)


def _pull_locked(root, name, to, *, protected_out=None, worker_mode=False, auth=None, gdir=None):
    snap_auth = auth if worker_mode else False
    with _ledger_tx_lock(root, gdir=gdir):
        ledger, source, copy, staged_ledger_bytes = staged(root, name, auth=snap_auth, gdir=gdir, return_staged_bytes=True)
    known = source["open"]["tree"] if source["open"] else source["tree"]
    if copy != known:
        raise SystemExit(f"imports: {source['path']} has a change that was not proposed")
    snap_source = json.loads(json.dumps(source))
    auto_req_path = (gdir / "protected-edits.json") if (worker_mode and gdir is not None) else None
    out_req_path = Path(protected_out) if protected_out is not None else None
    # Validate destinations (including lock-alias checks) BEFORE any filesystem or git mutation.
    if worker_mode:
        _validate_protected_dest(auto_req_path, gdir=gdir)
        _validate_protected_dest(out_req_path, gdir=gdir)
    with tempfile.TemporaryDirectory() as folder:
        there = cloned(source, folder)
        commit = outside("git", "-C", there, "rev-parse", "--verify", (to or "origin/main") + "^{commit}")
        outside("git", "-C", there, "merge-base", "--is-ancestor", commit, "origin/main")
        if source["open"]:
            proposal = source["open"]["proposal"]
            state, ours = holds(proposal, source["open"]["head"])
            if not ours:
                raise SystemExit(f"imports: {proposal} does not hold this change")
            if state["state"] != "MERGED":
                raise SystemExit(f"imports: {proposal} is {state['state'].lower()}, and pulling now would drop its change")
            outside("git", "-C", there, "merge-base", "--is-ancestor", state["mergeCommit"]["oid"], commit)
        tree = picked(there, commit, source["from"], env=clean())
        if tree is None:
            raise SystemExit(f"imports: {source['repository']} at {commit[:12]} does not have all of {', '.join(source['from'])}")
        top = set(git(there, "ls-tree", "--name-only", commit, env=clean()).stdout.decode().split("\n")) - {""}
        if (extra := top - set(source["from"]) - LEFT):
            raise SystemExit(f"imports: {', '.join(sorted(extra))} is new in {source['repository']}: list it under from")
        arriving = files(there, commit, source["from"], env=clean())
        fresh = Path(tempfile.mkdtemp(dir=(root / "todo"), prefix=".import-"))  # beside the copy, so that it can be renamed
        restore_failed = False
        try:
            for mode, sha, path in arriving:
                content = git(there, "cat-file", "blob", sha, env=clean()).stdout
                if blob(root, content) != sha:
                    raise SystemExit("imports: the two repositories name their files differently")
                target = fresh / "copy" / os.fsdecode(path)
                target.parent.mkdir(parents=True, exist_ok=True)
                if mode == "120000":
                    target.symlink_to(os.fsdecode(content))
                else:
                    target.write_bytes(content)  # as it is there: no filter of this repository
                    target.chmod(0o755 if mode == "100755" else 0o644)
            with _ledger_tx_lock(root, gdir=gdir):
                latest_ledger, latest_source, latest_copy, latest_staged_bytes = staged(
                    root, name, auth=snap_auth, gdir=gdir, return_staged_bytes=True
                )
                if latest_source != snap_source or latest_copy != copy:
                    raise SystemExit(f"imports: {name} changed concurrently during pull; retry")
                saved_ledger_file = (root / LEDGER).read_bytes() if (not worker_mode and (root / LEDGER).is_file()) else None
                prefix = os.fsencode(latest_source["path"]) + b"/"
                orig_ls = [p for p in git(root, "ls-files", "-s", "-z", "--", latest_source["path"], LEDGER).stdout.split(b"\0") if p]
                leaving = [p for p in git(root, "ls-files", "-z", "--", latest_source["path"]).stdout.split(b"\0") if p]
                lines = [b"0 " + b"0" * 40 + b"\t" + p for p in leaving]
                lines += [f"{mode} {sha}\t".encode() + prefix + path for mode, sha, path in arriving]
                rollback_lines = [b"0 " + b"0" * 40 + b"\t" + prefix + path for _m, _s, path in arriving]
                for raw_entry in orig_ls:
                    meta, _, pbytes = raw_entry.partition(b"\t")
                    parts = meta.split()
                    if len(parts) >= 2 and pbytes:
                        rollback_lines.append(parts[0] + b" " + parts[1] + b"\t" + pbytes)
                latest_source.update(commit=commit, tree=tree, open=None)
                target = root / latest_source["path"]
                target.parent.mkdir(parents=True, exist_ok=True)
                moved_old = False
                installed_new = False
                index_updated = False
                wrote_auto = False
                wrote_out = False
                prev_auto = None
                prev_out = None
                written_entry = None
                try:
                    if target.exists():
                        target.rename(fresh / "before")
                        moved_old = True
                    (fresh / "copy").rename(target)
                    installed_new = True
                    if worker_mode:
                        entry = {
                            "path": LEDGER,
                            "base_sha256": hashlib.sha256(latest_staged_bytes).hexdigest(),
                            "content": written(latest_ledger).decode("utf-8"),
                        }
                        if auth:
                            entry["claim_id"] = auth[1]
                            entry["base_sha"] = auth[2]
                        written_entry = entry
                        req_deadline = time.monotonic() + 4.0
                        if auto_req_path is not None:
                            prev_auto = _write_protected_edit_file(
                                auto_req_path, entry, timeout_s=max(0.1, req_deadline - time.monotonic())
                            )
                            wrote_auto = True
                        if out_req_path is not None:
                            prev_out = _write_protected_edit_file(
                                out_req_path, entry, timeout_s=max(0.1, req_deadline - time.monotonic())
                            )
                            wrote_out = True
                        index(root, lines)
                        index_updated = True
                    else:
                        ledger_bytes = written(latest_ledger)
                        index(root, [*lines, f"100644 {blob(root, ledger_bytes)}\t{LEDGER}".encode()])
                        index_updated = True
                        (root / LEDGER).write_bytes(ledger_bytes)
                except BaseException:  # restore working files, index entries, and ONLY this ledger entry under lock
                    if index_updated and rollback_lines:
                        with contextlib.suppress(Exception), suspend_deadline(), with_deadline(time.monotonic() + 5.0):
                            index(root, rollback_lines)
                    if not worker_mode and saved_ledger_file is not None:
                        with contextlib.suppress(Exception):
                            (root / LEDGER).write_bytes(saved_ledger_file)
                    if wrote_auto and auto_req_path is not None and written_entry is not None:
                        with contextlib.suppress(Exception):
                            _restore_protected_edit_file(auto_req_path, LEDGER, written_entry, prev_auto, timeout_s=1.0)
                    if wrote_out and out_req_path is not None and written_entry is not None:
                        with contextlib.suppress(Exception):
                            _restore_protected_edit_file(out_req_path, LEDGER, written_entry, prev_out, timeout_s=1.0)
                    try:
                        if installed_new and target.exists():
                            target.rename(fresh / "copy")
                        if moved_old and (fresh / "before").exists():
                            (fresh / "before").rename(target)
                    except BaseException:
                        restore_failed = True
                    raise
        finally:
            if not restore_failed:
                shutil.rmtree(fresh)
    if worker_mode:
        print(f"{name}: {source['repository']} at {commit[:12]}, staged (protected ledger edit written to request)")
    else:
        print(f"{name}: {source['repository']} at {commit[:12]}, staged")


def propose(root, name, title, *, protected_out=None):
    dirs = _git_dirs(root)
    gdir = dirs[0] if dirs is not None else None
    auth_state, auth = _worker_ledger_auth(root, git_dirs=dirs)
    if auth_state == "unauthorized":
        raise SystemExit(f"imports: worker checkout lacks an active claim authorizing {LEDGER}; refusing direct write")
    if protected_out is not None and auth_state != "authorized":
        raise SystemExit("imports: --protected-out is only allowed in an authorized worker checkout (not on main)")
    worker_mode = auth_state == "authorized"
    with _source_tx_lock(root, name, gdir=gdir):
        return _propose_locked(root, name, title, protected_out=protected_out, worker_mode=worker_mode, auth=auth, gdir=gdir)


def _propose_locked(root, name, title, *, protected_out=None, worker_mode=False, auth=None, gdir=None):
    snap_auth = auth if worker_mode else False
    with _ledger_tx_lock(root, gdir=gdir):
        ledger, source, copy, _staged_ledger_bytes = staged(root, name, auth=snap_auth, gdir=gdir, return_staged_bytes=True)
    snap_source = json.loads(json.dumps(source))
    before = source["open"]
    if source["commit"] is None or not HASH.fullmatch(source["tree"] or "") or copy is None or copy in (source["tree"], before and before["tree"]):
        raise SystemExit(f"imports: {name} has no new change to propose")
    top = {n for n in git(root, "ls-tree", "--name-only", "-z", copy).stdout.decode().split("\0") if n}
    if top != set(source["from"]):
        raise SystemExit(f"imports: {', '.join(sorted(top ^ set(source['from'])))} is in the copy or under from, and not in both")
    auto_req_path = (gdir / "protected-edits.json") if (worker_mode and gdir is not None) else None
    out_req_path = Path(protected_out) if protected_out is not None else None
    # Validate destinations (including lock-alias and parent usability) BEFORE pushing any branch or creating any PR.
    if worker_mode:
        _validate_protected_dest(auto_req_path, gdir=gdir)
        _validate_protected_dest(out_req_path, gdir=gdir)
    pending_prop_path = (gdir / f"pending-proposal-{name}.json") if gdir is not None else None
    resumed = None
    if pending_prop_path is not None and pending_prop_path.exists():
        # Never suppress read/parse/format errors on an existing pending journal: refuse and preserve the file.
        loaded_prop = _read_pending_proposal_raw(pending_prop_path)
        if not isinstance(loaded_prop, dict):
            raise SystemExit(
                f"imports: pending proposal journal {pending_prop_path} has invalid shape; inspect or remove it"
            )
        keys = set(loaded_prop.keys())
        is_current = keys == {"repository", "source_commit", "tree", "branch", "head", "proposal"}
        is_legacy = keys == {"tree", "proposal", "head"}
        if not (is_current or is_legacy):
            raise SystemExit(
                f"imports: pending proposal journal {pending_prop_path} has unexpected keys {sorted(keys)}; "
                "inspect or reconcile before removing"
            )
        rec_head = loaded_prop.get("head")
        rec_tree = loaded_prop.get("tree")
        rec_url = loaded_prop.get("proposal")
        rec_branch = loaded_prop.get("branch") if is_current else None
        pr_url_re = re.compile(re.escape(f"{REMOTE}/{source['repository']}/pull/") + r"[1-9]\d*")
        branch_re = re.compile(re.escape(f"impossible-os/{name}-{copy[:12]}-") + r"[0-9a-f]{8}")
        if (not isinstance(rec_head, str) or not HASH.fullmatch(rec_head)
                or not isinstance(rec_tree, str) or not HASH.fullmatch(rec_tree)
                or (rec_url is not None and (not isinstance(rec_url, str) or not pr_url_re.fullmatch(rec_url)))
                or (is_current and (not isinstance(rec_branch, str) or not branch_re.fullmatch(rec_branch)))
                or (is_legacy and not rec_url)):
            raise SystemExit(
                f"imports: pending proposal journal {pending_prop_path} has damaged or truncated identity fields; "
                "inspect and reconcile before removing"
            )
        rec_repo = loaded_prop["repository"] if is_current else source["repository"]
        rec_src_commit = loaded_prop["source_commit"] if is_current else source["commit"]
        if rec_repo == source["repository"] and rec_src_commit == source["commit"] and rec_tree == copy:
            resumed = {
                "repository": rec_repo,
                "source_commit": rec_src_commit,
                "tree": rec_tree,
                "branch": rec_branch,
                "head": rec_head,
                "proposal": rec_url,
            }
        else:
            raise SystemExit(
                f"imports: pending proposal journal {pending_prop_path} belongs to a different copy/source; "
                "reconcile or remove it before proposing a new change"
            )

    def _save_pending_proposal(record):
        if pending_prop_path is None:
            return
        tmp_p = pending_prop_path.with_name(f".{pending_prop_path.name}.{os.getpid()}.tmp")
        tmp_p.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp_p, pending_prop_path)

    with tempfile.TemporaryDirectory() as folder:
        there = None
        proposal = None
        head = None
        if resumed is not None:
            head = resumed["head"]
            saved_url = resumed.get("proposal")
            if saved_url:
                state, ours = holds(saved_url, head)
                if state.get("state") != "OPEN":
                    pending_prop_path.unlink(missing_ok=True)
                    raise SystemExit(
                        f"imports: pending proposal {saved_url} is {state.get('state', 'unknown').lower()}; "
                        "pending record cleared, re-run --propose to create a fresh proposal"
                    )
                if not ours:
                    raise SystemExit(
                        f"imports: pending proposal {saved_url} is still OPEN but does not hold {head[:12]}; "
                        f"journal preserved at {pending_prop_path} for explicit reconciliation"
                    )
                proposal = saved_url
            else:
                # Reconcile an interrupted push/create against upstream PRs for the persisted branch.
                pr_list_raw = outside(
                    "gh", "pr", "list", "--repo", f"rizonesoft/{source['repository']}",
                    "--head", resumed["branch"], "--state", "open", "--json", "url", cwd=root,
                )
                found = json.loads(pr_list_raw or "[]")
                if isinstance(found, list) and found and isinstance(found[0], dict) and found[0].get("url"):
                    proposal = str(found[0]["url"])
                    state, ours = holds(proposal, head)
                    if state.get("state") != "OPEN" or not ours:
                        raise SystemExit(
                            f"imports: reconciled proposal {proposal} is {state.get('state', 'unknown').lower()} "
                            f"or does not hold {head[:12]}; journal preserved at {pending_prop_path} for explicit reconciliation"
                        )
                    _save_pending_proposal({**resumed, "proposal": proposal})
                else:
                    # Query remote directly with ls-remote before cloning; clone only if branch needs reconstruction.
                    ls_rem = outside("git", "ls-remote", "--heads", _remote_url(source), f"refs/heads/{resumed['branch']}")
                    if ls_rem:
                        remote_sha = ls_rem.split()[0]
                        if remote_sha != head:
                            raise SystemExit(
                                f"imports: remote branch {resumed['branch']} is at {remote_sha[:12]}, not persisted "
                                f"{head[:12]}; inspect or remove {pending_prop_path}"
                            )
                        proposal = outside(
                            "gh", "pr", "create", "--repo", f"rizonesoft/{source['repository']}",
                            "--head", resumed["branch"], "--base", "main", "--title", title,
                            "--body", f"Changed in Impossible OS ({source['path']}), from {source['commit'][:12]}.",
                            cwd=root,
                        ).splitlines()[-1]
                        _save_pending_proposal({**resumed, "proposal": proposal})
        if proposal is None:
            branch = (resumed["branch"] if resumed is not None
                      else f"impossible-os/{name}-{copy[:12]}-{secrets.token_hex(4)}")
            if there is None:
                there = cloned(source, folder)
            # Reads this repository's objects beside its own, for as long as the branch is made and pushed.
            objects = Path(root, git(root, "rev-parse", "--git-path", "objects").stdout.decode().strip()).resolve()
            here = {"GIT_ALTERNATE_OBJECT_DIRECTORIES": str(objects)}
            outside("git", "-C", there, "checkout", "-q", "-b", branch, source["commit"])
            lines = [f"{mode} {sha}\t".encode() + path for mode, sha, path in files(root, copy, top)]
            outside("git", "-C", there, "rm", "-r", "-q", "--cached", "--", *source["from"])
            outside("git", "-C", there, "update-index", "-z", "--index-info", data=b"\0".join(lines) + b"\0", env=here)
            outside("git", "-C", there, "commit", "-q", "-m", title, env=here)
            outside("git", "-C", there, "reset", "-q", "--hard", env=here)
            outside("git", "-C", there, "rebase", "-q", "origin/main", env=here)  # a conflict stops here: pull what is new first
            head = outside("git", "-C", there, "rev-parse", "HEAD")
            # Persist recoverable proposal identity BEFORE irreversible push and gh pr create.
            pending_rec = {
                "repository": source["repository"],
                "source_commit": source["commit"],
                "tree": copy,
                "branch": branch,
                "head": head,
                "proposal": None,
            }
            _save_pending_proposal(pending_rec)
            outside("git", "-C", there, "push", "-q", "origin", branch, env=here)
            proposal = outside("gh", "pr", "create", "--repo", f"rizonesoft/{source['repository']}", "--head", branch, "--base", "main", "--title", title,
                               "--body", f"Changed in Impossible OS ({source['path']}), from {source['commit'][:12]}.", cwd=there).splitlines()[-1]
            _save_pending_proposal({**pending_rec, "proposal": proposal})
        # Re-acquire short ledger lock to reload the latest effective ledger and merge ONLY this source's open entry.
        with _ledger_tx_lock(root, gdir=gdir):
            latest_ledger, latest_source, latest_copy, latest_staged_bytes = staged(
                root, name, auth=snap_auth, gdir=gdir, return_staged_bytes=True
            )
            if latest_source != snap_source or latest_copy != copy:
                raise SystemExit(
                    f"imports: {name} changed concurrently while proposing {proposal}; "
                    f"pending journal preserved at {pending_prop_path}"
                )
            latest_source["open"] = {"tree": copy, "proposal": proposal, "head": head}
            if worker_mode:
                entry = {
                    "path": LEDGER,
                    "base_sha256": hashlib.sha256(latest_staged_bytes).hexdigest(),
                    "content": written(latest_ledger).decode("utf-8"),
                }
                if auth:
                    entry["claim_id"] = auth[1]
                    entry["base_sha"] = auth[2]
                wrote_auto = False
                wrote_out = False
                prev_auto = None
                prev_out = None
                try:
                    req_deadline = time.monotonic() + 4.0
                    if auto_req_path is not None:
                        prev_auto = _write_protected_edit_file(
                            auto_req_path, entry, timeout_s=max(0.1, req_deadline - time.monotonic())
                        )
                        wrote_auto = True
                    if out_req_path is not None:
                        prev_out = _write_protected_edit_file(
                            out_req_path, entry, timeout_s=max(0.1, req_deadline - time.monotonic())
                        )
                        wrote_out = True
                except BaseException:
                    if wrote_auto and auto_req_path is not None:
                        with contextlib.suppress(Exception):
                            _restore_protected_edit_file(auto_req_path, LEDGER, entry, prev_auto, timeout_s=1.0)
                    if wrote_out and out_req_path is not None:
                        with contextlib.suppress(Exception):
                            _restore_protected_edit_file(out_req_path, LEDGER, entry, prev_out, timeout_s=1.0)
                    raise
            else:
                keep(root, latest_ledger)
            if pending_prop_path is not None:
                pending_prop_path.unlink(missing_ok=True)
        if before:
            try:
                if not holds(before["proposal"], before["head"])[1]:
                    raise SystemExit("it does not hold the earlier change")
                close_cwd = there if there is not None else root
                outside("gh", "pr", "close", before["proposal"], "--comment", f"Replaced by {proposal}", cwd=close_cwd)
            except SystemExit as error:
                print(f"{name}: {before['proposal']} is still open and is replaced ({error})", file=sys.stderr)
    print(f"{name}: {proposal}, recorded and staged")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--list", action="store_true")
    parser.add_argument("--needs", action="store_true")
    parser.add_argument("--file-needs", action="store_true")
    parser.add_argument("--sdk-ref", default="HEAD")
    parser.add_argument("--sdk-dir", type=Path, default=None)
    parser.add_argument("--strict-sdk", action="store_true")
    parser.add_argument("--sdk-only", action="store_true")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--pull", metavar="SOURCE")
    parser.add_argument("--to", metavar="COMMIT")
    parser.add_argument("--protected-out", type=Path, default=None,
                        help="write the todo/imports.json edit as a protected-edit request JSON instead of modifying todo/imports.json")
    parser.add_argument("--propose", metavar="SOURCE")
    parser.add_argument("--title")
    args = parser.parse_args()
    if bool(args.propose) != bool(args.title) or (args.to and not args.pull) or (args.protected_out and not (args.pull or args.propose)):
        parser.error("--propose needs --title, --to belongs to --pull, and --protected-out belongs to --pull or --propose")
    faults = []
    if args.pull:
        pull(args.root, args.pull, args.to, protected_out=args.protected_out)
    elif args.propose:
        propose(args.root, args.propose, args.title, protected_out=args.protected_out)
    elif args.file_needs:
        file_needs(args.root, sdk_ref=args.sdk_ref, strict_sdk=args.strict_sdk, sdk_only=args.sdk_only, sdk_dir=args.sdk_dir)
    elif args.needs:
        faults = wanted(args.root, sdk_ref=args.sdk_ref, strict_sdk=args.strict_sdk, sdk_only=args.sdk_only, sdk_dir=args.sdk_dir)
    elif args.list:
        ledger, faults = load((args.root / LEDGER).read_bytes())
        for name, source in (ledger or {"sources": {}})["sources"].items():
            print(f"{name}: {source['repository']} at {(source['commit'] or 'not imported')[:12]}, {source['section']}"
                  + (f", open: {source['open']['proposal']}" if source["open"] else ""))
    else:
        faults = check(args.root)
    for fault in faults:
        print(f"imports: {fault}")
    return 1 if faults else 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit as err:
        if isinstance(err.code, str):
            print(err.code, file=sys.stderr)
            raise SystemExit(2) from None
        raise
    except (OSError, UnicodeError, subprocess.SubprocessError, todo_fence.StagedSnapshotError) as error:
        print(f"imports: the tree cannot be read ({error})")
        raise SystemExit(2)
    except Exception as error:
        print(f"imports: unexpected scanner error ({error})", file=sys.stderr)
        raise SystemExit(2)
