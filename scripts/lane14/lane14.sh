#!/usr/bin/env bash
# lane14.sh -- lane 14, the Codex lane: a Codex session beside the run (GPT-6.3 Astra at medium, from ~/.codex/config.toml) that builds
# focus-plan phases 4 and 5 (the Windows 11 desktop base and the SDK import) in its own worktree.
#
#   bash scripts/lane14/lane14.sh start      # worktree + session (tmux), then attach
#   bash scripts/lane14/lane14.sh attach     # attach to the live session
#   bash scripts/lane14/lane14.sh stop       # stop the session (the worktree and its work stay)
#   bash scripts/lane14/lane14.sh status
#   bash scripts/lane14/lane14.sh install    # the "Impossible OS Lane 14 Codex" shortcut
#
# Operator, 2026-12-12 (todo/answers.md Q141): a session beside the run until the temporary-lanes section of the lanes roadmap makes it a lane-system worker. It works in
# ../impossible-os-lane-14 on a detached HEAD, commits there and pushes to main itself (CLAUDE.md, The Run:
# another session beside the run). Its brief is docs/infrastructure/lane-prompts/lane-14.md. Only the operator
# starts it; nothing restarts it.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
WT=$(cd "$ROOT/.." && pwd -P)/impossible-os-lane-14
SESSION=impossible-os-lane-14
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
    echo "lane 14 worktree has work in it; left as it is:"; git -C "$WT" status --short | head -10
  fi
}

case "${1:-}" in
  start)
    Tb has-session -t "=$SESSION" 2>/dev/null; up=$?
    [ "$up" -eq 124 ] && { echo "tmux did not answer within 10 s; $SESSION not started (status shows it later)" >&2; exit 1; }
    if [ "$up" -ne 0 ]; then
      worktree || exit 1
      # The writer's pane is recorded in the session (scripts/watcher/panes.py reads it), as the run records its own.
      P=$(Tb new-session -d -P -F '#{pane_id}' -s "$SESSION" -x 200 -y 50 -c "$WT" -e RUN_ENGINE=codex \
        "codex 'Read docs/infrastructure/lane-prompts/lane-14.md and work as it says.'" \
        \; set-environment -t "=$SESSION" -F IMPOSSIBLE_OS_WRITER_PANE '#{pane_id}')
      [[ "$P" =~ ^%[0-9]+$ ]] || { echo "$SESSION could not be made, or tmux did not answer (it may already exist: status shows it); not started" >&2; exit 1; }
      # Recorded by the same tmux command that made the session, so there is no window for an unrecorded writer;
      # the record is read back, and a writer started without it is reported, never called removed.
      [ "$(Tb show-environment -t "=$SESSION" IMPOSSIBLE_OS_WRITER_PANE 2>/dev/null)" = "IMPOSSIBLE_OS_WRITER_PANE=$P" ] \
        || { echo "$SESSION started but its writer pane is not recorded: stop it (stop) and start it again" >&2; exit 1; }
    fi
    T attach -t "$SESSION" ;;
  attach) T attach -t "$SESSION" ;;
  stop) T kill-session -t "$SESSION" 2>/dev/null; echo "lane 14 stopped (its worktree stays: $WT)" ;;
  status)
    Tb has-session -t "=$SESSION" 2>/dev/null && echo "session: alive" || echo "session: dead or not answering"
    [ -e "$WT" ] && echo "worktree: $WT at $(git -C "$WT" log --oneline -1 2>/dev/null)" || echo "worktree: none" ;;
  install) bash "$HERE/shortcut.sh" ;;
  *) sed -n 2,14p "$0"; exit 2 ;;
esac
