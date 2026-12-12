#!/usr/bin/env bash
# steer.sh <main|lane-1..lane-8|lane-11..lane-14> '<one-line instruction>'
#
# Types the instruction into the writer's own pane so it lands mid-turn. A lane_bus message alone does
# not: main reads its inbox only when a turn starts, and a run turn can last hours (measured 2026-12-02:
# two steers sat unread through a 3 h 20 m turn). Lanes go through `lane.sh send`, which routes to the
# lane's registered writer pane; main goes to the pane in the run's recorded session whose process is
# the writer, never the active pane of whatever the operator split there. Exits non-zero, and logs
# nothing, when the steer was not delivered.
set -u
T=${1:?target}; MSG="[Watcher] ${2:?message}"
case "$T" in main|lane-[1-8]|lane-1[1-4]) ;; *) echo "target must be main, lane-1 to lane-8 or lane-11 to lane-14" >&2; exit 2 ;; esac
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
D=$ROOT/.claude/overnight/watcher
MSG=${MSG//$'\n'/ }

# The writer's pane comes from its own record, checked alive in its session and running the writer
# (scripts/watcher/panes.py), never the first pane that looks like a writer: an operator split or a dead
# writer pane must not take a steer the log then calls delivered (Astra, 2026-12-02).
LINE=$(python3 "$HERE/panes.py" "$T") || { echo "no live writer pane for $T; not delivered" >&2; exit 1; }
IFS=$'\t' read -r _ SOCK SESS PANE <<< "$LINE"
if [ "$T" = main ]; then
  tmux -S "$SOCK" send-keys -t "$PANE" -l -- "$MSG" || { echo "delivery to main ($SESS $PANE) failed" >&2; exit 1; }
  # An Enter typed straight behind the text is read as part of the paste and leaves the steer in the input
  # box (2026-12-12: 25 minutes unsent), so let the paste settle, press Enter, and repeat it until the box
  # no longer holds the steer. Not sent after five tries is not delivered.
  sent=
  for _ in 1 2 3 4 5; do
    sleep 1
    tmux -S "$SOCK" send-keys -t "$PANE" Enter || break
    sleep 1
    tmux -S "$SOCK" capture-pane -p -t "$PANE" | python3 "$HERE/panes.py" --unsent '[Watcher]' || { sent=1; break; }
  done
  [ -n "$sent" ] || { echo "steer typed into main ($SESS $PANE) but not sent; not delivered" >&2; exit 1; }
else
  # lane.sh send routes to the lane's registered writer pane under the lane lock.
  out=$(cd "$ROOT" && bash scripts/lane.sh send "$T" "$MSG" 2>&1) || { echo "delivery to $T failed: $out" >&2; exit 1; }
  # agy queues typed text until its current step ends; Alt+M sends it now, to the same recorded pane.
  sleep 1
  tmux -S "$SOCK" send-keys -t "$PANE" M-m
fi
mkdir -p "$D"; printf '%s %s: %s\n' "$(date -Is)" "$T" "$2" >> "$D/steering.log"
echo "delivered to $T${PANE:+ ($PANE)}"
