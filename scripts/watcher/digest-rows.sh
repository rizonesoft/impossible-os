#!/usr/bin/env bash
# digest-rows.sh: the watcher digest's rows (check.sh pipes `panes.py --status` into it). Every stopped session is named
# on one last line (40 programs are listed and most are not started yet); any other row has its own line, always
# ended: a session whose state cannot be told prints it; a live writer prints its pane's last meaningful line, or
# "(no text on screen)", read from the socket and pane its row names with a 10 s bound; a server that timed out once
# is not asked again in the same digest.
set -u
stalled=""
stopped=""
while IFS=$'\t' read -r name kind state sock pane; do
  [ -n "$name" ] || continue
  case "$state" in stopped:*) stopped="$stopped $name"; continue ;; esac
  if [ "$state" != live ]; then
    printf '%s (%s): %s\n' "$name" "$kind" "$state"
    continue
  fi

  # A server that timed out once in this digest is not asked again (one stalled server costs one timeout).
  case " $stalled " in *" $sock "*) echo "$name: (server $sock did not answer earlier in this check)"; continue ;; esac
  line=$(timeout 10 tmux -S "$sock" capture-pane -p -t "$pane" 2>/dev/null); rc=$?
  [ "$rc" -eq 124 ] && stalled="$stalled $sock"
  [ "$rc" -eq 0 ] || { echo "$name: (pane $pane could not be captured)"; continue; }
  # The last MEANINGFUL_LINES meaningful lines, not one: on 2026-12-14 lane-14's last line read "blocking wait" for
  # hours while the line above said why it waited (a handoff stuck integrating), and the watcher missed it.
  tail_lines=$(printf '%s\n' "$line" | grep -vE '^\s*$|Tip:|Auto mode|^[─❯>]|esc to|shortcuts|bypass perm|CTX|queued messages' | tail -"${MEANINGFUL_LINES:-4}" | cut -c1-150)
  last=$(printf '%s\n' "$tail_lines" | tail -1)
  printf '%s: %s\n' "$name" "${last:-(no text on screen)}"   # every row ends: a blank pane never runs on
  printf '%s\n' "$tail_lines" | sed '$d' | sed '/^$/d; s/^/    | /'     # the lines above it, indented, oldest first
done
[ -z "$stopped" ] || printf 'stopped:%s\n' "$stopped"
