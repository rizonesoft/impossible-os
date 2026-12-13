#!/usr/bin/env bash
# codex-lane.sh <N> start|attach|stop|status|install -- a Codex session beside the run on lane N's rows
# (operator, 2026-12-12, todo/answers.md Q143). The session is Codex on GPT-6.3 Astra at medium (from
# ~/.codex/config.toml), in ../impossible-os-lane-N-codex on a detached HEAD, with the brief
# docs/infrastructure/lane-prompts/lane-N-codex.md. It commits there and pushes to main itself under the push lock;
# Astra reviews every section through codex-dispatch.sh. Only the operator starts it; nothing restarts it. Lane 14
# writes with Codex inside the lane system (`lane.sh start lane-14`, engine codex in the lane map).
set -uo pipefail
N=${1:?usage: codex-lane.sh <lane number> start|attach|stop|status|install}; CMD=${2:-}
case "$N" in ''|*[!0-9]*) echo "lane number must be digits" >&2; exit 2 ;; esac
# The shortcut starts this script from the lane's own worktree, which start moves to origin/main, so a lane can
# start as soon as its commit is on main, never waiting for the run to pull it into the primary tree (2026-12-12:
# lanes 10, 14 and 5 each waited on that). bash reads a script as it runs, so it runs from a copy, never the file
# the checkout replaces.
if [ -z "${CODEX_LANE_COPY:-}" ]; then
  copy=$(mktemp) && cp "${BASH_SOURCE[0]}" "$copy" || exit 1
  CODEX_LANE_COPY=$copy CODEX_LANE_HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P) exec bash "$copy" "$@"
fi
trap 'rm -f "$CODEX_LANE_COPY"' EXIT
HERE=$CODEX_LANE_HERE
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
BRIEF=docs/infrastructure/lane-prompts/lane-$N-codex.md
WT=$(cd "$ROOT/.." && pwd -P)/impossible-os-lane-$N-codex
SESSION=impossible-os-lane-$N-codex
S=/tmp/tmux-$(id -u)/default
T() { tmux -S "$S" "$@"; }
Tb() { timeout 10 tmux -S "$S" "$@"; }   # start-up queries: a stalled server never hangs the start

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
    # Always through session-start: it makes the session, or checks that a running one still has its writer pane
    # recorded (a session without one is reported, never attached to as if the watcher could reach it).
    Tb has-session -t "=$SESSION" 2>/dev/null; up=$?
    [ "$up" -eq 124 ] && { echo "tmux did not answer within 10 s; $SESSION not started (status shows it later)" >&2; exit 1; }
    if [ "$up" -ne 0 ]; then
      worktree || exit 1
      [ -f "$WT/$BRIEF" ] || { echo "no brief for lane $N in its worktree: $BRIEF" >&2; exit 2; }
      # The Codex Stop hook (.codex/hooks.json) holds this writer while its checkout has work left, once Codex has
      # approved it (lanes section 47). Only a new session approves, bounded: timeout ends the helper and the
      # app-server in its process group. An approval that fails is said, never a refused start.
      timeout -k 5 25 python3 "$ROOT/scripts/codex-hook-trust.py" --root "$WT" \
        || echo "WARN: the Codex Stop hook is not approved for $WT; this lane can stop with work left" >&2
    fi
    {
      # One writer per lane number: lane.sh session-start makes the session under lane N's lifecycle lock, only when
      # the mapped lane N can be told to have no writer, and records the writer pane in it (scripts/watcher/panes.py
      # reads it); lane.sh start refuses in turn while this session runs. Either refusal stops here.
      (cd "$ROOT" && bash scripts/lane.sh session-start "lane-$N" "lane-$N-codex" "$WT" -- -e RUN_ENGINE=codex \
        -e "IMPOSSIBLE_OS_CODEX_WRITER=lane-$N" \
        "codex 'Read $BRIEF and work as it says.'") || exit 1
    }
    T attach -t "$SESSION" ;;
  attach) T attach -t "$SESSION" ;;
  stop) T kill-session -t "$SESSION" 2>/dev/null; echo "lane $N (Codex) stopped (its worktree stays: $WT)" ;;
  status)
    Tb has-session -t "=$SESSION" 2>/dev/null && echo "session: alive" || echo "session: dead or not answering"
    [ -e "$WT" ] && echo "worktree: $WT at $(git -C "$WT" log --oneline -1 2>/dev/null)" || echo "worktree: none" ;;
  install) bash "$HERE/shortcut.sh" "$N" ;;
  *) sed -n 2,8p "$0"; exit 2 ;;
esac
