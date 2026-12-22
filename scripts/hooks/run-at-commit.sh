#!/usr/bin/env bash
# run-at-commit.sh -- run a suite over a commit's files, not over the working tree.
#
#   bash scripts/hooks/run-at-commit.sh <commit> <script> [args...]
#
# A push is judged by what it pushes: on 2026-12-08 and 09 three pushes failed on
# text that nobody had committed. The commit's files are exported to a scratch
# tree and the script runs there (.githooks/lib/staged-tree.sh, whose deadline
# and cleanup this shares). It is a script of its own so that heavy.sh can queue
# it: the export and the deadline start once the job has its slot.
set -uo pipefail
[ "$#" -ge 2 ] || { echo "usage: run-at-commit.sh <commit> <script> [args...]" >&2; exit 64; }
COMMIT="$1"; shift
ROOT="$(git rev-parse --show-toplevel)" || exit 1
cd "$ROOT" || exit 1
GIT_DIR_ABS="$(git rev-parse --absolute-git-dir)" || exit 1
export GIT_INDEX_FILE="$GIT_DIR_ABS/index.run-at-commit.$$"
# shellcheck source=.githooks/lib/staged-tree.sh
. "$ROOT/.githooks/lib/staged-tree.sh"
RC=0
if git read-tree "$COMMIT^{commit}"; then
  run_on_staged_tree "$@" || RC=$?
else
  echo "run-at-commit: $COMMIT could not be read" >&2; RC=1
fi
rm -f -- "$GIT_INDEX_FILE"
exit "$RC"
