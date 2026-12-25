#!/usr/bin/env bash
# scripts/codex-dispatch.sh -- canonical Codex dispatch wrapper.
#
# Owner: 00-infrastructure/TODO-08-automation-hardening (prompt argument
# escaping doctrine section). Companion to scripts/lint.sh Check 12 which
# is the LOAD-BEARING safety: it scans source text BEFORE the shell parses
# anything. This wrapper is a convenience layer that:
#   1. Enforces a single argv contract (argc == 1) so multi-argv misuse
#      where the caller forgot to single-quote the full prompt fails
#      loud rather than silently dropping the TODO path / body.
#   2. Adds defense-in-depth: emits ADVICE on argv[1] containing literal
#      $( or ${ tokens (could be intentional in single-quotes; could be
#      residual post-expansion). Does not block.
#   3. Provides a stable hook-recognized invocation shape so
#      .claude/hooks/_review_kind.py and codex_review_completed.py can
#      attribute the dispatch to the (todo_path, review-kind) pair.
#
# Usage:
#
#   RECOMMENDED: heredoc + variable -- safe for any prompt body, including
#   contractions ("doesn't", "wrapper's"), C literals ('\0'), backticks,
#   and parentheses. The single-quoted heredoc terminator prevents bash
#   from expanding $(...), ${...}, or backticks inside the body, and the
#   variable expansion preserves whitespace as one argv:
#
#     PROMPT=$(cat <<'EOF'
#     [review-kind: adversarial] todo/01-boot-platform/TODO-01-...md §N
#
#     <multi-line prompt body, free to use apostrophes, parens, C tokens>
#     EOF
#     )
#     bash scripts/codex-dispatch.sh "$PROMPT"
#
#   ACCEPTABLE for short, apostrophe-free prompts: inline single-quote.
#   Will FAIL when the body contains a literal apostrophe (collapses the
#   outer quote) or a backtick (becomes command substitution if any
#   intermediate layer evaluates it):
#
#     bash scripts/codex-dispatch.sh '[review-kind: adversarial] <todo-path> <body>'
#
# Exit codes:
#   0  -- prompt validated; node exec replaces this process; node's exit
#         code is what the parent shell sees.
#   1  -- argc != 1 (multi-argv misuse).
#   *  -- whatever node exits with (when exec succeeded).

set -u
# This script never waits on its caller. Its stderr goes through a relay it does not wait for: every line it
# writes there is short (far under a pipe's 64 KiB), so a caller that keeps stderr open without reading can stall
# only the relay, never the review, its receipt or its .done (performance review, 2026-11-23). The relay ends at
# its own bound. The review's own output reaches stdout the same way (run_companion).
# A caller that closes its stderr ends only the delivery: the relay ignores SIGPIPE and drains the rest into
# /dev/null, so a later diagnostic never kills this script (the first cat is bounded past the longest pass).
# Its own stdout is /dev/null: holding the caller's stdout open would keep a caller waiting for EOF after this
# script exited.
exec 2> >(exec >/dev/null; trap '' PIPE; timeout -k 1 2400 cat >&2; exec cat >/dev/null)

if [ "$#" -ne 1 ]; then
    cat >&2 <<EOF
[codex-dispatch] BLOCK -- expected exactly 1 argv (the prompt body), got $#.

The wrapper requires the FULL prompt as one argv. RECOMMENDED shape
(safe for any body, including apostrophes / backticks / parens):

  PROMPT=\$(cat <<'INNER'
  [review-kind: <kind>] <todo-path> <body>
  INNER
  )
  bash scripts/codex-dispatch.sh "\$PROMPT"

Inline single-quoted form works ONLY if the body has no apostrophes or
backticks:

  bash scripts/codex-dispatch.sh '[review-kind: <kind>] <todo-path> <body>'

If you wrote the prompt unquoted or with multiple separate quoted
arguments, bash split it on whitespace and only the first word reached
the wrapper. The TODO path + body would be silently dropped, the
dispatch would land without the attribution markers, and the
section-commit gate would block the next commit citing "no per-kind
stamp".

The escaping discipline is enforced at lint time (scripts/lint.sh
Check 12) so source-text examples cannot drift away from a safe form.
EOF
    exit 1
fi

PROMPT="$1"
# The receipt's prompt hash is of the CALLER's prompt, taken before any lens,
# debt or repair text is appended: the recorder matches the receipt to the call
# by hashing the argument it saw on the command line.
CALLER_PROMPT_SHA="$(printf '%s' "$PROMPT" | sha256sum | cut -d' ' -f1)"
CALLER_PROMPT="$PROMPT"

# Defense-in-depth ADVICE only -- the shell already evaluated anything
# the caller wrote unquoted. Both intentional ($( in single-quoted text)
# and residual (post-expansion result happened to contain $) cases land
# here legitimately. Real anti-substitution discipline is single-quoting
# at the source + lint Check 12 catching authoring errors.
case "$PROMPT" in
    *'$('*|*'${'*)
        echo "[codex-dispatch] ADVICE -- prompt contains literal '\$(' or '\${' tokens." >&2
        echo "[codex-dispatch]   If you intended substitution, this dispatch ran AFTER" >&2
        echo "[codex-dispatch]   bash already evaluated it (so the substituted value is" >&2
        echo "[codex-dispatch]   in the prompt now). If you intended literal text, you" >&2
        echo "[codex-dispatch]   correctly single-quoted -- ignore this advice." >&2
        ;;
esac

SELF_NAME="codex-dispatch"
# The prompt is passed after `--`. Given ONE argument, codex-companion.mjs re-splits
# it on whitespace (normalizeArgv -> lib/args.mjs splitRawArgumentString) and reads
# any word starting with `-` as its own option: `--base /` killed a review,
# `--scope and` ran one against the wrong scope, and on 2026-11-12 `git -C after`
# became --cwd after and every pass died "git is not installed". After `--` the
# prompt is one positional, kept exactly as written.

# Hook attribution: the wrapper invocation IS the canonical shape that
# .claude/hooks/_review_kind.py recognizes. The hook scans for either
# `codex-companion.mjs adversarial-review` (legacy direct shape) OR
# `codex-dispatch.sh` (this wrapper). exec replaces this process with
# node so the dispatched output streams directly to the parent shell.
export CODEX_REVIEWER_DISPATCH=1
# Stored objects only, for every git read this pass starts (the reviewer's included): a replacement ref would
# show other bytes than the commit the receipt names and a push sends.
export GIT_NO_REPLACE_OBJECTS=1

# Retain the transcript and register the leg (v17 close-out, 2026-08-29). Two
# live failures had one cause -- this wrapper streamed to stdout and kept
# NOTHING: (1) three post-ship legs piped through `tail -2` lost their entire
# review bodies with no artifact to recover them from (~11 minutes re-dispatched);
# (2) `review-envelope.py --section N` reads the BROKER's manifest, never saw
# the legs dispatched through here, and served a STALE wave from an earlier
# round as `all_clean: true`. So this path now tees to the same reviews
# directory the broker uses and appends the same manifest shape, and the two
# dispatch routes can no longer disagree about what happened.
# The vendored companion (tools/vendor/codex-companion/PATCHES.md): the upstream plugin with --effort on
# adversarial-review, so the pin's effort reaches the reviewer.
VENDORED_COMPANION="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/tools/vendor/codex-companion/scripts/codex-companion.mjs"
COMPANION="${CODEX_COMPANION_PATH:-$VENDORED_COMPANION}"
REVIEWS_DIR="${CODEX_REVIEWS_DIR:-.claude/overnight/reviews}"
# Prompt parsing shared by the three dispatchers, in memory (no pipeline).
# shellcheck source=scripts/lib/review-prompt.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/review-prompt.sh"
FIRST_LINE="$(review_prompt_first_line "$PROMPT")"
KIND="direct"
if [[ "$FIRST_LINE" =~ ^\[review-kind:[[:space:]]*([a-zA-Z-]+)\] ]]; then
    KIND="${BASH_REMATCH[1],,}"
fi
TODO_PATH="$(review_prompt_todo_path "$FIRST_LINE")"
if [ -n "$TODO_PATH" ] && ! review_prompt_todo_is_canonical "$TODO_PATH"; then
    echo "[$SELF_NAME] BLOCK -- TODO path '$TODO_PATH' is not in canonical repo-relative form (expected todo/<domain>/<file>.md with no ., .., //, or trailing slash)" >&2
    exit 2
fi
SECTION="$(review_prompt_section_of "$FIRST_LINE" "$TODO_PATH")"
# A pass of the reviewer pin (.conclave/reviewers.toml): the pin must hold and
# Codex must be configured for its model, the pass's lenses are appended with
# the verdict line each one owes, and below the returned review is checked for
# those lines. A lens with no verdict is an incomplete pass, never a clean one
# (the combined prompt was split in April 2026 because one angle was read and
# the rest skimmed). REVIEW_BASE names the commit the section started from;
# its changed files decide the conditional lenses.
#
# The review recorder reads the marker more loosely than the line above does
# (leading space, `review_kind`, any case, anywhere on the first line). A marker
# only it would read names a kind this wrapper never saw: the pass would be
# credited with no pin check and no lens check. So the marker is written one
# way, once, at the start of the first line, or the dispatch is refused.
MARKERS="$(printf '%s\n' "$FIRST_LINE" | grep -oiE '\[[[:space:]]*review[-_ ]kind[[:space:]]*:' | wc -l)"
if [ "$MARKERS" -gt 1 ] || { [ "$MARKERS" = "1" ] && [ "$KIND" = "direct" ]; }; then
    echo "[$SELF_NAME] BLOCK -- write the marker once, as the first thing on the first line: [review-kind: <kind>]" >&2
    exit 2
fi
EFFORT=""; TIER=""; EFFORT_NOTE=""; SCHEDULE=""; PASS_DATA=""; PASS_LIMIT_SECS=1800; DRAIN_SECS=5
PASS_SUPERVISOR=""; PASS_TAIL=""
# Each pass runs the companion with its own plugin data, so no two passes share its job state (an unlocked
# read-modify-write: concurrent passes deleted each other's job records) or its broker, and under
# review_runtime_limit.py, the child subreaper the broker path uses: every process the pass starts (the detached
# broker and its app-server included) is ended and reaped by it, through pidfds of proven members, within the
# pass's limit. The directory is removed after.
LIMITER="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/overnight/review_runtime_limit.py"
end_companion_pass() {
    # A dispatcher ended early (TERM, INT and HUP run the EXIT trap below) takes its pass down with it: the
    # supervisor ends every process of the pass on TERM, and its directory goes once it has (or 3 s on).
    local waited=0
    if [ -n "${PASS_SUPERVISOR:-}" ]; then
        kill -TERM "$PASS_SUPERVISOR" 2>/dev/null
        while running "$PASS_SUPERVISOR" && [ "$waited" -lt 30 ]; do sleep 0.1; waited=$(( waited + 1 )); done
        PASS_SUPERVISOR=""
    fi
    [ -z "${PASS_TAIL:-}" ] || kill -KILL "$PASS_TAIL" 2>/dev/null
    [ -n "$PASS_DATA" ] || return 0
    # The supervisor's teardown has a time limit: on a crowded host a killed process of the pass is still ending
    # when it returns, and a file it makes here fails the removal. So it is tried until the folder is gone (5 s).
    waited=0
    while ! rm -rf -- "$PASS_DATA" 2>/dev/null && [ "$waited" -lt 50 ]; do sleep 0.1; waited=$(( waited + 1 )); done
    [ ! -e "$PASS_DATA" ] || echo "[$SELF_NAME] could not remove $PASS_DATA; a later pass sweeps it" >&2
    PASS_DATA=""
}
# Whether a child of this shell is still running: an exited one stays a zombie until it is waited for, and
# kill -0 succeeds on a zombie.
unlocked() {
    # Runs "$@" without this dispatcher's section lock descriptors: a child left alive after the receipt (a
    # tail in uninterruptible I/O on the caller's file, which is signalled and never waited for) must not hold
    # the lock that a handoff or an import of the section then takes (performance pass of section 91).
    [ -z "${RUNFD:-}" ] || exec {RUNFD}>&-
    exec "$@"
}

running() {
    local stat
    stat="$(cat "/proc/$1/stat" 2>/dev/null)" || return 1
    stat="${stat##*) }"
    [ "${stat:0:1}" != "Z" ]
}
# A line for the caller once the review has run: to the transcript (when there is one), then to stderr within a
# bound, so a caller that stopped reading cannot hold the receipt and the .done publication behind a full pipe.
say() {
    [ -z "${LOG_RW:-}" ] || printf '%s\n' "$1" >> "$LOG_RW"
    timeout -k 1 5 bash -c 'printf "%s\n" "$1" >&3' _ "$1" 3>&2 2>/dev/null || true
}
# Review findings are filed in the roadmap, never left in a transcript (operator, 2026-12-02): a pass refused at the
# cap files the last passes' open P1/P2 as a Spawned-by follow-up section, and a plan, completion or reconciliation
# pass files what it found missing as items (scripts/review_spawn.py). A failure to file is reported, never fatal:
# the stamp gate still refuses a stamp whose findings are not filed.
SPAWN_TOOL="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_spawn.py"
file_findings() {
    local out
    out="$(timeout -k 5 150 python3 "$SPAWN_TOOL" "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" "$@" 2>&1)" \
        || { say "[$SELF_NAME] $out"; say "[$SELF_NAME] the findings were not all filed in $TODO_PATH: file them by hand before the stamp"; return 0; }
    [ -z "$out" ] || say "[$SELF_NAME] $out"
}
# Pass directories (allocation and the sweep of dead owners') come from one helper the broker shares.
PASS_DIR_LIB="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/pass-dir.sh"
# shellcheck source=scripts/lib/pass-dir.sh
. "$PASS_DIR_LIB"
# One cleanup for every route, installed before any pass starts: the paths files of a pinned pass and the pass
# itself (its supervisor and tail, its directory). A signal runs it too (bash skips the EXIT trap on an untrapped
# TERM), so a dispatcher stopped mid-pass never leaves its reviewer running.
cleanup() {
    local exit_rc=$?
    [ -z "${PATHS_FILE:-}" ] || rm -f -- "$PATHS_FILE" "$PATHS_FILE.untracked" "$PATHS_FILE.highest" "$PATHS_FILE.scoped" "$PATHS_FILE.effort-err"
    end_companion_pass
    # A broker-launched pass refused before its review (exit 2, no receipt written) records that refusal under
    # the broker's job id, so the row the broker registered at launch never stands as this kind's newest pass
    # and shadows an earlier clean one (review of section 78: every retry on that candidate was then refused).
    if [ "$exit_rc" = "2" ] && [ "${RECEIPT_WRITTEN:-0}" = "0" ] && [ -n "${CODEX_BROKER_JOB:-}" ] \
            && [ -n "${KIND:-}" ] && [ -n "${TODO_PATH:-}" ] && [ -n "${REVIEWS_DIR:-}" ]; then
        python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/overnight/manifest-line.py" --append "$REVIEWS_DIR/manifest.jsonl" \
            "int:ts=$(date +%s)" "kind=$KIND" "todo=$TODO_PATH" "opt:int:section=${SECTION:-}" \
            "jobId=$CODEX_BROKER_JOB" "route=codex-dispatch.sh" "bool:refused=true" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT
trap 'exit 143' TERM
trap 'exit 130' INT
trap 'exit 129' HUP
# The one way a pass runs the companion (the logged path and the unlogged fallback alike): its own data
# directory under $1 (CLAUDE_PLUGIN_DATA and TMPDIR, no inherited broker endpoint), the prompt handed over in a
# file there (an environment entry has a smaller exec limit than the one argument it becomes), everything under
# review_runtime_limit.py within the pass's limit, and the transcript writer bounded just past it, so neither a
# companion that never finishes nor a caller that stopped reading holds the pass. Its output is appended to $2
# (a descriptor path) and passed to stdout. Sets rc.
run_companion() {
    local secs="${CODEX_REVIEW_MAX_SECS:-$PASS_LIMIT_SECS}"
    if ! [[ "$secs" =~ ^[1-9][0-9]{0,8}$ ]]; then
        say "[$SELF_NAME] BLOCK -- CODEX_REVIEW_MAX_SECS must be a whole number of seconds"; rc=2; return
    fi
    if ! PASS_DATA="$(new_pass_dir "$1")" || ! printf '%s' "$PROMPT" > "$PASS_DATA/prompt"; then
        say "[$SELF_NAME] BLOCK -- no private companion data directory could be made for this pass under $1"
        rc=2; return
    fi
    # The transcript never waits on the caller: the companion writes straight to it, and the caller's copy is a
    # tail of it in the background, so a caller that stopped reading stdout stalls only that tail (a tee had
    # blocked the companion's own output, and with it the pass, for the whole limit). The tail ends a moment after
    # the supervisor does, or DRAIN_SECS later is stopped, leaving only the caller's copy short.
    local log="${2:-$PASS_DATA/out}" start waited=0
    : >> "$log"
    start="$(stat -L -c %s -- "$log" 2>/dev/null || echo 0)"
    # Under a broker job that holds CODEX_REVIEW_MAX_SECS, that job's supervisor owns the deadline: a second limit
    # of the same length here ends its command a grace early and cut passes the job allows. This one then only
    # reaps. Every other pass (foreground, or a broker job with no limit) keeps its own, the default included.
    local deadline=("$secs")
    if [ -n "${CODEX_BROKER_JOB:-}" ] && [ -n "${CODEX_REVIEW_MAX_SECS:-}" ]; then
        deadline=(--no-deadline)
    fi
    unlocked env PASS_COMPANION="$COMPANION" PASS_EFFORT="$EFFORT" PASS_DIR="$PASS_DATA" \
        PASS_FALLBACK="${REFUSALS:+$(dirname "$LIMITER")/review_fallback.py}" \
        python3 "$LIMITER" "${deadline[@]}" '[ -z "$PASS_FALLBACK" ] || exec python3 "$PASS_FALLBACK" "$PASS_DIR/prompt"
            p="$(cat -- "$PASS_DIR/prompt" && printf x)" || exit 2
            exec env -u CODEX_COMPANION_APP_SERVER_ENDPOINT -u CODEX_COMPANION_APP_SERVER_PID_FILE \
                -u CODEX_COMPANION_APP_SERVER_LOG_FILE CLAUDE_PLUGIN_DATA="$PASS_DIR" TMPDIR="$PASS_DIR" \
                node "$PASS_COMPANION" adversarial-review ${PASS_EFFORT:+--effort "$PASS_EFFORT"} -- "${p%x}"' \
        >> "$log" 2>&1 &
    PASS_SUPERVISOR=$!
    unlocked tail -c +$(( start + 1 )) -s 0.2 -f --pid="$PASS_SUPERVISOR" -- "$log" &
    PASS_TAIL=$!
    wait "$PASS_SUPERVISOR"
    rc=$?
    PASS_SUPERVISOR=""
    while running "$PASS_TAIL" && [ "$waited" -lt $(( DRAIN_SECS * 10 )) ]; do
        sleep 0.1; waited=$(( waited + 1 ))
    done
    if running "$PASS_TAIL"; then
        # Signalled, never waited for: a tail in uninterruptible I/O on the caller's file holds its KILL until
        # that write returns, and the receipt must not wait for it.
        kill -KILL "$PASS_TAIL" 2>/dev/null
        say "[$SELF_NAME] the caller's copy of the review was cut short (it stopped reading); the transcript $log holds all of it"
    else
        wait "$PASS_TAIL" 2>/dev/null
    fi
    PASS_TAIL=""
    if [ "$rc" = "124" ]; then
        say "[$SELF_NAME] INCOMPLETE -- the pass ran past its ${secs}s limit and was ended"
    fi
    end_companion_pass
}
PIN_KIND=0; PIN_TOOL=""; PATHS_FILE=""; REPAIR_HEAD=""; REPAIR_FROM=""; CAND_HEAD=""; CAND_WORK=""
HIST_RECON_END=""; HIST_RECON_INDEX=""
FIX_FROM=""; SCOPE_FROM=""; SCOPE_HEAD=""; SECTION_DEEP=0; COUNT_DEEP=0; SCOPED=0; REPAIR_OID=""; UNTRACKED_FILE=""; DECLARED_HIGHEST=""; PREV_LOG=""; RECEIPT_WRITTEN=0
RECHECK_LOG=""
EMPTY_TREE_OID="4b825dc642cb6eb9a060e54bf8d69288fbee4904"
# The candidate's fingerprint and the files a pass covers come from one reader (scripts/review_candidate.py),
# which reads each whole or refuses: links are not followed, a FIFO is never opened, a failed read is an error,
# and environment pathspec settings are dropped. It leaves this dispatcher's own reviews directory out.
CAND_TOOL="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_candidate.py"
SCOPE_TOOL="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_scope.py"
# HEAD, the index digest and the working-tree fingerprint, read together (scripts/review_candidate.py launch).
# Every candidate read runs under `timeout` (CANDIDATE_READ_SECS, 300 by default): a read held by failing
# storage refuses the pass, or reads the candidate as unreadable, instead of holding the dispatcher. A read
# the kernel keeps uninterruptible ends only when its I/O does; that is a recorded limit.
CANDIDATE_READ_SECS="${CANDIDATE_READ_SECS:-300}"
# Every git command this dispatcher runs is bounded the same way: a function in front of the binary, so a
# slow ancestry walk or a stalled lookup refuses the pass (each caller's failure branch) instead of holding it.
git() { timeout -k 5 "$CANDIDATE_READ_SECS" git "$@"; }
candidate_id() {
    if [ -n "${1:-}" ]; then
        timeout -k 5 "$CANDIDATE_READ_SECS" python3 "$CAND_TOOL" launch --exclude "$REVIEWS_DIR" --meta-out "$1"
    else
        timeout -k 5 "$CANDIDATE_READ_SECS" python3 "$CAND_TOOL" launch --exclude "$REVIEWS_DIR"
    fi
}
case "$KIND" in plan|round|performance|completion|reconciliation) PIN_KIND=1 ;; esac
# After two provider refusals in a row on one candidate the section's pinned passes go to the pin's fallback reviewer
# (operator, 2026-12-22), and no older kind starts. REVIEW_AFTER_REFUSALS=<today> asks the first reviewer again.
REFUSALS=""; FALLBACK_MODEL=""; FALLBACK_END=""
if [ -n "$TODO_PATH" ] && [ -n "$SECTION" ]; then
    GATE_RC=0
    REFUSAL_STOP="$(timeout -k 5 60 python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/overnight/review_refusal.py" --gate \
        --manifest "$REVIEWS_DIR/manifest.jsonl" --todo "$TODO_PATH" --section "$SECTION")" || GATE_RC=$?
    if [ "$GATE_RC" = "4" ] && [ "$PIN_KIND" = "1" ] && [ -n "$REFUSAL_STOP" ]; then
        REFUSALS="$REFUSAL_STOP"
    elif [ "$GATE_RC" != "0" ]; then
        echo "[$SELF_NAME] BLOCK -- ${REFUSAL_STOP:+the provider refused this section twice in a row, and only a pinned pass goes to the fallback: }${REFUSAL_STOP:-whether the provider refused this section could not be read}" >&2; exit 2
    fi
fi
# A pinned pass that Codex ends with its usage limit goes to the fallback in this same dispatch (operator, 2026-12-25).
# Codex is asked every time, so the first pass after its usage returns is its own again.
USAGE_OUT="no usage left at Codex"
no_usage() {   # <log>: what the receipt says of a pass that Codex ended with its usage limit; empty for any other
    local out rc=0
    out="$(timeout -k 5 60 python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/overnight/review_refusal.py" --usage "$1")" || rc=$?
    [ "$rc" != "4" ] || printf '%s' "$out"
}
# An older kind (re-adversarial, adversarial, ...) is never counted against the cap, so a section already reviewed
# on the pinned schedule may not run one (2026-12-02: the PE loader core section dispatched a re-adversarial at 53 of 55).
# Exit 5 from --pass-allowed is that refusal; a section still on the older kinds has no counted pass and keeps them.
if [ "$PIN_KIND" = "0" ] && [ -n "$TODO_PATH" ] && [ -n "$SECTION" ]; then   # review_pin decides on any manifest state
    # review_pin.OLDER_KINDS is the one list; a kind no schedule governs is admitted there without a read. An
    # older kind whose section's spend cannot be read is refused, as a pinned pass is.
    OLD_RC=0
    python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_pin.py" --pass-allowed "$KIND" "$TODO_PATH" "$SECTION" \
        --manifest "$REVIEWS_DIR/manifest.jsonl" || OLD_RC=$?
    if [ "$OLD_RC" = "5" ]; then
        echo "[$SELF_NAME] BLOCK -- '$KIND' is not a pass of this section's schedule (reason above)" >&2; exit 2
    elif [ "$OLD_RC" != "0" ]; then
        echo "[$SELF_NAME] BLOCK -- whether '$KIND' may run on this section could not be read from the reviews manifest (reason above)" >&2; exit 2
    fi
fi
if [ "$PIN_KIND" = "1" ]; then
    PIN_TOOL="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_pin.py"
    python3 "$PIN_TOOL" --check >&2 || {
        echo "[$SELF_NAME] BLOCK -- the reviewer pin refuses a '$KIND' dispatch (reason above)" >&2; exit 2; }
    if [ -n "$REFUSALS" ]; then
        FALLBACK_MODEL="$(python3 "$PIN_TOOL" --fallback-model)" && [ -n "$FALLBACK_MODEL" ] || {
            echo "[$SELF_NAME] BLOCK -- the provider refused this section twice in a row and the pin names no fallback reviewer" >&2; exit 2; }
    fi
    # The commit gate finds a pass by its TODO and section, read from this line.
    if [ -z "$TODO_PATH" ] || [ -z "$SECTION" ]; then
        echo "[$SELF_NAME] BLOCK -- a '$KIND' pass names its TODO and section on the first line: [review-kind: $KIND] todo/<path>.md section <N>" >&2
        exit 2
    fi
    # A pass is validated from its transcript, so one that cannot be kept is not dispatched.
    mkdir -p "$REVIEWS_DIR" 2>/dev/null || {
        echo "[$SELF_NAME] BLOCK -- no writable reviews directory ($REVIEWS_DIR); a '$KIND' pass cannot be checked" >&2; exit 2; }
    # Inside the reviews directory, which no candidate read covers: under a TMPDIR inside the checkout, the
    # file would be part of the tree it describes.
    PATHS_FILE="$(mktemp "$REVIEWS_DIR/.paths.XXXXXX")" || exit 2
    # The candidate is pinned once, before anything is derived from it: the changed paths (and so the
    # lenses), the ancestry check, the prompt and the receipt all name this commit and this working tree,
    # and a commit or an edit by another caller while the pass is prepared refuses it below.
    CAND_HEAD="$(git rev-parse --quiet --verify 'HEAD^{commit}' 2>/dev/null)" || {
        echo "[$SELF_NAME] BLOCK -- HEAD could not be read" >&2; exit 2; }
    # The changed files decide the conditional lenses, so a base that cannot
    # be read refuses the pass: an empty list would drop those lenses silently.
    # A section built while the reviewer was down starts at its recorded base, the commit before its code
    # (scripts/overnight/review_owed.py). Its plan pass is dispatched late, so a base taken from that pass, or
    # from HEAD, would show the reviewer little or nothing of the section. Every pass after the plan is held to
    # the recorded base: taken when none is given, refused when another is.
    OWED_BASE=""
    if [ "$KIND" != "plan" ]; then
        OWED_BASE="$(python3 "$PIN_TOOL" --owed-base "$TODO_PATH" "$SECTION" --root "$(git rev-parse --show-toplevel 2>/dev/null || pwd)")" || {
            echo "[$SELF_NAME] BLOCK -- whether this section's review is owed could not be read (reason above)" >&2; exit 2; }
    fi
    if [ -n "$OWED_BASE" ]; then
        BASE_OID="$(git rev-parse --quiet --verify "${OWED_BASE}^{commit}" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- the recorded base of this owed section is not a commit here: $OWED_BASE" >&2; exit 2; }
        if [ -n "${REVIEW_BASE:-}" ] && [ "$(git rev-parse --quiet --verify "${REVIEW_BASE}^{commit}" 2>/dev/null)" != "$BASE_OID" ]; then
            echo "[$SELF_NAME] BLOCK -- this section was built while the reviewer was down and starts at ${BASE_OID:0:10}; REVIEW_BASE names another commit. Leave it unset or give that one." >&2
            exit 2
        fi
    elif [ "$KIND" = "reconciliation" ] && [ -n "${REVIEW_HISTORICAL_RECONCILE:-}" ]; then
        # Supported follow-up reconciliation route for a legacy completion receipt whose unverified
        # README.md prevents repair_base() from trusting it: verifies both historical endpoints
        # independently against git history, keeps the section's pass cap enforced, and always
        # runs unscoped (FIX_FROM="").
        HIST_BASE="${REVIEW_HISTORICAL_RECONCILE%%..*}"
        HIST_END="${REVIEW_HISTORICAL_RECONCILE#*..}"
        if [ -z "$HIST_BASE" ] || [ -z "$HIST_END" ] || [ "$HIST_BASE" = "$REVIEW_HISTORICAL_RECONCILE" ]; then
            echo "[$SELF_NAME] BLOCK -- REVIEW_HISTORICAL_RECONCILE must be BASE..END" >&2; exit 2
        fi
        REPAIR_FROM="$(git rev-parse --quiet --verify "${HIST_BASE}^{commit}" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- historical reconciliation base ${HIST_BASE:0:10} is not a commit" >&2; exit 2; }
        HIST_RECON_END="$(git rev-parse --quiet --verify "${HIST_END}^{commit}" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- historical reconciliation end ${HIST_END:0:10} is not a commit" >&2; exit 2; }
        HIST_RECON_INDEX="$(timeout -k 5 "$CANDIDATE_READ_SECS" python3 "$CAND_TOOL" commit-index "$HIST_RECON_END" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- historical reconciliation endpoint ${HIST_RECON_END:0:10} index digest could not be computed" >&2; exit 2; }
        CUR_HEAD_OID="$(git rev-parse --quiet --verify "HEAD^{commit}" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- HEAD is not a commit" >&2; exit 2; }
        git merge-base --is-ancestor "$REPAIR_FROM" "$HIST_RECON_END" 2>/dev/null \
            && git merge-base --is-ancestor "$HIST_RECON_END" "$CUR_HEAD_OID" 2>/dev/null || {
            echo "[$SELF_NAME] BLOCK -- historical reconciliation range ${HIST_BASE:0:10}..${HIST_END:0:10} is not on this history" >&2; exit 2; }
        SECTION_START="$(python3 "$PIN_TOOL" --section-start "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl")" || {
            echo "[$SELF_NAME] BLOCK -- where this section started could not be read (reason above)" >&2; exit 2; }
        if [ -n "$SECTION_START" ] && ! git merge-base --is-ancestor "$SECTION_START" "$REPAIR_FROM" 2>/dev/null; then
            SECTION_START=""
        fi
        if [ -n "${REVIEW_BASE:-}" ]; then
            BASE_OID="$(git rev-parse --quiet --verify "${REVIEW_BASE}^{commit}" 2>/dev/null)" || {
                echo "[$SELF_NAME] BLOCK -- REVIEW_BASE is not a commit here: $REVIEW_BASE" >&2; exit 2; }
            git merge-base --is-ancestor "$BASE_OID" "$REPAIR_FROM" 2>/dev/null || {
                echo "[$SELF_NAME] BLOCK -- REVIEW_BASE ${BASE_OID:0:10} is not an ancestor of historical base ${REPAIR_FROM:0:10}" >&2; exit 2; }
            if [ -n "$SECTION_START" ] && [ "$BASE_OID" != "$EMPTY_TREE_OID" ] \
                    && ! git merge-base --is-ancestor "$BASE_OID" "$SECTION_START" 2>/dev/null; then
                echo "[$SELF_NAME] BLOCK -- REVIEW_BASE ${BASE_OID:0:10} is past where this section started (${SECTION_START:0:10}), so its first commits would go unreviewed" >&2; exit 2
            fi
        elif [ -n "$SECTION_START" ]; then
            BASE_OID="$(git rev-parse --quiet --verify "${SECTION_START}^{commit}" 2>/dev/null)" || {
                echo "[$SELF_NAME] BLOCK -- the section's recorded start ${SECTION_START:0:10} is not a commit here" >&2; exit 2; }
        else
            echo "[$SELF_NAME] BLOCK -- historical reconciliation requires REVIEW_BASE=<the commit before the section's code> when no checked plan pass records the section's start" >&2; exit 2
        fi
    elif [ "$KIND" = "reconciliation" ]; then
        # A reconciliation reviews the same whole section the completion before it did: its base is that
        # pass's recorded base, used for the lenses and the prompt alike, and a REVIEW_BASE naming another
        # commit is refused (review, 2026-11-21: HEAD~1 had been offered as "the whole section").
        # One read of one receipt gives both ends: the section base and the last reviewed candidate.
        RECON_RANGE="$(python3 "$PIN_TOOL" --repair-range "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl")" || {
            echo "[$SELF_NAME] BLOCK -- the section base of the last reviewed candidate could not be read (reason above)" >&2; exit 2; }
        if [ -z "$RECON_RANGE" ]; then
            echo "[$SELF_NAME] BLOCK -- a reconciliation follows a completion: this section has no checked completion or reconciliation pass to start the repair from" >&2
            exit 2
        fi
        RECON_BASE="${RECON_RANGE%% *}"
        REPAIR_FROM="${RECON_RANGE#* }"
        if [ "$RECON_BASE" = "$EMPTY_TREE_OID" ]; then
            BASE_OID="$EMPTY_TREE_OID"                         # the completion of a first commit, against the empty tree
        else
            BASE_OID="$(git rev-parse --quiet --verify "${RECON_BASE}^{commit}" 2>/dev/null)" || {
                echo "[$SELF_NAME] BLOCK -- the section base ${RECON_BASE:0:10} the completion reviewed is not a commit here" >&2; exit 2; }
        fi
        if [ -n "${REVIEW_BASE:-}" ] && [ "$REVIEW_BASE" != "$BASE_OID" ] \
                && [ "$(git rev-parse --quiet --verify "${REVIEW_BASE}^{commit}" 2>/dev/null)" != "$BASE_OID" ]; then
            echo "[$SELF_NAME] BLOCK -- the completion reviewed this section from ${BASE_OID:0:10}; REVIEW_BASE names another commit. Leave it unset or give that one." >&2
            exit 2
        fi
    elif [ -n "${REVIEW_BASE:-}" ]; then
        BASE_OID="$(git rev-parse --quiet --verify "${REVIEW_BASE}^{commit}" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- REVIEW_BASE is not a commit here: $REVIEW_BASE" >&2; exit 2; }
        # A pass after the plan reviews the whole section: a base past the section's recorded start would
        # leave its first commits unreviewed while the receipt names its last one. The stamp gate refuses
        # such a pass; refusing it here saves the review.
        if [ "$KIND" != "plan" ]; then
            SECTION_START="$(python3 "$PIN_TOOL" --section-start "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl")" || {
                echo "[$SELF_NAME] BLOCK -- where this section started could not be read (reason above)" >&2; exit 2; }
            if [ -n "$SECTION_START" ] && ! git merge-base --is-ancestor "$SECTION_START" HEAD 2>/dev/null; then
                # A rebase or reset left the recorded start behind: no base on this history is at or before it,
                # so only a new plan pass, which records the start again, can open the section here.
                echo "[$SELF_NAME] BLOCK -- this section's recorded start ${SECTION_START:0:10} is not on the candidate's history (a rebase or reset rewrote it); dispatch a plan pass with REVIEW_BASE=<the commit before the section's code> to record the start again, then this pass" >&2
                exit 2
            fi
            if [ -n "$SECTION_START" ] && [ "$BASE_OID" != "$EMPTY_TREE_OID" ] \
                    && ! git merge-base --is-ancestor "$BASE_OID" "$SECTION_START" 2>/dev/null; then
                echo "[$SELF_NAME] BLOCK -- REVIEW_BASE ${BASE_OID:0:10} is past where this section started (${SECTION_START:0:10}), so its first commits would go unreviewed; leave REVIEW_BASE unset or give a commit at or before the start" >&2
                exit 2
            fi
        fi
    elif [ "$KIND" = "plan" ]; then
        # Before the code: the last commit, for the lenses only.
        BASE_OID="$(git rev-parse --quiet --verify "${CAND_HEAD}~1^{commit}" 2>/dev/null)" \
            || BASE_OID="$EMPTY_TREE_OID"                       # a first commit: against the empty tree
    else
        # Every later pass reviews the whole section, so with no REVIEW_BASE it starts where the section did:
        # its newest checked plan pass's candidate in the manifest this dispatcher writes. A start not on record
        # is refused rather than guessed (HEAD~1 had made a multi-commit section's receipt cover its last commit).
        SECTION_START="$(python3 "$PIN_TOOL" --section-start "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl")" || {
            echo "[$SELF_NAME] BLOCK -- where this section started could not be read (reason above)" >&2; exit 2; }
        if [ -z "$SECTION_START" ]; then
            echo "[$SELF_NAME] BLOCK -- this section's start is not on record (no checked plan pass); give REVIEW_BASE=<the commit before its code>" >&2
            exit 2
        fi
        BASE_OID="$(git rev-parse --quiet --verify "${SECTION_START}^{commit}" 2>/dev/null)" || {
            echo "[$SELF_NAME] BLOCK -- the section's recorded start ${SECTION_START:0:10} is not a commit here" >&2; exit 2; }
    fi
    # Every base is on the candidate's own history: a receipt left behind by a reset or rebase, or a stale
    # REVIEW_BASE from another branch, would compare unrelated snapshots. (The empty tree, a root's base, is
    # no commit.)
    if [ "$BASE_OID" != "$EMPTY_TREE_OID" ] \
            && ! git merge-base --is-ancestor "$BASE_OID" "$CAND_HEAD" 2>/dev/null; then
        echo "[$SELF_NAME] BLOCK -- the section base ${BASE_OID:0:10} is not on the candidate's history (a reset or rebase left it behind); give REVIEW_BASE=<the commit before the section's code>" >&2
        exit 2
    fi
    # Both sides of every rename and every untracked file are part of the candidate: a kernel source moved
    # out, or a new one not yet added, decides its lenses too.
    # One read gives the working tree's fingerprint and the covered paths from the same status walk; the
    # launch check below compares a fresh fingerprint against it.
    # A plan's admission needs no candidate (its cap comes from receipts alone), so it is decided before the
    # working tree is fingerprinted: a plan refused at the ceiling never hashes a large dirty checkout first
    # (performance pass of section 77). The authoritative recheck runs again under the section lock.
    # A plan's early cap check is strictly read-only: when spent, skip candidate fingerprinting and prompt
    # assembly and flow directly into the section-locked ownership admission + authoritative cap check below,
    # so an exhausted worker that already handed off cannot mutate the TODO before admission.
    EARLY_PLAN_CAP=0
    if [ "$KIND" = "plan" ]; then
        CAP_RC=0
        python3 "$PIN_TOOL" --pass-allowed "$KIND" "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" || CAP_RC=$?
        if [ "$CAP_RC" = "3" ]; then
            EARLY_PLAN_CAP=1
        elif [ "$CAP_RC" != "0" ]; then
            echo "[$SELF_NAME] BLOCK -- the section's pass spend could not be read from the reviews manifest (reason above)" >&2; exit 2
        fi
    fi
    if [ "$EARLY_PLAN_CAP" != "1" ]; then
    UNTRACKED_FILE="$PATHS_FILE.untracked"
    if [ -n "${HIST_RECON_END:-}" ]; then
        CAND_WORK="$(timeout -k 5 "$CANDIDATE_READ_SECS" python3 "$CAND_TOOL" prepare --base "$BASE_OID" --head "$HIST_RECON_END" --exclude "$REVIEWS_DIR" \
                --committed-only --out "$PATHS_FILE" --untracked-out "$UNTRACKED_FILE")" || {
            echo "[$SELF_NAME] BLOCK -- the historical range or working tree of this pass could not be read (reason above)" >&2; exit 2; }
    else
        CAND_WORK="$(timeout -k 5 "$CANDIDATE_READ_SECS" python3 "$CAND_TOOL" prepare --base "$BASE_OID" --head "$CAND_HEAD" --exclude "$REVIEWS_DIR" \
                --out "$PATHS_FILE" --untracked-out "$UNTRACKED_FILE")" || {
            echo "[$SELF_NAME] BLOCK -- the working tree or the changed files of this pass could not be read (reason above)" >&2; exit 2; }
    fi
    PIN_LENSES="$(python3 "$PIN_TOOL" --lenses "$KIND" --paths-file0 "$PATHS_FILE")" || {
        echo "[$SELF_NAME] BLOCK -- the lenses of a '$KIND' pass could not be read" >&2; exit 2; }
    # The caps bind here (after the changed paths: a kernel or boot section is on deep_pass_cap, every other on
    # pass_cap; operator, 2026-11-29), not only in a counter a session must remember to bump: at pass_cap no round runs,
    # and past pass_cap + closing_cap no pass of any kind does (exit 3). Any other failure is a manifest that
    # cannot be read, so the spend is unknown and the pass is refused for that reason.
    # Every pass after the plan records whether the section is on the kernel and boot tier, so the commit gate,
    # which has no changed paths, reads the same cap the dispatcher applies. A plan's paths are the commit
    # before the section's code, so a plan records nothing (review of section 77).
    if [ "$KIND" != "plan" ]; then                   # a plan records no tier and is never scoped
        SECTION_DEEP="$(python3 "$PIN_TOOL" --section-deep "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" \
            --paths-file0 "$PATHS_FILE")" || {
            echo "[$SELF_NAME] BLOCK -- whether this section is on the kernel and boot tier could not be read (reason above)" >&2; exit 2; }
    fi
    # A non-plan pass's cap is decided once, under the section lock, from the spend and the tier read together
    # there (review of section 77: an earlier check here could refuse a round terminally with a tier that
    # changed before the lock). A plan's early, receipts-only check ran before the candidate was fingerprinted.
    # Convergent review (operator, 2026-11-29; docs/specs/2026-11-29-convergent-review-design.md): the first
    # round and the first performance pass review the whole section and report everything; every later round,
    # performance and reconciliation pass reviews the fix range since the last reviewed candidate, and outside
    # the kernel and boot tier a finding in settled code counts only as a P1 (scripts/review_scope.py, after
    # the pass). A start that is not on this history (a reset or rebase) reviews the whole section instead.
    FIX_FROM=""; SCOPED=0
    if [ "$KIND" = "round" ] || [ "$KIND" = "performance" ] || [ "$KIND" = "reconciliation" ]; then
        # The fix range and the previous pass's transcript come from ONE receipt (review_pin.fix_base). Nothing
        # (a first pass, a baseline that read uncommitted changes, a lost transcript, an unreadable manifest)
        # means the pass reviews the whole section and counts every finding: more review, never less.
        BASE_LINE="$(python3 "$PIN_TOOL" --fix-base "$KIND" "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" --base "$BASE_OID")" || {
            BASE_LINE=""; echo "[$SELF_NAME] the fix range could not be read (reason above): this pass reviews the whole section and counts every finding" >&2; }
        FIX_FROM="${BASE_LINE%%$'\t'*}"; PREV_LOG=""
        [ -z "$BASE_LINE" ] || PREV_LOG="${BASE_LINE#*$'\t'}"
        # A baseline off this history (a reset, a rebase, or a pass dispatched against a commit whose
        # `git commit` had not yet returned, so before its post-commit amend) reviews the whole section: more
        # review, never less. A pass dispatched after `git commit` returns always names the amended commit.
        if [ -n "$FIX_FROM" ]; then
            FIX_FROM="$(git rev-parse --quiet --verify "${FIX_FROM}^{commit}" 2>/dev/null)" \
                && git merge-base --is-ancestor "$FIX_FROM" "$CAND_HEAD" 2>/dev/null || FIX_FROM=""
        fi
        # A whole-section fallback keeps a readable previous transcript to recheck (RECHECK_LOG): the reviewer
        # is told to verify its findings against this candidate (review of section 77: dropping it let an
        # unfixed earlier finding go unchecked).
        RECHECK_LOG=""
        [ -n "$PREV_LOG" ] && [ -r "$PREV_LOG" ] && RECHECK_LOG="$PREV_LOG"
        [ -n "$FIX_FROM" ] && [ -r "$PREV_LOG" ] || { FIX_FROM=""; PREV_LOG=""; }
    fi
    # The pin's effort for this pass, read only now that the base and range are settled. An answer that cannot
    # be read never stops the review: it runs at the Codex config's effort and the transcript says why.
    # Only a companion known to apply --effort gets it: the vendored one, or an override that declares it
    # (CODEX_COMPANION_ACCEPTS_EFFORT=1). The stock companion reads an unknown --effort as review focus text and
    # runs at the config effort, so a receipt naming an effort for it would be false.
    COMPANION_TAKES_EFFORT=0
    if [ "$(realpath -e -- "$COMPANION" 2>/dev/null)" = "$(realpath -e -- "$VENDORED_COMPANION" 2>/dev/null)" ] \
            || [ "${CODEX_COMPANION_ACCEPTS_EFFORT:-}" = "1" ]; then
        COMPANION_TAKES_EFFORT=1
    fi
    # One answer: "<effort> <tier> <schedule>", "-" for none. The schedule mark (a plan pass under the effort
    # table) is kept whatever happens to the effort: a section whose first plan receipt has no mark started
    # before the table and keeps the Codex config's effort to the end.
    EFFORT_ANSWER="$(python3 "$PIN_TOOL" --effort "$KIND" --todo "$TODO_PATH" --section-n "$SECTION" \
            --manifest "$REVIEWS_DIR/manifest.jsonl" --paths-file0 "$PATHS_FILE" 2>"$PATHS_FILE.effort-err")"
    EFFORT_RC=$?
    read -r EFFORT TIER SCHEDULE <<< "$EFFORT_ANSWER"
    [ "$EFFORT" = "-" ] && EFFORT=""
    [ "$TIER" = "-" ] && TIER=""
    [ "$SCHEDULE" = "effort" ] || SCHEDULE=""
    if [ "$EFFORT_RC" != "0" ]; then
        EFFORT_NOTE="[$SELF_NAME] effort unknown ($(tr '\n' ' ' < "$PATHS_FILE.effort-err" 2>/dev/null)); the Codex config value applies"
        EFFORT=""; TIER=""
    elif [ -n "$EFFORT" ] && [ "$COMPANION_TAKES_EFFORT" != "1" ]; then
        EFFORT_NOTE="[$SELF_NAME] effort not applied: the companion $COMPANION is not the vendored one and does not declare --effort; the Codex config value applies"
        EFFORT=""; TIER=""
    fi
    if [ -n "$REFUSALS" ]; then
        EFFORT_NOTE="[$SELF_NAME] the provider refused this section twice in a row on one candidate: $FALLBACK_MODEL reads this pass"
        EFFORT=""; TIER=""
    fi
    if [ -n "$OWED_BASE" ]; then
        PROMPT="$PROMPT

This section was built while the reviewer was unavailable."
    fi
    # Whether a scoped pass counts a finding in settled code at its own level (COUNT_DEEP=1) or only as a P1: always
    # at its own level on DEEP_PATHS (SECTION_DEEP); elsewhere narrowed unless the narrow-scope judge, once it acts,
    # says the fix range is not safe to narrow, and an unanswered judgment keeps the full scope (operator, 2026-12-05).
    # Decided only for a scoped pass, and only once the section lock and the cap have admitted it: the
    # scope paragraph waits as SCOPE_MARK in the prompt until then, so a refused pass never waits on a judgment
    # no reviewer would use (performance passes of the lineage rule, 2026-12-06).
    COUNT_DEEP="$SECTION_DEEP"; SCOPE_FROM=""; SCOPE_HEAD=""; SCOPE_MARK="@@SCOPE-PARAGRAPH@@"
    # A review follow-up exists to fix the findings it lists: every pass of one rechecks them (operator, 2026-12-05).
    FOLLOW_UP_NOTE="$(python3 "$SCOPE_TOOL" --follow-up "$TODO_PATH" "$SECTION" 2>/dev/null)" || FOLLOW_UP_NOTE=""
    if [ -n "$FOLLOW_UP_NOTE" ]; then
        PROMPT="$PROMPT

$FOLLOW_UP_NOTE"
    fi
    if [ -n "$OWED_BASE" ] || [ "$KIND" = "round" ] || [ "$KIND" = "performance" ] || [ "$KIND" = "completion" ]; then
        # The receipt names this range and fingerprints the working tree, so the reviewer is shown both.
        PROMPT="$PROMPT

This pass reviews the whole section: git diff $BASE_OID $CAND_HEAD, the candidate HEAD $CAND_HEAD, plus the index (git diff --cached $CAND_HEAD) and the working files against it (git diff), shown apart because a staged change the working file undoes is in neither combined diff."
    fi
    if [ "$KIND" = "round" ] || [ "$KIND" = "performance" ]; then
        if [ -n "$FIX_FROM" ]; then
            SCOPED=1; SCOPE_FROM="$FIX_FROM"; SCOPE_HEAD="$CAND_HEAD"
            PROMPT="$PROMPT

$SCOPE_MARK The whole section is named above for context only."
        elif [ -n "${RECHECK_LOG:-}" ]; then
            PROMPT="$PROMPT

$(python3 "$SCOPE_TOOL" --recheck "$RECHECK_LOG")"
        else
            PROMPT="$PROMPT

$(python3 "$SCOPE_TOOL" --first)"
        fi
    fi
    # Untracked entries appear in no diff. A short list goes in the prompt; a long one is kept beside the
    # transcript (the reviews directory, which the fingerprint leaves out) and named, since the prompt is one
    # argument and a long one would not launch.
    if [ -s "$UNTRACKED_FILE" ]; then
        if [ "$(wc -l < "$UNTRACKED_FILE")" -le 50 ] && [ "$(wc -c < "$UNTRACKED_FILE")" -le 8192 ]; then
            PROMPT="$PROMPT

These untracked entries are part of the candidate and appear in no diff; read each one:
$(cat "$UNTRACKED_FILE")"
        else
            UNTRACKED_KEPT="$(cd "$REVIEWS_DIR" && pwd)/$(date +%Y%m%d-%H%M%S)-$$-${KIND}-untracked.txt"
            cp "$UNTRACKED_FILE" "$UNTRACKED_KEPT" || {
                echo "[$SELF_NAME] BLOCK -- the untracked-entry list could not be kept for the reviewer" >&2; exit 2; }
            PROMPT="$PROMPT

$(wc -l < "$UNTRACKED_FILE") untracked entries are part of the candidate and appear in no diff; read each one listed in $UNTRACKED_KEPT"
        fi
    fi
    # A reconciliation reviews the newest repair, so it names the repair's two ends (operator, 2026-11-20): the
    # last reviewed candidate, the head of this section's newest checked completion or reconciliation pass, and
    # the repaired candidate, HEAD with the working tree. With no such pass on record there is no repair to name.
    if [ "$KIND" = "reconciliation" ]; then
        if [ -n "${HIST_RECON_END:-}" ]; then
            REPAIR_OID="$REPAIR_FROM"
            REPAIR_HEAD="$HIST_RECON_END"
            FIX_FROM=""
        else
            if [ -z "${REPAIR_FROM:-}" ]; then                     # an owed section: its base came from the debt record
                REPAIR_FROM="$(python3 "$PIN_TOOL" --repair-base "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl")" || {
                    echo "[$SELF_NAME] BLOCK -- the last reviewed candidate of this section could not be read (reason above)" >&2; exit 2; }
            fi
            if [ -z "$REPAIR_FROM" ]; then
                echo "[$SELF_NAME] BLOCK -- a reconciliation follows a completion: this section has no checked completion or reconciliation pass to start the repair from" >&2
                exit 2
            fi
            REPAIR_HEAD="$CAND_HEAD"
            REPAIR_OID="$(git rev-parse --quiet --verify "${REPAIR_FROM}^{commit}" 2>/dev/null)" \
                && git merge-base --is-ancestor "$REPAIR_OID" "$REPAIR_HEAD" 2>/dev/null || {
                echo "[$SELF_NAME] BLOCK -- the last reviewed candidate ${REPAIR_FROM:0:10} is not a commit in this history (a reset or rebase left its receipt behind); dispatch the completion again" >&2; exit 2; }
        fi
        # The mode is chosen first and the prompt built for it (completion pass of section 77): scoped only when
        # the repair starts at the very receipt fix_base read (its transcript reads whole and it read a committed
        # candidate); otherwise the reconciliation reviews the whole section and every finding counts.
        if [ -n "$FIX_FROM" ] && [ "$FIX_FROM" = "$REPAIR_OID" ]; then
            SCOPED=1; SCOPE_FROM="$REPAIR_OID"; SCOPE_HEAD="$REPAIR_HEAD"
            PROMPT="$PROMPT

The newest repair runs from the last reviewed candidate, $REPAIR_OID, to the repaired candidate, HEAD $REPAIR_HEAD: the committed repair (git diff $REPAIR_OID $REPAIR_HEAD), the index against it (git diff --cached $REPAIR_HEAD) and the working files against the index (git diff), each shown, since a staged change can undo a committed one. The whole section, for context: git diff $BASE_OID HEAD.

$SCOPE_MARK"
        else
            FIX_FROM=""
            if [ -n "${HIST_RECON_END:-}" ]; then
                PROMPT="$PROMPT

This historical reconciliation reviews the committed section range git diff $BASE_OID $HIST_RECON_END (historical endpoint $HIST_RECON_END; every finding counts). The historical repair under review is git diff $REPAIR_OID $HIST_RECON_END, where the gaps of the completion before it were addressed. Later commits after $HIST_RECON_END up to current checkout HEAD $CAND_HEAD (plus any current index or working-tree changes) are outside this historical range and must not be reviewed as part of it."
            else
                PROMPT="$PROMPT

This reconciliation reviews the whole section and every finding counts: git diff $BASE_OID HEAD, the index (git diff --cached $REPAIR_HEAD) and the working files against it (git diff). The newest repair, git diff $REPAIR_OID $REPAIR_HEAD, is where the gaps of the completion before it were addressed."
            fi
            if [ -n "${RECHECK_LOG:-}" ]; then
                PROMPT="$PROMPT

$(python3 "$SCOPE_TOOL" --recheck "$RECHECK_LOG")"
            fi
        fi
    fi
    PROMPT="$PROMPT

$PIN_LENSES"
    fi
fi
STAMP="$(date +%Y%m%d-%H%M%S)"
# The transcript itself is created before the reviewer starts: an existing
# directory this process cannot write would otherwise be found only by tee,
# with the review already running and nowhere to keep it. It is created here,
# once (noclobber: a fresh file of this process), and kept open for appending:
# every later write and read goes through LOGFD (/dev/fd/N reaches the same
# file), so nothing that later takes the path can hold this dispatcher in an open.
# The process id is in the name: two passes of one kind started in the same
# second must not share a transcript, or one is checked against the other's verdict.
if mkdir -p "$REVIEWS_DIR" 2>/dev/null \
        && LOG_FILE="$(cd "$REVIEWS_DIR" && pwd)/${STAMP}-$$-${KIND}-direct.out" \
        && { set -C; exec {_created}>"$LOG_FILE"; } 2>/dev/null; then
    set +C
    exec {LOGFD}>>"/proc/self/fd/$_created" {_created}>&-
    LOG_RW="/dev/fd/$LOGFD"
else
    set +C
    LOG_FILE=""
fi
if [ -n "$LOG_FILE" ]; then
    set -o pipefail
    # The section lock and the authoritative admission come before the launch fingerprint: a pass refused at
    # its cap returns before the dirty checkout is hashed a second time (performance pass of section 77).
    if [ "$PIN_KIND" = "1" ]; then
        GATES="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_gates.py"
        # One pass of a section at a time: the lock is the claim, held for the life of this dispatcher (both
        # routes run it: the broker's detached job is this wrapper), so two dispatchers cannot both see it free.
        mkdir -p "$REVIEWS_DIR/.running" 2>/dev/null
        # The section as receipts spell it (review_pin.section_key: "07" and "7" are one section, one lock).
        SECTION_KEY="$(printf '%s' "$SECTION" | sed -E 's/^0+([0-9])/\1/')"
        # Under the repository's git-common-dir, so every worktree of it and both routes (direct and broker, whatever
        # their CODEX_REVIEWS_DIR) take the same lock for a section (review of section 78, round 4).
        # Both git directories are read once and must be read: a failed read is never "the primary tree" or a
        # checkout-local lock, either of which would let two worktrees review one section at once.
        # One rev-parse answers both, each on its own line.
        COMMON_DIR=""; GIT_DIR_ABS=""
        _dirs="$(git rev-parse --path-format=absolute --git-common-dir --git-dir 2>/dev/null)" \
            && { COMMON_DIR="${_dirs%%$'\n'*}"; GIT_DIR_ABS="${_dirs#*$'\n'}"; }
        [ "$COMMON_DIR" != "$_dirs" ] || { COMMON_DIR=""; GIT_DIR_ABS=""; }   # not two lines: not read
        if [ -z "$COMMON_DIR" ] || [ -z "$GIT_DIR_ABS" ]; then
            say "[$SELF_NAME] BLOCK -- the repository's git directories could not be read, so the review lock of $TODO_PATH section $SECTION cannot be found; dispatch again"; exit 2
        fi
        LOCK_DIR="$COMMON_DIR/review-locks"
        mkdir -p "$LOCK_DIR" 2>/dev/null || {
            say "[$SELF_NAME] BLOCK -- the review lock directory $LOCK_DIR cannot be made; nothing was reviewed"; exit 2; }
        RUN_LOCK="$LOCK_DIR/$(printf '%s#%s' "$TODO_PATH" "$SECTION_KEY" | sha256sum | cut -c1-24).lock"
        LINKED=0
        [ "$GIT_DIR_ABS" = "$COMMON_DIR" ] || LINKED=1
        if ! { exec {RUNFD}>>"$RUN_LOCK" && flock -n "$RUNFD"; } 2>/dev/null; then
            # A linked worktree never runs beside another pass: the busy check below reads only its own manifest.
            [ "$LINKED" = "0" ] || {
                say "[$SELF_NAME] BLOCK -- the review lock of $TODO_PATH section $SECTION is held by another pass"; exit 2; }
            python3 "$GATES" busy "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" --state-dir "$REVIEWS_DIR" || {
                say "[$SELF_NAME] BLOCK -- another pass of $TODO_PATH section $SECTION is running"; exit 2; }
        fi
        # The spend is checked again under the section's lock: two dispatchers that both passed the first check
        # with one slot left would otherwise both run (review of section 78).
        CAP_RC=0
        if [ "$KIND" = "plan" ]; then
            python3 "$PIN_TOOL" --pass-allowed "$KIND" "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" || CAP_RC=$?
        else
            # The tier is read again under the lock with the spend: another worktree's first kernel or boot pass may
            # have landed since it was read. If it changed, this pass's prompt and counting were built for the
            # other tier, so it is dispatched again (performance pass of section 77).
            LOCKED_DEEP="$(python3 "$PIN_TOOL" --section-deep "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" \
                --paths-file0 "$PATHS_FILE")" || {
                say "[$SELF_NAME] BLOCK -- whether this section is on the kernel and boot tier could not be read (reason above)"; exit 2; }
            if [ "$LOCKED_DEEP" != "$SECTION_DEEP" ]; then
                say "[$SELF_NAME] BLOCK -- the section's tier changed while this pass was prepared (another pass landed); dispatch it again"; exit 2
            fi
            python3 "$PIN_TOOL" --pass-allowed "$KIND" "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" \
                --deep "$LOCKED_DEEP" || CAP_RC=$?
        fi
        if [ "$CAP_RC" = "3" ]; then
            file_findings --cap
            say "[$SELF_NAME] BLOCK -- the section's review caps are spent; no further '$KIND' pass (reason above)"; exit 2
        elif [ "$CAP_RC" != "0" ]; then
            say "[$SELF_NAME] BLOCK -- the section's pass spend could not be read from the reviews manifest (reason above)"; exit 2
        elif [ "${EARLY_PLAN_CAP:-0}" = "1" ]; then
            say "[$SELF_NAME] BLOCK -- the section's spend changed while this plan pass was waiting; dispatch it again"; exit 2
        fi
    fi
    # The candidate is identified BEFORE the reviewer runs. Read afterwards, a
    # commit made by another caller during the review would be named as the
    # one reviewed, and the commit gate would bind the pass to it.
    CAND_META_FILE="$(mktemp "$REVIEWS_DIR/.codex-cand-meta.XXXXXX")"
    LAUNCH_ID="$(candidate_id "$CAND_META_FILE")" || {
        rm -f "$CAND_META_FILE"
        echo "[$SELF_NAME] BLOCK -- the working tree could not be read at launch (reason above)" >&2; exit 2; }
    read -r TREE_HEAD TREE_INDEX TREE_WORK <<< "$LAUNCH_ID"
    # A detached job from the broker carries the candidate the broker registered: one that moved before this
    # wrapper started is not the one its launch row names.
    if [ -n "${CODEX_EXPECT_CANDIDATE:-}" ] && [ "$CODEX_EXPECT_CANDIDATE" != "$LAUNCH_ID" ]; then
        rm -f "$CAND_META_FILE"
        echo "[$SELF_NAME] BLOCK -- the candidate changed between the broker's launch and this $KIND pass (HEAD, the index or the working tree moved); dispatch it again" >&2
        exit 2
    fi
    if [ -n "${CAND_HEAD:-}" ] && { [ "$TREE_HEAD" != "$CAND_HEAD" ] || [ "$TREE_WORK" != "$CAND_WORK" ]; }; then
        rm -f "$CAND_META_FILE"
        echo "[$SELF_NAME] BLOCK -- the candidate changed while the $KIND pass was prepared (HEAD ${CAND_HEAD:0:10} -> ${TREE_HEAD:0:10}, or the working tree moved); dispatch it again" >&2
        exit 2
    fi
    # The smart-mechanics gates (the smart-mechanics work), on the candidate just pinned. Each acts only once its
    # replay is recorded in .conclave/mechanics.json and steps aside past 52 spent passes; until then it says
    # what it would have refused. A gate that cannot read its inputs keeps today's behaviour.
    DESIGN_SHA=""; INHERIT_BASE=""; REDESIGN_OF=""; DIRTY_JSON="[]"; DIRTY_OVERFLOW="false"
    if [ "$PIN_KIND" = "1" ]; then
        GATES="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_gates.py"
        GATE_PROMPT="$REVIEWS_DIR/.gate-prompt.$$"
        printf '%s' "$CALLER_PROMPT" > "$GATE_PROMPT" || exit 2
        # A plan the Conclave design hook sent: the dispatcher hashes the design itself and points the reviewer
        # at a snapshot of exactly those bytes, so the digest on the receipt is of what was reviewed.
        if [ "$KIND" = "plan" ] && [ -n "${CONCLAVE_DESIGN_SHA256:-}" ]; then
            DESIGN_SNAP="$(python3 "$GATES" verify-design --sha "$CONCLAVE_DESIGN_SHA256" --prompt-file "$GATE_PROMPT" \
                --snapshot-dir "$REVIEWS_DIR")" || { rm -f "$GATE_PROMPT"
                say "[$SELF_NAME] BLOCK -- the hooked design does not match its digest (reason above)"; exit 2; }
            DESIGN_SHA="$CONCLAVE_DESIGN_SHA256"
            PROMPT="$PROMPT

Read the design from the copy this dispatcher kept, $DESIGN_SNAP (sha256 $DESIGN_SHA): it is the exact text this review is recorded against."
        fi
        GATE_FIELDS="$(python3 "$GATES" check "$KIND" "$TODO_PATH" "$SECTION" --manifest "$REVIEWS_DIR/manifest.jsonl" --state-dir "$REVIEWS_DIR" \
            --candidate "$LAUNCH_ID" --prompt-file "$GATE_PROMPT" --prompt-sha "$CALLER_PROMPT_SHA" \
            --design-sha "$DESIGN_SHA" --explicit-base "${REVIEW_BASE:-}")"
        GATE_RC=$?
        rm -f "$GATE_PROMPT"
        if [ "$GATE_RC" = "4" ]; then
            say "[$SELF_NAME] BLOCK -- a smart-mechanics gate refuses this $KIND pass (reason above)"; exit 2
        fi
        # A hooked design or redesign plan needs its provenance (the start it keeps) from the gate: without it the
        # plan's own head would become the section start. Every other pass treats a failed gate as advisory.
        if [ "$GATE_RC" != "0" ] && [ "$KIND" = "plan" ] \
                && { [ -n "$DESIGN_SHA" ] || printf '%s\n' "$CALLER_PROMPT" | grep -q '^Redesign of: '; }; then
            say "[$SELF_NAME] BLOCK -- the gate that records where this plan keeps the section start failed (exit $GATE_RC); dispatch it again"
            exit 2
        fi
        while IFS='=' read -r gk gv; do
            case "$gk" in inherit_base) INHERIT_BASE="$gv" ;; redesign_of) REDESIGN_OF="$gv" ;; esac
        done <<< "$GATE_FIELDS"
        # The review scope: a threat model and the rejected classes, after the marker line.
        SCOPE_TEXT="$(python3 "$GATES" scope "$KIND" "$TODO_PATH" "$SECTION" \
            --manifest "$REVIEWS_DIR/manifest.jsonl" --state-dir "$REVIEWS_DIR" --paths-file0 "$PATHS_FILE")"
        if [ -n "$SCOPE_TEXT" ]; then
            case "$PROMPT" in
                *$'\n'*) PROMPT="${PROMPT%%$'\n'*}

$SCOPE_TEXT
${PROMPT#*$'\n'}" ;;
                *) PROMPT="$PROMPT

$SCOPE_TEXT" ;;
            esac
        fi
        # What differed from HEAD at launch, path by path, bound to the exact candidate capture above:
        # the spiral detector blames only findings on the rest, and generated_only_dirty lets receipts
        # taken beside post-commit stat refreshes stand as committed-candidate reviews.
        DIRTY_JSON="[]"; DIRTY_OVERFLOW="true"; GENERATED_ONLY_DIRTY="false"
        if [ -s "${CAND_META_FILE:-}" ]; then
            { read -r DIRTY_JSON; read -r DIRTY_OVERFLOW; read -r GENERATED_ONLY_DIRTY; } < <(
                python3 -c '
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
print(json.dumps(d.get("dirty_paths", []), separators=(",", ":")))
print("true" if d.get("dirty_overflow") else "false")
print("true" if d.get("generated_only_dirty") else "false")
' "$CAND_META_FILE" 2>/dev/null
            )
            [ -n "$DIRTY_JSON" ] || { DIRTY_JSON="[]"; DIRTY_OVERFLOW="true"; GENERATED_ONLY_DIRTY="false"; }
        fi
        rm -f "${CAND_META_FILE:-}"
    else
        rm -f "${CAND_META_FILE:-}"
    fi
    # The pass is admitted and its candidate and smart gates checked: a scoped one now learns whether settled
    # code counts at its own level. Always on DEEP_PATHS; elsewhere narrowed unless the narrow-scope judge, once
    # it acts, says the range is not safe to narrow, and an unanswered judgment keeps the full scope (operator,
    # 2026-12-05).
    if [ -n "$SCOPE_FROM" ]; then
        if [ "$SECTION_DEEP" != "1" ]; then
            NARROW="$(timeout -k 5 330 python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_gates.py" narrow \
                "$KIND" "$TODO_PATH" "$SECTION" --fix-from "$SCOPE_FROM" --head "$SCOPE_HEAD" \
                --state-dir "$REVIEWS_DIR" 2>/dev/null)" || NARROW=""
            [ "$NARROW" = "narrow" ] || COUNT_DEEP=1
        fi
        SCOPE_PARA="$(python3 "$SCOPE_TOOL" --fix-from "$SCOPE_FROM" --head "$SCOPE_HEAD" --previous "$PREV_LOG" \
            $([ "$COUNT_DEEP" = "1" ] && echo --deep))"
        PROMPT="${PROMPT/"$SCOPE_MARK"/"$SCOPE_PARA"}"
        # The judge may have taken a while: a candidate that moved meanwhile is refused before the reviewer starts,
        # not after a whole pass (performance passes of the lineage rule, 2026-12-06).
        if [ "$SECTION_DEEP" != "1" ] && [ "$(candidate_id 2>/dev/null)" != "$LAUNCH_ID" ]; then
            say "[$SELF_NAME] BLOCK -- the candidate changed while the scope of this $KIND pass was judged (HEAD, the index or the working tree moved); dispatch it again"
            exit 2
        fi
    fi
    # The receipt's ts is the LAUNCH time, as the broker's row is: the outage
    # check selects attempts by when they started.
    LAUNCH_TS="$(date +%s)"
    # Where the transcript goes (for the reader). The recorder's proof that a
    # review started is the receipt row written below, never printed text.
    echo "[codex-dispatch] transcript: $LOG_FILE" >&2
    [ -z "$EFFORT_NOTE" ] || say "$EFFORT_NOTE"
    # The pass's own data goes in the reviews directory, which no candidate read covers (as the paths file
    # above): under a TMPDIR inside the checkout, another pass's companion files would change this pass's
    # candidate. The name is short: the broker's socket path must stay under the 108-byte Unix limit, and a longer
    # one only costs the broker, not the pass. The limit: CODEX_REVIEW_MAX_SECS when set (as the broker reads it),
    # else PASS_LIMIT_SECS, six times the longest of 247 checked passes on record (280 s on 2026-11-23).
    run_companion "$(cd "$REVIEWS_DIR" && pwd)" "$LOG_RW"
    # Codex ended this pass with its usage limit: the fallback reads it now, in the same transcript and receipt.
    if [ "$PIN_KIND" = "1" ] && [ "$rc" != "0" ] && [ -z "$REFUSALS" ] && REFUSALS="$(no_usage "$LOG_RW")" && [ -n "$REFUSALS" ]; then
        if FALLBACK_MODEL="$(python3 "$PIN_TOOL" --fallback-model)" && [ -n "$FALLBACK_MODEL" ]; then
            say "[$SELF_NAME] $USAGE_OUT: $FALLBACK_MODEL reads this pass"
            EFFORT=""; TIER=""
            run_companion "$(cd "$REVIEWS_DIR" && pwd)" "$LOG_RW"
        else
            REFUSALS=""; FALLBACK_MODEL=""
        fi
    fi
    # A turn the provider refused read no verdict: name it and say how to reword, so the same prompt is not sent
    # again (2026-12-17/18: 18 file-system passes refused and re-sent unchanged), or, the second time in a row, to
    # stop. Its receipt keeps the failed rc and says provider_refused.
    PROVIDER_REFUSED=false
    REFUSAL_OF=()
    [ -z "$TODO_PATH" ] || [ -z "$SECTION" ] || REFUSAL_OF=(--manifest "$REVIEWS_DIR/manifest.jsonl" --todo "$TODO_PATH" --section "$SECTION" --candidate "$TREE_HEAD:$TREE_WORK")
    if [ "$rc" != "0" ] && [ -z "$REFUSALS" ] && REFUSAL="$(timeout -k 5 60 python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/overnight/review_refusal.py" "$LOG_RW" "${REFUSAL_OF[@]}")"; then
        PROVIDER_REFUSED=true
        say "[$SELF_NAME] $REFUSAL"
    fi
    if [ "$PIN_KIND" = "1" ] && [ "$rc" = "0" ]; then
        NOW_ID="$(candidate_id)" || NOW_ID="unreadable"
        if [ "$NOW_ID" != "$LAUNCH_ID" ]; then
            rc=3
            say "[$SELF_NAME] INCOMPLETE -- the candidate changed while it was being reviewed (HEAD ${TREE_HEAD:0:10} -> ${NOW_ID:0:10}, or the index or the working tree moved)"
            say "[$SELF_NAME]   This pass read a candidate that no longer exists. Dispatch it again."
        fi
    fi
    # The receipt below says whether THIS wrapper checked the pass. The review
    # recorder credits a pass kind only against such a receipt with rc 0, so a
    # pass dispatched any other way, or one a lens was skipped in, earns nothing.
    PASS_CHECKED=false; PASS_HIGHEST=""
    if [ "$PIN_KIND" = "1" ]; then PASS_CHECKED=true; fi
    if [ "$PIN_KIND" = "1" ] && [ "$rc" = "0" ]; then
        # One read of the transcript answers both the lens verdicts and the highest level declared.
        PIN_MISSING="$(python3 "$PIN_TOOL" --verdicts "$KIND" --transcript "$LOG_RW" --paths-file0 "$PATHS_FILE" \
            --highest-file "$PATHS_FILE.highest" --scoped-file "$PATHS_FILE.scoped")"
        case "$?" in
            0) ;;
            1) rc=3
               say "[$SELF_NAME] INCOMPLETE -- the review gave no verdict line for: $(printf '%s' "$PIN_MISSING" | tr '\n' ' ')"
               say "[$SELF_NAME]   This pass does not count as clean. Dispatch it again." ;;
            *) rc=3
               say "[$SELF_NAME] INCOMPLETE -- the lens verdicts could not be checked" ;;
        esac
    fi
    # The worst level the review declares goes on the receipt: the commit gate
    # refuses a stamp whose pass ended at a blocking level, so a completion
    # that returned gaps cannot stand as the last word.
    if [ "$PIN_KIND" = "1" ] && [ "$rc" = "0" ]; then
        PASS_HIGHEST="$(cat "$PATHS_FILE.highest" 2>/dev/null)"
        [ -n "$PASS_HIGHEST" ] || {
            rc=3; PASS_HIGHEST=""
            say "[$SELF_NAME] INCOMPLETE -- the review has no HIGHEST: line (P1, P2, P3 or none)"; }
    fi
    # A scoped pass outside the kernel and boot tier counts the reviewer's SCOPED-HIGHEST (a declared P1 always
    # counts); the reviewer's own HIGHEST is kept beside it. A scoped pass that gives no such line is incomplete.
    if [ "$PIN_KIND" = "1" ] && [ "$rc" = "0" ] && [ "$SCOPED" = "1" ]; then
        # The scoped level comes from the same one read of the transcript as the lens verdicts and HIGHEST.
        if COUNTED="$(python3 "$SCOPE_TOOL" --scoped "$(cat "$PATHS_FILE.scoped" 2>/dev/null)" --declared "$PASS_HIGHEST" $([ "$COUNT_DEEP" = "1" ] && echo --deep))" && [ -n "$COUNTED" ]; then
            DECLARED_HIGHEST="$PASS_HIGHEST"; PASS_HIGHEST="$COUNTED"
            [ "$COUNTED" = "$DECLARED_HIGHEST" ] || say "[$SELF_NAME] counted $COUNTED (declared $DECLARED_HIGHEST): the rest the reviewer placed in settled code"
        else
            rc=3; PASS_HIGHEST=""
            say "[$SELF_NAME] INCOMPLETE -- the review gave no SCOPED-HIGHEST line for its fix range. Dispatch it again."
        fi
    fi
    # How the fallback ended without a review: what a stamp that goes without this pass has to name. A candidate that
    # moved is no such end: that pass is dispatched again.
    if [ -n "$REFUSALS" ] && [ "$rc" != "0" ] && [ "$(candidate_id 2>/dev/null)" = "$LAUNCH_ID" ]; then
        FALLBACK_END="no verdict"
        ! grep -qx "FALLBACK-END: no usage" "$LOG_RW" || FALLBACK_END="no usage"
        say "[$SELF_NAME] FALLBACK-END -- $FALLBACK_MODEL could not review this pass either ($FALLBACK_END): .claude/skills/three-pass-review.md says how the section is stamped without it"
    fi
    echo "Turn completed (rc=$rc)" >&"$LOGFD"
    PROMPT_SHA="$CALLER_PROMPT_SHA"
    # Bind historical reconciliation receipts to the reviewed historical endpoint (HIST_RECON_END),
    # never to a later unreviewed checkout HEAD. Live TREE_HEAD/TREE_INDEX/TREE_WORK remain for
    # checkout drift detection only. HIST_RECON_INDEX was already computed before launching the reviewer.
    REC_HEAD="$TREE_HEAD"
    REC_INDEX="$TREE_INDEX"
    REC_WORK="$TREE_WORK"
    REC_DIRTY_JSON="$DIRTY_JSON"
    REC_DIRTY_OVERFLOW="$DIRTY_OVERFLOW"
    REC_GEN_ONLY="${GENERATED_ONLY_DIRTY:-false}"
    if [ -n "${HIST_RECON_END:-}" ]; then
        if [ -z "${HIST_RECON_INDEX:-}" ]; then
            say "[$SELF_NAME] INCOMPLETE -- historical endpoint ${HIST_RECON_END:0:10} index digest missing; not crediting receipt"
            rc=3
        else
            REC_HEAD="$HIST_RECON_END"
            REC_INDEX="$HIST_RECON_INDEX"
            REC_WORK="e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
            REC_DIRTY_JSON="[]"
            REC_DIRTY_OVERFLOW="false"
            REC_GEN_ONLY="false"
        fi
    fi
    # The exact change this pass read (review_pin.diff_id: old and new blob of every path), so a reviewed range
    # cherry-picked or rebased unchanged can be matched to its receipt. Unread, it is left off: a receipt with no
    # diff_id covers only its own commit, as before.
    DIFF_ID=""
    if [ -n "${BASE_OID:-}" ] && [ -n "$REC_HEAD" ]; then
        ID_TOOL="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/review_pin.py"
        DIFF_ID="$(timeout -k 5 90 python3 "$ID_TOOL" --diff-id "$BASE_OID" "$REC_HEAD" 2>/dev/null)" || DIFF_ID=""
    fi
    # Written by a JSON serializer: a path or TODO name holding a quote, a
    # backslash or a newline must not produce a line no reader can parse.
    RECEIPT_WRITTEN=1
    python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/overnight/manifest-line.py" --append "$REVIEWS_DIR/manifest.jsonl" \
        "int:ts=$LAUNCH_TS" "kind=$KIND" "todo=$TODO_PATH" "opt:int:section=$SECTION" "jobId=direct:$STAMP-$$" \
        "logFile=$LOG_FILE" "prompt_sha256=$PROMPT_SHA" "head=$REC_HEAD" "index_tree=$REC_INDEX" \
        "worktree_sha256=$REC_WORK" "route=codex-dispatch.sh" "int:rc=$rc" "bool:pass_checked=$PASS_CHECKED" \
        "bool:provider_refused=$PROVIDER_REFUSED" \
        "opt:reviewer=$FALLBACK_MODEL" "opt:json:refusals=$REFUSALS" "opt:fallback_end=$FALLBACK_END" \
        "highest=$PASS_HIGHEST" "opt:declared_highest=$DECLARED_HIGHEST" "opt:fix_from=$([ "$SCOPED" = "1" ] && printf '%s' "$FIX_FROM")" \
        "opt:bool:deep=$([ "$KIND" != "plan" ] && { [ "$SECTION_DEEP" = "1" ] && echo true || echo false; })" \
        "opt:base=${BASE_OID:-}" "opt:diff_id=$DIFF_ID" "bool:done_file=true" \
        "opt:effort=$EFFORT" "opt:tier=$TIER" "opt:schedule=$SCHEDULE" \
        "opt:design_sha256=$DESIGN_SHA" "opt:redesign_of=$REDESIGN_OF" "opt:inherit_base=$INHERIT_BASE" \
        "opt:json:dirty_paths=$([ "$PIN_KIND" = "1" ] && printf '%s' "$REC_DIRTY_JSON")" \
        "opt:bool:dirty_overflow=$([ "$PIN_KIND" = "1" ] && printf '%s' "$REC_DIRTY_OVERFLOW")" \
        "opt:bool:generated_only_dirty=$([ "$PIN_KIND" = "1" ] && printf '%s' "$REC_GEN_ONLY")" \
        "opt:parent=${CODEX_BROKER_JOB:-}" "opt:parent_log=${CODEX_BROKER_LOG:-}" \
        || { say "[$SELF_NAME] the receipt could not be written to $REVIEWS_DIR/manifest.jsonl; a pass kind will not be credited"
             # A review with no receipt cannot be credited or found: report it
             # incomplete (rc 3, dispatched again), never as its own success.
             rc=3; }
    # What a plan, completion or reconciliation pass found missing is filed before the waiter is released, so the
    # writer reads the section with its new items.
    if [ "$rc" = "0" ] && [ "$PASS_CHECKED" = "true" ] && [ -n "$SECTION" ]; then
        # The reviewer's own level decides whether there is anything to file; the scoped level only decides
        # whether it blocks the stamp. The findings come from this pass's transcript: its receipt is not
        # complete until the .done file below is published.
        case "$KIND:${DECLARED_HIGHEST:-$PASS_HIGHEST}" in
            plan:P[123]|completion:P[123]|reconciliation:P[123])
                if [ -n "$HIST_RECON_END" ]; then
                    file_findings --gaps "$KIND" --transcript "$LOG_FILE" --head "$REC_HEAD"
                else
                    file_findings --gaps "$KIND" --transcript "$LOG_FILE" --head "$TREE_HEAD"
                fi ;;
        esac
    fi
    # Published LAST, after the receipt: the waiter ends on this file, never on
    # log text (a live review can print a line that looks like the one above),
    # and whoever it releases reads the receipt next.
    # Through a file created here under a fresh name (mktemp, exclusive): nothing
    # that took a shared temporary name, such as a FIFO, can hold the publication.
    # -T: the status is renamed onto that exact path, never into a directory there.
    if ! { done_tmp=$(mktemp "$LOG_FILE.done.XXXXXX") && echo "$rc" > "$done_tmp" \
           && mv -fT "$done_tmp" "$LOG_FILE.done"; }; then
        [ -n "${done_tmp:-}" ] && rm -f "$done_tmp"
        say "[$SELF_NAME] could not publish $LOG_FILE.done; a waiter on this log will report it stale"
        exit 75
    fi
    exit "$rc"
fi
# No writable reviews directory. A marked review would leave no receipt and no
# done file, so nothing could find or credit it: refuse it before it runs.
if [ "$KIND" != "direct" ]; then
    echo "[$SELF_NAME] BLOCK -- no writable reviews directory ($REVIEWS_DIR) to keep this review's transcript and receipt" >&2
    exit 2
fi
# An unmarked review with nowhere to keep a transcript: still one bounded pass with its own data, as above.
LOG_RW=""
# Everything the pass does in TMPDIR (its private .cp, never TMPDIR itself) happens inside the supervised worker,
# the prompt arriving on stdin: a TMPDIR on a stalled mount can then hold the pass only until its limit, never
# this dispatcher before the limit starts (performance review, 2026-11-23). Its output goes straight to stdout.
FALLBACK_SECS="${CODEX_REVIEW_MAX_SECS:-$PASS_LIMIT_SECS}"
[[ "$FALLBACK_SECS" =~ ^[1-9][0-9]{0,8}$ ]] || {
    say "[$SELF_NAME] BLOCK -- CODEX_REVIEW_MAX_SECS must be a whole number of seconds"; exit 2; }
printf '%s' "$PROMPT" | PASS_COMPANION="$COMPANION" PASS_DIR_LIB="$PASS_DIR_LIB" \
    python3 "$LIMITER" "$FALLBACK_SECS" '. "$PASS_DIR_LIB" && d="$(new_pass_dir "${TMPDIR:-/tmp}")" || exit 2
        trap "rm -rf -- \"\$d\"" EXIT
        p="$(cat && printf x)"
        env -u CODEX_COMPANION_APP_SERVER_ENDPOINT -u CODEX_COMPANION_APP_SERVER_PID_FILE \
            -u CODEX_COMPANION_APP_SERVER_LOG_FILE CLAUDE_PLUGIN_DATA="$d" TMPDIR="$d" \
            node "$PASS_COMPANION" adversarial-review -- "${p%x}"' 2>&1 &
PASS_SUPERVISOR=$!
wait "$PASS_SUPERVISOR"
rc=$?
PASS_SUPERVISOR=""
[ "$rc" != "124" ] || say "[$SELF_NAME] INCOMPLETE -- the pass ran past its ${FALLBACK_SECS}s limit and was ended"
exit "$rc"
