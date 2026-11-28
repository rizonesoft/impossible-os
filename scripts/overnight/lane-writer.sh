# shellcheck shell=bash
# lane-writer.sh -- who a lane's writer is, and whether it is still running.
#
# Sourced by scripts/lane.sh and scripts/overnight/lane-heartbeat.sh. A lane's writer is the agy
# process lane.sh launched. Its identity is recorded at launch in <session dir>/writer as
# "<pid> <start time>", the start time being field 22 of /proc/<pid>/stat. The writer is alive while
# that PID exists with that start time and has not exited (a zombie only waits to be reaped); a PID
# the kernel reused for another process has a different start time and reads as dead. tmux pane
# listings never decide liveness or restart permission.
#
# Anything uncertain (an unreadable record, a /proc entry that exists but cannot be read, no /proc
# at all) counts as alive, so recovery never launches a second writer. Callers serialise the check
# and the launch under the lane flock (lane.sh acquire_lane_lock). LANE_WRITER_PROC overrides /proc
# for tests.
#
# lane_writer_check DIR prints the recorded PID and returns
#   0 alive, 1 dead (gone, or the PID now belongs to another process), 2 uncertain, 3 no record.
# Launching a writer is allowed only on 1 or 3.
#
# A launch is admitted before tmux starts anything: lane_writer_begin writes "pending <token> <epoch>",
# and the pane registers itself (lane_writer_register, its own PID, before it execs agy) while the
# launcher registers the PID tmux reports; whichever comes first wins and the other agrees. So a
# launcher interrupted at any point leaves either a registered writer or a pending record, which
# counts as uncertain for LANE_WRITER_PENDING_SECS (60) and then as dead. A pane whose token no longer
# matches the record (a later launch replaced it) refuses to start.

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

# Serialise writes to DIR/writer between the launcher and the pane registering itself.
_lane_writer_locked() {
  local dir="$1" rc=0
  shift
  mkdir -p "$dir" || return 1
  exec 7>>"$dir/writer.lock" || return 1
  flock -w 10 7 || { exec 7>&-; return 1; }
  "$@" || rc=$?
  flock -u 7
  exec 7>&-
  return "$rc"
}

_lane_writer_put() {
  printf '%s\n' "$2" > "$1/writer.$$.tmp" && mv -f "$1/writer.$$.tmp" "$1/writer"
}

# Admit a launch: record that DIR's writer is being started under TOKEN.
lane_writer_begin() {
  _lane_writer_locked "$1" _lane_writer_put "$1" "pending $2 $(date +%s)"
}

_lane_writer_register_locked() {
  local dir="$1" token="$2" pid="$3" start rec=""
  start="$(lane_writer_start "$pid")" || return 1
  { read -r rec < "$dir/writer"; } 2>/dev/null || true
  [ "$rec" = "$pid $start" ] && return 0                 # the other side registered it already
  case "$rec" in "pending $token "*) ;; *) return 1 ;; esac
  _lane_writer_put "$dir" "$pid $start"
}

# Register PID as DIR's writer for the launch TOKEN admitted. Fails when the record no longer holds
# that launch (it was replaced or cleared) or the start time cannot be read.
lane_writer_register() {
  _lane_writer_locked "$1" _lane_writer_register_locked "$1" "$2" "$3"
}

# Record PID as DIR's writer in one step (begin, then register). Fails, and leaves no registered
# writer, when its start time cannot be read.
lane_writer_record() {
  local token="direct-$$-$RANDOM"
  lane_writer_begin "$1" "$token" || return 1
  lane_writer_register "$1" "$token" "$2" && return 0
  rm -f "$1/writer"
  return 1
}

lane_writer_check() {
  local file="$1/writer" pid="" start="" extra="" now rc
  [ -e "$file" ] || return 3
  { read -r pid start extra < "$file"; } 2>/dev/null || [ -n "$pid" ] || return 2
  if [ "$pid" = pending ]; then                          # a launch admitted and not yet registered
    [[ "$extra" =~ ^[0-9]+$ ]] || return 2
    [ $(( $(date +%s) - extra )) -lt "${LANE_WRITER_PENDING_SECS:-60}" ] && return 2
    return 1
  fi
  [[ "$pid" =~ ^[1-9][0-9]*$ ]] && [[ "$start" =~ ^[0-9]+$ ]] || return 2
  printf '%s\n' "$pid"
  now="$(lane_writer_start "$pid")"
  rc=$?
  [ "$rc" -eq 0 ] || return "$rc"
  [ "$now" = "$start" ] && return 0
  return 1
}

# Stop DIR's writer: TERM, then KILL after WAIT seconds, and return 0 only once it is confirmed
# gone (dead or never recorded). A writer whose state is uncertain is never signalled; stop fails.
lane_writer_stop() {
  local dir="$1" wait="${2:-10}" pid rc end sig
  for sig in TERM KILL; do
    pid="$(lane_writer_check "$dir")"
    rc=$?
    [ "$rc" -eq 1 ] || [ "$rc" -eq 3 ] && return 0
    [ "$rc" -eq 0 ] && kill "-$sig" "$pid" 2>/dev/null
    end=$((SECONDS + wait))
    while [ "$SECONDS" -lt "$end" ]; do
      lane_writer_check "$dir" >/dev/null
      rc=$?
      [ "$rc" -eq 1 ] || [ "$rc" -eq 3 ] && return 0
      sleep 0.2
    done
  done
  return 1
}

lane_writer_clear() {
  rm -f "$1/writer"
}
