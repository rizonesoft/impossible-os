#!/usr/bin/env bash
# watcher.sh -- the run watcher: a Claude session that watches the runner and the sibling projects on a
# self-paced loop and steers them (spirals, loops, stalls, product-first drift, dead sessions, red CI).
#
#   bash scripts/watcher/watcher.sh start      # recorder + watcher session (tmux), then attach
#   bash scripts/watcher/watcher.sh attach     # attach to the live watcher
#   bash scripts/watcher/watcher.sh stop       # stop the watcher session (the recorder stays up)
#   bash scripts/watcher/watcher.sh stop --ask # the same from the desktop shortcut: asks first, and waits at the end
#   bash scripts/watcher/watcher.sh status
#   bash scripts/watcher/watcher.sh install    # the recorder service + the two "Impossible OS - ..." watcher shortcuts
#
# The session reads from the primary checkout and never edits it: a machinery fix is made in a
# throwaway worktree that is removed once the fix is on main. Data: .claude/overnight/watcher/
# (gitignored). It never starts or stops the run.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
D=$ROOT/.claude/overnight/watcher
SESSION=impossible-os-watcher
S=/tmp/tmux-$(id -u)/default
T() { tmux -S "$S" "$@"; }
Tb() { timeout 10 tmux -S "$S" "$@"; }   # start-up queries: a stalled server never hangs the start

UNIT=impossible-os-recorder.service
NEEDS_TIMER=impossible-os-needs.timer

# The recorder is a permanent fixture: a systemd user service that starts with WSL and restarts on
# failure. It only reads state and writes its own data dir, so it is not a run that resumes itself.
install_recorder() {
  local dir="$HOME/.config/systemd/user"
  mkdir -p "$dir"
  cat > "$dir/$UNIT" <<UNITEOF
[Unit]
Description=Impossible OS recorder (watcher snapshots every 10 minutes)

[Service]
ExecStart=/bin/bash $HERE/loop.sh $D
Restart=on-failure
RestartSec=60

[Install]
WantedBy=default.target
UNITEOF
  systemctl --user daemon-reload && systemctl --user enable --now "$UNIT"
}

install_needs_timer() {
  [ -f "$ROOT/scripts/imports_needs_job.py" ] || return 0
  python3 "$ROOT/scripts/imports_needs_job.py" --install-timer --root "$ROOT"
}

case "${1:-}" in
  start)
    systemctl --user is-active -q "$UNIT" || install_recorder
    systemctl --user is-active -q "$NEEDS_TIMER" || install_needs_timer || true
    Tb has-session -t "=$SESSION" 2>/dev/null; up=$?
    [ "$up" -eq 124 ] && { echo "tmux did not answer within 10 s; $SESSION not started (status shows it later)" >&2; exit 1; }
    if [ "$up" -ne 0 ]; then
      # The writer's pane is recorded in the session (scripts/watcher/panes.py reads it), as the run records its own.
      # Only the project's own MCP servers: the operator's connectors cost about 45,000 tokens and it uses none of them.
      # An option must follow --mcp-config, which takes a list.
      # HELIO_AS: it works in the primary checkout, whose helio.conf names the run's lane, so without its own address every
      # message it sent was signed impossible/main and the answers went to the run (operator, 2026-12-18).
      P=$(Tb new-session -d -P -F '#{pane_id}' -s "$SESSION" -x 200 -y 50 -c "$ROOT" -e HELIO_AS=impossible/watcher \
        "claude --settings '{\"disableClaudeAiConnectors\":true}' --strict-mcp-config --mcp-config .mcp.json --dangerously-skip-permissions --model opus --effort medium '/loop /watch-lanes'" \
        \; set-environment -t "=$SESSION" -F IMPOSSIBLE_OS_WRITER_PANE '#{pane_id}')
      [[ "$P" =~ ^%[0-9]+$ ]] || { echo "$SESSION could not be made, or tmux did not answer (it may already exist: status shows it); not started" >&2; exit 1; }
      # Recorded by the same tmux command that made the session, so there is no window for an unrecorded writer;
      # the record is read back, and a writer started without it is reported, never called removed.
      [ "$(Tb show-environment -t "=$SESSION" IMPOSSIBLE_OS_WRITER_PANE 2>/dev/null)" = "IMPOSSIBLE_OS_WRITER_PANE=$P" ] \
        || { echo "$SESSION started but its writer pane is not recorded: stop it (stop) and start it again" >&2; exit 1; }
    fi
    T attach -t "=$SESSION" ;;
  attach) T attach -t "=$SESSION" ;;
  stop)
    if [ "${2:-}" = --ask ]; then
      printf 'Stop the watcher? Its conversation ends; main and the other projects keep running. [y/N] '
      read -r answer || answer=
      case "$answer" in y|Y|yes|Yes) ;; *) echo "left running"; exit 0 ;; esac
      bash "${BASH_SOURCE[0]}" stop; rc=$?
      printf 'Press Enter to close. '; read -r _ || true
      exit "$rc"
    fi
    why=$(Tb kill-session -t "=$SESSION" 2>&1)
    case "$?:$why" in
      0:*|1:"can't find session: "*|1:"no server running on "*|1:"error connecting to "*" (No such file or directory)")
        echo "watcher stopped (the recorder keeps running)" ;;
      *) echo "the watcher may still be running: ${why:-tmux did not answer}" >&2; exit 1 ;;
    esac ;;
  status)
    Tb has-session -t "=$SESSION" 2>/dev/null && echo "session: alive" || echo "session: dead or not answering"
    echo "recorder: $(systemctl --user is-active "$UNIT")"
    echo "needs-timer: $(systemctl --user is-active "$NEEDS_TIMER" 2>/dev/null || true)"
    tail -3 "$D/steering.log" 2>/dev/null ;;
  install) install_recorder && install_needs_timer && bash "$HERE/shortcut.sh" ;;
  *) sed -n 2,14p "$0"; exit 2 ;;
esac
