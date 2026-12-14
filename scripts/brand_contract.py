#!/usr/bin/env python3
"""The icon and cursor contract Impossible Brand draws against (docs/design/icons.md#how-are-icons-rendered).

    python3 scripts/brand_contract.py                 write docs/design/brand-contract.json
    python3 scripts/brand_contract.py --check         fail when the committed contract is stale
    python3 scripts/brand_contract.py --check --staged    the same, judged on the git index
    python3 scripts/brand_contract.py --sizes         print the packed icon sizes, one per line
    python3 scripts/brand_contract.py --validate-sources [--literal-colours] FILE...

Everything published is read from the OS sources that enforce it: the icon names,
providers and kernel table, the packer's lists and limits, the IRES loader's bounds,
the cursor loader's selection rule and buffers, the image writer's name limit, the
theme tokens and the system SVG profile. A consumer of the art (Impossible Brand, the
host converter, the asset validator, the installers) validates against this file, so
none of them keeps its own copy of a list or a limit.
"""
import argparse
import concurrent.futures
import copy
import ctypes
import hashlib
import json
import os
import queue
import re
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CONTRACT = "docs/design/brand-contract.json"
SCHEMA = 1
UINT32_MAX = 2**32 - 1
XCUR_ART_MAX_AXIS = 256  # Existing source-art bound, including unselected frames.
# Behaviour the published rules describe is pinned; constants, enums, layouts, extents and
# arrays are evaluated by the compiler (section 17). Each function here is read as a whole
# (line-spliced, comments stripped, whitespace collapsed) and compared with the digest it had
# when the selection/precedence rules below were derived from it.
BEHAVIOUR_PINS = {
    ("src/kernel/drivers/cursor.c", "xcur_parse"): "85fe1e6fd3d403106978aa3d0d0b4b97b92e23824a17a286b3e39e9823f5f5ee",   # frame selection, the per-frame checks (Q65)
    ("src/kernel/drivers/cursor.c", "cursor_init"): "9ca6360ec3071456fb426591291e6b4a01ecc844112dcf9f2673fa17109650c6",  # per-shape target lifetime and fallback
    ("src/kernel/icon_store.c", "ires_load"): "ed1a8e2f0ea156bbed92bcdf886a6e6a9d61ab56516916d9a0600d96e947e568",        # the archive byte bound and the size-count clamp
    ("tools/irespack.c", "main"): "01384fb57dfe631744b37e31ab73c482ae80d85dc2cf7e8d0e03ee1a32ec220f",                    # which sizes the packer reads and writes, names, layout
    ("src/kernel/drivers/cursor.c", "xcur_load"): "fb4de2a8763151d8e653014dd3c1201a26c37f1ee45669702e6a2c96796d595f",    # how many bytes reach the parser (read_prefix_bytes)
    ("tools/irespack.c", "is_known_icon"): "f417d46570fc43a5429f88eed1d1fbe55e06e13f3d2082f3db5d7cfaa94ca6ec",           # packer membership is accepted_icons[] up to its NULL
    ("src/kernel/icon_store.c", "icon_get_by_name"): "91cb599d74b12df328681e5539f2936fe8c96dd77308ec8ec8a83ecdc000d76a",  # lookup precedence (the published `lookup`)
    ("tools/irespack.c", "find_size_index"): "1c1ba358c50aa326436f80b809ca1e47cde89e1fcde5bc68326beb7d5a2ef7eb",         # which directory sizes the packer accepts
}

INPUTS = {
    "icon_header": "include/icon_store.h",
    "icon_store": "src/kernel/icon_store.c",
    "codepoints": "include/generated/fluent_codepoints.h",
    "irespack": "tools/irespack.c",
    "cursor_header": "include/cursor.h",
    "cursor_driver": "src/kernel/drivers/cursor.c",
    "makefile": "Makefile",
    "mkfs": "tools/mkfs-ixfs.c",
    "tokens": "docs/design/tokens.json",
    "profile": "docs/design/svg-profile.json",
    "icons_md": "docs/design/icons.md",
}
ICON_SRC = "resources/icons/src"
LITERAL_ROOTS = ("src", "user")


class ContractError(Exception):
    """A source the contract is read from is missing, unparsable or breaks a published limit."""


class ToolchainError(ContractError):
    """A required host compiler or LLVM tool is unavailable."""


# ---------------------------------------------------------------- reading the tree

class Tree:
    """The files a contract is generated from: the working tree, or the git index (--staged)."""

    def __init__(self, root: Path, staged: bool = False, deadline: float | None = None):
        self.root, self.staged, self.deadline = Path(root), staged, deadline
        self._cache = {}

    def _budget(self, label: str, default: float = 120.0) -> float:
        if self.deadline is None:
            return default
        rem = self.deadline - time.monotonic()
        if rem <= 0:
            raise ContractError(f"{label}: deadline exceeded")
        return min(default, rem)

    def _git(self, *args: str) -> bytes:
        label = f"git {' '.join(args[:2])}"
        rc, stdout, stderr = _run_bounded_bytes(
            ["git", "-C", str(self.root), *args],
            timeout=120, deadline=self.deadline, label=label,
        )
        if rc:
            raise ContractError(f"{label}: {stderr.decode(errors='replace').strip()}")
        return stdout

    def exists(self, rel: str) -> bool:
        if self.staged:
            return bool(self._git("ls-files", "--cached", "--", rel).strip())
        return (self.root / rel).exists()

    def prefetch(self, rels: list) -> None:
        """Batch-load staged index blobs in one supervised git cat-file --batch call."""
        if not self.staged:
            return
        missing = [r for r in dict.fromkeys(rels) if r not in self._cache and "\n" not in r and "\r" not in r]
        if not missing:
            return
        rc, stdout, _stderr = _run_bounded_bytes(
            ["git", "-C", str(self.root), "cat-file", "--batch"],
            stdin_bytes=("".join(f":{r}\n" for r in missing)).encode("utf-8"),
            timeout=120, deadline=self.deadline, label="git cat-file --batch",
        )
        if rc != 0:
            return
        pos, total = 0, len(stdout)
        for rel in missing:
            nl = stdout.find(b"\n", pos)
            if nl < 0:
                break
            hdr = stdout[pos:nl].decode("utf-8", errors="replace")
            pos = nl + 1
            if hdr.endswith(" missing") or hdr.endswith(" ambiguous"):
                continue
            parts = hdr.split()
            if len(parts) < 3 or not parts[2].isdigit():
                break
            obj_type, size = parts[1], int(parts[2])
            if pos + size > total:
                break
            data = stdout[pos:pos + size]
            pos += size
            if pos < total and stdout[pos:pos + 1] == b"\n":
                pos += 1
            if obj_type == "blob":
                self._cache[rel] = data

    def read_bytes(self, rel: str) -> bytes:
        if rel in self._cache:
            return self._cache[rel]
        if self.staged:
            rc, stdout, _stderr = _run_bounded_bytes(
                ["git", "-C", str(self.root), "show", f":{rel}"],
                timeout=120, deadline=self.deadline, label=f"git show :{rel}",
            )
            if rc:
                raise ContractError(f"{rel}: missing from the index")
            self._cache[rel] = stdout
            return stdout
        path = self.root / rel
        if not path.is_file():
            raise ContractError(f"{rel}: missing")
        return path.read_bytes()

    def read_text(self, rel: str) -> str:
        """Text with CRLF and CR normalised to LF, so a core.autocrlf=true checkout reads like the index."""
        try:
            return self.read_bytes(rel).decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")
        except UnicodeDecodeError as error:
            raise ContractError(f"{rel}: not UTF-8 ({error.reason})") from None

    def read_json(self, rel: str):
        try:
            return json.loads(self.read_text(rel))
        except json.JSONDecodeError as error:
            raise ContractError(f"{rel}: not valid JSON ({error.msg} at line {error.lineno})") from None

    def files_containing(self, needle: str, rel_dirs: tuple, suffixes: tuple) -> list:
        """Files under rel_dirs with one of the suffixes whose text contains needle (a fixed string).

        git grep does the search in one process (the index under --staged, tracked and
        untracked files otherwise); a tree outside git is walked instead."""
        args = ["grep", "-l", "-F", "-z", "-e", needle]
        args += ["--cached"] if self.staged else ["--untracked"]
        try:
            rc, stdout, stderr = _run_bounded_bytes(
                ["git", "-C", str(self.root), *args, "--", *rel_dirs],
                timeout=120, deadline=self.deadline, label="git grep",
            )
        except OSError as error:
            raise ContractError(f"git grep: {error}") from None
        if rc in (0, 1) and not stderr:
            found = [p for p in stdout.decode().split("\0") if p and p.endswith(suffixes)]
            return sorted(found)
        if self.staged:
            raise ContractError(f"git grep: {stderr.decode(errors='replace').strip()}")
        return [rel for d in rel_dirs for rel in self.files(d, suffixes) if needle in self.read_text(rel)]

    def files(self, rel_dir: str, suffixes: tuple) -> list:
        """Every file under rel_dir (recursively) with one of the suffixes, as sorted relative paths."""
        if self.staged:
            out = self._git("ls-files", "--cached", "-z", "--", rel_dir).decode().split("\0")
            return sorted(p for p in out if p and p.endswith(suffixes))
        base = self.root / rel_dir
        if not base.is_dir():
            return []
        found = []
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = sorted(d for d in dirnames if not (Path(dirpath) / d).is_symlink())
            found += [str((Path(dirpath) / f).relative_to(self.root)) for f in filenames if f.endswith(suffixes)]
        return sorted(found)


# ---------------------------------------------------------------- C source & compiler extraction

def strip_c_comments(text: str, *, preserve_newlines: bool = False) -> str:
    """Linear O(n) C comment stripper preserving string and character literals.
    When preserve_newlines is True, block comments are replaced with their newline count
    so 1-based source line numbers match compiler linemarkers."""
    if not preserve_newlines:
        text = text.replace("\\\n", "")
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c in ('"', "'"):
            quote = c
            j = i + 1
            while j < n and text[j] != quote:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            end = n if j < 0 else j + 2
            out.append("\n" * text[i:end].count("\n") if preserve_newlines else " ")
            i = end
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        else:
            out.append(c)
            i += 1
    return "".join(out)


SINGLE_LITERAL = re.compile(r'"(?:[^"\\]|\\.)*"')
# Make variables the contract reads: exactly one plain `:=` assignment each, nothing appended.
MAKE_VARIABLES = ("CURSOR_SRCS", "CURSOR_GUEST_DIR")


_TOOL_CACHE: dict[tuple[str, str], str] = {}
_WHICH_QUEUE: queue.Queue | None = None
_WHICH_INIT_LOCK = threading.Lock()


def _which_scan(name: str, path_env: str, deadline: float | None, is_cancelled) -> str | None:
    if os.path.sep in name:
        if deadline is not None and time.monotonic() >= deadline:
            raise ContractError(f"{name}: extraction deadline exceeded while resolving executable")
        return name if (os.path.isfile(name) and os.access(name, os.X_OK)) else None
    for idx, directory in enumerate(path_env.split(os.pathsep)):
        if is_cancelled():
            return None
        if deadline is not None and (idx & 63) == 0 and time.monotonic() >= deadline:
            raise ContractError(f"{name}: extraction deadline exceeded while resolving executable")
        if not directory:
            directory = "."
        cand = os.path.join(directory, name)
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return None


def _which_worker(q: queue.Queue) -> None:
    """Persistent daemon worker for deadline-bounded executable discovery so a single stalled
    filesystem stat/access call on a slow mount cannot overrun the extraction deadline."""
    while True:
        name, path_env, cache_key, deadline, lock, state, done = q.get()
        try:
            res = _which_scan(name, path_env, deadline, lambda: state["cancelled"])
        except BaseException as exc:
            with lock:
                state["exc"] = exc
            done.set()
            continue
        with lock:
            if not state["cancelled"]:
                if res is not None and cache_key is not None:
                    _TOOL_CACHE[cache_key] = res
                state["result"] = res
        done.set()


def _get_which_queue() -> queue.Queue:
    global _WHICH_QUEUE
    with _WHICH_INIT_LOCK:
        if _WHICH_QUEUE is None:
            q: queue.Queue = queue.Queue()
            for idx in range(4):
                threading.Thread(
                    target=_which_worker, args=(q,),
                    name=f"bc-which-{idx}", daemon=True,
                ).start()
            _WHICH_QUEUE = q
        return _WHICH_QUEUE


def _which_bounded(name: str, *, deadline: float | None = None) -> str | None:
    """Resolve executable `name` (explicit path or PATH search) within `deadline`. When a
    deadline is active, uncached filesystem checks run on persistent daemon workers so even a
    single stalled stat/access call cannot overrun the caller's budget."""
    if not name:
        return None
    if deadline is not None and time.monotonic() >= deadline:
        raise ContractError(f"{name}: extraction deadline exceeded while resolving executable")
    explicit = os.path.sep in name
    if not explicit:
        path_env = os.environ.get("PATH", os.defpath)
        cache_key: tuple[str, str] | None = (path_env, name)
        cached = _TOOL_CACHE.get(cache_key)
        if cached is not None:
            return cached
    else:
        path_env = ""
        cache_key = None
    if deadline is None:
        res = _which_scan(name, path_env, None, lambda: False)
        if res is not None and cache_key is not None:
            _TOOL_CACHE[cache_key] = res
        return res
    lock = threading.Lock()
    state: dict = {"cancelled": False, "result": None}
    done = threading.Event()
    _get_which_queue().put((name, path_env, cache_key, deadline, lock, state, done))
    rem = max(0.0, deadline - time.monotonic())
    done.wait(timeout=rem)
    with lock:
        if not done.is_set():
            state["cancelled"] = True
            raise ContractError(f"{name}: extraction deadline exceeded while resolving executable")
        if "exc" in state:
            raise state["exc"]
        return state["result"]


def _find_tool(candidates: tuple, label: str, *, deadline: float | None = None) -> str:
    for name in candidates:
        path = _which_bounded(name, deadline=deadline)
        if path:
            return path
    raise ToolchainError(f"toolchain missing: need one of {', '.join(candidates)} ({label})")


def _snapshot_for_compile(tree: Tree, work: Path, *, deadline: float | None = None) -> Path:
    """Return a directory containing the judged snapshot's complete tracked tree.
    For the working tree this is tree.root directly; for --staged it exports the full
    staged git index via git checkout-index -a so every tracked header anywhere in the
    repository (include/, src/, tools/, libs/, user/, etc.) is visible while unstaged
    edits cannot leak."""
    if not tree.staged:
        return tree.root
    snap = work / "snap"
    snap.mkdir(parents=True, exist_ok=True)
    snap_deadline = None
    if deadline is not None:
        now = time.monotonic()
        if now >= deadline:
            raise ContractError("brand_contract: extraction deadline exceeded before staged snapshot export")
        # Reserve 60% of remaining budget for teardown and downstream work.
        snap_deadline = now + (deadline - now) * 0.4
    rc_co, _, err_co = _run_bounded(
        ["git", "-C", str(tree.root), "checkout-index", "-a", "-f", "--ignore-skip-worktree-bits", f"--prefix={snap}/"],
        timeout=120, deadline=snap_deadline, label="git checkout-index",
    )
    if rc_co:
        raise ContractError(f"git checkout-index: {err_co.strip()}")
    if not any(snap.iterdir()):
        raise ContractError("staged snapshot has no tracked sources to compile")
    return snap


_MAKE_ENV_CACHE = {}


def _makefile_build_env(snap: Path, *, deadline: float | None = None) -> dict:
    """Query the judged snapshot's Makefile for OBJCOPY, HOST_CC, GENERATED_HDRS, BUILD_DIR and
    the exact per-target dry-run compile commands (including target-specific flag additions)."""
    mk = snap / INPUTS["makefile"]
    if not mk.is_file():
        raise ContractError(f"{INPUTS['makefile']}: missing")
    key = hashlib.sha256(mk.read_bytes()).hexdigest()
    if key in _MAKE_ENV_CACHE:
        return _MAKE_ENV_CACHE[key]
    probe = (
        "include Makefile\n.PHONY: _bc_probe\n_bc_probe:\n"
        "\t@printf 'HOST_CC=%s\\nOBJCOPY=%s\\nGENERATED_HDRS=%s\\nBUILD_DIR=%s\\n' "
        "'$(HOST_CC)' '$(OBJCOPY)' '$(GENERATED_HDRS)' '$(BUILD_DIR)'\n"
    )
    make_bin = _find_tool(("make",), "GNU Make", deadline=deadline)
    rc, stdout, stderr = _run_bounded(
        [make_bin, "--no-print-directory", "-s", "-f", "-", "_bc_probe"],
        cwd=str(snap), stdin_text=probe, timeout=60, deadline=deadline, label=f"{INPUTS['makefile']}: make probe",
    )
    if rc:
        raise ContractError(f"{INPUTS['makefile']}: make probe failed: {stderr.strip()}")
    env = {}
    for line in stdout.splitlines():
        k, sep, v = line.partition("=")
        if sep:
            env[k.strip()] = v.strip()
    for need in ("HOST_CC", "OBJCOPY"):
        if not env.get(need):
            raise ContractError(f"{INPUTS['makefile']}: could not read {need}")
    bdir = env.get("BUILD_DIR", "build").rstrip("/")
    rc2, dry_out, dry_err = _run_bounded(
        [
            make_bin, "--no-print-directory", "-n", "GENERATED_HDRS=",
            "-W", INPUTS["icon_store"], "-W", INPUTS["cursor_driver"],
            "-W", INPUTS["irespack"], "-W", INPUTS["mkfs"],
            f"{bdir}/kernel/icon_store.o", f"{bdir}/kernel/drivers/cursor.o",
            f"{bdir}/tools/irespack", f"{bdir}/tools/mkfs-ixfs",
        ],
        cwd=str(snap), timeout=60, deadline=deadline, label=f"{INPUTS['makefile']}: make -n target commands",
    )
    if rc2:
        raise ContractError(f"{INPUTS['makefile']}: make -n failed: {dry_err.strip()}")
    targets = (
        ("icon", INPUTS["icon_store"]), ("cursor", INPUTS["cursor_driver"]),
        ("packer", INPUTS["irespack"]), ("mkfs", INPUTS["mkfs"]),
    )
    cmds = {}
    for line in dry_out.splitlines():
        s = line.strip()
        if not s or s.startswith(("echo ", "mkdir ", "if ", "rm ", "mv ", "fi", "else")):
            continue
        if not any(src_rel in s for _, src_rel in targets):
            continue
        try:
            toks = shlex.split(s)
        except ValueError:
            continue
        for kind, src_rel in targets:
            if src_rel in toks:
                cmds[kind] = toks
    for kind in ("icon", "cursor", "packer", "mkfs"):
        if kind not in cmds:
            raise ContractError(f"{INPUTS['makefile']}: could not extract production compile command for {kind}")
    env["cmds"] = cmds
    _MAKE_ENV_CACHE[key] = env
    return env


def _clean_compile_flags(raw_flags: list, is_clang: bool, snap: Path, drop_src: str = "") -> list:
    out = []
    i = 0
    while i < len(raw_flags):
        tok = raw_flags[i]
        if tok in ("-MF", "-MT", "-MQ", "-o"):
            i += 2
            continue
        if tok in ("-MMD", "-MP", "-MD", "-g", "-nostdlib", "-Werror", "-c", "-lm") or tok == drop_src:
            i += 1
            continue
        if tok in ("-I", "-isystem") and i + 1 < len(raw_flags):
            p = raw_flags[i + 1]
            out += [tok, p if os.path.isabs(p) else str(snap / p)]
            i += 2
            continue
        if tok.startswith("-I") and len(tok) > 2:
            p = tok[2:]
            out.append(tok if os.path.isabs(p) else "-I" + str(snap / p))
            i += 1
            continue
        out.append(tok)
        i += 1
    if is_clang:
        out += ["-Werror=integer-overflow", "-Werror=constant-conversion", "-Werror=overflow"]
    else:
        out += ["-Werror=overflow"]
    return out


def _mirror_tree(src_root: Path, dst_root: Path, exclude_rels: set[str],
                 *, prune_dir: Path | None = None, deadline: float | None = None) -> None:
    """Mirror src_root into dst_root with real directories and file-level symlinks,
    excluding exact normalized relative paths in exclude_rels (and skipping .git, build,
    runtime .claude/overnight, .claude/worktrees, any brand-contract-ext-* extraction
    workspace, and prune_dir so single or concurrent repo-local TMPDIR never recurses).
    Uses incremental os.scandir() with bounded-interval deadline checks."""
    norm_excl = {os.path.normpath(p).lstrip("./") for p in exclude_rels if p}
    skip_top = {".git", "build"}
    skip_rel = {".claude/overnight", ".claude/worktrees"}
    prune_resolved = prune_dir.resolve() if prune_dir is not None else None
    mirror_deadline = None
    if deadline is not None:
        now = time.monotonic()
        if now >= deadline:
            raise ContractError("brand_contract: extraction deadline exceeded while mirroring snapshot")
        # Reserve 60% of remaining budget so synchronous TemporaryDirectory teardown on failure
        # and downstream extraction steps always finish within the caller's shared deadline.
        mirror_deadline = now + (deadline - now) * 0.4
    dst_root.mkdir(parents=True, exist_ok=True)
    stack = [(src_root, Path("."))]
    ops = 0
    while stack:
        cur_src, rel_dir = stack.pop()
        if mirror_deadline is not None and time.monotonic() > mirror_deadline:
            raise ContractError("brand_contract: extraction deadline exceeded while mirroring snapshot")
        cur_dst = dst_root if rel_dir == Path(".") else (dst_root / rel_dir)
        cur_dst.mkdir(parents=True, exist_ok=True)
        with os.scandir(cur_src) as it:
            for entry in it:
                ops += 1
                if mirror_deadline is not None and (ops & 63) == 0 and time.monotonic() > mirror_deadline:
                    raise ContractError("brand_contract: extraction deadline exceeded while mirroring snapshot")
                name = entry.name
                rel_path = name if rel_dir == Path(".") else (rel_dir / name).as_posix()
                if entry.is_dir(follow_symlinks=False):
                    if rel_dir == Path(".") and name in skip_top:
                        continue
                    if rel_path in skip_rel:
                        continue
                    if name.startswith("brand-contract-ext-") and (Path(entry.path) / ".brand_contract_tmp").is_file():
                        continue
                    if prune_resolved is not None and Path(entry.path).resolve() == prune_resolved:
                        continue
                    stack.append((Path(entry.path), Path(rel_path)))
                else:
                    if rel_path in norm_excl:
                        continue
                    dst_entry = cur_dst / name
                    if not dst_entry.exists() and not dst_entry.is_symlink():
                        if entry.is_symlink():
                            link_target = os.readlink(entry.path)
                            if os.path.isabs(link_target):
                                src_abs = str(src_root.resolve())
                                if link_target == src_abs:
                                    link_target = str(dst_root)
                                elif link_target.startswith(src_abs + os.sep):
                                    link_target = str(dst_root / link_target[len(src_abs) + 1:])
                            os.symlink(link_target, dst_entry)
                        else:
                            os.symlink(os.path.abspath(entry.path), dst_entry)


def _check_gen_header_canary(cc_cmd: list, flags: list, src: Path, rel: str, snap: Path,
                             mirror_root: Path, gen_rels: set, clean_digest: str,
                             *, deadline: float | None = None) -> None:
    """Re-preprocess a TU with #error stubs materialized at every exact GENERATED_HDRS path
    inside mirror_root and refuse if compilation errors or the normalized stream diverges."""
    rc2, stdout2, stderr2 = _run_bounded(
        [*cc_cmd, "-dD", "-E", *flags, str(src)],
        timeout=60, deadline=deadline, label=f"{rel}: generated-header canary (-dD -E)",
    )
    if rc2 != 0:
        raise ContractError(
            f"{rel}: depends on build-time generated header (GENERATED_HDRS: {', '.join(sorted(gen_rels))}): "
            f"{stderr2.strip()}"
        )
    snap_resolved = str(snap.resolve())
    norm2 = (
        stdout2.replace(str(mirror_root.resolve()), "<SNAP>")
        .replace(str(mirror_root), "<SNAP>")
        .replace(snap_resolved, "<SNAP>")
        .replace(str(snap), "<SNAP>")
    )
    if hashlib.sha256(norm2.encode("utf-8")).hexdigest() != clean_digest:
        raise ContractError(
            f"{rel}: preprocessing output changes when build-time generated headers "
            f"({', '.join(sorted(gen_rels))}) are present"
        )


def _rebase_flags_to_snap(flags: list, old_snap: Path, new_snap: Path) -> list:
    """Rebase every repository -I/-isystem path from old_snap into new_snap."""
    old_r = str(old_snap.resolve()).rstrip("/")
    old_s = str(old_snap).rstrip("/")
    new_s = str(new_snap).rstrip("/")

    def _rebase(p: str) -> str:
        for prefix in (old_r, old_s):
            if p == prefix:
                return new_s
            if p.startswith(prefix + "/"):
                return new_s + p[len(prefix):]
        if os.path.exists(p):
            pr = str(Path(p).resolve()).rstrip("/")
            if pr == old_r:
                return new_s
            if pr.startswith(old_r + "/"):
                return new_s + pr[len(old_r):]
        return p

    out = []
    i = 0
    while i < len(flags):
        tok = flags[i]
        if tok in ("-I", "-isystem") and i + 1 < len(flags):
            out += [tok, _rebase(flags[i + 1])]
            i += 2
            continue
        if tok.startswith("-I") and len(tok) > 2:
            out.append("-I" + _rebase(tok[2:]))
            i += 1
            continue
        out.append(tok)
        i += 1
    return out


def _tu_spec(snap: Path, env: dict, kind: str, *, deadline: float | None = None) -> tuple:
    """Return (compiler_argv_prefix, flags) derived from the judged Makefile's per-target command."""
    if kind in ("icon", "cursor", "packer", "mkfs"):
        toks = env["cmds"][kind]
        cc_bin = _find_tool((toks[0], "clang-19", "clang", "gcc"), f"{kind} C compiler", deadline=deadline)
        is_clang = "clang" in Path(cc_bin).name
        drop_src = {
            "icon": INPUTS["icon_store"], "cursor": INPUTS["cursor_driver"],
            "packer": INPUTS["irespack"], "mkfs": INPUTS["mkfs"],
        }[kind]
        return [cc_bin], _clean_compile_flags(toks[1:], is_clang, snap, drop_src=drop_src)
    raise ContractError(f"unknown extractor kind {kind!r}")


_REAP_BUDGET_S = 1.0
_REAL_POPEN = subprocess.Popen
_UNSET = object()
_PIDNS_PREFIX_CACHE: tuple | object = _UNSET


_PIDNS_PPID_GUARD = 'test "$PPID" = "$1" || exit 125; shift; exec "$@"'


def _build_pidns_prefix(tools: tuple) -> tuple[list[str], bool]:
    mode = tools[0]
    if mode == "pidns":
        _, setpriv, sh, unshare = tools
        return ([
            setpriv, "--pdeathsig", "SIGKILL", "--",
            sh, "-c", _PIDNS_PPID_GUARD, "_", str(os.getpid()),
            unshare, "--user", "--map-current-user", "--pid", "--fork", "--kill-child=SIGKILL", "--",
        ], False)
    _, setpriv, sh = tools
    if setpriv and sh:
        return ([
            setpriv, "--pdeathsig", "SIGKILL", "--",
            sh, "-c", _PIDNS_PPID_GUARD, "_", str(os.getpid()),
        ], True)
    return ([], True)


def _probe_unshare_supported(unshare: str, *, deadline: float | None = None) -> bool:
    """Return True if unprivileged user+PID namespaces are permitted by this kernel/container."""
    timeout = 2.0
    if deadline is not None:
        rem = deadline - time.monotonic()
        if rem <= 0:
            raise ContractError("unshare: extraction deadline exceeded while probing PID namespace")
        timeout = min(timeout, rem)
    try:
        r = subprocess.run(
            [unshare, "--user", "--map-current-user", "--pid", "--fork", "--kill-child=SIGKILL", "--", "true"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=timeout,
        )
        return r.returncode == 0
    except subprocess.TimeoutExpired:
        if deadline is not None and time.monotonic() >= deadline:
            raise ContractError("unshare: extraction deadline exceeded while probing PID namespace") from None
        return False
    except OSError:
        return False


def _resolve_pidns_tools(*, deadline: float | None = None) -> tuple:
    """Resolve supervision tools: prefer unprivileged user+PID namespaces (setpriv + PPID guard
    + unshare) when permitted, and fall back cleanly to process-group supervision (process_group=0,
    reaped via os.killpg) in restricted containers where unshare returns EPERM or is absent."""
    unshare = _which_bounded("unshare", deadline=deadline)
    setpriv = _which_bounded("setpriv", deadline=deadline)
    sh = _which_bounded("sh", deadline=deadline)
    if unshare and setpriv and sh and _probe_unshare_supported(unshare, deadline=deadline):
        return ("pidns", setpriv, sh, unshare)
    return ("pgroup", setpriv, sh)


def _pidns_prefix(*, deadline: float | None = None) -> list[str]:
    """Return the active supervision argv prefix (PID-namespace when permitted, else
    process-group fallback prefix)."""
    global _PIDNS_PREFIX_CACHE
    cached = _PIDNS_PREFIX_CACHE
    if cached is not _UNSET:
        prefix, _ = _build_pidns_prefix(cached)
        return prefix
    tools = _resolve_pidns_tools(deadline=deadline)
    _PIDNS_PREFIX_CACHE = tools
    prefix, _ = _build_pidns_prefix(tools)
    return prefix


def _signal_proc(proc: subprocess.Popen, sig: int) -> None:
    if getattr(proc, "_bc_pgroup", False):
        try:
            os.killpg(proc.pid, sig)
            return
        except (ProcessLookupError, PermissionError, OSError):
            pass
    try:
        os.kill(proc.pid, sig)
    except (ProcessLookupError, PermissionError, OSError):
        pass


def _reap_process_trees(procs: list, timeout: float = 5.0, *, deadline: float | None = None) -> None:
    """Signal all live supervisors (or process groups in pgroup fallback mode) together and wait
    within one shared teardown budget bounded by the absolute deadline; escalate via SIGKILL."""
    live = [p for p in procs if p.poll() is None]
    pgroup_procs = [p for p in procs if getattr(p, "_bc_pgroup", False)]
    signaled_ids = set()
    for proc in live:
        _signal_proc(proc, signal.SIGTERM)
        signaled_ids.add(id(proc))
    for proc in pgroup_procs:
        if id(proc) not in signaled_ids:
            _signal_proc(proc, signal.SIGTERM)
    now = time.monotonic()
    end = min(now + timeout, deadline) if deadline is not None else (now + timeout)
    phase1_end = now + max(0.0, (end - now) * 0.7)
    stalled = []
    for proc in live:
        rem = max(0.0, phase1_end - time.monotonic())
        try:
            proc.wait(timeout=rem)
        except subprocess.TimeoutExpired:
            stalled.append(proc)
    killed_ids = set()
    for proc in stalled:
        _signal_proc(proc, signal.SIGKILL)
        killed_ids.add(id(proc))
    for proc in pgroup_procs:
        if id(proc) not in killed_ids:
            _signal_proc(proc, signal.SIGKILL)
    for proc in procs:
        for stream in (proc.stdout, proc.stderr):
            if stream is not None:
                try:
                    stream.close()
                except OSError:
                    pass
    for proc in procs:
        if proc.poll() is None:
            try:
                proc.wait(timeout=max(0.0, end - time.monotonic()))
            except subprocess.TimeoutExpired:
                pass


def _reap_process_tree(proc: subprocess.Popen, *, deadline: float | None = None) -> None:
    """Cancel and reap a supervised process tree within the shared teardown deadline."""
    _reap_process_trees([proc], timeout=5.0, deadline=deadline)


_MIN_LAUNCH_BUDGET_S = 0.05


_SPAWN_QUEUE: queue.Queue | None = None
_SPAWN_INIT_LOCK = threading.Lock()


def _spawn_worker(q: queue.Queue) -> None:
    """Persistent daemon worker: stays alive until process exit so PR_SET_PDEATHSIG never
    fires prematurely, and never blocks interpreter shutdown (daemon=True)."""
    global _PIDNS_PREFIX_CACHE
    while True:
        job = q.get()
        cmd, cwd, stdin_pipe, kw, lock, state, done, deadline = job
        try:
            cached = _PIDNS_PREFIX_CACHE
            if cached is _UNSET:
                tools = _resolve_pidns_tools(deadline=deadline)
            else:
                tools = cached
            with lock:
                if state["cancelled"]:
                    done.set()
                    continue
                if _PIDNS_PREFIX_CACHE is _UNSET:
                    _PIDNS_PREFIX_CACHE = tools
            prefix, use_pgroup = _build_pidns_prefix(tools)
            popen_kw = dict(kw)
            if use_pgroup:
                popen_kw["process_group"] = 0
            proc = subprocess.Popen(
                [*prefix, *cmd],
                cwd=cwd,
                stdin=subprocess.PIPE if stdin_pipe else None,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                **popen_kw,
            )
            if isinstance(proc, _REAL_POPEN):
                proc._bc_pgroup = use_pgroup
        except BaseException as exc:
            with lock:
                state["exc"] = exc
            done.set()
            continue
        with lock:
            if state["cancelled"]:
                late_kill = True
            else:
                state["proc"] = proc
                late_kill = False
        done.set()
        if late_kill:
            try:
                if getattr(proc, "_bc_pgroup", False):
                    os.killpg(proc.pid, signal.SIGKILL)
                else:
                    proc.kill()
            except OSError:
                pass
            for stream in (proc.stdin, proc.stdout, proc.stderr):
                if stream is not None:
                    try:
                        stream.close()
                    except OSError:
                        pass
            try:
                proc.wait(timeout=1.0)
            except subprocess.TimeoutExpired:
                pass


def _get_spawn_queue() -> queue.Queue:
    global _SPAWN_QUEUE
    with _SPAWN_INIT_LOCK:
        if _SPAWN_QUEUE is None:
            q: queue.Queue = queue.Queue()
            for idx in range(4):
                threading.Thread(
                    target=_spawn_worker, args=(q,),
                    name=f"bc-spawn-{idx}", daemon=True,
                ).start()
            _SPAWN_QUEUE = q
        return _SPAWN_QUEUE


def _spawn_supervised(cmd: list, *, cwd: str | None = None, stdin_pipe: bool = False,
                      text: bool = True, deadline: float | None = None) -> subprocess.Popen:
    """Launch cmd under an unprivileged PID-namespace supervisor when permitted, or fall back
    to a dedicated process group (process_group=0) in restricted containers where unshare is
    refused. Uses posix_spawn (zero Python preexec_fn) on persistent daemon workers."""
    if deadline is not None and (deadline - time.monotonic()) < _MIN_LAUNCH_BUDGET_S:
        raise ContractError(f"{cmd[0]}: extraction deadline exceeded before launch")
    kw = {"text": True, "errors": "replace"} if text else {"text": False}
    if deadline is None:
        global _PIDNS_PREFIX_CACHE
        cached = _PIDNS_PREFIX_CACHE
        if cached is _UNSET:
            cached = _resolve_pidns_tools()
            _PIDNS_PREFIX_CACHE = cached
        prefix, use_pgroup = _build_pidns_prefix(cached)
        popen_kw = dict(kw)
        if use_pgroup:
            popen_kw["process_group"] = 0
        proc = subprocess.Popen(
            [*prefix, *cmd],
            cwd=cwd,
            stdin=subprocess.PIPE if stdin_pipe else None,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            **popen_kw,
        )
        proc._bc_pgroup = use_pgroup
        return proc
    lock = threading.Lock()
    state: dict = {"cancelled": False}
    done = threading.Event()
    _get_spawn_queue().put((cmd, cwd, stdin_pipe, kw, lock, state, done, deadline))
    try:
        rem = max(0.0, deadline - time.monotonic())
        done.wait(timeout=rem)
        with lock:
            if "proc" in state:
                proc = state["proc"]
                if time.monotonic() >= deadline:
                    state["cancelled"] = True
                    _reap_process_tree(proc, deadline=deadline)
                    raise ContractError(f"{cmd[0]}: timed out during supervisor launch")
                return proc
            if "exc" in state:
                raise state["exc"]
            state["cancelled"] = True
    except ContractError:
        raise
    except BaseException:
        with lock:
            state["cancelled"] = True
            proc = state.get("proc")
        if proc is not None:
            _reap_process_tree(proc, deadline=deadline)
        raise
    raise ContractError(f"{cmd[0]}: timed out during supervisor launch")


def _run_bounded_bytes(cmd: list, *, cwd: str | None = None, stdin_bytes: bytes | None = None,
                       timeout: float = 60, deadline: float | None = None, label: str = "") -> tuple:
    now = time.monotonic()
    cmd_deadline = now + timeout
    eff_deadline = min(deadline, cmd_deadline) if deadline is not None else cmd_deadline
    if now >= eff_deadline:
        raise ContractError(f"{label or cmd[0]}: deadline exceeded")
    proc = _spawn_supervised(cmd, cwd=cwd, stdin_pipe=(stdin_bytes is not None), text=False, deadline=eff_deadline)
    reaped = False
    eff = timeout
    try:
        rem = eff_deadline - time.monotonic()
        if rem <= 0:
            raise subprocess.TimeoutExpired(cmd, 0.0)
        reap_reserve = min(_REAP_BUDGET_S, rem * 0.25)
        eff = max(0.0, rem - reap_reserve)
        stdout, stderr = proc.communicate(input=stdin_bytes, timeout=eff)
        return proc.returncode, stdout, stderr
    except subprocess.TimeoutExpired:
        _reap_process_tree(proc, deadline=eff_deadline)
        reaped = True
        raise ContractError(f"{label or cmd[0]}: timed out after {eff:.1f}s") from None
    finally:
        if not reaped:
            _reap_process_tree(proc, deadline=eff_deadline)


def _run_bounded(cmd: list, *, cwd: str | None = None, stdin_text: str | None = None,
                 timeout: float = 60, deadline: float | None = None, label: str = "") -> tuple:
    now = time.monotonic()
    cmd_deadline = now + timeout
    eff_deadline = min(deadline, cmd_deadline) if deadline is not None else cmd_deadline
    if now >= eff_deadline:
        raise ContractError(f"{label or cmd[0]}: extraction deadline exceeded")
    proc = _spawn_supervised(cmd, cwd=cwd, stdin_pipe=(stdin_text is not None), text=True, deadline=eff_deadline)
    reaped = False
    eff = timeout
    try:
        rem = eff_deadline - time.monotonic()
        if rem <= 0:
            raise subprocess.TimeoutExpired(cmd, 0.0)
        reap_reserve = min(_REAP_BUDGET_S, rem * 0.25)
        eff = max(0.0, rem - reap_reserve)
        stdout, stderr = proc.communicate(input=stdin_text, timeout=eff)
        return proc.returncode, stdout, stderr
    except subprocess.TimeoutExpired:
        _reap_process_tree(proc, deadline=eff_deadline)
        reaped = True
        raise ContractError(f"{label or cmd[0]}: timed out after {eff:.1f}s") from None
    finally:
        if not reaped:
            _reap_process_tree(proc, deadline=eff_deadline)


_FN_PREFIX_RE = re.compile(r"^[ \t]*(?:(?:static|inline|const|unsigned|signed|struct)[ \t]+)*[A-Za-z_]\w*[ \t*]+$")
_ANY_FN_PREFIX_RE = re.compile(r"^[ \t]*(?:static[ \t]+)?(?:int|void|uint\d+_t)[ \t]+$")


def _find_function_defs(text: str, name: str | None = None) -> list:
    """Linear O(n) finder for C function definitions in comment-stripped text.
    Tracks line_start and declaration-breaking delimiters (`;`, `{`, `}`) during the forward
    scan so same-line candidates after an earlier delimiter are rejected in O(1) without slicing."""
    n = len(text)
    out = []
    i = 0
    line_start = 0
    last_delim = -1
    while i < n:
        c = text[i]
        if c == "\n":
            line_start = i + 1
            i += 1
            continue
        if c in ('"', "'"):
            quote = c
            i += 1
            while i < n and text[i] != quote:
                if text[i] == "\n":
                    line_start = i + 1
                i += 2 if text[i] == "\\" else 1
            i += 1
            continue
        if c in (";", "}"):
            last_delim = i
            i += 1
            continue
        if c == "{":
            j = i - 1
            while j >= 0 and text[j] in (" ", "\t", "\r", "\n"):
                j -= 1
            if j >= 0 and text[j] == ")":
                depth = 1
                j -= 1
                ok = True
                while j >= 0 and depth > 0:
                    ch = text[j]
                    if ch in (";", "{", "}"):
                        ok = False
                        break
                    if ch == ")":
                        depth += 1
                    elif ch == "(":
                        depth -= 1
                    j -= 1
                if ok and depth == 0:
                    while j >= 0 and text[j] in (" ", "\t", "\r", "\n"):
                        j -= 1
                    id_end = j + 1
                    while j >= 0 and (text[j].isalnum() or text[j] == "_"):
                        j -= 1
                    id_start = j + 1
                    ident = text[id_start:id_end]
                    if ident and (name is None or ident == name) and last_delim < line_start:
                        ls = line_start if id_start >= line_start else (text.rfind("\n", 0, id_start) + 1)
                        if last_delim < ls:
                            prefix = text[ls:id_start]
                            pat = _FN_PREFIX_RE if name is not None else _ANY_FN_PREFIX_RE
                            if pat.match(prefix):
                                out.append((ls, i))
            last_delim = i
        i += 1
    return out


def _first_consumer_line(src: Path, rel: str, funcs: tuple) -> int:
    """Line number (1-based) of the earliest consumer function definition in src (preserving raw line numbers)."""
    raw = src.read_text(encoding="utf-8").replace("\r\n", "\n").replace("\r", "\n")
    # Linear O(n) comment stripping preserving newlines and skipping string/char literals.
    text = strip_c_comments(raw, preserve_newlines=True)
    lines = []
    for fn in funcs:
        hits = _find_function_defs(text, fn)
        if hits:
            lines.append(text[:hits[0][0]].count("\n") + 1)
    if not lines:
        hits = _find_function_defs(text, None)
        return (text[:hits[0][0]].count("\n") + 1) if hits else 1
    return min(lines)


_CONTRACT_MACROS = frozenset({
    "IRES_MAGIC", "IRES_VERSION", "IRES_MAX_SIZES", "IRES_COLOR_COUNT", "IRES_MAX_FILE_BYTES",
    "MAX_ICONS", "MAX_SIZES", "MAX_NAME_LEN", "IRES_NAME_TABLE_MAX", "SIZE_COUNT",
    "CURSOR_MAX_SIZE", "XCUR_MAGIC", "XCUR_IMAGE_TYPE", "XCUR_TARGET_SIZE", "XCUR_MAX_FILE",
    "XCUR_DIST_CUTOFF", "IXFS_MAX_NAME",
})


def _check_macro_redefinitions(cc_cmd: list, flags: list, src: Path, rel: str, snap: Path,
                               consumer_funcs: tuple, gen_rels: set,
                               *, deadline: float | None = None,
                               mirror_root: Path | None = None) -> str:
    """Run the compiler's own preprocessor (-dD -E) and refuse any active redefinition, #undef,
    late #define (at or after the earliest consumer function), or direct/transitive location-
    dependent macro (__LINE__/__COUNTER__/__builtin_*) or token pasting reachable from contract
    macros. Returns a snapshot-path-normalised SHA-256 digest of the preprocessed stream."""
    rc, stdout, stderr = _run_bounded(
        [*cc_cmd, "-dD", "-E", *flags, str(src)],
        timeout=60, deadline=deadline, label=f"{rel}: preprocess (-dD -E)",
    )
    if rc:
        raise ContractError(f"{rel}: preprocess (-dD -E) failed: {stderr.strip()}")
    src_resolved = str(src.resolve())
    snap_resolved = str(snap.resolve())
    snap_prefix = snap_resolved.rstrip("/") + "/"
    codepoints_resolved = str((snap / INPUTS["codepoints"]).resolve())
    cutoff_line = _first_consumer_line(src, rel, consumer_funcs)
    watched = {
        str((snap / INPUTS[k]).resolve())
        for k in ("icon_header", "icon_store", "codepoints", "irespack", "cursor_header", "cursor_driver", "mkfs")
    }
    resolved_cache = {}
    cur_file = ""
    cur_line = 0
    past_cutoff = False
    seen = {}
    all_defs = {}
    for line in stdout.splitlines():
        lm = re.match(r'^#\s+(\d+)\s+"([^"]+)"', line)
        if lm:
            cur_line = int(lm.group(1))
            raw_path = lm.group(2)
            cur_file = resolved_cache.get(raw_path)
            if cur_file is None:
                try:
                    cur_file = str(Path(raw_path).resolve())
                except OSError:
                    cur_file = ""
                resolved_cache[raw_path] = cur_file
            if cur_file.startswith(snap_prefix) and cur_file[len(snap_prefix):] in gen_rels:
                raise ContractError(f"{rel}: depends on build-time generated header {raw_path!r}")
            if cur_file == src_resolved and cur_line >= cutoff_line:
                past_cutoff = True
            continue
        if cur_file == src_resolved and cur_line >= cutoff_line:
            past_cutoff = True
        m = re.match(r"^[ \t]*#[ \t]*(define|undef)[ \t]+([^\s(]+)(?:\([^)]*\))?(.*)$", line)
        if m:
            directive, name, body = m.group(1), m.group(2), m.group(3)
            if directive == "define":
                all_defs.setdefault(name, []).append(body)
            allow_codepoints = (cur_file == codepoints_resolved
                                and directive == "define" and name == "FLUENT_ICON_COUNT")
            if past_cutoff and not allow_codepoints:
                raise ContractError(f"{rel}: late #{directive} {name} (from {cur_file or rel}:{cur_line}) appears after consumer code (line {cutoff_line})")
            if cur_file in watched:
                if directive == "undef":
                    raise ContractError(f"{rel}: contract macro {name} is actively #undef'd in the translation unit")
                if re.search(r"\b(?:__LINE__|__COUNTER__)\b", body):
                    raise ContractError(f"{rel}: contract macro {name} uses location-dependent __LINE__/__COUNTER__")
                seen[name] = seen.get(name, 0) + 1
                if seen[name] > 1:
                    raise ContractError(f"{rel}: contract macro {name} is actively redefined in the translation unit")
        cur_line += 1

    # Refuse location-dependent __LINE__/__COUNTER__/__builtin_* and token pasting across ALL
    # historical #define bodies in the transitive macro closure reachable from any contract macro
    # (including helpers saved/restored via #pragma push_macro / pop_macro).
    visited = set()
    stack = [m for m in _CONTRACT_MACROS if m in all_defs]
    while stack:
        cur_m = stack.pop()
        if cur_m in visited:
            continue
        visited.add(cur_m)
        for body in all_defs.get(cur_m, ()):
            if (not body.isascii() or "$" in body or "\\u" in body or "\\U" in body):
                raise ContractError(
                    f"{rel}: contract macro dependency {cur_m} contains non-ASCII, UCN, or dollar identifier token"
                )
            if ("##" in body or "%:%:" in body or "??=??=" in body
                    or re.search(r"\b(?:__LINE__|__COUNTER__|__builtin_\w+)\b", body)):
                raise ContractError(
                    f"{rel}: contract macro dependency {cur_m} uses location-dependent __LINE__/__COUNTER__/__builtin_* or token pasting (##/%:%:)"
                )
            for tok in re.findall(r"\b[A-Za-z_]\w*\b", body):
                if tok in all_defs and tok not in visited:
                    stack.append(tok)

    norm = stdout
    if mirror_root is not None:
        norm = norm.replace(str(mirror_root.resolve()), "<SNAP>").replace(str(mirror_root), "<SNAP>")
    norm = norm.replace(snap_resolved, "<SNAP>").replace(str(snap), "<SNAP>")
    return hashlib.sha256(norm.encode("utf-8")).hexdigest()


def _preprocessed_enum_members(cc_cmd: list, flags: list, header: Path, type_name: str, rel: str,
                               *, deadline: float | None = None) -> list:
    """Run the C preprocessor on `header` and collect the member identifiers of `typedef enum { ... } type_name;`."""
    rc, text, stderr = _run_bounded(
        [*cc_cmd, "-E", "-P", *flags, str(header)],
        timeout=60, deadline=deadline, label=f"{rel}: preprocess",
    )
    if rc:
        raise ContractError(f"{rel}: preprocess failed: {stderr.strip()}")
    end = re.search(r"\}\s*" + re.escape(type_name) + r"\s*;", text)
    start = text.rfind("typedef", 0, end.start()) if end else -1
    brace = text.find("{", start) if start >= 0 else -1
    if not end or start < 0 or not re.fullmatch(r"typedef\s+enum(?:\s+[A-Za-z_]\w*)?\s*", text[start:brace]):
        raise ContractError(f"{rel}: cannot find the enum {type_name} after preprocessing")
    members = []
    for part in text[brace + 1:end.start()].split(","):
        part = part.strip()
        if not part:
            continue
        name = part.partition("=")[0].strip()
        if not re.fullmatch(r"[A-Za-z_]\w*", name):
            raise ContractError(f"{rel}: {type_name}: cannot read preprocessed member {part!r}")
        members.append(name)
    if not members:
        raise ContractError(f"{rel}: enum {type_name} is empty")
    return members


def _dump_sections(objcopy: str, obj_path: Path, section_outs: dict, discard_out: Path,
                   *, deadline: float | None = None) -> dict:
    """Dump all requested ELF sections from obj_path in one llvm-objcopy invocation."""
    args = [objcopy]
    for sec, out_path in section_outs.items():
        args += ["--dump-section", f"{sec}={out_path}"]
    args += [str(obj_path), str(discard_out)]
    rc, _, stderr = _run_bounded(args, timeout=60, deadline=deadline, label=f"llvm-objcopy {obj_path.name}")
    if rc:
        raise ContractError(f"llvm-objcopy {obj_path.name}: {stderr.strip()}")
    return {sec: out_path.read_bytes() for sec, out_path in section_outs.items()}


class _Elf64Object:
    """Minimal ELF64 x86_64 relocatable object reader for resolving pointer tables and data slices."""

    SHT_SYMTAB = 2
    SHT_RELA = 4
    R_X86_64_64 = 1
    R_X86_64_32 = 10
    R_X86_64_32S = 11

    def __init__(self, data: bytes, label: str):
        self.data, self.label = data, label
        if len(data) < 64 or data[:5] != b"\x7fELF\x02" or data[5] != 1:
            raise ContractError(f"{label}: expected little-endian ELF64 object")
        e_shoff, = struct.unpack_from("<Q", data, 40)
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
        self.sections = []
        for idx in range(e_shnum):
            off = e_shoff + idx * e_shentsize
            sh_name, sh_type, _flags, _addr, sh_off, sh_size, sh_link, sh_info, _align, sh_entsize = \
                struct.unpack_from("<IIQQQQIIQQ", data, off)
            sec_data = b"" if sh_type == 8 else data[sh_off:sh_off + sh_size]
            self.sections.append({
                "idx": idx, "name_off": sh_name, "type": sh_type, "off": sh_off,
                "size": sh_size, "link": sh_link, "info": sh_info, "entsize": sh_entsize,
                "data": sec_data,
            })
        shstr = self.sections[e_shstrndx]["data"]
        for s in self.sections:
            end = shstr.find(b"\0", s["name_off"])
            s["name"] = shstr[s["name_off"]:end].decode("utf-8", errors="replace")
        self.by_name = {s["name"]: s for s in self.sections}
        self.syms = []
        symsec = next((s for s in self.sections if s["type"] == self.SHT_SYMTAB), None)
        if not symsec:
            raise ContractError(f"{label}: ELF object has no symbol table")
        entsize = symsec["entsize"] or 24
        for off in range(0, len(symsec["data"]), entsize):
            _st_name, _st_info, _st_other, st_shndx, st_value, st_size = \
                struct.unpack_from("<IBBHQQ", symsec["data"], off)
            self.syms.append((st_shndx, st_value, st_size))
        self.relas = {}
        for s in self.sections:
            if s["type"] == self.SHT_RELA:
                target = s["info"]
                table = self.relas.setdefault(target, {})
                ents = s["entsize"] or 24
                for off in range(0, len(s["data"]), ents):
                    r_off, r_info, r_addend = struct.unpack_from("<QQq", s["data"], off)
                    r_sym = r_info >> 32
                    r_type = r_info & 0xFFFFFFFF
                    table[r_off] = (r_sym, r_type, r_addend)

    def _resolve_ptr(self, sec_idx: int, slot_off: int):
        rel = self.relas.get(sec_idx, {}).get(slot_off)
        sec_data = self.sections[sec_idx]["data"]
        if rel is None:
            if slot_off + 8 > len(sec_data):
                raise ContractError(f"{self.label}: pointer slot {slot_off} out of bounds")
            raw, = struct.unpack_from("<Q", sec_data, slot_off)
            if raw == 0:
                return None
            raise ContractError(f"{self.label}: non-zero unrelocated pointer 0x{raw:x} at offset {slot_off}")
        r_sym, r_type, r_addend = rel
        if r_type not in (self.R_X86_64_64, self.R_X86_64_32, self.R_X86_64_32S):
            raise ContractError(f"{self.label}: unsupported relocation type {r_type} at offset {slot_off}")
        st_shndx, st_value, _st_size = self.syms[r_sym]
        if st_shndx == 0 or st_shndx >= len(self.sections):
            raise ContractError(f"{self.label}: relocation targets non-section symbol (shndx={st_shndx})")
        target_off = st_value + r_addend
        if target_off < 0 or target_off > len(self.sections[st_shndx]["data"]):
            raise ContractError(f"{self.label}: relocation target offset {target_off} out of bounds")
        return st_shndx, target_off

    def read_ptr_table_bytes(self, ptr_index: int, byte_len: int) -> bytes:
        ptrs = self.by_name.get(".brand_contract_ptrs")
        if not ptrs:
            raise ContractError(f"{self.label}: missing .brand_contract_ptrs section")
        target = self._resolve_ptr(ptrs["idx"], ptr_index * 8)
        if target is None:
            raise ContractError(f"{self.label}: NULL table pointer at index {ptr_index}")
        sec_idx, off = target
        data = self.sections[sec_idx]["data"]
        if off + byte_len > len(data):
            raise ContractError(f"{self.label}: table slice [{off}:{off + byte_len}] out of bounds")
        return data[off:off + byte_len]

    def read_ptr_table_strings(self, ptr_index: int, count: int) -> list:
        ptrs = self.by_name.get(".brand_contract_ptrs")
        if not ptrs:
            raise ContractError(f"{self.label}: missing .brand_contract_ptrs section")
        target = self._resolve_ptr(ptrs["idx"], ptr_index * 8)
        if target is None:
            raise ContractError(f"{self.label}: NULL string-table pointer at index {ptr_index}")
        table_sec, table_off = target
        out = []
        for i in range(count):
            entry = self._resolve_ptr(table_sec, table_off + i * 8)
            if entry is None:
                out.append(None)
                continue
            str_sec, str_off = entry
            sdata = self.sections[str_sec]["data"]
            nul = sdata.find(b"\0", str_off)
            if nul < 0:
                raise ContractError(f"{self.label}: unterminated string in table index {ptr_index} slot {i}")
            try:
                out.append(sdata[str_off:nul].decode("utf-8"))
            except UnicodeDecodeError as error:
                raise ContractError(f"{self.label}: non-UTF-8 string at slot {i}: {error.reason}") from None
        return out


_BC_COMMON_PRELUDE = """\
#define BC_OFFSETOF(T, F) ((uint64_t)__builtin_offsetof(T, F))
#define BC_FIELD_SIZE(T, F) ((uint64_t)sizeof(((T *)0)->F))
#define BC_TYPE_IS_BOOL(T) ((uint64_t)(((T)2) == 1 ? 1ULL : 0ULL))
#define BC_TYPE_SIGNED(T) ((uint64_t)(((T)-1) < 0 ? 1ULL : 0ULL))
#define BC_TYPE_MAX(T) _Generic((T)0, \\
    unsigned char: 255ULL, unsigned short: 65535ULL, unsigned int: 4294967295ULL, \\
    unsigned long: 18446744073709551615ULL, unsigned long long: 18446744073709551615ULL, \\
    signed char: 127ULL, short: 32767ULL, int: 2147483647ULL, \\
    long: 9223372036854775807ULL, long long: 9223372036854775807ULL)
#define BC_FIELD_SIGNED(T, F) BC_TYPE_SIGNED(__typeof__(((T *)0)->F))
#define BC_FIELD_IS_BOOL(T, F) BC_TYPE_IS_BOOL(__typeof__(((T *)0)->F))
#define BC_FIELD_MAX(T, F) BC_TYPE_MAX(__typeof__(((T *)0)->F))
#define BC_ARRAY_LEN(A) ((uint64_t)(sizeof(A) / sizeof((A)[0])))
#define BC_CHECK_PAREN(M) \\
    _Static_assert(((0ULL - M) == (0ULL - (M))) && ((2ULL * M) == (2ULL * (M))) && \\
                   ((M * 2ULL) == ((M) * 2ULL)) && ((~M) == (~(M))), \\
                   #M " must be fully parenthesised")
#define BC_WIRE_FIELD(T, F) \\
    BC_OFFSETOF(T, F), BC_FIELD_SIZE(T, F), BC_FIELD_SIGNED(T, F), BC_FIELD_IS_BOOL(T, F), BC_FIELD_MAX(T, F)
#define BC_WIRE_LAYOUT_VALUES \\
    (uint64_t)sizeof(ires_header_t), \\
    BC_WIRE_FIELD(ires_header_t, magic), \\
    BC_WIRE_FIELD(ires_header_t, version), \\
    BC_WIRE_FIELD(ires_header_t, icon_count), \\
    BC_WIRE_FIELD(ires_header_t, size_count), \\
    BC_OFFSETOF(ires_header_t, reserved), BC_FIELD_SIZE(ires_header_t, reserved), \\
    BC_WIRE_FIELD(ires_header_t, file_size), \\
    (uint64_t)sizeof(ires_size_entry_t), \\
    BC_WIRE_FIELD(ires_size_entry_t, data_offset), \\
    BC_WIRE_FIELD(ires_size_entry_t, width), \\
    BC_WIRE_FIELD(ires_size_entry_t, height), \\
    (uint64_t)sizeof(ires_index_entry_t), \\
    BC_WIRE_FIELD(ires_index_entry_t, icon_id), \\
    BC_WIRE_FIELD(ires_index_entry_t, name_offset)
"""


_TU_EXTRACT_CACHE = {}
_COMPILE_DEADLINE_S = 45.0


def _compile_extractors(tree: Tree) -> dict:
    """Compile extractor translation units for icon_store, cursor, irespack and mkfs-ixfs
    using Makefile-owned production compilers/flags, then extract their compiler-evaluated
    values via llvm-objcopy and ELF64 relocation tables. Unchanged TUs are reused in-process
    by (compiler, flags, preprocessed dependency digest, augmented source digest)."""
    deadline = tree.deadline if tree.deadline is not None else (time.monotonic() + _COMPILE_DEADLINE_S)
    with tempfile.TemporaryDirectory(prefix="brand-contract-ext-") as td:
        work = Path(td)
        (work / ".brand_contract_tmp").write_text("", encoding="utf-8")
        snap_t0 = time.monotonic()
        snap = _snapshot_for_compile(tree, work, deadline=deadline)
        snap_elapsed = max(0.0, time.monotonic() - snap_t0) if tree.staged else 0.0
        # Reserve staged snapshot cleanup time immediately so Make discovery, mirroring,
        # and downstream steps all stay within the caller's shared deadline.
        work_deadline = deadline - snap_elapsed
        if time.monotonic() >= work_deadline:
            raise ContractError("brand_contract: extraction deadline exceeded after staged snapshot export")
        env = _makefile_build_env(snap, deadline=work_deadline)
        gen_hdr_rels = [os.path.normpath(p).lstrip("./") for p in shlex.split(env.get("GENERATED_HDRS", "")) if p]
        gen_rels = set(gen_hdr_rels)
        mirror_root = work / "mirror"
        mirror_t0 = time.monotonic()
        _mirror_tree(snap, mirror_root, gen_rels, prune_dir=work, deadline=work_deadline)
        mirror_elapsed = max(0.0, time.monotonic() - mirror_t0)
        # Carry both staged snapshot and mirror teardown reserves through all downstream steps.
        work_deadline = work_deadline - mirror_elapsed
        if time.monotonic() >= work_deadline:
            raise ContractError("brand_contract: extraction deadline exceeded after mirroring snapshot")
        objcopy = _find_tool((env["OBJCOPY"], "llvm-objcopy-19", "llvm-objcopy"), "ELF section extractor", deadline=work_deadline)

        icon_cc, icon_flags = _tu_spec(snap, env, "icon", deadline=work_deadline)
        cur_cc, cur_flags = _tu_spec(snap, env, "cursor", deadline=work_deadline)
        pack_cc, pack_flags = _tu_spec(snap, env, "packer", deadline=work_deadline)
        mkfs_cc, mkfs_flags = _tu_spec(snap, env, "mkfs", deadline=work_deadline)

        icon_mf = _rebase_flags_to_snap(icon_flags, snap, mirror_root)
        cur_mf = _rebase_flags_to_snap(cur_flags, snap, mirror_root)
        pack_mf = _rebase_flags_to_snap(pack_flags, snap, mirror_root)
        mkfs_mf = _rebase_flags_to_snap(mkfs_flags, snap, mirror_root)

        pre_tus = (
            ("icon", icon_cc, icon_mf, INPUTS["icon_store"], ("ires_load", "icon_get_by_name")),
            ("cursor", cur_cc, cur_mf, INPUTS["cursor_driver"], ("xcur_parse", "xcur_load", "cursor_init")),
            ("pack", pack_cc, pack_mf, INPUTS["irespack"], ("find_size_index", "main")),
            ("mkfs", mkfs_cc, mkfs_mf, INPUTS["mkfs"], ()),
        )
        pre_digests = {
            key: _check_macro_redefinitions(
                cc, mf, mirror_root / rel, rel, snap, funcs, gen_rels,
                deadline=work_deadline, mirror_root=mirror_root,
            )
            for key, cc, mf, rel, funcs in pre_tus
        }
        if gen_rels:
            stub = '#error "brand_contract: build-time generated header included"\n'
            created_stubs = []
            try:
                for rel in sorted(gen_rels):
                    dst = mirror_root / rel
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    if not dst.exists() and not dst.is_symlink():
                        dst.write_text(stub, encoding="utf-8")
                        created_stubs.append(dst)
                for key, cc, mf, rel, _ in pre_tus:
                    _check_gen_header_canary(
                        cc, mf, mirror_root / rel, rel, snap, mirror_root,
                        gen_rels, pre_digests[key], deadline=work_deadline,
                    )
            finally:
                for dst in created_stubs:
                    try:
                        dst.unlink()
                    except OSError:
                        pass

        icon_members = _preprocessed_enum_members(
            icon_cc, icon_flags, snap / INPUTS["icon_header"], "system_icon_t", INPUTS["icon_header"], deadline=work_deadline)
        cursor_members = _preprocessed_enum_members(
            cur_cc, cur_flags, snap / INPUTS["cursor_header"], "cursor_shape_t", INPUTS["cursor_header"], deadline=work_deadline)

        icon_enum_init = ", ".join(f"(int64_t)({m})" for m in icon_members)
        cursor_enum_init = ", ".join(f"(int64_t)({m})" for m in cursor_members)

        icon_src = (snap / INPUTS["icon_store"]).read_text(encoding="utf-8")
        pack_src = (snap / INPUTS["irespack"]).read_text(encoding="utf-8")
        cur_src = (snap / INPUTS["cursor_driver"]).read_text(encoding="utf-8")
        mkfs_src = (snap / INPUTS["mkfs"]).read_text(encoding="utf-8")

        wire_specimen = """\
__attribute__((section(".brand_contract_wire"), used))
const struct __attribute__((packed)) {
    ires_header_t hdr;
    ires_size_entry_t sz;
    ires_index_entry_t idx;
} bc_wire_specimen = {
    .hdr = { .magic = 0x11223344u, .version = 0x5566u, .icon_count = 0x7788u, .size_count = 1u, .reserved = {0xAAu, 0xBBu, 0xCCu}, .file_size = 0x12345678u },
    .sz  = { .data_offset = 0x87654321u, .width = 0x1357u, .height = 0x2468u },
    .idx = { .icon_id = 0xCAFEu, .name_offset = 0xBEEFu },
};
"""

        def _loc_checks(macros: tuple) -> str:
            lines = []
            for m in macros:
                lines.append(
                    f"_Static_assert(\n"
                    f"#line 1\n"
                    f"    ((uint64_t)({m})) ==\n"
                    f"#line 100000\n"
                    f"    ((uint64_t)({m})),\n"
                    f'    "{m} is location- or counter-dependent");'
                )
            return "\n".join(lines)

        ext_icon_c = f"""\
{icon_src}
#include "{(snap / INPUTS['icon_header']).resolve()}"
_Static_assert(ICON_TOTAL_COUNT <= 65536, "system_icon_t: ICON_TOTAL_COUNT exceeds bound");
{_BC_COMMON_PRELUDE}
BC_CHECK_PAREN(IRES_MAGIC);
BC_CHECK_PAREN(IRES_VERSION);
BC_CHECK_PAREN(IRES_MAX_SIZES);
BC_CHECK_PAREN(IRES_COLOR_COUNT);
BC_CHECK_PAREN(IRES_MAX_FILE_BYTES);
{_loc_checks(("IRES_MAGIC", "IRES_VERSION", "IRES_MAX_SIZES", "IRES_COLOR_COUNT", "IRES_MAX_FILE_BYTES"))}
_Static_assert(sizeof(icon_codepoints[0]) == sizeof(uint32_t), "icon_codepoints element must be uint32_t");
{wire_specimen}
__attribute__((section(".brand_contract"), used))
const uint64_t bc_vals[] = {{
    (uint64_t)ICON_MONO_COUNT,
    (uint64_t)ICON_COLOR_COUNT,
    (uint64_t)ICON_TOTAL_COUNT,
    (uint64_t)IRES_MAGIC,
    (uint64_t)IRES_VERSION,
    (uint64_t)IRES_MAX_SIZES,
    (uint64_t)IRES_COLOR_COUNT,
    (uint64_t)IRES_MAX_FILE_BYTES,
    BC_ARRAY_LEN(icon_names),
    BC_ARRAY_LEN(icon_codepoints),
    BC_ARRAY_LEN(ires_sizes),
    BC_ARRAY_LEN(ires_icons),
    (uint64_t)(sizeof(((ires_icon_t *)0)->sizes) / sizeof(((ires_icon_t *)0)->sizes[0])),
    BC_TYPE_MAX(__typeof__(ires_sizes[0])),
    BC_TYPE_SIGNED(__typeof__(ires_sizes[0])),
    BC_FIELD_MAX(ires_icon_size_t, width),
    BC_FIELD_SIGNED(ires_icon_size_t, width),
    BC_FIELD_MAX(ires_icon_size_t, height),
    BC_FIELD_SIGNED(ires_icon_size_t, height),
    BC_TYPE_MAX(__typeof__(ires_size_count)),
    BC_TYPE_SIGNED(__typeof__(ires_size_count)),
    BC_WIRE_LAYOUT_VALUES,
}};
__attribute__((section(".brand_contract_enum"), used))
const int64_t bc_enum_vals[] = {{ {icon_enum_init} }};
__attribute__((section(".brand_contract_ptrs"), used))
const void *const bc_ptrs[] = {{ icon_names, icon_codepoints }};
"""

        ext_pack_c = f"""\
{pack_src}
{_BC_COMMON_PRELUDE}
BC_CHECK_PAREN(IRES_MAGIC);
BC_CHECK_PAREN(IRES_VERSION);
BC_CHECK_PAREN(MAX_ICONS);
BC_CHECK_PAREN(MAX_SIZES);
BC_CHECK_PAREN(MAX_NAME_LEN);
BC_CHECK_PAREN(IRES_NAME_TABLE_MAX);
BC_CHECK_PAREN(SIZE_COUNT);
{_loc_checks(("IRES_MAGIC", "IRES_VERSION", "MAX_ICONS", "MAX_SIZES", "MAX_NAME_LEN", "IRES_NAME_TABLE_MAX", "SIZE_COUNT"))}
_Static_assert(sizeof(supported_sizes[0]) == sizeof(uint16_t), "supported_sizes element must be uint16_t");
{wire_specimen}
__attribute__((section(".brand_contract"), used))
const uint64_t bc_vals[] = {{
    (uint64_t)IRES_MAGIC,
    (uint64_t)IRES_VERSION,
    (uint64_t)MAX_ICONS,
    (uint64_t)MAX_SIZES,
    (uint64_t)MAX_NAME_LEN,
    (uint64_t)IRES_NAME_TABLE_MAX,
    (uint64_t)SIZE_COUNT,
    BC_ARRAY_LEN(supported_sizes),
    (uint64_t)sizeof(supported_sizes[0]),
    BC_ARRAY_LEN(accepted_icons),
    (uint64_t)(sizeof(((icon_data_t *)0)->sizes) / sizeof(((icon_data_t *)0)->sizes[0])),
    BC_FIELD_SIZE(icon_data_t, name),
    (uint64_t)(SIZE_COUNT * sizeof(uint16_t)),
    (uint64_t)(SIZE_COUNT * sizeof(ires_size_entry_t)),
    BC_TYPE_SIGNED(__typeof__(supported_sizes[0])),
    BC_TYPE_MAX(__typeof__(supported_sizes[0])),
    BC_TYPE_MAX(__typeof__(((icon_data_t *)0)->sizes[0].width)),
    BC_TYPE_MAX(__typeof__(((icon_data_t *)0)->sizes[0].height)),
    BC_TYPE_MAX(__typeof__(((icon_data_t *)0)->sizes[0].byte_count)),
    BC_TYPE_SIGNED(__typeof__(((icon_data_t *)0)->sizes[0].byte_count)),
    BC_WIRE_LAYOUT_VALUES,
}};
__attribute__((section(".brand_contract_ptrs"), used))
const void *const bc_ptrs[] = {{ supported_sizes, accepted_icons }};
"""

        ext_cur_c = f"""\
{cur_src}
#include "{(snap / INPUTS['cursor_header']).resolve()}"
_Static_assert(CURSOR_COUNT <= 1024, "cursor_shape_t: CURSOR_COUNT exceeds bound");
{_BC_COMMON_PRELUDE}
BC_CHECK_PAREN(CURSOR_MAX_SIZE);
BC_CHECK_PAREN(XCUR_MAGIC);
BC_CHECK_PAREN(XCUR_IMAGE_TYPE);
BC_CHECK_PAREN(XCUR_TARGET_SIZE);
BC_CHECK_PAREN(XCUR_MAX_FILE);
BC_CHECK_PAREN(XCUR_DIST_CUTOFF);
{_loc_checks(("CURSOR_MAX_SIZE", "XCUR_MAGIC", "XCUR_IMAGE_TYPE", "XCUR_TARGET_SIZE", "XCUR_MAX_FILE", "XCUR_DIST_CUTOFF"))}
__attribute__((section(".brand_contract"), used))
const uint64_t bc_vals[] = {{
    (uint64_t)CURSOR_COUNT,
    (uint64_t)CURSOR_MAX_SIZE,
    (uint64_t)XCUR_MAGIC,
    (uint64_t)XCUR_IMAGE_TYPE,
    (uint64_t)XCUR_TARGET_SIZE,
    (uint64_t)XCUR_MAX_FILE,
    BC_ARRAY_LEN(cursor_filenames),
    BC_ARRAY_LEN(saved_under),
    (uint64_t)(uint32_t)(XCUR_DIST_CUTOFF),
}};
__attribute__((section(".brand_contract_enum"), used))
const int64_t bc_enum_vals[] = {{ {cursor_enum_init} }};
__attribute__((section(".brand_contract_ptrs"), used))
const void *const bc_ptrs[] = {{ cursor_filenames }};
"""

        ext_mkfs_c = f"""\
{mkfs_src}
{_BC_COMMON_PRELUDE}
BC_CHECK_PAREN(IXFS_MAX_NAME);
{_loc_checks(("IXFS_MAX_NAME",))}
__attribute__((section(".brand_contract"), used))
const uint64_t bc_vals[] = {{
    (uint64_t)IXFS_MAX_NAME,
    BC_FIELD_SIZE(struct ixfs_dir_entry, d_name),
}};
"""

        specs = [
            ("icon", INPUTS["icon_store"], ext_icon_c, icon_cc, icon_flags),
            ("pack", INPUTS["irespack"], ext_pack_c, pack_cc, pack_flags),
            ("cursor", INPUTS["cursor_driver"], ext_cur_c, cur_cc, cur_flags),
            ("mkfs", INPUTS["mkfs"], ext_mkfs_c, mkfs_cc, mkfs_flags),
        ]
        snap_s = str(snap)
        snap_r = str(snap.resolve())
        result = {}
        cache_keys = {}
        to_compile = []
        for key, rel, src, cc_cmd, flags in specs:
            norm_flags = tuple(f.replace(snap_r, "<SNAP>").replace(snap_s, "<SNAP>") for f in flags)
            norm_src = src.replace(snap_r, "<SNAP>").replace(snap_s, "<SNAP>")
            ck = (key, tuple(cc_cmd), norm_flags, pre_digests[key], hashlib.sha256(norm_src.encode("utf-8")).hexdigest())
            cache_keys[key] = ck
            cached = _TU_EXTRACT_CACHE.get(ck)
            if cached is not None:
                result[key] = copy.deepcopy(cached)
            else:
                to_compile.append((key, rel, src, cc_cmd, flags))

        objs = {}
        if to_compile:
            procs = []
            reaped = False
            try:
                for key, rel, src, cc_cmd, flags in to_compile:
                    if work_deadline - time.monotonic() <= 0:
                        raise ContractError("brand_contract: extraction deadline exceeded before compiling extractor TUs")
                    cpath = mirror_root / rel
                    cpath.parent.mkdir(parents=True, exist_ok=True)
                    if cpath.is_symlink() or cpath.exists():
                        cpath.unlink()
                    opath = work / f"ext_{key}.o"
                    cpath.write_text(src, encoding="utf-8")
                    tu_flags = _rebase_flags_to_snap(flags, snap, mirror_root)
                    if work_deadline - time.monotonic() <= 0:
                        raise ContractError("brand_contract: extraction deadline exceeded before launching extractor TU")
                    proc = _spawn_supervised(
                        [*cc_cmd, *tu_flags, "-c", rel, "-o", str(opath)],
                        cwd=str(mirror_root), deadline=work_deadline,
                    )
                    procs.append((key, rel, opath, proc))
                    if work_deadline - time.monotonic() <= 0:
                        raise ContractError("brand_contract: extraction deadline exceeded while launching extractor TUs")

                def _wait_one(item):
                    key, rel, opath, proc = item
                    rem_total = max(0.0, work_deadline - time.monotonic())
                    reap_reserve = min(_REAP_BUDGET_S, rem_total * 0.25)
                    rem = max(0.0, rem_total - reap_reserve)
                    try:
                        _, stderr = proc.communicate(timeout=rem)
                    except subprocess.TimeoutExpired:
                        return key, rel, opath, None, "timeout"
                    return key, rel, opath, proc.returncode, stderr

                with concurrent.futures.ThreadPoolExecutor(max_workers=len(procs)) as pool:
                    try:
                        futs = [pool.submit(_wait_one, item) for item in procs]
                        for fut in concurrent.futures.as_completed(futs):
                            key, rel, opath, rc, stderr = fut.result()
                            if rc is None:
                                raise ContractError(f"{rel}: compiler timed out compiling extractor TU")
                            if rc != 0:
                                raise ContractError(f"{rel}: compiler refused extractor TU:\n{stderr.strip()}")
                            objs[key] = opath
                    except BaseException:
                        _reap_process_trees([p for _, _, _, p in procs], deadline=work_deadline)
                        reaped = True
                        raise
            finally:
                if not reaped:
                    _reap_process_trees([p for _, _, _, p in procs], deadline=work_deadline)

        def unpack_u64s(key: str, raw: bytes) -> tuple:
            if len(raw) % 8 != 0:
                raise ContractError(f"{key}: .brand_contract size {len(raw)} is not a multiple of 8")
            return struct.unpack(f"<{len(raw) // 8}Q", raw)

        def unpack_i64s(key: str, raw: bytes) -> tuple:
            if len(raw) % 8 != 0:
                raise ContractError(f"{key}: .brand_contract_enum size {len(raw)} is not a multiple of 8")
            return struct.unpack(f"<{len(raw) // 8}q", raw)

        if "icon" in objs:
            secs = _dump_sections(objcopy, objs["icon"], {
                ".brand_contract": work / "icon.vals",
                ".brand_contract_enum": work / "icon.enum",
                ".brand_contract_wire": work / "icon.wire",
            }, work / "icon.discard.o", deadline=work_deadline)
            iv = unpack_u64s("icon", secs[".brand_contract"])
            icon_elf = _Elf64Object(objs["icon"].read_bytes(), INPUTS["icon_store"])
            icon_names_len, icon_cp_len = iv[8], iv[9]
            icon_names = icon_elf.read_ptr_table_strings(0, icon_names_len)
            cp_bytes = icon_elf.read_ptr_table_bytes(1, icon_cp_len * 4)
            icon_codepoints = list(struct.unpack(f"<{icon_cp_len}I", cp_bytes))
            result["icon"] = {
                "enum": list(zip(icon_members, unpack_i64s("icon", secs[".brand_contract_enum"]))),
                "mono": iv[0], "color": iv[1], "total": iv[2],
                "ires_magic": iv[3], "ires_version": iv[4],
                "ires_max_sizes": iv[5], "ires_color_count": iv[6], "ires_bytes": iv[7],
                "icon_names": icon_names, "icon_codepoints": icon_codepoints,
                "ires_sizes_len": iv[10], "ires_icons_len": iv[11], "ires_icon_sizes_len": iv[12],
                "ires_sizes_elem_max": iv[13], "ires_sizes_elem_signed": iv[14],
                "icon_size_w_max": iv[15], "icon_size_w_signed": iv[16],
                "icon_size_h_max": iv[17], "icon_size_h_signed": iv[18],
                "ires_size_count_max": iv[19], "ires_size_count_signed": iv[20],
                "wire_layout": iv[21:], "wire_specimen": secs[".brand_contract_wire"],
            }
            _TU_EXTRACT_CACHE[cache_keys["icon"]] = copy.deepcopy(result["icon"])

        if "pack" in objs:
            secs = _dump_sections(objcopy, objs["pack"], {
                ".brand_contract": work / "pack.vals",
                ".brand_contract_wire": work / "pack.wire",
            }, work / "pack.discard.o", deadline=work_deadline)
            pv = unpack_u64s("pack", secs[".brand_contract"])
            pack_elf = _Elf64Object(objs["pack"].read_bytes(), INPUTS["irespack"])
            sup_len, sup_elem_sz, acc_len = pv[7], pv[8], pv[9]
            sup_bytes = pack_elf.read_ptr_table_bytes(0, sup_len * sup_elem_sz)
            supported_sizes = list(struct.unpack(f"<{sup_len}H", sup_bytes))
            accepted_icons = pack_elf.read_ptr_table_strings(1, acc_len)
            result["pack"] = {
                "ires_magic": pv[0], "ires_version": pv[1],
                "max_icons": pv[2], "max_sizes": pv[3], "max_name_len": pv[4],
                "name_table": pv[5], "size_count": pv[6],
                "supported_sizes": supported_sizes, "size_elem_bytes": pv[8],
                "accepted_icons": accepted_icons,
                "icon_data_sizes_len": pv[10], "icon_data_name_len": pv[11],
                "size_table_bytes": pv[12], "per_icon_sizes_bytes": pv[13],
                "size_elem_signed": pv[14], "size_elem_max": pv[15],
                "icon_data_w_max": pv[16], "icon_data_h_max": pv[17],
                "icon_data_bytes_max": pv[18], "icon_data_bytes_signed": pv[19],
                "wire_layout": pv[20:], "wire_specimen": secs[".brand_contract_wire"],
            }
            _TU_EXTRACT_CACHE[cache_keys["pack"]] = copy.deepcopy(result["pack"])

        if "cursor" in objs:
            secs = _dump_sections(objcopy, objs["cursor"], {
                ".brand_contract": work / "cursor.vals",
                ".brand_contract_enum": work / "cursor.enum",
            }, work / "cursor.discard.o", deadline=work_deadline)
            cv = unpack_u64s("cursor", secs[".brand_contract"])
            cur_elf = _Elf64Object(objs["cursor"].read_bytes(), INPUTS["cursor_driver"])
            cur_names_len = cv[6]
            cursor_filenames = cur_elf.read_ptr_table_strings(0, cur_names_len)
            result["cursor"] = {
                "enum": list(zip(cursor_members, unpack_i64s("cursor", secs[".brand_contract_enum"]))),
                "count": cv[0], "max_size": cv[1],
                "magic": cv[2], "image_type": cv[3], "target_size": cv[4], "max_file": cv[5],
                "filenames": cursor_filenames,
                "saved_under_len": cv[7],
                "dist_cutoff": cv[8],
            }
            _TU_EXTRACT_CACHE[cache_keys["cursor"]] = copy.deepcopy(result["cursor"])

        if "mkfs" in objs:
            secs = _dump_sections(objcopy, objs["mkfs"], {
                ".brand_contract": work / "mkfs.vals",
            }, work / "mkfs.discard.o", deadline=work_deadline)
            mv = unpack_u64s("mkfs", secs[".brand_contract"])
            result["mkfs"] = {
                "ixfs_max_name": mv[0], "d_name_len": mv[1],
            }
            _TU_EXTRACT_CACHE[cache_keys["mkfs"]] = copy.deepcopy(result["mkfs"])

        return result


def check_make_variables(make: str) -> None:
    for var in MAKE_VARIABLES:
        hits = list(re.finditer(r"^(?!\t).*\b" + re.escape(var) + r"\s*[:+?!]*=", make, re.M))
        found = [m.group(0) for m in hits]
        depth = 0
        for line in make[:hits[0].start()].splitlines() if hits else []:
            word = line.split(None, 1)[0] if line.strip() and not line.startswith("\t") else ""
            depth += 1 if word in ("ifeq", "ifneq", "ifdef", "ifndef") else -1 if word == "endif" else 0
        if depth:
            raise ContractError(f"Makefile: {var} is assigned inside a Make conditional")
        if len(found) != 1 or not re.fullmatch(re.escape(var) + r"\s*:=", found[0]):
            raise ContractError(f"Makefile: {var} must be assigned exactly once with `:=` (found {found or 'none'})")


def function_body(text: str, name: str, rel: str) -> str:
    """The definition of function `name` (signature through its closing brace) in comment-stripped C."""
    # A definition starts its line with its return type (a call such as `if (name(...) == 0) {` does not).
    found = _find_function_defs(text, name)
    if len(found) != 1:
        raise ContractError(f"{rel}: expected one definition of {name}(), found {len(found)}")
    line_start, i = found[0]
    depth = 0
    while i < len(text):
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < len(text) and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            continue
        depth += {"{": 1, "}": -1}.get(c, 0)
        if depth == 0:
            return text[line_start:i + 1]
        i += 1
    raise ContractError(f"{rel}: {name}() has no closing brace")


def check_pins(tree: "Tree") -> dict:
    """{(file, function): body} after every behaviour pin matched."""
    bodies = {}
    for (rel, name), want in sorted(BEHAVIOUR_PINS.items()):
        text = strip_c_comments(tree.read_text(rel))
        body = function_body(text, name, rel)
        if in_conditional(text, text.index(body)):
            raise ContractError(f"{rel}: {name}() sits inside a conditional block")
        have = hashlib.sha256(" ".join(body.split()).encode()).hexdigest()
        if have != want:
            raise ContractError(f"{rel}: {name}() changed; re-derive what the contract publishes from it "
                                f"(scripts/brand_contract.py) and update its BEHAVIOUR_PINS digest to {have}")
        bodies[(rel, name)] = body
    return bodies


def in_conditional(text: str, pos: int) -> bool:
    depth = 0
    for m in re.finditer(r"^[ \t]*#[ \t]*(ifdef|ifndef|if|endif)\b", text[:pos], re.M):
        depth += -1 if m.group(1) == "endif" else 1
    return depth > 0


def decode_literal(literal: str, where: str) -> str:
    """A C string literal whose only escape is a doubled backslash; any other escape is refused
    so the published spelling is the one the compiled code uses."""
    body, out, i = literal[1:-1], [], 0
    while i < len(body):
        if body[i] == "\\":
            if body[i + 1:i + 2] != "\\":
                raise ContractError(f"{where}: escape {body[i:i + 2]!r} in {literal[:40]!r}; only \\\\ is allowed")
            out.append("\\")
            i += 2
            continue
        out.append(body[i])
        i += 1
    return "".join(out)


def first_gap(slots) -> int:
    """The smallest non-negative integer missing from a set of unique non-negative slots (no range built)."""
    for expected, value in enumerate(sorted(slots)):
        if value != expected:
            return expected
    return len(slots)


# ---------------------------------------------------------------- the generator

def _icon_inputs(ext: dict) -> dict:
    enum_pairs = ext["enum"]
    enum = dict(enum_pairs)
    for key in ("ICON_MONO_COUNT", "ICON_COLOR_COUNT", "ICON_TOTAL_COUNT"):
        if key not in enum:
            raise ContractError(f"{INPUTS['icon_header']}: system_icon_t has no {key}")
    mono, total = ext["mono"], ext["total"]
    if ext["color"] != total or ext["ires_color_count"] != (ext["color"] - mono):
        raise ContractError(f"{INPUTS['icon_store']}: IRES_COLOR_COUNT must equal (ICON_COLOR_COUNT - ICON_MONO_COUNT) "
                            f"and ICON_TOTAL_COUNT must equal ICON_COLOR_COUNT, so every colour slot loads")
    if ext["ires_sizes_len"] != ext["ires_max_sizes"]:
        raise ContractError(f"{INPUTS['icon_store']}: ires_sizes[] holds {ext['ires_sizes_len']} slots "
                            f"but IRES_MAX_SIZES is {ext['ires_max_sizes']}")
    if ext["ires_icon_sizes_len"] != ext["ires_max_sizes"]:
        raise ContractError(f"{INPUTS['icon_store']}: ires_icon_t.sizes[] holds {ext['ires_icon_sizes_len']} slots "
                            f"but IRES_MAX_SIZES is {ext['ires_max_sizes']}")
    if ext["ires_icons_len"] != ext["ires_color_count"]:
        raise ContractError(f"{INPUTS['icon_store']}: ires_icons[] holds {ext['ires_icons_len']} slots "
                            f"but IRES_COLOR_COUNT is {ext['ires_color_count']}")
    slot_member = {}
    for member, value in enum_pairs:
        if member.endswith("_COUNT"):
            continue
        if value in slot_member or not 0 <= value < total:
            raise ContractError(f"{INPUTS['icon_header']}: {member} = {value} "
                                f"{'shares a slot with ' + slot_member[value] if value in slot_member else 'is outside the table'}")
        slot_member[value] = member
    if len(slot_member) != total:
        raise ContractError(f"{INPUTS['icon_header']}: system_icon_t leaves slot(s) "
                            f"[{first_gap(slot_member)}] (and possibly more) without a member")
    names = ext["icon_names"]
    for slot in range(total):
        if slot >= len(names) or not names[slot]:
            raise ContractError(f"{INPUTS['icon_store']}: icon_names[] has no name for "
                                f"{slot_member.get(slot, f'slot {slot}')} (a zero-filled slot the IRES loader would dereference)")
    if len(names) > total:
        raise ContractError(f"{INPUTS['icon_store']}: icon_names[] has {len(names)} names for {total} slots")
    for half, lo, hi in (("glyph", 0, mono), ("colour", mono, total)):
        seen = {}
        for slot in range(lo, hi):
            if names[slot] in seen:
                raise ContractError(f"{INPUTS['icon_store']}: {names[slot]!r} names both "
                                    f"{slot_member.get(seen[names[slot]])} and {slot_member.get(slot)} in the {half} half")
            seen[names[slot]] = slot
    cps = ext["icon_codepoints"]
    if len(cps) != mono:
        raise ContractError(f"{INPUTS['codepoints']}: icon_codepoints[] holds {len(cps)} codepoints for {mono} glyph slots")
    for slot in range(mono):
        if cps[slot] == 0:
            raise ContractError(f"{INPUTS['codepoints']}: icon_codepoints[] has no codepoint for "
                                f"{slot_member.get(slot, f'slot {slot}')}")
    if ext["ires_sizes_elem_signed"] or ext["icon_size_w_signed"] or ext["icon_size_h_signed"] or ext["ires_size_count_signed"]:
        raise ContractError(f"{INPUTS['icon_store']}: loader icon size storage must be unsigned")
    loader_size_max = min(ext["ires_sizes_elem_max"], ext["icon_size_w_max"], ext["icon_size_h_max"])
    return {"names": names, "mono": mono, "total": total, "ires_max_sizes": ext["ires_max_sizes"],
            "ires_bytes": ext["ires_bytes"], "loader_size_max": loader_size_max,
            "loader_size_count_max": ext["ires_size_count_max"]}


def _packer_inputs(pack: dict, icon: dict) -> dict:
    rel = INPUTS["irespack"]
    if pack["wire_layout"] != icon["wire_layout"]:
        slices = (("ires_header_t", 0, 28), ("ires_size_entry_t", 28, 44), ("ires_index_entry_t", 44, 55))
        diff = [name for name, lo, hi in slices if pack["wire_layout"][lo:hi] != icon["wire_layout"][lo:hi]]
        which = ", ".join(diff) or "IRES wire structs"
        raise ContractError(f"{rel} and {INPUTS['icon_store']} define {which} differently: "
                            f"the loader would misread the archive")
    if pack["wire_specimen"] != icon["wire_specimen"]:
        raise ContractError(f"{rel} and {INPUTS['icon_store']} serialize IRES wire structs with incompatible byte order")
    if not pack["wire_specimen"].startswith(struct.pack("<IH", 0x11223344, 0x5566)):
        raise ContractError(f"{rel}: IRES wire header must serialize little-endian")
    sizes = pack["supported_sizes"]
    if pack["size_count"] != len(sizes):
        raise ContractError(f"{rel}: SIZE_COUNT ({pack['size_count']}) must equal the length of supported_sizes[] ({len(sizes)})")
    if pack["size_elem_signed"]:
        raise ContractError(f"{rel}: supported_sizes[] elements must be unsigned")
    if pack["icon_data_bytes_signed"]:
        raise ContractError(f"{rel}: icon_data_t.sizes[].byte_count must be unsigned")
    layout = pack["wire_layout"]
    hdr_bytes = layout[0]
    magic_signed, magic_bool, magic_max = layout[3], layout[4], layout[5]
    version_signed, version_bool, version_max = layout[8], layout[9], layout[10]
    icon_count_signed, icon_count_bool, icon_count_max = layout[13], layout[14], layout[15]
    size_count_signed, size_count_bool, size_count_max = layout[18], layout[19], layout[20]
    file_size_signed, file_size_bool, file_size_max = layout[25], layout[26], layout[27]
    size_entry_bytes = layout[28]
    data_offset_signed, data_offset_bool, data_offset_max = layout[31], layout[32], layout[33]
    width_signed, width_bool, width_max = layout[36], layout[37], layout[38]
    height_signed, height_bool, height_max = layout[41], layout[42], layout[43]
    index_entry_bytes = layout[44]
    icon_id_signed, icon_id_bool, icon_id_max = layout[47], layout[48], layout[49]
    name_offset_signed, name_offset_bool, name_offset_max = layout[52], layout[53], layout[54]
    if any((magic_signed, version_signed, icon_count_signed, size_count_signed, file_size_signed,
            data_offset_signed, width_signed, height_signed, icon_id_signed, name_offset_signed)):
        raise ContractError(f"{rel}: IRES wire struct fields must be unsigned")
    if any((magic_bool, version_bool, icon_count_bool, size_count_bool, file_size_bool,
            data_offset_bool, width_bool, height_bool, icon_id_bool, name_offset_bool)):
        raise ContractError(f"{rel}: IRES wire struct fields must be fixed-width integers, not _Bool")
    if pack["size_table_bytes"] != pack["size_count"] * pack["size_elem_bytes"]:
        raise ContractError(f"{rel}: SIZE_COUNT * sizeof(uint16_t) ({pack['size_table_bytes']}) disagrees with "
                            f"SIZE_COUNT ({pack['size_count']}) * {pack['size_elem_bytes']}")
    if pack["per_icon_sizes_bytes"] != pack["size_count"] * size_entry_bytes:
        raise ContractError(f"{rel}: SIZE_COUNT * sizeof(ires_size_entry_t) ({pack['per_icon_sizes_bytes']}) disagrees with "
                            f"SIZE_COUNT ({pack['size_count']}) * {size_entry_bytes}")
    if pack["icon_data_sizes_len"] != pack["max_sizes"]:
        raise ContractError(f"{rel}: icon_data_t.sizes[] holds {pack['icon_data_sizes_len']} slots "
                            f"but MAX_SIZES is {pack['max_sizes']}")
    if pack["icon_data_name_len"] != pack["max_name_len"]:
        raise ContractError(f"{rel}: icon_data_t.name[] is {pack['icon_data_name_len']} bytes "
                            f"but MAX_NAME_LEN is {pack['max_name_len']}")
    raw_accepted = pack["accepted_icons"]
    if not raw_accepted or raw_accepted[-1] is not None or raw_accepted.count(None) != 1:
        raise ContractError(f"{rel}: accepted_icons[] must be string literals ending in exactly one NULL "
                            f"(the packer stops at the first NULL)")
    accepted = raw_accepted[:-1]
    for name, pval, ival, field_max in (
            ("IRES_MAGIC", pack["ires_magic"], icon["ires_magic"], magic_max),
            ("IRES_VERSION", pack["ires_version"], icon["ires_version"], version_max)):
        if pval != ival:
            raise ContractError(f"{rel} and {INPUTS['icon_store']} disagree on {name}: the loader would reject every archive")
        if not 0 <= pval <= field_max:
            raise ContractError(f"{rel}: {name} does not fit its ires_header_t field")
    wire_dim_max = min(width_max, height_max, pack["size_elem_max"], pack["icon_data_w_max"], pack["icon_data_h_max"])
    return {
        "sizes": sizes, "accepted": accepted,
        "max_icons": pack["max_icons"], "max_sizes": pack["max_sizes"],
        "max_name_len": pack["max_name_len"], "name_table": pack["name_table"],
        "wire_sizes": size_count_max,
        "wire_dim_max": wire_dim_max,
        "icon_data_bytes_max": pack["icon_data_bytes_max"],
        "wire_icon_max": min(icon_count_max, icon_id_max),
        "wire_name_offset_max": name_offset_max,
        "wire_file_max": min(file_size_max, data_offset_max),
        "hdr_bytes": hdr_bytes, "size_elem_bytes": pack["size_elem_bytes"],
        "index_entry_bytes": index_entry_bytes, "size_entry_bytes": size_entry_bytes,
    }


def _literal_names(tree: Tree) -> dict:
    """Single-pass O(n) extractor for literal icon_get_by_name("...") calls across LITERAL_ROOTS.
    Tracks conditional depth (#if/#ifdef/#ifndef/#endif), string/char literals, and parenthesis
    frames in one forward traversal so repeated incomplete or complete calls never scale quadratically."""
    found = {}
    for rel in tree.files_containing("icon_get_by_name", LITERAL_ROOTS, (".c", ".h")):
        text = strip_c_comments(tree.read_text(rel))
        n = len(text)
        i = 0
        at_bol = True
        cond_depth = 0
        paren_stack = []
        active_calls = []
        while i < n:
            c = text[i]
            if c == "\n":
                at_bol = True
                i += 1
                continue
            if c in (" ", "\t", "\r", "\f", "\v"):
                i += 1
                continue
            if c in ('"', "'"):
                at_bol = False
                if c == '"' and active_calls:
                    active_calls[-1][2] = True
                quote = c
                i += 1
                while i < n and text[i] != quote:
                    i += 2 if text[i] == "\\" else 1
                i += 1
                continue
            if at_bol and c == "#":
                at_bol = False
                i += 1
                while i < n and text[i] in (" ", "\t", "\f", "\v"):
                    i += 1
                dstart = i
                while i < n and (text[i].isalnum() or text[i] == "_"):
                    i += 1
                directive = text[dstart:i]
                if directive in ("if", "ifdef", "ifndef"):
                    cond_depth += 1
                elif directive == "endif":
                    cond_depth = max(0, cond_depth - 1)
                continue
            at_bol = False
            if c.isalpha() or c == "_":
                istart = i
                while i < n and (text[i].isalnum() or text[i] == "_"):
                    i += 1
                if text[istart:i] == "icon_get_by_name":
                    j = i
                    while j < n and text[j] in (" ", "\t", "\r", "\n", "\f", "\v"):
                        j += 1
                    if j < n and text[j] == "(":
                        frame = [cond_depth > 0, j + 1, False]
                        paren_stack.append(frame)
                        active_calls.append(frame)
                        i = j + 1
                        continue
                continue
            if c == "(":
                paren_stack.append(None)
                i += 1
                continue
            if c == ")":
                if paren_stack:
                    frame = paren_stack.pop()
                    if frame is not None:
                        active_calls.pop()
                        in_cond, arg_start, has_quote = frame
                        if has_quote:
                            arg = text[arg_start:i].strip()
                            if in_cond:
                                raise ContractError(
                                    f"{rel}: icon_get_by_name({arg[:40]}) sits inside a conditional block; "
                                    f"the contract cannot know whether a build requests it"
                                )
                            if not SINGLE_LITERAL.fullmatch(arg):
                                raise ContractError(
                                    f"{rel}: icon_get_by_name({arg[:40]}) must pass exactly one plain string literal"
                                )
                            found.setdefault(decode_literal(arg, f"{rel}: icon_get_by_name"), []).append(rel)
                i += 1
                continue
            i += 1
    return found


def _the_set(tree: Tree) -> dict:
    """{stem: used_for} from the rows of icons.md "The set"."""
    text = tree.read_text(INPUTS["icons_md"])
    m = re.search(r"^## The set\s*$(.*?)^## ", text, re.M | re.S)
    if not m:
        raise ContractError(f"{INPUTS['icons_md']}: no '## The set' table")
    rows = {}
    for line in m.group(1).splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) == 3 and cells[1].startswith("`") and cells[1].endswith(".svg`"):
            rows[cells[1][1:-5]] = cells[2]
    return rows


def _tokens(tree: Tree) -> dict:
    data = tree.read_json(INPUTS["tokens"])
    themes = data["color"]["themes"]
    names = {theme: set(values) for theme, values in themes.items()}
    every = set.union(*names.values())
    for theme in sorted(names):
        missing = sorted(every - names[theme])
        if missing:
            raise ContractError(f"{INPUTS['tokens']}: theme {theme!r} lacks token {missing[0]!r} that another theme defines")

    def svg_order(value: str) -> str:
        value = value.strip()
        if re.fullmatch(r"#[0-9A-Fa-f]{8}", value):
            return "#" + value[3:9].upper() + value[1:3].upper()   # tokens.json is #AARRGGBB; SVG is #RRGGBBAA
        if re.fullmatch(r"#[0-9A-Fa-f]{6}", value):
            return value.upper()
        raise ContractError(f"{INPUTS['tokens']}: cannot read colour {value!r}")

    if data["color"].get("default_theme") not in themes:
        raise ContractError(f"{INPUTS['tokens']}: default_theme {data['color'].get('default_theme')!r} is not a theme")
    values = {name: {theme: svg_order(themes[theme][name]) for theme in sorted(themes)} for name in sorted(every)}
    return {"fallback_theme": data["color"]["default_theme"], "values": values}


def _makefile_list(text: str, var: str) -> list:
    m = re.search(r"^" + re.escape(var) + r"\s*:?=((?:[^\n]*\\\n)*[^\n]*)$", text, re.M)
    if not m:
        raise ContractError(f"Makefile: cannot find {var}")
    return m.group(1).replace("\\\n", " ").split()


def _makefile_value(text: str, var: str) -> str:
    m = re.search(r"^" + re.escape(var) + r"\s*\??:?=[ \t]*(.*)$", text, re.M)
    if not m:
        raise ContractError(f"Makefile: cannot find {var}")
    if not re.fullmatch(r"\S+", m.group(1)):
        # GNU Make keeps trailing whitespace (and every inner space) in the value, so the recipe would
        # see a different path from the one the contract publishes.
        raise ContractError(f"Makefile: {var} must be one word with no trailing whitespace (found {m.group(1)!r})")
    return m.group(1)


GUEST_FORBIDDEN = ("\\", "/", "\0")


def guest_fold(name: str) -> str:
    """The name the guest's IXFS lookup compares: ASCII letters folded to lower case."""
    return "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in name)


def _cursor_inputs(tree: Tree, cur: dict, guest_name_bytes: int, bodies: dict) -> dict:
    make = tree.read_text(INPUTS["makefile"])
    rel = INPUTS["cursor_driver"]
    members = cur["enum"]
    values = dict(members)
    if "CURSOR_COUNT" not in values:
        raise ContractError(f"{INPUTS['cursor_header']}: cursor_shape_t has no CURSOR_COUNT")
    count = cur["count"]
    by_slot = {}
    for member, value in members:
        if member == "CURSOR_COUNT":
            continue
        if not 0 <= value < count or value in by_slot:
            raise ContractError(f"{INPUTS['cursor_header']}: {member} = {value} "
                                f"{'shares a slot with ' + by_slot[value] if value in by_slot else 'is outside 0..CURSOR_COUNT-1'}")
        by_slot[value] = member
    if len(by_slot) != count:
        raise ContractError(f"{INPUTS['cursor_header']}: cursor_shape_t leaves slot(s) "
                            f"[{first_gap(by_slot)}] (and possibly more) without a shape")
    shapes = [by_slot[s] for s in range(count)]
    check_make_variables(make)
    filenames = cur["filenames"]
    if len(filenames) != count:
        raise ContractError(f"{rel}: cursor_filenames[] holds {len(filenames)} entries for {count} cursor shapes")
    guest_dir = _makefile_value(make, "CURSOR_GUEST_DIR")
    sources = _makefile_list(make, "CURSOR_SRCS")
    by_name = {}
    for src in sources:
        name = Path(src).name
        if any(c in name for c in GUEST_FORBIDDEN) or name in (".", "..") or any(ord(c) < 32 for c in name):
            raise ContractError(f"Makefile: cursor {src!r}: {name!r} is not one guest path component")
        if len(name.encode()) > guest_name_bytes:
            raise ContractError(f"Makefile: cursor {src!r}: {len(name.encode())}-byte name exceeds the image's {guest_name_bytes}")
        key = guest_fold(name)
        if key in by_name and by_name[key] != src:
            raise ContractError(f"Makefile: cursors {by_name[key]!r} and {src!r} claim the same guest file {name!r}")
        by_name[key] = src
    prefix = "C:\\" + guest_dir.replace("/", "\\") + "\\"
    out_shapes = []
    for slot, shape in enumerate(shapes):
        path = filenames[slot]
        if not path:
            raise ContractError(f"{rel}: cursor_filenames[] has no file for {shape}")
        name = path[len(prefix):] if path.startswith(prefix) else None
        if not name or "\\" in name:
            raise ContractError(f"{rel}: {shape} opens {path!r} but CURSOR_GUEST_DIR installs to {prefix}")
        if guest_fold(name) not in by_name:
            raise ContractError(f"{rel}: {shape} opens {path!r}, which no CURSOR_SRCS entry installs")
        out_shapes.append({"shape": shape, "name": name, "path": path})
    # The values below are read from the pinned bodies (BEHAVIOUR_PINS), so they cannot drift
    # from what xcur_parse() and cursor_init() do.
    parser = bodies[(rel, "xcur_parse")]
    if not re.search(r"w\s*>\s*CURSOR_MAX_SIZE\s*\|\|\s*h\s*>\s*CURSOR_MAX_SIZE", parser):
        raise ContractError(f"{rel}: selected frame must fit the save-under buffer")
    target = cur["target_size"]
    save = cur["max_size"]
    if cur["saved_under_len"] != save * save:
        raise ContractError(f"{rel}: saved_under[] holds {cur['saved_under_len']} pixels "
                            f"but CURSOR_MAX_SIZE^2 is {save * save}")
    rules = {
        "magic": cur["magic"],
        "image_type": cur["image_type"],
        "target_size": target,
        "selection": "closest_nominal_first",
        "max_nominal": UINT32_MAX,
        "distance_cutoff": cur["dist_cutoff"],
        "max_axis": save,
        "frame_pixels": save * save,
        "save_under": save,
        "read_prefix_bytes": cur["max_file"],
        "all_frames_max_axis": XCUR_ART_MAX_AXIS,
        "all_frames_hotspot_inside": True,
    }
    files = [{"name": Path(src).name, "source": src} for src in sorted(sources, key=lambda s: Path(s).name)]
    return {"guest_dir": guest_dir, "rules": rules, "shapes": out_shapes, "files": files}


def generate(tree: Tree) -> dict:
    """The contract for the tree, after every source-side check (outputs are never read)."""
    if tree.deadline is None:
        tree.deadline = time.monotonic() + _COMPILE_DEADLINE_S
    bodies = check_pins(tree)
    extracted = _compile_extractors(tree)
    icons_in = _icon_inputs(extracted["icon"])
    pack = _packer_inputs(extracted["pack"], extracted["icon"])
    mkfs = extracted["mkfs"]
    if mkfs["d_name_len"] != mkfs["ixfs_max_name"]:
        raise ContractError(f"{INPUTS['mkfs']}: struct ixfs_dir_entry.d_name ({mkfs['d_name_len']}) "
                            f"disagrees with IXFS_MAX_NAME ({mkfs['ixfs_max_name']})")
    guest_name_bytes = mkfs["ixfs_max_name"] - 1
    profile = tree.read_json(INPUTS["profile"])
    check_geometry_costs(profile)
    tokens = _tokens(tree)
    the_set = _the_set(tree)
    literals = _literal_names(tree)

    limits = {
        "ires_sizes": min(pack["max_sizes"], icons_in["ires_max_sizes"], pack["wire_sizes"], icons_in["loader_size_count_max"]),
        "name_bytes": pack["max_name_len"] - 1,
        "pack_icons": min(pack["max_icons"], pack["wire_icon_max"]),
        "name_table": min(pack["name_table"], pack["wire_name_offset_max"] + 1),
        "ires_bytes": min(icons_in["ires_bytes"], pack["wire_file_max"]),
        "guest_name_bytes": guest_name_bytes,
    }
    sizes = pack["sizes"]
    max_dim = min(pack["wire_dim_max"], icons_in["loader_size_max"])
    if not 1 <= len(sizes) <= limits["ires_sizes"]:
        raise ContractError(f"{INPUTS['irespack']}: supported_sizes holds {len(sizes)} sizes; 1 to {limits['ires_sizes']} fit")
    if any(not 1 <= s <= max_dim for s in sizes) or sizes != sorted(set(sizes)):
        raise ContractError(f"{INPUTS['irespack']}: supported_sizes must be unique, ascending and 1 to {max_dim}: {sizes}")
    if any(s * s * 4 > pack["icon_data_bytes_max"] for s in sizes):
        raise ContractError(f"{INPUTS['irespack']}: icon_data_t.sizes[].byte_count (max {pack['icon_data_bytes_max']}) "
                            f"cannot hold pixel payloads for {sizes}")
    accepted = pack["accepted"]
    if len(accepted) > limits["pack_icons"]:
        raise ContractError(f"{INPUTS['irespack']}: {len(accepted)} accepted icons exceed MAX_ICONS ({limits['pack_icons']})")
    names_bytes = sum(len(n.encode()) + 1 for n in accepted)
    if names_bytes > limits["name_table"]:
        raise ContractError(f"{INPUTS['irespack']}: accepted names need {names_bytes} name-table bytes; {limits['name_table']} fit")
    header = (pack["hdr_bytes"] + pack["size_elem_bytes"] * len(sizes)
              + len(accepted) * (pack["index_entry_bytes"] + pack["size_entry_bytes"] * len(sizes)) + names_bytes)
    budget = ((header + 3) & ~3) + len(accepted) * sum(s * s * 4 for s in sizes)
    if budget > limits["ires_bytes"]:
        raise ContractError(f"{INPUTS['irespack']}: a full pack of {len(accepted)} icons at {sizes} is {budget} bytes; "
                            f"the loader accepts {limits['ires_bytes']}")

    names, mono = icons_in["names"], icons_in["mono"]
    glyph, colour = names[:mono], names[mono:icons_in["total"]]
    # Only direct children count: the converter renders resources/icons/src/*.svg and nothing below it.
    svg_files = tree.files(ICON_SRC, (".svg",))
    sources_present = {Path(p).stem for p in svg_files if Path(p).parent.as_posix() == ICON_SRC}
    entries = []
    for name in sorted(set(glyph)):
        srcs = ["kernel_table"] + (["literal"] if name in literals else [])
        entries.append({"name": name, "provider": "glyph", "sources": srcs})
    candidates = set(colour) | set(accepted) | set(the_set) | {n for n in literals if n not in glyph}
    for name in sorted(candidates):
        if len(name.encode()) > limits["name_bytes"]:
            raise ContractError(f"colour icon {name!r} is {len(name.encode())} bytes; the packer keeps {limits['name_bytes']}")
        srcs = [s for s, hit in (("irespack", name in accepted), ("kernel_table", name in colour),
                                 ("literal", name in literals and name not in glyph), ("spec", name in the_set)) if hit]
        first = names.index(name) if name in names else None
        lookup = None if first is None else ("glyph" if first < mono else "colour")
        missing = [m for m, hit in (("irespack", name in accepted), ("kernel_table", name in colour)) if not hit]
        if name in colour and lookup != "colour":
            missing.append("lookup")
        required = name in colour or name in accepted
        if required and name not in sources_present:
            raise ContractError(f"{ICON_SRC}: required colour icon {name!r} has no source {name}.svg")
        entries.append({"name": name, "provider": "colour", "sources": sorted(srcs), "used_for": the_set.get(name),
                        "lookup": lookup, "required": required, "wired": not missing, "missing": missing})

    cursors = _cursor_inputs(tree, extracted["cursor"], guest_name_bytes, bodies)
    contract = {"schema": SCHEMA, "profile": profile, "tokens": tokens, "sizes": sizes, "limits": limits,
                "icons": entries, "cursors": cursors}
    tree.prefetch([*svg_files, *(f["source"] for f in cursors["files"])])
    for rel in svg_files:
        try:
            # The OS converter hands these bytes straight to rsvg-convert, so they keep literal colours
            # until it resolves tokens; the published profile still admits tokens for Impossible Brand.
            validate_svg(tree.read_text(rel), contract, literal_colours=True)
        except ContractError as error:
            raise ContractError(f"{rel}: {error}") from None
    for f in cursors["files"]:
        try:
            validate_xcursor(tree.read_bytes(f["source"]), cursors["rules"])
        except ContractError as error:
            raise ContractError(f"{f['source']}: {error}") from None
    return contract


def dumps(contract: dict) -> str:
    return json.dumps(contract, indent=1, sort_keys=True, ensure_ascii=False) + "\n"


def first_difference(a, b, path="$"):
    if type(a) is not type(b):
        return path
    if isinstance(a, dict):
        for key in sorted(set(a) | set(b)):
            if key not in a or key not in b:
                return f"{path}.{key}"
            found = first_difference(a[key], b[key], f"{path}.{key}")
            if found:
                return found
        return None
    if isinstance(a, list):
        for i, (x, y) in enumerate(zip(a, b)):
            found = first_difference(x, y, f"{path}[{i}]")
            if found:
                return found
        return None if len(a) == len(b) else f"{path}[{min(len(a), len(b))}]"
    return None if a == b else path


# ---------------------------------------------------------------- SVG validation

SVG_NS = "{http://www.w3.org/2000/svg}"
XLINK_HREF = "{http://www.w3.org/1999/xlink}href"
PREDEFINED_ENTITIES = {"amp", "lt", "gt", "quot", "apos"}
HEX = re.compile(r"#(?:[0-9A-Fa-f]{3}|[0-9A-Fa-f]{6}|[0-9A-Fa-f]{8})")
TOKEN = re.compile(r"var\(--([A-Za-z0-9_]+)\)")
LOCAL_URL = re.compile(r"url\(#([^)\s]+)\)")
NUMBER = re.compile(r"[-+]?(?:[0-9]+\.?[0-9]*|\.[0-9]+)(?:[eE][-+]?[0-9]+)?")
PATH_ARGS = {"m": 2, "l": 2, "h": 1, "v": 1, "c": 6, "s": 4, "q": 4, "t": 2, "a": 7, "z": 0}


def _check_prolog(text: str) -> None:
    text = strip_comments(text)          # comment text is not markup
    head = text[:text.find("<svg")] if "<svg" in text else text
    declaration = re.match(r"\s*<\?xml\s([^?]*)\?>", head.lstrip("\ufeff"))
    if declaration:
        encoding = re.search(r"""\bencoding\s*=\s*["']([^"']*)["']""", declaration.group(1))
        if encoding and encoding.group(1).lower() not in ("utf-8", "utf8"):
            raise ContractError(f"prolog: encoding {encoding.group(1)!r} declared; system icons are UTF-8")
    rest = re.sub(r"^\s*<\?xml\s[^?]*\?>", "", head.lstrip("\ufeff"))
    if re.search(r"<[^\s>/!?<]*:", strip_comments(text)):     # `<` excluded: each attempt ends at the next `<`
        raise ContractError("namespace prefixes on elements are outside the profile")
    if "<![CDATA[" in strip_comments(text):
        raise ContractError("CDATA sections are outside the profile")
    if "<?" in rest or "<!DOCTYPE" in text or "<!ENTITY" in text:
        raise ContractError("prolog: only an XML declaration may precede <svg> (no processing instruction, DOCTYPE or entity)")
    if re.search(r"<\?", text[text.find("<svg"):] if "<svg" in text else ""):
        raise ContractError("prolog: processing instruction inside the document")
    for ref in re.findall(r"&([A-Za-z_][\w.-]*);", text):
        if ref not in PREDEFINED_ENTITIES:
            raise ContractError(f"entity reference &{ref}; is outside the profile")


def path_commands(d: str) -> int:
    """Decoded drawing commands of path data, each implicit repetition counted.

    One left-to-right pass (linear time): a command letter, then its numbers; a comma is allowed
    only between two numbers; the data starts with a moveto; arc flags are single 0 or 1."""
    i, n, count, cmd, args, last = 0, len(d), 0, None, 0, None

    def close():
        nonlocal count
        if cmd is None:
            return
        need = PATH_ARGS[cmd.lower()]
        if need and (args == 0 or args % need):
            raise ContractError(f"path data: {cmd} with {args} numbers")
        count += 1 if need == 0 else args // need

    while True:
        while i < n and d[i] in " \t\r\n":
            i += 1
        if i >= n:
            break
        c = d[i]
        if c == ",":
            if last != "num":
                raise ContractError("path data: a comma must follow a number")
            last, i = "comma", i + 1
            continue
        if c.isalpha():
            if last == "comma":
                raise ContractError("path data: a comma before a command letter")
            if c.lower() not in PATH_ARGS:
                raise ContractError(f"path data: unknown command {c!r}")
            if cmd is None and c not in "Mm":
                raise ContractError("path data must start with a moveto (M or m)")
            close()
            cmd, args, last, i = c, 0, "cmd", i + 1
            continue
        if cmd is None:
            raise ContractError("path data starts with a number")
        if PATH_ARGS[cmd.lower()] == 0:
            raise ContractError("path data: numbers after Z")
        if cmd.lower() == "a" and args % 7 in (3, 4):
            if c not in "01":
                raise ContractError("path data: arc flag must be 0 or 1")
            args, last, i = args + 1, "num", i + 1
            continue
        m = NUMBER.match(d, i)
        if not m:
            raise ContractError(f"path data: unexpected {c!r}")
        args, last, i = args + 1, "num", m.end()
    if last == "comma":
        raise ContractError("path data: a trailing comma")
    close()
    return count


def scan_points(points: str, tag: str) -> int:
    """The coordinate count of a points list, read in one linear pass (comma only between numbers)."""
    i, n, count, last = 0, len(points), 0, None
    while True:
        spaced = False
        while i < n and points[i] in " \t\r\n":
            i, spaced = i + 1, True
        if i >= n:
            break
        if points[i] == ",":
            if last != "num":
                raise ContractError(f"{tag}: points must be numbers separated by spaces or commas")
            last, i = "comma", i + 1
            continue
        m = NUMBER.match(points, i)
        if not m or (last == "num" and not spaced):
            raise ContractError(f"{tag}: points must be numbers separated by spaces or commas")
        count, last, i = count + 1, "num", m.end()
    if last == "comma" or count % 2:
        raise ContractError(f"{tag}: points must hold coordinate pairs, with no trailing comma")
    return count


GEOMETRY_FORMULAS = {"path": "decoded commands, each implicit repetition counted", "polyline": "points",
                     "polygon": "points + 1"}


def check_geometry_costs(profile: dict) -> None:
    costs = profile["geometry_cost"]
    for tag, formula in GEOMETRY_FORMULAS.items():
        if costs.get(tag) != formula:
            raise ContractError(f"{INPUTS['profile']}: geometry_cost.{tag} must be {formula!r}, which validate_svg implements")
    for tag in ("line", "rect", "rect_rounded", "circle", "ellipse"):
        if type(costs.get(tag)) is not int or costs[tag] < 1:
            raise ContractError(f"{INPUTS['profile']}: geometry_cost.{tag} must be a positive integer")


def _geometry_cost(tag: str, el, costs: dict) -> int:
    if tag == "path":
        return path_commands(el.get("d", ""))
    if tag in ("polyline", "polygon"):
        return scan_points(el.get("points", ""), tag) // 2 + (1 if tag == "polygon" else 0)
    if tag == "rect":
        return costs["rect_rounded"] if (el.get("rx") or el.get("ry")) else costs["rect"]
    if tag in ("line", "circle", "ellipse"):
        return costs[tag]
    return 0


TAG = re.compile(r"""(<[A-Za-z][A-Za-z0-9_:.-]*)((?:\s+[A-Za-z_:][A-Za-z0-9_:.-]*\s*=\s*(?:"[^"]*"|'[^']*'))*)(\s*/?>)""")
ATTR = re.compile(r"""(\s+)([A-Za-z_:][A-Za-z0-9_:.-]*)(\s*=\s*)(["'])(.*?)\4""", re.S)


def strip_comments(text: str) -> str:
    """The text without XML comments, in one forward pass (an unterminated comment is refused)."""
    out, pos = [], 0
    while True:
        start = text.find("<!--", pos)
        if start < 0:
            out.append(text[pos:])
            return "".join(out)
        end = text.find("-->", start + 4)
        if end < 0:
            raise ContractError("an unterminated XML comment")
        out.append(text[pos:start])
        pos = end + 3


def split_comments(text: str) -> list:
    """[(is_comment, part)] in order, in one forward pass."""
    parts, pos = [], 0
    while True:
        start = text.find("<!--", pos)
        if start < 0:
            parts.append((False, text[pos:]))
            return parts
        end = text.find("-->", start + 4)
        if end < 0:
            raise ContractError("an unterminated XML comment")
        parts += [(False, text[pos:start]), (True, text[start:end + 3])]
        pos = end + 3


def raw_attributes(text: str):
    """(name, raw value) of every attribute of every tag outside comments, as written."""
    for is_comment, part in split_comments(text):
        if is_comment:
            continue
        for tag in TAG.finditer(part):
            for a in ATTR.finditer(tag.group(2)):
                yield a.group(2), a.group(5)


def validate_svg(text: str, contract: dict, literal_colours: bool = False) -> None:
    """Raise ContractError unless the SVG lies inside the system SVG profile."""
    profile, tokens = contract["profile"], contract["tokens"]["values"]
    limits = profile["limits"]
    _check_prolog(text)
    try:
        root = ET.fromstring(text)
    except ET.ParseError as error:
        raise ContractError(f"not well-formed XML: {error}") from None
    elements, forbidden = profile["elements"], set(profile["forbidden"])
    drawing_attrs = set(profile["drawing_attributes"])
    ids, parent, geometry = {}, {}, {}

    def tag_of(el):
        if not el.tag.startswith(SVG_NS):
            raise ContractError(f"element {el.tag!r} is outside the SVG namespace")
        return el.tag[len(SVG_NS):]

    def walk(el, depth):
        tag = tag_of(el)
        if depth > limits["nesting"]:
            raise ContractError(f"nesting deeper than {limits['nesting']}")
        if tag in forbidden or tag not in elements:
            raise ContractError(f"element <{tag}> is outside the profile")
        allowed = set(elements[tag]["attributes"]) | (drawing_attrs if elements[tag]["drawing"] else set())
        for attr in el.attrib:
            local = "href" if attr == XLINK_HREF else attr.split("}")[-1]
            if attr.startswith("{") and attr != XLINK_HREF:
                raise ContractError(f"<{tag}> attribute {attr!r} is outside the profile")
            if local not in allowed:
                raise ContractError(f"<{tag}> attribute {local!r} is outside the profile")
        geometry[el] = _geometry_cost(tag, el, profile["geometry_cost"])   # every element, drawn or not
        if el.get("id") is not None:
            if el.get("id") in ids:
                raise ContractError(f"duplicate id {el.get('id')!r}")
            ids[el.get("id")] = el
        for child in el:
            parent[child] = el
            walk(child, depth + 1)

    if tag_of(root) != "svg":
        raise ContractError(f"the root element is <{tag_of(root)}>, not <svg>")
    if len(TAG.findall(strip_comments(text))) != sum(1 for _ in root.iter()):
        raise ContractError("a start tag uses names or attributes outside ASCII XML names; the profile reads only those")
    for name, raw in raw_attributes(text):
        # resolve_paint and the consumers read these attributes as written, so they must not
        # spell anything through character or entity references.
        if name.split(":")[-1] in ("fill", "stroke", "stop-color", "clip-path", "href") and "&" in raw:
            raise ContractError(f"{name}: character and entity references are not allowed in paint and reference values")
    walk(root, 1)

    def target(ref: str, kinds, what: str):
        el = ids.get(ref)
        if el is None:
            raise ContractError(f"{what} #{ref} does not resolve")
        if tag_of(el) not in kinds:
            raise ContractError(f"{what} #{ref} resolves to <{tag_of(el)}>, not {'/'.join(sorted(kinds))}")
        return el

    gradients = {"linearGradient", "radialGradient"}
    paint = profile["paint"]
    for el in root.iter():
        tag = tag_of(el)
        for attr in ("fill", "stroke", "stop-color"):
            value = el.get(attr)
            if value is None:
                continue
            kinds = paint[attr]
            if value != value.strip():
                raise ContractError(f"<{tag}> {attr}={value!r}: no leading or trailing spaces in paint values")
            if value == "none" and "none" in kinds:
                continue
            if HEX.fullmatch(value) and "hex" in kinds:
                continue
            m = TOKEN.fullmatch(value)
            if m and "token" in kinds:
                if literal_colours:
                    raise ContractError(f"<{tag}> {attr}={value!r}: this renderer takes literal colours only")
                if m.group(1) not in tokens:
                    raise ContractError(f"<{tag}> {attr}={value!r}: unknown token {m.group(1)!r}")
                continue
            m = LOCAL_URL.fullmatch(value)
            if m and "gradient" in kinds:
                target(m.group(1), gradients, f"<{tag}> {attr}")
                continue
            raise ContractError(f"<{tag}> {attr}={value!r} is outside the paint grammar")
        clip = el.get("clip-path")
        if clip is not None and clip.strip() != "none":
            m = LOCAL_URL.fullmatch(clip.strip())
            if not m:
                raise ContractError(f"<{tag}> clip-path={clip!r} must be none or url(#id)")
            target(m.group(1), {"clipPath"}, f"<{tag}> clip-path")
        if el.get("href") is not None and el.get(XLINK_HREF) is not None:
            raise ContractError(f"<{tag}> carries both href and xlink:href; use one")
        href = el.get("href", el.get(XLINK_HREF))
        if href is not None:
            if not href.startswith("#"):
                raise ContractError(f"<{tag}> href={href!r}: only a same-document #id is allowed")
            target(href[1:], set(profile["references"]["href"]["targets"]), f"<{tag}> href")

    # Expanded cost. Each element gets ONE summary, independent of the paint it inherits:
    # (elements, commands, use depth, shapes whose fill is inherited, shapes whose stroke is
    # inherited). A use instance or clip application charges its target's summary again, and an
    # element that sets fill or stroke charges the paint server once per inheriting shape below it,
    # so painted shapes are counted as SVG draws them while the work stays linear in the document.
    memo, active = {}, set()
    cap_elements, cap_commands, cap_depth = limits["elements"], limits["path_commands"], limits["use_depth"]
    cap_shapes = cap_elements + 1
    shapes = {"path", "rect", "circle", "ellipse", "line", "polyline", "polygon"}

    def server(value):
        m = LOCAL_URL.fullmatch((value or "").strip())
        return ids[m.group(1)] if m and tag_of(ids[m.group(1)]) in gradients else None

    def edges(el):
        """(element, kind) for everything el draws: kind is child, use, clip or server."""
        tag, out = tag_of(el), []
        href = el.get("href", el.get(XLINK_HREF))
        if tag == "use" and href:
            out.append((ids[href[1:]], "use"))
        clip = (el.get("clip-path") or "").strip()
        if LOCAL_URL.fullmatch(clip):
            out.append((ids[LOCAL_URL.fullmatch(clip).group(1)], "clip"))
        for attr in ("fill", "stroke"):
            if server(el.get(attr)) is not None:
                out.append((server(el.get(attr)), "server"))
        for child in el:
            if tag_of(child) in ("defs", "clipPath", "symbol") or tag_of(child) in gradients:
                continue   # definitions draw only where referenced, and are charged there
            out.append((child, "child"))
        return out

    def summarise(el):
        tag = tag_of(el)
        elements_n, commands, depth, nfill, nstroke = 1, geometry[el], 0, 0, 0
        for target, kind in edges(el):
            e, c, d, f, s = memo[target]
            if kind == "server":
                continue                    # charged below, once per shape that paints with it
            elements_n, commands = elements_n + e, commands + c
            depth = max(depth, d + (1 if kind == "use" else 0))
            if kind != "clip":              # clip geometry is not painted
                nfill, nstroke = nfill + f, nstroke + s
        if tag in shapes:
            nfill, nstroke = nfill + 1, nstroke + 1
        for attr, count in (("fill", nfill), ("stroke", nstroke)):
            if el.get(attr) is not None:    # this element decides the paint of every inheriting shape below
                srv = server(el.get(attr))
                if srv is not None:
                    elements_n += count * memo[srv][0]
                if attr == "fill":
                    nfill = 0
                else:
                    nstroke = 0
        return (min(elements_n, cap_elements + 1), min(commands, cap_commands + 1), min(depth, cap_depth + 1),
                min(nfill, cap_shapes), min(nstroke, cap_shapes))

    def cost(start):
        """The summary of start, by an explicit-stack depth-first walk with cycle detection."""
        stack = [(start, False)]
        while stack:
            el, done = stack.pop()
            if done:
                memo[el] = summarise(el)
                active.discard(el)
                continue
            if el in memo:
                continue
            if el in active:
                raise ContractError(f"reference cycle through <{tag_of(el)}> {('#' + el.get('id')) if el.get('id') else ''}")
            active.add(el)
            stack.append((el, True))
            for target, _ in edges(el):
                if target in memo:
                    continue
                if target in active:
                    raise ContractError(f"reference cycle through <{tag_of(target)}> "
                                        f"{('#' + target.get('id')) if target.get('id') else ''}")
                stack.append((target, False))
        return memo[start]

    for el in ids.values():          # a cycle among referenced definitions is refused even when nothing draws it
        cost(el)
    total = cost(root)
    if total[0] > cap_elements:
        raise ContractError(f"expanded drawing exceeds {cap_elements} elements")
    if total[1] > cap_commands:
        raise ContractError(f"expanded drawing exceeds {cap_commands} geometry commands")
    if total[2] > cap_depth:
        raise ContractError(f"use references nest deeper than {cap_depth}")


def resolve_paint(text: str, contract: dict, theme: str = "") -> str:
    """The SVG with every var(--token) replaced by its value in the theme (default: the fallback theme)."""
    tokens = contract["tokens"]
    theme = theme or tokens["fallback_theme"]

    # Only fill, stroke and stop-color values that are exactly one token; ids, comments and other
    # attributes are left as written.
    def tag(m):
        # Walk the tag's attributes in order (name = quoted value), so a quoted value of another
        # attribute is never mistaken for a paint attribute.
        head, attrs, tail = m.group(1), m.group(2), m.group(3)
        out, pos = [], 0
        for a in re.finditer(r"""(\s+)([A-Za-z_:][\w:.-]*)(\s*=\s*)(["'])(.*?)\4""", attrs, re.S):
            if a.start() != pos:
                raise ContractError(f"cannot read the attributes of <{head[1:]}>")
            value = a.group(5)
            token = TOKEN.fullmatch(value)
            if a.group(2) in ("fill", "stroke", "stop-color") and token:
                if token.group(1) not in tokens["values"]:
                    raise ContractError(f"unknown token {token.group(1)!r}")
                value = tokens["values"][token.group(1)][theme]
            out.append(a.group(1) + a.group(2) + a.group(3) + a.group(4) + value + a.group(4))
            pos = a.end()
        if attrs[pos:].strip():
            raise ContractError(f"cannot read the attributes of <{head[1:]}>")
        return head + "".join(out) + attrs[pos:] + tail
    parts = [part for _, part in split_comments(text)]
    return "".join(part if part.startswith("<!--") else
                   re.sub(r"(<[A-Za-z][\w:.-]*)((?:\s+[A-Za-z_:][\w:.-]*\s*=\s*(?:\"[^\"]*\"|'[^']*'))*)(\s*/?>)", tag, part)
                   for part in parts)


# ---------------------------------------------------------------- Xcursor and IRES validation

def validate_xcursor(data: bytes, rules: dict) -> dict:
    """Raise ContractError unless the cursor loader, as it stands, selects a frame that fits its buffers.

    The selection is judged on the prefix the loader reads; the all-frame rules (the build's
    long-standing checks) on every frame of the whole file."""
    whole = data
    data = data[:rules["read_prefix_bytes"]]
    if len(data) < 16:
        raise ContractError("shorter than the Xcursor header")
    magic, header_size, _version, toc_count = struct.unpack_from("<IIII", data, 0)
    if magic != rules["magic"]:
        raise ContractError("not an Xcursor file")
    if header_size < 16 or header_size > len(data) or toc_count > (len(data) - header_size) // 12:
        raise ContractError("table of contents runs past the bytes the loader reads")
    frames = []
    for i in range(toc_count):
        kind, nominal, pos = struct.unpack_from("<III", data, header_size + i * 12)
        if kind == rules["image_type"]:
            frames.append((nominal, pos))

    def chunk(pos):
        if pos > len(data) or len(data) - pos < 36:
            raise ContractError(f"image chunk at {pos} lies outside the bytes the loader reads")
        ctype = struct.unpack_from("<I", data, pos + 4)[0]
        w, h, hx, hy = struct.unpack_from("<IIII", data, pos + 16)
        return ctype, w, h, hx, hy

    for nominal, pos in frames:
        if nominal > rules["max_nominal"]:
            raise ContractError(f"nominal size {nominal} exceeds {rules['max_nominal']}")
        if pos > len(whole) or len(whole) - pos < 36:
            raise ContractError(f"image chunk at {pos} runs past the end of the file")
        w, h, hx, hy = struct.unpack_from("<IIII", whole, pos + 16)
        if w > rules["all_frames_max_axis"] or h > rules["all_frames_max_axis"]:
            raise ContractError(f"frame {w}x{h} exceeds {rules['all_frames_max_axis']} per axis")
        if rules["all_frames_hotspot_inside"] and not (hx < w and hy < h):
            raise ContractError(f"frame {w}x{h} has its hotspot ({hx}, {hy}) outside it")
    best, picked = rules["distance_cutoff"], None
    for nominal, pos in frames:
        distance = abs(nominal - rules["target_size"])
        if distance < best:
            best, picked = distance, (nominal, pos)
    if picked is None:
        raise ContractError("the loader selects no frame")
    ctype, w, h, hx, hy = chunk(picked[1])
    if ctype != rules["image_type"]:
        raise ContractError("the selected chunk is not an image")
    if not (0 < w <= rules["max_axis"] and 0 < h <= rules["max_axis"]):
        raise ContractError(f"selected frame {w}x{h} is outside 1..{rules['max_axis']} per axis")
    if w > rules["save_under"] or h > rules["save_under"] or w * h > rules["frame_pixels"]:
        raise ContractError(f"selected frame {w}x{h} does not fit the kernel's {rules['frame_pixels']}-pixel buffer")
    if len(data) - picked[1] - 36 < w * h * 4:
        raise ContractError("selected frame's pixels run past the bytes the loader reads")
    if not (hx < w and hy < h):
        raise ContractError(f"selected frame's hotspot ({hx}, {hy}) lies outside {w}x{h}")
    return {"nominal": picked[0], "width": w, "height": h}


# ---------------------------------------------------------------- command line

def _worker_git_dirs(root: Path, *, deadline: float | None = None) -> tuple[Path, Path] | None:
    rc, stdout, _stderr = _run_bounded(
        ["git", "-C", str(root), "rev-parse", "--git-dir", "--git-common-dir"],
        timeout=15, deadline=deadline, label="git rev-parse",
    )
    lines = [ln.strip() for ln in stdout.splitlines() if ln.strip()]
    if rc != 0 or len(lines) < 2:
        return None
    gd, cd = Path(lines[0]), Path(lines[1])
    gd = (gd if gd.is_absolute() else (root / gd)).resolve()
    cd = (cd if cd.is_absolute() else (root / cd)).resolve()
    return gd, cd


def _worker_git_dir(root: Path, *, deadline: float | None = None,
                    git_dirs: object = _UNSET) -> Path | None:
    dirs = _worker_git_dirs(root, deadline=deadline) if git_dirs is _UNSET else git_dirs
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


def _classify_failed_git_discovery(root: Path) -> tuple[str, None]:
    resolved = root.resolve()
    in_repo = bool(os.environ.get("GIT_DIR")) or (resolved / ".conclave" / "lanes.toml").exists() or any(
        (p / ".git").exists() for p in (resolved, *resolved.parents)
    )
    return ("unauthorized", None) if in_repo else ("main", None)


def _worker_contract_auth(root: Path, *, deadline: float | None = None,
                          git_dirs: object = _UNSET) -> tuple[str, tuple[str, str, str] | None]:
    """Return ('main', None), ('authorized', (lane, claim_id, base_sha)), or ('unauthorized', None)."""
    dirs = _worker_git_dirs(root, deadline=deadline) if git_dirs is _UNSET else git_dirs
    if dirs is None:
        return _classify_failed_git_discovery(root)
    lanes = _import_lanes()
    if lanes is None:
        gd, cd = dirs
        if gd != cd or cd.name != ".git" or root.resolve() != cd.parent.resolve():
            return ("unauthorized", None)
        return ("main", None)
    return lanes.worker_protected_auth(root, CONTRACT, git_dirs=dirs)


def _worker_lane_authorized_for_contract(root: Path, *, deadline: float | None = None,
                                         git_dirs: object = _UNSET) -> tuple[str, str, str] | None:
    """Return (lane_name, claim_id, base_sha) when ROOT is an authorized worker worktree; otherwise None."""
    state, info = _worker_contract_auth(root, deadline=deadline, git_dirs=git_dirs)
    return info if state == "authorized" else None


def _worker_pending_contract(root: Path, staged_bytes: bytes, *, deadline: float | None = None) -> bytes | None:
    gdirs = _worker_git_dirs(root, deadline=deadline)
    auth = _worker_lane_authorized_for_contract(root, deadline=deadline, git_dirs=gdirs)
    if not auth:
        return None
    _lane_name, claim_id, _base_sha = auth
    gdir = _worker_git_dir(root, deadline=deadline, git_dirs=gdirs)
    if gdir is None:
        return None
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
        if (isinstance(item, dict) and item.get("path") == CONTRACT
                and item.get("base_sha256") == staged_sha
                and (not claim_id or item.get("claim_id") in (None, "", claim_id))
                and isinstance(item.get("content"), str) and "\x00" not in item["content"]):
            return item["content"].encode("utf-8")
    return None


def _write_protected_edit_file(path: Path, entry: dict) -> None:
    lanes = _import_lanes()
    if lanes is not None:
        lanes.update_protected_edits(path, entry)
        return
    if path.exists() and (path.is_symlink() or not path.is_file()):
        raise ContractError(f"protected-edits destination {path} is not a regular file")
    existing = []
    if path.exists():
        loaded = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(loaded, list) or not all(isinstance(e, dict) for e in loaded):
            raise ContractError(f"protected-edits file {path} is malformed; refusing to overwrite")
        existing = [e for e in loaded if e.get("path") != entry["path"]]
    existing.append(entry)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(existing, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--check", action="store_true", help="fail when the committed contract differs from a fresh one")
    ap.add_argument("--staged", action="store_true", help="read every input and the contract from the git index")
    ap.add_argument("--sizes", action="store_true", help="print the packed icon sizes")
    ap.add_argument("--validate-sources", nargs="+", metavar="SVG", help="validate SVG files against the profile")
    ap.add_argument("--literal-colours", action="store_true", help="with --validate-sources: refuse theme tokens")
    ap.add_argument("--protected-out", type=Path, default=None,
                    help="write the brand-contract.json update as a protected-edit request JSON instead of modifying docs/design/brand-contract.json")
    ap.add_argument("--root", type=Path, default=ROOT, help=argparse.SUPPRESS)
    args = ap.parse_args(argv)
    tree = Tree(args.root, staged=args.staged, deadline=time.monotonic() + _COMPILE_DEADLINE_S)
    try:
        contract = generate(tree)
        if args.sizes:
            print("\n".join(str(s) for s in contract["sizes"]))
            return 0
        if args.validate_sources:
            for name in args.validate_sources:
                try:
                    validate_svg(Path(name).read_text(encoding="utf-8"), contract, literal_colours=args.literal_colours)
                except (ContractError, OSError, UnicodeDecodeError) as error:
                    print(f"brand-contract: {name}: {error}", file=sys.stderr)
                    return 1
            return 0
        if args.check:
            try:
                raw = tree.read_bytes(CONTRACT)
            except ContractError as error:
                print(f"brand-contract: {error}; run: python3 scripts/brand_contract.py", file=sys.stderr)
                return 1
            effective = _worker_pending_contract(args.root, raw, deadline=tree.deadline) or raw
            if effective == dumps(contract).encode("utf-8"):
                return 0
            try:
                where = first_difference(json.loads(dumps(contract)), json.loads(effective))
            except (json.JSONDecodeError, UnicodeDecodeError):
                where = None
            what = f"is stale at {where}" if where else "differs from the generated bytes (formatting, key order or duplicates)"
            print(f"brand-contract: {CONTRACT} {what}; run: python3 scripts/brand_contract.py", file=sys.stderr)
            return 1
        if args.staged:
            ap.error("--staged needs --check or --sizes")
        gdirs = _worker_git_dirs(args.root, deadline=tree.deadline)
        auth_state, auth = _worker_contract_auth(args.root, deadline=tree.deadline, git_dirs=gdirs)
        if auth_state == "unauthorized":
            raise ContractError(
                f"worker checkout lacks an active claim authorizing {CONTRACT}; refusing direct write"
            )
        if args.protected_out is not None or auth_state == "authorized":
            base_rc, base_out, base_err = _run_bounded_bytes(
                ["git", "-C", str(args.root), "show", f":{CONTRACT}"],
                timeout=15, deadline=tree.deadline, label=f"git show :{CONTRACT}",
            )
            if base_rc == 0:
                base_bytes = base_out
            else:
                err_txt = base_err.decode("utf-8", errors="replace").lower()
                if "does not exist" not in err_txt and "exists on disk, but not in" not in err_txt:
                    raise ContractError(f"git show :{CONTRACT} failed: {err_txt.strip()}")
                wt_contract = args.root / CONTRACT
                try:
                    fd_c = os.open(str(wt_contract), os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
                except OSError as error:
                    raise ContractError(f"cannot open {CONTRACT}: {error}") from None
                try:
                    st_c = os.fstat(fd_c)
                    if not stat.S_ISREG(st_c.st_mode):
                        raise ContractError(f"{CONTRACT} is not a regular file")
                    if st_c.st_size > 1_048_576:
                        raise ContractError(f"{CONTRACT} exceeds 1 MiB limit")
                    with os.fdopen(fd_c, "rb") as f_c:
                        fd_c = -1
                        base_bytes = f_c.read(1_048_577)
                    if len(base_bytes) > 1_048_576:
                        raise ContractError(f"{CONTRACT} exceeds 1 MiB limit")
                finally:
                    if fd_c >= 0:
                        os.close(fd_c)
            entry = {
                "path": CONTRACT,
                "base_sha256": hashlib.sha256(base_bytes).hexdigest(),
                "content": dumps(contract),
            }
            if auth:
                entry["claim_id"] = auth[1]
                entry["base_sha"] = auth[2]
            gdir = _worker_git_dir(args.root, deadline=tree.deadline, git_dirs=gdirs)
            try:
                if gdir is not None:
                    _write_protected_edit_file(gdir / "protected-edits.json", entry)
                if args.protected_out is not None:
                    _write_protected_edit_file(args.protected_out, entry)
            except (OSError, ValueError, json.JSONDecodeError) as error:
                raise ContractError(f"cannot write protected-edit request: {error}") from None
            print(f"brand-contract: wrote protected-edit request for {CONTRACT} ({len(contract['icons'])} icons, {len(contract['cursors']['shapes'])} cursors)")
            return 0
        out = args.root / CONTRACT
        fd, tmp = tempfile.mkstemp(prefix=".brand-contract-", suffix=".tmp", dir=out.parent)
        if out.exists():
            mode = out.stat().st_mode & 0o777
        else:
            mask = os.umask(0)
            os.umask(mask)
            mode = 0o666 & ~mask
        os.fchmod(fd, mode)
        try:
            with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(dumps(contract))
            os.replace(tmp, out)
        except BaseException:
            Path(tmp).unlink(missing_ok=True)
            raise
        print(f"brand-contract: wrote {CONTRACT} ({len(contract['icons'])} icons, {len(contract['cursors']['shapes'])} cursors)")
        return 0
    except ContractError as error:
        print(f"brand-contract: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
