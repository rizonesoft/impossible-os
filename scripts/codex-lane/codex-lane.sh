#!/usr/bin/env bash
# codex-lane.sh <N> start|attach|stop|status|install -- a Codex session beside the run on lane N's rows
# (operator, 2026-12-12, todo/answers.md Q143). The session is Codex on GPT-6.3 Astra at medium (from
# ~/.codex/config.toml), in ../impossible-os-lane-N-codex on a detached HEAD, with the brief
# docs/infrastructure/lane-prompts/lane-N-codex.md. It commits there and pushes to main itself under the push lock;
# Astra reviews every section through codex-dispatch.sh. Only the operator starts it; nothing restarts it. Lane 14
# keeps its own launcher (scripts/lane14/lane14.sh).
set -uo pipefail
N=${1:?usage: codex-lane.sh <lane number> start|attach|stop|status|install}; CMD=${2:-}
case "$N" in ''|*[!0-9]*) echo "lane number must be digits" >&2; exit 2 ;; esac
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
BRIEF=docs/infrastructure/lane-prompts/lane-$N-codex.md
[ -f "$ROOT/$BRIEF" ] || { echo "no brief for lane $N: $BRIEF" >&2; exit 2; }
WT=$(cd "$ROOT/.." && pwd -P)/impossible-os-lane-$N-codex
SESSION=impossible-os-lane-$N-codex
S=/tmp/tmux-$(id -u)/default
T() { tmux -S "$S" "$@"; }

# The worktree is kept between sessions. A clean one is moved to origin/main at start; one with work in it is
# left as it is and reported, never reset.
worktree() {
  git -C "$ROOT" fetch -q origin main || { echo "could not fetch origin/main" >&2; return 1; }
  if [ ! -e "$WT/.git" ]; then
    git -C "$ROOT" worktree add -q --detach "$WT" origin/main || return 1
  elif [ -z "$(git -C "$WT" status --porcelain)" ]; then
    git -C "$WT" checkout -q --detach origin/main || return 1
  else
    echo "lane $N worktree has work in it; left as it is:"; git -C "$WT" status --short | head -10
  fi
}

case "$CMD" in
  start)
    if ! T has-session -t "$SESSION" 2>/dev/null; then
      worktree || exit 1
      T new-session -d -s "$SESSION" -x 200 -y 50 -c "$WT" -e RUN_ENGINE=codex \
        "codex 'Read $BRIEF and work as it says.'"
    fi
    T attach -t "$SESSION" ;;
  attach) T attach -t "$SESSION" ;;
  stop) T kill-session -t "$SESSION" 2>/dev/null; echo "lane $N (Codex) stopped (its worktree stays: $WT)" ;;
  status)
    T has-session -t "$SESSION" 2>/dev/null && echo "session: alive" || echo "session: dead"
    [ -e "$WT" ] && echo "worktree: $WT at $(git -C "$WT" log --oneline -1 2>/dev/null)" || echo "worktree: none" ;;
  install) bash "$HERE/shortcut.sh" "$N" ;;
  *) sed -n 2,8p "$0"; exit 2 ;;
esac
