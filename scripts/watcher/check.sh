#!/usr/bin/env bash
# check.sh: the watcher's one-call digest. New alerts since the last check, recorder health, the lane
# bus, every registered number that has no live writer, and the last meaningful line of each live writer's pane. Restarts the recorder service if it is down.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
D=$ROOT/.claude/overnight/watcher
cd "$ROOT" || exit 1
systemctl --user is-active -q impossible-os-recorder.service || { systemctl --user restart impossible-os-recorder.service; echo "RESTARTED recorder (was $(systemctl --user is-active impossible-os-recorder.service))"; }
n=$(cat "$D/.seen" 2>/dev/null || echo 0); t=$(wc -l < "$D/alerts.log" 2>/dev/null || echo 0)
[ "$t" -gt "$n" ] && sed -n "$((n+1)),${t}p" "$D/alerts.log" | cut -c27- | sort | uniq -c | cut -c1-200
echo "$t" > "$D/.seen"
timeout 30 python3 scripts/lane_bus.py status | grep -E 'lane-|ready'
# One snapshot of every registered number (scripts/watcher/panes.py --status, from scripts/lane_registry.py): each row
# with no live writer (stopped, unresolved, retired, missing) is printed, and each live writer's last line is read
# from the socket and pane that same row names, never from a second lookup that a writer could leave in between.
# Each writer's own pane on its own socket, never the selected pane of a session on the default server: a
# custom-socket run, or an operator split, must not hide the writer's last line.
rows=$(python3 "$HERE/panes.py" --status) || echo "ALERT panes.py --status failed: the registered lanes cannot be listed"
stalled=""
while IFS=$'\t' read -r num name kind state sock pane; do
  [ -n "$num" ] || continue
  if [ "$state" != live ]; then
    printf '%s %s (%s): %s\n' "$num" "$name" "$kind" "$state"
    continue
  fi
  printf '%s %s: ' "$num" "$name"
  # A server that timed out once in this digest is not asked again (one stalled server costs one timeout).
  case " $stalled " in *" $sock "*) echo "(server $sock did not answer earlier in this check)"; continue ;; esac
  line=$(timeout 10 tmux -S "$sock" capture-pane -p -t "$pane" 2>/dev/null); rc=$?
  [ "$rc" -eq 124 ] && stalled="$stalled $sock"
  [ "$rc" -eq 0 ] || { echo "(pane $pane could not be captured)"; continue; }
  printf '%s\n' "$line" | grep -vE '^\s*$|Tip:|Auto mode|^[─❯>]|esc to|shortcuts|bypass perm|CTX|queued messages' | tail -1 | cut -c1-150
done <<< "$rows"
