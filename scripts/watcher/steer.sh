#!/usr/bin/env bash
# steer.sh <main|lane-1..lane-8> '<one-line instruction>'
#
# Types the instruction into the writer's own pane so it lands mid-turn. A lane_bus message alone does
# not: main reads its inbox only when a turn starts, and a run turn can last hours (measured 2026-12-02:
# two steers sat unread through a 3 h 20 m turn). Lanes go through `lane.sh send`, which routes to the
# lane's registered writer pane; main goes to the pane in the run's recorded session whose process is
# the writer, never the active pane of whatever the operator split there. Exits non-zero, and logs
# nothing, when the steer was not delivered.
set -u
T=${1:?target}; MSG="[Watcher] ${2:?message}"
case "$T" in main|lane-[1-8]) ;; *) echo "target must be main or lane-1 to lane-8" >&2; exit 2 ;; esac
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
  tmux -S "$SOCK" send-keys -t "$PANE" -l -- "$MSG" && tmux -S "$SOCK" send-keys -t "$PANE" Enter \
    || { echo "delivery to main ($SESS $PANE) failed" >&2; exit 1; }
  sleep 2
  tmux -S "$SOCK" capture-pane -p -t "$PANE" | grep -q 'Pasted text' && tmux -S "$SOCK" send-keys -t "$PANE" Enter
else
  # lane.sh send routes to the lane's registered writer pane under the lane lock.
  out=$(cd "$ROOT" && bash scripts/lane.sh send "$T" "$MSG" 2>&1) || { echo "delivery to $T failed: $out" >&2; exit 1; }
  # agy queues typed text until its current step ends; Alt+M sends it now, to the same recorded pane. Only an agy
  # lane gets it: a Codex lane (lanes 4, 5 and 6) takes the message as typed.
  ENGINE=$(python3 -c 'import sys, tomllib
print(tomllib.load(open(sys.argv[1], "rb")).get("lane", {}).get(sys.argv[2], {}).get("engine", "agy"))' \
    "$ROOT/.conclave/lanes.toml" "$T" 2>/dev/null || echo agy)
  if [ "$ENGINE" = agy ]; then sleep 1; tmux -S "$SOCK" send-keys -t "$PANE" M-m; fi
fi
mkdir -p "$D"; printf '%s %s: %s\n' "$(date -Is)" "$T" "$2" >> "$D/steering.log"
echo "delivered to $T${PANE:+ ($PANE)}"
