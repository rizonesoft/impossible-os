#!/usr/bin/env bash
# lane.sh -- manage the 4 independent Antigravity CLI (`agy`) lanes for Impossible OS.
#
#   bash scripts/lane.sh start <orchestrator|lane-1|lane-2|lane-3|all> [--fresh]
#   bash scripts/lane.sh attach <orchestrator|lane-1|lane-2|lane-3>
#   bash scripts/lane.sh watch <orchestrator|lane-1|lane-2|lane-3>
#   bash scripts/lane.sh status [lane]
#   bash scripts/lane.sh stop <orchestrator|lane-1|lane-2|lane-3|all>
#   bash scripts/lane.sh setup-worktrees
#
# All 4 lanes launch Antigravity CLI with an Orchestrator model (default `gemini-pro-orchestrator-neon`,
# never `--effort`, reading `~/.gemini/antigravity-cli/settings.json`'s unified `orchestrator` row when set).
# Claude Code continues using single-lane `scripts/run.sh` on `main`.
set -uo pipefail
_SELF="${BASH_SOURCE[0]}"
_SELF_DIR="${_SELF%/*}"
[ "$_SELF_DIR" = "$_SELF" ] && _SELF_DIR="."
ROOT="$(cd "$_SELF_DIR/.." && pwd -P)"
CALLER_PWD="$PWD"                   # where the caller stands; verify_non_worker_caller judges this
cd "$ROOT" || exit 1

# shellcheck source=scripts/overnight/run-common.sh
. "$ROOT/scripts/overnight/run-common.sh"
# shellcheck source=scripts/overnight/lane-writer.sh
. "$ROOT/scripts/overnight/lane-writer.sh"

XDG_STATE_ABS="$(run_xdg_state_home)"
STATE_BASE="$XDG_STATE_ABS/impossible-os/lanes"
SESS_BASE="$STATE_BASE/sessions"

_LANE_LOCK_HELD=""
acquire_lane_lock() {
  local lane="$1" lock_dir="$STATE_BASE/locks"
  mkdir -p "$lock_dir" || return 1
  if ! command -v flock >/dev/null 2>&1; then
    echo "REFUSED: flock utility is required for lane locking" >&2
    return 1
  fi
  exec 8>"$lock_dir/$lane.lock" || return 1
  if ! flock -w 10 8; then
    exec 8>&-
    echo "REFUSED: timed out waiting for lane lock ($lock_dir/$lane.lock)" >&2
    return 1
  fi
  _LANE_LOCK_HELD="$lane"
}
release_lane_lock() {
  if [ -n "${_LANE_LOCK_HELD:-}" ]; then
    flock -u 8
    exec 8>&-
    _LANE_LOCK_HELD=""
  fi
}

verify_agents_dir() {
  local wt="$1"
  if [ ! -f "$wt/scripts/agy-hook-bridge.py" ]; then
    echo "REFUSED: $wt/scripts/agy-hook-bridge.py is missing" >&2
    return 1
  fi
  if ! python3 - "$wt" <<'PY' 2>/dev/null
import json, sys
from pathlib import Path
root = Path(sys.argv[1])
hooks = json.load(open(root / ".agents" / "hooks.json", encoding="utf-8"))
skills = json.load(open(root / ".agents" / "skills.json", encoding="utf-8"))
hmap = hooks.get("impossible-os-hooks") if isinstance(hooks, dict) else None
if not isinstance(hmap, dict) or not hmap.get("SessionStart") or not hmap.get("PreToolUse") or not hmap.get("Stop"):
    raise SystemExit(1)
entries = skills.get("entries") if isinstance(skills, dict) else None
if not isinstance(entries, list) or not entries:
    raise SystemExit(1)
PY
  then
    echo "REFUSED: $wt/.agents/hooks.json or $wt/.agents/skills.json is missing required hook/skill definitions" >&2
    return 1
  fi
  return 0
}

canon_lane() {
  case "${1:-}" in
    orchestrator|main) printf 'main' ;;
    lane-1|lane-2|lane-3) printf '%s' "$1" ;;
    all) printf 'all' ;;
    *) return 1 ;;
  esac
}

session_name_for() {
  case "$1" in
    main) printf 'impossible-os-orchestrator' ;;
    lane-1|lane-2|lane-3) printf 'impossible-os-%s' "$1" ;;
    *) return 1 ;;
  esac
}

heartbeat_session_for() {
  printf '%s-heartbeat' "$(session_name_for "$1")"
}

# Every launch gives the lane's writer and its heartbeat each a tmux session of their own, under a
# name made for that launch and recorded in sessions/<lane>/{tmux-session,heartbeat-session} before the
# session exists. Stop and every rollback kill only a session recorded there, by its exact name, and
# never a window or a pane: an operator's windows live in sessions this launcher never recorded.
new_session_name() {
  local base
  if [ "${2:-}" = heartbeat ]; then base="$(heartbeat_session_for "$1")"; else base="$(session_name_for "$1")"; fi
  printf '%s-%s-%04x' "$base" "$(date +%Y%m%d%H%M%S)" "$RANDOM"
}

# The recorded session of KIND (tmux-session or heartbeat-session) for LANE; empty when none.
recorded_session() {
  local rec_file="$SESS_BASE/$1/$2"
  [ -s "$rec_file" ] && tr -d '[:space:]' < "$rec_file"
  return 0
}

# Record NAME as LANE's session of KIND. The session the previous record named is removed first, and
# the record is not replaced if that fails: a recorded session is never left unrecorded, whatever the
# path or the timing that leads here.
record_session() {
  kill_recorded_session "$1" "$2" || return 1
  mkdir -p "$SESS_BASE/$1" && printf '%s\n' "$3" > "$SESS_BASE/$1/$2.$$.tmp" && mv -f "$SESS_BASE/$1/$2.$$.tmp" "$SESS_BASE/$1/$2"
}

# Kill the session of KIND this launcher created and recorded for LANE, by its exact name, then drop
# the record. Fails, keeping the record, when the session survives the kill.
kill_recorded_session() {
  local name
  name="$(recorded_session "$1" "$2")"
  [ -n "$name" ] || return 0
  if tmux has-session -t "$(run_target "$name")" 2>/dev/null; then
    tmux kill-session -t "$(run_target "$name")" 2>/dev/null
    if tmux has-session -t "$(run_target "$name")" 2>/dev/null; then
      echo "ERROR: could not kill $1's $2 '$name'" >&2
      return 1
    fi
  fi
  rm -f "$SESS_BASE/$1/$2"
}

lane_field() {
  python3 - "$ROOT" "$1" "$2" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, str(Path(sys.argv[1]) / "scripts"))
import lanes
m = lanes.working_map(Path(sys.argv[1]))
cfg = m["lanes"].get(sys.argv[2])
if not cfg:
    raise SystemExit(2)
val = cfg.get(sys.argv[3], "")
if isinstance(val, list):
    print(",".join(val))
else:
    print(val)
PY
}

worktree_dir_for() {
  local rel
  rel="$(lane_field "$1" worktree)" || return 2
  python3 -c 'import os, sys; print(os.path.realpath(os.path.join(sys.argv[1], sys.argv[2])))' "$ROOT" "$rel"
}

branch_for() {
  local br
  br="$(lane_field "$1" branch)" || return 2
  [ -n "$br" ] || { [ "$1" = main ] && br="main" || br="lane/$1"; }
  printf '%s' "$br"
}

model_for() {
  local settings_path="${AGY_SETTINGS_PATH:-$HOME/.gemini/antigravity-cli/settings.json}"
  python3 - "$ROOT" "$1" "$settings_path" "${LANE_MODEL_OVERRIDE:-}" <<'PY'
import json, sys
from pathlib import Path
root, lane, settings_file, override = sys.argv[1:5]
if override:
    print(override)
    raise SystemExit(0)

def map_orchestrator(val: object) -> str:
    if not isinstance(val, str) or not val.strip():
        return ""
    s = val.strip()
    low = s.lower()
    if low == "gemini-pro-orchestrator" or low.startswith("gemini-pro-orchestrator-"):
        return s
    if "neon" in low:
        return "gemini-pro-orchestrator-neon"
    if "argon" in low:
        return "gemini-pro-orchestrator-argon"
    if "carbon" in low or low == "orchestrator":
        return "gemini-pro-orchestrator"
    return ""

sp = Path(settings_file)
if sp.is_file():
    try:
        data = json.loads(sp.read_text(encoding="utf-8"))
        if isinstance(data, dict):
            orch = data.get("orchestrator")
            if isinstance(orch, dict):
                mapped = map_orchestrator(orch.get("planner"))
                if mapped:
                    print(mapped)
                    raise SystemExit(0)
            mod_val = data.get("model")
            if isinstance(mod_val, str) and ("orchestrator" in mod_val.lower()):
                mapped = map_orchestrator(mod_val)
                if mapped:
                    print(mapped)
                    raise SystemExit(0)
    except (OSError, ValueError) as exc:
        print(f"note: could not read Orchestrator settings from {sp}: {exc}", file=sys.stderr)

sys.path.insert(0, str(Path(root) / "scripts"))
import lanes
m = lanes.working_map(Path(root))
cfg = m["lanes"].get(lane)
if not cfg:
    raise SystemExit(2)
print(cfg.get("model", ""))
PY
}

prompt_file_for() {
  if [ "$1" = main ]; then
    printf '%s/docs/infrastructure/lane-prompts/orchestrator.md' "$ROOT"
  else
    printf '%s/docs/infrastructure/lane-prompts/worker.md' "$ROOT"
  fi
}

verify_lane_checkout() {
  local lane="$1" wt br primary_git real_common cur_br
  wt="$(worktree_dir_for "$lane")" || return 2
  br="$(branch_for "$lane")" || return 2
  if [ ! -d "$wt" ] || [ ! -e "$wt/.git" ]; then
    echo "REFUSED: lane $lane checkout missing at $wt" >&2
    return 1
  fi
  primary_git="$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$ROOT/.git")"
  real_common="$(git -C "$wt" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
  real_common="$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$real_common" 2>/dev/null || true)"
  if [ -z "$real_common" ] || [ "$real_common" != "$primary_git" ]; then
    echo "REFUSED: $wt does not belong to primary repository $ROOT (git-common-dir='$real_common')" >&2
    return 1
  fi
  if [ "$lane" != main ]; then
    if ! git -C "$ROOT" worktree list --porcelain | python3 -c '
import os, sys
target = os.path.realpath(sys.argv[1])
found = False
for line in sys.stdin:
    if line.startswith("worktree "):
        if os.path.realpath(line[9:].strip()) == target:
            found = True
            break
sys.exit(0 if found else 1)
' "$wt"; then
      echo "REFUSED: $wt is not a registered linked worktree of $ROOT" >&2
      return 1
    fi
  fi
  if [ -e "$(git -C "$wt" rev-parse --git-path MERGE_HEAD 2>/dev/null)" ]; then
    echo "REFUSED: $wt has an unfinished MERGE_HEAD; resolve or abort before starting $lane" >&2
    return 1
  fi
  cur_br="$(git -C "$wt" symbolic-ref --quiet --short HEAD 2>/dev/null || true)"
  if [ "$cur_br" != "$br" ]; then
    echo "REFUSED: lane $lane checkout at $wt is on '${cur_br:-detached HEAD}', expected '$br'" >&2
    return 1
  fi
  return 0
}

setup_single_worktree() {
  local lane="$1" wt br cur_br primary_git real_common
  [ "$lane" = main ] && return 0
  wt="$(worktree_dir_for "$lane")" || return 2
  br="$(branch_for "$lane")" || return 2
  if [ -d "$wt" ]; then
    if [ ! -e "$wt/.git" ]; then
      echo "REFUSED: $wt exists and is not a git worktree" >&2
      return 1
    fi
    primary_git="$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$ROOT/.git")"
    real_common="$(git -C "$wt" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
    real_common="$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$real_common" 2>/dev/null || true)"
    if [ -z "$real_common" ] || [ "$real_common" != "$primary_git" ]; then
      echo "REFUSED: $wt is an unrelated git repository (expected common dir $primary_git, got $real_common)" >&2
      return 1
    fi
    if ! git -C "$ROOT" worktree list --porcelain | python3 -c '
import os, sys
target = os.path.realpath(sys.argv[1])
found = False
for line in sys.stdin:
    if line.startswith("worktree "):
        if os.path.realpath(line[9:].strip()) == target:
            found = True
            break
sys.exit(0 if found else 1)
' "$wt"; then
      echo "REFUSED: $wt is not registered in $ROOT worktree list" >&2
      return 1
    fi
    if [ -e "$(git -C "$wt" rev-parse --git-path MERGE_HEAD 2>/dev/null)" ]; then
      echo "REFUSED: $wt has an unfinished MERGE_HEAD; resolve or abort before starting $lane" >&2
      return 1
    fi
    cur_br="$(git -C "$wt" symbolic-ref --quiet --short HEAD 2>/dev/null || true)"
    if [ "$cur_br" != "$br" ]; then
      if ! git -C "$wt" diff --quiet || ! git -C "$wt" diff --cached --quiet; then
        echo "REFUSED: $wt is on '$cur_br' with uncommitted changes instead of '$br'" >&2
        return 1
      fi
      if git -C "$ROOT" show-ref --verify --quiet "refs/heads/$br"; then
        git -C "$wt" switch -q "$br" || return 1
      else
        git -C "$wt" checkout -q -b "$br" main || return 1
      fi
    fi
    return 0
  fi
  mkdir -p "$(dirname "$wt")"
  if git -C "$ROOT" show-ref --verify --quiet "refs/heads/$br"; then
    git -C "$ROOT" worktree add -q "$wt" "$br" || return 1
  else
    git -C "$ROOT" worktree add -q -b "$br" "$wt" main || return 1
  fi
}

setup_worktrees() {
  local l
  for l in lane-1 lane-2 lane-3; do
    setup_single_worktree "$l" || return $?
  done
}

build_prompt() {
  local lane="$1" mode="$2" pfile role_text extra=""
  pfile="$(prompt_file_for "$lane")"
  role_text="$(cat "$pfile")"
  if [ "$lane" = main ]; then
    if [ "$mode" = resume ]; then
      extra="Session resumed. Check python3 scripts/lane_bus.py status --json, poll main --ack, and continue orchestrating integration, dispatch, ecosystem requests, and solo work."
    else
      extra="Start the Orchestrator loop now: inspect python3 scripts/lane_bus.py status --json and poll main --ack, integrate any ready worker handoffs, keep live workers busy, bridge any Heliograph/SDK/Brand work, or run solo work if all workers are offline."
    fi
  else
    if [ "$mode" = resume ]; then
      extra="Session resumed for $lane in its linked worktree. Run python3 scripts/lane_bus.py poll $lane --ack and continue your worker loop."
    else
      extra="Start the worker loop for $lane now: poll python3 scripts/lane_bus.py poll $lane --ack, handle landed/fix_request/assign or run claim-next $lane --repo-root $ROOT, then implement, review with Astra, commit on $(branch_for "$lane"), and hand off."
    fi
  fi
  printf '%s\n\n%s' "$role_text" "$extra"
}

transcript_for_session() {
  local id="$1"
  printf '%s/%s/.system_generated/logs/transcript.jsonl' "${RUN_AGY_BRAIN_DIR:-$HOME/.gemini/antigravity-cli/brain}" "$id"
}

launch_lane_tmux() {
  local lane="$1" mode="$2"
  local sess sdir wt br model role prompt sid id_file trans_file argv skip_count_arg=()
  sdir="$SESS_BASE/$lane"
  mkdir -p "$sdir"
  wt="$(worktree_dir_for "$lane")" || return 2
  br="$(branch_for "$lane")" || return 2
  model="$(model_for "$lane")" || return 2
  role="$(lane_field "$lane" role)" || return 2
  [ -n "$role" ] || { [ "$lane" = main ] && role="orchestrator" || role="worker"; }

  if ! run_is_agy_orchestrator "$model"; then
    echo "REFUSED: lane '$lane' must use an orchestrator model (got '$model'), e.g. gemini-pro-orchestrator" >&2
    return 2
  fi
  if [ -n "${LANE_EFFORT:-}" ]; then
    echo "REFUSED: orchestrator model '$model' manages its own effort and rejects --effort" >&2
    return 2
  fi

  id_file="$sdir/session-id"
  trans_file="$sdir/transcript-path"
  sid=""
  if [ -s "$id_file" ]; then
    sid="$(cat "$id_file" 2>/dev/null || true)"
    sid="${sid//[[:space:]]/}"
    run_valid_session_id "$sid" || sid=""
  fi
  if [ "$mode" = fresh ]; then
    rm -f "$trans_file"
    : > "$id_file"
    sid=""
  fi

  argv=(agy "--model=$model")
  if [ "$mode" = resume ] && [ -n "$sid" ] && [ -f "$(transcript_for_session "$sid")" ]; then
    argv+=("--conversation=$sid")
    prompt="$(build_prompt "$lane" resume)"
  else
    rm -f "$trans_file"
    : > "$id_file"
    prompt="$(build_prompt "$lane" fresh)"
  fi
  argv+=(--dangerously-skip-permissions "--prompt-interactive=$prompt")
  # Admit the launch before tmux starts anything (we hold the lane lock), and make the pane take the
  # same lock and register its own PID before it execs agy (lane-writer.sh): it starts only after
  # this launch finishes, and only while this launch's token is still the record.
  local token
  token="$$-$RANDOM-$(date +%s%N)"
  lane_writer_begin "$sdir" "$token" || { echo "REFUSED: could not record the launch of $lane's writer" >&2; return 1; }
  # shellcheck disable=SC2016  # expanded by the pane's own shell, not here
  argv=(bash -c '. "$0" && exec 9>>"$1" && flock -w 120 9 && lane_writer_register "$2" "$3" "$$" "${TMUX_PANE:-}" || exit 97
exec 9>&-; shift 3; exec "$@"' \
    "$ROOT/scripts/overnight/lane-writer.sh" "$STATE_BASE/locks/$lane.lock" "$sdir" "$token" "${argv[@]}")

  if [ "$role" = worker ]; then
    skip_count_arg=(-e SKIP_COUNT=1)
  fi

  local pane_info="" pane_id="" pane_pid="" f1="" rest=""
  # A session of this launch's own, recorded by name before it exists; the writer's pane comes
  # straight from new-session -P.
  # record_session removes the session the dead predecessor was recorded in (remain-on-exit can keep
  # one alive) before it records this launch's.
  sess="$(new_session_name "$lane")"
  record_session "$lane" tmux-session "$sess" || { lane_writer_clear "$sdir"; return 1; }
  pane_info="$(tmux set-option -g history-limit 50000 \; \
    new-session -d -P -F '#{pane_id} #{pane_pid}' -s "$sess" -x 200 -y 50 -c "$wt" \
    -e OVERNIGHT_SEQUENCER_RUN=1 \
    -e IMPOSSIBLE_OS_LANE_SESSION=1 \
    -e IMPOSSIBLE_OS_LANE="$lane" \
    -e IMPOSSIBLE_OS_LANE_ROLE="$role" \
    -e IMPOSSIBLE_OS_LANE_BRANCH="$br" \
    -e IMPOSSIBLE_OS_LANE_SESSION_DIR="$sdir" \
    -e IMPOSSIBLE_OS_PRIMARY_ROOT="$ROOT" \
    -e XDG_STATE_HOME="$XDG_STATE_ABS" \
    -e CLAUDE_PROJECT_DIR="$wt" \
    -e MCP_NO_AUTO_CHROME=1 \
    -e MCP_NO_AUTO_BRIDGE=1 \
    -e RUN_ENGINE=agy \
    -e RUN_MODEL="$model" \
    "${skip_count_arg[@]}" \
    -- "${argv[@]}")" || { kill_recorded_session "$lane" tmux-session; lane_writer_clear "$sdir"; return 1; }
  run_configure_tmux_io "$(run_target "$sess")"
  if [ -n "$pane_info" ]; then
    f1="${pane_info%% *}"
    if [[ "$f1" == %* ]]; then
      pane_id="$f1"
      rest="${pane_info#"$f1"}"
      rest="${rest#"${rest%%[![:space:]]*}"}"
      pane_pid="${rest%% *}"
    else
      pane_pid="$f1"
    fi
  fi
  if [ -z "$pane_pid" ]; then
    echo "REFUSED: tmux session '$sess' started without an observable pane PID" >&2
    kill_recorded_session "$lane" tmux-session
    lane_writer_clear "$sdir"           # revoke the admission: a pane still waiting for the lock exits
    return 1
  fi
  if ! lane_writer_register "$sdir" "$token" "$pane_pid" "$pane_id"; then
    echo "REFUSED: could not register writer PID $pane_pid for $lane" >&2
    kill_recorded_session "$lane" tmux-session
    lane_writer_clear "$sdir"           # revoke the admission: a pane still waiting for the lock exits
    return 1
  fi
  local beat_status=()
  [ "$lane" = main ] && beat_status=(--status working)   # a worker's status comes from its claim and handoff
  python3 "$ROOT/scripts/lane_bus.py" --repo-root "$ROOT" beat "$lane" \
    --pid "$pane_pid" --task "lane-$lane" "${beat_status[@]}" --branch "$br" >/dev/null || {
    echo "REFUSED: failed to record initial heartbeat for $lane; stopping its writer" >&2
    kill_recorded_session "$lane" tmux-session
    lane_writer_stop "$sdir" 5 && lane_writer_clear "$sdir"
    return 1
  }
  return 0
}

verify_tmux_session_owner() {
  local sess="$1"
  command -v tmux >/dev/null 2>&1 || return 0
  tmux has-session -t "$(run_target "$sess")" 2>/dev/null || return 0
  local env_line="" sess_root="" cur_common="" sess_common=""
  if env_line="$(tmux show-environment -t "$(run_target "$sess")" IMPOSSIBLE_OS_PRIMARY_ROOT 2>/dev/null || true)" \
     && [[ "$env_line" == IMPOSSIBLE_OS_PRIMARY_ROOT=* ]]; then
    sess_root="${env_line#IMPOSSIBLE_OS_PRIMARY_ROOT=}"
  fi
  if [ -z "$sess_root" ]; then
    echo "REFUSED: running tmux session '$sess' has no IMPOSSIBLE_OS_PRIMARY_ROOT ownership marker" >&2
    return 1
  fi
  cur_common="$(git -C "$ROOT" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
  sess_common="$(git -C "$sess_root" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
  if [ -n "$cur_common" ] && [ -n "$sess_common" ]; then
    cur_common="$(cd "$cur_common" 2>/dev/null && pwd -P)"
    sess_common="$(cd "$sess_common" 2>/dev/null && pwd -P)"
    if [ "$cur_common" != "$sess_common" ]; then
      echo "REFUSED: running tmux session '$sess' belongs to $sess_common, not $cur_common" >&2
      return 1
    fi
  elif [ "$sess_root" != "$ROOT" ]; then
    echo "REFUSED: running tmux session '$sess' belongs to $sess_root, not $ROOT" >&2
    return 1
  fi
  return 0
}

verify_non_worker_caller() {
  local mode="$1"
  python3 - "$ROOT" "$CALLER_PWD" "$mode" <<'PY'
import json, subprocess, sys
root, cwd, mode = sys.argv[1:4]
res = subprocess.run(
    [sys.executable, f"{root}/scripts/lanes.py", "caller-identity", cwd],
    capture_output=True, text=True, timeout=10,
)
if res.returncode != 0:
    msg = res.stderr.strip() or res.stdout.strip() or "caller-identity check failed"
    print(f"REFUSED: {msg}", file=sys.stderr)
    sys.exit(1)
ident = json.loads(res.stdout)
role = ident.get("role", "")
lane = ident.get("lane", "")
checkout_role = ident.get("checkout_role", "")
if mode == "stop":
    if ident.get("in_lane_session") or ident.get("in_overnight_run") or role == "worker" or (lane and lane != "main") or checkout_role == "worker":
        print("REFUSED: a running lane session or worker checkout cannot stop lanes; stop from an external shell.", file=sys.stderr)
        sys.exit(1)
elif mode == "send":
    if role == "worker" or (lane and lane != "main") or checkout_role == "worker":
        print("REFUSED: worker lanes cannot inject direct terminal commands into lanes; use lane_bus.py", file=sys.stderr)
        sys.exit(1)
PY
}

# Where input for LANE goes: its registered writer pane, provided the writer recorded with its PID is
# running and that pane is in the lane's own session. Prints the pane; rc 0 routed, 1 no running
# writer (stopped, or never started), 2 refused (state uncertain, no registered pane, pane not in the
# session). Caller holds the lane lock. The PID record decides liveness; tmux only locates the pane.
# There is no session-level or sole-pane fallback: an operator's window is never a route.
writer_route() {
  local lane="$1" sess sdir pane="" wrc=0 panes=""
  sess="$(recorded_session "$lane" tmux-session)"
  sdir="$SESS_BASE/$lane"
  lane_writer_check "$sdir" >/dev/null || wrc=$?
  case "$wrc" in
    0) ;;
    1|3) return 1 ;;
    *) echo "REFUSED: cannot tell whether $lane's writer is running" >&2; return 2 ;;
  esac
  [ -s "$sdir/pane-id" ] && pane="$(tr -d '[:space:]' < "$sdir/pane-id" 2>/dev/null || true)"
  if [[ "$pane" != %* ]]; then
    echo "REFUSED: $lane's writer has no registered pane" >&2
    return 2
  fi
  if [ -z "$sess" ]; then
    echo "REFUSED: $lane's writer has no recorded session" >&2
    return 2
  fi
  verify_tmux_session_owner "$sess" || return 2
  if ! panes="$(tmux list-panes -s -t "$(run_target "$sess")" -F '#{pane_id}' 2>/dev/null)" \
     || ! printf '%s\n' "$panes" | grep -qx -- "$pane"; then
    echo "REFUSED: $lane's writer pane $pane is not in session '$sess'" >&2
    return 2
  fi
  printf '%s\n' "$pane"
}


verify_repo_bus_owner() {
  local bind_mode="${1:-}" meta="$STATE_BASE/bus/repo.json"
  python3 - "$ROOT" "$meta" "$STATE_BASE/bus/bus.lock" "$bind_mode" <<'PY'
import fcntl, json, os, subprocess, sys, time
from pathlib import Path

root, meta, lock_file = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
bind_owner = sys.argv[4] == "--bind"
res = subprocess.run(
    ["git", "-C", str(root), "rev-parse", "--path-format=absolute", "--git-common-dir"],
    capture_output=True, text=True, timeout=5,
)
cur = str(Path(res.stdout.strip()).resolve()) if res.returncode == 0 and res.stdout.strip() else ""
if not meta.exists() and not bind_owner:
    sys.exit(0)
if not cur:
    print(f"REFUSED: {root} has no valid git checkout for bus {meta}", file=sys.stderr)
    sys.exit(1)

lock_file.parent.mkdir(parents=True, exist_ok=True)
fd = os.open(lock_file, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
try:
    fcntl.flock(fd, fcntl.LOCK_EX)
    if meta.exists():
        try:
            data = json.loads(meta.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            print(f"REFUSED: unreadable bus owner file {meta}: {exc}", file=sys.stderr)
            sys.exit(1)
        if not isinstance(data, dict):
            print(f"REFUSED: bus owner file {meta} must be a JSON object", file=sys.stderr)
            sys.exit(1)
        owner = str(data.get("common_dir") or "").strip()
        if not owner:
            print(f"REFUSED: bus owner file {meta} has empty common_dir", file=sys.stderr)
            sys.exit(1)
        if owner != cur:
            print(f"REFUSED: active lanes in {meta} belong to {owner}, not {cur}", file=sys.stderr)
            sys.exit(1)
    elif bind_owner:
        tmp = meta.with_name(f".{meta.name}.{os.getpid()}.tmp")
        tmp.write_text(
            json.dumps({"common_dir": cur, "repo_root": str(root.resolve()), "bound_at": time.time()}, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        os.replace(tmp, meta)
finally:
    try:
        fcntl.flock(fd, fcntl.LOCK_UN)
    finally:
        os.close(fd)
PY
}


verify_no_single_lane_conflict() {
  local s
  if command -v tmux >/dev/null 2>&1; then
    # A single-lane runner session conflicts only when it belongs to this repository (its ownership
    # marker, as run.sh records it); another clone's run on the same tmux server is not ours to wait for.
    for s in "${RUN_SESSION:-impossible-os-run}" "${RUN_HEARTBEAT_SESSION:-impossible-os-heartbeat}"; do
      if tmux has-session -t "$(run_target "$s")" 2>/dev/null \
         && run_verify_session_owner "$(run_target "$s")" >/dev/null 2>&1; then
        echo "REFUSED: single-lane runner '$s' is active on main (stop it via 'bash scripts/run.sh stop' first)" >&2
        return 2
      fi
    done
  fi
  if [ -e "$ROOT/.claude/state/sequencer-armed" ]; then
    echo "REFUSED: single-lane campaign is still armed (.claude/state/sequencer-armed); stop it via 'bash scripts/run.sh stop' first" >&2
    return 2
  fi
  return 0
}


start_one() {
  local raw="$1" mode="${2:-resume}" lane sess heart sdir wt started_now=0 locked=0 rc=0
  lane="$(canon_lane "$raw")" || { echo "usage: lane.sh start <orchestrator|lane-1|lane-2|lane-3|all> [--fresh]" >&2; return 2; }
  if [ "$lane" = all ]; then
    local l
    for l in main lane-1 lane-2 lane-3; do
      start_one "$l" "$mode" || return $?
    done
    return 0
  fi
  verify_repo_bus_owner || return 1

  for tool in tmux git python3; do
    command -v "$tool" >/dev/null 2>&1 || { echo "REFUSED: $tool is not installed" >&2; return 1; }
  done
  command -v agy >/dev/null 2>&1 || { echo "REFUSED: agy is not on PATH ($PATH). Start from a login shell." >&2; return 1; }
  python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, "scripts"); import lanes; lanes.working_map(Path("."))' >/dev/null \
    || { echo "REFUSED: .conclave/lanes.toml failed validation" >&2; return 1; }

  acquire_lane_lock "$lane" || return 1
  verify_repo_bus_owner --bind || {
    release_lane_lock
    return 1
  }
  run_acquire_main_lock || {
    release_lane_lock
    return 1
  }
  locked=1
  verify_no_single_lane_conflict || {
    rc=$?
    run_release_main_lock
    release_lane_lock
    return "$rc"
  }
  if [ "$lane" != main ]; then
    setup_single_worktree "$lane" || {
      rc=$?
      run_release_main_lock
      release_lane_lock
      return "$rc"
    }
  fi

  verify_lane_checkout "$lane" || {
    rc=$?
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return "$rc"
  }
  wt="$(worktree_dir_for "$lane")" || {
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 2
  }
  verify_agents_dir "$wt" || {
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  }

  sess="$(recorded_session "$lane" tmux-session)"
  heart="$(recorded_session "$lane" heartbeat-session)"
  sdir="$SESS_BASE/$lane"
  mkdir -p "$sdir"

  verify_tmux_session_owner "$sess" || {
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  }
  verify_tmux_session_owner "$heart" || {
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  }

  local hb_pre=0
  lane_proc_check "$sdir/heartbeat" >/dev/null || hb_pre=$?
  if [ "$hb_pre" -eq 2 ]; then
    echo "REFUSED: cannot tell whether $lane's heartbeat is running (record unreadable); retry, or stop it first" >&2
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  # No heartbeat runs by its PID record: a heartbeat session an earlier launch recorded can only be one
  # left before its PID was recorded. It is this launcher's, so it goes now, before anything is armed
  # or launched; if it cannot be removed, nothing starts.
  if [ "$hb_pre" -ne 0 ] && ! kill_recorded_session "$lane" heartbeat-session; then
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  local wrc=0 wpid=""
  wpid="$(lane_writer_check "$sdir")" || wrc=$?
  if [ "$wrc" -eq 2 ]; then
    echo "REFUSED: cannot tell whether $lane's writer (pid ${wpid:-unknown}) is still running; retry, or stop it first" >&2
    [ "$locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  if [ "$wrc" -eq 0 ]; then
    [ -f "$sdir/armed" ] || date -Is > "$sdir/armed"    # a running writer stays supervised
    echo "$lane already running. Attach: bash scripts/lane.sh attach $lane"
  else
    date -Is > "$sdir/armed"
    launch_lane_tmux "$lane" "$mode" || {
      rc=$?
      rm -f "$sdir/armed"
      [ "$locked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      return "$rc"
    }
    started_now=1
    echo "started $lane (agy/$(model_for "$lane")). Attach: bash scripts/lane.sh attach $lane"
  fi
  # The heartbeat is the PID recorded in sessions/<lane>/heartbeat (lane-writer.sh), never "a tmux
  # session of that name": an operator's window there is not a heartbeat, and stop never kills it.
  local hrc=0 hb_out="" hb_ok=0
  lane_proc_check "$sdir/heartbeat" >/dev/null || hrc=$?
  if [ "$hrc" -eq 1 ] || [ "$hrc" -eq 3 ]; then
    heart="$(new_session_name "$lane" heartbeat)"     # any earlier one was reconciled before launch
    if record_session "$lane" heartbeat-session "$heart"; then
      hb_out="$(tmux new-session -d -P -F '#{pane_pid}' -s "$heart" -c "$ROOT" \
        -e XDG_STATE_HOME="$XDG_STATE_ABS" -e IMPOSSIBLE_OS_PRIMARY_ROOT="$ROOT" \
        -- bash "$ROOT/scripts/overnight/lane-heartbeat.sh" "$lane")" && hb_ok=1
    fi
    if [ "$hb_ok" -eq 1 ] && ! lane_proc_record "$sdir/heartbeat" "${hb_out##* }"; then
      echo "REFUSED: heartbeat for $lane started but its PID ('$hb_out') could not be recorded" >&2
      hb_ok=0                            # roll back: a heartbeat stop cannot find is not supervision
    fi
    if [ "$hb_ok" -ne 1 ]; then
      echo "REFUSED: could not start heartbeat tmux session '$heart' for $lane" >&2
      kill_recorded_session "$lane" heartbeat-session
      if [ "$started_now" -eq 1 ]; then
        rm -f "$sdir/armed"
        kill_recorded_session "$lane" tmux-session
        if ! lane_writer_stop "$sdir" "${LANE_STOP_WAIT_SECS:-10}"; then
          echo "ERROR: writer for $lane is still running after rollback; keeping its lane ownership" >&2
        else
          lane_writer_clear "$sdir"
          if [ "$lane" = main ]; then
            rm -f "$STATE_BASE/bus/main.json"
          else
            python3 "$ROOT/scripts/lanes.py" clear "$lane" >/dev/null 2>&1 || true
          fi
        fi
      fi
      [ "$locked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      return 1
    fi
  fi
  [ "$locked" -eq 1 ] && run_release_main_lock
  release_lane_lock
  return 0
}

stop_one() {
  local raw="$1" lane sess heart sdir
  if [ "${OVERNIGHT_SEQUENCER_RUN:-}" = "1" ] || [ "${IMPOSSIBLE_OS_LANE_SESSION:-}" = "1" ]; then
    echo "REFUSED: a running lane session cannot stop itself; stop from an external shell." >&2
    return 1
  fi
  verify_non_worker_caller stop || return 1
  lane="$(canon_lane "$raw")" || { echo "usage: lane.sh stop <orchestrator|lane-1|lane-2|lane-3|all>" >&2; return 2; }
  verify_repo_bus_owner || return 1
  if [ "$lane" = all ]; then
    local l
    for l in lane-1 lane-2 lane-3 main; do
      stop_one "$l" || return $?
    done
    return 0
  fi
  acquire_lane_lock "$lane" || return 1
  local main_locked=0
  if [ "$lane" = main ]; then
    run_acquire_main_lock || {
      release_lane_lock
      return 1
    }
    main_locked=1
  fi
  verify_repo_bus_owner || {
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  }
  sess="$(recorded_session "$lane" tmux-session)"
  heart="$(recorded_session "$lane" heartbeat-session)"
  verify_tmux_session_owner "$sess" || {
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  }
  verify_tmux_session_owner "$heart" || {
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  }
  sdir="$SESS_BASE/$lane"
  local was_active=0
  if [ -e "$sdir/armed" ] || { [ "$lane" = main ] && [ -e "$STATE_BASE/bus/main.json" ]; } \
     || tmux has-session -t "$(run_target "$sess")" 2>/dev/null \
     || tmux has-session -t "$(run_target "$heart")" 2>/dev/null; then
    was_active=1
  fi
  # The orchestrator's phase clear is owed from here until it succeeds, across an interrupted stop.
  if [ "$lane" = main ] && [ "$was_active" -eq 1 ] && ! : > "$sdir/phase-clear-owed"; then
    echo "ERROR: could not record that main's phase clear is owed ($sdir/phase-clear-owed); nothing was stopped" >&2
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  rm -f "$sdir/armed"
  # Kill only the two sessions this launcher created and recorded for the lane, by name; then confirm
  # by their recorded PIDs that the heartbeat and the writer are gone. No window or pane is killed.
  local hb_sess_known=0 hb_state=0
  [ -n "$(recorded_session "$lane" heartbeat-session)" ] && hb_sess_known=1
  if ! kill_recorded_session "$lane" heartbeat-session; then
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  lane_proc_check "$sdir/heartbeat" >/dev/null || hb_state=$?
  if [ "$hb_state" -eq 2 ] && [ "$hb_sess_known" -eq 1 ]; then
    rm -f "$sdir/heartbeat"              # unreadable, but the only session it ran in is gone
  elif ! lane_proc_stop "$sdir/heartbeat" 5; then
    echo "ERROR: cannot confirm $lane's heartbeat is gone; repair or remove $sdir/heartbeat, then stop again" >&2
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  else
    rm -f "$sdir/heartbeat"
  fi
  if ! kill_recorded_session "$lane" tmux-session; then
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  if ! lane_writer_stop "$sdir" "${LANE_STOP_WAIT_SECS:-10}"; then
    echo "ERROR: writer for lane '$lane' (pid $(lane_writer_check "$sdir")) is still running or its state is unknown; keeping its lane ownership" >&2
    [ "$main_locked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    return 1
  fi
  lane_writer_clear "$sdir"
  if [ "$lane" = main ]; then
    rm -f "$STATE_BASE/bus/main.json"
    if [ -e "$sdir/phase-clear-owed" ]; then
      if [ -e "$ROOT/.claude/state/sequencer-armed" ] \
         || { tmux has-session -t "$(run_target "${RUN_SESSION:-impossible-os-run}")" 2>/dev/null \
              && run_verify_session_owner "$(run_target "${RUN_SESSION:-impossible-os-run}")" >/dev/null 2>&1; }; then
        rm -f "$sdir/phase-clear-owed"   # a single-lane run of this repository owns the phase state now
      elif [ ! -e "$ROOT/.claude/state/sequencer-run.json" ]; then
        rm -f "$sdir/phase-clear-owed"   # no phase state exists, so there is nothing to clear
      elif [ -f "$ROOT/.claude/hooks/run_phase_guard.py" ] \
           && (cd "$ROOT" && python3 "$ROOT/.claude/hooks/run_phase_guard.py" clear "stopped via lane.sh" >/dev/null 2>&1); then
        rm -f "$sdir/phase-clear-owed"
      else
        echo "ERROR: could not clear the phase state for main; run 'bash scripts/lane.sh stop orchestrator' again" >&2
        [ "$main_locked" -eq 1 ] && run_release_main_lock
        release_lane_lock
        return 1
      fi
    fi
  else
    python3 "$ROOT/scripts/lanes.py" clear "$lane" >/dev/null 2>&1 || true
  fi
  [ "$main_locked" -eq 1 ] && run_release_main_lock
  release_lane_lock
  if [ -f "$ROOT/scripts/lane_bus.py" ]; then
    (cd "$ROOT" && python3 "$ROOT/scripts/lane_bus.py" --repo-root "$ROOT" reap-stale --apply --include-main >/dev/null 2>&1 || true)
  fi
  echo "stopped $lane"
}

attach_one() {
  local mode="$1" lane pane rc=0
  lane="$(canon_lane "${2:-}")" || { echo "usage: lane.sh $mode <orchestrator|lane-1|lane-2|lane-3>" >&2; return 2; }
  [ "$lane" != all ] || { echo "REFUSED: specify a single lane to $mode" >&2; return 2; }
  acquire_lane_lock "$lane" || return 1
  verify_repo_bus_owner || {
    release_lane_lock
    return 1
  }
  pane="$(writer_route "$lane")" || rc=$?
  if [ "$rc" -ne 0 ]; then
    release_lane_lock
    [ "$rc" -eq 1 ] && echo "REFUSED: lane '$lane' has no running writer to $mode" >&2
    return 1
  fi
  run_configure_tmux_io "$(run_target "$(recorded_session "$lane" tmux-session)")"
  release_lane_lock
  # The client attaches to the verified pane itself (tmux makes it current, or fails if it is gone),
  # so nothing between the route and the attach can put the operator in another window.
  if [ "$mode" = watch ]; then
    exec tmux attach -r -t "$pane"
  else
    exec tmux attach -t "$pane"
  fi
}

# Hold the lane locks of every lane, in the fixed order main, lane-1, lane-2, lane-3 (the order every
# multi-lane holder uses), on descriptors of their own; _all_lanes_unlock releases them.
_ALL_LOCK_FDS=()
_all_lanes_lock() {
  local l fd lock_dir="$STATE_BASE/locks"
  mkdir -p "$lock_dir" || return 1
  for l in main lane-1 lane-2 lane-3; do
    exec {fd}>"$lock_dir/$l.lock" || { _all_lanes_unlock; return 1; }
    _ALL_LOCK_FDS+=("$fd")
    flock -w 10 "$fd" || { echo "REFUSED: timed out waiting for lane lock ($l)" >&2; _all_lanes_unlock; return 1; }
  done
}
_all_lanes_unlock() {
  local fd
  for fd in "${_ALL_LOCK_FDS[@]}"; do
    flock -u "$fd" 2>/dev/null
    exec {fd}>&-
  done
  _ALL_LOCK_FDS=()
}

send_one() {
  local raw="${1:-}" msg="${2:-}" lane l pane rc=0 i
  local -a lanes_to=() panes=()
  verify_non_worker_caller send || return 1
  lane="$(canon_lane "$raw")" || { echo "usage: lane.sh send <orchestrator|lane-1|lane-2|lane-3|all> <instruction>" >&2; return 2; }
  [ -n "$msg" ] || { echo "usage: lane.sh send <orchestrator|lane-1|lane-2|lane-3|all> <instruction>" >&2; return 2; }
  verify_repo_bus_owner || return 1
  if [ "$lane" = all ]; then
    _all_lanes_lock || return 1
    for l in main lane-1 lane-2 lane-3; do
      rc=0
      pane="$(writer_route "$l")" || rc=$?
      case "$rc" in
        0) lanes_to+=("$l"); panes+=("$pane") ;;
        1) echo "skipped $l: no running writer" ;;
        *) echo "REFUSED: nothing sent; resolve $l first" >&2; _all_lanes_unlock; return 1 ;;
      esac
    done
    if [ "${#lanes_to[@]}" -eq 0 ]; then
      _all_lanes_unlock
      echo "no running Antigravity lane writers" >&2
      return 1
    fi
  else
    acquire_lane_lock "$lane" || return 1
    pane="$(writer_route "$lane")" || rc=$?
    if [ "$rc" -ne 0 ]; then
      release_lane_lock
      [ "$rc" -eq 1 ] && echo "REFUSED: lane '$lane' has no running writer" >&2
      return 1
    fi
    lanes_to=("$lane"); panes=("$pane")
  fi
  # Every recipient was resolved under its lock, and the locks are still held: deliver to exactly those.
  for i in "${!lanes_to[@]}"; do
    l="${lanes_to[$i]}"; pane="${panes[$i]}"
    run_configure_tmux_io "$(run_target "$(recorded_session "$l" tmux-session)")"
    if ! tmux send-keys -t "$pane" -l -- "$msg" \; send-keys -t "$pane" Enter; then
      echo "ERROR: delivery to $l ($pane) failed" >&2
      if [ "$lane" = all ]; then _all_lanes_unlock; else release_lane_lock; fi
      return 1
    fi
    echo "sent to $l ($(recorded_session "$l" tmux-session):$pane)"
  done
  if [ "$lane" = all ]; then _all_lanes_unlock; else release_lane_lock; fi
  return 0
}

# Internal: the heartbeat's idle nudge, through the same route as send, under the lane lock, and only
# when a successful client listing shows no writable client attached.
nudge_one() {
  local lane="$1" msg="$2" pane rc=0 clients=""
  acquire_lane_lock "$lane" || return 1
  pane="$(writer_route "$lane")" || rc=$?
  if [ "$rc" -ne 0 ]; then
    release_lane_lock
    return 1
  fi
  if ! clients="$(tmux list-clients -t "$(run_target "$(recorded_session "$lane" tmux-session)")" -F '#{client_readonly}' 2>/dev/null)"; then
    release_lane_lock
    echo "nudge skipped for $lane: could not tell whether an operator is attached" >&2
    return 1
  fi
  if printf '%s\n' "$clients" | grep -qx 0; then
    release_lane_lock
    echo "nudge skipped for $lane: an operator is attached" >&2
    return 0
  fi
  tmux send-keys -t "$pane" -l -- "$msg" \; send-keys -t "$pane" Enter || { release_lane_lock; return 1; }
  release_lane_lock
}

status_cmd() {
  local filter="${1:-all}" l rc st hb
  if [ "$filter" != all ]; then
    filter="$(canon_lane "$filter")" || { echo "unknown lane '$1'" >&2; return 2; }
  fi
  for l in main lane-1 lane-2 lane-3; do
    [ "$filter" = all ] || [ "$filter" = "$l" ] || continue
    rc=0; lane_writer_check "$SESS_BASE/$l" >/dev/null || rc=$?
    case "$rc" in 0) st=running ;; 2) st=uncertain ;; *) st=stopped ;; esac
    rc=0; lane_proc_check "$SESS_BASE/$l/heartbeat" >/dev/null || rc=$?
    case "$rc" in 0) hb=running ;; 2) hb=uncertain ;; *) hb=stopped ;; esac
    printf '%-8s writer=%s heartbeat=%s (session %s)\n' "$l" "$st" "$hb" "$(recorded_session "$l" tmux-session)"
  done
  python3 "$ROOT/scripts/lane_bus.py" --repo-root "$ROOT" status
}

case "${1:-status}" in
  setup-worktrees)
    setup_worktrees
    ;;
  start)
    shift
    target="${1:-}"
    [ -n "$target" ] || { echo "usage: lane.sh start <orchestrator|lane-1|lane-2|lane-3|all> [--fresh]" >&2; exit 2; }
    shift
    mode="resume"
    while [ "$#" -gt 0 ]; do
      case "$1" in
        --fresh) mode="fresh"; shift ;;
        --effort) echo "REFUSED: gemini-pro-orchestrator rejects --effort" >&2; exit 2 ;;
        --effort=*) echo "REFUSED: gemini-pro-orchestrator rejects --effort" >&2; exit 2 ;;
        *) echo "usage: lane.sh start <orchestrator|lane-1|lane-2|lane-3|all> [--fresh]" >&2; exit 2 ;;
      esac
    done
    start_one "$target" "$mode"
    ;;
  _restart)
    # Internal crash-recovery hook invoked only by lane-heartbeat.sh.
    [ -n "${2:-}" ] || exit 2
    rlane="$(canon_lane "$2")" || exit 2
    [ "$rlane" != all ] || exit 2
    verify_repo_bus_owner || exit 1
    acquire_lane_lock "$rlane" || exit 1
    verify_repo_bus_owner --bind || {
      release_lane_lock
      exit 1
    }
    run_acquire_main_lock || {
      release_lane_lock
      exit 1
    }
    rlocked=1
    verify_no_single_lane_conflict || {
      rc=$?
      run_release_main_lock
      release_lane_lock
      exit "$rc"
    }
    if [ ! -f "$SESS_BASE/$rlane/armed" ]; then
      [ "$rlocked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      echo "skipping restart: $rlane is no longer armed" >&2
      exit 0
    fi
    verify_lane_checkout "$rlane" || {
      rc=$?
      [ "$rlocked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      exit "$rc"
    }
    rwt="$(worktree_dir_for "$rlane")" || {
      [ "$rlocked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      exit 2
    }
    verify_agents_dir "$rwt" || {
      [ "$rlocked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      exit 1
    }
    rsess="$(recorded_session "$rlane" tmux-session)"
    verify_tmux_session_owner "$rsess" || {
      [ "$rlocked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      exit 1
    }
    wrc=0
    lane_writer_check "$SESS_BASE/$rlane" >/dev/null || wrc=$?
    if [ "$wrc" -ne 1 ] && [ "$wrc" -ne 3 ]; then
      [ "$rlocked" -eq 1 ] && run_release_main_lock
      release_lane_lock
      [ "$wrc" -eq 0 ] || echo "DEFERRED: writer state for $rlane is uncertain; not starting a second writer" >&2
      exit 0
    fi
    launch_lane_tmux "$rlane" resume
    rc=$?
    [ "$rlocked" -eq 1 ] && run_release_main_lock
    release_lane_lock
    exit "$rc"
    ;;
  _nudge)
    # Internal idle nudge invoked only by lane-heartbeat.sh.
    [ -n "${2:-}" ] && [ -n "${3:-}" ] || exit 2
    nlane="$(canon_lane "$2")" || exit 2
    [ "$nlane" != all ] || exit 2
    verify_repo_bus_owner || exit 1
    nudge_one "$nlane" "$3"
    ;;
  attach)
    attach_one attach "${2:-}"
    ;;
  watch)
    attach_one watch "${2:-}"
    ;;
  send)
    shift
    send_one "${1:-}" "${2:-}"
    ;;
  stop)
    stop_one "${2:-}"
    ;;
  status)
    status_cmd "${2:-all}"
    ;;
  *)
    echo "usage: lane.sh setup-worktrees|start|attach|watch|send|stop|status ..." >&2
    exit 2
    ;;
esac
