#!/usr/bin/env python3
"""Shared bash shell lexer, token types, and wrapper/flock prefix reader.

Imported by `section_commit_gate.py` and `_codex_dispatch.py` (for
`attended_repair_guard.py` and `runner_bash_guard.py`) so cold guard
processes do not load the full commit gate.
"""
from __future__ import annotations

import collections
from collections.abc import Iterable, Mapping
import functools
import itertools
import re


# Wrapper / env tokens we walk past to find the real `git` command.
# Hardcoded (round-7 perf fix) instead of importing from crc to avoid
# the ~36ms module-load cost on every PreToolUse Bash. Mirrors
# crc._CODEX_WRAPPER_TOKENS plus xargs (commit-runner specific to
# section-commit detection).
_WRAPPER_TOKENS = frozenset({
    "sudo", "doas", "env", "nice", "nohup", "timeout", "ionice",
    "stdbuf", "unbuffer", "chronic", "exec", "command",
    "taskset", "chrt", "setsid", "setpriv", "cgexec", "flock",
    "xargs",
})



# util-linux flock's options, from the binary's own long-option table (2.41.3; `--help` omits the
# `wait` and `nonblocking` aliases): whether each takes a value. getopt_long also accepts a unique
# prefix (`--time 1`). The guard test probes the installed flock to keep this table true.
_FLOCK_SHORT_VALUE = frozenset("wE")
_FLOCK_LONG = {"shared": False, "exclusive": False, "unlock": False, "nonblocking": False, "close": False,
               "no-fork": False, "fcntl": False, "verbose": False, "help": False, "version": False,
               "timeout": True, "wait": True, "conflict-exit-code": True}


def _flock_prefix(words, start: int = 0) -> tuple[int, str | None]:
    """flock's own words in `words[start:]` (the words after `flock`), read as util-linux reads
    them: getopt options up to the first operand or `--` (grouped short options, `-w`/`-E`
    values attached or next, long names by unique prefix), then exactly one lock file or
    descriptor, whatever it looks like. After the lock an exact `-c`/`--command` makes the next
    word a shell script; any other word is the command. Returns the command's index and that
    script. A `-c` before the lock is refused by flock itself; it is still read as a script here,
    so a guard judges it (a false refusal costs a split call, a false pass a gate).
    The one reading of flock for the commit gate and the Bash safety guards (section 47)."""
    i, n, inner = start, len(words), None
    while i < n:
        w = str(words[i])
        if w == "--":
            i += 1
            break
        if not w.startswith("-") or w == "-":
            break
        i += 1
        if w.startswith("--"):
            name, eq, val = w[2:].partition("=")
            if name == "command":
                inner = val if eq else (str(words[i]) if i < n else None)
                i += 0 if eq or i >= n else 1
                continue
            hits = [k for k in _FLOCK_LONG if k == name] or [k for k in _FLOCK_LONG if k.startswith(name)]
            if len(hits) == 1 and _FLOCK_LONG[hits[0]] and not eq and i < n:
                i += 1
            continue
        for j in range(1, len(w)):
            c = w[j]
            if c == "c" or c in _FLOCK_SHORT_VALUE:
                rest = w[j + 1:]
                if not rest and i < n:
                    rest = str(words[i])
                    i += 1
                if c == "c":
                    inner = rest
                break
    if i < n:
        i += 1  # the lock file or descriptor, never the command
    if i < n and str(words[i]) in ("-c", "--command"):
        if i + 1 < n:
            inner = str(words[i + 1])
        i = n if inner is not None else i + 1
    return i, inner


def _walk_wrappers(words: list[str]) -> tuple[list[str], str | None]:
    """Strip command-runner wrappers (`sudo -u x`, `timeout 5`, `/usr/bin/env FOO=1`,
    `flock f`) from the front of a command. Returns the words of the command that runs,
    and the script of a `flock -c` (the words are then empty)."""
    out = collections.deque(words)  # popleft: pop(0) shifted every token (14.7 s at 320000)
    # Walk wrappers using a per-wrapper value-flag table (Codex H2
    # round-3 + round-4): `env -u FOO git ...` and `sudo -u alice
    # git ...` and `timeout -k 5 30 git ...` all need the value-bearing
    # flag to be consumed as a value, not left as a positional arg
    # masquerading as the command head. Round-4 fix: drop NO-VALUE
    # flags from each wrapper so they don't pop the next positional
    # (which would be the real command). Specifically removed:
    #   sudo -n        (--non-interactive, no value)
    #   command -p     (use default PATH, no value; only flag)
    #   ionice -t      (ignore-failure, no value)
    _WRAPPER_VALUE_FLAGS = {
        "sudo": frozenset({"-u", "-g", "-p", "-r", "-h", "-D", "-C"}),
        "doas": frozenset({"-u", "-C"}),
        "timeout": frozenset({"-k", "--kill-after", "-s", "--signal"}),
        "nice": frozenset({"-n", "--adjustment"}),
        "ionice": frozenset({"-c", "--class", "-n", "--classdata",
                              "-p", "--pid", "-P", "-u"}),
        "env": frozenset({"-u", "--unset", "-S", "--split-string",
                          "-C", "--chdir"}),
        "stdbuf": frozenset({"-i", "-o", "-e"}),
        "command": frozenset(),
        "taskset": frozenset({"-c", "--cpu-list", "-p", "--pid"}),
        "chrt": frozenset({"-p", "--pid"}),
        # flock: -c/--command is a SHELL-DESCENT flag, not a generic
        # value-flag -- handled in the wrapper-specific block below.
        "flock": frozenset({"-w", "--timeout", "-E", "--conflict-exit-code"}),
        # setpriv per `setpriv --help` (util-linux 2.39+). Round-5
        # added: --ruid/--euid/--rgid/--egid (current util-linux names),
        # --securebits, --pdeathsig, --selinux-label, --apparmor-profile.
        # --reuid/--regid kept as legacy aliases. No-value:
        # --clear-groups, --keep-groups, --init-groups, --reset-env.
        "setpriv": frozenset({"--reuid", "--regid",
                              "--ruid", "--euid", "--rgid", "--egid",
                              "--groups", "--inh-caps", "--ambient-caps",
                              "--bounding-set", "--securebits",
                              "--pdeathsig", "--selinux-label",
                              "--apparmor-profile"}),
        # cgexec round-5 fix: --sticky is NO-VALUE (synopsis is
        # `cgexec [-g controllers:path] [--sticky] command`).
        "cgexec": frozenset({"-g"}),
        # bash builtin `exec [-cl] [-a name] command ...`. Only -a
        # takes a value.
        "exec": frozenset({"-a"}),
        # `xargs -I _ -n 1 git commit ...` -- xargs is a command-runner
        # that effectively chains a positional command after its flags.
        "xargs": frozenset({"-I", "--replace", "-i",
                            "-d", "--delimiter",
                            "-E",
                            "-L", "--max-lines",
                            "-n", "--max-args",
                            "-P", "--max-procs",
                            "-s", "--max-chars",
                            "-a", "--arg-file",
                            "--process-slot-var"}),
    }

    def _looks_like_cpu_mask(tok: str) -> bool:
        """taskset MASK accepts hex (0x prefix or bare hex digits) or
        decimal. Allow comma/dash for safety though those are -c forms.
        """
        if not tok:
            return False
        s = tok.lower()
        if s.startswith("0x"):
            return all(c in "0123456789abcdef" for c in s[2:]) and len(s) > 2
        return all(c in "0123456789abcdef" for c in s) and any(c.isdigit() for c in s)

    def _is_duration(tok: str) -> bool:
        if not tok:
            return False
        if tok[0].isdigit():
            if tok[-1] in "smhd" and len(tok) > 1:
                return tok[:-1].replace(".", "", 1).isdigit()
            return tok.replace(".", "", 1).isdigit()
        return False

    while out and out[0].rsplit("/", 1)[-1] in _WRAPPER_TOKENS:
        wrapper = out.popleft().rsplit("/", 1)[-1]  # /usr/bin/env is env
        # flock special-case (Codex H2 round-4): `flock -c "cmd" file`
        # OR `flock file -c "cmd"` runs cmd as a shell. `flock -n file
        # cmd args` runs cmd with args. Both forms have a lockfile/fd
        # positional that must NOT be treated as the command head.
        if wrapper == "flock":
            # Read flock's words from the front and pop them: copying the rest per flock was
            # quadratic in a wrapper chain (performance pass on section 47).
            # Doubling chunks of the front: each option is read a constant number of times
            # (an index deep into a deque is not O(1)); trusted once the read stops short of
            # the chunk's last word, or the chunk holds every word.
            m = 64
            while True:
                chunk = list(itertools.islice(out, m))
                k, inner_cmd = _flock_prefix(chunk)
                if len(chunk) < m or k < len(chunk) - 1:
                    break
                m *= 2
            if inner_cmd is not None:
                return [], inner_cmd  # -c: the command is that script, nothing follows
            for _ in range(k):
                out.popleft()
            continue  # flock with no -c -- proceed to next wrapper iter
        value_flags = _WRAPPER_VALUE_FLAGS.get(wrapper, frozenset())
        while out and out[0].startswith("-"):
            flag = out.popleft()
            if "=" in flag:
                continue
            if flag in value_flags and out:
                out.popleft()
        # Wrapper-specific positional args before the real command.
        if wrapper == "timeout" and out and _is_duration(out[0]):
            out.popleft()
        elif wrapper == "taskset" and out and _looks_like_cpu_mask(out[0]):
            # `taskset MASK cmd args` -- MASK is hex/decimal bitmask
            # (e.g. 03, 0x3, ff). With -p it's a PID after -p flag
            # (already consumed). With -c it's a list after -c (also
            # already consumed). Round-5 fix.
            out.popleft()
        elif wrapper == "env":
            # `env FOO=bar BAZ=qux git commit ...` -- consume KEY=VAL pairs.
            while out and "=" in out[0] and not out[0].startswith("="):
                head_a = out[0].split("=", 1)[0]
                if head_a and (head_a[0].isalpha() or head_a[0] == "_") and all(
                    c.isalnum() or c == "_" for c in head_a
                ):
                    out.popleft()
                else:
                    break
        elif wrapper == "nice" and out and out[0].lstrip("-").isdigit():
            out.popleft()
        elif wrapper == "chrt" and out and out[0].isdigit():
            out.popleft()
    return list(out), None


# Characters one top-level reading may spend re-reading the scripts its commands run.
# Each `eval` re-reads what follows it and the lexer's depth starts again inside, so
# `eval eval ... <200 KB>` cost payload x depth: 10 s at 160 levels.
_REREAD_BUDGET = 2_000_000
_REREAD_LEFT = _REREAD_BUDGET


def _charge_reread(n: int) -> None:
    """Debit `n` characters from the shared per-command reread budget."""
    global _REREAD_LEFT
    _REREAD_LEFT -= n
    if _REREAD_LEFT < 0:
        raise _TooDeep



_ANSI_C = {"n": "\n", "t": "\t", "r": "\r", "e": "\x1b", "E": "\x1b", "a": "\a", "b": "\b",
           "f": "\f", "v": "\v", "\\": "\\", "'": "'", '"': '"', "?": "?"}


def _ansi_c_escape(s: str, k: int) -> tuple[str, int]:
    """Decode the escape at s[k] (a backslash) inside `$'...'` as bash does: \\xHH,
    \\NNN octal, \\uHHHH, \\UHHHHHHHH, \\cX and the single letters. Returns (text, next k)."""
    nx = s[k + 1]
    hexd = "0123456789abcdefABCDEF"
    for lead, width in (("x", 2), ("u", 4), ("U", 8)):
        if nx == lead:
            j = k + 2
            while j < len(s) and j < k + 2 + width and s[j] in hexd:
                j += 1
            if j == k + 2:
                return "\\" + nx, k + 2
            try:
                return chr(int(s[k + 2:j], 16)), j
            except (ValueError, OverflowError):
                return "", j
    if nx in "01234567":
        j = k + 1
        while j < len(s) and j < k + 4 and s[j] in "01234567":
            j += 1
        return chr(int(s[k + 1:j], 8) & 0xFF), j
    if nx == "c" and k + 2 < len(s):
        if s.startswith("\\\\", k + 2):  # \c\\ is control-backslash: both backslashes go
            return chr(0x1C), k + 4
        return chr(ord(s[k + 2]) & 0x1F), k + 3
    return _ANSI_C.get(nx, "\\" + nx), k + 2


# How deep substitutions and expansions may nest before the reading gives up. Past it
# the whole command is read conservatively (_unread_commit), never crashes the hook.
_MAX_NESTING = 24


class _TooDeep(Exception):
    """Nesting past _MAX_NESTING."""


class _Op(str):
    """A shell control operator. Only these split commands: a word that merely reads `;`
    (`$'\\x3b'`, `';'`) is an argument and stays one."""


class _ProcSub(str):
    """An unquoted process-substitution word (`>(...)` / `<(...)`), distinct from a
    quoted pathname with the same spelling (e.g. `'>(notes)'`)."""


class _GenPh(str):
    """A generated placeholder fragment whose provenance is distinct from identical literal text."""


class _CollectedSubst(str):
    """A substitution fragment already collected during word lexing so deferred
    subscript evaluation does not re-expand it; `.masked` is the exact placeholder
    or replacement text (default `"_"`) preserving word boundaries, `.prefix_starts`
    records offsets in `.masked` where a pattern replacement begins (so an unmatched
    parameter prefix could precede `[` in arithmetic), and `.alt_masked` carries the
    known literal operand of `${v:-...}` / `${v/p/r}` (including `""` for an empty
    default, distinct from `None` when no literal alternative exists)."""

    masked: str
    prefix_starts: tuple[int, ...]
    alt_choices: tuple[str, ...]
    can_be_empty: bool
    is_int: bool
    is_syntax_safe: bool
    always_alt: bool
    alt_overflow: bool
    alt_ovf_flags: int
    singleton_pieces: tuple[str, ...]

    def __new__(
        cls,
        text: str,
        masked: str = "_",
        prefix_starts: tuple[int, ...] = (),
        alt_choices: tuple[str, ...] = (),
        can_be_empty: bool = False,
        is_int: bool = False,
        is_syntax_safe: bool = False,
        always_alt: bool = False,
        alt_overflow: bool = False,
        alt_ovf_flags: int = 0,
        singleton_pieces: tuple[str, ...] = (),
    ):
        obj = super().__new__(cls, text)
        obj.masked = masked
        obj.prefix_starts = prefix_starts
        obj.alt_choices = alt_choices
        obj.can_be_empty = can_be_empty
        obj.is_int = is_int
        obj.is_syntax_safe = is_syntax_safe
        obj.always_alt = always_alt
        obj.alt_overflow = alt_overflow
        obj.alt_ovf_flags = alt_ovf_flags
        obj.singleton_pieces = singleton_pieces
        return obj


_AltMap = Mapping[str, tuple[str, ...] | int]
_AltEntries = tuple[tuple[str, tuple[str, ...] | int], ...]


class _PhSet:
    """Hashable persistent set of heredoc placeholder markers with O(1) cached hash and parent sharing."""

    __slots__ = ("_local", "_parent", "_hash")
    _local: frozenset[str]
    _parent: _PhSet | None
    _hash: int

    def __init__(self, items: Iterable[str] = (), parent: _PhSet | None = None) -> None:
        local = items if isinstance(items, frozenset) else frozenset(items)
        parent_ref = parent if (parent is not None and bool(parent)) else None
        self._local = local
        self._parent = parent_ref
        self._hash = hash((parent_ref._hash if parent_ref is not None else 0, hash(local)))

    def __bool__(self) -> bool:
        return bool(self._local) or (self._parent is not None and bool(self._parent))

    def __contains__(self, item: object) -> bool:
        cur: _PhSet | None = self
        while cur is not None:
            if item in cur._local:
                return True
            cur = cur._parent
        return False

    def __hash__(self) -> int:
        return self._hash

    def __eq__(self, other: object) -> bool:
        if self is other:
            return True
        if not isinstance(other, _PhSet) or self._hash != other._hash:
            return False
        return self._local == other._local and self._parent == other._parent

    def extend(self, items: Iterable[str]) -> _PhSet:
        local = items if isinstance(items, frozenset) else frozenset(items)
        if not local:
            return self
        return _PhSet(local, parent=self if self else None)


_EMPTY_PH_SET = _PhSet()


class _AltTable:
    """Hashable persistent `(tok, choices)` table with O(1) cached hash and parent sharing."""

    __slots__ = ("_local", "_local_map", "_parent", "_hash", "_size", "_next_alt_id")
    _local: _AltEntries
    _local_map: dict[str, tuple[str, ...] | int]
    _parent: _AltTable | None
    _hash: int
    _size: int
    _next_alt_id: int

    def __init__(
        self,
        entries: _AltEntries | Iterable[tuple[str, tuple[str, ...] | int]] = (),
        parent: _AltTable | None = None,
    ) -> None:
        local: _AltEntries = entries if isinstance(entries, tuple) else tuple(entries)
        parent_ref = parent if (parent is not None and bool(parent)) else None
        local_map = dict(local) if local else {}
        self._local = local
        self._local_map = local_map
        self._parent = parent_ref
        self._hash = hash((parent_ref._hash if parent_ref is not None else 0, hash(local)))
        if parent_ref is None:
            self._size = len(local_map)
            max_id = 0
        else:
            self._size = parent_ref._size + sum(1 for k in local_map if k not in parent_ref)
            max_id = parent_ref._next_alt_id
        for tok in local_map:
            if tok.startswith("_a") and tok.endswith("_"):
                num = tok[2:-1]
                if num.isdigit():
                    nid = int(num) + 1
                    if nid > max_id:
                        max_id = nid
        self._next_alt_id = max_id

    def __bool__(self) -> bool:
        return self._size > 0

    def __len__(self) -> int:
        return self._size

    def __contains__(self, tok: object) -> bool:
        cur: _AltTable | None = self
        while cur is not None:
            if tok in cur._local_map:
                return True
            cur = cur._parent
        return False

    def __getitem__(self, tok: str) -> tuple[str, ...] | int:
        cur: _AltTable | None = self
        while cur is not None:
            val = cur._local_map.get(tok)
            if val is not None:
                return val
            cur = cur._parent
        raise KeyError(tok)

    def get(
        self,
        tok: str,
        default: tuple[str, ...] | int | None = None,
    ) -> tuple[str, ...] | int | None:
        cur: _AltTable | None = self
        while cur is not None:
            val = cur._local_map.get(tok)
            if val is not None:
                return val
            cur = cur._parent
        return default

    def __iter__(self):
        seen: set[str] = set()
        cur: _AltTable | None = self
        while cur is not None:
            for k in cur._local_map:
                if k not in seen:
                    seen.add(k)
                    yield k
            cur = cur._parent

    def __hash__(self) -> int:
        return self._hash

    def __eq__(self, other: object) -> bool:
        if self is other:
            return True
        if not isinstance(other, _AltTable) or self._hash != other._hash:
            return False
        return self._local == other._local and self._parent == other._parent

    def extend(
        self,
        entries: _AltEntries | Iterable[tuple[str, tuple[str, ...] | int]],
    ) -> _AltTable:
        local = entries if isinstance(entries, tuple) else tuple(entries)
        if not local:
            return self
        return _AltTable(local, parent=self if self else None)


_EMPTY_ALTS = _AltTable()


_SEP = _Op(";")
_SHELLS = frozenset(("bash", "sh", "zsh", "dash", "ksh"))
_SUBSCRIPT_OPEN_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\[")
# Overlap-aware token recognizers: the closing `_` is matched via lookahead so a rejected
# lookalike (e.g. `_a9_` in `_a9_a0_`) leaves its closing `_` available to start `_a0_`.
# Prefix scanners (`_ALT_PREFIX_RE` / `_PH_PREFIX_RE`) exclude any `_aN` / `_sN` / `_nN`
# appearing in source text so a literal prefix before a generated token (`_a0` + `_a1_`)
# can never spell a registered token.
_ALT_TOKEN_RE = re.compile(r"_a\d+(?=_)")
_ANY_PH_TOKEN_RE = re.compile(r"_[asn]\d+(?=_)")
_ALT_PREFIX_RE = re.compile(r"_a\d+")
_ALT_SUFFIX_RE = re.compile(r"a\d+_")
_PH_PREFIX_RE = re.compile(r"_[sn]\d+")
_PH_SUFFIX_RE = re.compile(r"[sn]\d+_")
_COMPOUND_ASSIGN_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\+?=")


def _strip_wrappers(words: list[str]) -> list[str]:
    """`if FOO=1 timeout 5 /usr/bin/env -u X bash`: the words from the command that
    runs, through the same wrapper walk the commit reader uses."""
    k = 0
    while k < len(words) and (words[k] in _RESERVED_LEADERS
                              or ("=" in words[k] and not words[k].startswith("-"))):
        k += 1
        if words[k - 1] == "time":  # `time -p bash <<EOF`: -p and -- belong to time
            while k < len(words) and words[k] in ("-p", "--"):
                k += 1
    out, flock_script = _walk_wrappers(words[k:])
    return [] if flock_script is not None else out


def _commands(toks: list[str]) -> list[list[str]]:
    """The simple commands of a token list, split only at real operators."""
    out: list[list[str]] = [[]]
    for tok in toks:
        if isinstance(tok, _Op):
            if out[-1]:
                out.append([])
        else:
            out[-1].append(tok)
    return [c for c in out if c]


_LEX_SPECIAL = frozenset("\\'\"$`#<>& \t\n();|")
_PLAIN_WORD_RE = re.compile(r"[^\\'\"$`#<>& \t\n();|]+")
_DQUOTE_SUBST_RE = re.compile(r"\$[({\[]")


class _BashLexer:
    """Words and control operators of a bash script, read as bash reads them.

    shlex knows neither `$'...'`, a quote that spans lines, a heredoc, a comment nor a
    command substitution, and every reading built on it was wrong somewhere: a line it
    could not tokenize hid its commit (`git commit -m $'a\\';b' -n`), and a word
    starting with `$(` cut the rest of a commit off (`git commit -m "$(cat f)" -n`).
    This reads the script once, in bash's own quoting. A heredoc body is dropped, since
    bash runs none of it; the text of a substitution stays in its word, and its contents
    are read as commands too, since bash runs them. `subs` collects the text of those
    substitutions; the caller reads each as a script after the script's own.
    """

    def __init__(self, src: str, depth: int = 0, drop_case_patterns: bool = False,
                 strict_subscripts: bool = True, end: int | None = None,
                 subst_close: dict[int, tuple] | None = None,
                 param_close: dict[tuple[int, bool], int] | None = None,
                 placeholder: str = "_",
                 arith_placeholder: str | None = None,
                 heredoc_phs: tuple[tuple[str, ...] | frozenset[str] | _PhSet, tuple[str, ...] | frozenset[str] | _PhSet] = ((), ()),
                 heredoc_alts: _AltEntries | _AltTable = (),
                 heredoc_alts_map: _AltMap | None = None,
                 collect_alts: bool = False):
        if depth > _MAX_NESTING:
            raise _TooDeep
        self.depth = depth
        self.drop_case_patterns = drop_case_patterns
        self.strict_subscripts = strict_subscripts
        self.s = src
        self.n = len(src) if end is None else end
        self.i = 0
        self.toks: list[str] = []
        self.quoted_tok_idx: set[int] = set()
        self.sub_toks: list[str] = []
        self.subs: list[tuple] = []  # (script_text, origin_depth[, heredoc_phs[, heredoc_alts]])
        self.sub_unread: str = ""
        self.placeholder = placeholder
        self.arith_placeholder = placeholder if arith_placeholder is None else arith_placeholder
        self.heredoc_phs = (
            heredoc_phs[0] if isinstance(heredoc_phs[0], _PhSet) else (_PhSet(heredoc_phs[0]) if heredoc_phs[0] else _EMPTY_PH_SET),
            heredoc_phs[1] if isinstance(heredoc_phs[1], _PhSet) else (_PhSet(heredoc_phs[1]) if heredoc_phs[1] else _EMPTY_PH_SET),
        )
        self._any_phs_set = self.heredoc_phs[0]
        self._int_phs_set = self.heredoc_phs[1]
        self.heredoc_alts: _AltTable = (
            heredoc_alts
            if isinstance(heredoc_alts, _AltTable)
            else (_AltTable(heredoc_alts) if heredoc_alts else _EMPTY_ALTS)
        )
        self._heredoc_alts_map: _AltMap = (
            heredoc_alts_map if heredoc_alts_map is not None else self.heredoc_alts
        )
        self._heredoc_alts_re = _ALT_TOKEN_RE if self._heredoc_alts_map else None
        self.collect_alts = collect_alts
        # Shared close/parse caches for `$(` / `<(` / `>(` and `${...}` within the same
        # source string so nested quoted defaults/indices never re-lex or rescan quadratically.
        self.subst_close: dict[int, tuple] = {} if subst_close is None else subst_close
        self.param_close: dict[tuple[int, bool], int] = (
            {} if param_close is None else param_close
        )
        self.inner_span = 0  # bytes already accounted for by nested `_close_subst` children
        self.charged_spans: dict[int, int] = {}  # subst start -> span length counted in inner_span
        # [delim, strip, quoted, is_script]; is_script is settled when its command ends.
        self.heredocs: list[list] = []
        self.variant_heredoc_lists: list[list[list]] = []  # ordered heredoc lists from default variants
        self.cmd_heredocs: list[int] = []  # heredocs of the command being read
        self.cmd_herestrings: list[str] = []  # and its `<<<` words
        self.cmd_subscripts: list[tuple[int, str, bool]] = []  # (word_idx, rest, is_assign_shape)
        self.cmd_printf_dests: dict[int, str] = {}  # word_idx -> masked `-vNAME[...]` text
        self.pattern_masked: list[str] = []  # masked extglob fragments when self.pattern is True
        self.cmd_start_idx = 0  # index in self.toks where the current simple command started
        self.line_src_start = 0  # byte offset in self.s where the current physical line started
        self.cmd_src_start = 0  # byte offset in self.s where the current simple command started
        self.in_cond = False  # True between unquoted `[[` and unquoted `]]` (preserved across && / ||)
        self.cond_closed_in_cmd = False  # set only on unquoted `]]` in end_word()
        self.cond_has_lhs = False  # True once a left operand has been seen in the current `[[` clause
        self.cond_expect_rhs = False  # True right after an unquoted binary comparison op inside `[[`
        self.cond_expect_unary = False  # True right after an unquoted unary predicate op inside `[[`
        self.herestring_next = False
        self.skip_operand = False
        self.stop_paren = False  # lex only up to the `)` that closes a substitution
        # False in a lexer that only finds where a substitution closes: what it would
        # collect is read again from the body, and collecting it here too made the
        # work grow exponentially with nesting (`"a[$("a[$(...)]")]"`).
        self.collect = True
        # The `)` matching each `(` a `_close` scan has passed. A later scan from inside
        # one is that scan's continuation, so it is answered from here: `(( (( ... ) ) ) )`
        # rescanned the nest once per opener (8.5 s at 5500).
        self.paren_match: dict[int, int] = {}
        self.stop_at = -1
        self.parens = 0
        self.cases = 0
        # Within a case: 1 its subject is next, 2 `in` is next, 3 a pattern list starts
        # (where only `esac` is a keyword), 4 inside one (after `(`, `|` or a word, where
        # `esac` is a pattern too); `)` ends it. 0 elsewhere.
        self.case_state = 0
        self.word_quoted = False
        self.pattern = False  # an extglob interior: `#` is text, not a comment
        self.compound = False  # inside `a=( ... )`, whose `[key]=v` elements are subscripts
        self.compound_start = 0  # index of the first element token of the open `a=( ... )`
        self.cond_regex = False  # the next `[[ ]]` operand is the regex after `=~`
        self._cond_pre = None  # (command start, words checked, ruled out, after `time`) for `[[`
        self.cmd_has_printf = False  # this command has an attached `-vNAME[...]` word (printf -v)
        self.regex_depth = 0  # open parentheses inside that regex operand

    def _expand(self, text: str, depth: int = 0, single_quotes: bool = False,
                dquotes: bool = False, start: int = 0, end: int | None = None,
                share_cache: bool = False, split_slash: bool = False,
                nested_dquote: bool | None = None,
                force_expand: bool = False,
                need_mask: bool = False,
                heredoc_escapes: bool = False,
                placeholder: str | None = None,
                arith_placeholder: str | None = None,
                alt_out: list[str] | None = None,
                empty_out: list[bool] | None = None,
                token_alts_out: list[tuple[str, tuple[str, ...] | int]] | None = None,
                overflow_out: list[int] | None = None,
                ph_out: list[str] | None = None,
                singleton_pieces_out: list[tuple[str, ...]] | None = None) -> tuple[str, tuple[int, ...]]:
        """Collect the commands inside `_expansions(...)` unless this lexer only finds a close.
        Returns `(masked, prefix_starts)`; when `need_mask` is False, skips building the
        masked string and offset table (collection-only callers such as data heredocs)."""
        ph = self.placeholder if placeholder is None else placeholder
        aph = self.arith_placeholder if arith_placeholder is None else arith_placeholder
        if self.collect:
            (
                subs, sub_toks, sub_unread, masked, prefix_starts, child_spans,
                alt_variants, can_be_empty, token_alts, op_ovf_flags,
            ) = _expansions(
                text,
                depth,
                single_quotes=single_quotes,
                dquotes=dquotes,
                drop_case_patterns=self.drop_case_patterns,
                strict_subscripts=self.strict_subscripts,
                start=start,
                end=end,
                subst_close=self.subst_close if share_cache else None,
                param_close=self.param_close if share_cache else None,
                split_slash=split_slash,
                nested_dquote=nested_dquote,
                force_expand=force_expand,
                need_mask=need_mask,
                heredoc_escapes=heredoc_escapes,
                placeholder=ph,
                arith_placeholder=aph,
                heredoc_phs=self.heredoc_phs,
                heredoc_alts=self.heredoc_alts,
                heredoc_alts_map=self._heredoc_alts_map,
                collect_alts=self.collect_alts,
                ph_out=ph_out,
                singleton_pieces_out=singleton_pieces_out,
            )
            if subs:
                self.subs.extend(subs)
            if sub_toks:
                self.sub_toks.extend(sub_toks)
            if not self.sub_unread and sub_unread:
                self.sub_unread = sub_unread
            if share_cache and text is self.s and child_spans:
                for pos, span in child_spans.items():
                    if pos not in self.charged_spans:
                        self.charged_spans[pos] = span
                        self.inner_span += span
            if alt_out is not None and alt_variants:
                alt_out.extend(alt_variants)
            if empty_out is not None:
                empty_out.append(can_be_empty)
            if token_alts_out is not None and token_alts:
                token_alts_out.extend(token_alts)
            if overflow_out is not None and op_ovf_flags >= 0:
                overflow_out.append(op_ovf_flags)
            return masked, prefix_starts
        return ph, ()

    def _scan_arith_subscripts(self, masked: str, prefix_starts: tuple[int, ...] = ()) -> None:
        """Inspect an exact masked arithmetic operand for deferred indexed-array references
        (`name[...]`) produced by quoted parameter replacements. Uses `find("[")` with a
        `pos`-bounded backward identifier check (plus `prefix_starts` for partial replacements
        whose unmatched parameter prefix could precede `[`) so scanning stays O(N) while
        subscript bodies are always parsed from exact, unmutated text."""
        if not self.collect or "[" not in masked or ("$" not in masked and "`" not in masked):
            return
        prefix_set = frozenset(prefix_starts)
        pos = 0
        n = len(masked)
        masked_lx: _BashLexer | None = None
        while pos < n:
            idx = masked.find("[", pos)
            if idx < 0:
                break
            has_prefix = idx in prefix_set
            if not has_prefix:
                j = idx
                while j > pos and (masked[j - 1].isalnum() or masked[j - 1] == "_"):
                    j -= 1
                has_prefix = j < idx and (masked[j].isalpha() or masked[j] == "_")
            if has_prefix:
                if masked_lx is None:
                    masked_lx = _BashLexer(
                        masked,
                        self.depth + 1,
                        drop_case_patterns=self.drop_case_patterns,
                        strict_subscripts=self.strict_subscripts,
                        heredoc_phs=self.heredoc_phs,
                        heredoc_alts=self.heredoc_alts,
                        heredoc_alts_map=self._heredoc_alts_map,
                    )
                close = masked_lx._close(idx + 1, "[", "]")
                end = close if close >= 0 else n
                masked_lx._expand(masked, self.depth + 1, start=idx + 1, end=end, share_cache=True)
                pos = (close + 1) if close >= 0 else n
            else:
                pos = idx + 1
        if masked_lx is not None:
            if masked_lx.subs:
                self.subs.extend(masked_lx.subs)
            if masked_lx.sub_toks:
                self.sub_toks.extend(masked_lx.sub_toks)
            if not self.sub_unread and masked_lx.sub_unread:
                self.sub_unread = masked_lx.sub_unread

    def _expand_arith(self, text: str, start: int = 0, end: int | None = None,
                      share_cache: bool = False,
                      nested_dquote: bool | None = None) -> tuple[str, tuple[int, ...]]:
        """Collect commands from an arithmetic operand (`$((...))`, `((...))`, `${a[...]}`,
        `${a:off:len}`) and inspect the masked result for deferred `name[...]` indexed-array
        references produced by quoted parameter replacements."""
        masked, prefix_starts = self._expand(
            text,
            self.depth + 1,
            dquotes=True,
            single_quotes=False,
            start=start,
            end=end,
            share_cache=share_cache,
            nested_dquote=nested_dquote,
            force_expand=True,
            need_mask=True,
        )
        self._scan_arith_subscripts(masked, prefix_starts)
        return masked, prefix_starts

    def _subscript(self, text: str, word_idx: int = 0) -> None:
        """`a['$(cmd)']=x`, `unset 'a[$(cmd)]'`, `read a'[$''(cmd)]'`: an array subscript
        runs its substitutions through quotes. Which words name an array is not in the
        text, and where a subscript ends is decided by quotes already removed here, so a
        quoted word that opens with `name[` is read whole as running them (a false
        refusal at worst). A prompt '[review-kind: x] ...' opens with no name."""
        m = _SUBSCRIPT_OPEN_RE.match(text)
        if m:
            rest = text[m.end():]
            if self.strict_subscripts:
                self._expand(rest, self.depth + 1)
            elif self.collect:
                is_assign = "]=" in rest or "]+=" in rest
                self.cmd_subscripts.append((word_idx, rest, is_assign))
        elif self.compound and text.startswith("["):  # `a=( ['$(cmd)']=x )`
            self._expand(text[1:], self.depth + 1)

    def _case_word(self, text: str) -> None:
        """Follow `case WORD in PATTERN) ... ;; esac` so that a pattern's `)` is not
        read as the end of the substitution. A quoted word is never a keyword."""
        keyword = not self.word_quoted
        command = not self.toks or isinstance(self.toks[-1], _Op) or self.toks[-1] in _RESERVED_LEADERS
        if self.case_state == 1:
            self.case_state = 2
        elif self.case_state == 2:
            self.case_state = 3 if keyword and text == "in" else 2
        elif self.case_state == 3:
            if keyword and text == "esac":
                self.cases -= 1
                self.case_state = 0
            else:
                self.case_state = 4
        elif self.case_state == 4:
            pass  # a pattern word, whatever it spells
        elif keyword and command and text == "case":
            self.cases += 1
            self.case_state = 1
        elif keyword and command and text == "esac" and self.cases:
            self.cases -= 1

    def _close_subst(self, i: int, nest: int = 0, collect: bool | None = None) -> int:
        """Index of the `)` closing a `$(` or `<(` whose body starts at `i`, or -1. The
        body is read by the lexer itself, so a `)` in a comment, a heredoc, a quote or a
        case pattern closes nothing, as in bash.

        Always parses the body once and caches `(stop_at, toks, sub_toks, subs, sub_unread,
        complete, own_bytes)` in `self.subst_close[i]`, merging into `self` only when
        `do_collect` is True so both direct nesting and quoted defaults/indices lex each
        substitution body once while charging only each level's own non-nested bytes."""
        if self.depth + nest > _MAX_NESTING:
            raise _TooDeep
        do_collect = self.collect if collect is None else collect
        cached = self.subst_close.get(i)
        if cached is not None:
            stop_at, toks, sub_toks, subs, sub_unread, complete, own_bytes, unread_i = cached
            if do_collect:
                if i not in self.charged_spans:
                    self.charged_spans[i] = stop_at - i
                    self.inner_span += stop_at - i
                _charge_reread(own_bytes)
                if toks:
                    self.sub_toks.append(_SEP)
                    self.sub_toks.extend(toks)
                if sub_toks:
                    self.sub_toks.extend(sub_toks)
                if subs:
                    self.subs.extend(subs)
                if not self.sub_unread:
                    if not complete:
                        self.sub_unread = self.s[unread_i:stop_at]
                    elif sub_unread:
                        self.sub_unread = sub_unread
            return stop_at
        sub = _BashLexer(
            self.s,
            self.depth + nest + 1,
            drop_case_patterns=self.drop_case_patterns,
            strict_subscripts=self.strict_subscripts,
            end=self.n,
            subst_close=self.subst_close,
            param_close=self.param_close,
            heredoc_phs=self.heredoc_phs,
            heredoc_alts=self.heredoc_alts,
            heredoc_alts_map=self._heredoc_alts_map,
        )
        sub.i, sub.stop_paren, sub.collect = i, True, True
        sub.line_src_start = i
        sub.cmd_src_start = i
        complete = sub.lex()
        if sub.stop_at < 0:
            return -1
        own_bytes = max(0, (sub.stop_at - i) - sub.inner_span)
        self.subst_close[i] = (
            sub.stop_at, sub.toks, sub.sub_toks, sub.subs, sub.sub_unread,
            complete, own_bytes, sub.i,
        )
        if do_collect:
            if i not in self.charged_spans:
                self.charged_spans[i] = sub.stop_at - i
                self.inner_span += sub.stop_at - i
            _charge_reread(own_bytes)
            if sub.toks:
                self.sub_toks.append(_SEP)
                self.sub_toks.extend(sub.toks)
            if sub.sub_toks:
                self.sub_toks.extend(sub.sub_toks)
            if sub.subs:
                self.subs.extend(sub.subs)
            if not self.sub_unread:
                if not complete:
                    self.sub_unread = self.s[sub.i:sub.stop_at]
                elif sub.sub_unread:
                    self.sub_unread = sub.sub_unread
        return sub.stop_at

    def _close_dollar_paren(self, i: int, nest: int = 0) -> int:
        """Index of the closing `)` of `$((...))` or `$(...)` starting at `i` (at `$`),
        or -1. Checks arithmetic `$((...))` first so `<<` bit shifts are never misread
        as heredocs, falling back to command substitution `$(...)` if not closed by `))`."""
        s = self.s
        if s.startswith("$((", i):
            k = self._close(i + 3, "(", ")", nest=nest + 1)
            if k >= 0 and k + 1 < self.n and s[k + 1] == ")":
                return k + 1
        return self._close_subst(i + 2, nest + 1, collect=False)

    def _close(self, i: int, open_ch: str, close_ch: str, nest: int = 0,
               single_quotes: bool = True, nested_dquote: bool = False) -> int:
        """Index of the `close_ch` matching an `open_ch` just before `i`, or -1. A double
        quote holds its own substitutions, whose parentheses and quotes are their own."""
        if self.depth + nest > _MAX_NESTING:
            raise _TooDeep
        parens = open_ch == "("
        if parens and i - 1 in self.paren_match:
            return self.paren_match[i - 1]
        opened = [i - 1]
        s, n, depth = self.s, self.n, 1
        while i < n:
            ch = s[i]
            if ch == "\\":
                i += 2
                continue
            if single_quotes and s.startswith("$'", i):  # $'it\\'s': an escaped quote does not close it
                _text, i = self._ansi_c_fragment(i)
                if i < 0:
                    return -1
                continue
            if single_quotes and ch == "'":
                k = s.find("'", i + 1, n)
                if k < 0:
                    return -1
                i = k + 1
                continue
            if open_ch == "{" and s.startswith("$(", i):
                k = self._close_dollar_paren(i, nest)
                if k < 0:
                    return -1
                i = k + 1
                continue
            if open_ch == "{" and s.startswith("${", i):
                k = self._close_param(i + 2, in_dquote=nested_dquote, nest=nest + 1)
                if k < 0:
                    return -1
                i = k + 1
                continue
            if ch == '"':
                k = i + 1
                while k < n and s[k] != '"':
                    if s[k] == "\\":
                        k += 2
                    elif s.startswith("$(", k):
                        k = self._close_dollar_paren(k, nest)
                        if k < 0:
                            return -1
                        k += 1
                    elif s.startswith("${", k):
                        k = self._close_param(k + 2, in_dquote=True, nest=nest + 1)
                        if k < 0:
                            return -1
                        k += 1
                    elif s[k] == "`":
                        k = s.find("`", k + 1, n)
                        if k < 0:
                            return -1
                        k += 1
                    else:
                        k += 1
                if k >= n:
                    return -1
                i = k + 1
                continue
            if ch == open_ch:
                depth += 1
                if parens:
                    opened.append(i)
            elif ch == close_ch:
                depth -= 1
                if parens:
                    self.paren_match[opened.pop()] = i
                if depth == 0:
                    return i
            i += 1
        return -1

    def _param_header(self, i: int, in_dquote: bool, nest: int = 0):
        """Parse the `${...}` header starting at `i` (just after `${`).
        Returns `None` if an array subscript `[` is unclosed, otherwise
        `(has_prefix, name_start, name_end, sub_end, p, op_ch, p_after_op, op_next, arithmetic, sq)`."""
        s, n = self.s, self.n
        p = _skip_line_cont(s, i, n)
        prefix_ch = ""
        if p < n and s[p] in "!#":
            p1 = _skip_line_cont(s, p + 1, n)
            # `!` (indirection) and `#` (length) are prefixes only before a parameter
            # name or `@`/`*`; before an operator (`-`, `:`, `+`, `?`, `=`, `#`, `%`,
            # `/`, `^`, `,`) or `}`, `!` and `#` are the special parameters `$!` / `$#`.
            if p1 < n and (s[p1].isalnum() or s[p1] in "_@*"):
                prefix_ch = s[p]
                p = p1
        name_start = p
        while p < n and (s[p].isalnum() or s[p] == "_"):
            p = _skip_line_cont(s, p + 1, n)
        if p == name_start and p < n and s[p] in "#?$!@*-0123456789":
            p = _skip_line_cont(s, p + 1, n)
        name_end = p
        sub_end = -1
        if p < n and s[p] == "[":  # ${x[0]#p}: the subscript belongs to the name
            close = self._close(p + 1, "[", "]", nest=nest + 1)  # quote-aware, sharing subst_close
            if close < 0:
                return None
            sub_end = close
            p = _skip_line_cont(s, close + 1, n)
        op_ch = s[p] if p < n else ""
        p_after_op = _skip_line_cont(s, p + 1, n) if p < n else n
        op_next = s[p_after_op] if p_after_op < n else ""
        pattern = op_ch in ("#", "%", "/", "^", ",")
        # ${a:off:len} is arithmetic, which runs substitutions through any quotes.
        arithmetic = op_ch == ":" and op_next not in ("-", "=", "?", "+")
        sq = not arithmetic and (pattern or not in_dquote)
        # Nested `${...}` inherits double-quote context only when neither pattern nor
        # arithmetic substring context has enabled single-quote parsing inside the operand.
        nested_dquote = in_dquote and not pattern and not arithmetic
        return (
            prefix_ch, name_start, name_end, sub_end, p, op_ch, p_after_op, op_next,
            arithmetic, sq, nested_dquote,
        )

    def _close_param(self, i: int, in_dquote: bool, nest: int = 0) -> int:
        """Index of the `}` matching `${` just before `i`, using its own operator's quote rules."""
        if self.depth + nest > _MAX_NESTING:
            raise _TooDeep
        key = (i, in_dquote)
        if key in self.param_close:
            return self.param_close[key]
        hdr = self._param_header(i, in_dquote, nest)
        if hdr is None:
            return -1
        _, _, _, _, p, _, _, _, _, sq, nested_dquote = hdr
        k = self._close(p, "{", "}", nest=nest, single_quotes=sq, nested_dquote=nested_dquote)
        if k >= 0:
            self.param_close[key] = k
        return k

    def _subst(self, i: int, word: list[str], in_dquote: bool = False,
               tick_dquote: bool | None = None, force_expand: bool = False) -> int:
        """`$(`, `$((`, `${` or a backtick at `i`; returns the index after it, or -1.
        Outside double quotes a single quote inside `${...}` quotes; inside, it is text.
        When `force_expand` is True (inside an enclosing arithmetic context such as
        `${a:off}`), brace closing still uses `in_dquote` while command collection
        expands substitutions through single quotes."""
        s = self.s
        if s.startswith("$((", i):
            k = self._close(i + 3, "(", ")")
            if k < 0 or k + 1 >= self.n or s[k + 1] != ")":
                k = self._close_subst(i + 2)
                if k < 0:
                    return -1
                word.append(_CollectedSubst(s[i:k + 1], masked=self.placeholder))
                return k + 1
            word.append(_CollectedSubst(s[i:k + 2], masked=self.arith_placeholder, is_int=True))  # arithmetic: only the substitutions inside run
            self._expand_arith(s, start=i + 3, end=k, share_cache=True, nested_dquote=False)
            return k + 2
        if s.startswith("$[", i):
            # Legacy Bash bracket arithmetic (`$[expr]`): evaluates to an integer like
            # `$((expr))` and executes any nested substitutions inside.
            k = self._close(i + 2, "[", "]")
            if k < 0:
                return -1
            word.append(_CollectedSubst(s[i:k + 1], masked=self.arith_placeholder, is_int=True))
            self._expand_arith(s, start=i + 2, end=k, share_cache=True, nested_dquote=False)
            return k + 1
        if s.startswith("$(", i):
            k = self._close_subst(i + 2)
            if k < 0:
                return -1
            word.append(_CollectedSubst(s[i:k + 1], masked=self.placeholder))
            return k + 1
        if s.startswith("${", i):
            # ${x:-$(cmd)} runs cmd; ${x:-'$(cmd)'} does not, unless inside "...". A
            # pattern (${x#p} ${x%p} ${x/p/r} ${x^p} ${x,p}) quotes with '...' even there.
            # Parse the parameter header before locating the closing `}` so `_close` uses
            # the operator's quoting rules (inside `"..."`, a single quote in `${#-'}` is
            # literal and must not swallow the closing `}`). Unquoted `\\\n` line
            # continuations are skipped while keeping original source offsets.
            hdr = self._param_header(i + 2, in_dquote)
            if hdr is None:
                return -1
            (
                prefix_ch, name_start, name_end, sub_end, p, op_ch, p_after_op, op_next,
                arithmetic, sq, nested_dquote,
            ) = hdr
            key = (i + 2, in_dquote)
            k = self.param_close.get(key, -2)
            if k == -2:
                k = self._close(p, "{", "}", single_quotes=sq, nested_dquote=nested_dquote)
                if k >= 0:
                    self.param_close[key] = k
            if k < 0:
                return -1
            if not self.collect:
                word.append(s[i:k + 1])
                return k + 1  # only its end was wanted; what runs inside is read elsewhere
            if sub_end >= 0:
                # An indexed array's subscript is arithmetic and runs its substitutions
                # through any quotes; an associative one does not. The array's type is not
                # in the text, so the subscript is read as running them (a false refusal).
                self._expand_arith(
                    s, start=name_end + 1, end=sub_end, share_cache=True, nested_dquote=False,
                )
            if p >= k:
                op_ch = ""
                op_next = ""
            elif p_after_op >= k:
                op_next = ""
            # Only default/alt operands (`:-`, `:=`, `:+` and their colon-less forms)
            # and the replacement half of `${v/pat/rep}` can emit literal operand text into
            # an enclosing array subscript. Error diagnostics (`?`, `:?`) abort before the
            # command runs, and removal/case/slice operators (`#`, `%`, `^`, `,`, `:off:len`)
            # only match or slice `$v`, so their deferred result is masked as `"_"`.
            emits_operand = op_ch in ("-", "=", "+") or (
                op_ch == ":" and op_next in ("-", "=", "+")
            )
            prefix_starts: tuple[int, ...] = ()
            alt_choices: tuple[str, ...] = ()
            # `#` (length), bare numeric special params (`${#}`, `${?}`, `${$}`), and `:?`
            # (abort when unset/empty) can never deliver an empty string to an inner shell;
            # `!` (indirection) CAN expand to empty when its target is unset or empty.
            is_length = prefix_ch == "#"
            is_num_special = (
                not prefix_ch
                and name_start < k
                and name_end == name_start + 1
                and s[name_start] in "#?$"
            )
            is_safe_special = (
                not prefix_ch
                and name_start < k
                and name_end == name_start + 1
                and s[name_start] in "!-"
            )
            is_req_nonempty = op_ch == ":" and op_next == "?"
            can_be_empty = not (is_length or (is_num_special and not op_ch) or is_req_nonempty)
            is_int = is_length or (is_num_special and not op_ch)
            always_alt = False
            alt_overflow = False
            alt_ovf_flags = 0
            singleton_pieces: tuple[str, ...] = ()
            if op_ch == "/":
                can_be_empty = True
                is_int = False
                pat_start = (
                    _skip_line_cont(s, p_after_op + 1, k)
                    if op_next in ("/", "#", "%")
                    else p_after_op
                )
                rep_alts: list[str] = []
                rep_ovf: list[int] = []
                rep_pieces: list[tuple[str, ...]] = []
                masked_rep, rep_prefixes = self._expand(
                    s,
                    self.depth + 1,
                    dquotes=False,
                    single_quotes=sq,
                    start=pat_start,
                    end=k,
                    share_cache=True,
                    split_slash=True,
                    nested_dquote=nested_dquote,
                    need_mask=True,
                    alt_out=rep_alts if self.collect_alts else None,
                    overflow_out=rep_ovf if self.collect_alts else None,
                    singleton_pieces_out=rep_pieces if self.collect_alts else None,
                )
                # Keep the exact replacement text in `.masked` and record offset 0 (plus
                # any nested replacement boundaries) in `.prefix_starts` so arithmetic
                # array-reference scanning knows an unmatched prefix of `$v` could precede `[`.
                masked_val = masked_rep or self.placeholder
                alt_overflow = bool(rep_ovf)
                alt_ovf_flags = rep_ovf[0] if rep_ovf else 0
                singleton_pieces = rep_pieces[0] if rep_pieces else ()
                alt_choices = () if alt_overflow else tuple(dict.fromkeys(rep_alts or [masked_rep]))
                if masked_rep:
                    prefix_starts = (0,) + tuple(o for o in rep_prefixes if o > 0)
            else:
                # `$#`, `$?`, and `$$` are always set to nonempty decimal integers, so
                # unset/empty fallback operands (`-`, `:-`, `=`, `:=`, `?`, `:?`) never
                # execute in Bash.
                unreachable_default = (
                    is_num_special
                    and (op_ch in ("-", "=", "?") or (op_ch == ":" and op_next in ("-", "=", "?")))
                )
                if unreachable_default:
                    masked_val = self.arith_placeholder
                    can_be_empty = False
                    is_int = True
                else:
                    two_char = op_ch == ":" and op_next in ("-", "=", "?", "+")
                    known_op = op_ch in ("-", "=", "?", "+", ":", "#", "%", "^", ",", "@")
                    if two_char:
                        tail_start = _skip_line_cont(s, p_after_op + 1, k)
                    elif known_op:
                        tail_start = p_after_op
                    else:
                        tail_start = p
                    tail_empty: list[bool] = []
                    tail_alts: list[str] = []
                    tail_ovf: list[int] = []
                    tail_pieces: list[tuple[str, ...]] = []
                    if arithmetic:
                        masked_tail, tail_prefixes = self._expand_arith(
                            s,
                            start=tail_start,
                            end=k,
                            share_cache=True,
                            nested_dquote=nested_dquote,
                        )
                    else:
                        arith_operand = force_expand and emits_operand
                        eval_sq = False if arith_operand else sq
                        masked_tail, tail_prefixes = self._expand(
                            s,
                            self.depth + 1,
                            dquotes=arith_operand,
                            single_quotes=eval_sq,
                            start=tail_start,
                            end=k,
                            share_cache=True,
                            nested_dquote=nested_dquote,
                            force_expand=arith_operand,
                            need_mask=emits_operand,
                            alt_out=tail_alts if (emits_operand and self.collect_alts) else None,
                            empty_out=tail_empty,
                            overflow_out=tail_ovf if (emits_operand and self.collect_alts) else None,
                            singleton_pieces_out=tail_pieces if (emits_operand and self.collect_alts) else None,
                        )
                    if emits_operand:
                        masked_val = masked_tail or self.placeholder
                        alt_overflow = bool(tail_ovf)
                        alt_ovf_flags = tail_ovf[0] if tail_ovf else 0
                        singleton_pieces = tail_pieces[0] if tail_pieces else ()
                        alt_choices = () if alt_overflow else tuple(dict.fromkeys(tail_alts or [masked_tail]))
                        prefix_starts = tail_prefixes if masked_tail else ()
                        is_plus = op_ch == "+" or (op_ch == ":" and op_next == "+")
                        if is_plus:
                            always_alt = True
                            can_be_empty = (
                                bool(tail_empty and tail_empty[0]) if is_num_special else True
                            )
                        elif op_ch == ":" and op_next in ("-", "="):
                            can_be_empty = bool(tail_empty and tail_empty[0])
                        else:
                            can_be_empty = True
                    else:
                        masked_val = self.arith_placeholder if is_int else self.placeholder
            word.append(
                _CollectedSubst(
                    s[i:k + 1], masked=masked_val, prefix_starts=prefix_starts,
                    alt_choices=alt_choices, can_be_empty=can_be_empty, is_int=is_int,
                    is_syntax_safe=(is_int or is_safe_special), always_alt=always_alt,
                    alt_overflow=alt_overflow, alt_ovf_flags=alt_ovf_flags,
                    singleton_pieces=(
                        (_GenPh(self.arith_placeholder),) if is_int else singleton_pieces
                    ),
                ),
            )
            return k + 1
        k = i + 1  # a backtick
        while k < self.n and s[k] != "`":
            k += 2 if s[k] == "\\" else 1
        if k >= self.n:
            return -1
        # In backticks a backslash quotes only `$`, a backtick and itself (and `"` within
        # double quotes); bash removes it before the body is parsed, so `\\-n` is `-n`.
        dq = in_dquote if tick_dquote is None else tick_dquote  # a heredoc body is not "..."
        quoted = r'\\([\\$`"])' if dq else r"\\([\\$`])"
        self.subs.append((re.sub(quoted, r"\1", s[i + 1:k]), self.depth + 1))
        word.append(_CollectedSubst(s[i:k + 1], masked=self.placeholder))
        return k + 1

    def _ansi_c_fragment(self, i: int) -> tuple[str, int]:
        """The decoded text of the `$'...'` starting at `i`, and the index after it; -1 if
        unterminated. A NUL ends the fragment's text, as in bash, where `$'a\\0b'c` is `ac`."""
        s, n, k = self.s, self.n, i + 2
        out: list[str] = []
        while k < n and s[k] != "'":
            if s[k] == "\\" and k + 1 < n:
                text, k = _ansi_c_escape(s, k)
                out.append(text)
            else:
                out.append(s[k])
                k += 1
        if k >= n:
            return "", -1
        return "".join(out).split("\0", 1)[0], k + 1

    def _heredoc_word(self) -> None:
        s, n = self.s, self.n
        self.i = _skip_line_cont(s, self.i, n)
        strip = s.startswith("-", self.i)
        if strip:
            self.i += 1
        while self.i < n:
            if s[self.i] in " \t":
                self.i += 1
            elif s.startswith("\\\n", self.i):
                self.i += 2
            else:
                break
        delim: list[str] = []
        quoted = False
        while self.i < n and s[self.i] not in " \t\n;&|()<>":
            ch = s[self.i]
            if s.startswith("$'", self.i):  # $'E\\x4fF' is EOF
                text, k = self._ansi_c_fragment(self.i)
                quoted = True
                delim.append(text)
                self.i = k if k >= 0 else n
                continue
            if s.startswith('$"', self.i):
                self.i += 1  # $"EOF": the quotes go, so does the dollar
                continue
            if s.startswith("\\\n", self.i):  # a line continuation is removed, not quoting
                self.i += 2
                continue
            if ch in "'\"\\":
                quoted = True
            if ch == "'":
                k = s.find(ch, self.i + 1, n)
                if k < 0:
                    k = n
                delim.append(s[self.i + 1:k])
                self.i = k + 1
            elif ch == '"':  # inside double quotes a backslash escapes " \\ $ and `
                k = self.i + 1
                while k < n and s[k] != '"':
                    if s.startswith("\\\n", k):  # a line continuation goes, here too
                        k += 2
                        continue
                    if s[k] == "\\" and k + 1 < n and s[k + 1] in '"\\$`':
                        k += 1
                    delim.append(s[k])
                    k += 1
                self.i = k + 1
            elif ch == "\\" and self.i + 1 < n:
                delim.append(s[self.i + 1])
                self.i += 2
            else:
                delim.append(ch)
                self.i += 1
        self.heredocs.append(["".join(delim), strip, quoted, False])
        self.cmd_heredocs.append(len(self.heredocs) - 1)

    def _cmd_raw_words(self) -> list[str]:
        words: list[str] = []
        for tok in reversed(self.toks):
            if isinstance(tok, _Op):
                break
            words.append(tok)
        words.reverse()
        return words

    def _expand_deferred_subscripts(
        self,
        raw: list[str] | None = None,
        orig_idxs: list[int] | None = None,
    ) -> None:
        if raw is None:
            raw = self._cmd_raw_words()
        if not raw:
            return
        orig_to_alt = (
            {oi: ai for ai, oi in enumerate(orig_idxs) if oi >= 0}
            if orig_idxs is not None
            else None
        )
        # Find where leading grammar heads and assignment words end.
        k = 0
        while k < len(raw) and (raw[k] in _RESERVED_LEADERS
                                or ("=" in raw[k] and not raw[k].startswith("-"))):
            k += 1
        prefix_end = k
        cmd_words = _strip_wrappers(raw)
        head = cmd_words[0].rsplit("/", 1)[-1] if cmd_words else ""
        head_pos = len(raw) - len(cmd_words) if cmd_words else len(raw)

        # Indices in `raw` that printf -v consumes as a variable-name operand.
        printf_v_indices: set[int] = set()
        if head == "printf":
            j = head_pos + 1
            while j < len(raw) and raw[j].startswith("-") and raw[j] != "--":
                opt = raw[j]
                if opt == "-v":
                    if j + 1 < len(raw):
                        printf_v_indices.add(j + 1)
                        j += 2
                        continue
                elif opt.startswith("-v") and len(opt) > 2:
                    # Attached destination: `printf -v'arr[$(cmd)]' '%s' ok`
                    # Use the placeholder-masked text so substitutions already collected
                    # during word lexing are not expanded again.
                    orig_j = orig_idxs[j] if orig_idxs is not None else j
                    dest = self.cmd_printf_dests.get(orig_j, opt)[2:]
                    m = _SUBSCRIPT_OPEN_RE.match(dest)
                    if m:
                        self._expand(dest[m.end():], self.depth + 1)
                j += 1

        eval_all = head in ("unset", "declare", "typeset", "local", "export", "readonly",
                            "read", "let", "mapfile", "readarray")
        arith_ops = ("-eq", "-ne", "-lt", "-le", "-gt", "-ge")
        in_cond_expr = self.in_cond or head == "[["

        for word_idx, rest, is_assign in self.cmd_subscripts:
            eff_idx = word_idx if orig_to_alt is None else orig_to_alt.get(word_idx, -1)
            if eff_idx < 0:
                continue
            if is_assign and eff_idx < prefix_end:
                self._expand(rest, self.depth + 1)
            elif eval_all and eff_idx > head_pos:
                self._expand(rest, self.depth + 1)
            elif head == "printf" and eff_idx in printf_v_indices:
                self._expand(rest, self.depth + 1)
            elif in_cond_expr:
                prev_tok = raw[eff_idx - 1] if eff_idx > 0 else ""
                next_tok = raw[eff_idx + 1] if eff_idx + 1 < len(raw) else ""
                if prev_tok == "-v" or prev_tok in arith_ops or next_tok in arith_ops:
                    self._expand(rest, self.depth + 1)
            elif head in ("[", "test") and eff_idx > head_pos:
                prev_tok = raw[eff_idx - 1] if eff_idx > head_pos + 1 else ""
                if prev_tok == "-v":
                    self._expand(rest, self.depth + 1)

    def _expand_line_syntax_variants(self, line_end: int) -> None:
        """Expand syntax-bearing outer-heredoc placeholders across the whole physical
        line `self.s[self.line_src_start:line_end]` so Bash lexical state (comments,
        quotes, and ordered heredoc headers) is preserved across command separators."""
        if not (
            self.collect
            and self._heredoc_alts_re is not None
            and line_end > self.line_src_start
        ):
            return
        if not self._heredoc_alts_re.search(self.s, self.line_src_start, line_end):
            return
        src_variants, subst_keys = _expand_syntax_src_variants(
            self.s,
            self.line_src_start,
            line_end,
            self._heredoc_alts_map,
            self._heredoc_alts_re,
            self.subst_close,
            self.param_close,
        )
        if not src_variants:
            return
        seen_vh: set[tuple] = set()
        for vsrc, v_rem_alts in src_variants:
            _charge_reread(len(vsrc))
            v_toks, v_unread, v_heredocs = _relex_heredoc_variant(
                vsrc,
                self.depth + 1,
                self.drop_case_patterns,
                self.strict_subscripts,
                self.heredoc_phs,
                v_rem_alts,
            )
            if v_unread:
                raise _TooDeep
            if v_toks:
                self.sub_toks.append(_SEP)
                self.sub_toks.extend(v_toks)
            vh_key = tuple(tuple(h) for h in v_heredocs)
            if vh_key not in seen_vh:
                seen_vh.add(vh_key)
                self.variant_heredoc_lists.append(v_heredocs)

    def _end_command(self) -> None:
        """A simple command ended. When it is a shell reading its script from stdin
        (`bash <<EOF`, `bash -s -- a <<EOF`), EVERY heredoc it has is read as a script.
        Which one bash reads depends on descriptor plumbing (`3<<E <&3-`, `<&"3"`, a
        later `<file`) that this reader does not model, so it does not guess: a data
        heredoc that holds a commit is refused (one retry), a script is never missed."""
        alt_cmds: list[tuple[list[str], list[int]]] = []
        ws_variant_is_shell = False
        if (
            self.collect
            and self._heredoc_alts_re is not None
            and self.cmd_start_idx < len(self.toks)
        ):
            raw_words = self.toks[self.cmd_start_idx:]
            raw_quoted = [
                (self.cmd_start_idx + idx) in self.quoted_tok_idx
                for idx in range(len(raw_words))
            ]
            has_unquoted_structural = any(
                not raw_quoted[idx]
                and any(
                    (isinstance(ch, int) and bool(ch & 24))
                    or (
                        isinstance(ch, tuple)
                        and any(
                            any(c in _SHELL_GRAMMAR_CHARS for c in s_ch)
                            or _choice_has_comment(s_ch, tok_start == 0)
                            or (
                                w.startswith("#", tok_end)
                                and (
                                    (bool(s_ch) and s_ch[-1] in " \t")
                                    or (tok_start == 0 and s_ch == "")
                                )
                            )
                            for s_ch in ch
                        )
                    )
                    for tok_start, tok_end, tok in _iter_alt_tokens(
                        w, self._heredoc_alts_re, self._heredoc_alts_map,
                    )
                    for ch in (self._heredoc_alts_map[tok],)
                )
                for idx, w in enumerate(raw_words)
            )
            if not has_unquoted_structural:
                ws_variants, ws_keys = _expand_syntax_src_variants(
                    self.s,
                    self.cmd_src_start,
                    self.i,
                    self._heredoc_alts_map,
                    self._heredoc_alts_re,
                    self.subst_close,
                    self.param_close,
                    whitespace_only=True,
                )
                if ws_variants:
                    for vsrc, v_rem_alts in ws_variants:
                        _charge_reread(len(vsrc))
                        v_toks, v_unread, v_hds = _relex_heredoc_variant(
                            vsrc,
                            self.depth + 1,
                            self.drop_case_patterns,
                            self.strict_subscripts,
                            self.heredoc_phs,
                            v_rem_alts,
                        )
                        if v_unread:
                            raise _TooDeep
                        if v_toks:
                            self.sub_toks.append(_SEP)
                            self.sub_toks.extend(v_toks)
                        if any(h[3] for h in v_hds):
                            ws_variant_is_shell = True
                else:
                    alt_cmds = _expand_heredoc_cmd_alts(
                        raw_words,
                        raw_quoted,
                        self._heredoc_alts_map,
                        self._heredoc_alts_re,
                        depth=self.depth,
                        drop_case_patterns=self.drop_case_patterns,
                        strict_subscripts=self.strict_subscripts,
                    )
                    for alt_w, _orig_idxs in alt_cmds:
                        if alt_w and alt_w != raw_words:
                            self.sub_toks.append(_SEP)
                            self.sub_toks.extend(alt_w)
        if (self.cmd_heredocs or self.cmd_herestrings) and (
            ws_variant_is_shell
            or self._command_is_shell()
            or any(self._command_is_shell(alt_w) for alt_w, _ in alt_cmds)
        ):
            for k in self.cmd_heredocs:
                self.heredocs[k][3] = True
            self.subs.extend((hs, self.depth + 1) for hs in self.cmd_herestrings)  # a here-string is a one-line script
        # A close-finding lexer keeps no substitutions, so it has nothing to expand. A printf
        # word is noted as it arrives (an attached `printf -v'a[$(x)]'` destination holds a
        # substitution); rebuilding the words of every command to look for one was a copy per
        # command (performance pass on section 47).
        if self.collect and (self.cmd_subscripts or self.cmd_has_printf):
            self._expand_deferred_subscripts()
            for alt_w, orig_idxs in alt_cmds:
                if alt_w:
                    self._expand_deferred_subscripts(raw=alt_w, orig_idxs=orig_idxs)
        self.cmd_has_printf = False
        self.cmd_printf_dests = {}
        if self.cond_closed_in_cmd:
            self.in_cond = False
            self.cond_closed_in_cmd = False
        self.cond_has_lhs = False
        self.cond_expect_rhs = False
        self.cond_expect_unary = False
        self.cmd_heredocs = []
        self.cmd_herestrings = []
        self.cmd_subscripts = []
        self.cmd_start_idx = len(self.toks)

    def _command_is_shell(self, cmd_words: list[str] | None = None) -> bool:
        if cmd_words is None:
            words: list[str] = []
            for tok in reversed(self.toks):
                if isinstance(tok, _Op):
                    break
                words.append(tok)
            words.reverse()
        else:
            words = list(cmd_words)
        words = _strip_wrappers(words)
        if not words or words[0].rsplit("/", 1)[-1] not in _SHELLS:
            return False
        args, from_stdin = words[1:], False
        k = 0
        while k < len(args) and args[k][:1] in "-+" and args[k] != "--":
            if args[k] in ("--rcfile", "--init-file", "-o", "-O", "+O", "+o"):
                k += 2
                continue
            flags = "" if args[k].startswith("--") else args[k][1:]
            if "c" in flags:
                return False  # bash -c: the script is an argument, stdin is data
            from_stdin = from_stdin or "s" in flags
            k += 1
        positional = args[k + 1:] if k < len(args) and args[k] == "--" else args[k:]
        return from_stdin or not positional  # else the first positional is a script file

    def _skip_heredoc_bodies(self) -> None:
        if not self.heredocs and not self.variant_heredoc_lists:
            return
        orig_hds = self.heredocs
        vlists = self.variant_heredoc_lists
        self.heredocs = []
        self.variant_heredoc_lists = []
        saved_i = self.i
        s = self.s
        any_phs_set = self._any_phs_set
        int_phs_set = self._int_phs_set
        body_cache: dict[tuple[int, str, bool, bool], tuple[int, list[str]]] = {}
        processed: set[tuple[int, str, bool, bool, bool]] = set()

        def _run_list(hd_list: list[list], is_variant: bool) -> int:
            self.i = saved_i
            for delim, strip, quoted, script in hd_list:
                delim_has_ph = bool(any_phs_set or int_phs_set) and "_" in delim and any(
                    (tok := delim[m.start():m.end() + 1]) in any_phs_set or tok in int_phs_set
                    for m in _ANY_PH_TOKEN_RE.finditer(delim)
                )
                if delim_has_ph:
                    # A heredoc whose delimiter itself came from an outer expansion has a
                    # runtime-determined end boundary (and independent parameters share a
                    # placeholder, so synthetic `== delim` is untrustworthy): refuse conservatively.
                    raise _TooDeep
                start_i = self.i
                cache_key = (start_i, delim, strip, quoted)
                cached = body_cache.get(cache_key)
                if cached is not None:
                    self.i, body = cached
                else:
                    body = []
                    while self.i < self.n:
                        end = s.find("\n", self.i, self.n)
                        line = s[self.i:end if end >= 0 else self.n]
                        self.i = end + 1 if end >= 0 else self.n
                        # An unquoted body joins a backslash-newline before tab stripping and
                        # delimiter matching (preserving tabs on continuation lines, as Bash does).
                        parts = [line]
                        while not quoted and self.i < self.n and (len(parts[-1]) - len(parts[-1].rstrip("\\"))) % 2:
                            parts[-1] = parts[-1][:-1]
                            end = s.find("\n", self.i, self.n)
                            parts.append(s[self.i:end if end >= 0 else self.n])
                            self.i = end + 1 if end >= 0 else self.n
                        line = "".join(parts) if len(parts) > 1 else line
                        if (any_phs_set or int_phs_set) and _heredoc_line_may_match_delim(
                            line, delim, strip, any_phs_set, int_phs_set,
                        ):
                            # An outer expansion on this line could expand to `delim` (or emit `delim`
                            # followed by a newline and a literal tail on the same line) in Bash,
                            # terminating either a data or script heredoc early. Refuse conservatively.
                            raise _TooDeep
                        stripped_line = line.lstrip("\t") if strip else line
                        if line == delim or stripped_line == delim:
                            break
                        body.append(stripped_line)
                    if is_variant:
                        _charge_reread(self.i - start_i)
                    body_cache[cache_key] = (self.i, body)
                proc_key = (start_i, delim, strip, quoted, script)
                if proc_key in processed:
                    continue
                processed.add(proc_key)
                if script:  # fed to a shell: the body is a script and its commands run
                    text = "\n".join(body)
                    child_phs = self.heredoc_phs
                    child_alts = self.heredoc_alts
                    if not quoted:
                        # The outer shell expands an unquoted body first: `\\\\-n` reaches the
                        # inner shell as `\\-n`, outer substitutions run once here and are masked
                        # with collision-free placeholders (`ph_any` for arbitrary output, `ph_int`
                        # for integer `$((...))` / `$[...]` / `$?` / `$#` / `$$` / `${#v}` output,
                        # plus per-choice tokens in `new_token_alts` expanded per simple command
                        # by the child `_BashLexer`).
                        text_phs = {f"{m.group(0)}_" for m in _PH_PREFIX_RE.finditer(text)}
                        text_phs.update(f"_{m.group(0)}" for m in _PH_SUFFIX_RE.finditer(text))
                        ph_id = 0
                        ph_any = "_s0_"
                        while ph_any in any_phs_set or ph_any in int_phs_set or ph_any in text_phs:
                            ph_id += 1
                            ph_any = f"_s{ph_id}_"
                        ph_int = f"_n{ph_id}_"
                        while ph_int in int_phs_set or ph_int in any_phs_set or ph_int in text_phs:
                            ph_id += 1
                            ph_int = f"_n{ph_id}_"
                        new_token_alts: list[tuple[str, tuple[str, ...] | int]] = []
                        final_phs: list[str] = []
                        text, _ = self._expand(
                            text, self.depth + 1, need_mask=True, heredoc_escapes=True,
                            placeholder=ph_any, arith_placeholder=ph_int,
                            token_alts_out=new_token_alts, ph_out=final_phs,
                        )
                        if len(final_phs) == 2:
                            ph_any, ph_int = final_phs
                        extra_any = [tok for tok, _ in new_token_alts]
                        child_phs = (
                            any_phs_set.extend((ph_any, *extra_any)),
                            int_phs_set.extend((ph_int,)),
                        )
                        if new_token_alts:
                            child_alts = self.heredoc_alts.extend(new_token_alts)
                    self.subs.append((text, self.depth + 1, child_phs, child_alts))
                else:
                    if not quoted:  # an unquoted body expands as a whole: its substitutions run
                        self._expand("\n".join(body), self.depth + 1)
            return self.i

        orig_end_i = _run_list(orig_hds, is_variant=False)
        if vlists:
            orig_key = tuple(tuple(h) for h in orig_hds)
            seen_vkeys: set[tuple] = {orig_key}
            seen_resume: set[int] = {orig_end_i}
            for vh_list in vlists:
                vkey = tuple(tuple(h) for h in vh_list)
                if vkey in seen_vkeys:
                    continue
                seen_vkeys.add(vkey)
                var_end_i = _run_list(vh_list, is_variant=True)
                if var_end_i < self.n and var_end_i not in seen_resume:
                    seen_resume.add(var_end_i)
                    _charge_reread(self.n - var_end_i)
                    self.subs.append((s[var_end_i:self.n], self.depth + 1, self.heredoc_phs, self.heredoc_alts))
        self.i = orig_end_i

    def lex(self) -> bool:
        """Tokenize the whole script; False when it ends inside a quote or substitution."""
        s, n = self.s, self.n
        word: list[str] = []
        unquoted_word: list[str] = []
        inword = False

        def end_word():
            nonlocal inword
            if inword:
                if self.skip_operand:
                    self.skip_operand = False  # a redirection target is not an argument
                    if self.herestring_next:  # `bash <<< 'git commit'`: maybe a script
                        self.cmd_herestrings.append("".join(word))
                else:
                    text = "".join(word)
                    if not self.word_quoted and len(word) == 1 and isinstance(word[0], _ProcSub):
                        text = _ProcSub(text)
                    in_case_pat = False
                    if self.stop_paren or self.drop_case_patterns:
                        prev_state = self.case_state
                        self._case_word(text)
                        in_case_pat = self.drop_case_patterns and prev_state in (3, 4) and self.case_state == 4
                    if not in_case_pat:
                        word_idx = len(self.toks) - self.cmd_start_idx
                        if self.in_cond:
                            if self.cond_expect_unary:
                                self.cond_expect_unary = False
                                self.cond_has_lhs = False
                            elif self.cond_expect_rhs:
                                self.cond_expect_rhs = False
                                self.cond_has_lhs = False
                                self.cond_regex = False
                            elif not self.word_quoted and text == "]]":
                                self.cond_closed_in_cmd = True
                            elif (
                                not self.cond_has_lhs
                                and not self.word_quoted
                                and len(text) == 2
                                and text[0] == "-"
                                and text[1] in "abcdefghkLnoprstuwxzOGNSvR"
                            ):
                                self.cond_expect_unary = True
                            elif (
                                self.cond_has_lhs
                                and not self.word_quoted
                                and text in (
                                    "==", "!=", "=", "=~", "<", ">",
                                    "-eq", "-ne", "-lt", "-le", "-gt", "-ge",
                                    "-ef", "-nt", "-ot",
                                )
                            ):
                                self.cond_expect_rhs = True
                                self.cond_has_lhs = False
                                self.cond_regex = text == "=~"
                                self.regex_depth = 0
                            elif not self.word_quoted and text == "!":
                                self.cond_has_lhs = False
                            else:
                                self.cond_has_lhs = True
                        elif not self.word_quoted and text == "[[":
                            # `[[` opens a conditional only after reserved words (`if`, `!`,
                            # `time [-p] [--]`). The check resumes where the last one in this
                            # command stopped: rescanning the prefix for every literal `[[` was
                            # prefix length x openers (performance pass on section 47).
                            st = self._cond_pre
                            if st is None or st[0] != self.cmd_start_idx:
                                st = (self.cmd_start_idx, self.cmd_start_idx, False, False)
                            cmd0, pi, dead, after_time = st
                            toks, end = self.toks, len(self.toks)
                            while not dead and pi < end:
                                t = toks[pi]
                                pi += 1
                                if after_time and t in ("-p", "--"):
                                    continue
                                after_time = t == "time"
                                if not after_time and t not in _RESERVED_LEADERS:
                                    dead = True
                            self._cond_pre = (cmd0, pi, dead, after_time)
                            if not dead:
                                self.in_cond = True
                                self.cond_has_lhs = False
                                self.cond_expect_rhs = False
                                self.cond_expect_unary = False
                        if self.word_quoted:
                            sub_text = "".join(
                                part.masked if isinstance(part, _CollectedSubst) else (
                                    self.placeholder if isinstance(part, _ProcSub) else part
                                )
                                for part in word
                            )
                            self._subscript(sub_text, word_idx)
                        if text.startswith("-v") and _SUBSCRIPT_OPEN_RE.match(text[2:]):
                            self.cmd_has_printf = True  # `printf -v'a[$(x)]'`: an attached destination
                            self.cmd_printf_dests[word_idx] = "".join(
                                part.masked if isinstance(part, _CollectedSubst) else (
                                    self.placeholder if isinstance(part, _ProcSub) else part
                                )
                                for part in word
                            )
                        if self.word_quoted and not (
                            unquoted_word
                            and self._heredoc_alts_re is not None
                            and _has_alt_tok("".join(unquoted_word), self._heredoc_alts_re, self._heredoc_alts_map)
                        ):
                            self.quoted_tok_idx.add(len(self.toks))
                        self.toks.append(text)
                    elif self.word_quoted:
                        sub_text = "".join(
                            part.masked if isinstance(part, _CollectedSubst) else (
                                self.placeholder if isinstance(part, _ProcSub) else part
                            )
                            for part in word
                        )
                        self._subscript(sub_text, 0)
                    if self.pattern:
                        self.pattern_masked.append("".join(
                            part.masked if isinstance(part, _CollectedSubst) else (
                                self.placeholder if isinstance(part, _ProcSub) else part
                            )
                            for part in word
                        ))
                word.clear()
                unquoted_word.clear()
                inword = False
                self.word_quoted = False

        def redirect(op_len: int):
            nonlocal inword
            fd = "".join(word)
            if inword and not self.word_quoted and (fd.isdigit() or (fd.startswith("{") and fd.endswith("}"))):
                word.clear()  # `2>`, `{fd}>`: the number names a descriptor, not an argument
                unquoted_word.clear()
                inword = False
            else:
                fd = ""
            end_word()
            op = s[self.i:self.i + op_len]
            self.i += op_len
            self.herestring_next = op == "<<<"
            if op in ("<&", ">&"):
                j = self.i
                while j < n and s[j] in " \t":  # `<& 3` is `<&3`
                    j += 1
                k = j
                while k < n and s[k].isdigit():
                    k += 1
                if k < n and s[k] == "-":
                    k += 1
                if k > j:  # `>&2`, `<&3`, `<&3-`, `>&-`: a descriptor, no operand word
                    self.i = k
                    return
            self.skip_operand = True

        plain_match = _PLAIN_WORD_RE.match
        dquote_subst_search = _DQUOTE_SUBST_RE.search
        lex_special = _LEX_SPECIAL

        while self.i < n:
            ch = s[self.i]
            if ch not in lex_special:
                if self.i + 1 < n and s[self.i + 1] not in lex_special:
                    m = plain_match(s, self.i, n)
                    chunk = m.group(0)
                    self.i = m.end()
                else:
                    chunk = ch
                    self.i += 1
                word.append(chunk)
                if self._heredoc_alts_re is not None:
                    unquoted_word.append(chunk)
                inword = True
                continue
            if ch == "\\":
                if self.i + 1 < n and s[self.i + 1] == "\n":
                    self.i += 2
                    continue
                word.append(s[self.i + 1] if self.i + 1 < n else ch)
                inword = self.word_quoted = True
                self.i += 2
                continue
            if ch == "'":
                k = s.find("'", self.i + 1, n)
                if k < 0:
                    return False
                word.append(s[self.i + 1:k])
                inword = self.word_quoted = True
                self.i = k + 1
                continue
            if s.startswith('$"', self.i):  # $"..." is a localized double quote
                self.i += 1
                continue
            if ch == "$" and s.startswith("$'", self.i):
                text, k = self._ansi_c_fragment(self.i)
                if k < 0:
                    return False
                word.append(text)
                inword = self.word_quoted = True
                self.i = k
                continue
            if ch == '"':
                k = self.i + 1
                s_find = s.find
                close = -2
                limit = n
                bs = -2
                bt = -2
                sub = -2
                while k < n and s[k] != '"':
                    if close == -2 or (close >= 0 and close < k):
                        close = s_find('"', k, n)
                        limit = close if close >= 0 else n
                        if bs == -1:
                            bs = -2
                        if bt == -1:
                            bt = -2
                        if sub == -1:
                            sub = -2
                    if bs == -2 or (bs >= 0 and bs < k):
                        bs = s_find("\\", k, limit)
                    if bt == -2 or (bt >= 0 and bt < k):
                        bt = s_find("`", k, limit)
                    if sub == -2 or (sub >= 0 and sub < k):
                        dol = s_find("$", k, limit)
                        if dol >= 0:
                            m_sub = dquote_subst_search(s, dol, limit)
                            sub = m_sub.start() if m_sub is not None else -1
                        else:
                            sub = -1
                    nxt = limit
                    if bs >= 0 and bs < nxt:
                        nxt = bs
                    if bt >= 0 and bt < nxt:
                        nxt = bt
                    if sub >= 0 and sub < nxt:
                        nxt = sub
                    if nxt == limit:
                        if close < 0:
                            return False
                        if close > k:
                            word.append(s[k:close])
                        k = close
                        break
                    run_len = nxt - k
                    if run_len > 0:
                        word.append(s[k:nxt])
                        k = nxt
                    c = s[k]
                    if c == "\\" and k + 1 < n:
                        nx = s[k + 1]
                        word.append("" if nx == "\n" else nx if nx in '$`"\\' else c + nx)
                        k += 2
                    elif c == "`" or (c == "$" and k + 1 < n and s[k + 1] in "({["):
                        k = self._subst(k, word, in_dquote=True)
                        if k < 0:
                            return False
                        continue
                    else:
                        word.append(c)
                        k += 1
                    if run_len < 6:
                        plain_run = 0
                        while k < n and s[k] != '"':
                            c = s[k]
                            if c == "\\" and k + 1 < n:
                                nx = s[k + 1]
                                word.append("" if nx == "\n" else nx if nx in '$`"\\' else c + nx)
                                k += 2
                                plain_run = 0
                            elif c == "`" or (c == "$" and k + 1 < n and s[k + 1] in "({["):
                                k = self._subst(k, word, in_dquote=True)
                                if k < 0:
                                    return False
                                break
                            else:
                                word.append(c)
                                k += 1
                                plain_run += 1
                                if plain_run >= 6 and k < n and s[k] not in '\\"`':
                                    break
                if k >= n:
                    return False
                inword = self.word_quoted = True
                self.i = k + 1
                continue
            if ch == "`" or (ch == "$" and self.i + 1 < n and s[self.i + 1] in "({["):
                k = self._subst(self.i, word)
                if k < 0:
                    return False
                inword = True
                self.i = k
                continue
            if ch == "#" and not inword and not self.pattern:
                k = s.find("\n", self.i, n)
                self.i = k if k >= 0 else n
                continue
            if ch in "<>" and self.i + 1 < n and s[self.i + 1] == "(":
                k = self._close_subst(self.i + 2)  # process substitution
                if k < 0:
                    return False
                word.append(_ProcSub(s[self.i:k + 1]))
                inword = True
                self.i = k + 1
                continue
            if s.startswith("<<<", self.i):
                redirect(3)
                continue
            if s.startswith("<<", self.i):
                fd = "".join(word)
                if word and not self.word_quoted and (fd.isdigit() or (fd.startswith("{") and fd.endswith("}"))):
                    word.clear()  # `0<<EOF`, `{fd}<<EOF`: a descriptor, not a word
                    inword = False
                end_word()
                self.i += 2
                self._heredoc_word()
                continue
            if ch in "<>" or s.startswith("&>", self.i):
                two = s[self.i:self.i + 2]
                if s.startswith("&>>", self.i):
                    redirect(3)
                elif two in (">>", ">&", ">|", "<>", "<&", "&>"):
                    redirect(2)
                else:
                    redirect(1)
                continue
            if ch in " \t" and self.cond_regex and self.regex_depth:
                word.append(ch)  # `[[ x =~ (a b) ]]`: a space inside a regex group is the regex's
                inword = True
                self.i += 1
                continue
            if ch in " \t":
                end_word()
                if self.pattern:
                    self.pattern_masked.append(ch)
                self.i += 1
                continue
            if ch == "\n" and self.compound:
                end_word()  # `a=(x\n y)`: a newline between elements separates words only
                self.i += 1
                continue
            if ch == "\n":
                end_word()
                self.skip_operand = False
                self._end_command()
                self._expand_line_syntax_variants(self.i)
                self.toks.append(_SEP)
                self.cmd_start_idx = len(self.toks)
                self.i += 1
                self._skip_heredoc_bodies()
                self.line_src_start = self.i
                self.cmd_src_start = self.i
                continue
            if ch == "(" and inword and word and word[-1][-1:] in ("@", "!", "*", "+", "?"):
                k = self._close(self.i + 1, "(", ")")  # extglob `@(y|z)`: part of the word
                if k < 0:
                    return False
                # Its patterns are words, so the lexer reads them: their substitutions
                # (`$(...)`, `<(...)`) run, their quotes quote, and their words are no command.
                # A close-finding lexer has its position from `_close` and keeps no
                # subs, so it does not read them: reading them too doubled the work
                # at every nesting level.
                if self.collect:
                    group = _BashLexer(
                        s,
                        self.depth + 1,
                        drop_case_patterns=self.drop_case_patterns,
                        strict_subscripts=self.strict_subscripts,
                        end=k,
                        subst_close=self.subst_close,
                        param_close=self.param_close,
                        heredoc_phs=self.heredoc_phs,
                        heredoc_alts=self.heredoc_alts,
                        heredoc_alts_map=self._heredoc_alts_map,
                    )
                    group.i = self.i + 1
                    group.line_src_start = group.i
                    group.cmd_src_start = group.i
                    group.pattern = True
                    if not group.lex():
                        return False
                    if group.subs:
                        self.subs.extend(group.subs)
                    if group.sub_toks:
                        self.sub_toks.extend(group.sub_toks)
                    if not self.sub_unread and group.sub_unread:
                        self.sub_unread = group.sub_unread
                    if group.charged_spans:
                        for pos, span in group.charged_spans.items():
                            if pos not in self.charged_spans:
                                self.charged_spans[pos] = span
                                self.inner_span += span
                    word.append(_CollectedSubst(
                        s[self.i:k + 1],
                        masked="(" + "".join(group.pattern_masked) + ")",
                    ))
                else:
                    word.append(s[self.i:k + 1])
                self.i = k + 1
                continue
            if ch == "(" and not inword and not self.compound and s.startswith("((", self.i):
                # `(( x = 1 << 2 ))`, `for (( ...; ...; ))`: an arithmetic command, whose
                # `<<` is a shift, not a heredoc. Only its substitutions run. Without a
                # closing `))` it is two subshells, as in bash. With no `)` closing it at
                # all the script is unfinished: stop, and the caller asks bash about the
                # rest (rescanning to the end for every later `((` was quadratic).
                k = self._close(self.i + 2, "(", ")")
                if k < 0:
                    return False
                if k >= 0 and k + 1 < n and s[k + 1] == ")":
                    self._expand_arith(
                        s, start=self.i + 2, end=k, share_cache=True, nested_dquote=False,
                    )
                    self.toks.append(_SEP)
                    self.cmd_start_idx = len(self.toks)
                    self.i = k + 2
                    self.cmd_src_start = self.i
                    continue
            if self.in_cond and self.cond_regex and (
                    (ch in "()|" and (inword or ch == "(")) or (ch in ";&" and self.regex_depth)):
                # The operand after `=~` is a regex: bash reads its `(`, `)` and `|` as
                # regex text, not as operators (`[[ $v =~ ^(source|eval)$ ]]`), and inside
                # a group also `;` and `&` (`[[ $v =~ ^(x;source)$ ]]`).
                if ch == "(":
                    self.regex_depth += 1
                elif ch == ")":
                    if not self.regex_depth:
                        end_word()  # not the regex's own: grammar again
                        self.cond_regex = False
                        continue
                    self.regex_depth -= 1
                word.append(ch)
                inword = True
                self.i += 1
                continue
            if ch in ";&|()":
                end_word()
                if ch == "(" and not self.compound and self.toks and not isinstance(self.toks[-1], _Op) and \
                        _COMPOUND_ASSIGN_RE.fullmatch(self.toks[-1]):
                    # `args=(git reset --hard)` stores words: its elements stay in the
                    # assignment word, never a command. Their substitutions run, and the
                    # word lexing below collects them.
                    self.compound = True
                    self.compound_start = len(self.toks)
                    self.i += 1
                    continue
                if ch == ")" and self.compound:
                    elems = [str(t) for t in self.toks[self.compound_start:]]
                    del self.toks[self.compound_start:]
                    self.toks[-1] = self.toks[-1] + "(" + " ".join(elems) + ")"
                    self.compound = False
                    self.i += 1
                    continue
                if (self.stop_paren or self.drop_case_patterns) and self.case_state in (3, 4) and ch in "()|":
                    # `)` ends the pattern list and its commands follow; `(` opens it,
                    # optionally; `|` separates patterns.
                    self.case_state = 0 if ch == ")" else 4
                    self.toks.append(_SEP)
                    self.cmd_start_idx = len(self.toks)
                    self.i += 1
                    self.cmd_src_start = self.i
                    continue
                if (self.stop_paren or self.drop_case_patterns) and ch == ";" and self.cases and s.startswith(";;", self.i):
                    self.case_state = 3  # `;;`, `;;&`: a pattern is next
                elif (self.stop_paren or self.drop_case_patterns) and ch == ";" and self.cases and s.startswith(";&", self.i):
                    self.case_state = 3
                if self.stop_paren and ch in "()":
                    if ch == "(":
                        self.parens += 1
                    elif self.parens:
                        self.parens -= 1
                    else:  # the substitution's own `)`
                        self.stop_at = self.i
                        self.skip_operand = False
                        self._end_command()
                        self._expand_line_syntax_variants(self.i)
                        return True
                self.skip_operand = False
                self._end_command()
                two = s[self.i:self.i + 2]
                if two in ("&&", "||", "|&"):
                    self.toks.append(_Op(two))
                    if self.pattern:
                        self.pattern_masked.append(two)
                    self.i += 2
                else:
                    self.toks.append(_SEP if ch in ";()" else _Op(ch))
                    if self.pattern:
                        self.pattern_masked.append(ch)
                    self.i += 1
                self.cmd_start_idx = len(self.toks)
                self.cmd_src_start = self.i
                continue
            word.append(ch)
            if self._heredoc_alts_re is not None:
                unquoted_word.append(ch)
            inword = True
            self.i += 1
        end_word()
        self._end_command()
        self._expand_line_syntax_variants(self.n)
        return True


# Words that open or close a compound command; the command after one starts a fresh
# argv (`if git commit -n -m x; then`, `{ git commit -n; }`).
_RESERVED_LEADERS = frozenset(("if", "then", "else", "elif", "fi", "do", "done", "while",
                               "until", "!", "{", "}", "time"))


def _skip_line_cont(s: str, pos: int, end: int) -> int:
    """Advance `pos` past any unquoted Bash backslash-newline line continuations."""
    while pos + 1 < end and s[pos] == "\\" and s[pos + 1] == "\n":
        pos += 2
    return pos


def _match_int_parts(parts: list[str], target: str) -> bool:
    """Return True when `target` matches `parts[0] (-?[0-9]+) parts[1] ... parts[-1]`.

    Uses a bounded O(len(parts) * len(target)) DP over target indices, debiting
    the shared reread budget per stage only for viable surviving positions so
    immediate mismatches on long delimiters stay cheap while repeated work across
    lines accumulates deterministically against the budget.
    """
    n_t = len(target)
    _charge_reread(len(parts[0]) + 1)
    if not target.startswith(parts[0]):
        return False
    # Precompute the minimum target characters required from each `parts[idx + 1]`
    # onward (each remaining literal plus at least 1 digit per later integer slot).
    n_tail = len(parts) - 1
    suffix_min = [0] * n_tail
    running = 0
    for idx in range(n_tail - 1, -1, -1):
        running += len(parts[idx + 1])
        suffix_min[idx] = running
        running += 1  # at least 1 digit for the integer preceding this part
    positions = {len(parts[0])}
    for idx, p in enumerate(parts[1:]):
        _charge_reread(len(positions) + 1)
        after_int: set[int] = set()
        for pos in positions:
            if pos < n_t and target[pos] == "-" and pos + 1 < n_t and "0" <= target[pos + 1] <= "9":
                after_int.add(pos + 2)
            elif pos < n_t and "0" <= target[pos] <= "9":
                after_int.add(pos + 1)
        if not after_int:
            return False
        visited: set[int] = set()
        queue = list(after_int)
        inspected = 0
        while queue:
            j = queue.pop()
            if j in visited:
                continue
            visited.add(j)
            inspected += 1
            if j < n_t and "0" <= target[j] <= "9" and (j + 1) not in visited:
                after_int.add(j + 1)
                queue.append(j + 1)
        _charge_reread(inspected)
        lp = len(p)
        if idx == n_tail - 1:
            # Final literal: only the position ending exactly at `n_t` can succeed.
            need = n_t - lp
            if need in after_int:
                _charge_reread(lp + 1)
                positions = {n_t} if target.startswith(p, need) else set()
            else:
                positions = set()
        else:
            rem_min = suffix_min[idx]
            viable = [j for j in after_int if j + rem_min <= n_t]
            if not viable:
                return False
            _charge_reread(len(viable) * (lp + 1))
            positions = {j + lp for j in viable if target.startswith(p, j)}
        if not positions:
            return False
    return n_t in positions


def _heredoc_line_may_match_delim(
    line: str,
    delim: str,
    strip: bool,
    any_phs: frozenset[str] | tuple[str, ...] | _PhSet,
    int_phs: frozenset[str] | tuple[str, ...] | _PhSet,
) -> bool:
    """Return True when an outer-expanded heredoc line could expand to `delim` in Bash.

    - Any `any_phs` placeholder in `line` can expand to arbitrary text (including
      newlines that emit a standalone `delim` line followed by a literal tail), so
      return True.
    - When only `int_phs` placeholders appear in `line`, each `$((...))` / `$[...]` /
      `$?` / `$#` / `$$` expands to a single-line signed base-10 integer (`-?[0-9]+`),
      so the complete line (after tab stripping for `<<-`) is checked against `delim`
      with the bounded DP matcher `_match_int_parts`.
    """
    if "_" not in line or (not any_phs and not int_phs):
        return False
    any_set = any_phs if isinstance(any_phs, (frozenset, _PhSet)) else frozenset(any_phs)
    int_set = int_phs if isinstance(int_phs, (frozenset, _PhSet)) else frozenset(int_phs)
    line_ints: set[str] = set()
    for m in _ANY_PH_TOKEN_RE.finditer(line):
        tok = line[m.start():m.end() + 1]
        if tok in any_set:
            return True
        if tok in int_set:
            line_ints.add(tok)
    if not line_ints:
        return False
    tok_re = re.compile("|".join(re.escape(ph) for ph in sorted(line_ints, key=len, reverse=True)))
    if _match_int_parts(tok_re.split(line), delim):
        return True
    if strip:
        stripped = line.lstrip("\t")
        if stripped != line and _match_int_parts(tok_re.split(stripped), delim):
            return True
    return False


_POLICY_ARG_CMDS = frozenset((
    "git", "gh", "bash", "sh", "zsh", "dash", "ksh", "eval", "source", ".",
))


def _iter_alt_tokens(
    word: str,
    alt_re: re.Pattern,
    alts_map: dict[str, tuple[str, ...] | int],
):
    """Yield `(start, end, tok)` for each real placeholder in `word`, leaving the closing
    underscore of a rejected lookalike available to start an overlapping real token, and
    failing closed if two registered tokens ever overlap on a shared underscore."""
    pos = 0
    n = len(word)
    while pos < n:
        m = alt_re.search(word, pos)
        if m is None:
            break
        tok_end = m.end() + 1
        tok = word[m.start():tok_end]
        if tok in alts_map:
            ov = alt_re.match(word, m.end())
            if ov is not None and word[ov.start():ov.end() + 1] in alts_map:
                raise _TooDeep
            yield m.start(), tok_end, tok
            pos = tok_end
        else:
            pos = m.end()


def _has_alt_tok(
    word: str,
    alt_re: re.Pattern,
    alts_map: dict[str, tuple[str, ...] | int],
) -> bool:
    return any(True for _ in _iter_alt_tokens(word, alt_re, alts_map))


def _expand_word_alts(
    word: str,
    alts_map: dict[str, tuple[str, ...] | int],
    alt_re: re.Pattern,
    max_variants: int = 16,
) -> list[str]:
    out = [""]
    pos = 0
    for tok_start, tok_end, tok in _iter_alt_tokens(word, alt_re, alts_map):
        lit = word[pos:tok_start]
        choices = alts_map[tok]
        if not isinstance(choices, tuple):
            raise _TooDeep
        if len(out) * len(choices) > max_variants:
            raise _TooDeep
        out = [p + lit + c for p in out for c in choices]
        pos = tok_end
    tail = word[pos:]
    if tail:
        out = [p + tail for p in out]
    return list(dict.fromkeys(out))


_SHELL_SPLIT_CHARS = frozenset(" \t\n;&|()<>'\"\\`$")
_SHELL_GRAMMAR_CHARS = frozenset("\n;&|()<>'\"\\`$")
_DQUOTE_GRAMMAR_CHARS = frozenset('"\\$`')
_DEFERRED_OPT_CMDS = frozenset(("printf", "[", "test", "[["))


def _relex_heredoc_variant(
    vsrc: str,
    depth: int,
    drop_case_patterns: bool,
    strict_subscripts: bool,
    heredoc_phs: tuple[tuple[str, ...], tuple[str, ...]],
    heredoc_alts: _AltEntries,
) -> tuple[list[str], str, list[list]]:
    """Re-lex one raw command-source variant, returning `(tokens, unread, top_heredocs)`.
    `top_heredocs` is `v_lx.heredocs` on the top-level lexer so each original heredoc
    maps to its own owner and a nested shell inside `$(bash </dev/null)` never claims
    an enclosing `cat <<'EOF'` heredoc."""
    v_lx = _BashLexer(
        vsrc,
        depth,
        drop_case_patterns=drop_case_patterns,
        strict_subscripts=strict_subscripts,
        heredoc_phs=heredoc_phs,
        heredoc_alts=heredoc_alts,
    )
    complete = v_lx.lex()
    toks = v_lx.toks
    if v_lx.sub_toks:
        toks.extend(v_lx.sub_toks)
    unread = "" if complete else vsrc[v_lx.i:]
    if not unread and v_lx.sub_unread:
        unread = v_lx.sub_unread
    top_heredocs = list(v_lx.heredocs)
    for entry in dict.fromkeys(v_lx.subs):
        if len(entry) == 4:
            sub, sub_depth, sub_phs, sub_alts = entry
        elif len(entry) == 3:
            sub, sub_depth, sub_phs = entry
            sub_alts = heredoc_alts
        else:
            sub, sub_depth = entry
            sub_phs = heredoc_phs
            sub_alts = heredoc_alts
        sub_toks, sub_unread, _line = _sub_script_tokens(
            sub, sub_depth, drop_case_patterns, strict_subscripts, sub_phs, sub_alts,
        )
        toks.append(_SEP)
        toks.extend(sub_toks)
        if not unread and sub_unread:
            unread = sub_unread
    return toks, unread, top_heredocs


def _choice_has_comment(chs: str, at_word_start: bool) -> bool:
    """Return True when `chs` contains `#` in a word-start position where Bash begins
    a comment (at index 0 when `at_word_start`, or immediately after whitespace/operators)."""
    idx = chs.find("#")
    while idx >= 0:
        if (idx == 0 and at_word_start) or (idx > 0 and chs[idx - 1] in " \t\n;&|()<>"):
            return True
        idx = chs.find("#", idx + 1)
    return False


def _ovf_flags(frag: str) -> int:
    """Bitmask of quote/syntax classes present in an overflowing expansion fragment:
    1 = newline, 2 = single quote, 4 = double-quote grammar (`\"\\$``), 8 = shell split char,
    16 = comment introducer `#`."""
    flags = 0
    if "\n" in frag:
        flags |= 1
    if "'" in frag:
        flags |= 2
    if any(c in _DQUOTE_GRAMMAR_CHARS for c in frag):
        flags |= 4
    if any(c in _SHELL_SPLIT_CHARS for c in frag):
        flags |= 8
    if "#" in frag:
        flags |= 16
    return flags


def _expand_syntax_src_variants(
    src: str,
    start: int,
    end: int,
    alts_map: dict[str, tuple[str, ...] | int],
    alt_re: re.Pattern,
    subst_close: dict[int, tuple] | None = None,
    param_close: dict[tuple[int, bool], int] | None = None,
    max_variants: int = 16,
    whitespace_only: bool = False,
) -> tuple[list[tuple[str, tuple[tuple[str, tuple[str, ...] | int], ...]]], set[str]]:
    """Scan `src[start:end]` with Bash quote, substitution, and comment context and
    substitute ONLY placeholder occurrences whose choices can affect shell grammar:
    - When `whitespace_only` is False (whole-line structural mode):
      - comments (`# ...`): only if choices contain `\\n`;
      - single quotes (`'...'`): only if choices contain `'`;
      - double quotes (`"..."`): only if choices contain `"`, `\\`, `$`, or `` ` ``;
      - unquoted: only if choices contain shell grammar metacharacters (`_SHELL_GRAMMAR_CHARS`)
        or start with `#` at word start (`not in_word`).
    - When `whitespace_only` is True (per-command word-splitting mode):
      - unquoted only: placeholders whose choices split words via `" "` / `"\\t"` without
        structural grammar characters or word-start `#`.
    - Nested `$(...)` / `${...}` are skipped via the collecting lexer's recorded `subst_close`
      / `param_close` boundaries so each nested command owns its own quote state with zero
      re-lexing.
    """
    matches: list[tuple[int, int, str]] = []
    syntax_keys: set[str] = set()
    close_lx: _BashLexer | None = None

    def _skip_subst(pos: int, in_dquote: bool) -> int:
        nonlocal close_lx
        if src.startswith("$(", pos):
            if not src.startswith("$((", pos) and subst_close is not None:
                cached = subst_close.get(pos + 2)
                if cached is not None:
                    return cached[0] + 1
            if close_lx is None:
                close_lx = _BashLexer(
                    src, 0, end=end, subst_close=subst_close, param_close=param_close,
                )
                close_lx.collect = False
            k = close_lx._close_dollar_paren(pos, 0)
            return k + 1 if k >= 0 else -1
        if src.startswith("${", pos):
            if param_close is not None:
                cached_k = param_close.get((pos + 2, in_dquote))
                if cached_k is not None:
                    return cached_k + 1
            if close_lx is None:
                close_lx = _BashLexer(
                    src, 0, end=end, subst_close=subst_close, param_close=param_close,
                )
                close_lx.collect = False
            k = close_lx._close_param(pos + 2, in_dquote=in_dquote, nest=0)
            return k + 1 if k >= 0 else -1
        return -1

    hash_after: dict[int, bool] = {}

    def _next_is_hash(pos: int) -> bool:
        if pos in hash_after:
            return hash_after[pos]
        trail: list[int] = []
        p = pos
        res = False
        while p < end:
            cached = hash_after.get(p)
            if cached is not None:
                res = cached
                break
            trail.append(p)
            if src[p] == "#":
                res = True
                break
            nm = alt_re.match(src, p, end)
            if nm:
                ntok_end = nm.end() + 1
                nch = alts_map.get(src[nm.start():ntok_end])
                if isinstance(nch, int) and (nch & 16):
                    res = True
                    break
                if isinstance(nch, tuple):
                    if any(c.startswith("#") for c in nch):
                        res = True
                        break
                    if "" in nch:
                        p = ntok_end
                        continue
            break
        for tp in trail:
            hash_after[tp] = res
        return res

    def _check_overlap(end_minus_1: int) -> None:
        ov = alt_re.match(src, end_minus_1, end)
        if ov is not None and src[ov.start():ov.end() + 1] in alts_map:
            raise _TooDeep

    i = start
    in_sq = False
    in_dq = False
    in_word = False
    can_start_word = True
    while i < end:
        ch = src[i]
        if in_sq:
            if ch == "'":
                in_sq = False
                i += 1
                continue
            if not whitespace_only:
                m = alt_re.match(src, i, end)
                if m:
                    tok_end = m.end() + 1
                    tok = src[m.start():tok_end]
                    if tok in alts_map:
                        _check_overlap(m.end())
                        choices = alts_map[tok]
                        if isinstance(choices, int) and (choices & 2):
                            raise _TooDeep
                        if isinstance(choices, tuple) and any("'" in c for c in choices):
                            matches.append((m.start(), tok_end, tok))
                            syntax_keys.add(tok)
                        i = tok_end
                        continue
                    i = m.end()
                    continue
            i += 1
            continue
        if in_dq:
            if ch == "\\" and i + 1 < end:
                i += 2
                continue
            if ch == '"':
                in_dq = False
                i += 1
                continue
            if ch == "$" and i + 1 < end and src[i + 1] in "({":
                nxt_i = _skip_subst(i, True)
                if nxt_i > i:
                    i = nxt_i
                    continue
            if not whitespace_only:
                m = alt_re.match(src, i, end)
                if m:
                    tok_end = m.end() + 1
                    tok = src[m.start():tok_end]
                    if tok in alts_map:
                        _check_overlap(m.end())
                        choices = alts_map[tok]
                        if isinstance(choices, int) and (choices & 4):
                            raise _TooDeep
                        if isinstance(choices, tuple) and any(
                            any(c in _DQUOTE_GRAMMAR_CHARS for c in chs) for chs in choices
                        ):
                            matches.append((m.start(), tok_end, tok))
                            syntax_keys.add(tok)
                        i = tok_end
                        continue
                    i = m.end()
                    continue
            i += 1
            continue
        if ch == "\\" and i + 1 < end:
            in_word = True
            can_start_word = False
            i += 2
            continue
        if ch == "#" and not in_word:
            # Scan the rest of the comment line only for newline-bearing expansions that
            # can terminate the comment and start a command on the next line.
            i += 1
            while i < end and src[i] != "\n":
                if not whitespace_only:
                    m = alt_re.match(src, i, end)
                    if m:
                        tok_end = m.end() + 1
                        tok = src[m.start():tok_end]
                        if tok in alts_map:
                            _check_overlap(m.end())
                            choices = alts_map[tok]
                            if isinstance(choices, int) and (choices & 1):
                                raise _TooDeep
                            if isinstance(choices, tuple) and any("\n" in c for c in choices):
                                matches.append((m.start(), tok_end, tok))
                                syntax_keys.add(tok)
                            i = tok_end
                            continue
                        i = m.end()
                        continue
                i += 1
            in_word = False
            can_start_word = True
            continue
        if ch == "'":
            in_sq = True
            in_word = True
            can_start_word = False
            i += 1
            continue
        if ch == '"':
            in_dq = True
            in_word = True
            can_start_word = False
            i += 1
            continue
        if ch == "$" and i + 1 < end and src[i + 1] in "({":
            nxt_i = _skip_subst(i, False)
            if nxt_i > i:
                in_word = True
                can_start_word = False
                i = nxt_i
                continue
        if ch in " \t\n;&|()<>":
            in_word = False
            can_start_word = True
            i += 1
            continue
        m = alt_re.match(src, i, end)
        if m:
            tok_end = m.end() + 1
            tok = src[m.start():tok_end]
            if tok not in alts_map:
                # Rejected lookalike: advance to m.end() so its closing `_` can start a real token.
                in_word = True
                can_start_word = False
                i = m.end()
                continue
            _check_overlap(m.end())
            choices = alts_map[tok]
            trailing_hash = _next_is_hash(tok_end)
            if whitespace_only:
                if isinstance(choices, tuple):
                    has_struct = any(
                        any(c in _SHELL_GRAMMAR_CHARS for c in chs)
                        or _choice_has_comment(chs, can_start_word)
                        or (
                            trailing_hash
                            and ((bool(chs) and chs[-1] in " \t") or (can_start_word and chs == ""))
                        )
                        for chs in choices
                    )
                    if not has_struct and any(" " in chs or "\t" in chs for chs in choices):
                        matches.append((m.start(), tok_end, tok))
                        syntax_keys.add(tok)
            else:
                if isinstance(choices, int) and (
                    (choices & 8)
                    or (can_start_word and ((choices & 16) or trailing_hash))
                ):
                    raise _TooDeep
                if isinstance(choices, tuple) and any(
                    any(c in _SHELL_GRAMMAR_CHARS for c in chs)
                    or _choice_has_comment(chs, can_start_word)
                    or (
                        trailing_hash
                        and ((bool(chs) and chs[-1] in " \t") or (can_start_word and chs == ""))
                    )
                    for chs in choices
                ):
                    matches.append((m.start(), tok_end, tok))
                    syntax_keys.add(tok)
            if isinstance(choices, int):
                can_start_word = bool(choices & 8) or can_start_word
            elif isinstance(choices, tuple):
                can_start_word = (
                    any(bool(chs) and chs[-1] in " \t\n;&|()<>" for chs in choices)
                    or (can_start_word and "" in choices)
                )
            else:
                can_start_word = False
            if not (isinstance(choices, tuple) and "" in choices and not in_word):
                in_word = True
            i = tok_end
            continue
        in_word = True
        can_start_word = False
        i += 1
    if not matches:
        return [], set()
    match_starts = {s0 for s0, _e0, _t in matches}
    kept: list[tuple[int, int, str]] = []
    slice_src = src[start:end]
    for ks, ke, ktok in _iter_alt_tokens(slice_src, alt_re, alts_map):
        abs_s = start + ks
        if abs_s not in match_starts:
            kept.append((abs_s, start + ke, ktok))
    kept_keys = {tok for _s, _e, tok in kept}
    events = sorted(
        [(s0, e0, tok, True) for s0, e0, tok in matches]
        + [(s0, e0, tok, False) for s0, e0, tok in kept],
        key=lambda ev: ev[0],
    )
    out: list[tuple[list[str], list[tuple[int, int, str]], int]] = [([], [], 0)]
    pos = start
    for ev_s, ev_e, tok, is_subst in events:
        lit = src[pos:ev_s]
        if is_subst:
            choices = alts_map[tok]
            assert isinstance(choices, tuple)
            if len(out) * len(choices) > max_variants:
                raise _TooDeep
            if len(choices) == 1:
                c0 = choices[0]
                for parts_v, _spans_v, _cur_len in out:
                    if lit:
                        parts_v.append(lit)
                    if c0:
                        parts_v.append(c0)
                out = [(p, sp, ln + len(lit) + len(c0)) for p, sp, ln in out]
            else:
                next_out: list[tuple[list[str], list[tuple[int, int, str]], int]] = []
                for parts_v, spans_v, cur_len in out:
                    base_len = cur_len + len(lit)
                    for c in choices:
                        np = parts_v[:]
                        if lit:
                            np.append(lit)
                        if c:
                            np.append(c)
                        next_out.append((np, spans_v[:], base_len + len(c)))
                out = next_out
        else:
            lit_len = len(lit)
            tok_len = len(tok)
            next_out_k: list[tuple[list[str], list[tuple[int, int, str]], int]] = []
            for parts_v, spans_v, cur_len in out:
                if lit:
                    parts_v.append(lit)
                sp_s = cur_len + lit_len
                sp_e = sp_s + tok_len
                parts_v.append(tok)
                spans_v.append((sp_s, sp_e, tok))
                next_out_k.append((parts_v, spans_v, sp_e))
            out = next_out_k
        pos = ev_e
    tail = src[pos:end]
    if tail:
        for parts_v, _spans_v, _cur_len in out:
            parts_v.append(tail)
    base_kept_alts = tuple((k, alts_map[k]) for k in kept_keys) if kept_keys else ()
    results: list[tuple[str, tuple[tuple[str, tuple[str, ...] | int], ...]]] = []
    seen_out: set[tuple[str, tuple[tuple[str, tuple[str, ...] | int], ...]]] = set()
    for parts_v, v_spans, _cur_len in out:
        vsrc = "".join(parts_v)
        v_rem_alts: tuple[tuple[str, tuple[str, ...] | int], ...] = ()
        if v_spans:
            parts: list[str] = []
            cur = 0
            for s0, e0, _t in v_spans:
                parts.append(vsrc[cur:s0])
                parts.append(" ")
                cur = e0
            parts.append(vsrc[cur:])
            v_lit = "".join(parts)
            lit_forb = {f"{m.group(0)}_" for m in _ALT_PREFIX_RE.finditer(v_lit)}
            lit_forb.update(f"_{m.group(0)}" for m in _ALT_SUFFIX_RE.finditer(v_lit))
            span_keys = {t for _s, _e, t in v_spans}
            if any(t in lit_forb for t in span_keys):
                local_forb = set(lit_forb)
                v_remap: dict[str, str] = {}
                is_alt_table = isinstance(alts_map, _AltTable)
                nid = alts_map._next_alt_id if is_alt_table else 0
                for t in sorted(span_keys):
                    if t in lit_forb:
                        cand = f"_a{nid}_"
                        while cand in local_forb or (not is_alt_table and cand in alts_map):
                            nid += 1
                            cand = f"_a{nid}_"
                        nid += 1
                        local_forb.add(cand)
                        v_remap[t] = cand
                rebuilt: list[str] = []
                cur = 0
                for s0, e0, t in v_spans:
                    rebuilt.append(vsrc[cur:s0])
                    rebuilt.append(v_remap.get(t, t))
                    cur = e0
                rebuilt.append(vsrc[cur:])
                vsrc = "".join(rebuilt)
                v_rem_alts = tuple(
                    (v_remap.get(k, k), alts_map[k]) for k in kept_keys
                )
            else:
                v_rem_alts = base_kept_alts
        item = (vsrc, v_rem_alts)
        if item not in seen_out:
            seen_out.add(item)
            results.append(item)
    return results, syntax_keys - kept_keys


def _expand_heredoc_cmd_alts(
    raw_words: list[str],
    raw_quoted: list[bool],
    alts_map: _AltMap,
    alt_re: re.Pattern,
    max_variants: int = 16,
    depth: int = 0,
    drop_case_patterns: bool = False,
    strict_subscripts: bool = True,
) -> list[tuple[list[str], list[int]]]:
    """Expand outer-heredoc choice tokens for one already-lexed simple command.

    Uses `_strip_wrappers` to walk assignments, reserved leaders, and wrapper flags/operands
    to the executable slot, expanding placeholders up through that slot; expands remaining
    arguments for policy-sensitive commands (`git`, `gh` before `--`, shells, `eval`,
    `source`, `.`), option positions of deferred-subscript builtins (`printf`, `[`, `test`,
    `[[`), and any unquoted argument whose alternatives can introduce shell grammar syntax.
    """
    if not any(_has_alt_tok(w, alt_re, alts_map) for w in raw_words):
        return []
    pending: list[tuple[list[str], list[bool], list[int]]] = [
        (raw_words, raw_quoted, list(range(len(raw_words)))),
    ]
    resolved: list[tuple[list[str], list[int]]] = []
    seen: set[tuple[str, ...]] = set()
    total_work = 0

    def _emit_resolved(words_out: list[str], idxs_out: list[int]) -> None:
        key = tuple(words_out)
        if key not in seen:
            seen.add(key)
            if len(resolved) >= max_variants:
                raise _TooDeep
            resolved.append((words_out, idxs_out))

    def _word_has_grammar_alt(word: str) -> bool:
        for _s, _e, tok in _iter_alt_tokens(word, alt_re, alts_map):
            choices = alts_map[tok]
            if not isinstance(choices, tuple):
                return True
            if any(any(c in _SHELL_GRAMMAR_CHARS for c in ch) for ch in choices):
                return True
        return False

    def _splice_choice(
        cand: list[str],
        cand_q: list[bool],
        cand_i: list[int],
        idx: int,
        wc: str,
    ) -> tuple[list[str], list[bool], list[int]]:
        if wc == "" and not cand_q[idx]:
            return cand[:idx] + cand[idx + 1:], cand_q[:idx] + cand_q[idx + 1:], cand_i[:idx] + cand_i[idx + 1:]
        if not cand_q[idx] and any(c in _SHELL_SPLIT_CHARS for c in wc):
            sub_toks, sub_unread, _ = _script_tokens(
                wc,
                depth + 1,
                drop_case_patterns=drop_case_patterns,
                strict_subscripts=strict_subscripts,
            )
            if sub_unread:
                raise _TooDeep
            starts_op = bool(sub_toks) and isinstance(sub_toks[0], _Op)
            ends_op = bool(sub_toks) and isinstance(sub_toks[-1], _Op)
            sub_cmds = _commands(sub_toks)
            prefix_w, prefix_q, prefix_i = cand[:idx], cand_q[:idx], cand_i[:idx]
            suffix_w, suffix_q, suffix_i = cand[idx + 1:], cand_q[idx + 1:], cand_i[idx + 1:]
            if starts_op:
                if prefix_w:
                    _emit_resolved(prefix_w, prefix_i)
                prefix_w, prefix_q, prefix_i = [], [], []
            if ends_op:
                if sub_cmds:
                    first = prefix_w + sub_cmds[0]
                    first_i = prefix_i + ([-1] * len(sub_cmds[0]))
                    _emit_resolved(first, first_i)
                    for sc in sub_cmds[1:]:
                        _emit_resolved(sc, [-1] * len(sc))
                elif prefix_w:
                    _emit_resolved(prefix_w, prefix_i)
                return suffix_w, suffix_q, suffix_i
            if len(sub_cmds) > 1:
                first = prefix_w + sub_cmds[0]
                first_i = prefix_i + ([-1] * len(sub_cmds[0]))
                _emit_resolved(first, first_i)
                for sc in sub_cmds[1:-1]:
                    _emit_resolved(sc, [-1] * len(sc))
                splice = sub_cmds[-1]
                return (
                    splice + suffix_w,
                    ([False] * len(splice)) + suffix_q,
                    ([-1] * len(splice)) + suffix_i,
                )
            splice = sub_cmds[0] if sub_cmds else []
            return (
                prefix_w + splice + suffix_w,
                prefix_q + ([False] * len(splice)) + suffix_q,
                prefix_i + ([-1] * len(splice)) + suffix_i,
            )
        return (
            cand[:idx] + [wc] + cand[idx + 1:],
            cand_q,
            cand_i,
        )

    while pending:
        cand, cand_q, cand_i = pending.pop()
        stripped = _strip_wrappers(cand)
        head_idx = len(cand) - len(stripped) if stripped else len(cand)
        expand_at = -1
        limit = min(head_idx + 1, len(cand))
        for k in range(limit):
            if _has_alt_tok(cand[k], alt_re, alts_map):
                expand_at = k
                break
        if expand_at >= 0:
            w_choices = _expand_word_alts(cand[expand_at], alts_map, alt_re, max_variants)
            for wc in w_choices:
                nxt, nxt_q, nxt_i = _splice_choice(cand, cand_q, cand_i, expand_at, wc)
                total_work += 1
                if total_work > max_variants * 4:
                    raise _TooDeep
                pending.append((nxt, nxt_q, nxt_i))
            continue
        head = stripped[0].rsplit("/", 1)[-1] if stripped else ""
        arg_idx = -1
        if head in _POLICY_ARG_CMDS:
            arg_end = len(cand)
            if head in ("git", "gh"):
                for k in range(head_idx + 1, len(cand)):
                    if cand[k] == "--":
                        arg_end = k
                        break
            for k in range(head_idx + 1, arg_end):
                if _has_alt_tok(cand[k], alt_re, alts_map):
                    arg_idx = k
                    break
        elif head in _DEFERRED_OPT_CMDS:
            # Expand option-position words (e.g. `printf -v first ${opt:--v} ...`) until
            # `--` or the first concrete non-option word, skipping each `-v` destination
            # operand just like `_expand_deferred_subscripts`.
            j = head_idx + 1
            while j < len(cand):
                if cand[j] == "--":
                    break
                if _has_alt_tok(cand[j], alt_re, alts_map):
                    arg_idx = j
                    break
                if head == "printf":
                    if cand[j] == "-v":
                        j += 2
                        continue
                    if not cand[j].startswith("-"):
                        break
                j += 1
        if arg_idx < 0:
            # Even in data-only positions (ordinary `echo` args or `git`/`gh` pathspecs
            # after `--`), an unquoted expansion whose choices contain shell grammar
            # syntax (`;`, `|`, `&`, etc.) can start a new command before operand parsing.
            for k in range(head_idx + 1, len(cand)):
                if not cand_q[k] and _has_alt_tok(cand[k], alt_re, alts_map) and _word_has_grammar_alt(cand[k]):
                    arg_idx = k
                    break
        if arg_idx >= 0:
            w_choices = _expand_word_alts(cand[arg_idx], alts_map, alt_re, max_variants)
            for wc in w_choices:
                nxt, nxt_q, nxt_i = _splice_choice(cand, cand_q, cand_i, arg_idx, wc)
                total_work += 1
                if total_work > max_variants * 4:
                    raise _TooDeep
                pending.append((nxt, nxt_q, nxt_i))
            continue
        _emit_resolved(cand, cand_i)
    return resolved


def _expansions(text: str, depth: int = 0, single_quotes: bool = False,
                dquotes: bool = False, drop_case_patterns: bool = False,
                strict_subscripts: bool = True, start: int = 0,
                end: int | None = None,
                subst_close: dict[int, tuple] | None = None,
                param_close: dict[tuple[int, bool], int] | None = None,
                split_slash: bool = False,
                nested_dquote: bool | None = None,
                force_expand: bool = False,
                need_mask: bool = False,
                heredoc_escapes: bool = False,
                placeholder: str = "_",
                arith_placeholder: str | None = None,
                heredoc_phs: tuple[tuple[str, ...] | frozenset[str], tuple[str, ...] | frozenset[str]] = ((), ()),
                heredoc_alts: _AltEntries = (),
                heredoc_alts_map: _AltMap | None = None,
                collect_alts: bool = False,
                ph_out: list[str] | None = None,
                singleton_pieces_out: list[tuple[str, ...]] | None = None) -> tuple[
                    list[tuple], list[str], str, str, tuple[int, ...], dict[int, int],
                    list[str], bool, list[tuple[str, tuple[str, ...] | int]], int,
                ]:
    """The commands inside the substitutions of `text` read as plain expanding text
    (an unquoted heredoc body, the inside of `${...}` or `$((...))`). With
    `single_quotes`, '...' and $'...' quote, as in an unquoted `${x:-'...'}`.
    With `split_slash`, the returned masked text contains only the replacement
    half after the first unquoted `/` (or `""` if none). When `need_mask` is False,
    skips constructing `masked_parts` and `prefix_starts`."""
    track_heredoc = heredoc_escapes and need_mask
    lx = _BashLexer(
        text,
        depth,
        drop_case_patterns=drop_case_patterns,
        strict_subscripts=strict_subscripts,
        end=end,
        subst_close=subst_close,
        param_close=param_close,
        placeholder=placeholder,
        arith_placeholder=arith_placeholder,
        heredoc_phs=heredoc_phs,
        heredoc_alts=heredoc_alts,
        heredoc_alts_map=heredoc_alts_map,
        collect_alts=(collect_alts or track_heredoc),
    )
    scratch: list[str] = []
    masked_parts: list[str] = []
    track_op_alt = (not heredoc_escapes) and need_mask and collect_alts
    op_alts: list[list[str]] = [[]]
    op_overflow = False
    op_ovf_flags = 0
    choice_tokens: dict[tuple[str, ...] | int, str] = {}
    emitted_alt_indices: list[int] = []
    emitted_ph_indices: list[int] = []
    inherited_any = lx._any_phs_set
    inherited_int = lx._int_phs_set
    used_tokens: set[str] = {placeholder}
    if arith_placeholder is not None:
        used_tokens.add(arith_placeholder)
    text_alt_tokens: set[str] | None = None
    next_alt_id = lx.heredoc_alts._next_alt_id
    tail_nonempty = False
    prefix_starts: list[int] = []
    cur_len = 0
    dquote = False  # a "..." opened inside: single quotes are text there
    seen_slash = False

    def _op_alt_active() -> bool:
        return track_op_alt and not op_overflow and (not split_slash or seen_slash)

    def _append_op_alt(choices: list[str]) -> None:
        nonlocal op_alts, op_overflow
        if op_overflow:
            return
        uniq_n = list(dict.fromkeys(choices))
        if len(op_alts) * len(uniq_n) > 8:
            op_overflow = True
            return
        op_alts = [a + [c] for a in op_alts for c in uniq_n]

    def _intern_choices(choices: tuple[str, ...] | int) -> str:
        nonlocal next_alt_id, text_alt_tokens
        key: tuple[str, ...] | int
        if not isinstance(choices, tuple):
            key = choices
        else:
            uniq = tuple(dict.fromkeys(choices))
            if len(uniq) == 1:
                return uniq[0]
            key = uniq
        tok = choice_tokens.get(key)
        if tok is None:
            if text_alt_tokens is None:
                text_alt_tokens = {f"{m.group(0)}_" for m in _ALT_PREFIX_RE.finditer(text)}
                text_alt_tokens.update(f"_{m.group(0)}" for m in _ALT_SUFFIX_RE.finditer(text))
            tok = f"_a{next_alt_id}_"
            while (
                tok in text_alt_tokens
                or tok in used_tokens
                or tok in inherited_any
                or tok in inherited_int
            ):
                next_alt_id += 1
                tok = f"_a{next_alt_id}_"
            next_alt_id += 1
            used_tokens.add(tok)
            choice_tokens[key] = tok
        return tok

    def _emit_lit(frag: str) -> None:
        nonlocal cur_len, tail_nonempty, op_ovf_flags
        if frag:
            tail_nonempty = True
        if need_mask:
            masked_parts.append(frag)
            cur_len += len(frag)
        if track_op_alt and (not split_slash or seen_slash) and frag:
            op_ovf_flags |= _ovf_flags(frag)
            if not op_overflow:
                for a in op_alts:
                    a.append(frag)

    def _emit_heredoc_exp(
        choices: tuple[str, ...] | int,
        is_generated_ph: bool = False,
    ) -> None:
        nonlocal cur_len, tail_nonempty
        if isinstance(choices, tuple) and "" not in choices:
            tail_nonempty = True
        if need_mask:
            tok = _intern_choices(choices)
            if not isinstance(choices, tuple) or len(tuple(dict.fromkeys(choices))) > 1:
                emitted_alt_indices.append(len(masked_parts))
            elif is_generated_ph:
                emitted_ph_indices.append(len(masked_parts))
            masked_parts.append(tok)
            cur_len += len(tok)

    i = start
    while i < lx.n:
        ch = text[i]
        if ch == "\\":
            if heredoc_escapes:
                if i + 1 < lx.n and text[i + 1] == "\n":
                    i += 2
                    continue
                if i + 1 < lx.n and text[i + 1] in "\\$`":
                    _emit_lit(text[i + 1])
                    i += 2
                    continue
                _emit_lit("\\")
                i += 1
                continue
            if i + 1 < lx.n and text[i + 1] != "\n":
                _emit_lit(text[i + 1])
            i += 2
            continue
        if (single_quotes or dquotes) and ch == '"':  # not in a heredoc body: text there
            dquote = not dquote
            i += 1
            continue
        if single_quotes and not dquote and text.startswith("$'", i):
            _text, i = lx._ansi_c_fragment(i)
            if i < 0:
                break
            _emit_lit(_text)
            continue
        if single_quotes and not dquote and ch == "'":
            k = text.find("'", i + 1, lx.n)
            if k < 0:
                break
            _emit_lit(text[i + 1:k])
            i = k + 1
            continue
        if split_slash and not seen_slash and not dquote and ch == "/":
            seen_slash = True
            tail_nonempty = False
            op_overflow = False
            op_ovf_flags = 0
            if need_mask:
                masked_parts.clear()
                prefix_starts.clear()
                cur_len = 0
                op_alts = [[]]
            i += 1
            continue
        if ch == "`" or (ch == "$" and i + 1 < lx.n and text[i + 1] in "({["):
            # A heredoc body or a "..." is double-quote context for a nested ${...},
            # unless the caller supplies an explicit `nested_dquote` from an enclosing operator.
            sub_dquote = dquote or (
                nested_dquote if nested_dquote is not None else not single_quotes
            )
            k = lx._subst(
                i, scratch, in_dquote=sub_dquote, tick_dquote=dquote, force_expand=force_expand,
            )
            if k < 0:
                lx.subs.append((text[i:lx.n], depth + 1))  # unterminated: read the rest as a command
                break
            cs = scratch[-1] if scratch and isinstance(scratch[-1], _CollectedSubst) else None
            if heredoc_escapes:
                aph = placeholder if arith_placeholder is None else arith_placeholder
                if text.startswith(("$((", "$["), i) and cs is not None:
                    frag = cs.masked
                    _emit_heredoc_exp(
                        (frag,) if frag != placeholder else (placeholder, ""),
                        is_generated_ph=(frag == aph),
                    )
                elif text.startswith("${", i) and cs is not None:
                    if cs.is_int:
                        _emit_heredoc_exp((aph,), is_generated_ph=True)
                    elif cs.alt_overflow:
                        _emit_heredoc_exp(cs.alt_ovf_flags)
                    elif cs.always_alt:
                        if not cs.can_be_empty and cs.singleton_pieces:
                            tail_nonempty = True
                            if need_mask:
                                for piece in cs.singleton_pieces:
                                    if isinstance(piece, _GenPh):
                                        emitted_ph_indices.append(len(masked_parts))
                                    masked_parts.append(piece)
                                    cur_len += len(piece)
                        else:
                            ch_list = list(cs.alt_choices)
                            if cs.can_be_empty and "" not in ch_list:
                                ch_list.append("")
                            _emit_heredoc_exp(
                                tuple(ch_list) if ch_list else (placeholder,),
                                is_generated_ph=(not ch_list),
                            )
                    else:
                        ch_list = [placeholder]
                        if cs.can_be_empty:
                            ch_list.append("")
                        for alt in cs.alt_choices:
                            if alt != "" and alt != placeholder:
                                ch_list.append(alt)
                        _emit_heredoc_exp(
                            tuple(ch_list),
                            is_generated_ph=(len(ch_list) == 1),
                        )
                else:
                    _emit_heredoc_exp((placeholder, ""))
            else:
                if text.startswith(("$((", "$["), i) and cs is not None and cs.masked != placeholder:
                    tail_nonempty = True
                elif text.startswith("${", i) and cs is not None and not cs.can_be_empty:
                    tail_nonempty = True
                if need_mask:
                    if cs is not None:
                        frag = cs.masked
                        if cs.prefix_starts:
                            prefix_starts.extend(cur_len + o for o in cs.prefix_starts)
                    else:
                        frag = placeholder
                    masked_parts.append(frag)
                    cur_len += len(frag)
                    if track_op_alt and (not split_slash or seen_slash):
                        if text.startswith("${", i) and cs is not None:
                            if cs.alt_overflow:
                                op_overflow = True
                                op_ovf_flags |= cs.alt_ovf_flags
                            else:
                                for alt_c in cs.alt_choices:
                                    op_ovf_flags |= _ovf_flags(alt_c)
                                if not cs.always_alt and not cs.is_syntax_safe:
                                    op_ovf_flags |= 31
                                if not op_overflow:
                                    if cs.is_int:
                                        aph = placeholder if arith_placeholder is None else arith_placeholder
                                        gp = _GenPh(aph)
                                        for a in op_alts:
                                            a.append(gp)
                                    elif cs.always_alt and not cs.can_be_empty and cs.singleton_pieces:
                                        for a in op_alts:
                                            a.extend(cs.singleton_pieces)
                                    else:
                                        nested_c: list[str] = []
                                        if not cs.always_alt:
                                            nested_c.append(_GenPh(placeholder))
                                        for alt in cs.alt_choices:
                                            if alt != "" and alt not in nested_c:
                                                nested_c.append(alt)
                                        if cs.can_be_empty and "" not in nested_c:
                                            nested_c.append("")
                                        if not nested_c:
                                            nested_c = [_GenPh(placeholder)]
                                        _append_op_alt(nested_c)
                        elif cs is not None and cs.is_int:
                            if not op_overflow:
                                gp = _GenPh(frag)
                                for a in op_alts:
                                    a.append(gp)
                        else:
                            op_ovf_flags |= 31
                            if not op_overflow:
                                _append_op_alt([_GenPh(placeholder), ""])
            i = k
            continue
        if ch == "$" and i + 1 < lx.n:
            # Unbraced parameter expansions (`$var`, `$0`-`$9`, `$@`, `$*`, `$!`, `$-`,
            # `$#`, `$?`, `$$`). In an outer heredoc they are expanded to placeholders;
            # inside `${...}` operands they still track whether the operand can be empty.
            nx = text[i + 1]
            if nx.isascii() and (nx.isalpha() or nx == "_"):
                k = i + 2
                while k < lx.n and text[k].isascii() and (text[k].isalnum() or text[k] == "_"):
                    k += 1
                if heredoc_escapes:
                    _emit_heredoc_exp((placeholder, ""))
                elif need_mask:
                    frag = text[i:k]
                    masked_parts.append(frag)
                    if track_op_alt and (not split_slash or seen_slash):
                        op_ovf_flags |= 31
                        if not op_overflow:
                            _append_op_alt([frag, ""])
                    cur_len += len(frag)
                i = k
                continue
            if (nx.isascii() and nx.isdigit()) or nx in "@*!-":
                if heredoc_escapes:
                    _emit_heredoc_exp((placeholder, ""))
                elif need_mask:
                    frag = text[i:i + 2]
                    masked_parts.append(frag)
                    if track_op_alt and (not split_slash or seen_slash):
                        # `$!` (background PID or empty) and `$-` (shell option letters)
                        # can be empty but never emit quote or shell-syntax characters.
                        if nx not in "!-":
                            op_ovf_flags |= 31
                        if not op_overflow:
                            _append_op_alt([frag, ""])
                    cur_len += 2
                i += 2
                continue
            if nx in "#?$":
                aph = placeholder if arith_placeholder is None else arith_placeholder
                if heredoc_escapes:
                    _emit_heredoc_exp((aph,), is_generated_ph=True)
                else:
                    tail_nonempty = True
                    if need_mask:
                        frag = text[i:i + 2]
                        masked_parts.append(frag)
                        if _op_alt_active():
                            gp = _GenPh(aph)
                            for a in op_alts:
                                a.append(gp)
                        cur_len += 2
                i += 2
                continue
        _emit_lit(ch)
        i += 1
    can_be_empty = not tail_nonempty
    if not need_mask or (split_slash and not seen_slash):
        return lx.subs, lx.sub_toks, lx.sub_unread, "", (), lx.charged_spans, [], can_be_empty, [], -1
    if heredoc_escapes and need_mask and (choice_tokens or ph_out is not None):
        # Re-check assembled literal runs (which may combine raw text with verbatim
        # singleton expansions like `_a` + `${?:+0}`, `_s` + `${?:+0}` + `_`, or literal
        # suffixes like `a0_`) so no allocated `_aN_`, `_sN_`, or `_nN_` can collide with
        # assembled text or choice-internal text.
        token_idx_set = set(emitted_alt_indices) | set(emitted_ph_indices)
        lit_runs = "".join(
            " " if idx in token_idx_set else part
            for idx, part in enumerate(masked_parts)
        )
        if ph_out is not None:
            aph = placeholder if arith_placeholder is None else arith_placeholder
            lit_ph_forbidden = {f"{m.group(0)}_" for m in _PH_PREFIX_RE.finditer(lit_runs)}
            lit_ph_forbidden.update(f"_{m.group(0)}" for m in _PH_SUFFIX_RE.finditer(lit_runs))
            final_ph_any = placeholder
            final_ph_int = aph
            if placeholder in lit_ph_forbidden or aph in lit_ph_forbidden:
                all_ph_used = (
                    lit_ph_forbidden
                    | used_tokens
                    | {f"{m.group(0)}_" for m in _PH_PREFIX_RE.finditer(text)}
                    | {f"_{m.group(0)}" for m in _PH_SUFFIX_RE.finditer(text)}
                )
                ph_remap: dict[str, str] = {}
                pid = 0
                if placeholder in lit_ph_forbidden:
                    cand = f"_s{pid}_"
                    while cand in all_ph_used or cand in inherited_any or cand in inherited_int:
                        pid += 1
                        cand = f"_s{pid}_"
                    all_ph_used.add(cand)
                    ph_remap[placeholder] = cand
                    final_ph_any = cand
                if aph in lit_ph_forbidden and aph != placeholder:
                    cand = f"_n{pid}_"
                    while cand in all_ph_used or cand in inherited_any or cand in inherited_int:
                        pid += 1
                        cand = f"_n{pid}_"
                    all_ph_used.add(cand)
                    ph_remap[aph] = cand
                    final_ph_int = cand
                elif aph == placeholder and placeholder in ph_remap:
                    final_ph_int = ph_remap[placeholder]
                if ph_remap:
                    for idx in emitted_ph_indices:
                        old_p = masked_parts[idx]
                        for old_ph, new_ph in ph_remap.items():
                            if old_ph in old_p:
                                old_p = old_p.replace(old_ph, new_ph)
                        masked_parts[idx] = old_p
                    if choice_tokens:
                        updated_ct: dict[tuple[str, ...] | int, str] = {}
                        for key, tok in choice_tokens.items():
                            if isinstance(key, tuple):
                                new_k = []
                                for c in key:
                                    for old_ph, new_ph in ph_remap.items():
                                        if old_ph in c:
                                            c = c.replace(old_ph, new_ph)
                                    new_k.append(c)
                                key = tuple(new_k)
                            updated_ct[key] = tok
                        choice_tokens = updated_ct
            ph_out.extend((final_ph_any, final_ph_int))
        if choice_tokens and emitted_alt_indices:
            assembled_forbidden = {f"{m.group(0)}_" for m in _ALT_PREFIX_RE.finditer(lit_runs)}
            assembled_forbidden.update(f"_{m.group(0)}" for m in _ALT_SUFFIX_RE.finditer(lit_runs))
            for key in choice_tokens:
                if isinstance(key, tuple):
                    for ch_s in key:
                        assembled_forbidden.update(
                            f"{m.group(0)}_" for m in _ALT_PREFIX_RE.finditer(ch_s)
                        )
                        assembled_forbidden.update(
                            f"_{m.group(0)}" for m in _ALT_SUFFIX_RE.finditer(ch_s)
                        )
            if any(tok in assembled_forbidden for tok in choice_tokens.values()):
                all_forbidden = assembled_forbidden | (text_alt_tokens or set()) | used_tokens
                remap: dict[str, str] = {}
                new_choice_tokens: dict[tuple[str, ...] | int, str] = {}
                for key, tok in choice_tokens.items():
                    if tok in assembled_forbidden:
                        new_tok = f"_a{next_alt_id}_"
                        while (
                            new_tok in all_forbidden
                            or new_tok in inherited_any
                            or new_tok in inherited_int
                        ):
                            next_alt_id += 1
                            new_tok = f"_a{next_alt_id}_"
                        next_alt_id += 1
                        all_forbidden.add(new_tok)
                        remap[tok] = new_tok
                        new_choice_tokens[key] = new_tok
                    else:
                        new_choice_tokens[key] = tok
                for idx in emitted_alt_indices:
                    old_tok = masked_parts[idx]
                    if old_tok in remap:
                        masked_parts[idx] = remap[old_tok]
                choice_tokens = new_choice_tokens
    if singleton_pieces_out is not None and _op_alt_active() and len(op_alts) == 1:
        singleton_pieces_out.append(tuple(op_alts[0]))
    alt_variants = list(dict.fromkeys("".join(a) for a in op_alts)) if _op_alt_active() else []
    token_alts = [(tok, choices) for choices, tok in choice_tokens.items()]
    return (
        lx.subs, lx.sub_toks, lx.sub_unread, "".join(masked_parts),
        tuple(prefix_starts), lx.charged_spans, alt_variants, can_be_empty, token_alts,
        op_ovf_flags if op_overflow else -1,
    )


def _script_tokens(
    cmd: str,
    _depth: int = 0,
    drop_case_patterns: bool = False,
    strict_subscripts: bool = True,
    _heredoc_phs: tuple[tuple[str, ...], tuple[str, ...]] = ((), ()),
    _heredoc_alts: _AltEntries = (),
) -> tuple[list[str], str, int]:
    """(tokens, unread, unread_line) of a whole script, its commands separated by `;`.
    NOTHING IS REMOVED that bash would run: heredoc bodies and comments go, redirection
    targets leave the argv, substitutions are read as commands.

    `unread` is the text from where the script stopped parsing (an unterminated quote or
    substitution), and `unread_line` its 1-based line in `cmd` (0 when it came from inside
    a substitution). bash runs the complete lines before it; the caller decides about the
    rest.
    """
    lx = _BashLexer(
        cmd,
        _depth,
        drop_case_patterns=drop_case_patterns,
        strict_subscripts=strict_subscripts,
        heredoc_phs=_heredoc_phs,
        heredoc_alts=_heredoc_alts,
    )
    complete = lx.lex()
    toks = lx.toks
    if lx.sub_toks:
        toks.extend(lx.sub_toks)
    unread = "" if complete else cmd[lx.i:]
    unread_line = 0 if complete else cmd.count("\n", 0, lx.i) + 1
    if not unread and lx.sub_unread:
        unread, unread_line = lx.sub_unread, 0
    # nesting is bounded by _BashLexer, which raises _TooDeep. A body collected twice
    # at the same originating depth is read once.
    for entry in dict.fromkeys(lx.subs):
        if len(entry) == 4:
            sub, sub_depth, sub_phs, sub_alts = entry
        elif len(entry) == 3:
            sub, sub_depth, sub_phs = entry
            sub_alts = _heredoc_alts
        else:
            sub, sub_depth = entry
            sub_phs = _heredoc_phs
            sub_alts = _heredoc_alts
        sub_toks, sub_unread, _line = _sub_script_tokens(
            sub, sub_depth, drop_case_patterns, strict_subscripts, sub_phs, sub_alts)
        toks.append(_SEP)
        toks.extend(sub_toks)
        if not unread and sub_unread:
            unread, unread_line = sub_unread, 0
    return toks, unread, unread_line


@functools.lru_cache(maxsize=512)
def _sub_script_tokens(
    cmd: str,
    depth: int,
    drop_case_patterns: bool = False,
    strict_subscripts: bool = True,
    heredoc_phs: tuple[tuple[str, ...], tuple[str, ...]] = ((), ()),
    heredoc_alts: _AltEntries = (),
) -> tuple[tuple, str, int]:
    """_script_tokens of a substitution body, read once however often it is collected.
    A body not read before is charged to the reading's re-read budget: nested
    `eval "$(...)"` restarts the depth and misses this cache at every level (11 s at
    24). Past the budget the whole command is judged unread."""
    _charge_reread(len(cmd))
    toks, unread, line = _script_tokens(
        cmd, depth, drop_case_patterns=drop_case_patterns,
        strict_subscripts=strict_subscripts, _heredoc_phs=heredoc_phs,
        _heredoc_alts=heredoc_alts)
    return tuple(toks), unread, line

