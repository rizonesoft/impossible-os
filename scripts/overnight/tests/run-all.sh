#!/usr/bin/env bash
# run-all.sh -- run every overnight-runner control-plane test and report.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$HERE/run_all.py" "$@"
