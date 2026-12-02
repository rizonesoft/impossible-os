#!/usr/bin/env bash
# check.sh: the watcher's one-call digest. New alerts since the last check, recorder health, the lane
# bus, and the last meaningful line of each session pane. Restarts the recorder service if it is down.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
D=$ROOT/.claude/overnight/watcher; S=/tmp/tmux-$(id -u)/default
cd "$ROOT" || exit 1
systemctl --user is-active -q impossible-os-recorder.service || { systemctl --user restart impossible-os-recorder.service; echo "RESTARTED recorder (was $(systemctl --user is-active impossible-os-recorder.service))"; }
n=$(cat "$D/.seen" 2>/dev/null || echo 0); t=$(wc -l < "$D/alerts.log" 2>/dev/null || echo 0)
[ "$t" -gt "$n" ] && sed -n "$((n+1)),${t}p" "$D/alerts.log" | cut -c27- | sort | uniq -c | cut -c1-200
echo "$t" > "$D/.seen"
timeout 30 python3 scripts/lane_bus.py status | grep -E 'lane-|ready'
for p in impossible-os-run $(tmux -S "$S" ls -F '#S' 2>/dev/null | grep -E '^impossible-os-lane-[0-9]-[0-9]' | grep -v heartbeat); do
  printf '%s: ' "${p%%-2026*}"
  tmux -S "$S" capture-pane -p -t "$p" | grep -vE '^\s*$|Tip:|Auto mode|^[─❯>]|esc to|shortcuts|bypass perm|CTX|queued messages' | tail -1 | cut -c1-150
done
