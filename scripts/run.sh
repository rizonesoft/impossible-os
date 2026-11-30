#!/usr/bin/env bash
# run.sh -- the run, under one roof: one session (Claude Code or Antigravity CLI) in tmux, plus its heartbeat.
#
#   bash scripts/run.sh start                      start the run, or resume it if it was running
#   bash scripts/run.sh start --engine claude|agy  choose the writer engine (default: claude or last engine)
#   bash scripts/run.sh start --ships N            the same, stopping after N sections ship
#   bash scripts/run.sh attach                     watch it and talk to it (detach: Ctrl-b d)
#   bash scripts/run.sh watch                      watch it with the keyboard off (detach: Ctrl-b d)
#   bash scripts/run.sh status                     alive or not, engine, and the health numbers
#   bash scripts/run.sh stop                       stop it; `start` picks the work up again
#   bash scripts/run.sh autostart                  start it only if it was live (the boot service runs this)
#
# `start` installs a systemd user service that runs `autostart` when WSL boots, so a
# run that was live comes back after a WSL restart or a Windows reboot, and a stopped
# run stays stopped. The service records the PATH `start` was run with.
#
# Subagents and Codex still run separately. Everything else is this one session, so
# there is nothing to relaunch and no second process to coordinate with. Design:
# docs/specs/2026-11-07-run-supervisor-design.md. A run may not edit this file.
set -uo pipefail
_SELF="${BASH_SOURCE[0]}"
_SELF_DIR="${_SELF%/*}"
[ "$_SELF_DIR" = "$_SELF" ] && _SELF_DIR="."
ROOT="$(cd "$_SELF_DIR/.." && pwd -P)"
cd "$ROOT" || exit 1
# Every start, stop and reconcile holds the runner lock while it calls tmux, so each has a deadline: a lane
# command passes its own, a boot resume sets one (autostart), and a command run by hand gets this default, so
# a tmux server that stops answering ends it with status 124 instead of holding the lock (section 82).
RUN_HAND_DEADLINE_SECS="${RUN_HAND_DEADLINE_SECS:-600}"
case "$RUN_HAND_DEADLINE_SECS" in
  ''|*[!0-9]*) RUN_HAND_DEADLINE_SECS=600 ;;
  *) RUN_HAND_DEADLINE_SECS="${RUN_HAND_DEADLINE_SECS#"${RUN_HAND_DEADLINE_SECS%%[!0]*}"}"   # decimal, never octal
     if [ -z "$RUN_HAND_DEADLINE_SECS" ] || [ "${#RUN_HAND_DEADLINE_SECS}" -gt 5 ] \
         || [ "$RUN_HAND_DEADLINE_SECS" -gt 86400 ]; then RUN_HAND_DEADLINE_SECS=600; fi ;;
esac
# Each verb reads only its own deadline; one that is malformed, or set for another verb, is replaced by the
# hand default, so a deadline can never be switched off by a bad value.
case "${1:-}" in
  start|stop|reconcile)
    _verb_var="RUN_$(printf '%s' "$1" | tr '[:lower:]' '[:upper:]')_DEADLINE"
    _verb_val="${!_verb_var:-}"
    unset RUN_START_DEADLINE RUN_STOP_DEADLINE RUN_RECONCILE_DEADLINE
    case "$_verb_val" in ''|*[!0-9]*) _verb_val="$(( $(date +%s) + RUN_HAND_DEADLINE_SECS ))" ;; esac
    export "$_verb_var=$_verb_val"
    unset _verb_var _verb_val
    ;;
esac
# An engine named in the environment is the caller's choice; otherwise the saved one is read after any
# interrupted start is settled (a switch it began is undone first).
RUN_ENGINE_GIVEN="${RUN_ENGINE:-}"
# shellcheck source=scripts/overnight/run-common.sh
. "$ROOT/scripts/overnight/run-common.sh"
RUN_T="$(run_target "$RUN_SESSION")"
HEART_T="$(run_target "$RUN_HEARTBEAT_SESSION")"
RUN_SYSTEMD_DIR="${RUN_SYSTEMD_DIR:-$HOME/.config/systemd/user}"
RUN_BOOT_START_SECS=600                         # a boot resume's own deadline (autostart)
RUN_UNIT="impossible-os-run.service"

# One value inside a double-quoted systemd setting: backslash, quote and the %
# specifier are escaped, and `$` too where systemd would expand it (ExecStart).
sd_quote() {
  local v="$1"
  v="${v//\\/\\\\}"
  v="${v//\"/\\\"}"
  v="${v//%/%%}"
  [ "${2:-}" = exec ] && v="${v//\$/\$\$}"
  printf '%s' "$v"
}

# The boot service. Rewritten on every start so it carries the current PATH and repo path.
install_autostart() {
  [ "${RUN_NO_AUTOSTART:-}" = "1" ] && return 0
  command -v systemctl >/dev/null 2>&1 \
    || { echo "note: no systemctl, so the run will not come back after a WSL restart"; return 0; }
  mkdir -p "$RUN_SYSTEMD_DIR" || { echo "note: could not create $RUN_SYSTEMD_DIR, so the boot service was not updated"; return 0; }
  local unit="$RUN_SYSTEMD_DIR/$RUN_UNIT" tmp
  # Written beside the unit and renamed over it, each step checked: a failed update is reported, never taken
  # for the new unit (the old one may lack the retry policy). The run the operator asked for still starts.
  tmp="$(mktemp "$unit.XXXXXX")" || { echo "note: could not write the boot service, so it was not updated"; return 0; }
  {
    echo "[Unit]"
    echo "Description=Impossible OS run: resume at boot if it was live"
    echo "After=default.target"
    echo "# An interrupted resume is retried with a growing delay, at most ten times an hour."
    echo "StartLimitIntervalSec=3600"
    echo "StartLimitBurst=10"
    echo ""
    echo "[Service]"
    echo "Type=oneshot"
    echo "# The run's tmux server lives in this service's cgroup; it must outlive ExecStart."
    echo "RemainAfterExit=yes"
    echo "TimeoutStartSec=$(( RUN_BOOT_START_SECS + 120 ))"
    echo "Restart=on-failure"
    echo "RestartSec=15"
    echo "RestartSteps=5"
    echo "RestartMaxDelaySec=300"
    echo "Environment=\"PATH=$(sd_quote "$PATH")\""
    # The runner lock this start took and the state home it read the lanes from, so the boot resume takes the
    # same lock and sees the same lanes as every operator command.
    echo "Environment=\"RUN_MAIN_LOCK=$(sd_quote "$RUN_MAIN_LOCK")\""
    echo "Environment=\"XDG_STATE_HOME=$(sd_quote "$(run_xdg_state_home)")\""
    echo "ExecStart=/bin/bash \"$(sd_quote "$ROOT/scripts/run.sh" exec)\" autostart"
    echo ""
    echo "[Install]"
    echo "WantedBy=default.target"
  } > "$tmp" || { rm -f "$tmp"; echo "note: could not write the boot service, so it was not updated"; return 0; }
  if cmp -s "$tmp" "$unit"; then
    rm -f "$tmp"
  else
    if ! mv -f "$tmp" "$unit"; then
      rm -f "$tmp"
      echo "note: could not replace $unit, so the boot service is the old one (it may not retry an interrupted resume)"
      return 0
    fi
    systemctl --user daemon-reload >/dev/null 2>&1 \
      || echo "note: systemctl --user daemon-reload failed, so the boot service may still be the old one"
  fi
  systemctl --user enable "$RUN_UNIT" >/dev/null 2>&1 \
    || { echo "note: could not enable $RUN_UNIT, so the run will not come back after a WSL restart"; return 0; }
  # The unit, its directory and the enablement link are on disk before the start commits, so a host crash
  # never leaves a committed run with no boot service to bring it back.
  local wants="$RUN_SYSTEMD_DIR/default.target.wants"
  [ -d "$wants" ] || wants=""
  # The whole filesystem holding the unit (-f), which covers directories this install created above it.
  sync -f "$unit" 2>/dev/null || sync "$unit" "$RUN_SYSTEMD_DIR" ${wants:+"$wants"} 2>/dev/null || sync \
    || echo "note: could not flush the boot service to disk, so a crash now may lose it"
}

case "${1:-status}" in
  start)
    shift
    ships_arg=""
    resume_mode=0
    while [ "$#" -gt 0 ]; do
      case "$1" in
        --resume)                               # the boot service: decided under the lock (autostart)
          resume_mode=1
          shift
          ;;
        --ships)
          [ "$#" -ge 2 ] || { echo "usage: run.sh start [--ships N] [--engine claude|agy]" >&2; exit 2; }
          case "$2" in
            ''|*[!0-9]*|0) echo "usage: run.sh start [--ships N] [--engine claude|agy]" >&2; exit 2 ;;
          esac
          ships_arg="$2"
          shift 2
          ;;
        --engine)
          [ "$#" -ge 2 ] || { echo "usage: run.sh start [--ships N] [--engine claude|agy]" >&2; exit 2; }
          RUN_ENGINE="$2"
          RUN_ENGINE_GIVEN="$2"
          shift 2
          ;;
        *)
          echo "usage: run.sh start [--ships N] [--engine claude|agy]" >&2
          exit 2
          ;;
      esac
    done
    run_validate_engine "$RUN_ENGINE" || exit 2
    run_apply_engine_defaults
    # The lock first, then any start or stop another command left unfinished is settled, and a boot decides
    # whether there is a run to bring back, all before the checks only a launch needs: a missing writer CLI
    # must not keep a pending stop from finishing, or fail a boot that has nothing to resume (section 82).
    run_acquire_main_lock || exit $?
    run_reconcile || { rc=$?; run_release_main_lock; exit "$rc"; }
    if [ -z "$RUN_ENGINE_GIVEN" ]; then       # the saved engine as the reconcile left it
      RUN_ENGINE=""
      # Claude only when no engine was saved: a saved one that cannot be read refuses, never switches engine.
      if [ -e "$RUN_ENGINE_FILE" ]; then
        RUN_ENGINE="$(cat "$RUN_ENGINE_FILE")" \
          || { run_release_main_lock; echo "REFUSED: could not read the saved engine; run the start again" >&2; exit 1; }
      fi
      RUN_ENGINE="${RUN_ENGINE//[[:space:]]/}"
      RUN_ENGINE="${RUN_ENGINE:-claude}"
      run_validate_engine "$RUN_ENGINE" || { run_release_main_lock; exit 2; }
      run_apply_engine_defaults
    fi
    if [ "$resume_mode" -eq 1 ]; then
      adm=0; run_resume_admitted || adm=$?
      if [ "$adm" -eq 1 ]; then
        run_release_main_lock
        echo "no live run to resume"
        exit 0
      elif [ "$adm" -ne 0 ]; then
        run_release_main_lock
        echo "REFUSED: cannot tell whether the run reached its bound; the boot service tries again" >&2
        exit 1
      fi
    fi
    for tool in tmux git python3 clang-19 nasm ld.lld-19; do
      type -P "$tool" >/dev/null 2>&1 || { echo "REFUSED: $tool is not installed. Run: bash scripts/setup.sh" >&2; exit 1; }
    done
    # The session runs in a tmux pane: without the writer CLI on PATH the pane dies at once and
    # `start` would still say "started". A non-login shell (a desktop shortcut) lacks ~/.local/bin.
    if [ "$RUN_ENGINE" = agy ]; then
      command -v agy >/dev/null 2>&1 \
        || { echo "REFUSED: agy is not on PATH ($PATH). Start from a login shell (bash -l)." >&2; exit 1; }
      if run_is_agy_orchestrator "$RUN_MODEL" && [ -n "$RUN_EFFORT" ]; then
        echo "REFUSED: model '$RUN_MODEL' manages its own effort and rejects --effort" >&2
        exit 2
      fi
      if ! python3 -c 'import json; json.load(open(".agents/hooks.json")); json.load(open(".agents/skills.json"))' 2>/dev/null; then
        echo "REFUSED: .agents/hooks.json or .agents/skills.json is missing or invalid JSON" >&2
        exit 1
      fi
    else
      command -v claude >/dev/null 2>&1 \
        || { echo "REFUSED: claude is not on PATH ($PATH). Start from a login shell (bash -l)." >&2; exit 1; }
      if ! denied="$(python3 scripts/overnight/skill_denies.py "$ROOT")"; then
        { echo "REFUSED: a permission deny refuses a skill the run needs:"; printf '  %s\n' "$denied"; } >&2
        exit 1
      fi
    fi
    # The identity (server and session names) is resolved first, so every check below and the launch
    # look at the same server and names; it is recorded only by the launch, after every check passed.
    run_resolve_identity || { rc=$?; run_release_main_lock; exit "$rc"; }
    run_check_session_id || { rc=$?; run_release_main_lock; exit "$rc"; }   # before anything is recorded or armed
    RUN_T="$(run_target "$RUN_SESSION")"
    HEART_T="$(run_target "$RUN_HEARTBEAT_SESSION")"
    run_check_four_lane_conflict || {
      rc=$?
      run_release_main_lock
      exit "$rc"
    }
    run_verify_session_owner "$RUN_T" || { run_release_main_lock; exit 1; }
    run_verify_session_owner "$HEART_T" || { run_release_main_lock; exit 1; }
    is_live=0
    wr_st=0; run_session_state "$RUN_T" || wr_st=$?
    if [ "$wr_st" -eq 2 ]; then                 # cannot be told: nothing is changed on a guess (section 82)
      run_release_main_lock
      echo "REFUSED: cannot tell whether the writer session exists; run the start again" >&2
      exit 1
    fi
    if [ "$wr_st" -eq 0 ]; then
      is_live=1
      live_engine="claude"
      if [ -s "$RUN_ENGINE_FILE" ]; then
        live_engine="$(cat "$RUN_ENGINE_FILE")" \
          || { run_release_main_lock; echo "REFUSED: could not read the saved engine; run the start again" >&2; exit 1; }
        live_engine="${live_engine//[[:space:]]/}"
        [ -n "$live_engine" ] || live_engine="claude"
      fi
      if [ "$live_engine" != "$RUN_ENGINE" ]; then
        run_release_main_lock
        echo "REFUSED: run is already alive on '$live_engine' (stop it before switching to '$RUN_ENGINE')" >&2
        exit 2
      fi
    fi
    mkdir -p .claude/state
    # Everything above only read. From here the start changes state, so it first records what it is about to
    # do (an interrupted start is settled from this record by the next holder of the lock), and a lane
    # command's start whose deadline has already passed changes nothing (section 82).
    # A marker beside a verified fixpoint is a finished run, not an armed one: a start from it is fresh.
    armed_before=0; [ -f "$RUN_MARKER" ] && [ ! -f .claude/state/sequencer-fixpoint ] && armed_before=1
    creates_limit=0; limit=""
    if [ -n "$ships_arg" ] && [ ! -s "$RUN_SHIP_LIMIT" ]; then
      creates_limit=1
      # Counted from here, so the sections it ships are the only ones that count.
      limit="$ships_arg $(git rev-parse HEAD)" || { run_release_main_lock; echo "REFUSED: git rev-parse failed" >&2; exit 1; }
    fi
    start_resume=0; { [ "$resume_mode" -eq 1 ] || [ "$armed_before" -eq 1 ]; } && start_resume=1
    heart_before=0
    hb_st=0; run_session_state "$HEART_T" || hb_st=$?
    case "$hb_st" in
      0) heart_before=1 ;;
      1) ;;
      *) run_release_main_lock; echo "REFUSED: cannot tell whether the heartbeat session exists; run the start again" >&2; exit 1 ;;
    esac
    if [ -n "$RUN_CMD_DEADLINE" ] && [ "$(run_time_left 1)" -le 0 ]; then
      run_release_main_lock
      echo "REFUSED: the lane command's deadline passed before the start could arm; nothing was started" >&2
      exit 124
    fi
    # The conversation binding as found (engine, session id, transcript path), before the record: a start that
    # does not commit puts it back exactly.
    run_bind_snapshot || { run_release_main_lock; echo "REFUSED: could not record the start" >&2; exit 1; }
    # The identity is published before the record, so the server this start acts on is named for every later
    # command at every point after it (a refused start, above, still records none).
    run_publish_identity || { run_release_main_lock; echo "REFUSED: could not record the run's identity" >&2; exit 1; }
    run_op_write op=start "pid=$$" "gen=$RUN_ADMITTED_GEN" "resume=$start_resume" "live_before=$is_live" \
      "heart_before=$heart_before" "creates_limit=$creates_limit" "limit=$limit" \
      "sock=$RUN_TMUX_SOCKET" "session=$RUN_SESSION" "heartbeat=$RUN_HEARTBEAT_SESSION" \
      launched=0 committed=0 \
      || { rm -rf "$RUN_OP_BIND"; run_release_main_lock; echo "REFUSED: could not record the start" >&2; exit 1; }
    RUN_IDENTITY_FIXED=1                        # the launch uses the identity this record names
    # start_failed RC: a start that fails is settled at once as the next command would settle it (rolled back;
    # a fresh one discarded, one of a run meant to be up kept armed); one that cannot be settled now keeps its
    # record for the next command.
    start_failed() {
      run_reconcile || true
      run_release_main_lock
      exit "$1"
    }
    # The boot service is in place before anything is launched, so the only step between both sessions being
    # up and the commit is one rename. A boot resume already installed it (autostart), once per boot.
    [ "$resume_mode" -eq 1 ] || install_autostart
    # A bound belongs to the run, so a restart keeps it and its starting point, and only
    # `stop` clears it. Recovering from a crash must not turn a bounded run unbounded.
    if [ -n "$ships_arg" ]; then
      if [ "$creates_limit" -eq 0 ]; then
        echo "keeping this run's bound: $(awk 'NR==1{print $1}' "$RUN_SHIP_LIMIT") section(s). To change it: run.sh stop first."
      else
        run_write_file "$RUN_SHIP_LIMIT" "$limit" || start_failed 1
      fi
    fi
    if [ "$is_live" -eq 1 ]; then
      # The live run passed the ownership and engine checks: record its identity (a run started before
      # identities were recorded has none), so every later command finds it.
      run_publish_identity || { echo "REFUSED: could not record the run's identity" >&2; start_failed 1; }
      echo "already running. Watch it: bash scripts/run.sh attach"
    else
      rm -f .claude/state/sequencer-fixpoint || start_failed 1   # a run left finished would never be recovered
      prev_engine=""
      if [ -s "$RUN_ENGINE_FILE" ]; then
        prev_engine="$(cat "$RUN_ENGINE_FILE")" \
          || { echo "REFUSED: could not read the saved engine; run the start again" >&2; start_failed 1; }
        prev_engine="${prev_engine//[[:space:]]/}"
      elif [ -s "$RUN_SESSION_ID_FILE" ] || tmux has-session -t "$HEART_T" 2>/dev/null; then
        prev_engine="claude"
      fi
      if [ -n "$prev_engine" ] && [ "$prev_engine" != "$RUN_ENGINE" ]; then
        tmux kill-session -t "$HEART_T" 2>/dev/null || true
        # Only a heartbeat confirmed gone lets the switch go on: one that survived would relaunch the old engine.
        hb_gone=0; run_session_state "$HEART_T" || hb_gone=$?
        if [ "$hb_gone" -ne 1 ]; then
          echo "REFUSED: the previous engine's heartbeat did not end; run the start again" >&2
          start_failed 1
        fi
        # The heartbeat that was there is gone, so one started from here is this start's to end on rollback.
        run_op_set heart_before 0 || start_failed 1
        if tmux has-session -t "$RUN_T" 2>/dev/null; then
          echo "REFUSED: heartbeat relaunched '$prev_engine' during engine switch (stop it before switching to '$RUN_ENGINE')" >&2
          start_failed 2
        fi
        # The snapshot taken before the record puts this conversation back if the start does not commit.
        rm -f "$RUN_SESSION_ID_FILE" "$RUN_TRANSCRIPT_PATH_FILE"
      fi
      printf '%s\n' "$RUN_ENGINE" > "$RUN_ENGINE_FILE"
      # The last moment the deadline is checked before the run is armed: a start the lane command already
      # gave up on never arms later.
      if [ -n "$RUN_CMD_DEADLINE" ] && [ "$(run_time_left 1)" -le 0 ]; then
        echo "REFUSED: the lane command's deadline passed before the start could arm; nothing was started" >&2
        start_failed 124
      fi
      date -Is > "$RUN_MARKER" || start_failed 1
      run_op_set launched 1 || start_failed 1
      # Resumes this run's own conversation if it has one.
      run_launch resume || start_failed $?
      echo "started ($RUN_ENGINE). Watch it: bash scripts/run.sh attach"
    fi
    tmux has-session -t "$HEART_T" 2>/dev/null \
      || tmux new-session -d -s "$RUN_HEARTBEAT_SESSION" -c "$ROOT" -e IMPOSSIBLE_OS_PRIMARY_ROOT="$ROOT" -e PATH="$PATH" \
           -e RUN_ENGINE="$RUN_ENGINE" -e RUN_MODEL="$RUN_MODEL" -e RUN_EFFORT="$RUN_EFFORT" \
           -e RUN_MAIN_LOCK="$RUN_MAIN_LOCK" -e XDG_STATE_HOME="$(run_xdg_state_home)" \
           -- bash "$ROOT/scripts/overnight/heartbeat.sh" \
      || { echo "REFUSED: failed to start heartbeat session '$RUN_HEARTBEAT_SESSION'" >&2; start_failed 1; }
    # The writer and the heartbeat are up: one rename commits the start (a start interrupted after it is
    # completed, never discarded), and boot may bring this run back.
    run_commit_start || { echo "REFUSED: could not record that the run is up" >&2; start_failed 1; }
    run_release_main_lock
    ;;
  autostart)
    # At boot: bring back only a run that was live. The decision is the start's, made under the runner lock
    # after any interrupted start or stop is settled (run_resume_admitted), so a stop that finished while
    # this waited leaves the run down. The unit is brought up to date first, so the restart policy that
    # retries an interrupted resume is in place for this boot's attempt too (section 82).
    # The attempt is bounded (every tmux call and the lock wait), so a stalled tmux server ends it with a
    # failure the service retries instead of holding the runner lock; the unit's TimeoutStartSec is the
    # backstop for anything else.
    install_autostart
    RUN_START_DEADLINE="$(( $(date +%s) + RUN_BOOT_START_SECS ))" exec bash "$ROOT/scripts/run.sh" start --resume
    ;;
  reconcile)
    # Settle a start or stop another command left unfinished, under the lock this command takes itself (the
    # lane tool runs it before it takes any lock, so a reconcile never outlives the lock it runs under).
    run_acquire_main_lock || exit $?
    rc=0
    run_reconcile || rc=$?
    run_release_main_lock
    exit "$rc"
    ;;
  attach)
    run_verify_session_owner "$RUN_T" || exit 1
    run_configure_tmux_io "$RUN_T"
    run_exec_tmux attach -t "$RUN_T"
    ;;
  watch)
    run_verify_session_owner "$RUN_T" || exit 1
    run_exec_tmux attach -r -t "$RUN_T"
    ;;
  status)
    echo "engine: $RUN_ENGINE"
    tmux has-session -t "$RUN_T" 2>/dev/null && echo "session: alive" || echo "session: not running"
    tmux has-session -t "$HEART_T" 2>/dev/null && echo "heartbeat: alive" || echo "heartbeat: not running"
    if systemctl --user is-enabled "$RUN_UNIT" >/dev/null 2>&1; then
      echo "autostart: on (a live run resumes when WSL boots)"
    else
      echo "autostart: off (the next start turns it on)"
    fi
    [ -f .claude/overnight/run-health.json ] && cat .claude/overnight/run-health.json
    ;;
  stop)
    # Stopping is the operator's. The run's own session must not be able to end itself.
    if [ "${OVERNIGHT_SEQUENCER_RUN:-}" = "1" ]; then
      echo "REFUSED: the run cannot stop itself. Stop it from your own shell." >&2
      exit 1
    fi
    # Without a tmux client every session query fails, which would read as "gone": refuse first.
    type -P tmux >/dev/null 2>&1 || { echo "REFUSED: tmux is not on PATH; stop from a shell that has it" >&2; exit 1; }
    run_acquire_main_lock || exit $?
    # The identity as it stands now, under the lock: a start that finished while this stop waited may
    # have recorded a new one. The stop records itself first, so one interrupted at any step is finished by
    # whichever command takes the lock next (run_stop_locked, section 82).
    # An unfinished start is settled first (its rollback puts its conversation binding back); one that cannot
    # be settled now refuses the stop with its record intact, so nothing it would restore is lost.
    if [ "$(run_op_get op)" = start ]; then run_reconcile || { run_release_main_lock; exit 1; }; fi
    run_stop_locked || { run_release_main_lock; exit 1; }
    run_release_main_lock
    echo "stopped. \`start\` resumes this run's conversation; delete .claude/state/run-session-id for a new one."
    ;;
  *)
    echo "usage: run.sh start|attach|watch|status|stop|autostart|reconcile" >&2
    exit 2
    ;;
esac
