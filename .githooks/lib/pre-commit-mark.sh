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

# Called first thing in pre-commit, before any early exit: an empty commit runs it too.
mark_pre_commit_ran() {
    printf '%s\n' "$PPID" > "$(pre_commit_mark_path "$PPID")" 2>/dev/null || true
}
