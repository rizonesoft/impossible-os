#!/usr/bin/env bash
# run-common.sh -- how the run's one session starts. Shared by run.sh and heartbeat.sh,
# and frozen with them. Sourced with the working directory at the repo root.
RUN_SESSION="${RUN_SESSION:-impossible-os-run}"
RUN_HEARTBEAT_SESSION="${RUN_HEARTBEAT_SESSION:-impossible-os-heartbeat}"
# tmux matches a bare -t name by prefix, so always target sessions exactly. A heartbeat
# named after the run made a dead run look alive (found on review, 2026-11-07).
run_target() { printf '=%s' "$1"; }
# The run's identity is one record: the tmux server and the two session names. `run.sh start` resolves it
# under the main-runner lock before any ownership check (run_resolve_identity) and records it once every
# check has passed, right before anything is created (run_publish_identity, in run_launch).
# Everything after that (stop, status, attach, the heartbeat, four-lane admission) takes the identity
# from the record, never from the caller's environment, so a stop from a shell on another server, or
# without the start's RUN_SESSION overrides, still reaches the run. `stop` removes it.
RUN_IDENTITY_FILE=".claude/state/run-identity"
RUN_TMUX_SOCKET=""
RUN_SESSION_REQUESTED="$RUN_SESSION"
RUN_HEARTBEAT_SESSION_REQUESTED="$RUN_HEARTBEAT_SESSION"
# The identity record's one format, checked by one validator (run_identity_valid) on whatever a start
# resolves, before anything is recorded or armed, and on every record read; scripts/lanes.py
# (_run_identity) checks the same rules: exactly three lines, an absolute socket path, and two
# different session names of 1 to 64 characters from [A-Za-z0-9_-], all of it UTF-8 (tmux rewrites "." and ":" in a
# session name, so a name holding one would not be the name tmux created). run_load_identity answers
# 0 (loaded), 1 (no record) or 2 (a record that breaks the format: an error to fix, never "no record").
RUN_IDENTITY_MALFORMED=""
run_identity_name_ok() { [[ "$1" =~ ^[A-Za-z0-9_-]{1,64}$ ]]; }
run_identity_valid() {   # socket, writer session, heartbeat session
  [[ "$1" == /* ]] && [[ "$1" != *$'\r'* ]] && [[ "$1" != *$'\n'* ]] \
    && printf '%s' "$1" | iconv -f UTF-8 -t UTF-8 >/dev/null 2>&1 \
    && run_identity_name_ok "$2" && run_identity_name_ok "$3" && [ "$2" != "$3" ]
}
run_load_identity() {
  local sock="" run="" heart="" extra=""
  [ -e "$RUN_IDENTITY_FILE" ] || [ -L "$RUN_IDENTITY_FILE" ] || return 1
  # Only a small regular file is read: a FIFO (or a link to one) in its place would block the read with the
  # runner lock held (completion pass of section 75).
  if [ -L "$RUN_IDENTITY_FILE" ] || [ ! -f "$RUN_IDENTITY_FILE" ] || [ "$(stat -c %s "$RUN_IDENTITY_FILE" 2>/dev/null || echo 99999)" -gt 4096 ]; then
    RUN_IDENTITY_MALFORMED="REFUSED: the run identity $RUN_IDENTITY_FILE is not one run.sh writes; fix or remove it, then retry"
    return 2
  fi
  # One bounded snapshot, read once under a time limit: a FIFO swapped in after the check above can
  # delay the read by at most 2 s, never hold the lock (reconciliation of section 75). It is parsed from
  # memory, so the file is not opened a second time.
  local snap="" nl=$'\n'
  # The read's own status is kept (the trailing x only preserves trailing newlines): a read that timed out
  # or failed is refused, whatever bytes it returned first (last closing pass of section 75).
  if ! snap="$(timeout -k 1 2 head -c 4097 -- "$RUN_IDENTITY_FILE" 2>/dev/null; s=$?; printf x; exit "$s")"; then
    RUN_IDENTITY_MALFORMED="REFUSED: the run identity $RUN_IDENTITY_FILE could not be read in time; fix or remove it, then retry"
    return 2
  fi
  snap="${snap%x}"
  local lines="${snap//[!$nl]/}"
  sock="${snap%%$nl*}"; snap="${snap#*$nl}"
  run="${snap%%$nl*}"; snap="${snap#*$nl}"
  heart="${snap%%$nl*}"; extra="${snap#*$nl}"
  if [ "${#lines}" -ne 3 ] || [ -n "$extra" ] || ! run_identity_valid "$sock" "$run" "$heart"; then
    RUN_IDENTITY_MALFORMED="REFUSED: the run identity $RUN_IDENTITY_FILE is not one run.sh writes; fix or remove it, then retry"
    return 2
  fi
  RUN_TMUX_SOCKET="$sock"; RUN_SESSION="$run"; RUN_HEARTBEAT_SESSION="$heart"
  return 0
}
run_load_identity || true
tmux() {
  if [ -n "$RUN_TMUX_SOCKET" ]; then command tmux -S "$RUN_TMUX_SOCKET" "$@"; else command tmux "$@"; fi
}
# exec tmux (the binary, as `exec` always resolves it) on the run's server.
run_exec_tmux() {
  if [ -n "$RUN_TMUX_SOCKET" ]; then exec tmux -S "$RUN_TMUX_SOCKET" "$@"; fi
  exec tmux "$@"
}
# The identity a start or launch uses: a recorded one while its server is alive, otherwise one resolved
# from this caller (its $TMUX server or tmux's default socket, and the session names it asks for). It is
# only resolved here; run_publish_identity records it, once every check has passed and right before
# anything is created, so a refused start leaves no identity behind.
run_resolve_identity() {
  local rc=0
  run_load_identity || rc=$?
  if [ "$rc" -eq 2 ]; then echo "$RUN_IDENTITY_MALFORMED" >&2; return 2; fi
  if [ "$rc" -eq 0 ] && [ -S "$RUN_TMUX_SOCKET" ]; then return 0; fi
  if [ "$RUN_SESSION_REQUESTED" = "$RUN_HEARTBEAT_SESSION_REQUESTED" ]; then
    echo "REFUSED: RUN_SESSION and RUN_HEARTBEAT_SESSION are both '$RUN_SESSION_REQUESTED'; the heartbeat needs a session of its own" >&2
    return 2
  fi
  local sock
  if [ -n "${TMUX:-}" ]; then sock="${TMUX%%,*}"; else sock="${TMUX_TMPDIR:-/tmp}/tmux-$(id -u)/default"; fi
  # What is resolved must be what a reader accepts: checked by the same validator before anything is
  # recorded or armed.
  if ! run_identity_valid "$sock" "$RUN_SESSION_REQUESTED" "$RUN_HEARTBEAT_SESSION_REQUESTED"; then
    echo "REFUSED: the run's identity (tmux socket '$sock', sessions '$RUN_SESSION_REQUESTED' and '$RUN_HEARTBEAT_SESSION_REQUESTED') must be an absolute socket path and two different names of 1 to 64 characters from [A-Za-z0-9_-]" >&2
    return 2
  fi
  RUN_TMUX_SOCKET="$sock"; RUN_SESSION="$RUN_SESSION_REQUESTED"; RUN_HEARTBEAT_SESSION="$RUN_HEARTBEAT_SESSION_REQUESTED"
}
run_publish_identity() {
  mkdir -p "$(dirname "$RUN_IDENTITY_FILE")"
  printf '%s\n%s\n%s\n' "$RUN_TMUX_SOCKET" "$RUN_SESSION" "$RUN_HEARTBEAT_SESSION" > "$RUN_IDENTITY_FILE.tmp.$$" \
    && mv -f "$RUN_IDENTITY_FILE.tmp.$$" "$RUN_IDENTITY_FILE"
}
run_configure_tmux_io() {
  local target="${1%:}"
  type -P tmux >/dev/null 2>&1 || return 0
  # tmux 3.6 set-option requires trailing ':' when using exact '=session' targets.
  local sess_target="${target}:"
  # Enable mouse wheel/click selection, focus events, extended keys (Shift+Enter/Ctrl),
  # OSC 52 clipboard, and generous scrollback so every interactive lane handles keyboard + mouse smoothly.
  local opt val
  for opt in mouse focus-events extended-keys set-clipboard history-limit; do
    case "$opt" in
      history-limit) val=50000 ;;
      *) val=on ;;
    esac
    if ! tmux set-option -t "$sess_target" "$opt" "$val"; then
      printf 'WARN: tmux set-option -t %s %s %s failed\n' "$sess_target" "$opt" "$val" >&2
    fi
  done
}
# Whether tmux session TARGET exists: 0 it does, 1 tmux itself says it is not there (no such session, no
# server), 2 cannot be told (a refused connection, a timeout, any other reply). A failed has-session is never
# "absent" by itself (section 75 round 2).
run_session_state() {
  local err="" rc=0
  err="$(tmux has-session -t "$1" 2>&1 >/dev/null)" || rc=$?
  [ "$rc" -eq 0 ] && return 0
  # Only one of tmux's own diagnostics, as the whole reply and with its errno last: a phrase inside a
  # socket path ("/tmp/no server running/s ... (Permission denied)") is not one (section 75 round 3).
  case "$err" in *$'\n'*) return 2 ;; esac
  case "$err" in
    "can't find session: "*|"no server running on "*|"session not found"*) return 1 ;;
    "error connecting to "*" (No such file or directory)") return 1 ;;
  esac
  return 2
}
run_verify_session_owner() {
  local target="$1" st=0
  type -P tmux >/dev/null 2>&1 || return 0
  run_session_state "$target" || st=$?
  [ "$st" -eq 1 ] && return 0
  if [ "$st" -eq 2 ]; then
    echo "REFUSED: cannot tell whether tmux session '${target#=}' exists (tmux did not answer); run the command again" >&2
    return 1
  fi
  # A session a four-lane launch made (it carries the lane lifecycle tag) is never the runner's, whatever
  # its name: refusing it keeps a single-lane stop or start from touching a lane writer.
  if tmux show-environment -t "$target" IMPOSSIBLE_OS_LANE_PROC 2>/dev/null | grep -q '^IMPOSSIBLE_OS_LANE_PROC='; then
    echo "REFUSED: tmux session '${target#=}' is a four-lane lane session, not the single-lane runner's" >&2
    return 1
  fi
  local env_line="" sess_root="" cur_common="" sess_common=""
  if env_line="$(tmux show-environment -t "$target" IMPOSSIBLE_OS_PRIMARY_ROOT 2>/dev/null || true)" \
     && [[ "$env_line" == IMPOSSIBLE_OS_PRIMARY_ROOT=* ]]; then
    sess_root="${env_line#IMPOSSIBLE_OS_PRIMARY_ROOT=}"
  fi
  if [ -z "$sess_root" ]; then
    # A session started before the marker existed (an upgrade with a run live) is ours when tmux started
    # it in this same repository; it then gets the marker. Any other unmarked session is refused.
    local legacy_path="" legacy_common="" here_common=""
    legacy_path="$(tmux display-message -p -t "${target%:}:" '#{session_path}' 2>/dev/null || true)"   # "=name:" (a bare "=name" reads as a pane)
    [ -n "$legacy_path" ] && legacy_common="$(git -C "$legacy_path" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
    here_common="$(git -C "$PWD" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
    if [ -n "$legacy_common" ] && [ -n "$here_common" ] \
       && [ "$(cd "$legacy_common" 2>/dev/null && pwd -P)" = "$(cd "$here_common" 2>/dev/null && pwd -P)" ]; then
      tmux set-environment -t "$target" IMPOSSIBLE_OS_PRIMARY_ROOT "$PWD" 2>/dev/null || true
      return 0
    fi
    echo "REFUSED: running tmux session '${target#=}' has no IMPOSSIBLE_OS_PRIMARY_ROOT ownership marker" >&2
    return 1
  fi
  cur_common="$(git -C "$PWD" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
  sess_common="$(git -C "$sess_root" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
  if [ -n "$cur_common" ] && [ -n "$sess_common" ]; then
    cur_common="$(cd "$cur_common" 2>/dev/null && pwd -P)"
    sess_common="$(cd "$sess_common" 2>/dev/null && pwd -P)"
    if [ "$cur_common" != "$sess_common" ]; then
      echo "REFUSED: running tmux session '${target#=}' belongs to $sess_common, not $cur_common" >&2
      return 1
    fi
  elif [ "$sess_root" != "$PWD" ]; then
    echo "REFUSED: running tmux session '${target#=}' belongs to $sess_root, not $PWD" >&2
    return 1
  fi
  return 0
}
run_xdg_state_home() {
  case "${XDG_STATE_HOME:-}" in
    /*) printf '%s' "$XDG_STATE_HOME" ;;
    *) printf '%s/.local/state' "$HOME" ;;
  esac
}
RUN_MAIN_LOCK="${RUN_MAIN_LOCK:-$(run_xdg_state_home)/impossible-os/main-runner.lock}"
# Whether the four-lane bus belongs to this repository: 0 yes (or no bus marker), 1 another
# repository's, 2 the marker cannot be read. Shared by single-lane admission and stop.
run_four_lane_bus_is_ours() {
  local meta rc=0
  meta="$(run_xdg_state_home)/impossible-os/lanes/bus/repo.json"
  [ -e "$meta" ] || return 0
  python3 - "$PWD" "$meta" <<'PY' || rc=$?
import json, subprocess, sys
from pathlib import Path
pwd, meta = Path(sys.argv[1]), Path(sys.argv[2])
try:
    data = json.loads(meta.read_text(encoding="utf-8"))
except (OSError, ValueError) as exc:
    print(f"REFUSED: unreadable 4-lane bus repo marker {meta}: {exc}", file=sys.stderr)
    sys.exit(2)
if not isinstance(data, dict):
    print(f"REFUSED: corrupt 4-lane bus repo marker {meta}: expected JSON object", file=sys.stderr)
    sys.exit(2)
raw_owner = data.get("common_dir")
if not isinstance(raw_owner, str) or not raw_owner.strip():
    print(f"REFUSED: corrupt 4-lane bus repo marker {meta}: common_dir must be a non-empty string", file=sys.stderr)
    sys.exit(2)
owner = raw_owner.strip()
res = subprocess.run(["git", "-C", str(pwd), "rev-parse", "--path-format=absolute", "--git-common-dir"], capture_output=True, text=True, timeout=5)
if res.returncode != 0 or not res.stdout.strip():
    print(f"REFUSED: cannot resolve git common dir in {pwd} to verify {meta}", file=sys.stderr)
    sys.exit(2)
cur = str(Path(res.stdout.strip()).resolve())
if owner != cur:
    sys.exit(10)
sys.exit(0)
PY
  case "$rc" in 0) return 0 ;; 10) return 1 ;; *) return 2 ;; esac
}

# Whether this repository's four lanes (or lane LANE) are armed, running or uncertain, by their
# lifecycle (scripts/lanes.py lane busy, which reconciles each lane's record with what runs first).
# run_four_lanes_state answers 0 busy, 1 idle, 2 cannot tell (the reason on stdout); only an explicit
# idle answer (exit 3 from lanes.py) is idle. A checkout without the four-lane tools has none.
run_four_lanes_state() {
  [ -f "$PWD/scripts/lanes.py" ] || return 1
  local out rc=0
  out="$(XDG_STATE_HOME="$(run_xdg_state_home)" python3 "$PWD/scripts/lanes.py" lane busy "${1:-all}" 2>&1)" || rc=$?
  case "$rc" in
    3) return 1 ;;
    0) printf '%s\n' "$out"; return 0 ;;
    *) printf 'cannot tell whether the 4-lane Gemini lanes are running (lanes.py lane busy exited %s): %s\n' "$rc" "$out"
       return 2 ;;
  esac
}
# 0 busy, 1 not, for admission: cannot tell counts as busy.
run_four_lanes_busy() {
  local rc=0
  run_four_lanes_state "${1:-all}" || rc=$?
  [ "$rc" -eq 1 ] && return 1
  return 0
}

# 0 when the four-lane orchestrator (lane main) may be running. Never decided by a tmux session name.
run_main_lane_running() {
  run_four_lanes_busy main >/dev/null
}

# A start the lane tool admitted (lane.sh start orchestrator) passes the stop journal's generation it was
# admitted on. Asked here, under the main-runner lock, so a stop of main requested after that generation
# wins however long the start was suspended: a stop published before this lock was taken refuses the start,
# and one published after it waits on this lock and stops what started (section 75 round 1).
run_check_stop_after_start() {
  [ -n "$RUN_ADMITTED_GEN" ] || return 0
  case "$RUN_ADMITTED_GEN" in
    *[!0-9]*) echo "REFUSED: RUN_START_BEGAN ($RUN_ADMITTED_GEN) is not a stop-journal generation" >&2; return 2 ;;
  esac
  local rc=0 left
  left="$(run_time_left 30)"
  [ "$left" -gt 0 ] || { echo "REFUSED: the lane command's deadline passed before the stop journal was read" >&2; return 2; }
  timeout -k 1 "$left" python3 "$PWD/scripts/lanes.py" lane stopped-since orchestrator "$RUN_ADMITTED_GEN" || rc=$?
  case "$rc" in
    0) echo "REFUSED: a stop of main was requested after this start began; main stays stopped" >&2; return 2 ;;
    3) return 0 ;;
    *) echo "REFUSED: could not read the stop journal (rc=$rc); run the start again" >&2; return 2 ;;
  esac
}
run_check_four_lane_conflict() {
  run_check_stop_after_start || return $?
  local lanes_base rc=0
  # Lanes are judged by their lifecycle records reconciled with what runs (run_four_lanes_busy), never
  # by the names of tmux sessions, which an operator's window can keep open after a lane stopped.
  lanes_base="$(run_xdg_state_home)/impossible-os/lanes"
  local same_repo=1 rc=0
  run_four_lane_bus_is_ours || rc=$?
  if [ "$rc" -eq 1 ]; then
    same_repo=0
  elif [ "$rc" -ne 0 ]; then
    return "$rc"
  fi
  [ "$same_repo" -eq 1 ] || return 0
  local why=""
  if why="$(run_four_lanes_busy all)"; then
    echo "REFUSED: ${why:-a 4-lane Gemini lane may still be running} (run 'bash scripts/lane.sh stop all' before starting single-lane run.sh)" >&2
    return 2
  fi
  if [ -f "$PWD/scripts/lane_bus.py" ] && { [ -e "$lanes_base/bus/claims.json" ] || [ -e "$lanes_base/bus/handoffs.json" ]; }; then
    if ! XDG_STATE_HOME="$(run_xdg_state_home)" python3 "$PWD/scripts/lane_bus.py" --repo-root "$PWD" reap-stale --apply --include-main >/dev/null 2>&1; then
      echo "REFUSED: failed to reconcile 4-lane Gemini bus state before starting single-lane run.sh" >&2
      return 2
    fi
  fi
  if [ -e "$lanes_base/bus/claims.json" ]; then
    python3 - "$lanes_base/bus/claims.json" <<'PY' || rc=$?
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
try:
    data = json.loads(p.read_text(encoding="utf-8"))
except (OSError, ValueError) as exc:
    print(f"REFUSED: unreadable 4-lane Gemini bus file {p}: {exc}", file=sys.stderr)
    sys.exit(2)
if not isinstance(data, dict) or not isinstance(data.get("claims"), dict):
    print(f"REFUSED: corrupt 4-lane Gemini bus file {p}: expected object with 'claims' map", file=sys.stderr)
    sys.exit(2)
PY
    [ "$rc" -eq 0 ] || return "$rc"
  fi
  if [ -e "$lanes_base/bus/handoffs.json" ]; then
    python3 - "$lanes_base/bus/handoffs.json" <<'PY' || rc=$?
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
try:
    data = json.loads(p.read_text(encoding="utf-8"))
except (OSError, ValueError) as exc:
    print(f"REFUSED: unreadable 4-lane Gemini bus file {p}: {exc}", file=sys.stderr)
    sys.exit(2)
if not isinstance(data, dict) or not isinstance(data.get("handoffs"), dict):
    print(f"REFUSED: corrupt 4-lane Gemini bus file {p}: expected object with 'handoffs' map", file=sys.stderr)
    sys.exit(2)
handoffs = data["handoffs"]
in_flight = [h for h in handoffs.values() if isinstance(h, dict) and h.get("state") in ("integrating", "rolling-back")]
if in_flight:
    h = in_flight[0]
    print(
        f"REFUSED: unfinished 4-lane Gemini handoff '{h.get('handoff_id')}' ({h.get('state')}) on main; "
        "resume Gemini orchestrator to finish or reject it before starting single-lane run.sh",
        file=sys.stderr,
    )
    sys.exit(2)
ready = [h for h in handoffs.values() if isinstance(h, dict) and h.get("state") == "ready"]
if ready:
    print(f"note: {len(ready)} queued 4-lane Gemini handoff(s) remain on lane/* branches; single-lane run.sh will skip their leased files until integrated or released")
sys.exit(0)
PY
    [ "$rc" -eq 0 ] || return "$rc"
  fi
  return 0
}
_RUN_MAIN_LOCK_HELD=0
# A lane command that runs run.sh start or stop passes its own deadline (epoch seconds) in
# RUN_START_DEADLINE or RUN_STOP_DEADLINE (scripts/lanes.py _run_runner, the single-transaction lane lifecycle). Then every tmux
# call is bounded by the time left, and one that does not answer in time ends this command with an error:
# never read as "the session is gone", which would let a failed stop report success. With neither set
# (a run.sh started by hand or by the boot service) tmux runs exactly as before.
RUN_CMD_DEADLINE="${RUN_STOP_DEADLINE:-${RUN_START_DEADLINE:-}}"
case "$RUN_CMD_DEADLINE" in *[!0-9]*) RUN_CMD_DEADLINE="" ;; esac
RUN_ADMITTED_GEN="${RUN_START_BEGAN:-}"
# The deadline and the admission belong to this one command: a tmux server a start creates copies its
# client's environment, so exported they would reach the heartbeat, which would then refuse every tmux
# call once the start's deadline passed (section 75 round 2).
unset RUN_STOP_DEADLINE RUN_START_DEADLINE RUN_START_BEGAN
run_time_left() {
  local now; now="$(date +%s)"
  if [ -z "$RUN_CMD_DEADLINE" ]; then echo "${1:-10}"; return; fi
  local left=$(( RUN_CMD_DEADLINE - now ))
  [ "$left" -gt 0 ] || left=0
  [ -n "${1:-}" ] && [ "$left" -gt "$1" ] && left="$1"
  echo "$left"
}
if [ -n "$RUN_CMD_DEADLINE" ]; then
  tmux() {
    local left rc=0
    left="$(run_time_left 10)"
    if [ "$left" -le 0 ]; then
      echo "REFUSED: the lane command's deadline passed before tmux could answer; run the command again" >&2
      exit 124
    fi
    # timeout runs the binary, never the socket-aware function above, so the run's recorded server is named
    # here, read at call time (run_resolve_identity may set it after this file loads; section 75 round 1).
    local sock=()
    [ -n "$RUN_TMUX_SOCKET" ] && sock=(-S "$RUN_TMUX_SOCKET")
    timeout -k 1 "$left" tmux "${sock[@]}" "$@" || rc=$?
    if [ "$rc" = "124" ] || [ "$rc" = "137" ]; then
      echo "REFUSED: tmux did not answer within the lane command's deadline; run the command again" >&2
      exit 124                                  # the deadline's own status, which the lane tool reads as a timeout
    fi
    return "$rc"
  }
fi
run_acquire_main_lock() {
  mkdir -p "$(dirname "$RUN_MAIN_LOCK")" || return 1
  if ! command -v flock >/dev/null 2>&1; then
    echo "REFUSED: flock utility is required for main runner locking" >&2
    return 1
  fi
  exec 9>"$RUN_MAIN_LOCK" || return 1
  if ! flock -w "$(run_time_left 10)" 9; then
    exec 9>&-
    echo "REFUSED: timed out waiting for main runner lock ($RUN_MAIN_LOCK)" >&2
    [ -n "$RUN_CMD_DEADLINE" ] && return 124    # the lane command's deadline ran out: its timeout status
    return 1
  fi
  _RUN_MAIN_LOCK_HELD=1
}
run_release_main_lock() {
  if [ "${_RUN_MAIN_LOCK_HELD:-0}" = "1" ]; then
    flock -u 9
    exec 9>&-
    _RUN_MAIN_LOCK_HELD=0
  fi
}
RUN_MARKER=".claude/state/sequencer-armed"
RUN_COMPACT_AT="${RUN_COMPACT_AT:-400000}"
RUN_ENGINE_FILE=".claude/state/run-engine"
RUN_USER_MODEL="${RUN_MODEL:-}"
RUN_USER_EFFORT="${RUN_EFFORT:-}"
run_validate_engine() {
  case "${1:-$RUN_ENGINE}" in
    claude|agy) return 0 ;;
    *) echo "REFUSED: unsupported RUN_ENGINE '${1:-$RUN_ENGINE}' (expected claude or agy)" >&2; return 2 ;;
  esac
}
# The saved conversation id, checked before a start records or arms anything.
run_check_session_id() {
  local id=""
  [ -s "$RUN_SESSION_ID_FILE" ] || return 0
  id="$(cat "$RUN_SESSION_ID_FILE" 2>/dev/null || true)"
  id="${id//[[:space:]]/}"
  if [ -n "$id" ] && ! run_valid_session_id "$id"; then
    echo "REFUSED: invalid session id in $RUN_SESSION_ID_FILE" >&2
    return 2
  fi
}
run_valid_session_id() {
  case "${1:-}" in
    *[!A-Za-z0-9_-]*|"") return 1 ;;
    *) return 0 ;;
  esac
}
run_is_agy_orchestrator() {
  case "${1:-}" in
    gemini-pro-orchestrator|gemini-pro-orchestrator-?*) return 0 ;;
    *) return 1 ;;
  esac
}
run_apply_engine_defaults() {
  if [ "$RUN_ENGINE" = agy ]; then
    RUN_MODEL="${RUN_USER_MODEL:-${RUN_AGY_MODEL:-gemini-pro-orchestrator-neon}}"
    RUN_EFFORT="${RUN_USER_EFFORT:-}"
  else
    RUN_MODEL="${RUN_USER_MODEL:-opus}"
    RUN_EFFORT="${RUN_USER_EFFORT:-medium}"
  fi
}
if [ -z "${RUN_ENGINE:-}" ] && [ -s "$RUN_ENGINE_FILE" ]; then
  RUN_ENGINE="$(cat "$RUN_ENGINE_FILE" 2>/dev/null || true)"
  RUN_ENGINE="${RUN_ENGINE//[[:space:]]/}"
fi
RUN_ENGINE="${RUN_ENGINE:-claude}"
run_apply_engine_defaults
# Optional alert destination, kept outside the repo. Never printed. Every secret lives in ~/.conclave/secrets/
# (operator, 2026-11-28); the old ~/.config/impossible-os/notify.env is still read for one release when the new
# file is absent (the smart-mechanics work), then the fallback goes.
if [ -z "${RUN_NOTIFY_ENV:-}" ]; then
  RUN_NOTIFY_ENV="$HOME/.conclave/secrets/overnight-notify.env"
  [ -f "$RUN_NOTIFY_ENV" ] || [ ! -f "$HOME/.config/impossible-os/notify.env" ] \
    || RUN_NOTIFY_ENV="$HOME/.config/impossible-os/notify.env"
fi
if [ -f "$RUN_NOTIFY_ENV" ]; then
  # shellcheck disable=SC1090
  set -a; . "$RUN_NOTIFY_ENV"; set +a
fi

# The run's goal, set by the operator 2026-11-09. Both prompts carry it, so every start
# and every restart begins with it.
RUN_GOAL="The aim: a product that rivals Windows and Linux. Finish the roadmap to a verified fixpoint at that standard: a section is done when it is complete, polished and works end to end, not when its checklist is ticked. File every adjacent gap a real user would hit next in its owning TODO, without duplicating existing work. You work under the Operating Mandate in CLAUDE.md: act autonomously, decide instead of asking, heal what breaks, improve the run's own machinery and methods as you go, and aim past every incumbent, with verification never lowered."
RUN_PROMPT="$RUN_GOAL You are running the Impossible OS roadmap to completion. Invoke the overnight-sequencer skill and follow todo/TODO-Claude-Overnight-Runner.md. This one session does all the work: after a section ships, go straight on to the next one. Make decisions yourself and record them. A failure stops one item, never the run. Stop only at a verified fixpoint."
RUN_RESUME_PROMPT="$RUN_GOAL The session restarted. Read the state on disk (git status, git log, the run_phase_guard.py cursor) and continue the run. Invoke the overnight-sequencer skill if you no longer have it in context."

# A bounded run: `run.sh start --ships N` stops after N sections are through their
# post-ship review and pushed. The stop guard and the heartbeat both read this file.
RUN_SHIP_LIMIT=".claude/state/run-ship-limit"
run_limit_note() {
  [ -s "$RUN_SHIP_LIMIT" ] || return 0
  printf ' This run is bounded: ship %s section(s) all the way, through post-ship review and pushed, and then stop and say so. Do not start another.' "$(awk 'NR==1{print $1}' "$RUN_SHIP_LIMIT")"
}

# run_launch fresh|resume: start the session in tmux, with ChromeMCP off for this
# repo only (the env the systemd units set until 2026-11-07). It ends when the agent exits, which
# is how the heartbeat knows it died. The run has its own session id, because
# --continue would resume whichever conversation in this folder was newest, and that
# can be an attended session rather than the run.
RUN_SESSION_ID_FILE=".claude/state/run-session-id"
RUN_TRANSCRIPT_PATH_FILE=".claude/state/run-transcript-path"
RUN_TRANSCRIPTS="${HEARTBEAT_TRANSCRIPTS:-$HOME/.claude/projects/$(printf '%s' "$PWD" | sed 's#[^A-Za-z0-9]#-#g')}"
RUN_AGY_BRAIN_DIR="${RUN_AGY_BRAIN_DIR:-$HOME/.gemini/antigravity-cli/brain}"
run_transcript() {
  local id p
  id="$(cat "$RUN_SESSION_ID_FILE" 2>/dev/null || true)"
  id="${id//[[:space:]]/}"
  run_valid_session_id "$id" || id=""
  if [ "$RUN_ENGINE" = agy ]; then
    if [ -s "$RUN_TRANSCRIPT_PATH_FILE" ]; then
      p="$(cat "$RUN_TRANSCRIPT_PATH_FILE" 2>/dev/null || true)"
      if [ -n "$p" ] && [ -f "$p" ]; then
        printf '%s' "$p"
        return 0
      fi
    fi
    if [ -n "${HEARTBEAT_TRANSCRIPTS:-}" ]; then
      if [ -f "$HEARTBEAT_TRANSCRIPTS/$id.jsonl" ]; then
        printf '%s/%s.jsonl' "$HEARTBEAT_TRANSCRIPTS" "$id"
      else
        printf '%s/%s/.system_generated/logs/transcript.jsonl' "$HEARTBEAT_TRANSCRIPTS" "$id"
      fi
      return 0
    fi
    printf '%s/%s/.system_generated/logs/transcript.jsonl' "$RUN_AGY_BRAIN_DIR" "$id"
    return 0
  fi
  printf '%s/%s.jsonl' "$RUN_TRANSCRIPTS" "$id"
}
run_launch() {
  local prompt id
  local -a argv=()
  run_validate_engine "$RUN_ENGINE" || return 2
  run_resolve_identity || return $?           # recorded before anything exists there, so no writer is
  run_publish_identity || return 1             # ever left unrecorded
  if [ -s "$RUN_SESSION_ID_FILE" ]; then
    id="$(cat "$RUN_SESSION_ID_FILE" 2>/dev/null || true)"
    id="${id//[[:space:]]/}"
    if [ -n "$id" ] && ! run_valid_session_id "$id"; then
      echo "REFUSED: invalid session id in $RUN_SESSION_ID_FILE" >&2
      return 2
    fi
  else
    id=""
  fi
  if [ "$RUN_ENGINE" = agy ]; then
    if run_is_agy_orchestrator "$RUN_MODEL" && [ -n "$RUN_EFFORT" ]; then
      echo "REFUSED: model '$RUN_MODEL' manages its own effort and rejects --effort" >&2
      return 2
    fi
    # Antigravity chooses its own conversationId (captured by agy-hook-bridge.py session-start).
    argv=(agy)
    if [ "$1" = resume ] && [ -n "$id" ] && [ -f "$(run_transcript)" ]; then
      argv+=("--conversation=$id")
      prompt="$RUN_RESUME_PROMPT"
    else
      rm -f "$RUN_TRANSCRIPT_PATH_FILE"
      : > "$RUN_SESSION_ID_FILE"
      prompt="$RUN_PROMPT"
    fi
    prompt="$prompt$(run_limit_note)"
    argv+=("--model=$RUN_MODEL")
    [ -n "$RUN_EFFORT" ] && argv+=("--effort=$RUN_EFFORT")
    argv+=(--dangerously-skip-permissions "--prompt-interactive=$prompt")
    tmux set-option -g history-limit 50000 \; \
      new-session -d -s "$RUN_SESSION" -x 200 -y 50 -c "$PWD" -e PATH="$PATH" \
      -e OVERNIGHT_SEQUENCER_RUN=1 -e CLAUDE_PROJECT_DIR="$PWD" \
      -e IMPOSSIBLE_OS_PRIMARY_ROOT="$PWD" \
      -e MCP_NO_AUTO_CHROME=1 -e MCP_NO_AUTO_BRIDGE=1 \
      -e RUN_ENGINE=agy \
      -- "${argv[@]}" || return $?
    local pane_id=""
    pane_id="$(tmux list-panes -s -t "$(run_target "$RUN_SESSION")" -F '#{pane_id}' 2>/dev/null | head -n1 || true)"
    if [[ "$pane_id" == %* ]]; then
      tmux set-environment -t "$(run_target "$RUN_SESSION")" IMPOSSIBLE_OS_WRITER_PANE "$pane_id" 2>/dev/null || true
      printf '%s\n' "$pane_id" > ".claude/state/run-pane-id"
    fi
    run_configure_tmux_io "$(run_target "$RUN_SESSION")"
    return 0
  fi
  # An id with no transcript never became a conversation, and --resume would fail on
  # it every time, so it starts fresh instead.
  argv=(claude)
  if [ "$1" = resume ] && [ -n "$id" ] && [ -f "$(run_transcript)" ]; then
    argv+=(--resume "$id")
    prompt="$RUN_RESUME_PROMPT"
  else
    id="$(python3 -c 'import uuid; print(uuid.uuid4())')"
    printf '%s\n' "$id" > "$RUN_SESSION_ID_FILE"
    argv+=(--session-id "$id")
    prompt="$RUN_PROMPT"
  fi
  prompt="$prompt$(run_limit_note)"
  argv+=(--dangerously-skip-permissions --model "$RUN_MODEL" --effort "$RUN_EFFORT" "$prompt")
  tmux set-option -g history-limit 50000 \; \
    new-session -d -s "$RUN_SESSION" -x 200 -y 50 -c "$PWD" -e PATH="$PATH" \
    -e OVERNIGHT_SEQUENCER_RUN=1 -e CLAUDE_PROJECT_DIR="$PWD" \
    -e IMPOSSIBLE_OS_PRIMARY_ROOT="$PWD" \
    -e MCP_NO_AUTO_CHROME=1 -e MCP_NO_AUTO_BRIDGE=1 \
    -e CLAUDE_CODE_AUTO_COMPACT_WINDOW="$RUN_COMPACT_AT" \
    -e RUN_ENGINE=claude \
    -- "${argv[@]}" || return $?
  local pane_id=""
  pane_id="$(tmux list-panes -s -t "$(run_target "$RUN_SESSION")" -F '#{pane_id}' 2>/dev/null | head -n1 || true)"
  if [[ "$pane_id" == %* ]]; then
    tmux set-environment -t "$(run_target "$RUN_SESSION")" IMPOSSIBLE_OS_WRITER_PANE "$pane_id" 2>/dev/null || true
    printf '%s\n' "$pane_id" > ".claude/state/run-pane-id"
  fi
  run_configure_tmux_io "$(run_target "$RUN_SESSION")"
  return 0
}
