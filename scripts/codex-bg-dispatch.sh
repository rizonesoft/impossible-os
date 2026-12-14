#!/usr/bin/env bash
# codex-bg-dispatch.sh -- background-mode Codex dispatch fallback for the
# 10-min Bash wall.
#
# Usage:
#   bash scripts/codex-bg-dispatch.sh '[review-kind: design] <todo-path> <prompt>'
#
# Use this ONLY when a foreground codex-companion call (e.g. design review)
# hits Bash's 600000ms (10 min) wall and gets truncated. Most Codex reviews
# fit in foreground; do not reach for this preemptively.
#
# Mechanism: dispatches via `codex-companion.mjs task --background --json`,
# which spawns a detached worker and returns immediately with {jobId, logFile}.
# Background dispatch is fallback telemetry today, not trusted receipt/gate
# evidence. Callers must poll the job, read the completed review, and apply
# `superpowers:receiving-code-review` manually. The Codex reviewer-role
# normalization work owns normalizing background completion binding before
# shared gates may accept it as reviewer proof.
#
# Output: prints the JSON returned by codex-companion (jobId, logFile, status)
# plus a one-line poll hint. Caller parses the JSON and polls via
# `node codex-companion.mjs status <jobId> --wait --timeout-ms 240000`.

set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "Usage: $0 <prompt>" >&2
    echo "Example: $0 '[review-kind: design] todo/XX/TODO-NN-name.md section N -- Plan: ...'" >&2
    echo "[codex-bg-dispatch] BLOCK -- expected exactly one prompt argv, got $#." >&2
    exit 2
fi

PROMPT="$1"
# Prompt parsing shared by the three dispatchers, in memory (no pipeline).
# shellcheck source=scripts/lib/review-prompt.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/review-prompt.sh"
FIRST_LINE="$(review_prompt_first_line "$PROMPT")"
if ! [[ "$FIRST_LINE" =~ ^\[review-kind:[[:space:]]+(design|adversarial-impl|adversarial|consistency|perf|test-coverage|gap-audit|re-adversarial)\][[:space:]]+todo/.+\.md([[:space:]]|$) ]]; then
    echo "Usage: $0 <prompt>" >&2
    echo "Example: $0 '[review-kind: design] todo/XX/TODO-NN-name.md section N -- Plan: ...'" >&2
    echo "[codex-bg-dispatch] BLOCK -- first nonblank prompt line must start with [review-kind: <kind>] <todo-path>." >&2
    exit 2
fi
TODO_PATH="$(review_prompt_todo_path "$FIRST_LINE")"
if [[ -z "$TODO_PATH" ]] || ! review_prompt_todo_is_canonical "$TODO_PATH"; then
    echo "[codex-bg-dispatch] BLOCK -- TODO path '$TODO_PATH' is missing or not in canonical repo-relative form (expected todo/<domain>/<file>.md with no ., .., //, or trailing slash)" >&2
    exit 2
fi

# Default to the codex plugin's marketplaces install path under $HOME.
# The plugin is per-user, so $HOME is the correct anchor (works on any host
# that installed the codex plugin via /plugin install).
COMPANION="${CODEX_COMPANION_PATH:-$HOME/.claude/plugins/marketplaces/openai-codex/plugins/codex/scripts/codex-companion.mjs}"

if [[ ! -f "$COMPANION" ]]; then
    echo "[codex-bg-dispatch] BLOCK -- codex-companion.mjs not found at $COMPANION" >&2
    echo "Set CODEX_COMPANION_PATH if the codex plugin lives elsewhere." >&2
    exit 1
fi
export CODEX_REVIEWER_DISPATCH=1

# task --background --json returns immediately with {jobId, status, logFile}.
# The detached worker continues reasoning in the background (no Bash wall).
OUTPUT="$(node "$COMPANION" task --background --json -- "$PROMPT")"

echo "$OUTPUT"
echo ""
JOB_ID="$(printf '%s' "$OUTPUT" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("jobId",""))' 2>/dev/null || true)"
if [[ -n "$JOB_ID" ]]; then
    echo "Poll (Bash tool timeout: 300000): node \"$COMPANION\" status \"$JOB_ID\" --wait --timeout-ms 240000"
    echo "Status only: node \"$COMPANION\" status \"$JOB_ID\""
fi
