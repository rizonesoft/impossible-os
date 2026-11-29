# shellcheck shell=bash
# .githooks/lib/pre-commit-mark.sh -- prove to prepare-commit-msg that pre-commit ran.
#
# `git commit --no-verify` (or -n) skips pre-commit and commit-msg, and nothing in the
# command line can be trusted to show it: bash can spell -n in endless ways ($'\x2dn',
# a heredoc, a substitution), and a reading of the command is only ever a guess. git
# itself knows. prepare-commit-msg still runs under --no-verify, and both hooks are
# children of the same git process, so pre-commit records that process's id here and
# prepare-commit-msg refuses a `git commit` whose id is not on record.

# One record per git process (`pre-commit.ran.<pid>`): with a single shared file, a second commit started while
# the first's pre-commit was still running (about ten minutes with the runner suite) overwrote the first's id, and
# the first commit was refused although its pre-commit ran and passed (2026-11-29, three times in one evening, two
# sessions committing to one checkout). The record still names the git process, so --no-verify is still refused.
pre_commit_mark_path() {
    printf '%s/pre-commit.ran.%s' "$(git rev-parse --git-dir)" "${1:-$PPID}"
}

# A process's start identity: field 22 of /proc/<pid>/stat (start time in clock ticks since boot), else what `ps`
# reports (macOS, Git for Windows). With the PID it names one process lifetime: a marker a failed pre-commit left
# behind cannot be read as its own by a later git process that reuses the PID. The comm field is skipped by
# cutting after its closing parenthesis, since a command name may hold spaces.
proc_start() {
    local stat
    if stat="$(cat "${PREPARE_COMMIT_MSG_PROC_ROOT:-/proc}/$1/stat" 2>/dev/null)"; then
        stat="${stat##*) }"
        # shellcheck disable=SC2086  # word splitting is the point: the fields after comm
        set -- $stat
        printf '%s' "${20:-}"
    else
        ps -o lstart= -p "$1" 2>/dev/null | tr -s ' ' | sed 's/^ //; s/ $//'
    fi
}

# Called first thing in pre-commit, before any early exit: an empty commit runs it too. The record is written under a
# name outside the `pre-commit.ran.*` glob and renamed into place, so a concurrent commit's sweep never sees it
# half-written (an empty record it would take for a stale one and remove).
mark_pre_commit_ran() {
    local mark tmp start
    start="$(proc_start "$PPID")"
    # No start identity (no /proc and no usable ps) means no record: a bare PID could be inherited by a later process
    # that reuses it. prepare-commit-msg then refuses, which is the safe direction on such a host.
    [ -n "$start" ] || return 0
    mark="$(pre_commit_mark_path "$PPID")"
    tmp="$(git rev-parse --git-dir)/pre-commit.writing.$$"
    if printf '%s %s\n' "$PPID" "$start" > "$tmp" 2>/dev/null; then
        mv -f "$tmp" "$mark" 2>/dev/null || rm -f "$tmp"
    else
        rm -f "$tmp"
    fi
}
