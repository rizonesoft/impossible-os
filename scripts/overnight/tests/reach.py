#!/usr/bin/env python3
"""What each runner test file can reach, and the receipts of the files that passed.

A test file reaches the repository files it names or imports, everything those import, and the same again for the
files those name (a hook that a test runs starts scripts of its own). Its key is a hash over the content of all of
them, so a file that passed is skipped until something it can reach changes. A test that lists the tree (git ls-files,
a glob) reaches every file. A name put together at run time is not seen, so a receipt counts for MAX_AGE only: every
file runs at least once in that time.

`python3 scripts/overnight/tests/reach.py PATH...` prints the test files that reach each path.
"""
from __future__ import annotations

import ast
import collections
import hashlib
import io
import json
import os
import re
import sys
import time
import tokenize
from pathlib import Path

MAX_AGE = 7 * 86400
SKIP_DIRS = {".git", "build", "__pycache__", "node_modules", ".pytest_cache", ".ruff_cache"}
READS_THE_TREE = re.compile(r"ls-files|ls-tree|\brglob\b|\.\s*glob\s*\(|\biterdir\b|\blistdir\b|\bwalk\b|git grep|grep -[a-zA-Z]*r")
WORD = re.compile(r"[A-Za-z0-9_.\-]+")
SOURCED = re.compile(r"\s*(?:\.|source)\s+\S*?([\w\-]+\.sh)")
ALWAYS = ("run-all.sh", "run_all.py", "conftest.py", "reach.py")     # the suite itself: part of every key
HERE = "scripts/overnight/tests"


def _files(root: Path) -> list[str]:
    out = []
    for base, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        rel = os.path.relpath(base, root)
        out += [n if rel == "." else f"{rel}/{n}" for n in names if n != ".git"]
    return sorted(out)


class Reach:
    def __init__(self, root: Path) -> None:
        self.root, self.files = root, _files(root)
        self._name: dict[str, set[str]] = collections.defaultdict(set)
        self._module: dict[str, set[str]] = collections.defaultdict(set)
        for f in self.files:
            base = f.rsplit("/", 1)[-1]
            self._name[base].add(f)
            if base.endswith(".py"):
                self._module[base[:-3]].add(f)
        self._code: dict[str, str] = {}
        self._imports: dict[str, set[str]] = {}
        self._hash: dict[str, str] = {}

    def is_code(self, f: str) -> bool:
        """A script: its text says what it starts. Prose and data name files without using them."""
        if f.endswith((".py", ".sh", ".mjs", ".js")):
            return True
        if "." in f.rsplit("/", 1)[-1]:
            return False
        with open(self.root / f, "rb") as fh:
            return fh.read(2) == b"#!"

    def code(self, f: str) -> str:
        """The text of a script without its comments and docstrings."""
        if f not in self._code:
            text = (self.root / f).read_text(errors="replace")
            if f.endswith(".py"):
                try:
                    keep, start = [], True
                    for tok in tokenize.generate_tokens(io.StringIO(text).readline):
                        if tok.type == tokenize.COMMENT or (tok.type == tokenize.STRING and start):
                            continue
                        if tok.type != tokenize.NL:
                            start = tok.type in (tokenize.NEWLINE, tokenize.INDENT, tokenize.DEDENT)
                        keep.append(tok.string)
                    text = " ".join(keep)
                except (tokenize.TokenError, SyntaxError):
                    pass                                              # the whole text names at least as much
            else:
                text = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
            self._code[f] = text
        return self._code[f]

    def named(self, f: str) -> set[str]:
        """The files F names. Another test's name is no use of it."""
        if not self.is_code(f):
            return set()
        out: set[str] = set()
        for word in set(WORD.findall(self.code(f))):
            out |= self._name.get(word.strip("."), set())
            if f.endswith(".py") and ("_" in word or len(word) > 6):
                out |= self._module.get(word, set())
        return {x for x in out if not x.rsplit("/", 1)[-1].startswith("test_")}

    def imports(self, f: str) -> set[str]:
        if f in self._imports:
            return self._imports[f]
        out: set[str] = set()
        if f.endswith(".py"):
            try:
                tree: ast.AST = ast.parse((self.root / f).read_text(errors="replace"))
            except SyntaxError:
                tree = ast.Module([], [])
            for node in ast.walk(tree):
                mods = [a.name for a in node.names] if isinstance(node, (ast.Import, ast.ImportFrom)) else []
                if isinstance(node, ast.ImportFrom) and node.module:
                    mods.append(node.module)
                for m in mods:
                    out |= self._module.get(m.rsplit(".", 1)[-1], set())
        elif self.is_code(f):
            for m in filter(None, map(SOURCED.match, self.code(f).splitlines())):
                out |= self._name.get(m[1], set())
        self._imports[f] = out
        return out

    def _with_imports(self, seed: set[str]) -> set[str]:
        seen, todo = set(seed), list(seed)
        while todo:
            for x in self.imports(todo.pop()) - seen:
                seen.add(x)
                todo.append(x)
        return seen

    def of(self, test: str) -> set[str]:
        """Every file that TEST (a path from the root) can reach, itself and the suite's own files included."""
        if READS_THE_TREE.search(self.code(test)):
            return set(self.files)
        first = self._with_imports({test} | self.named(test))
        second = self._with_imports(first.union(*(self.named(f) for f in first)))
        return second | {f"{HERE}/{n}" for n in ALWAYS}

    def key(self, test: str) -> str:
        h = hashlib.sha256(sys.version.encode())
        for f in sorted(self.of(test)):
            if f not in self._hash:
                p = self.root / f
                data = os.readlink(p).encode() if p.is_symlink() else p.read_bytes() if p.is_file() else b"absent"
                self._hash[f] = hashlib.sha256(data).hexdigest()
            h.update(f"{f}\0{self._hash[f]}\n".encode())
        return h.hexdigest()


class Receipts:
    """The test files that passed: name -> the key they passed on, and when. One that cannot be read skips nothing."""

    def __init__(self, path: Path) -> None:
        self.path = path
        try:
            rows = json.loads(path.read_text())
            self.rows = {k: v for k, v in rows.items() if isinstance(v.get("key"), str) and isinstance(v.get("ts"), (int, float))}
        except (OSError, ValueError, AttributeError):
            self.rows = {}                                            # fail-direction: every file runs

    def stands(self, name: str, key: str) -> bool:
        row = self.rows.get(name)
        return row is not None and row["key"] == key and 0 <= time.time() - row["ts"] < MAX_AGE

    def add(self, name: str, key: str) -> None:
        """Written at once: a push that is cut short keeps what it proved."""
        self.rows[name] = {"key": key, "ts": time.time()}
        self.path.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.path.with_name(f"{self.path.name}.{os.getpid()}")
        tmp.write_text(json.dumps(self.rows, indent=1, sort_keys=True))
        os.replace(tmp, self.path)


def main() -> int:
    root = Path(__file__).resolve().parents[3]
    reach = Reach(root)
    tests = [f for f in reach.files if f.startswith(f"{HERE}/test_") and f.endswith(".py")]
    sets = {t: reach.of(t) for t in tests}
    print(f"{len(tests)} test files, {sum(len(s) == len(reach.files) for s in sets.values())} read the whole tree")
    for path in sys.argv[1:]:
        hits = [t.rsplit("/", 1)[-1] for t in tests if path in sets[t]]
        print(f"{path}: {len(hits)}: {' '.join(hits)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
