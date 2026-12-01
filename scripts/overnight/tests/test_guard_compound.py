#!/usr/bin/env python3
"""The Bash safety guards see a guarded command behind shell grammar.

WHY (2026-11-17): attended_repair_guard and runner_bash_guard took a segment's
first word as its command, so `if true; then git reset --hard; fi` was read as
the command `then` and allowed. The same held for `do`, `!`, `{`, `time`, a
subshell paren and a `case` arm, all of which bash runs. Found by the plan pass
for the shell-walk deletion (automation hardening, grammar-accurate shell segmentation).
"""
from __future__ import annotations

import importlib.util
import pathlib
import subprocess

REPO = pathlib.Path(__file__).resolve().parents[3]


def _load(name):
    spec = importlib.util.spec_from_file_location(name, str(REPO / f".claude/hooks/{name}.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


ATTENDED = _load("attended_repair_guard")
RUNNER = _load("runner_bash_guard")

# Each wraps a command both guards refuse on its own.
SHAPES = [
    "if true; then {c}; fi",
    "if {c}; then :; fi",
    "if false; then :; elif true; then {c}; fi",
    "if false; then :; else {c}; fi",
    "while :; do {c}; done",
    "until false; do {c}; done",
    "for f in a; do {c}; done",
    "! {c}",
    "{{ {c}; }}",
    "({c})",
    "(true; {c})",
    "time {c}",
    "time -p {c}",
    "case x in x) {c};; esac",
    "case x in (x) {c};; esac",
    "case x in y) :;; x) {c};; esac",
    "case x in y|x) {c};; esac",
    "if true; then FOO=1 {c}; fi",
    "if true; then timeout 5 {c}; fi",
    "case x in x){c};; esac",
    "case x in y) :;; x){c};; esac",
    "case x in (x){c};; esac",
    "({c}) 2>/dev/null",
    "({c}) >/dev/null 2>&1",
    "(env {c})",
    "(FOO=1 {c})",
    "(command {c})",
    "case x in x)env {c};; esac",
    "case x in (x)FOO=1 {c};; esac",
    "if true; then (sudo {c}); fi",
    "if true; then >/dev/null {c}; fi",
    "2>/dev/null {c}",
    "> /dev/null {c}",
    "git 2>/dev/null reset --hard",
    "git > /dev/null reset --hard",
    ">& 2 {c}",
    "git >& 2 reset --hard",
    "<& 0 {c}",
    "git>/dev/null reset --hard",
    "git reset>/dev/null --hard",
    "git reset --hard>/dev/null",
    "git reset&>/dev/null --hard",
    "git reset --hard&>/dev/null",
    "git&>>log reset --hard",
    "bash -c 'echo ok >/dev/null; {c}'",
    "bash -c 'echo ok 2>&1; {c}' >/dev/null",
    "sh -c \"{c} >/dev/null\"",
    "git 2>\"reset errors.txt\" reset --hard",
    "git>\"reset log.txt\" reset --hard",
    "if true; then >\"/tmp/review log\" {c}; fi",
    "git reset --hard >\"/tmp/a b\"",
    "git 2>&1> /dev/null reset --hard",
    "git >x2>y reset --hard",
    "git 2>&1&>x reset --hard",
    "git >| /dev/null reset --hard",
    "git>|/dev/null reset --hard",
    "git << 'MSG' reset --hard\nx\nMSG",
    "git <<- MSG reset --hard\nx\nMSG",
    "git <<MSG reset --hard\nx\nMSG",
    "timeout 2>/dev/null 5 {c}",
    "sudo 2>/dev/null -n {c}",
    "env >/dev/null FOO=1 {c}",
    "timeout > >(tee /dev/null) 5 {c}",
    "git > >(tee /dev/null) reset --hard",
    "git 2> >(tee -a log >&2) reset --hard",
    "git >(tee a b) reset --hard",
    "git > \"(reset.log\" reset --hard",
    "git >\"(log\" reset --hard",
    "git >\"|\" reset --hard",
    "git >\"&\" reset --hard",
    "git > >(tee \"(log\") reset --hard",
    "git > >(echo \")\" x) reset --hard",
    # Grammar shapes:
    # - separator inside process substitution
    "git > >(tee x | cat) reset --hard",
    # - command after a heredoc body or process substitution
    "cat <<EOF\nhello world\nEOF\n{c}",
    "cat <<'EOF'\nhello world\nEOF\n{c}",
    "cat > >(tee /dev/null); {c}",
    # - body of a command or process substitution
    "cat > >({c})",
    "cat < <({c})",
    'cat >"$({c})"',
    "cat >$({c})",
    "cat >`{c}`",
    'echo "${{x:-$({c})}}"',
    # - named descriptor, empty quoted target, $(...) and arithmetic targets
    "{{fd}}>/dev/null {c}",
    "git {{fd}}>/dev/null reset --hard",
    'git <<<"" reset --hard',
    "git >$(echo /dev/null) reset --hard",
    "git >$((1+1)) reset --hard",
    # - quoted separator target
    'git > "|" reset --hard',
    'git > ";" reset --hard',
]
REFUSED = "git reset --hard"


def test_attended_guard_sees_through_shell_grammar():
    assert ATTENDED._scan(REFUSED), "control: the bare command must be refused"
    missed = [s for s in SHAPES if not ATTENDED._scan(s.format(c=REFUSED))]
    assert not missed, f"attended_repair_guard allowed: {missed}"


def test_runner_guard_sees_through_shell_grammar():
    assert RUNNER._scan_command(REFUSED), "control: the bare command must be refused"
    missed = [s for s in SHAPES if not RUNNER._scan_command(s.format(c=REFUSED))]
    assert not missed, f"runner_bash_guard allowed: {missed}"


def test_harmless_compounds_stay_allowed():
    for cmd in ("if true; then git status; fi", "case x in x) echo git reset --hard;; esac",
                "while :; do git log -1; done", "(git diff --stat)", "time git status",
                "if git diff --quiet; then echo clean; fi", "git status 2>/dev/null",
                ">/dev/null git log -1", "bash -c 'echo ok >/dev/null; git status'",
                "git status 2>\"status errors.txt\"", "echo 'git reset --hard >x'",
                "git log >\"/tmp/a b\" -1", "git 2>&1> /dev/null status",
                "git >| /dev/null status", "git status >|x | head",
                "git << 'MSG' status\nx\nMSG", "timeout 2>/dev/null 5 git status",
                "git > >(tee /dev/null) status",
                # Harmless twins for grammar shapes:
                "git > >(tee x | cat) status",
                "cat <<'EOF'\ngit reset --hard\nEOF\ngit status",
                "cat <<EOF\nhello world\nEOF\ngit status",
                "cat > >(git status)",
                'cat >"$(git status)"',
                "{fd}>/dev/null git status",
                'git <<<"" status',
                "git >$(echo /dev/null) status",
                "git >$((1+1)) status",
                'git > "|" status',
                'git > ";" status',
                "git log -- '>(notes)'",
                'git log -- "<(notes)"',
                # Case patterns are pattern data, never executed commands:
                "case x in (source) :;; esac",
                "case x in (eval|source) echo ok;; esac",
                # Literal array-shaped text in printf is data, not an array subscript:
                "printf '%s' 'arr[$(source something)]'",
                "printf '%s' 'arr[$(source something)]=literal'",
                "printf '%s %s' '-version' 'arr[$(source something)]'",
                "printf -v out '%s' 'arr[$(source something)]'",
                "printf -vout '%s' 'arr[$(source something)]'",
                # Nameref predicate -R does not evaluate indexed-array subscripts:
                "[[ -R 'arr[$(source something)]' ]]",
                # Completed conditional with operator-shaped operand or standalone word must close in_cond:
                "[[ a != '==' ]] && echo -v 'arr[$(git reset --hard)]'",
                "[[ == ]] && echo -v 'arr[$(git reset --hard)]'",
                "[[ -n == ]] && echo -v 'arr[$(git reset --hard)]'",
                "git --namespace <(:) status",
                "git --shallow-file /dev/null status",
                "git --attr-source HEAD status",
                "gh --repo <(:) pr list",
                "env --ignore-signal git status",
                "env --ignore-signal=PIPE git status",
                "env -a fake_name git status",
                "env -a >(cat) git status"):
        assert not ATTENDED._scan(cmd), f"attended_repair_guard refused {cmd!r}"
        assert not RUNNER._scan_command(cmd), f"runner_bash_guard refused {cmd!r}"


def test_quoted_procsub_and_descriptor_pathnames_are_preserved_for_git_add():
    """Quoted pathnames spelled like process substitutions or fd prefixes reach git add
    intact, while unquoted process substitutions or descriptors are stripped."""
    assert not ATTENDED._scan("git add '>(notes)'")
    assert not ATTENDED._scan('git add "<(notes)"')
    assert not ATTENDED._scan("git add '2'>/dev/null")
    assert not ATTENDED._scan('git add "{fd}">/dev/null')
    assert not ATTENDED._scan("git add '2'<<EOF\nx\nEOF")
    assert ATTENDED._scan("git add >(notes)"), "unquoted process substitution should be stripped"
    assert ATTENDED._scan("git add 2>/dev/null"), "unquoted fd 2 should be stripped leaving bare git add"


def test_case_pattern_vs_arm_body_and_array_subscript_context():
    """A guarded word in a case pattern is harmless, in the arm body or pattern expansion
    is refused; quoted array subscripts are judged only in subscript-evaluating contexts."""
    assert not RUNNER._scan_command("case x in (source) :;; esac")
    assert RUNNER._scan_command("case x in (source) source /tmp/x;; esac")
    assert ATTENDED._scan("case x in ($(git reset --hard)) :;; esac")
    assert RUNNER._scan_command("case x in ($(git reset --hard)) :;; esac")
    assert not RUNNER._scan_command("printf '%s' 'arr[$(source something)]'")
    assert not RUNNER._scan_command("printf '%s' 'arr[$(source something)]=literal'")
    assert not RUNNER._scan_command("printf '%s %s' '-version' 'arr[$(source something)]'")
    assert not RUNNER._scan_command("printf -v out '%s' 'arr[$(source something)]'")
    assert not RUNNER._scan_command("printf -vout '%s' 'arr[$(source something)]'")
    assert not RUNNER._scan_command("[[ -R 'arr[$(source something)]' ]]")
    assert ATTENDED._scan("printf -v 'arr[$(git reset --hard)]' '%s' ok")
    assert RUNNER._scan_command("printf -v 'arr[$(git reset --hard)]' '%s' ok")
    assert ATTENDED._scan("printf -v'arr[$(git reset --hard)]' '%s' ok")
    assert RUNNER._scan_command("printf -v'arr[$(git reset --hard)]' '%s' ok")
    assert ATTENDED._scan("unset 'arr[$(git reset --hard)]'")
    assert RUNNER._scan_command("unset 'arr[$(git reset --hard)]'")
    assert ATTENDED._scan("arr['$(git reset --hard)']=1")
    assert RUNNER._scan_command("arr['$(git reset --hard)']=1")
    assert ATTENDED._scan("[[ -v 'arr[$(git reset --hard)]' ]]")
    assert RUNNER._scan_command("[[ -v 'arr[$(git reset --hard)]' ]]")
    assert ATTENDED._scan("[[ 1 -eq 1 && -v 'arr[$(git reset --hard)]' ]]")
    assert RUNNER._scan_command("[[ 1 -eq 1 && -v 'arr[$(git reset --hard)]' ]]")
    assert ATTENDED._scan("if [[ 1 -eq 1 && -v 'arr[$(git reset --hard)]' ]]; then :; fi")
    assert RUNNER._scan_command("if [[ 1 -eq 1 && -v 'arr[$(git reset --hard)]' ]]; then :; fi")
    assert ATTENDED._scan("time -p [[ 1 -eq 1 && -v 'arr[$(git reset --hard)]' ]]")
    assert RUNNER._scan_command("time -p [[ 1 -eq 1 && -v 'arr[$(git reset --hard)]' ]]")
    assert ATTENDED._scan("[[ ']]' && -v 'arr[$(git reset --hard)]' ]]")
    assert RUNNER._scan_command("[[ ']]' && -v 'arr[$(git reset --hard)]' ]]")
    assert ATTENDED._scan("[[ x != ]] && -v 'arr[$(git reset --hard)]' ]]")
    assert RUNNER._scan_command("[[ x != ]] && -v 'arr[$(git reset --hard)]' ]]")
    assert ATTENDED._scan("[[ -n == && -v 'arr[$(git reset --hard)]' ]]")
    assert RUNNER._scan_command("[[ -n == && -v 'arr[$(git reset --hard)]' ]]")
    assert ATTENDED._scan("git --namespace <(:) reset --hard")
    assert RUNNER._scan_command("git --namespace <(:) reset --hard")
    assert ATTENDED._scan("git --shallow-file /dev/null reset --hard")
    assert RUNNER._scan_command("git --shallow-file /dev/null reset --hard")
    assert ATTENDED._scan("git --attr-source HEAD reset --hard")
    assert RUNNER._scan_command("git --attr-source HEAD reset --hard")
    assert RUNNER._scan_command("gh --repo <(:) pr merge 123")
    assert ATTENDED._scan("[[ 1 -eq 1 && 'arr[$(git reset --hard)]' -eq 0 ]]")
    assert RUNNER._scan_command("[[ 1 -eq 1 && 'arr[$(git reset --hard)]' -eq 0 ]]")
    assert ATTENDED._scan("test -v 'arr[$(git reset --hard)]'")
    assert RUNNER._scan_command("test -v 'arr[$(git reset --hard)]'")
    # Bare GNU env signal options (optional =SIG only) and -a/--argv0 must expose the executable:
    for env_cmd in (
        "env --ignore-signal git reset --hard",
        "env --default-signal git reset --hard",
        "env --block-signal git reset --hard",
        "env --ignore-signal=PIPE git reset --hard",
        "env -a fake_name git reset --hard",
        "env -afake_name git reset --hard",
        "env -a >(cat) git reset --hard",
        "env --argv0 fake_name git reset --hard",
        "env --argv0=fake_name git reset --hard",
    ):
        assert ATTENDED._scan(env_cmd), f"attended_repair_guard allowed {env_cmd!r}"
        assert RUNNER._scan_command(env_cmd), f"runner_bash_guard allowed {env_cmd!r}"
    # GNU env -S / --split-string (including getopt_long abbreviations) is refused conservatively:
    for split_cmd in (
        "env -S 'git reset --hard'",
        "env --split-string='git reset --hard'",
        "env --split='git reset --hard'",
        "env --s='git reset --hard'",
        "env -iS 'git reset --hard'",
        "env -S 'bash' <<'EOF'\ngit reset --hard\nEOF",
        "env -S 'A=1 SKIP_COUNT=1 git status'",
    ):
        assert ATTENDED._scan(split_cmd), f"attended_repair_guard allowed {split_cmd!r}"
        assert RUNNER._scan_command(split_cmd), f"runner_bash_guard allowed {split_cmd!r}"


def test_a_parser_failure_refuses_in_both_guards():
    """A parser that raises (its module unreadable) leaves the command unjudged, so both guards
    refuse it, including a shape no hazard word names (section 47 completion pass 6)."""
    saved = RUNNER._cd.guard_commands, ATTENDED._cd.guard_commands

    def broken(_cmd):
        raise OSError(5, "Input/output error")

    RUNNER._cd.guard_commands = ATTENDED._cd.guard_commands = broken
    try:
        for cmd in ("source ./setup.sh", "git reset --hard"):
            assert RUNNER._scan_command(cmd), f"runner_bash_guard allowed {cmd!r}"
            assert ATTENDED._scan(cmd), f"attended_repair_guard allowed {cmd!r}"
    finally:
        RUNNER._cd.guard_commands, ATTENDED._cd.guard_commands = saved


def test_a_gh_mutation_behind_grammar_is_refused():
    for shape in ("(command gh pr merge 123)", 'gh 2>"merge errors.txt" pr merge 123',
                  "gh 2>&1> /dev/null pr merge 123", "gh >| /dev/null pr merge 123",
                  "case x in x)env gh pr merge 1;; esac", "if :; then gh pr merge 1; fi",
                  # Grammar gh shapes:
                  "gh > >(tee x | cat) pr merge 123",
                  "cat <<EOF\nhello\nEOF\ngh pr merge 123",
                  "cat > >(gh pr merge 123)",
                  'cat >"$(gh pr merge 123)"',
                  "{fd}>/dev/null gh pr merge 123",
                  'gh <<<"" pr merge 123',
                  "gh >$(echo /dev/null) pr merge 123",
                  "gh >$((1+1)) pr merge 123",
                  'gh > "|" pr merge 123',
                  "cat > >(tee /dev/null); gh pr merge 123"):
        assert RUNNER._scan_command(shape), f"runner_bash_guard allowed {shape!r}"
    # The harmless twin of a command after a completed process substitution.
    twin = "cat > >(tee /dev/null); git status"
    assert not ATTENDED._scan(twin) and not RUNNER._scan_command(twin), twin


def test_parser_exhaustion_refuses_in_both_guards():
    """Parser exhaustion (nesting or reread budget) must return exhausted=True and be
    refused with the exhaustion verdict even on an otherwise harmless command."""
    deep = "$(echo " * 30 + "x" + ")" * 30
    harmless_deep = f"echo ok; echo {deep}"
    _, _, exhausted = ATTENDED._cd.guard_commands(harmless_deep)
    assert exhausted is True
    assert "nesting/reread limit" in ATTENDED._scan(harmless_deep)
    assert "nesting/reread limit" in RUNNER._scan_command(harmless_deep)

    # Exercise the reread-budget boundary independently with a small budget.
    scg = ATTENDED._cd._load_bash_lexer()
    old_budget = scg._REREAD_BUDGET
    scg._REREAD_BUDGET = 40
    try:
        over_budget = "echo $(echo " + "a" * 80 + ")"
        _, _, exhausted_b = ATTENDED._cd.guard_commands(over_budget)
        assert exhausted_b is True
        assert "nesting/reread limit" in ATTENDED._scan(over_budget)
        assert "nesting/reread limit" in RUNNER._scan_command(over_budget)
    finally:
        scg._REREAD_BUDGET = old_budget


def test_attended_override_is_scoped_to_its_own_assignment_prefix():
    """ATTENDED_REPAIR_OVERRIDE=1 in an ordinary argument or wrapper option value never
    exempts; in a command's assignment prefix it resolves in execution order and exempts
    only that command, never siblings or substitutions."""
    assert not ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 git add -A")
    assert not ATTENDED._scan("env ATTENDED_REPAIR_OVERRIDE=1 git add -A")
    assert not ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=0 ATTENDED_REPAIR_OVERRIDE=1 git add -A")
    assert ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 ATTENDED_REPAIR_OVERRIDE=0 git reset --hard"), (
        "earlier override won over later disable")
    assert ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 env -u ATTENDED_REPAIR_OVERRIDE git reset --hard"), (
        "override survived env -u unset")
    assert ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 env -uATTENDED_REPAIR_OVERRIDE git reset --hard"), (
        "override survived attached env -uVAR unset")
    assert ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 env -iuATTENDED_REPAIR_OVERRIDE git reset --hard"), (
        "override survived bundled env -iuVAR unset")
    assert ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 env -i git reset --hard"), (
        "override survived env -i clear")
    assert ATTENDED._scan("env -C ATTENDED_REPAIR_OVERRIDE=1 git reset --hard"), (
        "env -C directory operand granted override")
    assert ATTENDED._scan("git commit -m ATTENDED_REPAIR_OVERRIDE=1"), (
        "ordinary argument matched override")
    assert ATTENDED._scan("ATTENDED_REPAIR_OVERRIDE=1 git add -A && git reset --hard"), (
        "scoped override exempted a sibling command")
    assert ATTENDED._scan('ATTENDED_REPAIR_OVERRIDE=1 echo "$(git reset --hard)"'), (
        "scoped override exempted a command substitution body")
    assert ATTENDED._scan("cat <<'EOF'\nATTENDED_REPAIR_OVERRIDE=1\nEOF\ngit reset --hard"), (
        "heredoc text exempted a following command")


def test_a_long_quoted_pattern_scales_linearly():
    """One word holding 220,000 `)` took 6.5 s when each `)` re-sliced the word."""
    import time
    cmd = "case x in '" + ")" * 220000 + "') echo ok;; esac"
    t0 = time.monotonic()
    ATTENDED._scan(cmd)
    RUNNER._scan_command(cmd)
    took = time.monotonic() - t0
    assert took < 2.5, f"two guard scans of a 220 KB pattern took {took:.2f} s"


def test_quote_masks_agree_with_shlex():
    """The quote mask is what tells `2>"a b"` (a redirection) from a quoted
    `bash -c` body; a word whose mask is missing reads as all unquoted."""
    cd = ATTENDED._cd
    for cmd, unquoted in (('git 2>"a b" x', ["111", "11000", "1"]),
                          ("bash -c 'x >y'", ["1111", "11", "0000"]),
                          (r'echo a\ b "x\"y"', ["1111", "101", "000"])):
        toks = cd._tokenize(cmd)
        got = ["".join(str(b) for b in t.unquoted) for t in toks]
        assert got == unquoted, f"{cmd!r}: masks {got}, expected {unquoted}"


def test_nested_cases_scale_linearly():
    """A 420 KB nested-case command took 6.4 s (the hook timeout is 5 s) when each
    case rescanned and copied the rest of the tokens."""
    import time
    cmd = "case x in x) " * 1000 + "echo " + "x " * 200000 + ";; esac" * 1000
    t0 = time.monotonic()
    ATTENDED._scan(cmd)
    RUNNER._scan_command(cmd)
    took = time.monotonic() - t0
    assert took < 2.5, f"two guard scans of a 420 KB nested case took {took:.2f} s"


def test_nested_shell_depth_limit_refuses_in_both_guards():
    """Nested `bash -c` at _MAX_DEPTH still inspects the inner command (allowing a
    read-only verb), while exceeding _MAX_DEPTH refuses with `indirection depth`
    in both attended_repair_guard and runner_bash_guard."""
    import shlex
    at_limit = "git status"
    for _ in range(ATTENDED._MAX_DEPTH):
        at_limit = f"bash -c {shlex.quote(at_limit)}"
    assert not ATTENDED._scan(at_limit), f"attended guard refused at _MAX_DEPTH: {at_limit!r}"
    assert not RUNNER._scan_command(at_limit), f"runner guard refused at _MAX_DEPTH: {at_limit!r}"

    over_limit = f"bash -c {shlex.quote(at_limit)}"
    assert ATTENDED._scan(over_limit) == "indirection depth"
    assert RUNNER._scan_command(over_limit) == "indirection depth"


def _both(cmd):
    return bool(ATTENDED._scan(cmd)), bool(RUNNER._scan_command(cmd))


def test_wrapper_operands_and_timed_shell_heredocs_reach_the_command():
    """Main's first round on section 47 (2026-12-01): `flock -n .lock CMD` was read as
    the command `.lock`, `/usr/bin/env CMD` as `/usr/bin/env`, and the heredoc of
    `time -p bash` was dropped as data, so a hard reset in any of them passed."""
    for shape in ("flock -n .lock {c}", "flock -w 5 f {c}", "/usr/bin/env {c}", "flock -- /dev/null {c}",
                  "flock -- /dev/null -c '{c}'", "flock -n -- f -c '{c}'",
                  "flock -xw 1 /dev/null {c}", "flock --time 1 f {c}", "flock -- -lock {c}",
                  "flock --wait 1 /dev/null {c}",
                  "flock f -c '{c}'", "flock -c '{c}' f", "time -p bash <<'EOF'\n{c}\nEOF"):
        assert _both(shape.format(c=REFUSED)) == (True, True), shape
    for twin in ("flock -n .lock make", "flock -- /dev/null printf marker", "flock -xw 1 /dev/null printf marker", "flock --wait 1 /dev/null printf marker", "flock -- -lock make", "flock -- /dev/null -c 'printf marker'", "/usr/bin/env python3 -V", "flock f -c 'make'",
                 "time -p bash <<'EOF'\necho ok\nEOF", "time -p cat <<'EOF'\ngit reset --hard\nEOF"):
        assert _both(twin) == (False, False), twin


def test_flock_is_read_as_util_linux_reads_it():
    """Four review rounds each found another flock option shape the guards misread (section 47),
    so the reading is checked against the installed flock itself: for each shape, the word
    flock runs is the word _flock_prefix names as the command."""
    import os
    import shutil
    import signal
    import subprocess
    import tempfile
    if not shutil.which("flock"):
        return

    def run_bounded(argv, cwd):
        # flock forks the command: on timeout the whole process group goes, never only flock.
        p = subprocess.Popen(argv, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True, start_new_session=True)
        try:
            out, err = p.communicate(timeout=10)
        finally:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            p.wait()
        return out, err
    gate = ATTENDED._cd._load_bash_lexer()
    shapes = (["lk"], ["-x", "lk"], ["-xw", "1", "lk"], ["-w1", "lk"],
              ["-nw", "5", "lk"], ["-xE", "7", "lk"], ["--timeout=1", "lk"],
              ["--time", "1", "lk"], ["--conflict-exit-code", "3", "lk"],
              ["--wait", "1", "lk"], ["--wait=1", "lk"], ["--nonblock", "lk"],
              ["--", "lk"], ["-s", "--", "lk"])
    # Every probe locks `lk` in its own temporary directory: a shared inode such as /dev/null
    # makes a concurrent run's `--nonblock` probe exit before running the marker.
    with tempfile.TemporaryDirectory() as d:
        for opts in shapes:
            argv = ["flock", *opts, "printf", "marker"]
            out, err = run_bounded(argv, d)
            assert out == "marker", (argv, err)
            i, script = gate._flock_prefix(argv, 1)
            assert script is None and argv[i] == "printf", (argv, i, script)
            sh = ["flock", *opts, "-c", "printf marker"]
            out, err = run_bounded(sh, d)
            assert out == "marker", (sh, err)
            assert gate._flock_prefix(sh, 1)[1] == "printf marker", sh
        # Every long option the binary accepts with a separate value (aliases `--help` does not
        # list included) is one the parser reads as taking a value: probe each word in the binary.
        words = subprocess.run(["strings", "-n", "3", shutil.which("flock")], capture_output=True,
                               text=True, timeout=10).stdout.split()
        names = sorted({w for w in words if w.isascii() and w.replace("-", "").isalpha() and w.islower()})
        for name in names:
            if name == "command":  # before the lock flock refuses it; the parser judges it (a script)
                continue
            argv = ["flock", f"--{name}", "1", "lk", "printf", "marker"]
            out, _err = run_bounded(argv, d)
            i, _script = gate._flock_prefix(argv, 1)
            assert (out == "marker") == (argv[i:i + 1] == ["printf"]), (name, out, argv[i:])


def test_data_expressions_and_queries_are_not_commands():
    """Array elements and an `=~` regex are data; `env --help/--version` print and exit;
    a literal `SKIP_X=1` argument sets nothing. A real substitution or override in the
    same position is still refused (section 47, main round 1)."""
    for harmless in ("args=(git reset --hard)", "a=(x\n y); git status", "arr+=(one two)",
                     "[[ $verb =~ ^(source|eval)$ ]]", "[[ $v =~ (a b) ]]",
                     "env --version", "env --help", "printf '%s' SKIP_COUNT=1",
                     "builtin printf '%s' SKIP_COUNT=1", "builtin -- printf '%s' SKIP_COUNT=1", '[[ "x;source" =~ ^(x;source)$ ]]'):
        assert _both(harmless) == (False, False), harmless
    for refused in ("x=($(git reset --hard))", "a=( [k]=$(git reset --hard) )",
                    "args=(a b); git reset --hard", "[[ $v =~ ^(a)$ ]] && git reset --hard",
                    "env --version; git reset --hard",
                    '[[ "x;source" =~ ^(x;source)$ ]] && git reset --hard'):
        assert _both(refused) == (True, True), refused
    for override in ("SKIP_COUNT=1 git commit -m x", "export SKIP_COUNT=1", "builtin export SKIP_COUNT=1", "builtin -- export SKIP_COUNT=1", "env SKIP_COUNT=1 true",
                     "declare -x GIT_CONFIG_COUNT=1"):
        assert RUNNER._scan_command(override), override


def test_flock_options_are_never_read_deep_into_the_word_deque():
    """Indexing deep into the commit gate's word deque is O(distance) per read, so reading
    flock's options by index was quadratic (section 47 performance pass 2). Deterministic:
    a counting deque records every indexed read the wrapper walk makes."""
    import collections
    import types
    gate = ATTENDED._cd._load_bash_lexer()
    deepest = [0]

    class CountingDeque(collections.deque):
        def __getitem__(self, k):
            if isinstance(k, int):
                deepest[0] = max(deepest[0], k)
            return super().__getitem__(k)

    words = ["flock"] + ["-x"] * 4000 + ["lk", "git", "reset", "--hard"]
    saved = gate.collections
    gate.collections = types.SimpleNamespace(deque=CountingDeque, Counter=collections.Counter)
    try:
        got, script = gate._walk_wrappers(words)
    finally:
        gate.collections = saved
    assert script is None and got[:2] == ["git", "reset"], got[:3]
    assert deepest[0] < 64, f"an indexed read {deepest[0]} words into the deque"


def test_a_wide_command_of_conditional_openers_scales_linearly():
    """Each unquoted `[[` argument copied the whole command so far: quadratic."""
    import time
    cmd = "printf " + " ".join(["[["] * 64000)
    t0 = time.monotonic()
    ATTENDED._scan(cmd)
    RUNNER._scan_command(cmd)
    took = time.monotonic() - t0
    assert took < 2.5, f"two guard scans of 64,000 `[[` arguments took {took:.2f} s"


def test_nested_substitutions_lex_each_body_once():
    """The close-finding walk and command collection share one parse, so nested
    `$(...)` bodies run depth + 1 lexer passes (1, 2, 3, 4) rather than quadratic
    (1, 3, 6, 10), and expansion/extglob/ANSI-C paths keep refusing."""
    bl = ATTENDED._cd._load_bash_lexer()
    orig_lex = bl._BashLexer.lex
    counts = []
    try:
        for depth in range(4):
            passes = [0]

            def counted(self, _orig=orig_lex, _passes=passes):
                _passes[0] += 1
                return _orig(self)

            bl._BashLexer.lex = counted
            cmd = "echo " + ("a " * 54000)
            for _ in range(depth):
                cmd = f"echo $({cmd})"
            segs, unread, exhausted = ATTENDED._cd.guard_commands(cmd)
            assert not unread and not exhausted and segs
            counts.append(passes[0])
    finally:
        bl._BashLexer.lex = orig_lex
    assert counts == [1, 2, 3, 4], f"expected linear pass counts [1, 2, 3, 4], got {counts}"

    # Nested quoted parameter defaults (`${x:-"${x:-"$(echo ok)"}"}`) must not grow quadratically.
    param_counts = []
    try:
        for depth in (2, 4, 6):
            passes = [0]

            def counted_p(self, _orig=orig_lex, _passes=passes):
                _passes[0] += 1
                return _orig(self)

            bl._BashLexer.lex = counted_p
            cmd = "echo ok"
            for _ in range(depth):
                cmd = f'echo "${{x:-"$({cmd})"}}"'
            segs, unread, exhausted = ATTENDED._cd.guard_commands(cmd)
            assert not unread and not exhausted and segs
            param_counts.append(passes[0])
    finally:
        bl._BashLexer.lex = orig_lex
    assert param_counts == [3, 5, 7], (
        f"expected single-pass quoted-default counts [3, 5, 7] (depth+1), got {param_counts}"
    )

    # Nested quoted array indices (`${a["$(...)"]}`) must also lex each body once.
    idx_counts = []
    try:
        for depth in (2, 4, 6):
            passes = [0]

            def counted_i(self, _orig=orig_lex, _passes=passes):
                _passes[0] += 1
                return _orig(self)

            bl._BashLexer.lex = counted_i
            cmd = "echo ok"
            for _ in range(depth):
                cmd = f'echo "${{a["$({cmd})"]}}"'
            segs, unread, exhausted = ATTENDED._cd.guard_commands(cmd)
            assert not unread and not exhausted and segs
            idx_counts.append(passes[0])
    finally:
        bl._BashLexer.lex = orig_lex
    assert idx_counts == [3, 5, 7], (
        f"expected single-pass quoted-index counts [3, 5, 7] (depth+1), got {idx_counts}"
    )

    # Verify every helper path that forwards single-pass sub_toks still refuses hazards.
    for hazard in (
        "cat <<EOF\n$(git reset --hard)\nEOF",
        'echo "${x:-$(git reset --hard)}"',
        "echo @(a|$(git reset --hard))",
        "cat <(echo $(git reset --hard))",
        "$'\\x67it' $'\\x72eset' --hard",
    ):
        assert ATTENDED._scan(hazard), f"attended_repair_guard allowed {hazard!r}"
        assert RUNNER._scan_command(hazard), f"runner_bash_guard allowed {hazard!r}"

    # Nested attached `printf -v` destinations (direct, `${v:-$(...)}`, and with quoted
    # arguments inside collected commands) must not re-expand already-collected substitutions.
    for tmpl, inner_cmd in (
        ('printf -v"a[$({body})]" ok', ": " + ("x" * 40000)),
        ('printf -v"a[${{v:-$({body})}}]" ok', ": " + ("x" * 40000)),
        ('printf -va[${{v:-$({body})}}] ok', ": " + ("x" * 40000)),
        ('printf -va[0${{v:-$({body})}}] ok', ": '" + ("x" * 40000) + "'"),
    ):
        nested_printf = inner_cmd
        for _ in range(6):
            nested_printf = tmpl.format(body=nested_printf)
        segs, unread, exhausted = ATTENDED._cd.guard_commands(nested_printf)
        assert not unread and not exhausted
        assert len(segs) == 7, f"expected 7 segments for 6-deep attached printf -v ({tmpl}), got {len(segs)}"
        assert not ATTENDED._scan(nested_printf)
        assert not RUNNER._scan_command(nested_printf)

    # An uncollected single-quoted literal inside an unquoted parameter default still
    # reaches deferred subscript evaluation and is refused.
    uncollected_default = "printf -va[0${v:-$(echo ok)'$(git reset --hard)'}] ok"
    assert ATTENDED._scan(uncollected_default)
    assert RUNNER._scan_command(uncollected_default)

    # Prefix/suffix removal patterns (`#`, `%`) match against `$v` and never emit literal
    # pattern text into the enclosing array subscript.
    removal_pat = r'printf -va[${v#"\$(git reset --hard)"}] ok'
    segs_rm, unread_rm, exh_rm = ATTENDED._cd.guard_commands(removal_pat)
    assert not unread_rm and not exh_rm
    assert not any(seg and seg[0] == "git" for seg in segs_rm), segs_rm
    assert not ATTENDED._scan(removal_pat)
    assert not RUNNER._scan_command(removal_pat)

    # Replacement `${v/pat/rep}` splits on the first unquoted `/` (ignoring `\/`, `'...'`, `"..."`).
    # A literal command spelling in the pattern never emits into the subscript; one in the replacement does.
    pat_escaped_slash = r"""printf -va[${v/x\/y'$(git reset --hard)'/0}] ok"""
    segs_ps, unread_ps, exh_ps = ATTENDED._cd.guard_commands(pat_escaped_slash)
    assert not unread_ps and not exh_ps
    assert not any(seg and seg[0] == "git" for seg in segs_ps), segs_ps
    assert not ATTENDED._scan(pat_escaped_slash)
    assert not RUNNER._scan_command(pat_escaped_slash)

    rep_after_escaped_slash = r"""printf -va[${v/x\/y/'$(git reset --hard)'}] ok"""
    assert ATTENDED._scan(rep_after_escaped_slash)
    assert RUNNER._scan_command(rep_after_escaped_slash)

    # Error-diagnostic operators (`?`, `:?`) print their operand and abort before `printf` runs:
    # a quoted literal is never emitted as a subscript, while an immediate substitution still runs.
    for op in ("?", ":?"):
        diag_lit = f"printf -va[${{v{op}'$(git reset --hard)'}}] ok"
        segs_dl, unread_dl, exh_dl = ATTENDED._cd.guard_commands(diag_lit)
        assert not unread_dl and not exh_dl
        assert not any(seg and seg[0] == "git" for seg in segs_dl), segs_dl
        assert not ATTENDED._scan(diag_lit)
        assert not RUNNER._scan_command(diag_lit)

        diag_imm = f"printf -va[${{v{op}$(git reset --hard)}}] ok"
        assert ATTENDED._scan(diag_imm)
        assert RUNNER._scan_command(diag_imm)

    # Line continuations (`\\\n`) inside two-character operators (`//`, `:?`, `:-`) are removed
    # before Bash recognizes the operator.
    split_global_pat = "printf -va[${v/\\\n/x'$(git reset --hard)'/0}] ok"
    segs_sg, unread_sg, exh_sg = ATTENDED._cd.guard_commands(split_global_pat)
    assert not unread_sg and not exh_sg
    assert not any(seg and seg[0] == "git" for seg in segs_sg), segs_sg
    assert not ATTENDED._scan(split_global_pat)
    assert not RUNNER._scan_command(split_global_pat)

    split_global_rep = "printf -va[${v/\\\n/x/'$(git reset --hard)'}] ok"
    assert ATTENDED._scan(split_global_rep)
    assert RUNNER._scan_command(split_global_rep)

    split_diag_lit = "printf -va[${v:\\\n?'$(git reset --hard)'}] ok"
    segs_sd, unread_sd, exh_sd = ATTENDED._cd.guard_commands(split_diag_lit)
    assert not unread_sd and not exh_sd
    assert not any(seg and seg[0] == "git" for seg in segs_sd), segs_sd
    assert not ATTENDED._scan(split_diag_lit)
    assert not RUNNER._scan_command(split_diag_lit)

    split_diag_imm = "printf -va[${v:\\\n?$(git reset --hard)}] ok"
    assert ATTENDED._scan(split_diag_imm)
    assert RUNNER._scan_command(split_diag_imm)

    # Special parameter `$!` followed by a default operator (`-`, `:-`) is not an indirection
    # prefix; when no background job exists, Bash evaluates the default operand.
    for special_default in (
        "echo ${!-$(git reset --hard)}",
        "echo ${!:-$(git reset --hard)}",
    ):
        segs_sp, unread_sp, exh_sp = ATTENDED._cd.guard_commands(special_default)
        assert not unread_sp and not exh_sp
        assert any(seg[:2] == ["git", "reset"] for seg in segs_sp), (special_default, segs_sp)
        assert ATTENDED._scan(special_default), special_default
        assert RUNNER._scan_command(special_default), special_default

    # Special parameter `$#` is always set to a nonempty decimal count, so `-`/`:-` defaults
    # never execute (both guards allow them), while `+`/`:+` alternates do execute (refused).
    for unreachable_hash in (
        "echo ${#-$(git reset --hard)}",
        "echo ${#:-$(git reset --hard)}",
    ):
        segs_uh, unread_uh, exh_uh = ATTENDED._cd.guard_commands(unreachable_hash)
        assert not unread_uh and not exh_uh
        assert not any(seg and seg[0] == "git" for seg in segs_uh), (unreachable_hash, segs_uh)
        assert not ATTENDED._scan(unreachable_hash), unreachable_hash
        assert not RUNNER._scan_command(unreachable_hash), unreachable_hash

    for reachable_hash in (
        "echo ${#+$(git reset --hard)}",
        "echo ${#:+$(git reset --hard)}",
    ):
        assert ATTENDED._scan(reachable_hash), reachable_hash
        assert RUNNER._scan_command(reachable_hash), reachable_hash

    # Inside `"..."`, a single quote inside `${#-'...}` is literal (not opening a single-quoted
    # span), so the first expansion closes at its own `}` and never swallows an intervening
    # command substitution before a later `${v:-'}`.
    dq_two_exp_benign = """echo "${#-'$(git reset --hard)'}$(echo ok)${v:-'}" """
    segs_dqb, unread_dqb, exh_dqb = ATTENDED._cd.guard_commands(dq_two_exp_benign)
    assert not unread_dqb and not exh_dqb
    assert segs_dqb.count(["echo", "ok"]) == 1, segs_dqb
    assert not any(seg and seg[0] == "git" for seg in segs_dqb), segs_dqb
    assert not ATTENDED._scan(dq_two_exp_benign)
    assert not RUNNER._scan_command(dq_two_exp_benign)

    dq_two_exp_guarded = """echo "${#-'}$(git reset --hard)${v:-'}" """
    segs_dqg, unread_dqg, exh_dqg = ATTENDED._cd.guard_commands(dq_two_exp_guarded)
    assert not unread_dqg and not exh_dqg
    assert segs_dqg.count(["git", "reset", "--hard"]) == 1, segs_dqg
    assert ATTENDED._scan(dq_two_exp_guarded)
    assert RUNNER._scan_command(dq_two_exp_guarded)

    # Nested parameter expansions inside a double-quoted word use the current operator's
    # quote context in both nesting orders (pattern inside default, and default inside
    # pattern): single-quoted `{` or `}` must not mis-close the outer `${...}` or leave a
    # following command unread.
    for nested_pat_cmd in (
        """echo "${a:-${b#'{'}}"; echo marker""",
        """echo "${a:-${b#'}'}}"; echo marker""",
        """echo "${a#${b:-'{'}}"; echo marker""",
        """echo "${a#${b:-'}'}}"; echo marker""",
    ):
        segs_np, unread_np, exh_np = ATTENDED._cd.guard_commands(nested_pat_cmd)
        assert not unread_np and not exh_np, (nested_pat_cmd, unread_np, exh_np)
        assert segs_np.count(["echo", "marker"]) == 1, (nested_pat_cmd, segs_np)
        assert not ATTENDED._scan(nested_pat_cmd)
        assert not RUNNER._scan_command(nested_pat_cmd)

    for nested_pat_guarded in (
        """echo "${a:-${b#'{'}}"; git reset --hard""",
        """echo "${a#${b:-'{'}}"; git reset --hard""",
        """echo ${a:${b:-'{'}}; git reset --hard""",
        """echo "${a:${b:-'{'}}"; git reset --hard""",
    ):
        assert ATTENDED._scan(nested_pat_guarded)
        assert RUNNER._scan_command(nested_pat_guarded)

    # An unquoted or double-quoted substring offset (`${a:off}`) disables single quotes for
    # direct arithmetic substitutions, not for nested `${b:-'{'}` brace closing. Verify
    # both the set-variable brace-closing case and the unset-variable execution case against
    # Bash, asserting empty unread and exact single collection of the executed command.
    for substr_cmd in (
        """printf '%s\\n' ${a:${b:-'{'}}; echo marker""",
        """printf '%s\\n' "${a:${b:-'{'}}"; echo marker""",
    ):
        r_sub = subprocess.run(
            ["bash", "-c", f"a=abcd b=2; {substr_cmd}"],
            capture_output=True,
            text=True,
            check=True,
        )
        assert r_sub.stdout == "cd\nmarker\n", (substr_cmd, r_sub.stdout)
        segs_sub, unread_sub, exh_sub = ATTENDED._cd.guard_commands(substr_cmd)
        assert not unread_sub and not exh_sub, (substr_cmd, unread_sub, exh_sub)
        assert segs_sub.count(["echo", "marker"]) == 1, (substr_cmd, segs_sub)
        assert not ATTENDED._scan(substr_cmd)
        assert not RUNNER._scan_command(substr_cmd)

    for unset_substr_cmd, unset_guarded_cmd in (
        (
            """printf '%s\\n' ${a:${b:-'$(printf 2 >&2)'}}""",
            """printf '%s\\n' ${a:${b:-'$(git reset --hard)'}}""",
        ),
        (
            """printf '%s\\n' "${a:${b:-'$(printf 2 >&2)'}}" """,
            """printf '%s\\n' "${a:${b:-'$(git reset --hard)'}}" """,
        ),
    ):
        r_unset = subprocess.run(
            ["bash", "-c", f"a=abcd; unset b; {unset_substr_cmd}"],
            capture_output=True,
            text=True,
            check=False,
        )
        assert r_unset.returncode != 0 and r_unset.stderr.startswith("2"), (
            unset_substr_cmd, r_unset.returncode, r_unset.stderr,
        )
        segs_us, unread_us, exh_us = ATTENDED._cd.guard_commands(unset_substr_cmd)
        assert not unread_us and not exh_us, (unset_substr_cmd, unread_us, exh_us)
        assert segs_us.count(["printf", "2"]) == 1, (unset_substr_cmd, segs_us)
        assert ATTENDED._scan(unset_guarded_cmd), unset_guarded_cmd
        assert RUNNER._scan_command(unset_guarded_cmd), unset_guarded_cmd

    # A single-quoted removal pattern inside a substring offset stays literal (never
    # executed by Bash) in both unquoted and double-quoted outer forms.
    for pat_substr_cmd, pat_guarded_cmd in (
        (
            """printf '%s\\n' ${a:${b#'$(printf MARK >&2)'}}""",
            """printf '%s\\n' ${a:${b#'$(git reset --hard)'}}""",
        ),
        (
            """printf '%s\\n' "${a:${b#'$(printf MARK >&2)'}}" """,
            """printf '%s\\n' "${a:${b#'$(git reset --hard)'}}" """,
        ),
    ):
        r_pat = subprocess.run(
            ["bash", "-c", f"a=abcd b=2; {pat_substr_cmd}"],
            capture_output=True,
            text=True,
            check=True,
        )
        assert r_pat.stdout == "cd\n" and r_pat.stderr == "", (pat_substr_cmd, r_pat.stdout, r_pat.stderr)
        segs_ps2, unread_ps2, exh_ps2 = ATTENDED._cd.guard_commands(pat_substr_cmd)
        assert not unread_ps2 and not exh_ps2, (pat_substr_cmd, unread_ps2, exh_ps2)
        assert not any(seg and seg[0] == "printf" and "MARK" in seg for seg in segs_ps2), segs_ps2
        assert not ATTENDED._scan(pat_guarded_cmd), pat_guarded_cmd
        assert not RUNNER._scan_command(pat_guarded_cmd), pat_guarded_cmd

    # A pattern replacement yielding `offsets[$(...)]` (or supplying only `[$(...)]` while
    # Bash preserves the array name `offsets` from the unmatched prefix of `$p`) triggers
    # deferred indexed-array evaluation in all four arithmetic boundaries (substring offset,
    # `$((...))`, `((...))`, indexed `${arr[...]}`). Verify all four contexts against Bash
    # and assert exact single collection of the deferred command plus refusal for a guarded command.
    for repl_sub_cmd, repl_guarded_cmd in (
        (
            """printf '%s\\n' ${a:${b/x/'offsets[$(printf 1 >&2)]'}}""",
            """printf '%s\\n' ${a:${b/x/'offsets[$(git reset --hard)]'}}""",
        ),
        (
            """printf '%s\\n' "${a:${b/x/'offsets[$(printf 1 >&2)]'}}" """,
            """printf '%s\\n' "${a:${b/x/'offsets[$(git reset --hard)]'}}" """,
        ),
        (
            """printf '%s\\n' $(( ${b/x/'offsets[$(printf 1 >&2)]'} ))""",
            """printf '%s\\n' $(( ${b/x/'offsets[$(git reset --hard)]'} ))""",
        ),
        (
            """(( x = ${b/x/'offsets[$(printf 1 >&2)]'} ))""",
            """(( x = ${b/x/'offsets[$(git reset --hard)]'} ))""",
        ),
        (
            """printf '%s\\n' "${arr[${b/x/'offsets[$(printf 1 >&2)]'}]}" """,
            """printf '%s\\n' "${arr[${b/x/'offsets[$(git reset --hard)]'}]}" """,
        ),
        (
            """printf '%s\\n' ${a:${p/X/'[$(printf 1 >&2)]'}}""",
            """printf '%s\\n' ${a:${p/X/'[$(git reset --hard)]'}}""",
        ),
        (
            """printf '%s\\n' "${a:${p/X/'[$(printf 1 >&2)]'}}" """,
            """printf '%s\\n' "${a:${p/X/'[$(git reset --hard)]'}}" """,
        ),
        (
            """printf '%s\\n' $(( ${p/X/'[$(printf 1 >&2)]'} ))""",
            """printf '%s\\n' $(( ${p/X/'[$(git reset --hard)]'} ))""",
        ),
        (
            """(( x = ${p/X/'[$(printf 1 >&2)]'} ))""",
            """(( x = ${p/X/'[$(git reset --hard)]'} ))""",
        ),
        (
            """printf '%s\\n' "${arr[${p/X/'[$(printf 1 >&2)]'}]}" """,
            """printf '%s\\n' "${arr[${p/X/'[$(git reset --hard)]'}]}" """,
        ),
    ):
        r_rep = subprocess.run(
            [
                "bash", "-c",
                f"a=abcd; b=x; p=offsetsX; declare -a arr=(ok ok ok) offsets=([1]=2); {repl_sub_cmd}",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        assert r_rep.stderr == "1", (repl_sub_cmd, r_rep.returncode, r_rep.stdout, r_rep.stderr)
        segs_rp, unread_rp, exh_rp = ATTENDED._cd.guard_commands(repl_sub_cmd)
        assert not unread_rp and not exh_rp, (repl_sub_cmd, unread_rp, exh_rp)
        assert segs_rp.count(["printf", "1"]) == 1, (repl_sub_cmd, segs_rp)
        assert ATTENDED._scan(repl_guarded_cmd), repl_guarded_cmd
        assert RUNNER._scan_command(repl_guarded_cmd), repl_guarded_cmd

    # A full-match replacement supplying a command name inside a deferred subscript must keep
    # the exact command name (no synthetic `_` prefix) so both guards inspect the real command.
    full_match_benign = r"""printf -v "a[\$(${v/x/'printf'} 1 >&2)]" ok"""
    r_fm = subprocess.run(
        ["bash", "-c", f"v=x; {full_match_benign}"],
        capture_output=True,
        text=True,
        check=True,
    )
    assert r_fm.stderr == "1", (full_match_benign, r_fm.stdout, r_fm.stderr)
    segs_fm, unread_fm, exh_fm = ATTENDED._cd.guard_commands(full_match_benign)
    assert not unread_fm and not exh_fm, (full_match_benign, unread_fm, exh_fm)
    assert segs_fm.count(["printf", "1"]) == 1, segs_fm

    full_match_guarded = r"""printf -v "a[\$(${v/x/'git'} reset --hard)]" ok"""
    assert ATTENDED._scan(full_match_guarded)
    assert RUNNER._scan_command(full_match_guarded)

    # Partial-match replacements nested inside a selected default (`${u:-${p/X/'[$(...)]'}}`)
    # preserve their replacement boundary through the default, and a full-match replacement
    # supplying a command name inside an arithmetic subscript keeps its exact command name.
    for arith_meta_benign, arith_meta_guarded in (
        (
            """printf '%s\\n' $(( ${u:-${p/X/'[$(printf 1 >&2)]'}} ))""",
            """printf '%s\\n' $(( ${u:-${p/X/'[$(git reset --hard)]'}} ))""",
        ),
        (
            """printf '%s\\n' "${a:${u:-${p/X/'[$(printf 1 >&2)]'}}}" """,
            """printf '%s\\n' "${a:${u:-${p/X/'[$(git reset --hard)]'}}}" """,
        ),
        (
            r"""printf '%s\n' $(( ${v/x/'offsets['}\$(${v/x/'printf'} 1 >&2)${v/x/']'} ))""",
            r"""printf '%s\n' $(( ${v/x/'offsets['}\$(${v/x/'git'} reset --hard)${v/x/']'} ))""",
        ),
    ):
        r_am = subprocess.run(
            [
                "bash", "-c",
                f"a=abcd; unset u; v=x; p=offsetsX; declare -a offsets=([1]=2); {arith_meta_benign}",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        assert r_am.stderr == "1", (arith_meta_benign, r_am.stdout, r_am.stderr)
        segs_am, unread_am, exh_am = ATTENDED._cd.guard_commands(arith_meta_benign)
        assert not unread_am and not exh_am, (arith_meta_benign, unread_am, exh_am)
        assert segs_am.count(["printf", "1"]) == 1, (arith_meta_benign, segs_am)
        assert ATTENDED._scan(arith_meta_guarded), arith_meta_guarded
        assert RUNNER._scan_command(arith_meta_guarded), arith_meta_guarded

    # Long nonmatching identifier followed by a valid subscript inside arithmetic stays O(N).
    import time

    long_ident_arith = f"echo $(( {'a' * 32000} + offsets[0] ))"
    t0 = time.monotonic()
    segs_li, unread_li, exh_li = ATTENDED._cd.guard_commands(long_ident_arith)
    dt_li = time.monotonic() - t0
    assert not unread_li and not exh_li and segs_li
    assert dt_li < 0.25, f"expected linear scan for 32k identifier + subscript, took {dt_li:.3f}s"

    # Repeated 20-level nested substitution siblings (~108 KB total) charge only each level's
    # own non-nested bytes and must not exhaust the reread budget in either guard.
    nested_unit = "echo " + ("x" * 5000)
    for _ in range(20):
        nested_unit = f"echo $({nested_unit})"
    repeated_siblings = "; ".join([nested_unit] * 21)
    segs_rs, unread_rs, exh_rs = ATTENDED._cd.guard_commands(repeated_siblings)
    assert not unread_rs and not exh_rs and segs_rs
    assert not ATTENDED._scan(repeated_siblings)
    assert not RUNNER._scan_command(repeated_siblings)

    # 20 nested parameter defaults around a 420 KB literal share `param_close` and scan once.
    big_def = "x" * 420000
    for _ in range(20):
        big_def = f"${{a:-{big_def}}}"
    big_def_cmd = f"echo {big_def}"
    t1 = time.monotonic()
    segs_bd, unread_bd, exh_bd = ATTENDED._cd.guard_commands(big_def_cmd)
    dt_bd = time.monotonic() - t1
    assert not unread_bd and not exh_bd and segs_bd
    assert dt_bd < 0.5, f"expected cached param_close on 420 KB nested defaults, took {dt_bd:.3f}s"

    # 20,000 literal array reads in arithmetic skip deferred subscript lexing when no `$` or `` ` ``.
    many_reads = "echo $(( " + " + ".join(["a[0]"] * 20000) + " ))"
    t2 = time.monotonic()
    segs_mr, unread_mr, exh_mr = ATTENDED._cd.guard_commands(many_reads)
    dt_mr = time.monotonic() - t2
    assert not unread_mr and not exh_mr and segs_mr
    assert dt_mr < 0.25, f"expected fast scan for 20k literal array reads, took {dt_mr:.3f}s"

    # Unquoted shell heredocs mask already-collected outer substitutions before queuing the
    # inner script, while unescaping `\$(...)` that first becomes active in the inner shell.
    one_hd = "bash <<EOF\necho $(echo ok)\nEOF"
    segs_hd, unread_hd, exh_hd = ATTENDED._cd.guard_commands(one_hd)
    assert not unread_hd and not exh_hd
    assert segs_hd.count(["echo", "ok"]) == 1, segs_hd

    esc_hd = "bash <<EOF\necho \\$(git reset --hard)\nEOF"
    assert ATTENDED._scan(esc_hd)
    assert RUNNER._scan_command(esc_hd)

    nested_hd = f"echo $(echo 1 # {'x' * 108000}\n)"
    for lvl in range(6):
        nested_hd = f"bash <<EOF_{lvl}\n{nested_hd}\nEOF_{lvl}"
    r_hd = subprocess.run(["bash", "-c", nested_hd], capture_output=True, text=True, check=True)
    assert r_hd.stdout.strip() == "1", r_hd.stdout
    segs_nhd, unread_nhd, exh_nhd = ATTENDED._cd.guard_commands(nested_hd)
    assert not unread_nhd and not exh_nhd and segs_nhd
    assert not ATTENDED._scan(nested_hd)
    assert not RUNNER._scan_command(nested_hd)

    # Synthetic substitution placeholders must never collide with an inner heredoc delimiter
    # (`cat <<'_'` or `cat <<'_s0_'`) and terminate a data body early.
    for delim in ("_", "_s0_"):
        hd_delim = (
            f"bash <<EOF\ncat <<'{delim}'\n$((1))\ngit reset --hard\n{delim}\nEOF"
        )
        r_del = subprocess.run(["bash", "-c", hd_delim], capture_output=True, text=True, check=True)
        assert r_del.stdout == "1\ngit reset --hard\n", (delim, r_del.stdout)
        segs_del, unread_del, exh_del = ATTENDED._cd.guard_commands(hd_delim)
        assert not unread_del and not exh_del
        assert not any(seg and seg[0] == "git" for seg in segs_del), (delim, segs_del)
        assert not ATTENDED._scan(hd_delim), delim
        assert not RUNNER._scan_command(hd_delim), delim

    # Replacing an already-collected substitution with a placeholder preserves word boundaries:
    # `source$(echo _info)` inside a deferred subscript stays a dynamic function name, never `source`.
    dyn_unset = """unset 'arr[$(source'"$(echo _info)"')]'"""
    assert not ATTENDED._scan(dyn_unset)
    assert not RUNNER._scan_command(dyn_unset)

    # Mixed immediate (`$(...)`) and deferred (`bash <<< '...'`) nesting preserves depth across
    # the merge: below _MAX_NESTING (24) succeeds, above _MAX_NESTING refuses as exhausted.
    def _wrap_subst(inner: str, n: int) -> str:
        out = inner
        for _ in range(n):
            out = f"echo $({out})"
        return out

    inner_ok = _wrap_subst("echo ok", 8)
    below_limit = _wrap_subst(f"bash <<< '{inner_ok}'", 8)
    _, _, exh_below = ATTENDED._cd.guard_commands(below_limit)
    assert exh_below is False
    assert not ATTENDED._scan(below_limit)
    assert not RUNNER._scan_command(below_limit)

    inner_deep = _wrap_subst("echo ok", 15)
    above_limit = _wrap_subst(f"bash <<< '{inner_deep}'", 15)
    _, _, exh_above = ATTENDED._cd.guard_commands(above_limit)
    assert exh_above is True
    assert "nesting/reread limit" in ATTENDED._scan(above_limit)
    assert "nesting/reread limit" in RUNNER._scan_command(above_limit)

    # Control-plane manifest must include the extracted lexer module.
    manifest = (REPO / "scripts/overnight/control-plane-manifest.txt").read_text(encoding="utf-8")
    assert ".claude/hooks/_bash_lexer.py" in manifest.splitlines()


def test_cold_guard_process_uses_small_lexer_without_commit_gate():
    """A fresh guard process scans a one-word command via `_bash_lexer` without
    loading `section_commit_gate.py`."""
    import os
    import signal
    import subprocess
    import sys

    hooks_dir = str(REPO / ".claude/hooks")
    probe = (
        "import sys, time\n"
        "t0 = time.monotonic()\n"
        f"sys.path.insert(0, {hooks_dir!r})\n"
        "import runner_bash_guard as rbg, attended_repair_guard as arg\n"
        "assert not rbg._scan_command('ls')\n"
        "assert not arg._scan('ls')\n"
        "ms = (time.monotonic() - t0) * 1000.0\n"
        "assert 'section_commit_gate' not in sys.modules\n"
        "assert '_impossible_os_section_commit_gate' not in sys.modules\n"
        "assert '_bash_lexer' in sys.modules\n"
        "print(f'{ms:.2f}')\n"
    )
    proc = subprocess.Popen(
        [sys.executable, "-c", probe],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
    )
    try:
        out, err = proc.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.wait()
        raise
    assert proc.returncode == 0, f"cold guard probe failed: {err}"
    ms = float(out.strip())
    assert ms < 500.0, f"cold guard one-word scan took {ms:.2f} ms"


def test_commit_gate_and_lexer_share_one_reread_budget():
    """The commit gate's inner-script debits and the lexer's substitution debits draw
    from one shared `_bash_lexer._REREAD_LEFT` counter, reset at each top-level read."""
    import importlib
    import sys

    hooks_dir = str(REPO / ".claude/hooks")
    if hooks_dir not in sys.path:
        sys.path.insert(0, hooks_dir)
    bl = ATTENDED._cd._load_bash_lexer()
    gate = importlib.import_module("section_commit_gate")
    assert gate._bl is bl, "section_commit_gate and _codex_dispatch must share one _bash_lexer module"

    saved_budget = bl._REREAD_BUDGET
    bl._REREAD_BUDGET = 100
    try:
        inner_body = "echo 'git commit' " + ("a" * 45)
        sub_body = "echo " + ("b" * 55)
        # Each piece fits individually inside the 100-char budget (and is harmless).
        assert gate._bash_is_git_commit(f'bash -c "{inner_body}"') == (False, False)
        assert gate._bash_is_git_commit(f"echo $({sub_body})") == (False, False)
        # Combined in one command, substitution + inner script exceed 100 chars -> conservative refusal.
        combined = f'bash -c "{inner_body}"; echo $({sub_body})'
        assert gate._bash_is_git_commit(combined) == (True, True)
        # A subsequent top-level read resets the shared budget rather than inheriting depletion.
        assert gate._bash_is_git_commit(f'bash -c "{inner_body}"') == (False, False)
    finally:
        bl._REREAD_BUDGET = saved_budget
        bl._REREAD_LEFT = saved_budget


if __name__ == "__main__":
    test_attended_guard_sees_through_shell_grammar()
    test_runner_guard_sees_through_shell_grammar()
    test_harmless_compounds_stay_allowed()
    test_quoted_procsub_and_descriptor_pathnames_are_preserved_for_git_add()
    test_case_pattern_vs_arm_body_and_array_subscript_context()
    test_nested_cases_scale_linearly()
    test_a_parser_failure_refuses_in_both_guards()
    test_a_gh_mutation_behind_grammar_is_refused()
    test_parser_exhaustion_refuses_in_both_guards()
    test_attended_override_is_scoped_to_its_own_assignment_prefix()
    test_a_long_quoted_pattern_scales_linearly()
    test_quote_masks_agree_with_shlex()
    test_nested_shell_depth_limit_refuses_in_both_guards()
    test_wrapper_operands_and_timed_shell_heredocs_reach_the_command()
    test_flock_is_read_as_util_linux_reads_it()
    test_data_expressions_and_queries_are_not_commands()
    test_a_wide_command_of_conditional_openers_scales_linearly()
    test_flock_options_are_never_read_deep_into_the_word_deque()
    test_nested_substitutions_lex_each_body_once()
    test_cold_guard_process_uses_small_lexer_without_commit_gate()
    test_commit_gate_and_lexer_share_one_reread_budget()
    print("PASS: guards see through shell grammar")
