#!/usr/bin/env bash
# lane-heartbeat.sh -- a lane's supervisor: one `lanes.py lane tick` a minute until the lane is disarmed.
#
#   bash scripts/overnight/lane-heartbeat.sh <main|lane-1..lane-8|lane-11..lane-14> [--once]
#
# Each tick reconciles the lane's record with what runs, recovers a dead writer with backoff, refreshes
# the lane's heartbeat on the bus, and nudges an idle writer when work waits (scripts/lanes.py
# life_tick). lane.sh start launches this in a tmux session of its own, tagged so reconcile finds it.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
LANE="${1:-}"
[ -n "$LANE" ] || { echo "usage: lane-heartbeat.sh <main|lane-1..lane-8|lane-11..lane-14> [--once]" >&2; exit 2; }
while :; do
  python3 "$ROOT/scripts/lanes.py" lane tick "$LANE"
  rc=$?
  [ "$rc" -eq 10 ] && exit 0                       # disarmed: the supervisor's job is over
  [ "${2:-}" = "--once" ] && exit "$rc"
  sleep "${LANE_HEARTBEAT_SECS:-60}"
done
