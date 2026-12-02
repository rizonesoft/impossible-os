#!/usr/bin/env bash
# loop.sh <data-dir>: the recorder, a permanent fixture run by the impossible-os-recorder systemd user
# service (watcher.sh install). A snapshot every 10 minutes; alerts go to alerts.log for check.sh.
# Stopping the service ends the whole cgroup, so no snapshot outlives it.
set -u
D=${1:?data dir}; HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
mkdir -p "$D"
while true; do
  out=$(timeout --foreground 300 python3 "$HERE/record.py" 2>>"$D/record.err")
  [ -n "$out" ] && printf '%s\n' "$out" | sed "s/^/$(date -Is) /" >> "$D/alerts.log"
  sleep 600
done
