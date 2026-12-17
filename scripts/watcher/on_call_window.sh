#!/usr/bin/env bash
# on_call_window.sh <agy|codex|claude> [<request id>...]: what the visible window of an on-call start runs, in the project's
# checkout (scripts/watcher/on_call.py opens it). The runner is started from inside the window, so it never runs unseen.
# A Gemini or Claude run learns from .git/on-call that it is on call, and .git/on-call-session names the run this window
# started, so the service never takes the operator's own run for one of its own. Codex keeps both in its tmux session.
set -u
engine=${1:?engine}; shift
echo "On call: $(basename "$PWD") starts on $engine for another project's request. Detach: Ctrl-b d."
if [ "$engine" = codex ]; then
  # On call its start returns without showing the session, so the window attaches by itself.
  CODEX_RUNNER_ON_CALL=1 bash -l scripts/codex-runner.sh start && bash -l scripts/codex-runner.sh attach && exit 0
else
  rm -f .git/on-call-session; printf '%s\n' "$@" > .git/on-call
  if python3 scripts/unattended-run.py start --agent "$engine"; then
    python3 "$(dirname "$0")/on_call.py" mark
    python3 scripts/unattended-run.py attach && exit 0
  else
    rm -f .git/on-call
  fi
fi
echo "It did not start, or could not be shown: the reason is above. Press Enter to close."
read -r _ || true
exit 1
