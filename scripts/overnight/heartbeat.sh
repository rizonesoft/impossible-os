#!/usr/bin/env bash
# heartbeat.sh -- checks the run's one session from outside. Frozen: a run may not edit it.
#
# Relaunching is not how this design works, so all of this is only for faults:
#   dead session    restart it with --resume, backing off if it keeps dying
#   idle session    nudge it, unless someone is attached; this also clears a finished
#                   usage-limit wait
#   no ship in 6 h  supervisor.py alerts, and the session is told to find out why
#
# bash heartbeat.sh --once runs one check (tests use this). Without it, every 5 minutes.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
cd "$ROOT" || exit 1
# shellcheck source=scripts/overnight/run-common.sh
. "$ROOT/scripts/overnight/run-common.sh"
STATE=".claude/overnight/heartbeat-state"
TICK_SECS="${HEARTBEAT_TICK_SECS:-300}"
# A whole number of seconds from 1 to 99999, normalized to plain decimal once here, so every later use (the minimum
# tick check, the deadline arithmetic) reads the same number: bash would read a zero-padded 0180 as octal.
case "$TICK_SECS" in
  [0-9]|[0-9][0-9]|[0-9][0-9][0-9]|[0-9][0-9][0-9][0-9]|[0-9][0-9][0-9][0-9][0-9]) TICK_SECS=$((10#$TICK_SECS)) ;;
  *) TICK_SECS=0 ;;
esac
if [ "$TICK_SECS" -lt 1 ]; then
  echo "heartbeat: HEARTBEAT_TICK_SECS='${HEARTBEAT_TICK_SECS:-}' is not a whole number of seconds from 1 to 99999; using 300" >&2
  TICK_SECS=300
fi
IDLE_SECS="${HEARTBEAT_IDLE_SECS:-2700}"       # longer than any bounded tool call
MAX_BACKOFF_SECS=3600
mkdir -p "$(dirname "$STATE")"

idle_seconds() {
  # This session's own transcript, or the launch time if it has not written one yet.
  # An attended session writing beside it says nothing about this run.
  local transcript; transcript="$(run_transcript)"
  [ -f "$transcript" ] || transcript="$RUN_SESSION_ID_FILE"
  [ -f "$transcript" ] || { echo 0; return; }
  echo $(( $(date +%s) - $(stat -c %Y "$transcript") ))
}

state_get() { awk -v k="$1" '$1==k{print $2}' "$STATE" 2>/dev/null | tail -1; }
state_set() {
  { grep -v "^$1 " "$STATE" 2>/dev/null; echo "$1 $2"; } > "$STATE.tmp"
  mv "$STATE.tmp" "$STATE"
}

RUN_T="$(run_target "$RUN_SESSION")"
# A person attached may be mid-sentence, and Enter would send their half-typed prompt.
# A read-only viewer (`run.sh watch`) cannot type, so it does not count:
# a watch window left open must not switch the nudges off.
# True when a writable client is attached, or when that cannot be told: a failed query never reads as
# "nobody is there", so no nudge lands on an operator's unfinished input.
# Every tmux call on the loop and nudge path is bounded, so a tmux server that stops answering can never hold a
# tick: a query that times out is an unavailable pane or session, and an unacknowledged send is undelivered. (The
# liveness checks keep plain tmux: a timeout there would read as a dead writer and restart a live run.)
# Each call is capped at the smaller of HEARTBEAT_TMUX_SECS and what is left of the tick (tick_left), so a slow
# server answering every call just in time cannot carry the tick past its deadline, and it goes to the run's own
# recorded server (RUN_TMUX_SOCKET, as run-common's tmux function does), never the ambient one.
HEARTBEAT_TMUX_SECS="${HEARTBEAT_TMUX_SECS:-10}"
# Only a plain positive integer of at most five digits (1 to 99999) is a valid setting: 0 or 00 would mean "no
# limit" to timeout, a fraction or an oversized number would defeat the comparison. Anything else is replaced by 10.
case "$HEARTBEAT_TMUX_SECS" in
  [1-9]|[1-9][0-9]|[1-9][0-9][0-9]|[1-9][0-9][0-9][0-9]|[1-9][0-9][0-9][0-9][0-9]) ;;
  *) echo "heartbeat: HEARTBEAT_TMUX_SECS='$HEARTBEAT_TMUX_SECS' is not a whole number of seconds from 1 to 99999; using 10" >&2
     HEARTBEAT_TMUX_SECS=10 ;;
esac
# What is left of the tick in hundredths of a second, from the fractional uptime (tick_left rounds the clock down
# to whole seconds, so it can report a second that is only partly there). The deadline is a whole second.
tick_left_cs() {
  local up int frac
  [ -n "$TICK_DEADLINE" ] || { printf '%s' 99999900; return; }
  if read -r up _ < /proc/uptime 2>/dev/null && [ "${up#*.}" != "$up" ]; then
    int="${up%%.*}"; frac="${up#*.}00"; frac="${frac:0:2}"
    printf '%s' "$(( TICK_DEADLINE * 100 - (10#$int * 100 + 10#$frac) ))"
  else
    printf '%s' "$(( (TICK_DEADLINE - $(date +%s)) * 100 ))"
  fi
}
tmuxq() {
  local secs left cs grace=1 rc=0
  cs="$(tick_left_cs)"
  [ "$cs" -gt 0 ] || return 124
  left=$(( cs / 100 ))
  # The time left in the tick, shortened to the setting when that is smaller (the setting is validated above).
  # A client that ignores TERM (or is stopped) is KILLed a grace after it, and TERM plus grace never pass the tick:
  # with two seconds or more left the grace is 1 s and the TERM comes a second early when the tick bounds it;
  # below that, TERM and grace share what is left (to the hundredth). Either expiry is a failed query, reported as 124.
  if [ "$cs" -lt 200 ]; then
    secs="$(printf '%d.%02d' $(( cs / 2 / 100 )) $(( cs / 2 % 100 )))"
    grace="$secs"
    [ "$cs" -ge 2 ] || return 124
  else
    secs="$left"
    [ "$HEARTBEAT_TMUX_SECS" -lt "$secs" ] && secs="$HEARTBEAT_TMUX_SECS"
    [ "$secs" -ge "$left" ] && secs=$(( left - 1 ))
  fi
  if [ -n "${RUN_TMUX_SOCKET:-}" ]; then
    timeout -k "$grace" "$secs" tmux -S "$RUN_TMUX_SOCKET" "$@" || rc=$?
  else
    timeout -k "$grace" "$secs" tmux "$@" || rc=$?
  fi
  [ "$rc" -eq 137 ] && rc=124
  return "$rc"
}
someone_attached() {
  local clients
  clients="$(tmuxq list-clients -t "$RUN_T" -F '#{client_readonly}' 2>/dev/null)" || return 0
  printf '%s\n' "$clients" | grep -qx 0
}
# The writer pane a nudge goes to, or nothing: the session's recorded pane, else its only pane.
writer_pane() {
  local env_pane="" target_pane="" panes="" pane_cnt=0
  if env_pane="$(tmuxq show-environment -t "$RUN_T" IMPOSSIBLE_OS_WRITER_PANE 2>/dev/null || true)" \
     && [[ "$env_pane" == IMPOSSIBLE_OS_WRITER_PANE=* ]]; then
    target_pane="${env_pane#IMPOSSIBLE_OS_WRITER_PANE=}"
  fi
  if [ -z "$target_pane" ] && [ -s .claude/state/run-pane-id ]; then
    target_pane="$(tr -d '[:space:]' < .claude/state/run-pane-id 2>/dev/null || true)"
  fi
  panes="$(tmuxq list-panes -s -t "$RUN_T" -F '#{pane_id}' 2>/dev/null || true)"
  if [ -n "$target_pane" ]; then
    printf '%s\n' "$panes" | grep -qx "$target_pane" || return 1
    printf '%s' "$target_pane"
    return 0
  fi
  pane_cnt="$(printf '%s\n' "$panes" | grep -c '^%' || true)"
  [ "$pane_cnt" -eq 1 ] || return 1
  printf '%s\n' "$panes" | grep '^%' | head -n1 | tr -d '\n'
}
# The sessions that show pane `$1`'s window, one per line: its own, any grouped with it, any it is linked into.
# Window id first in each row, since a session name may hold spaces or format characters (send_guard escapes them).
# The whole listing is read and its exit status checked before any name is emitted: a listing cut short would leave
# out a session a writable client is attached through, and the guard would not see that client.
sessions_showing() {
  local win line rows
  win="$(tmuxq display -p -t "$1" '#{window_id}' 2>/dev/null)" || return 1
  [ -n "$win" ] || return 1
  rows="$(tmuxq list-windows -a -F '#{window_id} #{session_name}' 2>/dev/null)" || return 1
  while IFS= read -r line; do
    [ "${line%% *}" = "$win" ] && printf '%s\n' "${line#* }"
  done <<< "$rows"
  return 0
}
# The server-side condition for typing into the writer pane: no attached (not a transient command client), writable
# client whose session is one of `$@` (the sessions showing the pane's window), and the pane ready for typed input:
# input not disabled (select-pane -d drops a paste but still consumes the buffer), not in a mode such as copy mode
# (its key table would swallow the Enter), and not synchronized with a sibling (tmux would broadcast the Enter to it;
# a window whose only pane is the writer has no sibling to receive it).
# Session names are escaped for the format (`##`, `#,`, `#}`), so any name, spaces included, matches exactly.
# Refuses (exit 1) only when no session shows the window.
send_guard() {
  local n cond="" c
  [ "$#" -gt 0 ] || return 1
  for n in "$@"; do
    [ -n "$n" ] || return 1
    n="${n//\#/##}"; n="${n//,/#,}"; n="${n//\}/#\}}"
    c="#{==:#{client_session},$n}"
    if [ -z "$cond" ]; then cond="$c"; else cond="#{||:$cond,$c}"; fi
  done
  printf '%s' "#{&&:#{==:#{L:#{?#{&&:#{m:*attached*,#{client_flags}},#{&&:#{==:#{client_readonly},0},$cond}},X,}},},#{&&:#{==:#{pane_input_off},0},#{&&:#{==:#{pane_in_mode},0},#{||:#{==:#{synchronize-panes},0},#{==:#{window_panes},1}}}}}"
}
# The ownership check run-common provides, with every tmux call it makes bounded like tmuxq (by the tick's time left),
# for the delivery path only: run-common's tmux is shadowed for the call and restored after, so a stalled server
# during a nudge fails the check instead of holding the tick. Expiry is a refused send.
# The ownership check nudge delivery makes: run-common's verifier, run whole in a child shell in a session of its
# own (setsid), given what is left of the tick and at most OWNER_CHECK_SECS. On expiry the whole session is killed,
# so nothing it started (its git lookups, its tmux clients, the timeout groups tmuxq makes inside it) outlives the
# check; on completion any leftover in it goes the same way. Inside, every tmux call is bounded like tmuxq, and a
# timeout is never an answer: run-common's verifier would read a failed lookup as "no such session" (and pass) or
# take its legacy path and write an ownership marker. So the first timed-out call fails the check and every tmux
# call after it is refused. The verifier makes most of its calls inside $( ... ), so that record is a file.
# The ownership check's cap: 30 s, or a whole number from 1 to 30 in HEARTBEAT_OWNER_CHECK_SECS (tests shorten
# it); anything else is 30, so the setting can only shorten the cap.
OWNER_CHECK_SECS="${HEARTBEAT_OWNER_CHECK_SECS:-30}"
case "$OWNER_CHECK_SECS" in
  [1-9]|[12][0-9]|30) ;;
  *) OWNER_CHECK_SECS=30 ;;
esac
# A stop (TERM, INT, or HUP when run.sh stop closes the heartbeat's tmux pane) during the check is only recorded by
# its handler, which is armed before anything is allocated or started: there is no moment where a stop can skip the
# cleanup. Every way out of owner_ok goes through owner_end, which kills the check's session, removes its directory,
# restores the heartbeat's handlers and then delivers a recorded stop as it arrived. The check is also
# self-sufficient: its in-session watchdog kills the whole session and removes the directory at the deadline, so
# it ends on time and leaves nothing even if this heartbeat is killed outright.
OWNER_STOP=""
owner_end() {   # $1: the result; uses owner_ok's cpid, dir and saved handlers
  # The child itself first (it may not have made its session yet), then everything in its session, then reap it.
  [ -n "${cpid:-}" ] && kill -KILL "$cpid" 2>/dev/null
  [ -n "${cpid:-}" ] && pkill -KILL -s "$cpid" 2>/dev/null
  [ -n "${cpid:-}" ] && wait "$cpid" 2>/dev/null
  [ -n "${dir:-}" ] && rm -rf "$dir"
  if [ -n "$prev_term" ]; then eval "$prev_term"; else trap - TERM; fi
  if [ -n "$prev_int" ]; then eval "$prev_int"; else trap - INT; fi
  if [ -n "$prev_hup" ]; then eval "$prev_hup"; else trap - HUP; fi
  if [ -n "$OWNER_STOP" ]; then
    local s="$OWNER_STOP"
    OWNER_STOP=""
    kill "-$s" "$$"
  fi
  return "$1"
}
owner_ok() {
  local left dir="" rc=0 cpid="" deadline prev_term prev_int prev_hup
  prev_term="$(trap -p TERM)"; prev_int="$(trap -p INT)"; prev_hup="$(trap -p HUP)"
  OWNER_STOP=""
  trap 'OWNER_STOP=TERM' TERM
  trap 'OWNER_STOP=INT' INT
  trap 'OWNER_STOP=HUP' HUP
  left="$(tick_left)"
  [ "$left" -gt 0 ] || { owner_end 1; return; }
  [ "$left" -gt "$OWNER_CHECK_SECS" ] && left="$OWNER_CHECK_SECS"   # a check takes milliseconds; a stall gets 30 s
  [ -z "$OWNER_STOP" ] || { owner_end 1; return; }
  dir="$(mktemp -d "${TMPDIR:-/tmp}/heartbeat-owner.XXXXXX")" || { owner_end 1; return; }
  # LIFECYCLE-WAIVER: setsid scopes one bounded ownership check so it can be killed whole; it relaunches nothing.
  setsid env OWNER_CHECK_LEFT="$left" OWNER_DIR="$dir" OWNER_TIMEOUT_FLAG="$dir/timed-out" \
    RUN_TMUX_SOCKET="${RUN_TMUX_SOCKET:-}" TICK_DEADLINE="$TICK_DEADLINE" HEARTBEAT_TMUX_SECS="$HEARTBEAT_TMUX_SECS" bash -c "
      ( sleep \"\$OWNER_CHECK_LEFT\"; rm -rf \"\$OWNER_DIR\"; pkill -KILL -s 0 ) </dev/null >/dev/null 2>&1 &
      $(declare -f run_verify_session_owner tmuxq tick_left tick_left_cs mono_now)
      tmux() {
        [ ! -e \"\$OWNER_TIMEOUT_FLAG\" ] || return 124
        local r=0
        tmuxq \"\$@\" || r=\$?
        [ \"\$r\" -eq 124 ] && : > \"\$OWNER_TIMEOUT_FLAG\"
        return \"\$r\"
      }
      run_verify_session_owner \"\$1\"" _ "$RUN_T" >/dev/null 2>&1 &
  cpid=$!
  deadline=$(( $(mono_now) + left ))
  while kill -0 "$cpid" 2>/dev/null; do
    if [ -n "$OWNER_STOP" ] || [ "$(mono_now)" -ge "$deadline" ]; then
      owner_end 1
      return
    fi
    sleep 0.2
  done
  wait "$cpid" 2>/dev/null || rc=$?
  [ -e "$dir/timed-out" ] && rc=1
  [ "$rc" -eq 0 ] && [ "$(tick_left)" -gt 0 ] || rc=1
  owner_end "$rc"
}
# Type `$1` into the writer pane, after the owner and attached-client checks, and again right before sending.
# `$2` is the predicate that must still hold at that moment (a function name). Exit 0 only when it was typed.
deliver() {
  local pane_id
  owner_ok || return 1
  someone_attached && return 1
  "$2" || return 1
  pane_id="$(writer_pane)" || return 1
  "$2" || return 1                       # the slow probe first, then the checks a person can change by attaching
  owner_ok || return 1
  someone_attached && return 1
  tmuxq list-panes -s -t "$RUN_T" -F '#{pane_id}' 2>/dev/null | grep -qx "$pane_id" || return 1
  # The last check and the send are one tmux command, evaluated by the server against the writer pane itself
  # (send_guard): it types the text only if no attached writable client is in a session that shows the pane's
  # window (the run's own session, a session grouped with it, or one the window is linked into) and the pane's
  # input is not disabled. So a person attaching after the shell-side checks, a writable client taking a viewer's
  # place, or one in a grouped session never has the nudge appended to what they are typing. Delivery is
  # acknowledged positively: if-shell must succeed and the buffer must be gone from a server that answered
  # (paste-buffer -d consumes it only when it runs), else nothing was typed.
  local buf="heartbeat-nudge-$$" bufs guard
  local -a names=()
  local found
  found="$(sessions_showing "$pane_id")" || return 1
  mapfile -t names <<< "$found"
  guard="$(send_guard "${names[@]}")" || return 1
  tmuxq set-buffer -b "$buf" -- "$1" 2>/dev/null || return 1
  if ! tmuxq if-shell -t "$pane_id" -F "$guard" \
      "paste-buffer -b $buf -d -t $pane_id ; send-keys -t $pane_id Enter" 2>/dev/null; then
    tmuxq delete-buffer -b "$buf" 2>/dev/null || true
    return 1
  fi
  bufs="$(tmuxq list-buffers -F '#{buffer_name}' 2>/dev/null)" || return 1
  if printf '%s\n' "$bufs" | grep -qx "$buf"; then
    tmuxq delete-buffer -b "$buf" 2>/dev/null || true
    return 1
  fi
  return 0
}
still_idle() { [ "$(idle_seconds)" -ge "$IDLE_SECS" ]; }   # the supervisor call took time
nudge() { deliver "$1" still_idle; }
# A busy session the loop check says is repeating (the smart-mechanics work): its own predicate, no progress for 45
# minutes (no commit, review receipt or todo/ change), rechecked before delivery; the idle clock is not read,
# since a looping session keeps its transcript fresh. It never restarts or stops anything.
# A monotonic clock (seconds since boot), which a wall-clock adjustment cannot move; `date` where there is no
# /proc. Tick deadlines are kept on it.
mono_now() {
  local up
  if read -r up _ < /proc/uptime 2>/dev/null; then printf '%s' "${up%%.*}"; else date +%s; fi
}
TICK_DEADLINE=""
# Seconds left in the current tick (a large number outside a tick).
tick_left() {
  if [ -n "$TICK_DEADLINE" ]; then printf '%s' "$(( TICK_DEADLINE - $(mono_now) ))"; else printf '%s' 999999; fi
}
still_no_progress() {   # only a confirmed "none" (exit 3); a probe that failed is unknown and sends nothing
  local rc=0 left
  left="$(tick_left)"
  [ "$left" -gt 5 ] || return 1          # no time left in this tick: no nudge, the next tick asks again
  [ "$left" -gt 120 ] && left=120
  timeout "$left" python3 scripts/overnight/loop_detect.py progress >/dev/null 2>&1 || rc=$?
  [ "$rc" -eq 3 ]
}
# The nudge goes only to the session the judge looked at: check() records its session id and writer pane before the
# judge call, and delivery requires both unchanged (a run restarted meanwhile is a different session).
LOOP_SID=""; LOOP_PANE=""
run_session_id() { local id; id="$(cat "$RUN_SESSION_ID_FILE" 2>/dev/null || true)"; printf '%s' "${id//[[:space:]]/}"; }
still_the_judged_session() {
  [ -n "$LOOP_SID" ] && [ "$(run_session_id)" = "$LOOP_SID" ] && [ "$(writer_pane 2>/dev/null)" = "$LOOP_PANE" ]
}
still_looping() { still_the_judged_session && still_no_progress && still_the_judged_session; }
loop_nudge() { deliver "$1" still_looping; }

# ack_own_start: a start that launched with no heartbeat before it created this one, so it got as far as both
# sessions and only missed its commit: this heartbeat makes it, under the lock (a start still running holds the
# lock until it commits, and its record is gone by then). Its deadline ends with this function, so nothing
# after it runs under one.
ack_own_start() {
  own_start_record || return 0
  # shellcheck disable=SC2034  # read by run-common's lock helper through bash's dynamic scope
  local RUN_CMD_DEADLINE RUN_TMUX_RETURN=1
  # shellcheck disable=SC2034
  RUN_CMD_DEADLINE="$(( $(date +%s) + $(tick_left) ))"
  run_acquire_main_lock || return 0
  if own_start_record; then run_commit_start; fi
  run_release_main_lock
}
own_start_record() {
  [ "$(run_op_get op)" = start ] && [ "$(run_op_get launched)" = 1 ] && [ "$(run_op_get heart_before)" != 1 ] \
    && [ "$(run_op_get committed)" != 1 ]
}

check() {
  # Stopped by an operator, or finished: the heartbeat's job is over.
  [ -f "$RUN_MARKER" ] || return 10
  [ -f .claude/state/sequencer-fixpoint ] && return 10
  # A stop was asked for and did not finish (section 82): the heartbeat's job is over whether or not the writer
  # is still alive, and the next start or stop finishes it.
  [ "$(run_op_get op)" = stop ] && return 10
  ack_own_start
  # A bounded run that shipped its sections is finished. The session stays open to talk to.
  if python3 .claude/hooks/run_phase_guard.py ship-limit-reached 2>/dev/null; then
    bash scripts/overnight/notify.sh "$ROOT" info "The run shipped its sections and stopped." >/dev/null 2>&1 || true
    return 10
  fi
  local now idle; now="$(date +%s)"
  if ! tmux has-session -t "$RUN_T" 2>/dev/null; then
    local deaths wait_until
    deaths="$(state_get deaths)"; deaths="${deaths:-0}"
    wait_until="$(state_get wait_until)"; wait_until="${wait_until:-0}"
    [ "$now" -ge "$wait_until" ] || return 0
    # Everything under the lock is bounded by what is left of this tick, and a tmux call that runs out returns
    # (RUN_TMUX_RETURN) rather than ending the heartbeat, so a stalled server never holds the runner lock.
    # shellcheck disable=SC2034  # read by run-common's tmux and lock helpers through bash's dynamic scope
    local RUN_CMD_DEADLINE RUN_TMUX_RETURN=1 wst=0
    # shellcheck disable=SC2034
    RUN_CMD_DEADLINE="$(( $(date +%s) + $(tick_left) ))"
    if ! run_acquire_main_lock; then
      return 0
    fi
    # A start or stop another command left unfinished (section 82). This heartbeat never settles one that would
    # end a session (it could be this heartbeat's own). A stop was asked for, so the heartbeat's job is over
    # and the next start or stop finishes it. A start is settled here when that ends no session: one that
    # committed only missed its last steps, and one that launched nothing is rolled back without a kill. A
    # start that launched and did not commit is left for the next command, and nothing is relaunched over it.
    if [ -f "$RUN_OP_FILE" ]; then
      if [ "$(run_op_get op)" = stop ]; then run_release_main_lock; return 10; fi
      # Settled here when that cannot end this heartbeat's session: the start committed, launched nothing, or
      # found this heartbeat already there (rollback never ends a heartbeat that was there before the start).
      local settle=0
      if [ "$(run_op_get op)" = start ]; then
        if [ "$(run_op_get committed)" = 1 ] || [ "$(run_op_get launched)" != 1 ] \
            || [ "$(run_op_get heart_before)" = 1 ]; then settle=1; fi
      fi
      if [ "$settle" -eq 0 ] || ! run_reconcile; then
        run_release_main_lock
        return 0
      fi
    fi
    if [ ! -f "$RUN_MARKER" ] || [ -f .claude/state/sequencer-fixpoint ]; then
      run_release_main_lock
      return 10
    fi
    # Relaunch only when run.sh start would admit the run: the four lanes judged by their records
    # (run_check_four_lane_conflict), never by the name of a tmux session.
    if ! run_check_four_lane_conflict >/dev/null 2>&1; then
      run_release_main_lock
      return 0
    fi
    run_session_state "$RUN_T" || wst=$?
    if [ "$wst" -ne 1 ]; then                 # alive again, or cannot be told: nothing is relaunched
      run_release_main_lock
      return 0
    fi
    deaths=$((deaths + 1))
    local backoff=$(( TICK_SECS * (2 ** (deaths > 5 ? 5 : deaths)) ))
    [ "$backoff" -gt "$MAX_BACKOFF_SECS" ] && backoff="$MAX_BACKOFF_SECS"
    state_set deaths "$deaths"
    state_set wait_until "$((now + backoff))"
    state_set last_restart "$now"
    if run_launch resume; then
      run_release_main_lock
      bash scripts/overnight/notify.sh "$ROOT" critical "The run's session died and was restarted (death $deaths)." >/dev/null 2>&1 || true
    else
      run_release_main_lock
      bash scripts/overnight/notify.sh "$ROOT" critical "The run's session died and heartbeat failed to restart it (death $deaths)." >/dev/null 2>&1 || true
    fi
    return 0
  fi
  run_verify_session_owner "$RUN_T" || return 1
  # An hour alive after a restart means the restart worked, so stop backing off.
  local last; last="$(state_get last_restart)"
  if [ -n "$last" ] && [ $((now - last)) -ge "$MAX_BACKOFF_SECS" ]; then
    state_set deaths 0; state_set wait_until 0; state_set last_restart ""
  fi
  idle="$(idle_seconds)"
  local args=()
  # Someone attached may be using the tree, so the supervisor must not undo under them.
  if [ "$idle" -ge "$IDLE_SECS" ] && ! someone_attached; then args+=(--idle); fi
  local health
  health="$(timeout 2400 python3 scripts/overnight/supervisor.py "$ROOT" ${args[@]+"${args[@]}"} 2>/dev/null || true)"
  if [ "$idle" -lt "$IDLE_SECS" ] && [ "$RUN_ENGINE" = claude ]; then
    local verdict loop_msg
    LOOP_SID="$(run_session_id)"; LOOP_PANE="$(writer_pane 2>/dev/null || true)"
    # Held inside what is left of this tick after the supervisor: the judge gets the time left less a margin
    # for the delivery probes (at most loop_detect.JUDGE_SECS, 150 s), and with too little left the assessment
    # waits for the next tick, so a slow judge never delays the next restart check.
    local left judge_secs
    left="$(tick_left)"
    judge_secs=$(( left - 60 ))
    [ "$judge_secs" -gt 150 ] && judge_secs=150
    verdict=""
    if [ "$judge_secs" -ge 30 ]; then       # i.e. at least 90 s of the tick left (LOOP_MIN_TICK_SECS less headroom)
      verdict="$(timeout $(( judge_secs + 20 )) python3 scripts/overnight/loop_detect.py check \
        --transcript "$(run_transcript)" --judge-secs "$judge_secs" 2>/dev/null || true)"
    fi
    loop_msg="$(printf '%s' "$verdict" | python3 -c 'import json,sys
try: print(json.loads(sys.stdin.read() or "{}").get("nudge") or "")
except ValueError: pass' 2>/dev/null)"
    if [ -n "$loop_msg" ] && loop_nudge "$loop_msg"; then
      python3 scripts/overnight/loop_detect.py delivered --loop "$(printf '%s' "$verdict" | python3 -c 'import json,sys
try: print(json.loads(sys.stdin.read() or "{}").get("loop") or "")
except ValueError: pass' 2>/dev/null)" >/dev/null 2>&1 || true
    fi
  fi
  if [ "$idle" -ge "$IDLE_SECS" ]; then
    if printf '%s' "$health" | grep -q '"repair_needed": true'; then
      nudge "Nothing has shipped for hours. Before more section work, find out why from git log, the gate log and the test artifacts. Fix the cause in the layer that owns it, or record it and move to another section."
    else
      nudge "Continue the run."
    fi
  fi
  return 0
}

# The loop assessment needs LOOP_MIN_TICK_SECS of a tick: 30 s of headroom for the checks that come first (the
# supervisor's health read, the pane and session reads), a 30 s judge call, and the delivery probes' 60 s margin.
# A Claude run, which has the assessment, ticks at least that long: a shorter request is lengthened, and said so
# once. Refusing here would come too late (run.sh has already armed the run and started the writer, which would
# then have no heartbeat at all), and running on the short tick would never assess. An agy run has no loop
# assessment and takes any tick.
LOOP_MIN_TICK_SECS=120
if [ "$TICK_SECS" -lt "$LOOP_MIN_TICK_SECS" ] && [ "$RUN_ENGINE" = claude ]; then
  echo "heartbeat: a ${TICK_SECS} s tick is too short for the loop assessment; ticking every ${LOOP_MIN_TICK_SECS} s" >&2
  TICK_SECS="$LOOP_MIN_TICK_SECS"
fi
if [ "${1:-}" = "--once" ]; then
  TICK_DEADLINE=$(( $(mono_now) + TICK_SECS ))
  check
  rc=$?
  [ "$rc" -eq 10 ] && exit 0
  exit "$rc"
fi
# The Orchestrator's record on the lane bus (section 79). Workers read main as off once the record is older than
# the map's stale_secs (180 s) and then hold back a second claim, but a tick is 300 s and can run far longer (the
# supervisor), so a beat every 60 s runs beside the ticks for as long as this heartbeat lives, under its pid. It
# checks its parent every 5 s, so it ends within 5 s of the heartbeat whatever ended it, and the exit trap stops
# it and its sleep at once. A Claude run only: an agy main is beaten by its own bridge.
bus_beat() {
  local hb="$1" n=0
  while kill -0 "$hb" 2>/dev/null; do
    if [ "$n" -eq 0 ]; then
      timeout 20 python3 scripts/lane_bus.py --repo-root "$ROOT" beat main --pid "$hb" --task orchestrator \
        --status working >/dev/null 2>&1 || true
    fi
    n=$(( (n + 1) % 12 ))
    sleep 5
  done
}
if [ "$RUN_ENGINE" = claude ] && [ -f .conclave/lanes.toml ]; then
  bus_beat "$$" &
  BUS_BEAT_PID=$!
  trap 'pkill -P "$BUS_BEAT_PID" 2>/dev/null; kill "$BUS_BEAT_PID" 2>/dev/null' EXIT
fi
# Ticks are scheduled from their start on the monotonic clock: a check that took part of the tick (a slow
# supervisor or loop assessment) sleeps only what is left of it, so the next recovery check keeps its time, and a
# wall-clock step cannot stretch the sleep.
while :; do
  TICK_DEADLINE=$(( $(mono_now) + TICK_SECS ))
  check
  [ $? -eq 10 ] && exit 0
  left="$(tick_left)"
  [ "$left" -gt 0 ] && sleep "$left"
done
