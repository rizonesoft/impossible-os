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
# shellcheck source=scripts/overnight/run-common.sh
. "$ROOT/scripts/overnight/run-common.sh"
RUN_T="$(run_target "$RUN_SESSION")"
HEART_T="$(run_target "$RUN_HEARTBEAT_SESSION")"
RUN_SYSTEMD_DIR="${RUN_SYSTEMD_DIR:-$HOME/.config/systemd/user}"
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
  mkdir -p "$RUN_SYSTEMD_DIR"
  local unit="$RUN_SYSTEMD_DIR/$RUN_UNIT" tmp
  tmp="$(mktemp)"
  {
    echo "[Unit]"
    echo "Description=Impossible OS run: resume at boot if it was live"
    echo "After=default.target"
    echo ""
    echo "[Service]"
    echo "Type=oneshot"
    echo "# The run's tmux server lives in this service's cgroup; it must outlive ExecStart."
    echo "RemainAfterExit=yes"
    echo "Environment=\"PATH=$(sd_quote "$PATH")\""
    echo "ExecStart=/bin/bash \"$(sd_quote "$ROOT/scripts/run.sh" exec)\" autostart"
    echo ""
    echo "[Install]"
    echo "WantedBy=default.target"
  } > "$tmp"
  if cmp -s "$tmp" "$unit"; then
    rm -f "$tmp"
  else
    mv "$tmp" "$unit"
    systemctl --user daemon-reload >/dev/null 2>&1 \
      || echo "note: systemctl --user daemon-reload failed, so the boot service may still be the old one"
  fi
  systemctl --user enable "$RUN_UNIT" >/dev/null 2>&1 \
    || echo "note: could not enable $RUN_UNIT, so the run will not come back after a WSL restart"
}

case "${1:-status}" in
  start)
    shift
    ships_arg=""
    while [ "$#" -gt 0 ]; do
      case "$1" in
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
    run_acquire_main_lock || exit $?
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
    if tmux has-session -t "$RUN_T" 2>/dev/null; then
      is_live=1
      live_engine="claude"
      if [ -s "$RUN_ENGINE_FILE" ]; then
        live_engine="$(cat "$RUN_ENGINE_FILE" 2>/dev/null || true)"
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
    # A bound belongs to the run, so a restart keeps it and its starting point, and only
    # `stop` clears it. Recovering from a crash must not turn a bounded run unbounded.
    if [ -n "$ships_arg" ]; then
      if [ -s "$RUN_SHIP_LIMIT" ]; then
        echo "keeping this run's bound: $(awk 'NR==1{print $1}' "$RUN_SHIP_LIMIT") section(s). To change it: run.sh stop first."
      else
        # Counted from here, so the sections it ships are the only ones that count.
        printf '%s %s\n' "$ships_arg" "$(git rev-parse HEAD)" > "$RUN_SHIP_LIMIT"
      fi
    fi
    if [ "$is_live" -eq 1 ]; then
      # The live run passed the ownership and engine checks: record its identity (a run started before
      # identities were recorded has none), so every later command finds it.
      run_publish_identity || { run_release_main_lock; echo "REFUSED: could not record the run's identity" >&2; exit 1; }
      echo "already running. Watch it: bash scripts/run.sh attach"
    else
      rm -f .claude/state/sequencer-fixpoint
      prev_engine=""
      if [ -s "$RUN_ENGINE_FILE" ]; then
        prev_engine="$(cat "$RUN_ENGINE_FILE" 2>/dev/null || true)"
        prev_engine="${prev_engine//[[:space:]]/}"
      elif [ -s "$RUN_SESSION_ID_FILE" ] || tmux has-session -t "$HEART_T" 2>/dev/null; then
        prev_engine="claude"
      fi
      if [ -n "$prev_engine" ] && [ "$prev_engine" != "$RUN_ENGINE" ]; then
        tmux kill-session -t "$HEART_T" 2>/dev/null || true
        if tmux has-session -t "$RUN_T" 2>/dev/null; then
          run_release_main_lock
          echo "REFUSED: heartbeat relaunched '$prev_engine' during engine switch (stop it before switching to '$RUN_ENGINE')" >&2
          exit 2
        fi
        rm -f "$RUN_SESSION_ID_FILE" "$RUN_TRANSCRIPT_PATH_FILE"
      fi
      printf '%s\n' "$RUN_ENGINE" > "$RUN_ENGINE_FILE"
      date -Is > "$RUN_MARKER"
      # Resumes this run's own conversation if it has one.
      run_launch resume || {
        rc=$?
        run_release_main_lock
        exit "$rc"
      }
      echo "started ($RUN_ENGINE). Watch it: bash scripts/run.sh attach"
    fi
    tmux has-session -t "$HEART_T" 2>/dev/null \
      || tmux new-session -d -s "$RUN_HEARTBEAT_SESSION" -c "$ROOT" -e IMPOSSIBLE_OS_PRIMARY_ROOT="$ROOT" -e PATH="$PATH" -- bash "$ROOT/scripts/overnight/heartbeat.sh" \
      || { run_release_main_lock; echo "REFUSED: failed to start heartbeat session '$RUN_HEARTBEAT_SESSION'" >&2; exit 1; }
    run_release_main_lock
    install_autostart
    ;;
  autostart)
    # At boot: bring back only a run that was live. `stop` removes the marker and a
    # verified fixpoint leaves its sentinel, so a stopped or finished run stays down.
    # A bounded run that shipped its sections is finished too, though its marker stays.
    if [ ! -f "$RUN_MARKER" ] || [ -f .claude/state/sequencer-fixpoint ] \
       || python3 .claude/hooks/run_phase_guard.py ship-limit-reached 2>/dev/null; then
      echo "no live run to resume"
      exit 0
    fi
    exec bash "$ROOT/scripts/run.sh" start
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
    # have recorded a new one. A record that breaks the format is an error to fix, never "no run".
    id_rc=0
    run_load_identity || id_rc=$?
    if [ "$id_rc" -eq 2 ]; then echo "$RUN_IDENTITY_MALFORMED" >&2; run_release_main_lock; exit 1; fi
    RUN_T="$(run_target "$RUN_SESSION")"
    HEART_T="$(run_target "$RUN_HEARTBEAT_SESSION")"
    run_verify_session_owner "$HEART_T" || { run_release_main_lock; exit 1; }
    run_verify_session_owner "$RUN_T" || { run_release_main_lock; exit 1; }
    was_active=0
    hst=0; rst=0
    run_session_state "$HEART_T" || hst=$?
    run_session_state "$RUN_T" || rst=$?
    if [ -e "$RUN_MARKER" ] || [ "$rst" -ne 1 ] || [ "$hst" -ne 1 ]; then
      was_active=1
    fi
    rm -f "$RUN_MARKER" "$RUN_SHIP_LIMIT"
    tmux kill-session -t "$HEART_T" 2>/dev/null || true
    tmux kill-session -t "$RUN_T" 2>/dev/null || true
    # Stopped means gone: a session that survived its kill is a failed stop, and the caller retries.
    # A session tmux cannot answer for is not gone either: the identity stays for the retry.
    for t in "$HEART_T" "$RUN_T"; do
      st=0
      run_session_state "$t" || st=$?
      if [ "$st" -eq 0 ]; then
        echo "REFUSED: tmux session ${t#=} survived its kill; run 'bash scripts/run.sh stop' again" >&2
        run_release_main_lock
        exit 1
      elif [ "$st" -eq 2 ]; then
        echo "REFUSED: cannot tell whether tmux session ${t#=} is gone; run 'bash scripts/run.sh stop' again" >&2
        run_release_main_lock
        exit 1
      fi
    done
    # The phase is cleared whenever it is still active and the four-lane orchestrator does not own it, so a
    # stop retried after an interruption (sessions and marker already gone) still clears it; a failed clear
    # fails the stop, and the retry clears it then.
    lane_state=1                              # 0 the orchestrator owns the phase, 1 it does not, 2 cannot tell
    if [ -f .claude/state/sequencer-run.json ] && grep -q '"active": *true' .claude/state/sequencer-run.json; then
      if run_four_lanes_state main >/dev/null; then lane_state=0; else lane_state=$?; fi
    fi
    if [ "$lane_state" -eq 2 ]; then          # whether the four-lane orchestrator owns the phase cannot be told
      echo "REFUSED: cannot tell whether the four-lane orchestrator owns the run phase; run 'bash scripts/run.sh stop' again" >&2
      run_release_main_lock
      exit 1
    fi
    if [ -f .claude/state/sequencer-run.json ] && grep -q '"active": *true' .claude/state/sequencer-run.json \
        && [ "$lane_state" -eq 1 ]; then
      if ! python3 .claude/hooks/run_phase_guard.py clear "stopped via run.sh" >/dev/null 2>&1; then
        echo "REFUSED: could not clear the run phase; run 'bash scripts/run.sh stop' again" >&2
        run_release_main_lock
        exit 1
      fi
    fi
    rm -f "$RUN_IDENTITY_FILE"                # the next start records the identity it uses
    run_release_main_lock
    echo "stopped. \`start\` resumes this run's conversation; delete .claude/state/run-session-id for a new one."
    ;;
  *)
    echo "usage: run.sh start|attach|watch|status|stop|autostart" >&2
    exit 2
    ;;
esac
