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
# Everything after that (stop, status, attach, the heartbeat) takes the identity
# from the record, never from the caller's environment, so a stop from a shell on another server, or
# without the start's RUN_SESSION overrides, still reaches the run. `stop` removes it.
RUN_IDENTITY_FILE=".claude/state/run-identity"
RUN_TMUX_SOCKET=""
RUN_SESSION_REQUESTED="$RUN_SESSION"
RUN_HEARTBEAT_SESSION_REQUESTED="$RUN_HEARTBEAT_SESSION"
# The identity record's one format, checked by one validator (run_identity_valid) on whatever a start
# resolves, before anything is recorded or armed, and on every record read; scripts/session_state.py
# (parse_run_identity, the watcher's reader) checks the same rules: exactly three lines, an absolute socket path, and two
# different session names of 1 to 64 characters from [A-Za-z0-9_-], all of it UTF-8 (tmux rewrites "." and ":" in a
# session name, so a name holding one would not be the name tmux created), neither of them a hands-on terminal's or the watcher's. run_load_identity answers
# 0 (loaded), 1 (no record) or 2 (a record that breaks the format: an error to fix, never "no record").
RUN_IDENTITY_MALFORMED=""
# The operator's hands-on terminals (run-desktop.sh terminal) and the watcher own their names: the run never takes one,
# so nothing that finds a session by name can mistake one for the other.
run_name_is_reserved() { [[ "${1#=}" == impossible-os-terminal-* || "${1#=}" == impossible-os-watcher ]]; }
run_identity_name_ok() { [[ "$1" =~ ^[A-Za-z0-9_-]{1,64}$ ]] && ! run_name_is_reserved "$1"; }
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
  # Bash drops NUL bytes as it reads, which would turn a damaged name into another one: every byte must have arrived.
  if [ "$(printf '%s' "$snap" | wc -c)" -ne "$(stat -c %s "$RUN_IDENTITY_FILE" 2>/dev/null || echo -1)" ]; then
    RUN_IDENTITY_MALFORMED="REFUSED: the run identity $RUN_IDENTITY_FILE is not one run.sh writes; fix or remove it, then retry"
    return 2
  fi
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
# With no record the names are the caller's: one the record could not hold (reserved, or with tmux target syntax in it)
# is refused here, before any verb, status included, reads it.
if ! run_identity_name_ok "$RUN_SESSION" || ! run_identity_name_ok "$RUN_HEARTBEAT_SESSION"; then
  echo "REFUSED: RUN_SESSION '$RUN_SESSION' or RUN_HEARTBEAT_SESSION '$RUN_HEARTBEAT_SESSION' must be 1 to 64 characters from [A-Za-z0-9_-] and not a hands-on terminal's or the watcher's name" >&2
  exit 2
fi
# What a verb that only reads says of session TARGET: alive, not running, or cannot tell (status 2) when tmux did not answer.
run_session_word() {
  local st=0
  run_session_state "$1" || st=$?
  case "$st" in 0) echo alive ;; 1) echo "not running" ;; *) echo "cannot tell (tmux did not answer)"; return 2 ;; esac
}
# For a verb that only reads: a damaged record is said to be one, never read as the default names.
run_refuse_malformed() { [ -z "$RUN_IDENTITY_MALFORMED" ] || { echo "$RUN_IDENTITY_MALFORMED" >&2; return 1; }; }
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
    echo "REFUSED: the run's identity (tmux socket '$sock', sessions '$RUN_SESSION_REQUESTED' and '$RUN_HEARTBEAT_SESSION_REQUESTED') must be an absolute socket path and two different names of 1 to 64 characters from [A-Za-z0-9_-], neither of them impossible-os-terminal-* or impossible-os-watcher" >&2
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
  # OSC 52 clipboard, and generous scrollback so every session handles keyboard + mouse smoothly.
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
  # A verb with no deadline of its own still gets an answer: tmux() below bounds this one query by it.
  local RUN_CMD_DEADLINE="${RUN_CMD_DEADLINE:-$(( $(date +%s) + 10 ))}"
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
  if ! run_identity_name_ok "${target#=}"; then      # by name alone: no query to fail, whatever a record says
    echo "REFUSED: tmux session '${target#=}' is a hands-on terminal or the watcher, or no session name at all: not the run's" >&2
    return 1
  fi
  type -P tmux >/dev/null 2>&1 || return 0
  run_session_state "$target" || st=$?
  [ "$st" -eq 1 ] && return 0
  if [ "$st" -eq 2 ]; then
    echo "REFUSED: cannot tell whether tmux session '${target#=}' exists (tmux did not answer); run the command again" >&2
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
_RUN_MAIN_LOCK_HELD=0
# Every start, stop and reconcile carries a deadline (epoch seconds) in RUN_START_DEADLINE, RUN_STOP_DEADLINE or
# RUN_RECONCILE_DEADLINE (run.sh sets its own when the caller gave none). Every tmux call is then bounded by the
# time left, and one that does not answer in time ends this command with an error: never read as "the session is
# gone", which would let a failed stop report success. With none set (the other verbs) tmux runs unbounded.
RUN_CMD_DEADLINE="${RUN_STOP_DEADLINE:-${RUN_START_DEADLINE:-${RUN_RECONCILE_DEADLINE:-}}}"
case "$RUN_CMD_DEADLINE" in *[!0-9]*) RUN_CMD_DEADLINE="" ;; esac
# The deadline belongs to this one command: a tmux server a start creates copies its
# client's environment, so exported they would reach the heartbeat, which would then refuse every tmux
# call once the start's deadline passed (section 75 round 2).
unset RUN_STOP_DEADLINE RUN_START_DEADLINE RUN_RECONCILE_DEADLINE
run_time_left() {
  local now; now="$(date +%s)"
  if [ -z "$RUN_CMD_DEADLINE" ]; then echo "${1:-10}"; return; fi
  local left=$(( RUN_CMD_DEADLINE - now ))
  [ "$left" -gt 0 ] || left=0
  [ -n "${1:-}" ] && [ "$left" -gt "$1" ] && left="$1"
  echo "$left"
}
# With a deadline, every tmux call is bounded by the time left, on the run's recorded server (named here and
# read at call time: run_resolve_identity may set it after this file loads; section 75 round 1). One that does
# not answer in time ends the command with the deadline's status 124, or, with RUN_TMUX_RETURN=1 (the
# heartbeat, which must outlive a failed call), returns 124 to its caller. Without a deadline it is the plain
# socket-aware call above.
tmux() {
  local left rc=0 sock=()
  [ -n "$RUN_TMUX_SOCKET" ] && sock=(-S "$RUN_TMUX_SOCKET")
  if [ -z "$RUN_CMD_DEADLINE" ]; then command tmux "${sock[@]}" "$@"; return; fi
  left="$(run_time_left 10)"
  if [ "$left" -le 0 ]; then
    echo "REFUSED: the command's deadline passed before tmux could answer; run the command again" >&2
    [ "${RUN_TMUX_RETURN:-}" = 1 ] && return 124
    exit 124
  fi
  # TERM and its kill grace both fit inside what is left: a grace of 1 s with the TERM a second early when the
  # deadline binds, or half a second each in its last second. timeout runs the binary, never this function.
  local secs="$left" grace=1
  if [ "$left" -le 1 ]; then secs=0.5; grace=0.5
  elif [ "$(run_time_left 999999)" -le 10 ]; then secs=$(( left - 1 )); fi
  timeout -k "$grace" "$secs" tmux "${sock[@]}" "$@" || rc=$?
  if [ "$rc" = "124" ] || [ "$rc" = "137" ]; then
    echo "REFUSED: tmux did not answer within the command's deadline; run the command again" >&2
    [ "${RUN_TMUX_RETURN:-}" = 1 ] && return 124
    exit 124                                  # the deadline's own status
  fi
  return "$rc"
}
run_acquire_main_lock() {
  mkdir -p "$(dirname "$RUN_MAIN_LOCK")" || return 1
  if ! command -v flock >/dev/null 2>&1; then
    echo "REFUSED: flock utility is required for main runner locking" >&2
    return 1
  fi
  # A command whose deadline has already passed changes nothing: it is refused with the deadline's own
  # status before it takes the lock (section 82: a launcher that timed out never arms later).
  if [ -n "$RUN_CMD_DEADLINE" ] && [ "$(run_time_left 1)" -le 0 ]; then
    echo "REFUSED: the command's deadline passed before the main runner lock was taken" >&2
    return 124
  fi
  exec 9>"$RUN_MAIN_LOCK" || return 1
  if ! flock -w "$(run_time_left 10)" 9; then
    exec 9>&-
    echo "REFUSED: timed out waiting for main runner lock ($RUN_MAIN_LOCK)" >&2
    [ -n "$RUN_CMD_DEADLINE" ] && return 124    # the command's deadline ran out: its timeout status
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
run_transcript() {   # [ID [PATH]]: the conversation to look for and its saved transcript path; by default the saved ones
  local id p have_p=0
  if [ "$#" -ge 1 ]; then id="$1"; else id="$(cat "$RUN_SESSION_ID_FILE" 2>/dev/null || true)"; fi
  if [ "$#" -ge 2 ]; then p="$2"; have_p=1; fi
  id="${id//[[:space:]]/}"
  run_valid_session_id "$id" || id=""
  if [ "$RUN_ENGINE" = agy ]; then
    if [ "$have_p" -eq 1 ] || [ -s "$RUN_TRANSCRIPT_PATH_FILE" ]; then
      [ "$have_p" -eq 1 ] || p="$(cat "$RUN_TRANSCRIPT_PATH_FILE" 2>/dev/null || true)"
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
  # A start that recorded its identity launches on exactly that one (RUN_IDENTITY_FIXED), never on one resolved
  # again, which could fall back to this caller's server (section 82).
  [ "${RUN_IDENTITY_FIXED:-}" = 1 ] || run_resolve_identity || return $?
  # tmux makes its default socket's directory only when it picks the socket itself; with -S it does not, so on a
  # cold boot (an empty /tmp, no client yet) the directory is made here, private to this user (section 82).
  if [ -n "$RUN_TMUX_SOCKET" ] && [ ! -d "${RUN_TMUX_SOCKET%/*}" ]; then
    ( umask 077 && mkdir -p "${RUN_TMUX_SOCKET%/*}" ) || return 1
  fi   # recorded before anything exists there, so no writer is
  run_publish_identity || return 1             # ever left unrecorded
  # The saved binding is read with its status: one that exists but cannot be read refuses the launch rather
  # than starting a fresh conversation over it (section 82).
  local tpath=""                               # read once; the launch decides from this value alone
  if [ -e "$RUN_TRANSCRIPT_PATH_FILE" ]; then
    tpath="$(cat "$RUN_TRANSCRIPT_PATH_FILE")" \
      || { echo "REFUSED: could not read $RUN_TRANSCRIPT_PATH_FILE; run the command again" >&2; return 1; }
    tpath="${tpath%$'\n'}"
  fi
  if [ -s "$RUN_SESSION_ID_FILE" ]; then
    id="$(cat "$RUN_SESSION_ID_FILE")" || { echo "REFUSED: could not read $RUN_SESSION_ID_FILE; run the command again" >&2; return 1; }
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
    if [ "$1" = resume ] && [ -n "$id" ] && [ -f "$(run_transcript "$id" "$tpath")" ]; then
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
  if [ "$1" = resume ] && [ -n "$id" ] && [ -f "$(run_transcript "$id" "$tpath")" ]; then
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

# --- Crash-safe start, stop and boot recovery (section 82) -------------------------------------------
# A start or a stop records what it is doing in RUN_OP_FILE before its first change and removes the record
# last, all under the main-runner lock. Whoever takes the lock next and finds a record knows its writer is
# gone (the lock, never a pid, finds an orphan) and settles it with run_reconcile:
#   - a stop is finished (run_stop_locked is repeatable);
#   - a start that reached `committed` is completed (the run is up and boot may bring it back);
#   - any other start is rolled back: the sessions it launched are ended (on the server and names it
#     recorded, never the caller's) and the conversation binding it found (engine, session id, transcript
#     path, snapshotted before the record) is put back exactly. A start that found the run live or armed, or
#     was a resume, then keeps the run armed with the bound it was asked to create; any other is discarded
#     with its marker and the bound it created.
# A session state that cannot be told keeps the record for a retry; nothing is discarded on a guess.
#
# Boot recovery reads RUN_RESUME_OK: written only once a start committed (its writer and heartbeat up) and
# removed by a stop before anything else. RUN_RECORDS_FLAG says this checkout has committed a start or begun
# a stop that keeps these records, so a marker with neither is a run armed before them (it resumes once).
RUN_OP_FILE=".claude/state/run-op"
RUN_RESUME_OK=".claude/state/run-resume-ok"
RUN_RECORDS_FLAG=".claude/state/run-records"
RUN_OP_BIND=".claude/state/run-op.bind"     # the conversation binding a start found, restored if it does not commit

# run_sync_state: what this command has written under .claude/state reaches the disk (the files and the
# directory entries), so a host crash cannot bring back state a stop or start already reported as changed.
run_sync_state() {   # only the runner's own files: unrelated state (logs, tool history) is never waited on
  local f files=()
  for f in "$RUN_OP_FILE" "$RUN_RESUME_OK" "$RUN_RECORDS_FLAG" "$RUN_MARKER" "$RUN_SHIP_LIMIT" \
      "$RUN_IDENTITY_FILE" "$RUN_ENGINE_FILE" "$RUN_SESSION_ID_FILE" "$RUN_TRANSCRIPT_PATH_FILE" \
      .claude/state/sequencer-fixpoint "$RUN_OP_BIND" "$RUN_OP_BIND"/*; do
    [ -e "$f" ] && files+=("$f")
  done
  sync ${files[@]+"${files[@]}"} .claude/state 2>/dev/null || sync
}
# run_op_write KEY=VALUE...: the whole record, replaced in one rename and on disk before anything acts on it.
run_op_write() {
  mkdir -p .claude/state || return 1
  local tmp
  tmp="$(mktemp .claude/state/run-op.XXXXXX)" || return 1
  # The contents are on disk before the name points at them: a host crash never leaves an empty record.
  printf '%s\n' "$@" > "$tmp" && sync "$tmp" && mv -f "$tmp" "$RUN_OP_FILE" || { rm -f "$tmp"; return 1; }
  run_sync_state || return 1
}
# run_op_get KEY: the value in the record, empty when there is no record or no such key.
run_op_get() {
  [ -f "$RUN_OP_FILE" ] || return 0
  local line
  while IFS= read -r line; do
    [ "${line%%=*}" = "$1" ] && { printf '%s' "${line#*=}"; return 0; }
  done < "$RUN_OP_FILE"
  return 0
}
# run_op_set KEY VALUE: the record with one field changed, in one rename.
run_op_set() {
  local line out=() seen=0
  if [ -f "$RUN_OP_FILE" ]; then
    while IFS= read -r line; do
      if [ "${line%%=*}" = "$1" ]; then out+=("$1=$2"); seen=1; else out+=("$line"); fi
    done < "$RUN_OP_FILE"
  fi
  [ "$seen" -eq 1 ] || out+=("$1=$2")
  run_op_write "${out[@]}"
}
# run_write_file PATH CONTENT: PATH holds CONTENT, replaced in one rename.
run_write_file() {
  local tmp
  tmp="$(mktemp "$1.XXXXXX")" || return 1
  printf '%s\n' "$2" > "$tmp" && mv -f "$tmp" "$1" || { rm -f "$tmp"; return 1; }
}

# run_stop_locked: the stop, with the lock held. Every step can be repeated, so a stop interrupted at any
# point is finished by running this again; it leaves its record when it fails, for that retry.
run_stop_locked() {
  local t st
  mkdir -p .claude/state
  if [ "$(run_op_get op)" = stop ]; then
    # A replay acts on the server and sessions the interrupted stop recorded, never on this caller's.
    RUN_TMUX_SOCKET="$(run_op_get sock)"; RUN_SESSION="$(run_op_get session)"
    RUN_HEARTBEAT_SESSION="$(run_op_get heartbeat)"
    if [ -z "$RUN_TMUX_SOCKET" ] || [ -z "$RUN_SESSION" ] || [ -z "$RUN_HEARTBEAT_SESSION" ]; then
      echo "REFUSED: $RUN_OP_FILE names no sessions for the stop; fix or remove it, then retry" >&2
      return 1
    fi
    RUN_T="$(run_target "$RUN_SESSION")"
    HEART_T="$(run_target "$RUN_HEARTBEAT_SESSION")"
    run_verify_session_owner "$HEART_T" || return 1
    run_verify_session_owner "$RUN_T" || return 1
  else
    # A new stop acts on the run's recorded identity, even when its server is gone (then there is nothing
    # there to end); only a run that never recorded one is looked for on this caller's server. The sessions
    # are checked before the stop is accepted, so a refused stop leaves nothing for the next command to replay.
    local id_rc=0
    run_load_identity || id_rc=$?
    if [ "$id_rc" -eq 2 ]; then echo "$RUN_IDENTITY_MALFORMED" >&2; return 1; fi
    if [ "$id_rc" -ne 0 ]; then run_resolve_identity || return 1; fi
    RUN_T="$(run_target "$RUN_SESSION")"
    HEART_T="$(run_target "$RUN_HEARTBEAT_SESSION")"
    run_verify_session_owner "$HEART_T" || return 1
    run_verify_session_owner "$RUN_T" || return 1
    run_op_write op=stop "pid=$$" "sock=$RUN_TMUX_SOCKET" "session=$RUN_SESSION" "heartbeat=$RUN_HEARTBEAT_SESSION" \
      || { echo "REFUSED: could not record the stop" >&2; return 1; }
  fi
  : > "$RUN_RECORDS_FLAG" || return 1         # after the record: an interrupted first stop is replayed, never legacy
  rm -f "$RUN_RESUME_OK" || return 1         # first: from here a boot never resumes this run
  rm -f "$RUN_MARKER" || return 1
  rm -f "$RUN_SHIP_LIMIT" || return 1
  tmux kill-session -t "$HEART_T" 2>/dev/null || true
  tmux kill-session -t "$RUN_T" 2>/dev/null || true
  # Stopped means gone: a session that survived its kill is a failed stop, and the caller retries.
  # A session tmux cannot answer for is not gone either: the identity stays for the retry.
  for t in "$HEART_T" "$RUN_T"; do
    st=0
    run_session_state "$t" || st=$?
    if [ "$st" -eq 0 ]; then
      echo "REFUSED: tmux session ${t#=} survived its kill; run 'bash scripts/run.sh stop' again" >&2
      return 1
    elif [ "$st" -eq 2 ]; then
      echo "REFUSED: cannot tell whether tmux session ${t#=} is gone; run 'bash scripts/run.sh stop' again" >&2
      return 1
    fi
  done
  # The phase is cleared whenever it is still active, so a
  # stop retried after an interruption (sessions and marker already gone) still clears it; a failed clear
  # fails the stop, and the retry clears it then.
  # Whether the phase is active is read once, with its status: a read that fails keeps the record.
  local active=1
  if [ -f .claude/state/sequencer-run.json ]; then
    active=0
    grep -q '"active": *true' .claude/state/sequencer-run.json || active=$?
    if [ "$active" -gt 1 ]; then
      echo "REFUSED: could not read the run phase; run 'bash scripts/run.sh stop' again" >&2
      return 1
    fi
  fi
  if [ "$active" -eq 0 ]; then
    if ! python3 .claude/hooks/run_phase_guard.py clear "stopped via run.sh" >/dev/null 2>&1; then
      echo "REFUSED: could not clear the run phase; run 'bash scripts/run.sh stop' again" >&2
      return 1
    fi
  fi
  rm -f "$RUN_IDENTITY_FILE" || return 1     # the next start records the identity it uses
  run_sync_state || return 1                              # the stopped state is on disk before the record goes
  rm -f "$RUN_OP_FILE" || return 1            # last: the stop is finished
  run_sync_state || return 1
  return 0
}

# run_bind_snapshot: the conversation binding as this start finds it, taken before its record is written.
run_bind_snapshot() {
  local f name
  rm -rf "$RUN_OP_BIND" && mkdir -p "$RUN_OP_BIND" || return 1
  for f in "$RUN_ENGINE_FILE" "$RUN_SESSION_ID_FILE" "$RUN_TRANSCRIPT_PATH_FILE"; do
    name="${f##*/}"
    [ -f "$f" ] && { cp -p "$f" "$RUN_OP_BIND/$name" || return 1; }
  done
  run_sync_state || return 1                              # the snapshot is on disk before the record that relies on it
  return 0
}
# run_bind_restore: the binding the snapshot holds is put back exactly; a file it did not hold is removed.
run_bind_restore() {
  local f name tmp
  [ -d "$RUN_OP_BIND" ] || return 0
  for f in "$RUN_ENGINE_FILE" "$RUN_SESSION_ID_FILE" "$RUN_TRANSCRIPT_PATH_FILE"; do
    name="${f##*/}"
    if [ -f "$RUN_OP_BIND/$name" ]; then
      tmp="$(mktemp "$f.XXXXXX")" || return 1
      cp -p "$RUN_OP_BIND/$name" "$tmp" && mv -f "$tmp" "$f" || { rm -f "$tmp"; return 1; }
    else
      rm -f "$f" || return 1
    fi
  done
  return 0
}

# run_complete_start: a start that committed (its writer and heartbeat were up) is finished. Repeatable.
run_complete_start() {
  local limit
  limit="$(run_op_get limit)"                 # the bound the start was asked to create, if a crash lost it
  if [ "$(run_op_get creates_limit)" = 1 ] && [ -n "$limit" ] && [ ! -s "$RUN_SHIP_LIMIT" ]; then
    run_write_file "$RUN_SHIP_LIMIT" "$limit" || return 1
  fi
  : > "$RUN_RECORDS_FLAG" && date -Is > "$RUN_RESUME_OK" || return 1
  run_sync_state || return 1
  rm -f "$RUN_OP_FILE" || return 1
  run_sync_state || return 1
  rm -rf "$RUN_OP_BIND"
}

# run_commit_start: the one way a start is committed (a start, the heartbeat it created, or a recovery): what
# the launch wrote (the conversation binding above all) is on disk before the commit is, then it is finished.
run_commit_start() {
  run_sync_state || return 1
  run_op_set committed 1 || return 1
  run_complete_start
}

# run_rollback_start: the sessions an unfinished start launched are ended, on the server and names it
# recorded (never the caller's), after the ownership checks; a heartbeat that was there before it is kept.
# Then the conversation binding it found is put back. A session that cannot be told keeps the record.
run_rollback_start() {
  local t st targets=() sock run heart
  if [ "$(run_op_get launched)" = 1 ]; then
    sock="$(run_op_get sock)"; run="$(run_op_get session)"; heart="$(run_op_get heartbeat)"
    if [ -z "$sock" ] || [ -z "$run" ] || [ -z "$heart" ]; then
      echo "REFUSED: $RUN_OP_FILE names no sessions for a start that launched; fix or remove it, then retry" >&2
      return 1
    fi
    RUN_TMUX_SOCKET="$sock"; RUN_SESSION="$run"; RUN_HEARTBEAT_SESSION="$heart"
    RUN_T="$(run_target "$run")"; HEART_T="$(run_target "$heart")"
    targets=("$RUN_T")
    [ "$(run_op_get heart_before)" = 1 ] || targets+=("$HEART_T")
    for t in "${targets[@]}"; do
      run_verify_session_owner "$t" || return 1
      tmux kill-session -t "$t" 2>/dev/null || true
    done
    for t in "${targets[@]}"; do
      st=0
      run_session_state "$t" || st=$?
      if [ "$st" -ne 1 ]; then
        echo "REFUSED: could not end session ${t#=} of an unfinished start; run the command again" >&2
        return 1
      fi
    done
  fi
  # A start that found its writer alive never changed the binding, and that writer may have written its own
  # since the snapshot: nothing is put back over it.
  [ "$(run_op_get live_before)" = 1 ] && return 0
  run_bind_restore
}

# run_discard_start: an unfinished fresh start is undone: rolled back, then its marker, its boot permission
# and the bound it created are removed.
run_discard_start() {
  run_rollback_start || return 1
  # The identity stays: it names where this checkout's runner lives, so the next command (a stop above all)
  # acts on that server and never falls back to its caller's. Only a finished stop removes it.
  rm -f "$RUN_RESUME_OK" "$RUN_MARKER" || return 1
  if [ "$(run_op_get creates_limit)" = 1 ]; then rm -f "$RUN_SHIP_LIMIT" || return 1; fi
  run_sync_state || return 1                              # the undone state is on disk before the record goes
  rm -f "$RUN_OP_FILE" || return 1            # before the snapshot: a replay never restores from a partial one
  run_sync_state || return 1
  rm -rf "$RUN_OP_BIND"
  return 0
}

# run_keep_start: an unfinished start of a run that was meant to be up is rolled back and the run kept armed,
# with the bound it was asked to create, for the next start (or the boot service's retry) to bring up.
run_keep_start() {
  local limit
  run_rollback_start || return 1
  limit="$(run_op_get limit)"
  if [ "$(run_op_get creates_limit)" = 1 ] && [ -n "$limit" ] && [ ! -s "$RUN_SHIP_LIMIT" ]; then
    run_write_file "$RUN_SHIP_LIMIT" "$limit" || return 1
  fi
  run_sync_state || return 1
  rm -f "$RUN_OP_FILE" || return 1            # before the snapshot: a replay never restores from a partial one
  run_sync_state || return 1
  rm -rf "$RUN_OP_BIND"
}

# run_start_sessions_up: whether both sessions an unfinished start launched are up and this checkout's, on
# the server and names it recorded: 0 both are, 1 not both, 2 cannot be told (the record is then kept).
run_start_sessions_up() {
  local t st sock run heart
  sock="$(run_op_get sock)"; run="$(run_op_get session)"; heart="$(run_op_get heartbeat)"
  [ -n "$sock" ] && [ -n "$run" ] && [ -n "$heart" ] || return 1
  RUN_TMUX_SOCKET="$sock"; RUN_SESSION="$run"; RUN_HEARTBEAT_SESSION="$heart"
  # With no heartbeat before it, an owned heartbeat on the recorded server is this start's own, created after
  # its writer: the launch finished, even if the writer has since died (the heartbeat brings it back).
  if [ "$(run_op_get heart_before)" != 1 ]; then
    st=0
    run_session_state "$(run_target "$heart")" || st=$?
    [ "$st" -eq 2 ] && return 2
    if [ "$st" -eq 0 ]; then
      run_verify_session_owner "$(run_target "$heart")" >/dev/null 2>&1 || return 2
      return 0
    fi
  fi
  for t in "$(run_target "$run")" "$(run_target "$heart")"; do
    st=0
    run_session_state "$t" || st=$?
    [ "$st" -eq 2 ] && return 2
    [ "$st" -eq 0 ] || return 1
    # A session that is up but whose owner cannot be read is not a reason to end it: cannot tell, keep the record.
    run_verify_session_owner "$t" >/dev/null 2>&1 || return 2
  done
  return 0
}

# run_reconcile: settle a record an interrupted start or stop left. The lock must be held. 0 when the record
# is settled (or there was none), non-zero when it could not be: the caller refuses and keeps it for a retry.
run_reconcile() {
  [ -f "$RUN_OP_FILE" ] || return 0
  case "$(run_op_get op)" in
    stop) run_stop_locked ;;
    start)
      # The record names the server this start acts on; if the identity was not yet published, it is now, so
      # every later command (a stop above all) acts on that server and never falls back to its caller's.
      if [ ! -s "$RUN_IDENTITY_FILE" ] && [ -n "$(run_op_get sock)" ] && [ -n "$(run_op_get session)" ] \
          && [ -n "$(run_op_get heartbeat)" ]; then
        RUN_TMUX_SOCKET="$(run_op_get sock)"; RUN_SESSION="$(run_op_get session)"
        RUN_HEARTBEAT_SESSION="$(run_op_get heartbeat)"
        run_publish_identity || return 1
      fi
      if [ "$(run_op_get committed)" = 1 ]; then run_complete_start; return; fi
      if [ "$(run_op_get launched)" = 1 ]; then
        # Interrupted after both sessions were up: it only missed its commit, which is made here.
        local up=0
        run_start_sessions_up || up=$?
        if [ "$up" -eq 2 ]; then
          echo "REFUSED: cannot tell whether the sessions of an unfinished start are up; run the command again" >&2
          return 1
        fi
        if [ "$up" -eq 0 ]; then run_commit_start; return; fi
      fi
      if [ "$(run_op_get live_before)" = 1 ] || [ "$(run_op_get resume)" = 1 ]; then run_keep_start
      else run_discard_start
      fi
      ;;
    *) echo "REFUSED: $RUN_OP_FILE is not a record run.sh writes; fix or remove it, then retry" >&2; return 1 ;;
  esac
}

# run_resume_admitted: at boot, whether this run is one to bring back: 0 resume it, 1 it stays down (stopped or
# finished), 2 cannot be told (the bound could not be read; the boot attempt fails and the service retries).
# The lock must be held and any record reconciled. A run armed before these records existed resumes once.
run_resume_admitted() {
  local lim=0
  [ -f "$RUN_MARKER" ] || return 1
  [ -f .claude/state/sequencer-fixpoint ] && return 1
  python3 .claude/hooks/run_phase_guard.py ship-limit-state 2>/dev/null || lim=$?
  [ "$lim" -eq 0 ] && return 1               # the bound is reached: finished
  [ "$lim" -eq 1 ] || return 2               # a failed count, or anything else, cannot be told
  [ -f "$RUN_RESUME_OK" ] && return 0
  [ -f "$RUN_RECORDS_FLAG" ] && return 1      # these records exist and say no
  return 0                                    # armed before the records: resume it once
}
