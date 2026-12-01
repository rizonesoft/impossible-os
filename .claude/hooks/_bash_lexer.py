#!/usr/bin/env python3
"""Shared bash shell lexer, token types, and wrapper/flock prefix reader.

Imported by `section_commit_gate.py` and `_codex_dispatch.py` (for
`attended_repair_guard.py` and `runner_bash_guard.py`) so cold guard
processes do not load the full commit gate.
"""
from __future__ import annotations

import collections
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


class _CollectedSubst(str):
    """A substitution fragment already collected during word lexing so deferred
    subscript evaluation does not re-expand it; `.masked` is the exact placeholder
    or replacement text (default `"_"`) preserving word boundaries, and
    `.prefix_starts` records offsets in `.masked` where a pattern replacement
    begins (so an unmatched parameter prefix could precede `[` in arithmetic)."""

    masked: str
    prefix_starts: tuple[int, ...]

    def __new__(cls, text: str, masked: str = "_", prefix_starts: tuple[int, ...] = ()):
        obj = super().__new__(cls, text)
        obj.masked = masked
        obj.prefix_starts = prefix_starts
        return obj


_SEP = _Op(";")
_SHELLS = frozenset(("bash", "sh", "zsh", "dash", "ksh"))
_SUBSCRIPT_OPEN_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\[")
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
                 placeholder: str = "_"):
        if depth > _MAX_NESTING:
            raise _TooDeep
        self.depth = depth
        self.drop_case_patterns = drop_case_patterns
        self.strict_subscripts = strict_subscripts
        self.s = src
        self.n = len(src) if end is None else end
        self.i = 0
        self.toks: list[str] = []
        self.sub_toks: list[str] = []
        self.subs: list[tuple[str, int]] = []  # (script_text, origin_depth)
        self.sub_unread: str = ""
        self.placeholder = placeholder
        # Shared close/parse caches for `$(` / `<(` / `>(` and `${...}` within the same
        # source string so nested quoted defaults/indices never re-lex or rescan quadratically.
        self.subst_close: dict[int, tuple] = {} if subst_close is None else subst_close
        self.param_close: dict[tuple[int, bool], int] = (
            {} if param_close is None else param_close
        )
        self.inner_span = 0  # bytes already accounted for by nested `_close_subst` children
        # [delim, strip, quoted, is_script]; is_script is settled when its command ends.
        self.heredocs: list[list] = []
        self.cmd_heredocs: list[int] = []  # heredocs of the command being read
        self.cmd_herestrings: list[str] = []  # and its `<<<` words
        self.cmd_subscripts: list[tuple[int, str, bool]] = []  # (word_idx, rest, is_assign_shape)
        self.cmd_printf_dests: dict[int, str] = {}  # word_idx -> masked `-vNAME[...]` text
        self.cmd_start_idx = 0  # index in self.toks where the current simple command started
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
                placeholder: str | None = None) -> tuple[str, tuple[int, ...]]:
        """Collect the commands inside `_expansions(...)` unless this lexer only finds a close.
        Returns `(masked, prefix_starts)`; when `need_mask` is False, skips building the
        masked string and offset table (collection-only callers such as data heredocs)."""
        ph = self.placeholder if placeholder is None else placeholder
        if self.collect:
            subs, sub_toks, sub_unread, masked, prefix_starts = _expansions(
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
            )
            if subs:
                self.subs.extend(subs)
            if sub_toks:
                self.sub_toks.extend(sub_toks)
            if not self.sub_unread and sub_unread:
                self.sub_unread = sub_unread
            return masked, prefix_starts
        return ph, ()

    def _scan_arith_subscripts(self, masked: str, prefix_starts: tuple[int, ...] = ()) -> None:
        """Inspect an exact masked arithmetic operand for deferred indexed-array references
        (`name[...]`) produced by quoted parameter replacements. Uses `find("[")` with a
        `pos`-bounded backward identifier check (plus `prefix_starts` for partial replacements
        whose unmatched parameter prefix could precede `[`) so scanning stays O(N) while
        subscript bodies are always parsed from exact, unmutated text."""
        if "[" not in masked or ("$" not in masked and "`" not in masked):
            return
        prefix_set = frozenset(prefix_starts)
        pos = 0
        n = len(masked)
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
                close = _BashLexer(masked, self.depth + 1)._close(idx + 1, "[", "]")
                end = close if close >= 0 else n
                self._expand(masked, self.depth + 1, start=idx + 1, end=end)
                pos = (close + 1) if close >= 0 else n
            else:
                pos = idx + 1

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
            self.inner_span += stop_at - i
            if do_collect:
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
        )
        sub.i, sub.stop_paren, sub.collect = i, True, True
        complete = sub.lex()
        if sub.stop_at < 0:
            return -1
        own_bytes = max(0, (sub.stop_at - i) - sub.inner_span)
        self.subst_close[i] = (
            sub.stop_at, sub.toks, sub.sub_toks, sub.subs, sub.sub_unread,
            complete, own_bytes, sub.i,
        )
        self.inner_span += sub.stop_at - i
        if do_collect:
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
                k = self._close_subst(i + 2, nest + 1, collect=False)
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
                        k = self._close_subst(k + 2, nest + 1, collect=False)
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
        has_prefix = False
        if p < n and s[p] in "!#":
            p1 = _skip_line_cont(s, p + 1, n)
            # `!` (indirection) and `#` (length) are prefixes only before a parameter
            # name or `@`/`*`; before an operator (`-`, `:`, `+`, `?`, `=`, `#`, `%`,
            # `/`, `^`, `,`) or `}`, `!` and `#` are the special parameters `$!` / `$#`.
            if p1 < n and (s[p1].isalnum() or s[p1] in "_@*"):
                p = p1
                has_prefix = True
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
            has_prefix, name_start, name_end, sub_end, p, op_ch, p_after_op, op_next,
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
            word.append(_CollectedSubst(s[i:k + 2], masked=self.placeholder))  # arithmetic: only the substitutions inside run
            self._expand_arith(s, start=i + 3, end=k, share_cache=True, nested_dquote=False)
            return k + 2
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
                has_prefix, name_start, name_end, sub_end, p, op_ch, p_after_op, op_next,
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
            if op_ch == "/":
                pat_start = (
                    _skip_line_cont(s, p_after_op + 1, k)
                    if op_next in ("/", "#", "%")
                    else p_after_op
                )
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
                )
                # Keep the exact replacement text in `.masked` and record offset 0 (plus
                # any nested replacement boundaries) in `.prefix_starts` so arithmetic
                # array-reference scanning knows an unmatched prefix of `$v` could precede `[`.
                masked_val = masked_rep or self.placeholder
                if masked_rep:
                    prefix_starts = (0,) + tuple(o for o in rep_prefixes if o > 0)
            else:
                # `$#` is always set to a nonempty decimal count, so unset/empty fallback
                # operands (`-`, `:-`, `=`, `:=`, `?`, `:?`) never execute in Bash.
                unreachable_default = (
                    not has_prefix
                    and name_start < k
                    and s[name_start] == "#"
                    and (op_ch in ("-", "=", "?") or (op_ch == ":" and op_next in ("-", "=", "?")))
                )
                if unreachable_default:
                    masked_val = self.placeholder
                else:
                    two_char = op_ch == ":" and op_next in ("-", "=", "?", "+")
                    known_op = op_ch in ("-", "=", "?", "+", ":", "#", "%", "^", ",", "@")
                    if two_char:
                        tail_start = _skip_line_cont(s, p_after_op + 1, k)
                    elif known_op:
                        tail_start = p_after_op
                    else:
                        tail_start = p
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
                        )
                    if emits_operand:
                        masked_val = masked_tail or self.placeholder
                        prefix_starts = tail_prefixes if masked_tail else ()
                    else:
                        masked_val = self.placeholder
            word.append(
                _CollectedSubst(s[i:k + 1], masked=masked_val, prefix_starts=prefix_starts),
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
        strip = s.startswith("-", self.i)
        if strip:
            self.i += 1
        while self.i < n and s[self.i] in " \t":
            self.i += 1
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

    def _expand_deferred_subscripts(self) -> None:
        raw = self._cmd_raw_words()
        if not raw:
            return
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
                    dest = self.cmd_printf_dests.get(j, opt)[2:]
                    m = _SUBSCRIPT_OPEN_RE.match(dest)
                    if m:
                        self._expand(dest[m.end():], self.depth + 1)
                j += 1

        eval_all = head in ("unset", "declare", "typeset", "local", "export", "readonly",
                            "read", "let", "mapfile", "readarray")
        arith_ops = ("-eq", "-ne", "-lt", "-le", "-gt", "-ge")
        in_cond_expr = self.in_cond or head == "[["

        for word_idx, rest, is_assign in self.cmd_subscripts:
            if is_assign and word_idx < prefix_end:
                self._expand(rest, self.depth + 1)
            elif eval_all and word_idx > head_pos:
                self._expand(rest, self.depth + 1)
            elif head == "printf" and word_idx in printf_v_indices:
                self._expand(rest, self.depth + 1)
            elif in_cond_expr:
                prev_tok = raw[word_idx - 1] if word_idx > 0 else ""
                next_tok = raw[word_idx + 1] if word_idx + 1 < len(raw) else ""
                if prev_tok == "-v" or prev_tok in arith_ops or next_tok in arith_ops:
                    self._expand(rest, self.depth + 1)
            elif head in ("[", "test") and word_idx > head_pos:
                prev_tok = raw[word_idx - 1] if word_idx > head_pos + 1 else ""
                if prev_tok == "-v":
                    self._expand(rest, self.depth + 1)

    def _end_command(self) -> None:
        """A simple command ended. When it is a shell reading its script from stdin
        (`bash <<EOF`, `bash -s -- a <<EOF`), EVERY heredoc it has is read as a script.
        Which one bash reads depends on descriptor plumbing (`3<<E <&3-`, `<&"3"`, a
        later `<file`) that this reader does not model, so it does not guess: a data
        heredoc that holds a commit is refused (one retry), a script is never missed."""
        if (self.cmd_heredocs or self.cmd_herestrings) and self._command_is_shell():
            for k in self.cmd_heredocs:
                self.heredocs[k][3] = True
            self.subs.extend((hs, self.depth + 1) for hs in self.cmd_herestrings)  # a here-string is a one-line script
        # A close-finding lexer keeps no substitutions, so it has nothing to expand. A printf
        # word is noted as it arrives (an attached `printf -v'a[$(x)]'` destination holds a
        # substitution); rebuilding the words of every command to look for one was a copy per
        # command (performance pass on section 47).
        if self.collect and (self.cmd_subscripts or self.cmd_has_printf):
            self._expand_deferred_subscripts()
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

    def _command_is_shell(self) -> bool:
        words: list[str] = []
        for tok in reversed(self.toks):
            if isinstance(tok, _Op):
                break
            words.append(tok)
        words.reverse()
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
        s = self.s
        for delim, strip, quoted, script in self.heredocs:
            body: list[str] = []
            while self.i < self.n:
                end = s.find("\n", self.i, self.n)
                line = s[self.i:end if end >= 0 else self.n]
                self.i = end + 1 if end >= 0 else self.n
                # An unquoted body joins a backslash-newline before the delimiter test.
                parts = [line]
                while not quoted and self.i < self.n and (len(parts[-1]) - len(parts[-1].rstrip("\\"))) % 2:
                    parts[-1] = parts[-1][:-1]
                    end = s.find("\n", self.i, self.n)
                    parts.append(s[self.i:end if end >= 0 else self.n])
                    self.i = end + 1 if end >= 0 else self.n
                line = "".join(parts) if len(parts) > 1 else line
                if (line.lstrip("\t") if strip else line) == delim:
                    break
                body.append(line)
            if script:  # fed to a shell: the body is a script and its commands run
                text = "\n".join(body)
                if not quoted:
                    # The outer shell expands an unquoted body first: `\\\\-n` reaches the
                    # inner shell as `\\-n`, outer substitutions run once here and are masked
                    # with a collision-free placeholder (absent from `text`, so it can never
                    # match a literal inner heredoc delimiter such as `cat <<'_'`), while
                    # escaped `\$(...)` becomes `$(...)` for the inner shell to run.
                    ph_id = 0
                    ph = "_s0_"
                    while ph in text:
                        ph_id += 1
                        ph = f"_s{ph_id}_"
                    text, _ = self._expand(
                        text, self.depth + 1, need_mask=True, heredoc_escapes=True,
                        placeholder=ph,
                    )
                self.subs.append((text, self.depth + 1))
            elif not quoted:  # an unquoted body expands as a whole: its substitutions run
                self._expand("\n".join(body), self.depth + 1)
        self.heredocs = []

    def lex(self) -> bool:
        """Tokenize the whole script; False when it ends inside a quote or substitution."""
        s, n = self.s, self.n
        word: list[str] = []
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
                                part.masked if isinstance(part, _CollectedSubst) else part for part in word
                            )
                            self._subscript(sub_text, word_idx)
                        if text.startswith("-v") and _SUBSCRIPT_OPEN_RE.match(text[2:]):
                            self.cmd_has_printf = True  # `printf -v'a[$(x)]'`: an attached destination
                            self.cmd_printf_dests[word_idx] = "".join(
                                part.masked if isinstance(part, _CollectedSubst) else part for part in word
                            )
                        self.toks.append(text)
                    elif self.word_quoted:
                        sub_text = "".join(
                            part.masked if isinstance(part, _CollectedSubst) else part for part in word
                        )
                        self._subscript(sub_text, 0)
                word.clear()
                inword = False
                self.word_quoted = False

        def redirect(op_len: int):
            nonlocal inword
            fd = "".join(word)
            if inword and not self.word_quoted and (fd.isdigit() or (fd.startswith("{") and fd.endswith("}"))):
                word.clear()  # `2>`, `{fd}>`: the number names a descriptor, not an argument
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

        while self.i < n:
            ch = s[self.i]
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
                while k < n and s[k] != '"':
                    c = s[k]
                    if c == "\\" and k + 1 < n:
                        nx = s[k + 1]
                        word.append("" if nx == "\n" else nx if nx in '$`"\\' else c + nx)
                        k += 2
                    elif c == "`" or (c == "$" and k + 1 < n and s[k + 1] in "({"):
                        k = self._subst(k, word, in_dquote=True)
                        if k < 0:
                            return False
                    else:
                        word.append(c)
                        k += 1
                if k >= n:
                    return False
                inword = self.word_quoted = True
                self.i = k + 1
                continue
            if ch == "`" or (ch == "$" and self.i + 1 < n and s[self.i + 1] in "({"):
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
                self.toks.append(_SEP)
                self.cmd_start_idx = len(self.toks)
                self.i += 1
                self._skip_heredoc_bodies()
                continue
            if ch == "(" and inword and word and word[-1][-1:] in ("@", "!", "*", "+", "?"):
                k = self._close(self.i + 1, "(", ")")  # extglob `@(y|z)`: part of the word
                if k < 0:
                    return False
                word.append(s[self.i:k + 1])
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
                    )
                    group.i = self.i + 1
                    group.pattern = True
                    if not group.lex():
                        return False
                    if group.subs:
                        self.subs.extend(group.subs)
                    if group.sub_toks:
                        self.sub_toks.extend(group.sub_toks)
                    if not self.sub_unread and group.sub_unread:
                        self.sub_unread = group.sub_unread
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
                        return True
                self.skip_operand = False
                self._end_command()
                two = s[self.i:self.i + 2]
                if two in ("&&", "||", "|&"):
                    self.toks.append(_Op(two))
                    self.i += 2
                else:
                    self.toks.append(_SEP if ch in ";()" else _Op(ch))
                    self.i += 1
                self.cmd_start_idx = len(self.toks)
                continue
            word.append(ch)
            inword = True
            self.i += 1
        end_word()
        self._end_command()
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
                placeholder: str = "_") -> tuple[list[tuple[str, int]], list[str], str, str, tuple[int, ...]]:
    """The commands inside the substitutions of `text` read as plain expanding text
    (an unquoted heredoc body, the inside of `${...}` or `$((...))`). With
    `single_quotes`, '...' and $'...' quote, as in an unquoted `${x:-'...'}`.
    With `split_slash`, the returned masked text contains only the replacement
    half after the first unquoted `/` (or `""` if none). When `need_mask` is False,
    skips constructing `masked_parts` and `prefix_starts`."""
    lx = _BashLexer(
        text,
        depth,
        drop_case_patterns=drop_case_patterns,
        strict_subscripts=strict_subscripts,
        end=end,
        subst_close=subst_close,
        param_close=param_close,
        placeholder=placeholder,
    )
    scratch: list[str] = []
    masked_parts: list[str] = []
    prefix_starts: list[int] = []
    cur_len = 0
    dquote = False  # a "..." opened inside: single quotes are text there
    seen_slash = False
    i = start
    while i < lx.n:
        ch = text[i]
        if ch == "\\":
            if heredoc_escapes:
                if i + 1 < lx.n and text[i + 1] == "\n":
                    i += 2
                    continue
                if i + 1 < lx.n and text[i + 1] in "\\$`":
                    if need_mask:
                        masked_parts.append(text[i + 1])
                        cur_len += 1
                    i += 2
                    continue
                if need_mask:
                    masked_parts.append("\\")
                    cur_len += 1
                i += 1
                continue
            if need_mask and i + 1 < lx.n and text[i + 1] != "\n":
                masked_parts.append(text[i + 1])
                cur_len += 1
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
            if need_mask:
                masked_parts.append(_text)
                cur_len += len(_text)
            continue
        if single_quotes and not dquote and ch == "'":
            k = text.find("'", i + 1, lx.n)
            if k < 0:
                break
            if need_mask:
                frag = text[i + 1:k]
                masked_parts.append(frag)
                cur_len += len(frag)
            i = k + 1
            continue
        if split_slash and not seen_slash and not dquote and ch == "/":
            seen_slash = True
            if need_mask:
                masked_parts.clear()
                prefix_starts.clear()
                cur_len = 0
            i += 1
            continue
        if ch == "`" or (ch == "$" and i + 1 < lx.n and text[i + 1] in "({"):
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
            if need_mask:
                if scratch and isinstance(scratch[-1], _CollectedSubst):
                    frag = scratch[-1].masked
                    if scratch[-1].prefix_starts:
                        prefix_starts.extend(cur_len + o for o in scratch[-1].prefix_starts)
                else:
                    frag = placeholder
                masked_parts.append(frag)
                cur_len += len(frag)
            i = k
            continue
        if need_mask:
            masked_parts.append(ch)
            cur_len += 1
        i += 1
    if not need_mask or (split_slash and not seen_slash):
        return lx.subs, lx.sub_toks, lx.sub_unread, "", ()
    return lx.subs, lx.sub_toks, lx.sub_unread, "".join(masked_parts), tuple(prefix_starts)


def _script_tokens(cmd: str, _depth: int = 0, drop_case_patterns: bool = False,
                   strict_subscripts: bool = True) -> tuple[list[str], str, int]:
    """(tokens, unread, unread_line) of a whole script, its commands separated by `;`.
    NOTHING IS REMOVED that bash would run: heredoc bodies and comments go, redirection
    targets leave the argv, substitutions are read as commands.

    `unread` is the text from where the script stopped parsing (an unterminated quote or
    substitution), and `unread_line` its 1-based line in `cmd` (0 when it came from inside
    a substitution). bash runs the complete lines before it; the caller decides about the
    rest.
    """
    lx = _BashLexer(cmd, _depth, drop_case_patterns=drop_case_patterns,
                    strict_subscripts=strict_subscripts)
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
    for sub, sub_depth in dict.fromkeys(lx.subs):
        sub_toks, sub_unread, _line = _sub_script_tokens(
            sub, sub_depth, drop_case_patterns, strict_subscripts)
        toks.append(_SEP)
        toks.extend(sub_toks)
        if not unread and sub_unread:
            unread, unread_line = sub_unread, 0
    return toks, unread, unread_line


@functools.lru_cache(maxsize=512)
def _sub_script_tokens(cmd: str, depth: int, drop_case_patterns: bool = False,
                       strict_subscripts: bool = True) -> tuple[tuple, str, int]:
    """_script_tokens of a substitution body, read once however often it is collected.
    A body not read before is charged to the reading's re-read budget: nested
    `eval "$(...)"` restarts the depth and misses this cache at every level (11 s at
    24). Past the budget the whole command is judged unread."""
    _charge_reread(len(cmd))
    toks, unread, line = _script_tokens(
        cmd, depth, drop_case_patterns=drop_case_patterns, strict_subscripts=strict_subscripts)
    return tuple(toks), unread, line

