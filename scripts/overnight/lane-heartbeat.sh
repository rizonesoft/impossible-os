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
  main) SESS="impossible-os-orchestrator" ;;
  lane-1|lane-2|lane-3) SESS="impossible-os-$LANE" ;;
  *) echo "unknown lane: $LANE" >&2; exit 2 ;;
esac
SESS_T="$(run_target "$SESS")"

state_get() { awk -v k="$1" '$1==k{print $2}' "$HSTATE" 2>/dev/null | tail -1; }
state_set() {
  { grep -v "^$1 " "$HSTATE" 2>/dev/null || true; echo "$1 $2"; } > "$HSTATE.tmp"
  mv "$HSTATE.tmp" "$HSTATE"
}

someone_attached() {
  tmux list-clients -t "$SESS_T" -F '#{client_readonly}' 2>/dev/null | grep -qx 0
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
  if [ ! -f "$SDIR/armed" ]; then
    if [ "$LANE" = main ]; then
      rm -f "$STATE_BASE/bus/main.json"
    else
      python3 "$ROOT/scripts/lanes.py" clear "$LANE" >/dev/null 2>&1 || true
    fi
    return 10
  fi

  local now pane_pid
  now="$(date +%s)"
  if ! tmux has-session -t "$SESS_T" 2>/dev/null; then
    _recover_lane "$now"
    return 0
  fi

  if ! run_verify_session_owner "$SESS_T" >>"$SDIR/heartbeat.log" 2>&1; then
    printf '%s session ownership check failed for %s (%s)\n' "$(date -Is)" "$LANE" "$SESS_T" >>"$SDIR/heartbeat.log"
    return 1
  fi

  local target_pane="" env_pane="" pane_list="" pane_info="" pane_id="" pane_pid="" pane_dead="" f1="" rest="" matched=""
  if env_pane="$(tmux show-environment -t "$SESS_T" IMPOSSIBLE_OS_WRITER_PANE 2>/dev/null || true)" \
     && [[ "$env_pane" == IMPOSSIBLE_OS_WRITER_PANE=* ]]; then
    target_pane="${env_pane#IMPOSSIBLE_OS_WRITER_PANE=}"
  fi
  if [ -z "$target_pane" ] && [ -s "$SDIR/pane-id" ]; then
    target_pane="$(tr -d '[:space:]' < "$SDIR/pane-id" 2>/dev/null || true)"
  fi
  if ! pane_list="$(tmux list-panes -s -t "$SESS_T" -F '#{pane_id} #{pane_pid} #{pane_dead}' 2>>"$SDIR/heartbeat.log")"; then
    printf '%s tmux list-panes failed for %s -- retrying on next tick\n' "$(date -Is)" "$SESS_T" >>"$SDIR/heartbeat.log"
    return 0
  fi
  if [[ "$target_pane" == %* ]]; then
    while IFS= read -r pane_info; do
      [ -n "$pane_info" ] || continue
      read -r f1 pane_pid pane_dead _ <<< "$pane_info"
      if [ "$f1" = "$target_pane" ]; then
        pane_id="$f1"
        matched=1
        break
      fi
    done <<< "$pane_list"
    if [ -z "$matched" ] || [ "${pane_dead:-0}" = "1" ]; then
      printf '%s pinned writer pane %s missing or dead (dead=%s) in %s -- triggering recovery\n' "$(date -Is)" "$target_pane" "${pane_dead:-missing}" "$SESS_T" >>"$SDIR/heartbeat.log"
      _recover_lane "$now"
      return 0
    fi
  else
    local line_cnt=0
    line_cnt="$(printf '%s\n' "$pane_list" | grep -c '[^[:space:]]' || true)"
    if [ "$line_cnt" -eq 1 ]; then
      pane_info="$(printf '%s\n' "$pane_list" | grep '[^[:space:]]' | head -n1)"
      read -r f1 rest pane_dead _ <<< "$pane_info"
      if [[ "$f1" == %* ]]; then
        pane_id="$f1"
        pane_pid="$rest"
      else
        pane_pid="$f1"
        pane_dead="$rest"
      fi
      if [ "${pane_dead:-0}" = "1" ]; then
        printf '%s writer pane %s is dead in %s -- triggering recovery\n' "$(date -Is)" "${pane_id:-unknown}" "$SESS_T" >>"$SDIR/heartbeat.log"
        _recover_lane "$now"
        return 0
      fi
    elif [ "$line_cnt" -gt 1 ]; then
      printf '%s multiple panes (%s) in %s without IMPOSSIBLE_OS_WRITER_PANE; skipping beat/nudge\n' "$(date -Is)" "$line_cnt" "$SESS_T" >>"$SDIR/heartbeat.log"
    fi
  fi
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

  if [ -n "$pane_id" ] && [ "$idle" -ge "$IDLE_SECS" ] && ! someone_attached && has_pending_work; then
    # Re-check session ownership and interactive attachment immediately before sending keys to pinned pane ID.
    if run_verify_session_owner "$SESS_T" >>"$SDIR/heartbeat.log" 2>&1 && ! someone_attached; then
      if tmux list-panes -s -t "$SESS_T" -F '#{pane_id}' 2>>"$SDIR/heartbeat.log" | grep -qx "$pane_id"; then
        if ! tmux send-keys -t "$pane_id" -l -- "Check scripts/lane_bus.py poll $LANE --ack and continue the lane loop." \; send-keys -t "$pane_id" Enter >>"$SDIR/heartbeat.log" 2>&1; then
          printf '%s idle nudge send-keys failed for %s (%s)\n' "$(date -Is)" "$LANE" "$pane_id" >>"$SDIR/heartbeat.log"
        fi
      else
        printf '%s idle nudge aborted for %s: captured pane %s vanished\n' "$(date -Is)" "$LANE" "$pane_id" >>"$SDIR/heartbeat.log"
      fi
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

while :; do
  tick
  [ $? -eq 10 ] && exit 0
  sleep "$TICK_SECS"
done
