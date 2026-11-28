#!/usr/bin/env bash
# lane-heartbeat.sh -- per-lane health, lease heartbeat refresh, and crash/idle supervisor.
#
#   bash scripts/overnight/lane-heartbeat.sh <lane> [--once]
#
# Keeps `<lane>.json` (or `bus/main.json` for Orchestrator) fresh within `stale_secs`,
# restarts dead sessions with exponential backoff while `sessions/<lane>/armed` exists,
# and nudges idle sessions when direct bus work or ready handoffs are waiting.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
cd "$ROOT" || exit 1
# shellcheck source=scripts/overnight/run-common.sh
. "$ROOT/scripts/overnight/run-common.sh"
# shellcheck source=scripts/overnight/lane-writer.sh
. "$ROOT/scripts/overnight/lane-writer.sh"

LANE="${1:-}"
[ -n "$LANE" ] || { echo "usage: lane-heartbeat.sh <main|lane-1|lane-2|lane-3> [--once]" >&2; exit 2; }
ONCE="${2:-}"

STATE_BASE="$(run_xdg_state_home)/impossible-os/lanes"
SDIR="$STATE_BASE/sessions/$LANE"
HSTATE="$SDIR/heartbeat-state"
mkdir -p "$SDIR"

TICK_SECS="${LANE_HEARTBEAT_SECS:-60}"
IDLE_SECS="${LANE_IDLE_SECS:-900}"
MAX_BACKOFF_SECS=3600

case "$LANE" in
  main|lane-1|lane-2|lane-3) ;;
  *) echo "unknown lane: $LANE" >&2; exit 2 ;;
esac
# The writer's tmux session is the one lane.sh recorded for this launch (sessions/<lane>/tmux-session).
writer_session_target() {
  local s=""
  [ -s "$SDIR/tmux-session" ] && s="$(tr -d '[:space:]' < "$SDIR/tmux-session" 2>/dev/null)"
  [ -n "$s" ] && run_target "$s"
}

state_get() { awk -v k="$1" '$1==k{print $2}' "$HSTATE" 2>/dev/null | tail -1; }
state_set() {
  { grep -v "^$1 " "$HSTATE" 2>/dev/null || true; echo "$1 $2"; } > "$HSTATE.tmp"
  mv "$HSTATE.tmp" "$HSTATE"
}

# True when a writable client is attached, or when that cannot be told (a failed query never reads as
# "nobody is there").
someone_attached() {
  local clients target
  target="$(writer_session_target)" || return 0
  clients="$(tmux list-clients -t "$target" -F '#{client_readonly}' 2>/dev/null)" || return 0
  printf '%s\n' "$clients" | grep -qx 0
}

transcript_idle_seconds() {
  local tp="" sid=""
  if [ -s "$SDIR/transcript-path" ]; then
    tp="$(cat "$SDIR/transcript-path" 2>/dev/null || true)"
  elif [ -s "$SDIR/session-id" ]; then
    sid="$(cat "$SDIR/session-id" 2>/dev/null || true)"
    [ -n "$sid" ] && tp="${RUN_AGY_BRAIN_DIR:-$HOME/.gemini/antigravity-cli/brain}/$sid/.system_generated/logs/transcript.jsonl"
  fi
  if [ -n "$tp" ] && [ -f "$tp" ]; then
    echo $(( $(date +%s) - $(stat -c %Y "$tp") ))
    return 0
  fi
  if [ -f "$SDIR/armed" ]; then
    echo $(( $(date +%s) - $(stat -c %Y "$SDIR/armed") ))
    return 0
  fi
  echo 0
}

has_pending_work() {
  python3 - "$ROOT" "$LANE" <<'PY' 2>/dev/null
import json, subprocess, sys
res = subprocess.run(
    [sys.executable, f"{sys.argv[1]}/scripts/lane_bus.py", "--repo-root", sys.argv[1], "poll", sys.argv[2], "--json"],
    capture_output=True, text=True, timeout=10,
)
if res.returncode != 0:
    sys.exit(1)
data = json.loads(res.stdout or "{}")
pending = bool(data.get("unread_count", 0) > 0 or data.get("ready_handoffs"))
sys.exit(0 if pending else 1)
PY
}

_recover_lane() {
  local now="$1"
  local deaths wait_until backoff restart_rc=0
  deaths="$(state_get deaths)"; deaths="${deaths:-0}"
  wait_until="$(state_get wait_until)"; wait_until="${wait_until:-0}"
  [ "$now" -ge "$wait_until" ] || return 0
  deaths=$((deaths + 1))
  backoff=$(( TICK_SECS * (2 ** (deaths > 5 ? 5 : deaths)) ))
  [ "$backoff" -gt "$MAX_BACKOFF_SECS" ] && backoff="$MAX_BACKOFF_SECS"
  state_set deaths "$deaths"
  state_set wait_until "$((now + backoff))"
  state_set last_restart "$now"
  if ! bash "$ROOT/scripts/lane.sh" _restart "$LANE" >>"$SDIR/heartbeat.log" 2>&1; then
    restart_rc=1
    printf '%s restart failed for %s\n' "$(date -Is)" "$LANE" >>"$SDIR/heartbeat.log"
  fi
  if [ "$restart_rc" -ne 0 ] || [ "$deaths" -ge 2 ]; then
    python3 - "$SDIR/health.json" "$LANE" "$deaths" "$restart_rc" <<'PY' >>"$SDIR/heartbeat.log" 2>&1 || true
import json, os, sys, time
out_path, lane, deaths_s, rrc_s = sys.argv[1:5]
data = {
    "lane": lane, "pid": None, "alive": False, "idle_secs": 0,
    "deaths": int(deaths_s or 0), "attached": False,
    "recovery_failed": (rrc_s != "0" or int(deaths_s or 0) >= 2), "updated_at": time.time(),
}
tmp = out_path + f".{os.getpid()}.tmp"
with open(tmp, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2, sort_keys=True)
    fh.write("\n")
os.replace(tmp, out_path)
PY
    if [ "$LANE" != "main" ] && [ "$(state_get escalated_failure)" != "1" ]; then
      if IMPOSSIBLE_OS_LANE_ROLE=orchestrator IMPOSSIBLE_OS_LANE=main python3 "$ROOT/scripts/lane_bus.py" --repo-root "$ROOT" message main --to main --kind heal --summary "Lane $LANE crash/restart failure ($deaths death(s))" >>"$SDIR/heartbeat.log" 2>&1; then
        state_set escalated_failure 1
      fi
    fi
  fi
  return 0
}

tick() {
  # Disarmed: exit and leave lane ownership alone. Only the lock holder that stopped the writer
  # (lane.sh stop, or start's rollback) clears it, and only once the writer is confirmed gone.
  [ -f "$SDIR/armed" ] || return 10

  local now pane_pid="" pane_id="" wrc=0
  now="$(date +%s)"
  # Liveness is the recorded writer PID with its start time (lane-writer.sh), never a pane listing.
  # This check only decides whether to ask for recovery; lane.sh _restart re-checks under the lane lock.
  pane_pid="$(lane_writer_check "$SDIR")" || wrc=$?
  if [ "$wrc" -eq 1 ] || [ "$wrc" -eq 3 ]; then
    printf '%s writer %s for %s is gone -- triggering recovery\n' "$(date -Is)" "${pane_pid:-(none recorded)}" "$LANE" >>"$SDIR/heartbeat.log"
    _recover_lane "$now"
    return 0
  fi
  if [ "$wrc" -eq 2 ]; then
    printf '%s writer state for %s is uncertain; treating it as alive\n' "$(date -Is)" "$LANE" >>"$SDIR/heartbeat.log"
    pane_pid=""
  fi
  local sess_t=""
  sess_t="$(writer_session_target)" || sess_t=""
  if [ -n "$sess_t" ] && tmux has-session -t "$sess_t" 2>/dev/null && ! run_verify_session_owner "$sess_t" >>"$SDIR/heartbeat.log" 2>&1; then
    printf '%s session ownership check failed for %s (%s)\n' "$(date -Is)" "$LANE" "$sess_t" >>"$SDIR/heartbeat.log"
    return 1
  fi
  [ -s "$SDIR/pane-id" ] && pane_id="$(tr -d '[:space:]' < "$SDIR/pane-id" 2>/dev/null || true)"
  [[ "$pane_id" == %* ]] || pane_id=""
  if [ -n "$pane_pid" ]; then
    if python3 "$ROOT/scripts/lane_bus.py" --repo-root "$ROOT" beat "$LANE" --pid "$pane_pid" >>"$SDIR/heartbeat.log" 2>&1; then
      local last
      last="$(state_get last_restart)"
      if [ -n "$last" ] && [ $((now - last)) -ge "$MAX_BACKOFF_SECS" ]; then
        state_set deaths 0; state_set wait_until 0; state_set last_restart ""; state_set escalated_failure 0
      fi
    else
      printf '%s beat failed for %s (pid=%s)\n' "$(date -Is)" "$LANE" "$pane_pid" >>"$SDIR/heartbeat.log"
    fi
  fi

  if [ "$LANE" = main ]; then
    if ! python3 "$ROOT/scripts/lane_bus.py" --repo-root "$ROOT" reap-stale --apply >>"$SDIR/heartbeat.log" 2>&1; then
      printf '%s reap-stale failed for %s\n' "$(date -Is)" "$LANE" >>"$SDIR/heartbeat.log"
    fi
  fi

  local deaths idle attached=0
  deaths="$(state_get deaths)"; deaths="${deaths:-0}"
  idle="$(transcript_idle_seconds)"
  someone_attached && attached=1
  if ! python3 - "$SDIR/health.json" "$LANE" "${pane_pid:-}" "$idle" "$deaths" "$attached" <<'PY' >>"$SDIR/heartbeat.log" 2>&1
import json, os, sys, time
out_path, lane, pid_s, idle_s, deaths_s, attached_s = sys.argv[1:7]
data = {
    "lane": lane,
    "pid": int(pid_s) if pid_s.isdigit() else None,
    "alive": bool(pid_s),
    "idle_secs": int(idle_s or 0),
    "deaths": int(deaths_s or 0),
    "attached": attached_s == "1",
    "updated_at": time.time(),
}
tmp = out_path + f".{os.getpid()}.tmp"
with open(tmp, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2, sort_keys=True)
    fh.write("\n")
os.replace(tmp, out_path)
PY
  then
    printf '%s health.json write failed for %s\n' "$(date -Is)" "$LANE" >>"$SDIR/heartbeat.log"
  fi

  # Nudge only a writer known to be running, through lane.sh (the same locked route as send, which
  # re-checks attachment with a successful client listing right before it sends).
  if [ "$wrc" -eq 0 ] && [ "$idle" -ge "$IDLE_SECS" ] && ! someone_attached && has_pending_work; then
    if ! bash "$ROOT/scripts/lane.sh" _nudge "$LANE" "Check scripts/lane_bus.py poll $LANE --ack and continue the lane loop." >>"$SDIR/heartbeat.log" 2>&1; then
      printf '%s idle nudge not sent for %s\n' "$(date -Is)" "$LANE" >>"$SDIR/heartbeat.log"
    fi
  fi
  return 0
}

if [ "$ONCE" = "--once" ]; then
  tick
  rc=$?
  [ "$rc" -eq 10 ] && exit 0
  exit "$rc"
fi

# Register this heartbeat's own PID under the lane lock before the first tick, so a launcher
# interrupted after tmux started it still leaves it recorded (lane.sh start waits on the same lock).
mkdir -p "$STATE_BASE/locks"
if ! { exec 9>>"$STATE_BASE/locks/$LANE.lock" && flock -w 60 9 && lane_proc_record "$SDIR/heartbeat" "$$"; }; then
  printf '%s heartbeat could not register itself for %s\n' "$(date -Is)" "$LANE" >>"$SDIR/heartbeat.log"
  exit 1
fi
exec 9>&-

while :; do
  tick
  [ $? -eq 10 ] && exit 0
  sleep "$TICK_SECS"
done
