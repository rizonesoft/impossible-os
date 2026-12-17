#!/usr/bin/env bash
# on_call_window.sh <agy|codex|claude>: what the visible window of an on-call start runs, in the project's checkout
# (scripts/watcher/on_call.py opens it). The runner is started from inside the window, so it never runs unseen.
# The service puts the request ids in .git/on-call before it opens the window, and that note is good for one start: a
# window that is run again, as Windows Terminal does on Enter after its program ended, finds none and starts nothing
# (2026-12-17: one did). A Gemini or Claude run reads the note to learn that it is on call; .git/on-call-session names
# the run this window started, so the service never takes the operator's own run for its own.
set -u
engine=${1:?engine}
# A window waits for Enter without the start lock: one left open after a failed start held it, and every later
# window refused as "another window is starting" (Screensavers, 2026-12-17, three starts lost).
pause() { exec 9>&-; echo "$1 Press Enter to close."; read -r _ || true; exit 1; }
exec 9>.git/on-call.lock
flock -n 9 || pause "Another window is starting this project."
[ -f .git/on-call ] && [ ! -f .git/on-call-used ] || pause "This start is over: the on-call service opens a new window for a new request."
: > .git/on-call-used
echo "On call: $(basename "$PWD") starts on $engine for another project's request. Detach: Ctrl-b d."
if [ "$engine" = codex ]; then
  # On call its start returns without showing the session, so the window attaches by itself.
  if CODEX_RUNNER_ON_CALL=1 bash -l scripts/codex-runner.sh start 9>&-; then
    exec 9>&-
    bash -l scripts/codex-runner.sh attach && exit 0
    pause "It runs, but could not be shown: the reason is above."
  fi
else
  # The window is gone when someone reads this, so what the start said is kept too (2026-12-17, Brand ran out of time).
  python3 scripts/unattended-run.py start --agent "$engine" 2>&1 9>&- | tee .git/on-call-start.log 9>&-
  if [ "${PIPESTATUS[0]}" -eq 0 ]; then
    python3 "$(dirname "$0")/on_call.py" mark
    exec 9>&-
    python3 scripts/unattended-run.py attach && exit 0
    pause "It runs, but could not be shown: the reason is above."
  fi
fi
rm -f .git/on-call
pause "It did not start: the reason is above."
