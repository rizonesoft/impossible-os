#!/usr/bin/env bash
# steer.sh <main|listed name> '<one-line instruction>'
#
# Targets come from .conclave/sessions.toml (scripts/watcher/sessions.py). Exit 0: delivered (Claude Code's input box read empty, then holding exactly the
# steer, then empty after Enter). Exit 3, two outcomes the message names: "submitted, unverified" (a writer whose box
# cannot be read, Codex or Antigravity, or a Claude box not confirmed empty after Enter) or "left unsubmitted" (typed
# into a Claude box that then did not hold exactly the steer, so no Enter was pressed, or a Codex box that kept the steer
# through every Enter): check that pane at the next check. Exit 2: the target is not listed. Exit 1: not delivered (nothing typed, or typed and failed).
# Nothing is logged as delivered unless it was.
#
# Types the instruction into the writer's own pane so it lands mid-turn: a run turn can last hours
# (measured 2026-12-02: two messages left for main sat unread through a 3 h 20 m turn). The writer's whole identity (name, socket, session, pane, kind,
# engine) comes from one scripts/watcher/panes.py read, and is checked again, unchanged, immediately before typing.
set -u
T=${1:?target}; TEXT=${2:?message}; MSG="[Watcher] $TEXT"
# A steer that stops or ends the run goes to main only when the operator named main for it: 2026-12-13 the watcher read
# "the current Claude runner" as main when the operator meant another session, and the run idled two hours waiting for a stop.
# STEER_OPERATOR_NAMED=main is set only when the operator's own words name main (or the run) as the one to stop.
if [ "$T" = main ] && [ "${STEER_OPERATOR_NAMED:-}" != main ] \
   && printf '%s' "$TEXT" | grep -qiE 'run\.sh stop|exit cleanly|then exit|then stop\b|and stop\b|end the session|take no next (section|row)'; then
  echo "refused: a stop or exit steer to main needs the operator to have named main (STEER_OPERATOR_NAMED=main); nothing typed" >&2
  exit 1
fi
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
ROOT=${WATCHER_ROOT:-$ROOT}                          # a test's private primary checkout (panes.py honours it too)
D=$ROOT/.claude/overnight/watcher
MSG=${MSG//$'\n'/ }
# A wrapped row with any non-ASCII character can never be proven to hold the steer (panes.py _wrapped_equal), so the one
# such sign roadmap addresses carry is spelled out (2026-12-18: a steer naming a section by its sign was left unsubmitted).
MSG=${MSG//$'\u00a7'/section }
# Types MSG into the writer's pane exactly: tmux reads a trailing ";" of an argument as a command separator (and "\;"
# as an escape that also eats a backslash), so trailing semicolons go as hex keys, which tmux never parses.
type_text() {
  local body=${MSG%"${MSG##*[!;]}"} semis i
  semis=${MSG#"$body"}
  [ -z "$body" ] || tm send-keys -t "$PANE" -l -- "$body" || return 1
  for ((i = 0; i < ${#semis}; i++)); do tm send-keys -t "$PANE" -H 3b || return 1; done
}
# Every outcome is logged once, with the steer's own text (TEXT), whatever function is running when it is decided.
logged=0
log() {   # the flag is set after the write: a stop between the two can log twice, never lose the record
  [ "$logged" -eq 0 ] || return 0
  exec 8>&-                                         # the steer is over: its lock is released before any write
  mkdir -p "$D"
  # One open, without blocking, and the write goes through that same descriptor only when it is a regular file: a
  # FIFO or device at the path, even one swapped in mid-way, can never block the steer.
  python3 -c '
import os, stat, sys, time
try:
    fd = os.open(sys.argv[1], os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_NONBLOCK | os.O_CLOEXEC, 0o644)
except OSError as exc:      # a FIFO with no reader (ENXIO) and anything else that cannot be opened at once
    sys.exit(f"steering.log is not a regular file that can be opened ({exc.strerror}); this steer was not logged")
try:
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        sys.exit("steering.log is not a regular file; this steer was not logged")
    os.write(fd, (time.strftime("%Y-%m-%dT%H:%M:%S%z") + " " + " ".join(sys.argv[2:4]) + sys.argv[4] + "\n").encode())
finally:
    os.close(fd)
' "$D/steering.log" "${NAME:-$T}:" "$1" "$TEXT" || true
  logged=1
}
# From the moment an Enter is dispatched the steer may be submitted: a steer stopped from then on
# (inside the Enter itself, a retry, a capture or the final log) records that once and exits 3; before, nothing went in.
entered=0
on_stop() {
  if [ "$entered" -eq 1 ]; then
    log "(submitted, unverified) "; echo "stopped after Enter to ${NAME:-$T}: submitted, unverified" >&2; exit 3
  fi
  exit 1
}
trap on_stop TERM INT HUP

# Every step of a delivery (resolving the writer, waiting for its lock, checking it again, every tmux call) shares one deadline: a server or resolver that stops answering ends the delivery as failed, and a steer
# never holds the lock past it. Exit 124 from timeout reads as failed.
DEADLINE=$((SECONDS + ${STEER_DEADLINE_SECS:-45}))    # STEER_DEADLINE_SECS: tests shorten it
left() { echo $((DEADLINE - SECONDS)); }
bounded() { local l; l=$(left); [ "$l" -gt 0 ] || return 124; timeout "$l" "$@"; }
tm() { bounded tmux -S "$SOCK" "$@"; }

# The writer's pane comes from its own record, checked alive in its session and running the writer
# (scripts/watcher/panes.py), never the first pane that looks like a writer: an operator split or a dead
# writer pane must not take a steer the log then calls delivered (Astra, 2026-12-02).
LINE=$(bounded python3 "$HERE/panes.py" --resolve "$T"); rc=$?
[ "$rc" -eq 2 ] && { echo "$T is not a listed target; not delivered" >&2; exit 2; }
[ "$rc" -eq 124 ] && { echo "resolving $T took past the delivery deadline; not delivered" >&2; exit 1; }
[ "$rc" -eq 0 ] || { echo "no live writer for $T; not delivered" >&2; exit 1; }
IFS=$'\t' read -r NAME SOCK SESS PANE KIND ENGINE <<< "$LINE"

if [ "$KIND" = manual ]; then
  echo "refused: $NAME is the operator's own session; the watcher never steers or nudges it; nothing typed" >&2
  exit 1
fi

# Steers to one writer take the watcher's own lock for it, held through typing
# and submission (two steers never interleave into one input); its identity is then read again and must be
# unchanged.
wait=$(left)
[ "$wait" -gt 0 ] && mkdir -p "$D/locks" && exec 8>"$D/locks/steer-$NAME.lock" && flock -w "$wait" 8 \
  || { echo "another steer to $NAME is still being delivered; not delivered" >&2; exit 1; }
[ "$(bounded python3 "$HERE/panes.py" --resolve "$NAME" 2>/dev/null)" = "$LINE" ] \
  || { echo "the writer of $NAME changed since it was resolved; not delivered" >&2; exit 1; }
if [ "$ENGINE" != claude ]; then
  # Only Claude Code's input box can be read whole (panes.py --box). Any other engine gets the text, one Enter and an
  # honest "unverified": an unreadable box proves nothing either way. Codex's box can still show that it holds the steer.
  type_text || { echo "delivery to $NAME ($SESS $PANE) failed" >&2; exit 1; }
  sleep 1
  entered=1
  tm send-keys -t "$PANE" Enter || { echo "Enter to $NAME ($SESS $PANE) failed; not delivered" >&2; exit 1; }
  # Antigravity queues typed text until its step ends; Alt+M sends it now.
  if [ "$ENGINE" = agy ]; then
    tm send-keys -t "$PANE" M-m || { echo "typed into $NAME ($PANE), but sending it now (Alt+M) failed; not delivered" >&2; exit 1; }
  fi
  # Codex can drop the Enter while it compacts or has a question open, and the steer then waits in its box unseen (twice
  # on 2026-12-20). Enter goes in again only while a fresh capture shows the box still opening with this steer.
  if [ "$ENGINE" = codex ]; then
    while sleep 1; screen=$(tm capture-pane -p -t "$PANE" 2>/dev/null) \
          && [ "$(printf '%s' "$screen" | python3 "$HERE/panes.py" --codex-box "$MSG" 2>/dev/null)" = held ]; do
      if [ "$(left)" -le 3 ]; then
        log "(typed, not submitted) "
        echo "typed into $NAME ($PANE), but its input box still holds the steer after repeated Enters: left unsubmitted, unverified" >&2
        exit 3
      fi
      tm send-keys -t "$PANE" Enter || break
    done
  fi
  log "(typed, unverified) "
  echo "typed and submitted into $NAME ($PANE), ${ENGINE:-unknown engine} input not readable: unverified" >&2
  exit 3
fi
# Delivered means seen (panes.py --box): the input box read empty before typing, then holding exactly this steer,
# then empty again after Enter. A box holding anything before typing (an operator's draft) or not readable gets
# nothing typed; one not holding exactly the steer once typed (a dialog, a menu, a draft it joined) gets no Enter,
# which would answer it or send the wrong text; a box unreadable after Enter is unverified. A capture that fails, or
# a check that prints no state, is not delivered.
capture() { tm capture-pane -e -p -t "$PANE" 2>/dev/null; }
box() { printf '%s' "$1" | python3 "$HERE/panes.py" --box "$MSG" 2>/dev/null; }   # held, empty, other or unreadable
screen=$(capture) && [ -n "$screen" ] || { echo "the screen of $NAME ($SESS $PANE) cannot be read; nothing typed, not delivered" >&2; exit 1; }
before=$(box "$screen")
[ "$before" = empty ] || { echo "the input box of $NAME ($PANE) is ${before:-not checkable} (a draft or a dialog?); nothing typed, not delivered" >&2; exit 1; }
type_text || { echo "delivery to $NAME ($SESS $PANE) failed" >&2; exit 1; }
# A busy PC draws a long steer in parts or late, so the box is read again each second until it holds all of it, up to the
# delivery deadline less 10 s, which Enter and its checks need (2026-12-24: one read after a second did not see all of 680
# characters; 2026-12-27: the box stayed empty for 8 s and the steer then stood there unsent). Reading sends no key.
while sleep 1; do
  screen=$(capture) && [ -n "$screen" ] || { echo "steer typed into $NAME ($SESS $PANE) but its screen cannot be read; not delivered" >&2; exit 1; }
  typed=$(box "$screen")
  # Typed into a box seen empty just before, a lone paste chip is this steer folded by Claude Code: nothing else was typed.
  [ "$typed" = pasted ] && typed=held
  [ "$typed" = held ] || [ "$(left)" -le 10 ] && break
done
if [ "$typed" != held ]; then
  log "(typed, not submitted) "
  echo "typed into $NAME ($PANE), but its input box is ${typed:-not checkable}, not exactly the steer: left unsubmitted (no Enter), unverified" >&2
  exit 3
fi
# Each Enter follows a capture that showed the box holding exactly the steer, never an older observation: if an
# earlier Enter took effect meanwhile (a dialog, a draft), the retry would answer or send that instead.
state=held
for _ in 1 2 3 4 5; do
  entered=1
  tm send-keys -t "$PANE" Enter || { state=failed; break; }
  sleep 1
  # Once an Enter went in, the steer may be submitted: a screen that cannot be read now is unverified, not undelivered.
  screen=$(capture) && [ -n "$screen" ] || { state=unreadable; break; }
  now=$(box "$screen")
  case "$now" in held|pasted) state=held ;; empty) state=sent; break ;; *) state=unreadable; break ;; esac
done
# Any Enter that went in may have submitted the steer: an end that is not a confirmed delivery is then unverified.
[ "$state" != sent ] && [ "$entered" -eq 1 ] && state=unreadable
case "$state" in
  sent) log ""; echo "delivered to $NAME ($PANE)" ;;
  unreadable) log "(submitted, unverified) "; echo "Enter sent to $NAME ($PANE), but its input box cannot be confirmed empty now: submitted, unverified" >&2; exit 3 ;;
  *) echo "steer typed into $NAME ($SESS $PANE) but not confirmed sent ($state); not delivered" >&2; exit 1 ;;
esac
