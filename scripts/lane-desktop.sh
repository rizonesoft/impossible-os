#!/usr/bin/env bash
# lane-desktop.sh -- Windows desktop launchers for the lanes: the orchestrator (main, badged for its engine), the agy lanes 1 to 3,
# helpers 4 to 8, the temporary focus-plan lanes 11 to 14 the map defines, and manual operator lanes 17 to 19.
#
#   bash scripts/lane-desktop.sh start <orchestrator|lane-1..lane-8|lane-11..lane-14|lane-17..lane-19>
#   bash scripts/lane-desktop.sh install   # create the lane shortcuts + icons
#   bash scripts/lane-desktop.sh remove    # remove only the lane shortcuts + icons
#   bash scripts/lane-desktop.sh remove-one <lane>   # remove one lane's shortcut + icon (lane.sh retire runs it)
#   bash scripts/lane-desktop.sh check     # verify the lane shortcuts and icons exist
#
# Follows the Gemini campaign launcher design (`Impossible SDK Gemini campaign.lnk`):
# pwsh.exe -> wsl.exe -d Ubuntu --cd <ROOT> --exec bash -lc ... with `conclave-unattended:`
# description and a bottom-right runner mark (Gemini, a helper's job mark, or main's engine) + top-right lane badge icons.
# Never modifies the existing single-lane Claude desktop shortcuts.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$ROOT" || exit 1

SHORTCUT_LANES=(orchestrator lane-1 lane-2 lane-3 lane-4 lane-5 lane-6 lane-7 lane-8 lane-17 lane-18 lane-19)   # 4 to 8: optional helpers; 17 to 19: manual operator lanes
TEMP_LANES=(lane-11 lane-12 lane-13 lane-14)
MANUAL_LANES=(lane-17 lane-18 lane-19)

# The temporary lanes the map defines get shortcuts; a retired one (no map entry) has none. Read only by the
# commands that list every lane (install, remove, check), with a nonblocking read of a small regular file, so a
# damaged map (a FIFO in its place) fails at once instead of hanging a start or a remove-one.
mapped_temp_lanes() {
  timeout 10 python3 -c 'import os, stat, sys, tomllib
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
with open(fd, "rb") as f:
    st = os.fstat(f.fileno())
    if not stat.S_ISREG(st.st_mode) or st.st_size > 128 * 1024:
        sys.exit("the lane map is not a small regular file")
    lanes = tomllib.loads(f.read().decode()).get("lane", {})
print(" ".join(n for n in sys.argv[2:] if lanes.get(n, {}).get("temporary") is True), end="")' \
    "$ROOT/.conclave/lanes.toml" "${TEMP_LANES[@]}"
}
add_mapped_temp_lanes() {
  local temp
  temp="$(mapped_temp_lanes)" || { echo "cannot read the temporary lanes from .conclave/lanes.toml" >&2; return 1; }
  # shellcheck disable=SC2206  # lane names hold no whitespace
  SHORTCUT_LANES+=($temp)
}

# main's engine in the lane map ("claude" since 2026-11-30): the orchestrator shortcut's name and badge follow it.
main_engine() {
  python3 -c 'import sys, tomllib
engine = tomllib.load(open(sys.argv[1], "rb")).get("lane", {}).get("main", {}).get("engine")
print("claude" if engine == "claude" else "agy", end="")' "$ROOT/.conclave/lanes.toml" 2>/dev/null || printf 'agy'
}

# Each lane's engine in the lane map or manual registry (claude, agy, or codex), read once: its shortcut's runner mark follows it.
declare -A LANE_ENGINE_OF=()
lane_engine() {
  if [ "${#LANE_ENGINE_OF[@]}" -eq 0 ]; then
    local lane engine
    while read -r lane engine; do LANE_ENGINE_OF[$lane]=$engine; done < <(python3 -c 'import pathlib, sys, tomllib
sys.path.insert(0, str(pathlib.Path(sys.argv[1]).resolve().parent.parent / "scripts"))
import lane_registry
for name, cfg in tomllib.load(open(sys.argv[1], "rb")).get("lane", {}).items():
    print(name, cfg.get("engine") if cfg.get("engine") in ("agy", "codex") else "agy")
if len(sys.argv) > 2:
    try:
        entries = lane_registry.parse_registry(lane_registry._read_registry(pathlib.Path(sys.argv[2]).resolve().parent.parent))
    except (OSError, UnicodeDecodeError, lane_registry.RegistryError):
        entries = []
    for w in entries:
        if w.get("kind") == "manual" and w.get("name") and w.get("engine") in ("claude", "codex", "agy"):
            print(w["name"], w["engine"])' "$ROOT/.conclave/lanes.toml" "$ROOT/.conclave/registry.toml" 2>/dev/null)
    LANE_ENGINE_OF[-]=agy                           # read once even when the map names no lane
  fi
  printf '%s' "${LANE_ENGINE_OF[$1]:-agy}"
}

# Orchestrator shortcut names an earlier install may have left; install removes the ones not current.
ORCHESTRATOR_NAMES=('Impossible OS Orchestrator Gemini campaign' 'Impossible OS Orchestrator (Claude)' 'Impossible OS Orchestrator (Gemini)')

shortcut_name_for() {
  case "$1" in
    orchestrator) if [ "$(main_engine)" = "claude" ]; then printf 'Impossible OS Orchestrator (Claude)'
                  else printf 'Impossible OS Orchestrator (Gemini)'; fi ;;
    lane-1)       printf 'Impossible OS Lane 1 Gemini campaign' ;;
    lane-2)       printf 'Impossible OS Lane 2 Gemini campaign' ;;
    lane-3)       printf 'Impossible OS Lane 3 Gemini campaign' ;;
    lane-4)       printf 'Impossible OS Lane 4 Kernel helper' ;;
    lane-5)       printf 'Impossible OS Lane 5 Review debt helper' ;;
    lane-6)       printf 'Impossible OS Lane 6 Drivers helper' ;;
    lane-7)       printf 'Impossible OS Lane 7 Docs helper' ;;
    lane-8)       printf 'Impossible OS Lane 8 Inventory helper' ;;
    lane-11)      printf 'Impossible OS Lane 11 Focus kernel' ;;
    lane-12)      printf 'Impossible OS Lane 12 Focus desktop' ;;
    lane-13)      printf 'Impossible OS Lane 13 Focus memory' ;;
    lane-14)      printf 'Impossible OS Lane 14' ;;
    lane-17)      printf 'Impossible OS Lane 17 Manual (Claude)' ;;
    lane-18)      printf 'Impossible OS Lane 18 Manual (Codex)' ;;
    lane-19)      printf 'Impossible OS Lane 19 Manual (Gemini)' ;;
    *) return 1 ;;
  esac
}

icon_name_for() {
  if [ "$1" = "orchestrator" ]; then
    printf 'impossible-os-orchestrator-%s.ico' "$(main_engine)"
  elif [[ "$1" == lane-1[7-9] ]]; then
    printf 'impossible-os-manual-%s.ico' "$1"
  else
    printf 'impossible-os-gemini-%s.ico' "$1"
  fi
}

# Windows caches a shortcut's icon by file path, so an icon rewritten in place keeps showing the old
# image (2026-12-02: lanes 1 to 3 kept their old digits after a reinstall). Each shortcut therefore
# points at a copy named for its content, <stem>-<sha8>.ico, and a changed icon gets a new path.
icon_stamp_name() {
  local file="$1" sum
  sum="$(sha256sum "$file" | cut -c1-8)" || return 1
  printf '%s-%s.ico' "$(basename "$file" .ico)" "$sum"
}

# Copy <dir>/<stable> to its content-named twin, drop that stem's older twins, print the twin's name.
stamped_icon() {
  local dir="$1" stable="$2" name old
  name="$(icon_stamp_name "$dir/$stable")" || return 1
  [ -f "$dir/$name" ] || cp "$dir/$stable" "$dir/$name" || return 1
  for old in "$dir/${stable%.ico}"-????????.ico; do
    [ -e "$old" ] && [ "$(basename "$old")" != "$name" ] && rm -f "$old"
  done
  printf '%s' "$name"
}

find_pwsh() {
  [ "${LANE_DESKTOP_NO_PWSH:-}" = 1 ] && return 1    # tests: no Windows desktop, whatever the host has
  local pw7="/mnt/c/Program Files/PowerShell/7/pwsh.exe"
  if [ -x "$pw7" ]; then
    printf '%s' "$pw7"
  elif command -v pwsh.exe >/dev/null 2>&1; then
    command -v pwsh.exe
  elif command -v powershell.exe >/dev/null 2>&1; then
    command -v powershell.exe
  else
    return 1
  fi
}

run_ps() {
  local pw
  pw="$(find_pwsh)" || { echo "pwsh.exe / powershell.exe not found: run from WSL on Windows" >&2; return 1; }
  timeout 30 "$pw" -NoLogo -NonInteractive -NoProfile -Command "$1" < /dev/null
}

pause_prompt() {
  read -r -p "Press Enter to close." _ || true
}

make_lane_icons() {
  local target_dir="$1" svg="$ROOT/resources/brand/logo.svg" icon="$ROOT/scripts/campaign-icon.py" tmp lane runner
  command -v rsvg-convert >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1 && [ -f "$svg" ] || return 1
  tmp="$(mktemp -d)" || return 1
  if ! { rsvg-convert -w 512 -h 512 "$svg" -o "$tmp/logo.png" && mkdir -p "$target_dir" \
         && python3 "$icon" frames "$tmp/logo.png" "$tmp/logo.png" "$tmp/base.ico"; }; then
    rm -rf "$tmp"
    return 1
  fi
  for lane in "${SHORTCUT_LANES[@]}"; do
    if [ "$lane" = "orchestrator" ]; then runner="$(main_engine)"; else lane_engine "$lane" >/dev/null; runner="${LANE_ENGINE_OF[$lane]:-agy}"; fi
    case "$lane" in
      lane-1[1-4])                                  # the engine's mark (Neon, or Codex for lane 14) and a number pill
        python3 "$icon" badge "$tmp/base.ico" "$runner" "$tmp/runner.ico" \
          && python3 "$icon" number "$tmp/runner.ico" "$runner" "$(python3 "$ROOT/scripts/lane_registry.py" number "$lane")" "$target_dir/$(icon_name_for "$lane")" ;;
      lane-1[7-9])                                  # manual operator lane: square badge overlay and a number pill
        python3 "$icon" overlay "$tmp/base.ico" "$runner" "$tmp/runner.ico" \
          && python3 "$icon" number "$tmp/runner.ico" "$runner" "$(python3 "$ROOT/scripts/lane_registry.py" number "$lane")" "$target_dir/$(icon_name_for "$lane")" ;;
      *)
        python3 "$icon" lane-badge "$tmp/base.ico" "$lane" "$target_dir/$(icon_name_for "$lane")" "$runner" ;;
    esac || {
      rm -rf "$tmp"
      return 1
    }
  done
  rm -rf "$tmp"
  return 0
}

shortcut_ps_args() {
  local distro="$1" root="$2" lane="$3"
  local distro_ps="${distro//\'/\'\'}"
  local root_ps="${root//\'/\'\'}"
  printf -- '-NoLogo -NoProfile -Command "& '\''C:\\WINDOWS\\system32\\wsl.exe'\'' '\''-d'\'' '\''%s'\'' '\''--cd'\'' '\''%s'\'' '\''--exec'\'' '\''bash'\'' '\''-lc'\'' '\''bash scripts/lane-desktop.sh start %s'\''"' "$distro_ps" "$root_ps" "$lane"
}

install_shortcuts() {
  local appdata desktop icon_win_dir icon_wsl_dir distro="${WSL_DISTRO_NAME:-Ubuntu}"
  local pw_wsl pw_win
  pw_wsl="$(find_pwsh)" || { echo "pwsh.exe / powershell.exe not found: run from WSL on Windows" >&2; return 1; }
  pw_win="$(wslpath -w "$pw_wsl")" || { echo "could not convert PowerShell path '$pw_wsl' to Windows path" >&2; return 1; }
  appdata="$(run_ps '[Environment]::GetFolderPath("LocalApplicationData")' | tr -d '\r')" || return 1
  desktop="$(run_ps '[Environment]::GetFolderPath("Desktop")' | tr -d '\r')" || return 1
  [ -n "$appdata" ] && [ -n "$desktop" ] || { echo "could not locate Windows Desktop/AppData" >&2; return 1; }
  icon_win_dir="$appdata\\ImpossibleOS"
  icon_wsl_dir="$(wslpath -u "$icon_win_dir")" || return 1
  if ! make_lane_icons "$icon_wsl_dir"; then
    echo "could not build Gemini lane icons (requires rsvg-convert and python3)" >&2
    return 1
  fi

  local win_identity="\\\\wsl.localhost\\$distro${ROOT//\//\\}"
  local lane name icon_loc ps_args desk_wsl_dir current old ico
  desk_wsl_dir="$(wslpath -u "$desktop")" || return 1
  current="$(shortcut_name_for orchestrator)"
  for old in "${ORCHESTRATOR_NAMES[@]}"; do         # a renamed orchestrator shortcut leaves no stale twin
    [ "$old" = "$current" ] || rm -f "$desk_wsl_dir/$old.lnk"
  done
  remove_legacy_lane14 "$desk_wsl_dir" "$icon_wsl_dir" || return 1
  remove_legacy_lane5 "$desk_wsl_dir" "$icon_wsl_dir" || return 1
  for old in impossible-os-gemini-orchestrator.ico impossible-os-orchestrator-claude.ico impossible-os-orchestrator-agy.ico; do
    [ "$old" = "$(icon_name_for orchestrator)" ] || rm -f "$icon_wsl_dir/$old" "$icon_wsl_dir/${old%.ico}"-????????.ico
  done
  for lane in "${SHORTCUT_LANES[@]}"; do
    name="$(shortcut_name_for "$lane")" || return 1
    ico="$(stamped_icon "$icon_wsl_dir" "$(icon_name_for "$lane")")" || return 1
    icon_loc="$icon_win_dir\\$ico,0"
    ps_args="$(shortcut_ps_args "$distro" "$ROOT" "$lane")"
    SC_PATH="$desktop\\$name.lnk" \
    SC_TARGET="$pw_win" \
    SC_ARGS="$ps_args" \
    SC_DESC="conclave-unattended: $win_identity ($lane)" \
    SC_ICON="$icon_loc" \
    WSLENV="SC_PATH/w:SC_TARGET/w:SC_ARGS/w:SC_DESC/w:SC_ICON/w" \
      run_ps '
        $tmp = "$env:SC_PATH.tmp.lnk"
        $s = (New-Object -ComObject WScript.Shell).CreateShortcut($tmp)
        $s.TargetPath = $env:SC_TARGET
        $s.Arguments = $env:SC_ARGS
        $s.Description = $env:SC_DESC
        $s.IconLocation = $env:SC_ICON
        $s.Save()
        Move-Item -Force -LiteralPath $tmp -Destination $env:SC_PATH' || {
        echo "failed creating shortcut: $name.lnk" >&2
        return 1
      }
    echo "created: $desktop\\$name.lnk"
  done
}

# remove_shortcuts [lane...]: 0 when every shortcut and icon is gone, 3 when there is no Windows desktop (nothing
# to remove), 1 when one could not be removed (lane.sh retire then keeps the lane retiring for a retry).
# Lane 14's shortcuts from before it joined the lane system (its standalone launcher's and an earlier name); removed
# by install and by removing lane 14's shortcut, and checked gone: a shortcut that survives points at a deleted script.
remove_legacy_lane14() {
  local desk="$1" icons="$2" f
  # A folder that cannot be entered hides what is in it: that is a failure to retry, never "nothing to remove".
  for f in "$desk" "$icons"; do
    if [ -e "$f" ] && { [ ! -d "$f" ] || [ ! -x "$f" ] || [ ! -r "$f" ]; }; then
      echo "cannot read $f to remove the old lane 14 shortcuts; try again" >&2
      return 1
    fi
  done
  rm -f "$desk/Impossible OS Lane 14 Codex.lnk" "$desk/Impossible OS Lane 14 Focus desktop base.lnk" \
        "$icons"/impossible-os-lane-14-codex*.ico \
    || { echo "could not remove the old lane 14 shortcuts or icons" >&2; return 1; }
  for f in "$desk/Impossible OS Lane 14 Codex.lnk" "$desk/Impossible OS Lane 14 Focus desktop base.lnk" \
           "$icons"/impossible-os-lane-14-codex*.ico; do
    [ -e "$f" ] && { echo "could not remove the old lane 14 shortcut or icon: $f" >&2; return 1; }
  done
  return 0
}

# Lane 5's standalone Codex shortcut from before it moved into the lane map; removed by install and by removing
# lane 5's shortcut so no stale shortcut points at the retired scripts/codex-lane/codex-lane.sh.
remove_legacy_lane5() {
  local desk="$1" icons="$2" f
  for f in "$desk" "$icons"; do
    if [ -e "$f" ] && { [ ! -d "$f" ] || [ ! -x "$f" ] || [ ! -r "$f" ]; }; then
      echo "cannot read $f to remove the old lane 5 shortcuts; try again" >&2
      return 1
    fi
  done
  rm -f "$desk/Impossible OS Lane 5 Codex.lnk" "$icons"/impossible-os-lane-5-codex*.ico \
    || { echo "could not remove the old lane 5 shortcut or icons" >&2; return 1; }
  for f in "$desk/Impossible OS Lane 5 Codex.lnk" "$icons"/impossible-os-lane-5-codex*.ico; do
    [ -e "$f" ] && { echo "could not remove the old lane 5 shortcut or icon: $f" >&2; return 1; }
  done
  return 0
}

remove_shortcuts() {
  local appdata desktop icon_wsl_dir desk_wsl_dir lane name ico targets=("$@") failed=0
  [ "$#" -gt 0 ] || targets=("${SHORTCUT_LANES[@]}")
  if ! find_pwsh >/dev/null; then
    # 3 only where no Windows desktop can exist (not WSL); on WSL a missing PowerShell cannot prove a shortcut is
    # gone, so it is a failure retire keeps retrying, never "nothing to remove".
    if [ "${LANE_DESKTOP_HOST:-}" = linux ] || { [ "${LANE_DESKTOP_HOST:-}" != wsl ] && [ -z "${WSL_DISTRO_NAME:-}" ] \
         && [ ! -e /proc/sys/fs/binfmt_misc/WSLInterop ]; }; then
      echo "no Windows desktop on this host" >&2
      return 3
    fi
    echo "PowerShell is not reachable from WSL: the shortcuts cannot be removed now" >&2
    return 1
  fi
  appdata="$(run_ps '[Environment]::GetFolderPath("LocalApplicationData")' | tr -d '\r')" || return 1
  desktop="$(run_ps '[Environment]::GetFolderPath("Desktop")' | tr -d '\r')" || return 1
  desk_wsl_dir="$(wslpath -u "$desktop")" || return 1
  icon_wsl_dir="$(wslpath -u "$appdata\\ImpossibleOS")" || return 1
  for lane in "${targets[@]}"; do
    if [ "$lane" = lane-14 ]; then remove_legacy_lane14 "$desk_wsl_dir" "$icon_wsl_dir" || failed=1; fi
    if [ "$lane" = lane-5 ]; then remove_legacy_lane5 "$desk_wsl_dir" "$icon_wsl_dir" || failed=1; fi
    name="$(shortcut_name_for "$lane")"
    ico="$icon_wsl_dir/$(icon_name_for "$lane")"
    rm -f "$desk_wsl_dir/$name.lnk" "$ico" "${ico%.ico}"-????????.ico
    if [ -e "$desk_wsl_dir/$name.lnk" ] || [ -e "$ico" ] || compgen -G "${ico%.ico}-????????.ico" >/dev/null; then
      echo "could not remove: $name.lnk or its icon" >&2
      failed=1
      continue
    fi
    echo "removed: $name.lnk"
  done
  return "$failed"
}

check_shortcuts() {
  local appdata desktop icon_wsl_dir desk_wsl_dir lane name lnk ico missing=0
  appdata="$(run_ps '[Environment]::GetFolderPath("LocalApplicationData")' | tr -d '\r')" || return 1
  desktop="$(run_ps '[Environment]::GetFolderPath("Desktop")' | tr -d '\r')" || return 1
  desk_wsl_dir="$(wslpath -u "$desktop")" || return 1
  icon_wsl_dir="$(wslpath -u "$appdata\\ImpossibleOS")" || return 1
  for lane in "${SHORTCUT_LANES[@]}"; do
    name="$(shortcut_name_for "$lane")"
    lnk="$desk_wsl_dir/$name.lnk"
    ico="$icon_wsl_dir/$(icon_name_for "$lane")"
    if [ ! -f "$lnk" ]; then
      echo "MISSING shortcut: $lnk" >&2
      missing=1
    fi
    if [ ! -f "$ico" ]; then
      echo "MISSING icon: $ico" >&2
      missing=1
    fi
    if [ -f "$lnk" ]; then
      python3 - "$lnk" "$lane" "$(icon_stamp_name "$ico" 2>/dev/null)" <<'PY' || missing=1
import re, sys
data = open(sys.argv[1], "rb").read()
lane = sys.argv[2]
strings = [b.decode("ascii", errors="ignore") for b in re.findall(rb"[\x20-\x7e]{6,}", data)]
strings += [b.decode("utf-16le", errors="ignore") for b in re.findall(rb"(?:[\x20-\x7e]\x00){6,}", data)]
joined = "\n".join(strings)
if f"scripts/lane-desktop.sh start {lane}" not in joined:
    raise SystemExit(f"shortcut {sys.argv[1]} does not invoke scripts/lane-desktop.sh start {lane}")
if "pwsh.exe" not in joined and "powershell.exe" not in joined.lower():
    raise SystemExit(f"shortcut {sys.argv[1]} missing PowerShell target (pwsh.exe or powershell.exe)")
if "wsl.exe" not in joined:
    raise SystemExit(f"shortcut {sys.argv[1]} missing wsl.exe")
if "conclave-unattended:" not in joined:
    raise SystemExit(f"shortcut {sys.argv[1]} missing conclave-unattended marker")
if sys.argv[3] not in joined:
    raise SystemExit(f"shortcut {sys.argv[1]} missing lane icon")
PY
    fi
  done
  [ "$missing" -eq 0 ] && echo "OK: all ${#SHORTCUT_LANES[@]} lane shortcuts and icons verified"
  return "$missing"
}

start_manual_lane() {
  local lane="$1" engine cmd session sock repo wt
  IFS='|' read -r engine repo session sock < <(python3 -c '
import pathlib, sys
sys.path.insert(0, str(pathlib.Path(sys.argv[1]) / "scripts"))
import lane_registry
entries = lane_registry.parse_registry(lane_registry._read_registry(pathlib.Path(sys.argv[1])))
e = next((x for x in entries if x.get("name") == sys.argv[2] and x.get("kind") == "manual"), None)
if e is None:
    sys.exit(f"manual lane {sys.argv[2]} not found in .conclave/registry.toml")
print("|".join([e["engine"], e["repository"], e["session"], lane_registry.socket_of(e.get("server", ""))]))
' "$ROOT" "$lane") || return 1
  wt="$ROOT/$repo"
  case "$engine" in
    claude) cmd="claude" ;;
    codex)  cmd="codex" ;;
    agy)    cmd="agy" ;;
    *) echo "unknown engine '$engine' for manual lane $lane" >&2; return 1 ;;
  esac
  if [ -e "$wt" ]; then
    local root_common wt_common ident_ok
    root_common="$(git -C "$ROOT" rev-parse --path-format=absolute --git-common-dir 2>/dev/null)" || return 1
    wt_common="$(git -C "$wt" rev-parse --path-format=absolute --git-common-dir 2>/dev/null)" || {
      echo "REFUSED: $wt exists but is not a git worktree of $ROOT" >&2
      return 1
    }
    if [ "$(realpath "$wt_common")" != "$(realpath "$root_common")" ]; then
      echo "REFUSED: $wt belongs to another repository ($wt_common != $root_common)" >&2
      return 1
    fi
    ident_ok="$(python3 "$ROOT/scripts/lanes.py" caller-identity "$wt" 2>/dev/null | python3 -c '
import json, sys
d = json.load(sys.stdin)
print("ok" if d.get("checkout_role") == "manual" and d.get("checkout_lane") == sys.argv[1] else "bad")
' "$lane" 2>/dev/null)"
    if [ "$ident_ok" != "ok" ]; then
      echo "REFUSED: $wt is not a verified manual worktree for $lane" >&2
      return 1
    fi
  else
    git -C "$ROOT" worktree add --detach "$wt" HEAD || return 1
  fi
  local verified_pane pane_env pane_id
  verified_pane="$(python3 "$ROOT/scripts/lanes.py" lane session-start "$lane" "$lane" "$wt" -- \
    -e "IMPOSSIBLE_OS_LANE=$lane" -e "IMPOSSIBLE_OS_LANE_ROLE=manual" "$cmd")" || return 1
  if ! [[ "$verified_pane" =~ ^%[0-9]+$ ]]; then
    echo "REFUSED: session-start did not return a verified writer pane for $lane ('$verified_pane')" >&2
    return 1
  fi
  pane_env="$(timeout 5 tmux -S "$sock" show-environment -t "=$session" IMPOSSIBLE_OS_WRITER_PANE 2>/dev/null)" || {
    echo "REFUSED: could not read verified writer pane for $lane on $sock" >&2
    return 1
  }
  pane_id="${pane_env#IMPOSSIBLE_OS_WRITER_PANE=}"
  if [ "$pane_id" != "$verified_pane" ]; then
    echo "REFUSED: writer pane changed between verification ($verified_pane) and attach ($pane_id) for $lane" >&2
    return 1
  fi
  tmux -S "$sock" select-window -t "$verified_pane" \; select-pane -t "$verified_pane" \; attach-session -t "$verified_pane"
}

[ "${BASH_SOURCE[0]}" = "$0" ] || return 0

case "${1:-}" in
  start)
    lane="${2:-}"
    [ -n "$lane" ] || { echo "usage: lane-desktop.sh start <orchestrator|lane-1..lane-8|lane-11..lane-14|lane-17..lane-19>" >&2; exit 2; }
    if [[ "$lane" == lane-1[7-9] ]]; then
      start_manual_lane "$lane" || { pause_prompt; exit 1; }
      exit 0
    fi
    bash "$ROOT/scripts/lane.sh" start "$lane" || { pause_prompt; exit 1; }
    bash "$ROOT/scripts/lane.sh" attach "$lane" || { pause_prompt; exit 1; }
    ;;
  install)
    add_mapped_temp_lanes || exit 1
    install_shortcuts
    ;;
  remove)
    add_mapped_temp_lanes || exit 1
    remove_shortcuts
    ;;
  remove-one)
    case "${2:-}" in
      lane-1[1-4]) remove_shortcuts "$2"; exit $? ;;
      *) echo "usage: lane-desktop.sh remove-one <lane-11..lane-14>" >&2; exit 2 ;;
    esac
    ;;
  check)
    add_mapped_temp_lanes || exit 1
    check_shortcuts
    ;;
  *)
    echo "usage: lane-desktop.sh start|install|remove|remove-one|check" >&2
    exit 2
    ;;
esac
