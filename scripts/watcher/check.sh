#!/usr/bin/env bash
# check.sh: the watcher's one-call digest. New alerts since the last check, recorder health,
# every listed session that has no live writer, and the last meaningful line of each live writer's pane. Restarts the recorder service if it is down.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
D=$ROOT/.claude/overnight/watcher
cd "$ROOT" || exit 1
systemctl --user is-active -q impossible-os-recorder.service || { systemctl --user restart impossible-os-recorder.service; echo "RESTARTED recorder (was $(systemctl --user is-active impossible-os-recorder.service))"; }
n=$(cat "$D/.seen" 2>/dev/null || echo 0); t=$(wc -l < "$D/alerts.log" 2>/dev/null || echo 0)
[ "$t" -gt "$n" ] && sed -n "$((n+1)),${t}p" "$D/alerts.log" | cut -c27- | sort | uniq -c | cut -c1-200
echo "$t" > "$D/.seen"
# Requests between the projects that need a follow-up: unread, taken and left, shipped without an answer, not adopted.
timeout 60 python3 "$HERE/request_ledger.py" --stale || echo "ALERT request_ledger.py --stale failed: requests are not followed"
# What the operator gets from each desktop shortcut, opened from Windows, before anything is reported as working.
timeout 100 python3 "$HERE/operator_view.py" || echo "ALERT operator_view.py failed: no shortcut was checked"
# One snapshot of every listed session (scripts/watcher/panes.py --status, from .conclave/sessions.toml): each row
# with no live writer (stopped, unresolved) is printed, and each live writer's last line is read
# from the socket and pane that same row names, never from a second lookup that a writer could leave in between.
# Each writer's own pane on its own socket, never the selected pane of a session on the default server: a
# custom-socket run, or an operator split, must not hide the writer's last line.
rows=$(python3 "$HERE/panes.py" --status) || echo "ALERT panes.py --status failed: the sessions cannot be listed"
printf '%s\n' "$rows" | bash "$HERE/digest-rows.sh"
