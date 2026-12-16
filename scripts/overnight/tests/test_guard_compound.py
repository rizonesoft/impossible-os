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
import os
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
    t0 = time.process_time()
    ATTENDED._scan(cmd)
    RUNNER._scan_command(cmd)
    took = time.process_time() - t0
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
    t0 = time.process_time()
    ATTENDED._scan(cmd)
    RUNNER._scan_command(cmd)
    took = time.process_time() - t0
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
    t0 = time.process_time()
    ATTENDED._scan(cmd)
    RUNNER._scan_command(cmd)
    took = time.process_time() - t0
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

    # Quoted substitution inside a replacement-produced deferred array index must share the
    # close cache between bracket matching and expansion so the inner body is lexed once.
    q_sub_body = "echo 1"
    q_sub_cmd = f"""echo $(( ${{b/x/'offsets["$({q_sub_body})"]'}} ))"""
    q_body_passes = [0]
    q_total_passes = [0]
    try:
        def _counted_q(self, _orig=orig_lex, _b=q_body_passes, _t=q_total_passes, _target=q_sub_body):
            _t[0] += 1
            if self.s.startswith(_target, self.i):
                _b[0] += 1
            return _orig(self)

        bl._BashLexer.lex = _counted_q
        segs_q, unread_q, exh_q = ATTENDED._cd.guard_commands(q_sub_cmd)
        assert not unread_q and not exh_q, (unread_q, exh_q)
        assert ["echo", "1"] in segs_q, segs_q
    finally:
        bl._BashLexer.lex = orig_lex
    assert q_body_passes[0] == 1 and q_total_passes[0] == 2, (
        f"expected 1 body parse (2 total lex passes) for quoted substitution in deferred index, got body={q_body_passes[0]} total={q_total_passes[0]}"
    )
    q_sub_guarded = """echo $(( ${b/x/'offsets["$(git reset --hard)"]'} ))"""
    assert ATTENDED._scan(q_sub_guarded), q_sub_guarded
    assert RUNNER._scan_command(q_sub_guarded), q_sub_guarded

    # Process substitutions inside quoted subscript words and attached `printf -v` destinations
    # are masked after initial collection so their bodies are parsed once and six nested
    # wrappers around a 40 KB argument do not exhaust the reread budget.
    for ps_tmpl in (
        'printf -va[<({body})] ok',
        'printf -v"a["<({body})"]" ok',
    ):
        ps_inner = "echo 1"
        ps_single = ps_tmpl.format(body=f"echo $({ps_inner})")
        ps_passes = [0]
        try:
            def _counted_ps(self, _orig=orig_lex, _b=ps_passes, _target=ps_inner):
                if self.s.startswith(_target, self.i):
                    _b[0] += 1
                return _orig(self)

            bl._BashLexer.lex = _counted_ps
            segs_ps, unread_ps, exh_ps = ATTENDED._cd.guard_commands(ps_single)
            assert not unread_ps and not exh_ps, (ps_single, unread_ps, exh_ps)
            assert segs_ps.count(["echo", "1"]) == 1, (ps_single, segs_ps)
        finally:
            bl._BashLexer.lex = orig_lex
        assert ps_passes[0] == 1, f"expected 1 inner-body parse for {ps_single!r}, got {ps_passes[0]}"
        ps_hazard = ps_tmpl.format(body="echo $(git reset --hard)")
        assert ATTENDED._scan(ps_hazard), ps_hazard
        assert RUNNER._scan_command(ps_hazard), ps_hazard

        ps_nested = ": " + ("x" * 40000)
        for _ in range(6):
            ps_nested = ps_tmpl.format(body=ps_nested)
        segs_pn, unread_pn, exh_pn = ATTENDED._cd.guard_commands(ps_nested)
        assert not unread_pn and not exh_pn, (ps_tmpl, unread_pn, exh_pn)
        assert len(segs_pn) == 7, f"expected 7 segments for 6-deep process-subst printf -v ({ps_tmpl}), got {len(segs_pn)}"
        assert not ATTENDED._scan(ps_nested), ps_tmpl
        assert not RUNNER._scan_command(ps_nested), ps_tmpl

    # Extended globs inside deferred array subscripts mask already-collected substitutions
    # while preserving literal/single-quoted fragments for deferred expansion; nesting 8 levels
    # deep around a 9 KB argument must emit 1 segment per command without budget exhaustion.
    eg_single = "printf -va[@(x|$(echo ok))] fmt"
    segs_eg, unread_eg, exh_eg = ATTENDED._cd.guard_commands(eg_single)
    assert not unread_eg and not exh_eg, (unread_eg, exh_eg)
    assert segs_eg.count(["echo", "ok"]) == 1, segs_eg

    eg_nested = ": " + ("x" * 9000)
    for _ in range(8):
        eg_nested = f"printf -va[@(x|$({eg_nested}))] fmt"
    segs_egn, unread_egn, exh_egn = ATTENDED._cd.guard_commands(eg_nested)
    assert not unread_egn and not exh_egn, (unread_egn, exh_egn)
    assert len(segs_egn) == 9, f"expected 9 segments for 8-deep extglob printf -v, got {len(segs_egn)}"
    assert not ATTENDED._scan(eg_nested)
    assert not RUNNER._scan_command(eg_nested)

    eg_deferred_hazard = "printf -va[@(x|'$(git reset --hard)')] fmt"
    assert ATTENDED._scan(eg_deferred_hazard), eg_deferred_hazard
    assert RUNNER._scan_command(eg_deferred_hazard), eg_deferred_hazard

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
    t0 = time.process_time()
    segs_li, unread_li, exh_li = ATTENDED._cd.guard_commands(long_ident_arith)
    dt_li = time.process_time() - t0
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
    t1 = time.process_time()
    segs_bd, unread_bd, exh_bd = ATTENDED._cd.guard_commands(big_def_cmd)
    dt_bd = time.process_time() - t1
    assert not unread_bd and not exh_bd and segs_bd
    assert dt_bd < 0.5, f"expected cached param_close on 420 KB nested defaults, took {dt_bd:.3f}s"

    # 20,000 literal array reads in arithmetic skip deferred subscript lexing when no `$` or `` ` ``.
    many_reads = "echo $(( " + " + ".join(["a[0]"] * 20000) + " ))"
    t2 = time.process_time()
    segs_mr, unread_mr, exh_mr = ATTENDED._cd.guard_commands(many_reads)
    dt_mr = time.process_time() - t2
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

    nested_hd = f"echo $(( 1 + $(echo 0 # {'x' * 108000}\n) ))"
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

    # A multiline bit shift inside `$((...))` inside a parameter default must use
    # arithmetic-aware close logic (never reading `<<` as a heredoc redirect) in both
    # unquoted and double-quoted parameter defaults, so trailing commands are never hidden.
    for shift_benign, shift_guarded in (
        (
            "echo ${v:-$(( 1 << 2\n))}\nprintf MARK",
            "echo ${v:-$(( 1 << 2\n))}\ngit reset --hard",
        ),
        (
            'echo "${v:-"$(( 1 << 2\n))"}"\nprintf MARK',
            'echo "${v:-"$(( 1 << 2\n))"}"\ngit reset --hard',
        ),
    ):
        r_sh = subprocess.run(["bash", "-c", shift_benign], capture_output=True, text=True, check=True)
        assert r_sh.stdout == "4\nMARK", (shift_benign, r_sh.stdout)
        segs_sh, unread_sh, exh_sh = ATTENDED._cd.guard_commands(shift_benign)
        assert not unread_sh and not exh_sh, (shift_benign, unread_sh, exh_sh)
        assert segs_sh.count(["printf", "MARK"]) == 1, (shift_benign, segs_sh)
        assert ATTENDED._scan(shift_guarded), shift_guarded
        assert RUNNER._scan_command(shift_guarded), shift_guarded

    # An outer expansion that can produce the delimiter of an inner data heredoc (or a dynamic
    # delimiter itself) makes the heredoc end boundary runtime-determined in Bash; both guards
    # must refuse conservatively across command substitutions, arithmetic (`$((...))` and
    # legacy `$[...]`), mixed literal+arithmetic lines, ordinary parameter expansions,
    # independent parameters sharing a placeholder, quoted intermediate shell heredocs,
    # multiple candidate terminators, and same-line literal tails on the final line.
    for exp_term_benign, exp_stdout, exp_term_guarded in (
        (
            "bash <<EOF\ncat <<END\n$(echo END)\nprintf MARK\nEOF",
            "MARK",
            "bash <<EOF\ncat <<END\n$(echo END)\ngit reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ncat <<'1'\n$((1))\nprintf MARK\nEOF",
            "MARK",
            "bash <<EOF\ncat <<'1'\n$((1))\ngit reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ncat <<'3'\n$[1+2]\nprintf MARK\nEOF",
            "MARK",
            "bash <<EOF\ncat <<'3'\n$[1+2]\ngit reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ncat <<END1\nEND$((1))\nprintf MARK\nEOF",
            "MARK",
            "bash <<EOF\ncat <<END1\nEND$((1))\ngit reset --hard\nEOF",
        ),
        (
            "END=END\nbash <<EOF\ncat <<END\n$END\nprintf MARK\nEOF",
            "MARK",
            "END=END\nbash <<EOF\ncat <<END\n$END\ngit reset --hard\nEOF",
        ),
        (
            "A=ONE; B=TWO\nbash <<EOF\ncat <<$A\n$B\ncat <<':'\nONE\nprintf MARK\n:\nEOF",
            "TWO\ncat <<':'\nMARK",
            "A=ONE; B=TWO\nbash <<EOF\ncat <<$A\n$B\ncat <<':'\nONE\ngit reset --hard\n:\nEOF",
        ),
        (
            "bash <<EOF\nbash <<'MID'\ncat <<END\n$(echo END)\nprintf MARK\nMID\nEOF",
            "MARK",
            "bash <<EOF\nbash <<'MID'\ncat <<END\n$(echo END)\ngit reset --hard\nMID\nEOF",
        ),
        (
            "bash <<EOF\ncat <<END\n$(echo not_end)\ncat <<':'\n$(echo END)\nprintf MARK\n:\nEOF",
            "not_end\ncat <<':'\nMARK",
            "bash <<EOF\ncat <<END\n$(echo not_end)\ncat <<':'\n$(echo END)\ngit reset --hard\n:\nEOF",
        ),
        (
            "bash <<EOF\ncat <<$(echo END)\nEND\nprintf MARK\nEOF",
            "MARK",
            "bash <<EOF\ncat <<$(echo END)\nEND\ngit reset --hard\nEOF",
        ),
        (
            "M=$'END\\n'\nbash <<EOF\ncat <<END\n${M}printf MARK\nEOF",
            "MARK",
            "M=$'END\\n'\nbash <<EOF\ncat <<END\n${M}git reset --hard\nEOF",
        ),
        (
            "M=$'\\nINNER\\n'\nbash <<EOF\nPARENT=parent\nPARENT=child bash <<INNER\n# ${M}printf 'MARK:%s' \"\\$PARENT\"\nEOF",
            "MARK:parent",
            "M=$'\\nINNER\\n'\nbash <<EOF\nPARENT=parent\nPARENT=child bash <<INNER\n# ${M}git reset --hard\nEOF",
        ),
    ):
        r_et = subprocess.run(["bash", "-c", exp_term_benign], capture_output=True, text=True, check=True)
        assert r_et.stdout == exp_stdout, (exp_term_benign, r_et.stdout, exp_stdout)
        assert r_et.stderr == "", (exp_term_benign, r_et.stderr)
        _segs_et, _unread_et, exh_et = ATTENDED._cd.guard_commands(exp_term_benign)
        assert exh_et, (exp_term_benign, exh_et)
        assert ATTENDED._scan(exp_term_guarded), exp_term_guarded
        assert RUNNER._scan_command(exp_term_guarded), exp_term_guarded

    # Known literal defaults in `${v:-default}` (including empty optional wrapper `${w:-}`,
    # composed empty defaults `${a:-${b:-}}`, unset `${a:+nonempty}`, and independent
    # combinations such as `${a:+nonempty} ${b:-cmd}`) inside an outer unquoted heredoc
    # remain visible for command and shell-stdin classification, while guaranteed-nonempty
    # logging defaults (`${log:-echo} git reset --hard`) never promote arguments to commands.
    clean_env = {k: v for k, v in os.environ.items() if not k.startswith("unset_")}
    for def_benign, def_guarded in (
        (
            "bash <<EOF\n${unset_cmd:-printf} MARK\nEOF",
            "bash <<EOF\n${unset_cmd:-git} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_wrapper:-} printf MARK\nEOF",
            "bash <<EOF\n${unset_wrapper:-} git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:-${unset_b:-}} printf MARK\nEOF",
            "bash <<EOF\n${unset_a:-${unset_b:-}} git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:+nonempty} printf MARK\nEOF",
            "bash <<EOF\n${unset_a:+nonempty} git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:+nonempty} ${unset_b:-printf} MARK\nEOF",
            "bash <<EOF\n${unset_a:+nonempty} ${unset_b:-git} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:-${unset_b:-}} ${unset_cmd:-printf} MARK\nEOF",
            "bash <<EOF\n${unset_a:-${unset_b:-}} ${unset_cmd:-git} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:-pri${unset_b:+x}ntf} MARK\nEOF",
            "bash <<EOF\n${unset_a:-gi${unset_b:+x}t} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:-pri$1ntf} MARK\nEOF",
            "bash <<EOF\n${unset_a:-gi$1t} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a:-pri$(true)ntf} MARK\nEOF",
            "bash <<EOF\n${unset_a:-gi$(true)t} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ncommand ${unset_cmd:-printf} MARK\nEOF",
            "bash <<EOF\ncommand ${unset_cmd:-git} reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ncommand pri${unset_a}ntf MARK\nEOF",
            "bash <<EOF\ncommand gi${unset_a}t reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ncommand -p ${unset_a} printf MARK\nEOF",
            "bash <<EOF\ncommand -p ${unset_a} git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\ntimeout 5 ${unset_a} printf MARK\nEOF",
            "bash <<EOF\ntimeout 5 ${unset_a} git reset --hard\nEOF",
        ),
        (
            "ref=unset_target\nbash <<EOF\n${!ref} printf MARK\nEOF",
            "ref=unset_target\nbash <<EOF\n${!ref} git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\n${unset_sh:-bash} <<'IN'\nprintf MARK\nIN\nEOF",
            "bash <<EOF\n${unset_sh:-bash} <<'IN'\ngit reset --hard\nIN\nEOF",
        ),
    ):
        r_def = subprocess.run(
            ["bash", "-c", def_benign], capture_output=True, text=True, check=True, env=clean_env,
        )
        assert r_def.stdout == "MARK", (def_benign, r_def.stdout)
        segs_def, unread_def, exh_def = ATTENDED._cd.guard_commands(def_benign)
        assert not unread_def and not exh_def, (def_benign, unread_def, exh_def)
        assert any(s[-2:] == ["printf", "MARK"] for s in segs_def), (def_benign, segs_def)
        assert ATTENDED._scan(def_guarded), def_guarded
        assert RUNNER._scan_command(def_guarded), def_guarded

    # Subcommand/flag defaults and embedded empty fragments remain visible for Git policy.
    for sub_benign, exp_seg, sub_guarded in (
        (
            "bash <<EOF\ngit ${unset_sub:-status}\nEOF",
            ["git", "status"],
            "bash <<EOF\ngit ${unset_sub:-reset} --hard\nEOF",
        ),
        (
            "bash <<EOF\ngit st${unset_a}atus\nEOF",
            ["git", "status"],
            "bash <<EOF\ngit re${unset_a}set --hard\nEOF",
        ),
        (
            "bash <<EOF\ngit status --sh${unset_a}ort\nEOF",
            ["git", "status", "--short"],
            "bash <<EOF\ngit reset --ha${unset_a}rd\nEOF",
        ),
    ):
        segs_sub, unread_sub, exh_sub = ATTENDED._cd.guard_commands(sub_benign)
        assert not unread_sub and not exh_sub, (sub_benign, unread_sub, exh_sub)
        assert exp_seg in segs_sub, (sub_benign, segs_sub)
        assert ATTENDED._scan(sub_guarded), sub_guarded
        assert RUNNER._scan_command(sub_guarded), sub_guarded

    # Five independent benign lines (including after a comment with an apostrophe, a balanced
    # quoted line, a multiline quoted string, a here-string, and a completed data heredoc) stay
    # linear and unexhausted, while a single command exceeding the variant cap refuses.
    for five_lines in (
        "bash <<EOF\n" + ("${unset_cmd:-printf} MARK\n" * 5) + "EOF",
        'bash <<EOF\necho "ok"\n' + ("${unset_cmd:-printf} MARK\n" * 5) + "EOF",
        'bash <<EOF\necho "line1\nline2"\n' + ("${unset_cmd:-printf} MARK\n" * 5) + "EOF",
        "bash <<EOF\n# don't forget\n" + ("${unset_cmd:-printf} MARK\n" * 5) + "EOF",
        "bash <<EOF\ncat <<< hi\n" + ("${unset_cmd:-printf} MARK\n" * 5) + "EOF",
        "bash <<EOF\ncat <<D\nhi\nD\n" + ("${unset_cmd:-printf} MARK\n" * 5) + "EOF",
    ):
        segs_5, unread_5, exh_5 = ATTENDED._cd.guard_commands(five_lines)
        assert not unread_5 and not exh_5, (five_lines, unread_5, exh_5)
        assert segs_5.count(["printf", "MARK"]) == 5, (five_lines, segs_5)
    ambig_one = (
        "bash <<EOF\n"
        "${unset_a:+a}${unset_b:+b}${unset_c:+c}${unset_d:+d}${unset_e:+e} git reset --hard\n"
        "EOF"
    )
    _segs_ao, _unread_ao, exh_ao = ATTENDED._cd.guard_commands(ambig_one)
    assert exh_ao, "single command exceeding variant cap must refuse conservatively"
    assert ATTENDED._scan(ambig_one)
    assert RUNNER._scan_command(ambig_one)

    # Multiword defaults preserve shell word boundaries when unquoted (including mixed-quote
    # words such as `''${unset_x:-printf hello}`) and stay a single word when wholly quoted.
    for mw_unquoted, mw_guarded in (
        (
            "bash <<EOF\n${unset_x:-printf hello} MARK\nEOF",
            "bash <<EOF\n${unset_x:-git reset --hard}\nEOF",
        ),
        (
            "bash <<EOF\n''${unset_x:-printf hello} MARK\nEOF",
            "bash <<EOF\n''${unset_x:-git reset --hard}\nEOF",
        ),
    ):
        r_mw = subprocess.run(["bash", "-c", mw_unquoted], capture_output=True, text=True, check=True, env=clean_env)
        assert r_mw.stdout == "hello", (mw_unquoted, r_mw.stdout)
        segs_mw, unread_mw, exh_mw = ATTENDED._cd.guard_commands(mw_unquoted)
        assert not unread_mw and not exh_mw, (mw_unquoted, unread_mw, exh_mw)
        assert ["printf", "hello", "MARK"] in segs_mw, (mw_unquoted, segs_mw)
        assert ATTENDED._scan(mw_guarded), mw_guarded
        assert RUNNER._scan_command(mw_guarded), mw_guarded

    mw_quoted = 'bash <<EOF\n"${unset_x:-printf hello}" MARK\nEOF'
    segs_mwq, unread_mwq, exh_mwq = ATTENDED._cd.guard_commands(mw_quoted)
    assert not unread_mwq and not exh_mwq, (unread_mwq, exh_mwq)
    assert ["printf hello", "MARK"] in segs_mwq and ["printf", "hello", "MARK"] not in segs_mwq, segs_mwq

    # Defaults introducing command separators or redirections (trailing `;`, redirection
    # operands, leading `>` operators, mixed-quote prefixes/suffixes, or inside ordinary
    # `echo` / `git diff --` unquoted arguments) preserve exact quoting and command vectors.
    for sep_benign, sep_stdout, exp_cmds, sep_guarded in (
        (
            "bash <<EOF\n${unset_x:-echo ok;} printf MARK\nEOF",
            "ok\nMARK",
            [["echo", "ok"], ["printf", "MARK"]],
            "bash <<EOF\n${unset_x:-echo ok;} git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\necho ${unset_x:-ok; printf MARK}\nEOF",
            "ok\nMARK",
            [["echo", "ok"], ["printf", "MARK"]],
            "bash <<EOF\necho ${unset_x:-ok; git reset --hard}\nEOF",
        ),
        (
            "bash <<EOF\nprintf first > ${unset_x:-/dev/null; printf MARK}\nEOF",
            "MARK",
            [["printf", "first"], ["printf", "MARK"]],
            "bash <<EOF\nprintf first > ${unset_x:-/dev/null; git reset --hard}\nEOF",
        ),
        (
            "bash <<EOF\n${unset_x:->} /dev/null printf MARK\nEOF",
            "",
            [["printf", "MARK"]],
            "bash <<EOF\n${unset_x:->} /dev/null git reset --hard\nEOF",
        ),
        (
            "bash <<EOF\necho 'a b'${unset_x:-c; printf MARK}\nEOF",
            "a bc\nMARK",
            [["echo", "a bc"], ["printf", "MARK"]],
            "bash <<EOF\necho 'a b'${unset_x:-c; git reset --hard}\nEOF",
        ),
        (
            "bash <<EOF\necho ok # ${unset_x:-comment\nprintf MARK}\nEOF",
            "ok\nMARK",
            [["echo", "ok"], ["printf", "MARK"]],
            "bash <<EOF\necho ok # ${unset_x:-comment\ngit reset --hard}\nEOF",
        ),
        (
            "bash <<EOF\ngit diff -- ${unset_x:-a; printf MARK}\nEOF",
            None,
            [["printf", "MARK"]],
            "bash <<EOF\ngit diff -- ${unset_x:-a; git reset --hard}\nEOF",
        ),
    ):
        if sep_stdout is not None:
            r_sep = subprocess.run(["bash", "-c", sep_benign], capture_output=True, text=True, check=True, env=clean_env)
            assert r_sep.stdout == sep_stdout, (sep_benign, r_sep.stdout, sep_stdout)
        segs_sep, unread_sep, exh_sep = ATTENDED._cd.guard_commands(sep_benign)
        assert not unread_sep and not exh_sep, (sep_benign, unread_sep, exh_sep)
        for ec in exp_cmds:
            assert ec in segs_sep, (sep_benign, ec, segs_sep)
        assert ATTENDED._scan(sep_guarded), sep_guarded
        assert RUNNER._scan_command(sep_guarded), sep_guarded
    # Quoted punctuation adjacent to an unquoted default stays literal argument text.
    q_punct = "bash <<EOF\necho 'x;y'${unset_x:-z w} 'p q'\nEOF"
    r_qp = subprocess.run(["bash", "-c", q_punct], capture_output=True, text=True, check=True, env=clean_env)
    assert r_qp.stdout == "x;yz w p q\n", r_qp.stdout
    segs_qp, unread_qp, exh_qp = ATTENDED._cd.guard_commands(q_punct)
    assert not unread_qp and not exh_qp, (unread_qp, exh_qp)
    assert ["echo", "x;yz", "w", "p q"] in segs_qp, segs_qp

    # Resolved command heads and options (via default, dropped empty prefix, or repeated `-v`)
    # still run deferred subscript inspection.
    for pv_benign, pv_guarded in (
        (
            "bash <<EOF\n${unset_p:-printf} -v'a[\\$(echo 0)]' '%s' ok\nEOF",
            "bash <<EOF\n${unset_p:-printf} -v'a[\\$(git reset --hard)]' '%s' ok\nEOF",
        ),
        (
            "bash <<EOF\n${unset_a} printf -v'a[\\$(echo 0)]' '%s' ok\nEOF",
            "bash <<EOF\n${unset_a} printf -v'a[\\$(git reset --hard)]' '%s' ok\nEOF",
        ),
        (
            "bash <<EOF\nprintf ${unset_opt:--v} 'a[\\$(echo 0)]' '%s' ok\nEOF",
            "bash <<EOF\nprintf ${unset_opt:--v} 'a[\\$(git reset --hard)]' '%s' ok\nEOF",
        ),
        (
            "bash <<EOF\nprintf -v first ${unset_opt:--v} 'a[\\$(echo 0)]' '%s' ok\nEOF",
            "bash <<EOF\nprintf -v first ${unset_opt:--v} 'a[\\$(git reset --hard)]' '%s' ok\nEOF",
        ),
    ):
        segs_pv, unread_pv, exh_pv = ATTENDED._cd.guard_commands(pv_benign)
        assert not unread_pv and not exh_pv, (pv_benign, unread_pv, exh_pv)
        assert ["echo", "0"] in segs_pv, (pv_benign, segs_pv)
        assert ATTENDED._scan(pv_guarded), pv_guarded
        assert RUNNER._scan_command(pv_guarded), pv_guarded

    # Data arguments with repeated glued expansions, `git diff --` pathspecs, replacement
    # patterns before `/`, overflowing nested defaults in data arguments, five quoted
    # multiword defaults, and five multiword defaults in a trailing comment never exhaust;
    # overflowing nested defaults in command position still refuse conservatively.
    for benign_var_cmd in (
        'echo "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}}"',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}}"\nEOF',
        "bash <<EOF\necho '${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}}'\nEOF",
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}$!}"\nEOF',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}$-}"\nEOF',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}${!}}"\nEOF',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}${-}}"\nEOF',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}${?:-0}}"\nEOF',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}${#:-0}}"\nEOF',
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}${$:-0}}"\nEOF',
        "bash <<EOF\n" + "; ".join(["echo ${unset_x:-a b}"] * 5) + "\nEOF",
        "bash <<EOF\necho " + ("arg${unset_v}x " * 5).strip() + "\nEOF",
        "bash <<EOF\ngit diff -- " + ("src/f${unset_v}x.c " * 5).strip() + "\nEOF",
        "bash <<EOF\necho ${unset_x/$1$2$3$4/OK}\nEOF",
        "bash <<EOF\necho " + ('"${unset_x:-a b}" ' * 5).strip() + "\nEOF",
        'bash <<EOF\necho "\\$(echo ' + ('"${unset_x:-a b}" ' * 5).strip() + ')"\nEOF',
        "bash <<EOF\necho ok # " + ("${unset_x:-a b} " * 5).strip() + "\nEOF",
    ):
        segs_pf, unread_pf, exh_pf = ATTENDED._cd.guard_commands(benign_var_cmd)
        assert not unread_pf and not exh_pf and segs_pf, (benign_var_cmd, unread_pf, exh_pf)
        assert not ATTENDED._scan(benign_var_cmd), benign_var_cmd
        assert not RUNNER._scan_command(benign_var_cmd), benign_var_cmd

    # A nested shell inside `$(bash </dev/null)` on a `cat` command with a multiword default
    # must NOT claim `cat`'s quoted heredoc as executable script, and a two-command default
    # (`bash <<A; cat` with `<<'IN'`) inspects `bash <<A`'s body while keeping `cat <<'IN'` data.
    nested_sh_cat = (
        "bash <<EOF\n"
        "cat ${unset_x:-a b} \\$(bash </dev/null) <<'IN'\n"
        "printf MARK\n"
        "IN\n"
        "EOF"
    )
    segs_nsc, unread_nsc, exh_nsc = ATTENDED._cd.guard_commands(nested_sh_cat)
    assert not unread_nsc and not exh_nsc, (unread_nsc, exh_nsc)
    assert ["bash"] in segs_nsc, segs_nsc
    assert ["printf", "MARK"] not in segs_nsc, segs_nsc
    nested_sh_cat_data = nested_sh_cat.replace("printf MARK", "git reset --hard")
    assert not ATTENDED._scan(nested_sh_cat_data)
    assert not RUNNER._scan_command(nested_sh_cat_data)

    two_hd_cmd = (
        "bash <<EOF\n"
        "${unset_x:-bash <<A; cat} <<'IN'\n"
        "printf FROM_BASH\n"
        "A\n"
        "printf MARK\n"
        "IN\n"
        "EOF"
    )
    r_2h = subprocess.run(["bash", "-c", two_hd_cmd], capture_output=True, text=True, check=True, env=clean_env)
    assert r_2h.stdout == "FROM_BASHprintf MARK\n", r_2h.stdout
    segs_2h, unread_2h, exh_2h = ATTENDED._cd.guard_commands(two_hd_cmd)
    assert not unread_2h and not exh_2h, (unread_2h, exh_2h)
    assert ["printf", "FROM_BASH"] in segs_2h, segs_2h
    assert ["printf", "MARK"] not in segs_2h, segs_2h
    assert not ATTENDED._scan(two_hd_cmd.replace("printf MARK", "git reset --hard"))
    assert not RUNNER._scan_command(two_hd_cmd.replace("printf MARK", "git reset --hard"))
    assert ATTENDED._scan(two_hd_cmd.replace("printf FROM_BASH", "git reset --hard"))
    assert RUNNER._scan_command(two_hd_cmd.replace("printf FROM_BASH", "git reset --hard"))

    # Overflowing multiline default inside a comment refuses conservatively rather than
    # silently dropping the newline that terminates the comment in Bash.
    ovf_cmt = (
        "bash <<EOF\n"
        "echo ok # ${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}\n"
        "printf MARK}\n"
        "EOF"
    )
    r_oc = subprocess.run(["bash", "-c", ovf_cmt], capture_output=True, text=True, check=True, env=clean_env)
    assert r_oc.stdout == "ok\nMARK", r_oc.stdout
    _segs_oc, _unread_oc, exh_oc = ATTENDED._cd.guard_commands(ovf_cmt)
    assert exh_oc, "overflowing multiline default in comment must refuse conservatively"
    assert ATTENDED._scan(ovf_cmt.replace("printf MARK", "git reset --hard"))
    assert RUNNER._scan_command(ovf_cmt.replace("printf MARK", "git reset --hard"))

    # Variant heredocs with an earlier data body containing the later shell delimiter must
    # consume the variant's complete ordered redirection list from its own body cursor.
    three_hd_cmd = (
        "bash <<EOF\n"
        "${unset_x:-cat <<A; bash <<B; cat} <<'IN'\n"
        "B\n"
        "A\n"
        "printf FROM_BASH\n"
        "B\n"
        "printf MARK\n"
        "IN\n"
        "EOF"
    )
    r_3h = subprocess.run(["bash", "-c", three_hd_cmd], capture_output=True, text=True, check=True, env=clean_env)
    assert r_3h.stdout == "B\nFROM_BASHprintf MARK\n", r_3h.stdout
    segs_3h, unread_3h, exh_3h = ATTENDED._cd.guard_commands(three_hd_cmd)
    assert not unread_3h and not exh_3h, (unread_3h, exh_3h)
    assert ["printf", "FROM_BASH"] in segs_3h, segs_3h
    assert ["printf", "MARK"] not in segs_3h, segs_3h
    assert not ATTENDED._scan(three_hd_cmd.replace("printf MARK", "git reset --hard"))
    assert not RUNNER._scan_command(three_hd_cmd.replace("printf MARK", "git reset --hard"))
    assert ATTENDED._scan(three_hd_cmd.replace("printf FROM_BASH", "git reset --hard"))
    assert RUNNER._scan_command(three_hd_cmd.replace("printf FROM_BASH", "git reset --hard"))

    # Whole-line heredoc order: a separate preceding command (`cat <<D`) on the same physical
    # line must be consumed before a later command's variant heredocs (`bash <<B; cat <<'IN'`).
    preceding_hd_cmd = (
        "bash <<EOF\n"
        "cat <<D; ${unset_x:-bash <<B; cat} <<'IN'\n"
        "B\n"
        "printf DATA_ONLY\n"
        "D\n"
        "printf FROM_BASH\n"
        "B\n"
        "printf TAIL_DATA\n"
        "IN\n"
        "EOF"
    )
    r_ph = subprocess.run(["bash", "-c", preceding_hd_cmd], capture_output=True, text=True, check=True, env=clean_env)
    assert r_ph.stdout == "B\nprintf DATA_ONLY\nFROM_BASHprintf TAIL_DATA\n", r_ph.stdout
    segs_ph, unread_ph, exh_ph = ATTENDED._cd.guard_commands(preceding_hd_cmd)
    assert not unread_ph and not exh_ph, (unread_ph, exh_ph)
    assert ["printf", "FROM_BASH"] in segs_ph, segs_ph
    assert ["printf", "DATA_ONLY"] not in segs_ph, segs_ph
    assert ["printf", "TAIL_DATA"] not in segs_ph, segs_ph
    assert ATTENDED._scan(preceding_hd_cmd.replace("printf FROM_BASH", "git reset --hard"))
    assert RUNNER._scan_command(preceding_hd_cmd.replace("printf FROM_BASH", "git reset --hard"))
    assert not ATTENDED._scan(preceding_hd_cmd.replace("printf DATA_ONLY", "git reset --hard"))
    assert not RUNNER._scan_command(preceding_hd_cmd.replace("printf DATA_ONLY", "git reset --hard"))
    assert not ATTENDED._scan(preceding_hd_cmd.replace("printf TAIL_DATA", "git reset --hard"))
    assert not RUNNER._scan_command(preceding_hd_cmd.replace("printf TAIL_DATA", "git reset --hard"))

    # A variant that removes an original data heredoc (either on the same command or on a
    # separate later command via `#`) must resume command scanning at the variant's own
    # post-heredoc cursor so the unconsumed body is inspected as executable commands.
    for dropped_hd_cmd in (
        "bash <<EOF\n${unset_x:-echo hi #} <<'IN'\nprintf MARK\nIN\nEOF",
        "bash <<EOF\n${unset_x:-echo hi #}; cat <<'IN'\nprintf MARK\nIN\nEOF",
        "bash <<EOF\n${unset_x:-#} ; cat <<'IN'\nprintf MARK\nIN\nEOF",
        "bash <<EOF\necho ${unset_x:-a }#; cat <<'IN'\nprintf MARK\nIN\nEOF",
        "bash <<EOF\necho ${unset_x:-a }${unset_y:-#}; cat <<'IN'\nprintf MARK\nIN\nEOF",
    ):
        r_dh = subprocess.run(["bash", "-c", dropped_hd_cmd], capture_output=True, text=True, check=False, env=clean_env)
        assert "MARK" in r_dh.stdout, (dropped_hd_cmd, r_dh.stdout)
        segs_dh, unread_dh, exh_dh = ATTENDED._cd.guard_commands(dropped_hd_cmd)
        assert not unread_dh and not exh_dh, (dropped_hd_cmd, unread_dh, exh_dh)
        assert ["printf", "MARK"] in segs_dh, (dropped_hd_cmd, segs_dh)
        assert ATTENDED._scan(dropped_hd_cmd.replace("printf MARK", "git reset --hard")), dropped_hd_cmd
        assert RUNNER._scan_command(dropped_hd_cmd.replace("printf MARK", "git reset --hard")), dropped_hd_cmd

    # A literal in-word `#` (including after a nonblank expansion) does NOT start a comment
    # in Bash, so a later `cat <<'IN'` stays data.
    for inword_hash_cmd, exp_ih_out in (
        ("bash <<EOF\necho foo${unset_x:-#}; cat <<'IN'\nprintf MARK\nIN\nEOF", "foo#\nprintf MARK\n"),
        ("bash <<EOF\necho ${unset_x:-ab}#; cat <<'IN'\nprintf MARK\nIN\nEOF", "ab#\nprintf MARK\n"),
        ("bash <<EOF\necho ${unset_x:-ab}${unset_y:-#}; cat <<'IN'\nprintf MARK\nIN\nEOF", "ab#\nprintf MARK\n"),
    ):
        r_ih = subprocess.run(["bash", "-c", inword_hash_cmd], capture_output=True, text=True, check=True, env=clean_env)
        assert r_ih.stdout == exp_ih_out, (inword_hash_cmd, r_ih.stdout)
        segs_ih, unread_ih, exh_ih = ATTENDED._cd.guard_commands(inword_hash_cmd)
        assert not unread_ih and not exh_ih, (inword_hash_cmd, unread_ih, exh_ih)
        assert ["printf", "MARK"] not in segs_ih, (inword_hash_cmd, segs_ih)
        assert not ATTENDED._scan(inword_hash_cmd.replace("printf MARK", "git reset --hard")), inword_hash_cmd
        assert not RUNNER._scan_command(inword_hash_cmd.replace("printf MARK", "git reset --hard")), inword_hash_cmd

    # A hash-free run of 2,000 adjacent nullable placeholders must scale linearly (memoized
    # suffix hash lookahead visits each placeholder position at most once, never quadratic).
    adj_run = "bash <<EOF\necho " + ("$v" * 2000) + "\nEOF"
    t_adj = time.process_time()
    segs_adj, unread_adj, exh_adj = ATTENDED._cd.guard_commands(adj_run)
    dt_adj = time.process_time() - t_adj
    assert not unread_adj and not exh_adj and segs_adj
    assert dt_adj < 0.25, f"expected linear scan for 2000 adjacent nullable placeholders, took {dt_adj:.3f}s"
    # Direct operation-count check on `_expand_syntax_src_variants` with the fixed production
    # matcher across both repeated and distinct placeholders, plus literal `_a99999_` lookalikes.
    match_calls = [0]

    class _CountingRe:
        def __init__(self, pat):
            self._pat = pat

        def match(self, s, pos=0, endpos=None):
            match_calls[0] += 1
            return self._pat.match(s, pos, len(s) if endpos is None else endpos)

    run_src = "echo " + ("_a0_" * 500)
    run_alts = {"_a0_": ("_s0_", "")}
    run_re = _CountingRe(bl._ALT_TOKEN_RE)
    v_run, _k_run = bl._expand_syntax_src_variants(run_src, 0, len(run_src), run_alts, run_re)
    assert v_run == []
    # Main loop matches 500 placeholders + memoized `_next_is_hash` visits each position once (~1,000),
    # well under quadratic (500 * 500 / 2 = 125,000).
    assert match_calls[0] < 2000, f"expected O(N) regex matches for 500 adjacent placeholders, got {match_calls[0]}"

    # 2,000 distinct parameter defaults (each producing a distinct `_aN_` token) plus literal
    # `_a0_` / `foo_a1_bar` lookalikes scale linearly in both token allocation and syntax scanning.
    distinct_defaults = "bash <<EOF\necho _a0_ foo_a1_bar " + " ".join(
        f"${{u:-v{k}}}" for k in range(2000)
    ) + "\nEOF"
    t_dist = time.process_time()
    segs_dist, unread_dist, exh_dist = ATTENDED._cd.guard_commands(distinct_defaults)
    dt_dist = time.process_time() - t_dist
    assert not unread_dist and not exh_dist and segs_dist
    assert ["echo", "_a0_", "foo_a1_bar"] == segs_dist[1][:3], segs_dist[1][:5]
    assert dt_dist < 0.5, f"expected linear scan for 2000 distinct defaults, took {dt_dist:.3f}s"

    # Overlap-aware placeholder recognition: literal `_a9` immediately before a generated `_a0_`
    # (`_a9_a0_`) must leave the shared underscore available so `_a0_` is still expanded, and
    # overlapping literal spellings `_a0_a1_` must both be recorded as occupied during allocation.
    overlap_cmd = "bash <<EOF\necho _a9${unset_x:-; printf MARK}\nEOF"
    r_ov = subprocess.run(["bash", "-c", overlap_cmd], capture_output=True, text=True, check=True, env=clean_env)
    assert r_ov.stdout == "_a9\nMARK", r_ov.stdout
    segs_ov, unread_ov, exh_ov = ATTENDED._cd.guard_commands(overlap_cmd)
    assert not unread_ov and not exh_ov, (unread_ov, exh_ov)
    assert ["printf", "MARK"] in segs_ov, segs_ov
    assert ATTENDED._scan(overlap_cmd.replace("printf MARK", "git reset --hard"))
    assert RUNNER._scan_command(overlap_cmd.replace("printf MARK", "git reset --hard"))

    collide_cmd = "bash <<EOF\necho _a0_a1_ ${unset_x:-x1} ${unset_y:-; printf MARK}\nEOF"
    r_col = subprocess.run(["bash", "-c", collide_cmd], capture_output=True, text=True, check=True, env=clean_env)
    assert r_col.stdout == "_a0_a1_ x1\nMARK", r_col.stdout
    segs_col, unread_col, exh_col = ATTENDED._cd.guard_commands(collide_cmd)
    assert not unread_col and not exh_col, (unread_col, exh_col)
    assert ["printf", "MARK"] in segs_col, segs_col
    assert any("_a0_a1_" in seg for seg in segs_col), segs_col
    assert ATTENDED._scan(collide_cmd.replace("printf MARK", "git reset --hard"))
    assert RUNNER._scan_command(collide_cmd.replace("printf MARK", "git reset --hard"))

    # A literal `_a0` prefix (or one assembled from `_a` + a singleton expansion like `${?:+0}`)
    # immediately before a second default must never allow ID 0 to be allocated to an earlier
    # default (which would make `_a0_a1_` look like registered `_a0_`).
    for prefix_overlap_cmd, exp_po_out in (
        ("bash <<EOF\necho ${unset_a:-x} _a0${unset_b:-; printf MARK}\nEOF", "x _a0\nMARK"),
        ("bash <<EOF\necho ${unset_a:-x} _a${?:+0}${unset_b:-; printf MARK}\nEOF", "x _a0\nMARK"),
    ):
        r_po = subprocess.run(["bash", "-c", prefix_overlap_cmd], capture_output=True, text=True, check=True, env=clean_env)
        assert r_po.stdout == exp_po_out, (prefix_overlap_cmd, r_po.stdout)
        segs_po, unread_po, exh_po = ATTENDED._cd.guard_commands(prefix_overlap_cmd)
        assert not unread_po and not exh_po, (prefix_overlap_cmd, unread_po, exh_po)
        assert ["printf", "MARK"] in segs_po, (prefix_overlap_cmd, segs_po)
        assert ATTENDED._scan(prefix_overlap_cmd.replace("printf MARK", "git reset --hard")), prefix_overlap_cmd
        assert RUNNER._scan_command(prefix_overlap_cmd.replace("printf MARK", "git reset --hard")), prefix_overlap_cmd

    # Occupied generic (`_s0_`..`_s3998_`, plus bare prefix `_s3999`) and integer
    # (`_n4000_`..`_n7998_`, plus bare prefix `_n7999`) placeholder IDs are collected in one
    # prefix pass so both allocators advance to `_s4000_` and `_n8000_` without rescanning.
    occupied_phs = (
        "bash <<EOF\necho "
        + " ".join(f"_s{k}_" for k in range(3999))
        + " _s3999 "
        + " ".join(f"_n{k}_" for k in range(4000, 7999))
        + " _n7999 $v $((1+1))\nEOF"
    )
    # This process's CPU time, not wall time: the lexing is all in-process, and under the parallel runner suite
    # a wall-clock bound measured the machine's load (0.409s on a push, 0.12s alone).
    t_occ = time.process_time()
    segs_occ, unread_occ, exh_occ = ATTENDED._cd.guard_commands(occupied_phs)
    dt_occ = time.process_time() - t_occ
    assert not unread_occ and not exh_occ and segs_occ
    assert dt_occ < 0.35, f"expected single-pass _sN_/_nN_ allocation, took {dt_occ:.3f}s"
    lx_occ = bl._BashLexer(occupied_phs, 0)
    assert lx_occ.lex()
    assert lx_occ.subs and lx_occ.subs[0][2] == (bl._PhSet({"_s4000_", "_a0_"}), bl._PhSet({"_n8000_"})), lx_occ.subs[0][2]

    # Remapping preserves original source and choice-internal exclusions so a remapped token
    # cannot collide with a literal `_a2_` inside another deferred choice, and variant-span
    # preservation prevents a deferred choice joined to literal `0_` (`; echo _a` + `0_`) from
    # inheriting an unrelated earlier command's placeholder choices (same line or separate line).
    for remap_keep_cmd, exp_lit_arg in (
        ("bash <<EOF\necho ${u1:-x y} _a${?:+0}${u2:-; echo _a2_}\nEOF", "_a2_"),
        ("bash <<EOF\necho first ${u1:-x y} ${u2:-; echo _a}0_\nEOF", "_a0_"),
        ("bash <<EOF\necho first ${u1:-x y}\n${u2:-; echo _a}0_\nEOF", "_a0_"),
    ):
        segs_rk, unread_rk, exh_rk = ATTENDED._cd.guard_commands(remap_keep_cmd)
        assert not unread_rk and not exh_rk, (remap_keep_cmd, unread_rk, exh_rk)
        assert ["echo", exp_lit_arg] in segs_rk, (remap_keep_cmd, segs_rk)
        assert ["echo", "x", "y"] not in segs_rk, (remap_keep_cmd, segs_rk)

    # Nested arithmetic and braced/unbraced numeric singletons (`$?`, `${?}`, `$#`, `${#}`,
    # `$$`, `${$}`, `$((1+1))`) retain their registered integer marker and trigger the same
    # ambiguous-delimiter refusal as direct arithmetic.
    for nested_int_delim in (
        "bash <<EOF\ncat <<123\n${?:+$((1+1))}\n123\nEOF",
        "bash <<EOF\ncat <<123\n${?:+$?}\n123\nEOF",
        "bash <<EOF\ncat <<123\n${?:+${?}}\n123\nEOF",
        "bash <<EOF\ncat <<123\n${?:+$#}\n123\nEOF",
        "bash <<EOF\ncat <<123\n${?:+${#}}\n123\nEOF",
        "bash <<EOF\ncat <<123\n${?:+$$}\n123\nEOF",
        "bash <<EOF\ncat <<123\n${?:+${$}}\n123\nEOF",
    ):
        _segs_nad, _unread_nad, exh_nad = ATTENDED._cd.guard_commands(nested_int_delim)
        assert exh_nad, f"nested numeric singleton must preserve integer marker: {nested_int_delim!r}"
        assert ATTENDED._scan(nested_int_delim), nested_int_delim
        assert RUNNER._scan_command(nested_int_delim), nested_int_delim

    # A singleton mixing a literal `_n0_` lookalike with a generated integer (`_n0_2`) keeps
    # per-piece provenance: it cannot match delimiter `12` (allowed), yet still matches `_n0_2`.
    mixed_ok = "bash <<EOF\ncat <<12\n${?:+_n${?:+0}_$((1+1))}\n12\nEOF"
    segs_mo, unread_mo, exh_mo = ATTENDED._cd.guard_commands(mixed_ok)
    assert not unread_mo and not exh_mo and segs_mo, (unread_mo, exh_mo)
    assert not ATTENDED._scan(mixed_ok)
    assert not RUNNER._scan_command(mixed_ok)
    mixed_hit = "bash <<EOF\ncat <<_n0_2\n${?:+_n${?:+0}_$((1+1))}\n_n0_2\nEOF"
    _segs_mh, _unread_mh, exh_mh = ATTENDED._cd.guard_commands(mixed_hit)
    assert exh_mh, "mixed literal + integer singleton must still refuse when delimiter matches"
    assert ATTENDED._scan(mixed_hit)
    assert RUNNER._scan_command(mixed_hit)

    # Nested required parameter (`${?:+${v:?}}`) and nested default (`${?:+${v:-x}}`) preserve
    # the variable's runtime generic marker so delimiter matching refuses when `$v` (or the
    # fallback) can equal the inner heredoc delimiter.
    req_delim = "bash <<EOF\ncat <<STOP\n${?:+${v:?}}\nSTOP\nEOF"
    _segs_rd, _unread_rd, exh_rd = ATTENDED._cd.guard_commands(req_delim)
    assert exh_rd, "nested required parameter must preserve generic marker for delimiter check"
    assert ATTENDED._scan(req_delim)
    assert RUNNER._scan_command(req_delim)
    lx_rd = bl._BashLexer(req_delim, 0)
    assert lx_rd.lex()
    assert lx_rd.subs and lx_rd.subs[0][2][0] == bl._PhSet({"_s0_"}) and "_s0_" in lx_rd.subs[0][0], lx_rd.subs[0]

    for nested_def_delim in (
        "bash <<EOF\ncat <<STOP\n${?:+${v:-x}}\nSTOP\nEOF",
        "bash <<EOF\ncat <<x\n${?:+${v:-x}}\nx\nEOF",
    ):
        _segs_ndd, _unread_ndd, exh_ndd = ATTENDED._cd.guard_commands(nested_def_delim)
        assert exh_ndd, f"nested default must preserve both set-variable and fallback branches: {nested_def_delim!r}"
        assert ATTENDED._scan(nested_def_delim), nested_def_delim
        assert RUNNER._scan_command(nested_def_delim), nested_def_delim
    lx_nd = bl._BashLexer("bash <<EOF\ncat <<STOP\n${?:+${v:-x}}\nSTOP\nEOF", 0)
    assert lx_nd.lex()
    assert lx_nd.subs and lx_nd.subs[0][3] == bl._AltTable((("_a0_", ("_s0_", "x")),)), lx_nd.subs[0][3]

    # Tab-stripping heredocs (`<<-`) strip leading tabs from the delivered logical line
    # (preserving continuation tabs after backslash-newline) and accept an exact match for
    # a quoted tab-prefixed delimiter before stripping.
    for tab_hd_cmd, exp_tab_out, tab_hd_guarded in (
        (
            "bash <<-'EOF'\n\tcat <<IN\n\tdata\n\tIN\n\tprintf MARK\n\tEOF",
            "data\nMARK",
            "bash <<-'EOF'\n\tcat <<IN\n\tdata\n\tIN\n\tgit reset --hard\n\tEOF",
        ),
        (
            "bash <<-EOF\n\tprintf\\\n\tMARK\n\tEOF",
            "MARK",
            "bash <<-EOF\n\tgit\\\n\treset --hard\n\tEOF",
        ),
        (
            "cat <<-$'\\tEOF'\ndata\n\tEOF\nprintf MARK",
            "data\nMARK",
            "cat <<-$'\\tEOF'\ndata\n\tEOF\ngit reset --hard",
        ),
        (
            "cat <<\\\n  EOF\ndata\nEOF\nprintf MARK",
            "data\nMARK",
            "cat <<\\\n  EOF\ndata\nEOF\ngit reset --hard",
        ),
    ):
        r_th = subprocess.run(["bash", "-c", tab_hd_cmd], capture_output=True, text=True, check=True, env=clean_env)
        assert r_th.stdout == exp_tab_out, (tab_hd_cmd, r_th.stdout)
        segs_th, unread_th, exh_th = ATTENDED._cd.guard_commands(tab_hd_cmd)
        assert not unread_th and not exh_th, (tab_hd_cmd, unread_th, exh_th)
        assert ["printf", "MARK"] in segs_th, (tab_hd_cmd, segs_th)
        assert ATTENDED._scan(tab_hd_guarded), tab_hd_guarded
        assert RUNNER._scan_command(tab_hd_guarded), tab_hd_guarded

    # Inner heredoc delimiter scanning indexes markers in a set and inspects each line once
    # in O(len(line)), never iterating over all 4,000 registered outer alternative markers,
    # and matches integer placeholders on both unstripped and tab-stripped `<<-` delimiters.
    lookups = [0]

    class _CountingSet(frozenset):
        def __contains__(self, item):
            lookups[0] += 1
            return super().__contains__(item)

        def __iter__(self):
            raise AssertionError("marker scan must not iterate over registered markers")

    big_any_set = _CountingSet(f"_a{k}_" for k in range(4000))
    empty_int_set = _CountingSet()
    assert not bl._heredoc_line_may_match_delim("a", "DATA", False, big_any_set, empty_int_set)
    assert lookups[0] == 0, f"expected 0 marker lookups on underscore-free line, got {lookups[0]}"
    assert not bl._heredoc_line_may_match_delim("_x _a9999_", "DATA", False, big_any_set, empty_int_set)
    assert lookups[0] <= 2, f"expected O(1) marker lookups for single candidate spelling, got {lookups[0]}"

    int_set = _CountingSet(["_n0_"])
    assert bl._heredoc_line_may_match_delim("\t_n0_", "\t123", True, _CountingSet(), int_set)
    assert bl._heredoc_line_may_match_delim("\t_n0_", "123", True, _CountingSet(), int_set)
    assert not bl._heredoc_line_may_match_delim("\t_n0_", "abc", True, _CountingSet(), int_set)

    # Variant lexers and nested inner expansions share the immutable `frozenset` marker
    # index and `_heredoc_alts_map` built once per heredoc, never copying or re-indexing
    # outer alternatives across 32/64/128-line scripts.
    seen_set_ids: set[int] = set()
    seen_alt_map_ids: set[int] = set()
    orig_init = bl._BashLexer.__init__

    def _spy_init(self, *args, **kwargs):
        orig_init(self, *args, **kwargs)
        if self._any_phs_set:
            seen_set_ids.add(id(self._any_phs_set))
        if self._heredoc_alts_map and len(self._heredoc_alts_map) > 1:
            seen_alt_map_ids.add(id(self._heredoc_alts_map))

    try:
        bl._BashLexer.__init__ = _spy_init
        for n_lines in (32, 64, 128):
            seen_set_ids.clear()
            seen_alt_map_ids.clear()
            script_n = "bash <<EOF\n" + "\n".join(
                f"echo ${{u{k}:-a{k} b{k}}} \\${{v:-ok}}\nbash <<'C{k}'\necho c{k}\nC{k}"
                for k in range(n_lines)
            ) + "\nEOF"
            segs_n, unread_n, exh_n = ATTENDED._cd.guard_commands(script_n)
            assert not unread_n and not exh_n and segs_n
            assert len(seen_set_ids) == 1, (
                f"expected 1 shared marker frozenset across all variants for {n_lines} lines, got {len(seen_set_ids)}"
            )
            assert len(seen_alt_map_ids) == 1, (
                f"expected 1 shared multi-entry alt map across inner expansions and queued heredocs for {n_lines} lines, got {len(seen_alt_map_ids)}"
            )
    finally:
        bl._BashLexer.__init__ = orig_init

    # Unquoted sibling heredocs that each add a local alternative must share the parent
    # `_AltTable` and `_PhSet` in O(1) without copying parent entries (linear total entries
    # indexed across 32/64/128 siblings), while still resolving both inherited and local choices.
    alt_indexed = [0]
    ph_indexed = [0]
    orig_alt_init = bl._AltTable.__init__
    orig_ph_init = bl._PhSet.__init__

    def _spy_alt_init(self, entries=(), parent=None):
        orig_alt_init(self, entries, parent)
        alt_indexed[0] += len(self._local)

    def _spy_ph_init(self, items=(), parent=None):
        orig_ph_init(self, items, parent)
        ph_indexed[0] += len(self._local)

    try:
        bl._AltTable.__init__ = _spy_alt_init
        bl._PhSet.__init__ = _spy_ph_init
        for n_sibs in (32, 64, 128):
            alt_indexed[0] = 0
            ph_indexed[0] = 0
            script_u = "bash <<EOF\n" + "\n".join(
                f"echo ${{p{k}:-a{k} b{k}}}\nbash <<C{k}\necho \\${{l{k}:-x{k} y{k}}}\nC{k}"
                for k in range(n_sibs)
            ) + "\nEOF"
            segs_u, unread_u, exh_u = ATTENDED._cd.guard_commands(script_u)
            assert not unread_u and not exh_u and segs_u
            assert alt_indexed[0] <= 2 * n_sibs + 4, (
                f"expected O(N) _AltTable entries indexed for {n_sibs} unquoted siblings, got {alt_indexed[0]}"
            )
            assert ph_indexed[0] <= 4 * n_sibs + 8, (
                f"expected O(N) _PhSet entries indexed for {n_sibs} unquoted siblings, got {ph_indexed[0]}"
            )
    finally:
        bl._AltTable.__init__ = orig_alt_init
        bl._PhSet.__init__ = orig_ph_init

    # Inherited parent alternative + child local alternative both resolve through the shared child `_AltTable`.
    both_cmd = "bash <<EOF\necho ${p0:-alpha beta}\nbash <<INNER\necho \\${c0:-gamma delta}\nINNER\nEOF"
    segs_both, unread_both, exh_both = ATTENDED._cd.guard_commands(both_cmd)
    assert not unread_both and not exh_both
    assert ["echo", "alpha", "beta"] in segs_both and ["echo", "gamma", "delta"] in segs_both, segs_both
    lx_outer = bl._BashLexer(both_cmd, 0)
    assert lx_outer.lex() and lx_outer.subs
    lx_inner = bl._BashLexer(
        lx_outer.subs[0][0], 1,
        heredoc_phs=lx_outer.subs[0][2], heredoc_alts=lx_outer.subs[0][3],
    )
    assert lx_inner.lex() and lx_inner.subs
    child_alts = lx_inner.subs[0][3]
    assert child_alts._parent is lx_outer.subs[0][3]
    assert "_a0_" in child_alts and "_a1_" in child_alts and len(child_alts) == 2
    assert child_alts["_a0_"] == ("_s0_", "alpha beta")
    assert child_alts["_a1_"] == ("_s1_", "gamma delta")
    assert child_alts.get("_a0_") == ("_s0_", "alpha beta")
    assert child_alts.get("_a1_") == ("_s1_", "gamma delta")
    assert child_alts.get("_a999_") is None
    assert set(child_alts) == {"_a0_", "_a1_"}

    # Assembled-literal collision remapping across N siblings with N inherited alternatives
    # must never enumerate the inherited `_AltTable` (`__iter__` == 0) and must probe candidate
    # IDs in O(N) rather than scanning from 0, while preserving literal args and retained choices.
    iter_calls = [0]
    contains_calls = [0]
    orig_alt_iter = bl._AltTable.__iter__
    orig_alt_contains = bl._AltTable.__contains__

    def _spy_alt_iter(self):
        iter_calls[0] += 1
        return orig_alt_iter(self)

    def _spy_alt_contains(self, tok):
        contains_calls[0] += 1
        return orig_alt_contains(self, tok)

    try:
        bl._AltTable.__iter__ = _spy_alt_iter
        bl._AltTable.__contains__ = _spy_alt_contains
        probe_counts = []
        for n_rem in (32, 64, 128):
            iter_calls[0] = 0
            contains_calls[0] = 0
            rem_lines = [f"echo ${{p{k}:-a{k} b{k}}}" for k in range(n_rem)]
            rem_lines.extend(
                f"echo ${{p0:-a0 b0}} ${{r{k}:-; echo _a}}0_" for k in range(n_rem)
            )
            rem_script = "bash <<EOF\n" + "\n".join(rem_lines) + "\nEOF"
            segs_rem, unread_rem, exh_rem = ATTENDED._cd.guard_commands(rem_script)
            assert not unread_rem and not exh_rem and segs_rem
            assert ["echo", "_a0_"] in segs_rem
            assert ["echo", "a0", "b0"] in segs_rem
            assert iter_calls[0] == 0, (
                f"expected 0 _AltTable.__iter__ calls during remap for {n_rem} siblings, got {iter_calls[0]}"
            )
            probe_counts.append(contains_calls[0])
        assert probe_counts[2] <= 5 * probe_counts[0], (
            f"expected linear _AltTable.__contains__ probes across 32/64/128 siblings, got {probe_counts}"
        )
    finally:
        bl._AltTable.__iter__ = orig_alt_iter
        bl._AltTable.__contains__ = orig_alt_contains

    # Fresh-ID collision remapping on nested `_AltTable` chains (depths 1, 4, 8, 16) must
    # rely on `_next_alt_id` and perform zero probes on any `_AltTable` for fresh IDs while
    # preserving both the literal `_a0_` argument and the retained choice.
    for tbl_depth in (1, 4, 8, 16):
        tbl = bl._AltTable((("_a0_", ("_s0_", "x y")), ("_a1_", ("_s0_", "; echo _a"))))
        for d in range(1, tbl_depth):
            tbl = tbl.extend(((f"_a{d + 1}_", ("_s0_", f"v{d}")),))
        expected_fresh = f"_a{tbl_depth + 1}_"
        fresh_probes = [0]
        orig_contains_d = bl._AltTable.__contains__

        def _spy_fresh(self, tok, _orig=orig_contains_d, _target=expected_fresh, _cnt=fresh_probes):
            if tok == _target:
                _cnt[0] += 1
            return _orig(self, tok)

        try:
            bl._AltTable.__contains__ = _spy_fresh
            v_res, _exp_keys = bl._expand_syntax_src_variants(
                "echo _a0_ _a1_0_", 0, len("echo _a0_ _a1_0_"), tbl, bl._ALT_TOKEN_RE,
            )
        finally:
            bl._AltTable.__contains__ = orig_contains_d
        assert fresh_probes[0] == 0, (
            f"expected 0 inherited-table probes for fresh ID {expected_fresh} at depth {tbl_depth}, got {fresh_probes[0]}"
        )
        assert any(
            vsrc == f"echo {expected_fresh} ; echo _a0_"
            and v_alts == ((expected_fresh, ("_s0_", "x y")),)
            for vsrc, v_alts in v_res
        ), f"missing remapped variant at depth {tbl_depth}: {v_res}"

    # Variant construction with one syntax-bearing choice and increasing retained spans
    # (500 vs 4,000 = 8x input) must scale linearly across repeated medians (<< 64x quadratic).
    import statistics

    many_alts = {"_a0_": ("_s0_", "k"), "_a1_": ("_s0_", "a; echo b")}
    mr_medians = []
    for n_ret in (500, 4000):
        many_src = "echo _a1_ " + " ".join(["_a0_"] * n_ret)
        samples = []
        for _ in range(5):
            t_mr = time.process_time()            # its own work: a busy host stretched the wall clock (2026-12-16)
            v_mr, _k_mr = bl._expand_syntax_src_variants(many_src, 0, len(many_src), many_alts, bl._ALT_TOKEN_RE)
            samples.append(time.process_time() - t_mr)
            assert len(v_mr) == 2
        mr_medians.append(statistics.median(samples))
    assert mr_medians[1] < 0.5, f"expected linear variant construction for 4000 retained spans, median {mr_medians[1]:.3f}s"
    assert mr_medians[1] / max(mr_medians[0], 0.0005) < 16, (
        f"expected linear growth across 500->4000 retained spans, got medians {mr_medians}"
    )

    # Harmless literal suffix (`a0_` after `${missing:-x}`), assembled generic placeholder
    # (`_s${?:+0}_`), and nested singleton expansions emitting literal `_s0_`/`_n0_` inside
    # nested data heredocs must all succeed without false refusal.
    for benign_boundary_cmd in (
        "bash <<EOF\necho ${missing:-x}a0_\nEOF",
        "bash <<EOF\ncat <<STOP\n_s${?:+0}_\nSTOP\nEOF",
        "bash <<EOF\ncat <<STOP\n${?:+_s${?:+0}_}\nSTOP\nEOF",
        "bash <<EOF\ncat <<123\n${?:+_n${?:+0}_}\n123\nEOF",
    ):
        segs_bb, unread_bb, exh_bb = ATTENDED._cd.guard_commands(benign_boundary_cmd)
        assert not unread_bb and not exh_bb and segs_bb, (benign_boundary_cmd, unread_bb, exh_bb)
        assert not ATTENDED._scan(benign_boundary_cmd), benign_boundary_cmd
        assert not RUNNER._scan_command(benign_boundary_cmd), benign_boundary_cmd

    # Direct fail-closed overlap guard check across all four syntax contexts (unquoted,
    # single-quoted, double-quoted, and comment) when two registered tokens share an underscore.
    ov_alts = {"_a0_": ("_s0_", "x")}
    for ov_src in ("echo _a0_a0_", "echo '_a0_a0_'", 'echo "_a0_a0_"', "echo ok # _a0_a0_"):
        try:
            bl._expand_syntax_src_variants(ov_src, 0, len(ov_src), ov_alts, bl._ALT_TOKEN_RE)
        except bl._TooDeep:
            pass
        else:
            raise AssertionError(f"expected _TooDeep for overlapping registered tokens in {ov_src!r}")

    # Overflowing defaults carrying quote-closing syntax inside single-quoted, double-quoted,
    # or unquoted redirection arguments must refuse conservatively.
    for ovf_q_cmd in (
        "bash <<EOF\necho '${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}'; printf MARK #}'\nEOF",
        'bash <<EOF\necho "${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}\\"; printf MARK #}"\nEOF',
        "bash <<EOF\ncat </dev/null ${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}; printf MARK}\nEOF",
        "bash <<EOF\ncat <${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}; printf MARK}\nEOF",
    ):
        _segs_oq, _unread_oq, exh_oq = ATTENDED._cd.guard_commands(ovf_q_cmd)
        assert exh_oq, f"overflowing syntax default must refuse conservatively: {ovf_q_cmd!r}"
        assert ATTENDED._scan(ovf_q_cmd.replace("printf MARK", "git reset --hard")), ovf_q_cmd
        assert RUNNER._scan_command(ovf_q_cmd.replace("printf MARK", "git reset --hard")), ovf_q_cmd

    # Identical preceding literal heredoc bodies across distinct variant header lists reuse
    # the body cache without charging `_REREAD_LEFT`, while distinct uncached variant body
    # traversals debit `_REREAD_LEFT` beyond the enclosing script charge.
    big_pad = ("x" * 100 + "\n") * 200  # ~20.2 KB
    cached_body_cmd = (
        "bash <<EOF\n"
        "cat <<'BIG'; ${unset_x:-cat <<'A'; cat <<'B'}\n"
        f"{big_pad}"
        "BIG\n"
        "a\n"
        "A\n"
        "b\n"
        "B\n"
        "EOF"
    )
    uncached_body_cmd = (
        "bash <<EOF\n"
        "${unset_x:-cat <<'A'; cat <<'B'} <<'C'\n"
        f"{big_pad}"
        "A\n"
        "b\n"
        "B\n"
        "c\n"
        "C\n"
        "EOF"
    )
    orig_charge = bl._charge_reread
    orig_budget = bl._REREAD_BUDGET
    charges: list[int] = []

    def _spy_charge(n: int) -> None:
        charges.append(n)
        return orig_charge(n)

    try:
        bl._charge_reread = _spy_charge
        # Cached: outer `bash <<EOF` (~20.2 KB) + variant header + small A/B bodies, NEVER
        # a second ~20.2 KB charge for the shared `BIG` body in the `[BIG, A, B]` variant.
        charges.clear()
        bl._REREAD_BUDGET = 30000
        segs_cb, unread_cb, exh_cb = ATTENDED._cd.guard_commands(cached_body_cmd)
        assert not unread_cb and not exh_cb and segs_cb, (unread_cb, exh_cb)
        big_charges_cb = [c for c in charges if c >= len(big_pad)]
        assert len(big_charges_cb) == 1, f"expected BIG body to be charged once (outer only), got {big_charges_cb}"

        # Uncached: `[A, B, C]` variant scans `big_pad` from offset 0 with delimiter `A`
        # (uncached because original had only `C`), debiting `_REREAD_LEFT` by >= len(big_pad)
        # beyond the outer script charge and exhausting when budget only covers outer + half.
        charges.clear()
        bl._REREAD_BUDGET = 100000
        segs_ub_ok, unread_ub_ok, exh_ub_ok = ATTENDED._cd.guard_commands(uncached_body_cmd)
        assert not unread_ub_ok and not exh_ub_ok and segs_ub_ok, (unread_ub_ok, exh_ub_ok)
        big_charges_ub = [c for c in charges if c >= len(big_pad)]
        assert len(big_charges_ub) >= 2, f"expected uncached variant body debit >= len(big_pad), got {big_charges_ub}"
        bl._REREAD_BUDGET = big_charges_ub[0] + len(big_pad) // 2
        _segs_ub, _unread_ub, exh_ub = ATTENDED._cd.guard_commands(uncached_body_cmd)
        assert exh_ub, "distinct uncached variant body scan must exhaust reduced _REREAD_BUDGET"
    finally:
        bl._charge_reread = orig_charge
        bl._REREAD_BUDGET = orig_budget

    # Nested substitutions inside a shell-fed heredoc with a quoted default must stay linear
    # in lexer pass count (reusing recorded `subst_close`/`param_close`, never triangular).
    hd_nest_counts = []
    try:
        for depth in range(1, 7):
            passes = [0]

            def counted_hd(self, _orig=orig_lex, _passes=passes):
                _passes[0] += 1
                return _orig(self)

            bl._BashLexer.lex = counted_hd
            inner = 'echo "${unset_x:-a b}"'
            for _ in range(depth):
                inner = f'echo "\\$({inner})"'
            cmd_hn = f"bash <<EOF\n{inner}\nEOF"
            segs_hn, unread_hn, exh_hn = ATTENDED._cd.guard_commands(cmd_hn)
            assert not unread_hn and not exh_hn and segs_hn, (depth, unread_hn, exh_hn)
            hd_nest_counts.append(passes[0])
    finally:
        bl._BashLexer.lex = orig_lex
    diffs_hn = [hd_nest_counts[i + 1] - hd_nest_counts[i] for i in range(len(hd_nest_counts) - 1)]
    assert all(d == diffs_hn[0] for d in diffs_hn), (
        f"expected linear pass growth in nested heredoc substitutions, got {hd_nest_counts}"
    )

    # Variant re-lexing debits each variant's length from the shared reread budget so
    # cumulative variant bytes trigger deterministic exhaustion.
    four_mw = (
        "bash <<EOF\n"
        "echo ${unset_1:-a b} ${unset_2:-c d} ${unset_3:-e f} ${unset_4:-g h} "
        + ("z" * 4000)
        + "\nEOF"
    )
    orig_vbudget = bl._REREAD_BUDGET
    bl._REREAD_BUDGET = 25000
    try:
        _segs_vb, _unread_vb, exh_vb = ATTENDED._cd.guard_commands(four_mw)
    finally:
        bl._REREAD_BUDGET = orig_vbudget
    assert exh_vb, "cumulative variant re-lexing bytes must exhaust reduced reread budget"
    ovf_cmd_pos = "bash <<EOF\n${unset_a:-${unset_b:+1}${unset_c:+2}${unset_d:+3}${unset_e:+4}} MARK\nEOF"
    _segs_ov, _unread_ov, exh_ov = ATTENDED._cd.guard_commands(ovf_cmd_pos)
    assert exh_ov, "overflowing nested default in command position must refuse conservatively"
    assert ATTENDED._scan(ovf_cmd_pos)
    assert RUNNER._scan_command(ovf_cmd_pos)

    # Braced numeric special parameters (`${#}`, `${?}`, `${$}`) and length (`${#ref}`) carry
    # integer provenance: harmless inside an alphabetic delimiter, refused on a numeric one,
    # their unreachable defaults (`:-`) do not emit dead commands, and their always-taken `+`
    # / `:+` non-empty operands do not promote following arguments to command position.
    for num_tok in ("${#}", "${?}", "${$}", "${#ref}"):
        alpha_hd = f"bash <<EOF\ncat <<END\n{num_tok}\nEND\nEOF"
        segs_ah, unread_ah, exh_ah = ATTENDED._cd.guard_commands(alpha_hd)
        assert not unread_ah and not exh_ah and segs_ah, (num_tok, unread_ah, exh_ah)
        assert not ATTENDED._scan(alpha_hd), num_tok
        num_hd = f"bash <<EOF\ncat <<'0'\n{num_tok}\ngit reset --hard\nEOF"
        assert ATTENDED._scan(num_hd), num_tok
        assert RUNNER._scan_command(num_hd), num_tok
    for unreach_cmd, unreach_guard in (
        ("bash <<EOF\n${?:-printf} MARK\nEOF", "bash <<EOF\n${?:-git} reset --hard\nEOF"),
        ("bash <<EOF\n${$:-printf} MARK\nEOF", "bash <<EOF\n${$:-git} reset --hard\nEOF"),
        ("bash <<EOF\n${?+echo} printf MARK\nEOF", "bash <<EOF\n${?+echo} git reset --hard\nEOF"),
        ("bash <<EOF\n${$+echo} printf MARK\nEOF", "bash <<EOF\n${$+echo} git reset --hard\nEOF"),
        ("bash <<EOF\n${#+echo} printf MARK\nEOF", "bash <<EOF\n${#+echo} git reset --hard\nEOF"),
    ):
        segs_ur, unread_ur, exh_ur = ATTENDED._cd.guard_commands(unreach_cmd)
        assert not unread_ur and not exh_ur, (unreach_cmd, unread_ur, exh_ur)
        assert ["printf", "MARK"] not in segs_ur, (unreach_cmd, segs_ur)
        assert not ATTENDED._scan(unreach_guard), unreach_guard
        assert not RUNNER._scan_command(unreach_guard), unreach_guard

    for def_ok in (
        "bash <<EOF\n${unset_cmd:-echo} ok\nEOF",
        "bash <<EOF\n${unset_wrapper:-} echo ok\nEOF",
        "bash <<EOF\n${unset_a:-${unset_b:-}} echo ok\nEOF",
        "bash <<EOF\n${unset_a:+nonempty} echo ok\nEOF",
        "bash <<EOF\n${unset_log:-echo} git reset --hard\nEOF",
        "logger=echo\nbash <<EOF\n${logger:?} git reset --hard\nEOF",
        "bash <<EOF\n${#ref} git reset --hard\nEOF",
        "bash <<EOF\n${#} git reset --hard\nEOF",
        "bash <<EOF\n${?} git reset --hard\nEOF",
        "bash <<EOF\n${$} git reset --hard\nEOF",
    ):
        assert not ATTENDED._scan(def_ok), def_ok
        assert not RUNNER._scan_command(def_ok), def_ok

    # Nonterminating controls: provably nonmatching arithmetic (`foo$((1))` / `foo$[1+0]` vs
    # delimiter `1`), escaped outer parameter (`\$END` vs `'END'`), adjacent integer
    # placeholders with a nonmatching suffix, and long delimiters whose suffix cannot fit at
    # any surviving position stay inert data in Bash and finish cheaply under normal budget.
    nonmatch_delim = "1" * 40 + "Y"
    nonmatch_line = "$((1))" * 40 + "X"
    long_alpha_delim = "A" * 1500
    long_digit_delim = "1" * 1500
    t_dp0 = time.monotonic()
    for nonterm_benign, nonterm_stdout, nonterm_data in (
        (
            "bash <<EOF\ncat <<'1'\nfoo$((1))\nprintf MARK\n1\nEOF",
            "foo1\nprintf MARK\n",
            "bash <<EOF\ncat <<'1'\nfoo$((1))\ngit reset --hard\n1\nEOF",
        ),
        (
            "bash <<EOF\ncat <<'1'\nfoo$[1+0]\nprintf MARK\n1\nEOF",
            "foo1\nprintf MARK\n",
            "bash <<EOF\ncat <<'1'\nfoo$[1+0]\ngit reset --hard\n1\nEOF",
        ),
        (
            "END=END\nbash <<EOF\ncat <<'END'\n\\$END\nprintf MARK\nEND\nEOF",
            "$END\nprintf MARK\n",
            "END=END\nbash <<EOF\ncat <<'END'\n\\$END\ngit reset --hard\nEND\nEOF",
        ),
        (
            f"bash <<EOF\ncat <<'{nonmatch_delim}'\n{nonmatch_line}\nprintf MARK\n{nonmatch_delim}\nEOF",
            "1" * 40 + "X\nprintf MARK\n",
            f"bash <<EOF\ncat <<'{nonmatch_delim}'\n{nonmatch_line}\ngit reset --hard\n{nonmatch_delim}\nEOF",
        ),
        (
            f"bash <<EOF\ncat <<'{long_alpha_delim}'\n$((1)){long_alpha_delim}\nprintf MARK\n{long_alpha_delim}\nEOF",
            f"1{long_alpha_delim}\nprintf MARK\n",
            f"bash <<EOF\ncat <<'{long_alpha_delim}'\n$((1)){long_alpha_delim}\ngit reset --hard\n{long_alpha_delim}\nEOF",
        ),
        (
            f"bash <<EOF\ncat <<'{long_digit_delim}'\n$((1)){long_alpha_delim}\nprintf MARK\n{long_digit_delim}\nEOF",
            f"1{long_alpha_delim}\nprintf MARK\n",
            f"bash <<EOF\ncat <<'{long_digit_delim}'\n$((1)){long_alpha_delim}\ngit reset --hard\n{long_digit_delim}\nEOF",
        ),
    ):
        r_nt = subprocess.run(["bash", "-c", nonterm_benign], capture_output=True, text=True, check=True)
        assert r_nt.stdout == nonterm_stdout, (nonterm_benign, r_nt.stdout, nonterm_stdout)
        segs_nt, unread_nt, exh_nt = ATTENDED._cd.guard_commands(nonterm_benign)
        assert not unread_nt and not exh_nt, (nonterm_benign, unread_nt, exh_nt)
        assert ["printf", "MARK"] not in segs_nt, (nonterm_benign, segs_nt)
        assert not ATTENDED._scan(nonterm_data), nonterm_data
        assert not RUNNER._scan_command(nonterm_data), nonterm_data
    assert time.monotonic() - t_dp0 < 5.0, "bounded delimiter matcher took too long"

    # Repeated nonmatching delimiter-match lines debit the shared reread budget so work
    # accumulates across lines and exhausts deterministically under a reduced budget.
    repeated_dp = (
        f"bash <<EOF\ncat <<'{nonmatch_delim}'\n"
        + (nonmatch_line + "\n") * 20
        + f"{nonmatch_delim}\nEOF"
    )
    orig_budget = bl._REREAD_BUDGET
    bl._REREAD_BUDGET = 20000
    try:
        _segs_rp, _unread_rp, exh_rp = ATTENDED._cd.guard_commands(repeated_dp)
    finally:
        bl._REREAD_BUDGET = orig_budget
    assert exh_rp, "repeated delimiter-match lines must exhaust reduced reread budget"

    # A long nondigit suffix after a leading digit must not scan unreachable delimiter bytes
    # across 1,000 short arithmetic data lines under the normal budget.
    digit_alpha_delim = "1" + ("A" * 2047)
    many_arith_lines = (
        f"bash <<EOF\ncat <<'{digit_alpha_delim}'\n"
        + ("$((1))\n" * 1000)
        + f"{digit_alpha_delim}\nEOF"
    )
    segs_da, unread_da, exh_da = ATTENDED._cd.guard_commands(many_arith_lines)
    assert not unread_da and not exh_da and segs_da, (unread_da, exh_da)
    assert not ATTENDED._scan(many_arith_lines)
    assert not RUNNER._scan_command(many_arith_lines)

    # Nested arithmetic (`$(( $(...) ))`) and extglob (`@("$($( ... ))")`) wrappers must
    # propagate already-charged child spans so a 40 KB body wrapped 5 deep debits ~40 KB
    # total (not 5x = 200 KB). Instrument `_charge_reread` directly because `guard_commands`
    # restores `_REREAD_LEFT` on exit.
    orig_charge = bl._charge_reread
    for wrap_label, wrap_tmpl in (
        ("arith", "echo $(( $({body}) ))"),
        ("extglob", 'echo @("$({body})")'),
    ):
        nested_body = "echo " + ("x" * 40000)
        for _ in range(5):
            nested_body = wrap_tmpl.format(body=nested_body)
        charges: list[int] = []

        def _rec_charge(n_bytes: int, _orig=orig_charge, _charges=charges):
            _charges.append(n_bytes)
            return _orig(n_bytes)

        bl._charge_reread = _rec_charge
        try:
            segs_nw, unread_nw, exh_nw = ATTENDED._cd.guard_commands(nested_body)
        finally:
            bl._charge_reread = orig_charge
        debited = sum(charges)
        assert not unread_nw and not exh_nw and segs_nw, (wrap_label, unread_nw, exh_nw)
        assert 40000 <= debited < len(nested_body) + 1024, (
            f"{wrap_label} unexpected debit: debited={debited} vs len={len(nested_body)}"
        )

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
        "executed = []\n"
        "def _audit(ev, args):\n"
        "    if ev == 'exec' and args:\n"
        "        fn = getattr(args[0], 'co_filename', '')\n"
        "        if fn:\n"
        "            executed.append(fn)\n"
        "sys.addaudithook(_audit)\n"
        "t0 = time.monotonic()\n"
        f"sys.path.insert(0, {hooks_dir!r})\n"
        "import runner_bash_guard as rbg, attended_repair_guard as arg\n"
        "assert not rbg._scan_command('ls')\n"
        "assert not arg._scan('ls')\n"
        "ms = (time.monotonic() - t0) * 1000.0\n"
        "assert 'section_commit_gate' not in sys.modules\n"
        "assert '_impossible_os_section_commit_gate' not in sys.modules\n"
        "assert '_bash_lexer' in sys.modules\n"
        "assert not any(f.endswith('section_commit_gate.py') for f in executed), executed\n"
        "assert any(f.endswith('_bash_lexer.py') for f in executed), executed\n"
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


def test_chunk_scanned_words_and_quotes_preserve_boundaries_and_speed():
    """Chunk-scanning plain unquoted and double-quoted runs in `_BashLexer.lex()`
    preserves slice/quote/extglob/comment/descriptor boundaries and keeps both
    plain-literal and escape-heavy 420 KB arguments fast through `guard_commands`."""
    import time

    bl = ATTENDED._cd._load_bash_lexer()

    # Complete double-quoted word with plain text, $var, escapes, and substitution.
    dq_cmd = 'echo "abc" "$var" "a\\"b\\\\c" "x$(echo hi)y"'
    lx = bl._BashLexer(dq_cmd)
    assert lx.lex() is True
    assert lx.toks == ["echo", "abc", "$var", 'a"b\\c', "x$(echo hi)y"]
    dq_segs, dq_unread, dq_exh = ATTENDED._cd.guard_commands(dq_cmd)
    assert not dq_unread and not dq_exh
    assert ["echo", "abc", "$var", 'a"b\\c', "x$(echo hi)y"] in dq_segs
    assert ["echo", "hi"] in dq_segs

    # Slice ending right after plain quoted text before the closing quote must fail
    # (both short and long, so the fast-path `s.find('"', k, n)` respects `end=n`).
    for src_q, cut in (
        ('echo "abc"', len('echo "abc')),
        ('echo "abcdefghijkl"', len('echo "abcdefghijkl')),
    ):
        lx_q_cut = bl._BashLexer(src_q, end=cut)
        assert lx_q_cut.lex() is False

    # Slice ending right after a trailing backslash inside double quotes must fail.
    lx_q_esc = bl._BashLexer('echo "abc\\"', end=len('echo "abc\\'))
    assert lx_q_esc.lex() is False

    # Slice ending mid-word on an unquoted plain run stops at `end`, never past it.
    lx_u_cut = bl._BashLexer("echo abcdefghijkl", end=len("echo abcdefghij"))
    assert lx_u_cut.lex() is True
    assert lx_u_cut.toks == ["echo", "abcdefghij"]

    # Mid-word `#` stays part of the word; standalone `#` starts a comment.
    lx_hash = bl._BashLexer("echo a#b # trailing comment")
    assert lx_hash.lex() is True
    assert lx_hash.toks == ["echo", "a#b"]

    # Descriptors (`2>`, `{fd}>`) and extglob (`@(...)`) still dispatch identically.
    lx_desc = bl._BashLexer("echo hi 2>out {fd}>err")
    assert lx_desc.lex() is True
    assert lx_desc.toks == ["echo", "hi"]
    assert ATTENDED._scan("echo @(a|$(git reset --hard))")

    # Deterministic match-count and fast-path checks through guard_commands:
    # - A plain double-quoted 2 MB literal hits the zero-alloc `str.find` fast path
    #   (0 `_DQUOTE_SUBST_RE.search` calls, < 50 ms CPU).
    # - Ordinary `$var` references (`"$v/" + 2 MB` and repeated `"$v/" * 666666`) also
    #   stay on the fast path via `_DQUOTE_SUBST_RE.search` (1 call, < 50 ms CPU), while
    #   actual substitution openers (`$(`, `${`, `$[`) still fall through to `_subst`.
    # - Escape-heavy 420 KB quoted runs across lengths 1, 2, 3, 8, 9, 10, 63, 64, 65
    #   fall straight into the unmodified scalar loop with 0 regex calls.
    # - Truncated slices inside long runs respect `end=n` (verified via recorded `last_end`
    #   on unquoted `_PLAIN_WORD_RE.match` and `False` on unclosed quoted slices).
    class _CountRegex:
        def __init__(self, pat):
            self._pat = pat
            self.calls = 0
            self.last_end = None

        def match(self, s, pos=0, endpos=None):
            self.calls += 1
            m = self._pat.match(s, pos, len(s) if endpos is None else endpos)
            self.last_end = m.end() if m is not None else None
            return m

        def search(self, s, pos=0, endpos=None):
            self.calls += 1
            m = self._pat.search(s, pos, len(s) if endpos is None else endpos)
            self.last_end = m.end() if m is not None else None
            return m

    orig_subst_re = bl._DQUOTE_SUBST_RE
    orig_unq_re = bl._PLAIN_WORD_RE
    try:
        subst_counter = _CountRegex(orig_subst_re)
        bl._DQUOTE_SUBST_RE = subst_counter

        plain_2m = 'echo "' + ("x" * 2000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(plain_2m)
        plain_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", "x" * 2000000]]
        assert subst_counter.calls == 0, f"plain quoted literal should not call subst regex, got {subst_counter.calls}"
        assert plain_dt < 0.05, f"2 MB plain double-quoted arg took {plain_dt:.3f}s"

        mixed_2m = 'echo "$v/' + ("x" * 2000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(mixed_2m)
        mixed_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", "$v/" + ("x" * 2000000)]]
        assert subst_counter.calls == 1, f"expected 1 subst-probe call for $v/ + 2 MB, got {subst_counter.calls}"
        assert mixed_dt < 0.05, f"2 MB $v/ quoted arg took {mixed_dt:.3f}s"

        subst_counter.calls = 0
        rep_var_2m = 'echo "' + ("$v/" * 666666) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(rep_var_2m)
        rep_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", "$v/" * 666666]]
        assert subst_counter.calls == 1, f"expected 1 subst-probe call for repeated $v/, got {subst_counter.calls}"
        assert rep_dt < 0.05, f"2 MB repeated $v/ quoted arg took {rep_dt:.3f}s"

        # Actual substitution openers alongside ordinary `$v` still fall back to `_subst`,
        # then chunk mode resumes on the `/$w` tail (2 subst-probe calls total).
        subst_counter.calls = 0
        real_subst_cmd = 'echo "$v/$(echo hi)/$w"'
        cmds, unread, _ = ATTENDED._cd.guard_commands(real_subst_cmd)
        assert unread == "" and ["echo", "$v/$(echo hi)/$w"] in cmds and ["echo", "hi"] in cmds
        assert subst_counter.calls == 2

        # 2 MB literal prefix followed by a trailing escape or substitution must preserve
        # the prefix as one chunk instead of pushing all 2M chars through the scalar loop.
        prefix_esc_2m = 'echo "' + ("x" * 2000000) + '\\""'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(prefix_esc_2m)
        pe_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", ("x" * 2000000) + '"']]
        assert pe_dt < 0.05, f"2 MB literal prefix + trailing escape took {pe_dt:.3f}s"

        prefix_sub_2m = 'echo "' + ("x" * 2000000) + '$(echo ok)"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(prefix_sub_2m)
        ps_dt = time.process_time() - t0
        assert unread == "" and ["echo", ("x" * 2000000) + "$(echo ok)"] in cmds and ["echo", "ok"] in cmds
        assert ps_dt < 0.05, f"2 MB literal prefix + trailing subst took {ps_dt:.3f}s"

        # Leading escape, leading substitution, or dense escapes followed by a 2 MB
        # literal suffix must resume chunk scanning instead of falling back to scalar.
        suffix_esc_2m = 'echo "\\"' + ("x" * 2000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(suffix_esc_2m)
        se_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", '"' + ("x" * 2000000)]]
        assert se_dt < 0.05, f"leading escape + 2 MB literal suffix took {se_dt:.3f}s"

        suffix_sub_2m = 'echo "$(echo ok)' + ("x" * 2000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(suffix_sub_2m)
        ss_dt = time.process_time() - t0
        assert unread == "" and ["echo", "$(echo ok)" + ("x" * 2000000)] in cmds and ["echo", "ok"] in cmds
        assert ss_dt < 0.05, f"leading subst + 2 MB literal suffix took {ss_dt:.3f}s"

        dense_then_2m = 'echo "' + ('x\\"' * 1000) + ("x" * 2000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(dense_then_2m)
        dt_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", ('x"' * 1000) + ("x" * 2000000)]]
        assert dt_dt < 0.05, f"dense escapes + 2 MB literal suffix took {dt_dt:.3f}s"

        # Leading escape + 6 plain chars + ordinary `$var` or consecutive `$$` at the promotion
        # boundary + 2 MB tail must still promote back to chunk mode instead of stranding in scalar.
        promo_var_2m = 'echo "\\"xxxxxx$var' + ("x" * 2000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(promo_var_2m)
        pv_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", '"xxxxxx$var' + ("x" * 2000000)]]
        assert pv_dt < 0.05, f"leading escape + 6 chars + $var + 2 MB tail took {pv_dt:.3f}s"

        promo_dol_2m = 'echo "\\"xxxxxx' + ("$$" * 1000000) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(promo_dol_2m)
        pd_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", '"xxxxxx' + ("$$" * 1000000)]]
        assert pd_dt < 0.05, f"leading escape + 6 chars + 2 MB $$ tail took {pd_dt:.3f}s"

        # Repeated non-quote escapes (`xxxxxx\\`) must scale linearly (cached delimiter positions,
        # never re-scanning to the final quote on every 8-byte step).
        bs6_420k = 'echo "' + ("xxxxxx\\\\" * 52500) + '"'
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(bs6_420k)
        bs6_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", "xxxxxx\\" * 52500]]
        assert bs6_dt < 0.15, f"420 KB xxxxxx\\\\ scaling took {bs6_dt:.3f}s (expected linear < 0.15s)"

        # Truncated quoted slice ending inside a long run of `x` (before closing `"`) returns False.
        quoted_mid = 'echo "$v/' + ("x" * 100) + '"'
        assert bl._BashLexer(quoted_mid, end=len('echo "$v/') + 40).lex() is False

        for run_len in (1, 2, 3, 8, 9, 10, 63, 64, 65):
            subst_counter.calls = 0
            reps = 420000 // (run_len + 2)
            seg = ("x" * run_len) + '\\"'
            esc_cmd = 'echo "' + (seg * reps) + '"'
            t0 = time.process_time()
            cmds, unread, _ = ATTENDED._cd.guard_commands(esc_cmd)
            esc_dt = time.process_time() - t0
            assert unread == "" and cmds == [["echo", (("x" * run_len) + '"') * reps]]
            assert subst_counter.calls == 0, f"{run_len}-char 420 KB escape run called subst regex {subst_counter.calls} times"
            assert esc_dt < 1.0, f"{run_len}-char 420 KB escape-heavy arg took {esc_dt:.3f}s"

        unq_counter = _CountRegex(orig_unq_re)
        bl._PLAIN_WORD_RE = unq_counter
        unq_200k = "echo " + ("x" * 200000)
        t0 = time.process_time()
        cmds, unread, _ = ATTENDED._cd.guard_commands(unq_200k)
        unq_dt = time.process_time() - t0
        assert unread == "" and cmds == [["echo", "x" * 200000]]
        assert unq_counter.calls == 2, f"expected 2 matches (echo + 200 KB word), got {unq_counter.calls}"
        assert unq_dt < 0.5, f"200 KB unquoted arg took {unq_dt:.3f}s"

        # Truncated unquoted slice ending inside a long run of `x` must stop at exact `end`.
        unq_counter.calls = 0
        unq_mid = "echo " + ("x" * 100)
        cut = len("echo ") + 40
        lx_unq_mid = bl._BashLexer(unq_mid, end=cut)
        assert lx_unq_mid.lex() is True
        assert lx_unq_mid.toks == ["echo", "x" * 40]
        assert unq_counter.calls == 2 and unq_counter.last_end == cut
    finally:
        bl._DQUOTE_SUBST_RE = orig_subst_re
        bl._PLAIN_WORD_RE = orig_unq_re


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
    test_chunk_scanned_words_and_quotes_preserve_boundaries_and_speed()
    print("PASS: guards see through shell grammar")
