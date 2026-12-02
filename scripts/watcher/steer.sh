#!/usr/bin/env bash
# steer.sh <main|lane-1|lane-2|lane-3> '<one-line instruction>'
#
# Types the instruction into the writer's own pane so it lands mid-turn. A lane_bus message alone does
# not: main reads its inbox only when a turn starts, and a run turn can last hours (measured 2026-12-02:
# two steers sat unread through a 3 h 20 m turn). Lanes go through `lane.sh send`, which routes to the
# lane's registered writer pane; main goes to the pane in the run's recorded session whose process is
# the writer, never the active pane of whatever the operator split there. Exits non-zero, and logs
# nothing, when the steer was not delivered.
set -u
T=${1:?target}; MSG="[Watcher] ${2:?message}"
case "$T" in main|lane-1|lane-2|lane-3) ;; *) echo "target must be main, lane-1, lane-2 or lane-3" >&2; exit 2 ;; esac
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
D=$ROOT/.claude/overnight/watcher
MSG=${MSG//$'\n'/ }

if [ "$T" = main ]; then
  { read -r SOCK; read -r SESS; } < "$ROOT/.claude/state/run-identity" 2>/dev/null || { echo "no run identity" >&2; exit 1; }
  PANE=$(tmux -S "$SOCK" list-panes -s -t "=$SESS" -F '#{pane_id} #{pane_current_command}' 2>/dev/null \
         | awk '$2 ~ /^(claude|node|agy)$/ {print $1; exit}')
  [ -n "$PANE" ] || { echo "no writer pane in run session $SESS" >&2; exit 1; }
  tmux -S "$SOCK" send-keys -t "$PANE" -l -- "$MSG" && tmux -S "$SOCK" send-keys -t "$PANE" Enter \
    || { echo "delivery to main failed" >&2; exit 1; }
  sleep 2
  tmux -S "$SOCK" capture-pane -p -t "$PANE" | grep -q 'Pasted text' && tmux -S "$SOCK" send-keys -t "$PANE" Enter
else
  out=$(cd "$ROOT" && bash scripts/lane.sh send "$T" "$MSG" 2>&1) || { echo "delivery to $T failed: $out" >&2; exit 1; }
  PANE=$(printf '%s' "$out" | grep -oE '%[0-9]+' | tail -1)
  # agy queues typed text until its current step ends; Alt+M sends it now.
  # Pane ids are per tmux server: find the server whose pane belongs to this lane's session.
  if [ -n "$PANE" ]; then
    sleep 1
    for sock in /tmp/tmux-"$(id -u)"/*; do
      tmux -S "$sock" list-panes -a -F '#{pane_id} #{session_name}' 2>/dev/null | grep -q "^$PANE impossible-os-$T-" \
        && { tmux -S "$sock" send-keys -t "$PANE" M-m; break; }
    done
  fi
fi
mkdir -p "$D"; printf '%s %s: %s\n' "$(date -Is)" "$T" "$2" >> "$D/steering.log"
echo "delivered to $T${PANE:+ ($PANE)}"
