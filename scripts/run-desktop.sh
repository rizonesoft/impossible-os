#!/usr/bin/env bash
# run-desktop.sh -- what the Windows desktop shortcuts run, in a Windows Terminal tab.
#
#   bash scripts/run-desktop.sh watch     attach to the run; offer to start it if it is down
#   bash scripts/run-desktop.sh start     start (or resume) the run, then attach
#   bash scripts/run-desktop.sh stop      show the run's state and stop it after a yes
#   bash scripts/run-desktop.sh terminal <claude|codex|agy>   open or attach to a hands-on session
#   bash scripts/run-desktop.sh install   create the six shortcuts on the Windows desktop
#
# A terminal is the operator's own session beside the run, in its own worktree (../impossible-os-terminal-<engine>,
# detached at origin/main, moved to the newest main when it opens clean). It commits there and pushes to main through
# scripts/push_lock.py. One session an engine: opening the shortcut again attaches to it.
#
# The shortcuts attach with the keyboard on, so you can talk to the run from the tab.
# Detach from the run with Ctrl-b then d; the tab closes and the run keeps going.
# The run itself is scripts/run.sh; this file only adds the prompts a shortcut needs.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$ROOT" || exit 1
# shellcheck source=scripts/overnight/run-common.sh
. "$ROOT/scripts/overnight/run-common.sh"
RUN="bash $ROOT/scripts/run.sh"

# Neither a damaged identity nor a tmux that does not answer is "not running": say so and stop, never offer to start a
# second run.
running() {
  local st=0
  run_refuse_malformed || { pause; exit 2; }
  run_session_state "$(run_target "${1:-$RUN_SESSION}")" || st=$?
  [ "$st" -le 1 ] || { echo "Cannot tell whether the run is up: tmux did not answer. Try again." >&2; pause; exit 2; }
  return "$st"
}
pause() { read -r -p "Press Enter to close." _ || true; }
yes_to() { local a; read -r -p "$1 [y/N] " a || return 1; [ "$a" = y ] || [ "$a" = Y ]; }

TERMINAL_ENGINES=(claude codex agy)

# The engine's name as the desktop shows it.
terminal_label() {
  case "$1" in claude) echo Claude ;; codex) echo Codex ;; agy) echo Agy ;; *) return 1 ;; esac
}

# Make the engine's worktree, or bring a clean one up to origin/main. Work of any kind in it (an edit, or a commit
# main does not hold) is left exactly as it is.
terminal_worktree() {
  local wt="$1" root_common wt_common
  timeout 30 git -C "$ROOT" fetch -q origin main || echo "could not reach origin: using the main already here" >&2
  if [ ! -e "$wt" ]; then
    git -C "$ROOT" worktree add -q --detach "$wt" origin/main; return
  fi
  root_common="$(git -C "$ROOT" rev-parse --path-format=absolute --git-common-dir)" || return 1
  wt_common="$(git -C "$wt" rev-parse --path-format=absolute --git-common-dir 2>/dev/null)"
  [ "$wt_common" = "$root_common" ] || { echo "$wt is not a worktree of this repository" >&2; return 1; }
  if [ -z "$(git -C "$wt" status --porcelain)" ] && git -C "$wt" merge-base --is-ancestor HEAD origin/main; then
    git -C "$wt" checkout -q --detach origin/main
  else
    echo "$wt holds work that is not on main: left as it is" >&2
  fi
}

# The terminals live on one tmux server whatever the caller's environment says: the per-user default socket by its path,
# where the watcher looks for them (scripts/watcher/sessions.py socket_of), never the run's recorded one, which
# run-common.sh's tmux follows. Their names are theirs alone: the run refuses to take one.
TERM_SOCKET="/tmp/tmux-$(id -u)/default"
term_tmux() { command tmux -S "$TERM_SOCKET" "$@"; }

open_terminal() {
  local engine="$1" session wt cmd
  terminal_label "$engine" >/dev/null || { echo "usage: run-desktop.sh terminal <claude|codex|agy>" >&2; return 2; }
  session="impossible-os-terminal-$engine"; wt="${ROOT%/*}/impossible-os-terminal-$engine"; cmd=("$engine")
  # Codex without its shared daemon: that one runs commands in whichever session's environment started it first.
  [ "$engine" = codex ] && cmd+=(--no-daemon)
  if ! term_tmux has-session -t "=$session" 2>/dev/null; then
    command -v "$engine" >/dev/null || { echo "$engine is not installed" >&2; return 1; }
    terminal_worktree "$wt" || return 1
    mkdir -p -m 700 "${TERM_SOCKET%/*}" || return 1        # tmux makes it for -L, not for -S
    # The run's own variables may sit in the tmux server's environment; a hands-on session is never the run.
    term_tmux new-session -d -s "$session" -c "$wt" -- env -u OVERNIGHT_SEQUENCER_RUN -u RUN_ENGINE -u RUN_MODEL \
      -u RUN_MAIN_LOCK -u CLAUDE_PROJECT_DIR "${cmd[@]}" \
      \; set-environment -t "=$session" -F IMPOSSIBLE_OS_WRITER_PANE '#{pane_id}' || return 1   # the watcher reads it
  fi
  exec tmux -S "$TERM_SOCKET" attach -t "=$session"
}

# The badge each shortcut carries on the logo (scripts/campaign-icon.py): Start runs Claude, so it carries
# Claude's spark, as the other projects' campaign shortcuts do; Watch an eye; Stop a stop square. A
# terminal carries its engine's square overlay, the mark of a link a person opens.
badge_for() {
  case "$1" in
    start)
      if [ "${RUN_ENGINE:-claude}" = agy ]; then echo agy; else echo claude; fi
      ;;
    watch) echo watch ;;
    stop)  echo stop ;;
    *) return 1 ;;
  esac
}

# Render the logo (resources/brand/logo.svg) to impossible-os.ico in directory $1, then one badged
# impossible-os-<verb>.ico per shortcut. Returns 1 when any of them cannot be made.
make_icons() {
  local dir="$1" svg="$ROOT/resources/brand/logo.svg" icon="$ROOT/scripts/campaign-icon.py" tmp verb
  command -v rsvg-convert >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1 && [ -f "$svg" ] || return 1
  tmp="$(mktemp -d)" || return 1
  # One large render, area-averaged down to every frame size; the badge step reads these PNG frames.
  if ! { rsvg-convert -w 512 -h 512 "$svg" -o "$tmp/logo.png" && mkdir -p "$dir" \
         && python3 "$icon" frames "$tmp/logo.png" "$tmp/logo.png" "$dir/impossible-os.ico"; }; then
    rm -rf "$tmp"; return 1
  fi
  rm -rf "$tmp"
  for verb in start watch stop; do
    python3 "$icon" badge "$dir/impossible-os.ico" "$(badge_for "$verb")" \
      "$dir/impossible-os-$verb.ico" || return 1
  done
  for verb in "${TERMINAL_ENGINES[@]}"; do
    python3 "$icon" overlay "$dir/impossible-os.ico" "$verb" "$dir/impossible-os-terminal-$verb.ico" || return 1
  done
}

# Make the icons on the Windows side and print the Windows folder that holds them.
# They live on a Windows drive, not in WSL, so the shortcuts keep them while WSL is stopped.
# Prints nothing and returns 1 when they cannot be made; the caller then keeps the WSL icon.
install_icons() {
  local appdata dir
  appdata="$(powershell.exe -NoProfile -Command '[Environment]::GetFolderPath("LocalApplicationData")' | tr -d '\r')"
  [ -n "$appdata" ] || return 1
  dir="$(wslpath -u "$appdata\\ImpossibleOS")" || return 1
  make_icons "$dir" || return 1
  printf '%s\n' "$appdata\\ImpossibleOS"
}

install_shortcuts() {
  command -v powershell.exe >/dev/null 2>&1 || { echo "powershell.exe not found: run this from WSL on Windows" >&2; return 1; }
  local wt desktop icons icon distro="${WSL_DISTRO_NAME:-Ubuntu}"
  # The per-user app execution alias, not the versioned package folder a command lookup resolves to:
  # the package folder is replaced by every Windows Terminal update, and the shortcut dies with it.
  # shellcheck disable=SC2016  # PowerShell source: its $ names are PowerShell's, not the shell's
  wt="$(powershell.exe -NoProfile -Command '$a = Join-Path $env:LOCALAPPDATA "Microsoft\WindowsApps\wt.exe"; if (Test-Path $a) { $a }' | tr -d '\r')"
  desktop="$(powershell.exe -NoProfile -Command '[Environment]::GetFolderPath("Desktop")' | tr -d '\r')"
  [ -n "$wt" ] || { echo "Windows Terminal (wt.exe) not found" >&2; return 1; }
  [ -n "$desktop" ] || { echo "could not find the Windows desktop folder" >&2; return 1; }
  if ! icons="$(install_icons)"; then
    icons=""
    echo "the Impossible OS icons could not be made (needs rsvg-convert and python3): using the WSL icon" >&2
  fi
  local verb name tip args
  for verb in watch start stop "${TERMINAL_ENGINES[@]/#/terminal-}"; do
    args="$verb"
    case "$verb" in
      watch) name="Impossible OS - Watch run"; tip="Attach to the Impossible OS run (detach: Ctrl-b d)" ;;
      start) name="Impossible OS - Start run"; tip="Start or resume the Impossible OS run, then attach" ;;
      stop)  name="Impossible OS - Stop run";  tip="Stop the Impossible OS run (asks first)" ;;
      terminal-*) args="terminal ${verb#terminal-}"; name="Impossible OS Terminal ($(terminal_label "${verb#terminal-}"))"
                  tip="Open or attach to your own session beside the run (detach: Ctrl-b d)" ;;
    esac
    if [ -n "$icons" ]; then icon="$icons\\impossible-os-$verb.ico,0"; else icon='%SystemRoot%\System32\wsl.exe,0'; fi
    # Values reach PowerShell as environment variables, never spliced into its source.
    # shellcheck disable=SC2016  # PowerShell source: its $env: names are PowerShell's, not the shell's
    SC_PATH="$desktop\\$name.lnk" SC_TARGET="$wt" SC_TIP="$tip" SC_ICON="$icon" \
    SC_ARGS="--title \"$name\" wsl.exe -d $distro --cd $ROOT -- bash -l scripts/run-desktop.sh $args" \
    WSLENV="SC_PATH/w:SC_TARGET/w:SC_ARGS/w:SC_TIP/w:SC_ICON/w" \
      powershell.exe -NoProfile -Command '
        $s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:SC_PATH)
        $s.TargetPath = $env:SC_TARGET
        $s.Arguments = $env:SC_ARGS
        $s.Description = $env:SC_TIP
        $s.IconLocation = $env:SC_ICON
        $s.Save()' || { echo "could not create: $name" >&2; return 1; }
    echo "created: $desktop\\$name.lnk"
  done
}

# Sourced (by its test), it only defines the functions above.
[ "${BASH_SOURCE[0]}" = "$0" ] || return 0

case "${1:-}" in
  watch)
    if running; then exec $RUN attach; fi
    $RUN status
    if yes_to "The run is not running. Start it?"; then $RUN start && exec $RUN attach; fi
    pause
    ;;
  start)
    $RUN start || { pause; exit 1; }
    exec $RUN attach
    ;;
  stop)
    $RUN status
    # The heartbeat counts: it brings a writer that died back, so a stop in between must still reach run.sh.
    if ! running && ! running "$RUN_HEARTBEAT_SESSION"; then echo "The run is not running."; pause; exit 0; fi
    if yes_to "Stop the run? It resumes from disk with the Start shortcut."; then
      $RUN stop || { pause; exit 1; }
    else
      echo "Left running."
    fi
    pause
    ;;
  terminal)
    open_terminal "${2:-}" || { rc=$?; pause; exit "$rc"; }
    ;;
  install)
    install_shortcuts
    ;;
  *)
    echo "usage: run-desktop.sh watch|start|stop|terminal|install" >&2
    exit 2
    ;;
esac
