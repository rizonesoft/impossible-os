# shellcheck shell=bash
# lane-writer.sh -- who a lane's writer is, and whether it is still running.
#
# Sourced by scripts/lane.sh, scripts/overnight/lane-heartbeat.sh and run-common.sh. A lane's writer is
# the agy process lane.sh launched. Its identity is recorded in <session dir>/writer as
# "<pid> <start time>", the start time being field 22 of /proc/<pid>/stat. The writer is alive while
# that PID exists with that start time and has not exited (a zombie only waits to be reaped); a PID
# the kernel reused for another process has a different start time and reads as dead. tmux pane
# listings never decide liveness or restart permission. Anything uncertain (an unreadable record, a
# /proc entry that exists but cannot be read, no /proc at all) counts as alive, so recovery never
# launches a second writer. LANE_WRITER_PROC overrides /proc for tests.
#
# Every write to the record happens under the lane flock (lane.sh acquire_lane_lock), and that lock
# serialises admission too. A launch, holding the lock, first writes
# "pending <token> <launcher pid> <launcher start>" (lane_writer_begin), then starts the tmux pane
# and registers the PID tmux reports. The pane itself, before it execs agy, takes the same lock and
# registers its own PID against the token (lane_writer_register), so it starts only once the launch
# that admitted it has finished, and only if that launch's token is still the record. A launcher
# interrupted part way leaves a pending record naming a dead launcher, which reads as dead: the next
# lock holder replaces it, and a pane that still comes up finds its token gone and exits (97).
#
# lane_writer_check DIR prints the recorded PID and returns
#   0 alive, 1 dead (gone, a reused PID, or an interrupted launch), 2 uncertain (or a launch still
#   in progress), 3 no record. A writer may be launched only on 1 or 3.

# The start time of PID: rc 0 (printed), 1 no such process, 2 cannot tell.
lane_writer_start() {
  local proc="${LANE_WRITER_PROC:-/proc}" pid="$1" line="" rest
  local -a f
  [[ "$pid" =~ ^[1-9][0-9]*$ ]] || return 2
  [ -d "$proc/self" ] || return 2
  [ -e "$proc/$pid" ] || return 1
  { IFS= read -r line < "$proc/$pid/stat"; } 2>/dev/null || [ -n "$line" ] || return 2
  rest="${line##*) }"                      # the command name may itself hold ") "
  [ "$rest" != "$line" ] || return 2
  read -r -a f <<< "$rest"                 # f[0] is field 3 (state), so field 22 is f[19]
  [ "${#f[@]}" -ge 20 ] && [[ "${f[19]}" =~ ^[0-9]+$ ]] || return 2
  case "${f[0]}" in Z|X) return 1 ;; esac  # exited, waiting only to be reaped: it can no longer write
  printf '%s\n' "${f[19]}"
}

# 0 when PID is running with START, 1 when it is gone or reused, 2 when that cannot be told.
_lane_writer_running() {
  local now rc
  now="$(lane_writer_start "$1")"
  rc=$?
  [ "$rc" -eq 0 ] || return "$rc"
  [ "$now" = "$2" ] && return 0
  return 1
}

_lane_writer_put() {
  mkdir -p "$1" && printf '%s\n' "$2" > "$1/writer.$$.tmp" && mv -f "$1/writer.$$.tmp" "$1/writer"
}

# Admit a launch under TOKEN. Caller holds the lane lock and has checked that no writer runs.
lane_writer_begin() {
  local start
  start="$(lane_writer_start "$$")" || return 1
  _lane_writer_put "$1" "pending $2 $$ $start"
}

# Register PID (in tmux pane PANE, when given) as the writer of the launch TOKEN admitted. Caller
# holds the lane lock. Succeeds when the record is that launch's pending entry, or already names PID
# (the other side registered it); fails when another launch or a stop replaced the record, or PID's
# start time cannot be read. The pane is written to DIR/pane-id, the one place input is routed from.
lane_writer_register() {
  local dir="$1" token="$2" pid="$3" pane="${4:-}" start rec=""
  start="$(lane_writer_start "$pid")" || return 1
  { read -r rec < "$dir/writer"; } 2>/dev/null || true
  if [ "$rec" != "$pid $start" ]; then
    case "$rec" in "pending $token "*) ;; *) return 1 ;; esac
    _lane_writer_put "$dir" "$pid $start" || return 1
  fi
  if [[ "$pane" == %* ]]; then
    printf '%s\n' "$pane" > "$dir/pane-id.$$.tmp" && mv -f "$dir/pane-id.$$.tmp" "$dir/pane-id"
  fi
}

# Record PID as DIR's writer in one step (begin, then register); leaves no record when it fails.
lane_writer_record() {
  local token="direct-$$-$RANDOM"
  lane_writer_begin "$1" "$token" && lane_writer_register "$1" "$token" "$2" && return 0
  rm -f "$1/writer"
  return 1
}

lane_writer_check() {
  local file="$1/writer" pid="" start="" lpid="" lstart=""
  [ -e "$file" ] || return 3
  { read -r pid start lpid lstart < "$file"; } 2>/dev/null || [ -n "$pid" ] || return 2
  if [ "$pid" = pending ]; then             # admitted: in progress while its launcher runs
    _lane_writer_running "$lpid" "$lstart"
    case $? in 0) return 2 ;; 1) return 1 ;; *) return 2 ;; esac
  fi
  lane_proc_check "$file"
}

# Any other lane process (the heartbeat records itself) is tracked the same way: "<pid> <start>" in
# FILE. lane_proc_check FILE prints the PID and returns 0 alive, 1 dead, 2 uncertain, 3 no record.
lane_proc_record() {
  local start
  start="$(lane_writer_start "$2")" || return 1
  mkdir -p "${1%/*}" && printf '%s %s\n' "$2" "$start" > "$1.$$.tmp" && mv -f "$1.$$.tmp" "$1"
}

lane_proc_check() {
  local file="$1" pid="" start=""
  [ -e "$file" ] || return 3
  { read -r pid start < "$file"; } 2>/dev/null || [ -n "$pid" ] || return 2
  [[ "$pid" =~ ^[1-9][0-9]*$ ]] && [[ "$start" =~ ^[0-9]+$ ]] || return 2
  printf '%s\n' "$pid"
  _lane_writer_running "$pid" "$start"
}

# Stop what CHECK TARGET reports: TERM, then KILL after WAIT seconds, and return 0 only once it is
# confirmed gone (dead or never recorded). A process whose state is uncertain is never signalled.
_lane_stop_by() {
  local check="$1" target="$2" wait="$3" pid rc end sig
  for sig in TERM KILL; do
    pid="$("$check" "$target")"
    rc=$?
    [ "$rc" -eq 1 ] || [ "$rc" -eq 3 ] && return 0
    [ "$rc" -eq 0 ] && kill "-$sig" "$pid" 2>/dev/null
    end=$((SECONDS + wait))
    while [ "$SECONDS" -lt "$end" ]; do
      "$check" "$target" >/dev/null
      rc=$?
      [ "$rc" -eq 1 ] || [ "$rc" -eq 3 ] && return 0
      sleep 0.2
    done
  done
  return 1
}

# Stop DIR's writer; caller holds the lane lock. Stop the process recorded in FILE.
lane_writer_stop() { _lane_stop_by lane_writer_check "$1" "${2:-10}"; }
lane_proc_stop() { _lane_stop_by lane_proc_check "$1" "${2:-10}"; }

lane_writer_clear() {
  rm -f "$1/writer"
}
