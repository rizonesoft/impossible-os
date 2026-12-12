#!/usr/bin/env bash
# lane.sh -- the four Antigravity CLI (`agy`) lanes of Impossible OS.
#
#   bash scripts/lane.sh start <orchestrator|lane-1..lane-8|lane-11..lane-14|all> [--fresh]
#   bash scripts/lane.sh attach|watch <orchestrator|lane-1..lane-8|lane-11..lane-14>
#   bash scripts/lane.sh send <orchestrator|lane-1..lane-8|lane-11..lane-14|all> "<instruction>"
#   bash scripts/lane.sh status [lane]
#   bash scripts/lane.sh stop <orchestrator|lane-1..lane-8|lane-11..lane-14|all>
#   bash scripts/lane.sh retire <lane-11..lane-14> ...
#   bash scripts/lane.sh setup-worktrees
#
# The lanes' lifecycle (records, reconcile, launch, stop, routing) lives in scripts/lanes.py, under
# each lane's lock: `python3 scripts/lanes.py lane <command>`. Each lane's launcher comes from its
# `engine` in .conclave/lanes.toml (agy, or scripts/run.sh for a claude lane). Claude Code's own
# single-lane run stays scripts/run.sh.
set -uo pipefail
_SELF="${BASH_SOURCE[0]}"
_SELF_DIR="${_SELF%/*}"
[ "$_SELF_DIR" = "$_SELF" ] && _SELF_DIR="."
exec python3 "$(cd "$_SELF_DIR" && pwd -P)/lanes.py" lane "$@"
