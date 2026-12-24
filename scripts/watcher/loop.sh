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
  # What main gained since the last look: was every item that left the open work done, carried or rightly excused?
  # It writes its own alerts, before it remembers where it stopped.
  timeout --foreground 1500 nice -n 19 python3 "$HERE/../item_fates.py" --since-last --state "$D" >/dev/null 2>>"$D/record.err" \
    || echo "$(date -Is) ALERT item fates did not finish; the same commits are read again next time (record.err)" >> "$D/alerts.log"
  # What GitHub and the build queue say: a main no build has passed, a line that stands still.
  timeout 300 python3 "$HERE/record.py" --family 2>>"$D/record.err" \
    | while IFS= read -r a; do printf '%s %s\n' "$(date -Is)" "$a" >> "$D/alerts.log"; done
  # What fills drive C. Each alert is written as it is found, so a pass that is cut off keeps what it saw.
  # No --foreground here: the limit has to end the du of that moment too.
  timeout 1500 nice -n 19 python3 "$HERE/record.py" --disk 2>>"$D/record.err" \
    | while IFS= read -r a; do printf '%s %s\n' "$(date -Is)" "$a" >> "$D/alerts.log"; done
  sleep 600
done
