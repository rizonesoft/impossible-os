#!/usr/bin/env bash
# Best-effort operator notification (overnight sequencer observability).
#
# Used by scripts/overnight/heartbeat.sh and supervisor.py to surface the two events the
# operator must see overnight: a TRUE fixpoint (run finished + disarmed) and a
# CRITICAL fault (run stopped, needs a human). Headless bash can't call the
# Claude PushNotification tool, so this is intentionally simple and
# dependency-light:
#   1. Always writes/updates .claude/overnight/NEEDS-OPERATOR.md (a durable
#      marker the morning-after operator + run-status surface).
#   2. Sends it to the operator's phone as a Telegram message from Oliver Grant, through Cadence, which holds
#      the bot's credentials (`cadence telegram say --from oliver-grant`; operator 2026-12-17, replacing the ntfy
#      webhook). OVERNIGHT_CADENCE names another cadence command (the tests' fake). A failed send is reported
#      and ignored: the marker above still holds the message.
#
# Usage: notify.sh <PROJECT_DIR> <level: fixpoint|critical|info> <message...>
set -euo pipefail

PROJECT_DIR="${1:?project dir required}"; shift
LEVEL="${1:?level required}"; shift
MESSAGE="${*:-overnight sequencer notification}"
STAMP="$(date -Is)"

MARKER="$PROJECT_DIR/.claude/overnight/NEEDS-OPERATOR.md"
mkdir -p "$(dirname "$MARKER")"
{
  echo "# Overnight sequencer -- operator attention"
  echo
  echo "- when: $STAMP"
  echo "- level: $LEVEL"
  echo "- message: $MESSAGE"
  echo
  echo "See .claude/overnight/run-health.json and \`bash scripts/run.sh status\`."
} > "$MARKER"
echo "notify[$LEVEL]: $MESSAGE (marker: $MARKER)"

CADENCE="${OVERNIGHT_CADENCE:-$HOME/cadence/bin/cadence}"
if [ -x "$CADENCE" ]; then
  # deadline: 50 s, inside supervisor.py's 60 s wait on this script.
  if (cd "$(dirname "$CADENCE")/.." && timeout 50 "$CADENCE" telegram say --from oliver-grant \
        "Impossible OS run ($LEVEL)"$'\n\n'"$MESSAGE ($STAMP)") >/dev/null 2>&1; then
    echo "notify: sent by Oliver on Telegram"
  else
    echo "notify: Oliver's Telegram send failed (ignored)"
  fi
else
  echo "notify: no cadence command at $CADENCE (the marker holds the message)"
fi
