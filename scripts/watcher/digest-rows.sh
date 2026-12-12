#!/usr/bin/env bash
# digest-rows.sh: the watcher digest's lane rows (check.sh pipes `panes.py --status` into it). One line per row, always
# ended: a number with no live writer prints its state; a live writer prints its pane's last meaningful line, or
# "(no text on screen)", read from the socket and pane its row names with a 10 s bound; a server that timed out once
# is not asked again in the same digest.
set -u
stalled=""
while IFS=$'\t' read -r num name kind state sock pane; do
  [ -n "$num" ] || continue
  if [ "$state" != live ]; then
    printf '%s %s (%s): %s\n' "$num" "$name" "$kind" "$state"
    continue
  fi

  # A server that timed out once in this digest is not asked again (one stalled server costs one timeout).
  case " $stalled " in *" $sock "*) echo "$num $name: (server $sock did not answer earlier in this check)"; continue ;; esac
  line=$(timeout 10 tmux -S "$sock" capture-pane -p -t "$pane" 2>/dev/null); rc=$?
  [ "$rc" -eq 124 ] && stalled="$stalled $sock"
  [ "$rc" -eq 0 ] || { echo "$num $name: (pane $pane could not be captured)"; continue; }
  last=$(printf '%s\n' "$line" | grep -vE '^\s*$|Tip:|Auto mode|^[─❯>]|esc to|shortcuts|bypass perm|CTX|queued messages' | tail -1 | cut -c1-150)
  printf '%s %s: %s\n' "$num" "$name" "${last:-(no text on screen)}"   # every row ends: a blank pane never runs on
done
