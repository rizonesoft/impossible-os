#!/usr/bin/env bash
# mechanics.sh -- lane 10, the mechanics lane: a session beside the run that builds the lane and integrator
# machinery (todo/lane-test-plan.md) in its own worktree, so the run on main stays on product.
#
#   bash scripts/mechanics/mechanics.sh start [--engine agy|claude]   # worktree + session (tmux), then attach
#   bash scripts/mechanics/mechanics.sh attach     # attach to the live session
#   bash scripts/mechanics/mechanics.sh stop       # stop the session (the worktree and its work stay)
#   bash scripts/mechanics/mechanics.sh status
#   bash scripts/mechanics/mechanics.sh install    # the "Impossible OS Lane 10 Mechanics (Neon)" shortcut
#
# The writer is Antigravity on Gemini 4 Neon at medium effort, as lanes 1 to 3 (operator, 2026-12-12: lane 10 moved
# from Claude to Neon); --engine claude starts Claude Code on Opus instead. The engine only picks the writer: the
# brief, the gates and Astra's review are the same for both (CLAUDE.md, Two engines, one gate set).
#
# Operator, 2026-12-12 (todo/answers.md Q140): a session beside the run, not a lane-system worker. It works in
# ../impossible-os-mechanics on a detached HEAD, commits there and pushes to main itself (CLAUDE.md, The Run:
# another session beside the run). Its brief is docs/infrastructure/lane-prompts/mechanics.md. Only the operator
# starts it; nothing restarts it.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
WT=$(cd "$ROOT/.." && pwd -P)/impossible-os-mechanics
SESSION=impossible-os-mechanics
S=/tmp/tmux-$(id -u)/default
T() { tmux -S "$S" "$@"; }
Tb() { timeout 10 tmux -S "$S" "$@"; }   # start-up queries: a stalled server never hangs the start

# The worktree is kept between sessions. A clean one is moved to origin/main at start; one with work in it is
# left as it is and reported, never reset.
worktree() {
  git -C "$ROOT" fetch -q origin main || { echo "could not fetch origin/main" >&2; return 1; }
  if [ ! -d "$WT/.git" ] && [ ! -f "$WT/.git" ]; then
    git -C "$ROOT" worktree add -q --detach "$WT" origin/main || return 1
  elif [ -z "$(git -C "$WT" status --porcelain)" ]; then
    git -C "$WT" checkout -q --detach origin/main || return 1
  else
    echo "mechanics worktree has work in it; left as it is:"; git -C "$WT" status --short | head -10
  fi
}

BRIEF='Read docs/infrastructure/lane-prompts/mechanics.md and work as it says.'
# writer <engine>: the command line that starts lane 10's writer, printed for tmux (scripts/tests/test_mechanics_launcher.py).
writer() {
  case "$1" in
    agy) printf '%s' "env RUN_ENGINE=agy RUN_MODEL=gemini-4-neon-medium agy --model=gemini-4-neon-medium --effort=medium --dangerously-skip-permissions --prompt-interactive='$BRIEF'" ;;
    claude) printf '%s' "env RUN_ENGINE=claude claude --dangerously-skip-permissions --model opus '$BRIEF'" ;;
    *) echo "unknown engine '$1' (agy or claude)" >&2; return 2 ;;
  esac
}

case "${1:-}" in
  writer) writer "${2:-agy}" ;;
  start)
    engine=agy
    [ "${2:-}" = --engine ] && engine=${3:-}
    cmd=$(writer "$engine") || exit 2
    if [ "$engine" = agy ] && ! command -v agy >/dev/null 2>&1; then
      echo "REFUSED: agy is not on PATH ($PATH). Start from a login shell (bash -l)." >&2; exit 1
    fi
    Tb has-session -t "=$SESSION" 2>/dev/null; up=$?
    [ "$up" -eq 124 ] && { echo "tmux did not answer within 10 s; $SESSION not started (status shows it later)" >&2; exit 1; }
    if [ "$up" -ne 0 ]; then
      worktree || exit 1
      # The writer's pane is recorded in the session (scripts/watcher/panes.py reads it), as the run records its own.
      P=$(Tb new-session -d -P -F '#{pane_id}' -s "$SESSION" -x 200 -y 50 -c "$WT" \
        "$cmd" \
        \; set-environment -t "=$SESSION" -F IMPOSSIBLE_OS_WRITER_PANE '#{pane_id}')
      [[ "$P" =~ ^%[0-9]+$ ]] || { echo "$SESSION could not be made, or tmux did not answer (it may already exist: status shows it); not started" >&2; exit 1; }
      # Recorded by the same tmux command that made the session, so there is no window for an unrecorded writer;
      # the record is read back, and a writer started without it is reported, never called removed.
      [ "$(Tb show-environment -t "=$SESSION" IMPOSSIBLE_OS_WRITER_PANE 2>/dev/null)" = "IMPOSSIBLE_OS_WRITER_PANE=$P" ] \
        || { echo "$SESSION started but its writer pane is not recorded: stop it (stop) and start it again" >&2; exit 1; }
    fi
    T attach -t "$SESSION" ;;
  attach) T attach -t "$SESSION" ;;
  stop) T kill-session -t "$SESSION" 2>/dev/null; echo "mechanics lane stopped (its worktree stays: $WT)" ;;
  status)
    Tb has-session -t "=$SESSION" 2>/dev/null && echo "session: alive" || echo "session: dead or not answering"
    [ -e "$WT" ] && echo "worktree: $WT at $(git -C "$WT" log --oneline -1 2>/dev/null)" || echo "worktree: none" ;;
  install) bash "$HERE/shortcut.sh" ;;
  *) sed -n 2,22p "$0"; exit 2 ;;
esac
