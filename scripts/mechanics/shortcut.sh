#!/usr/bin/env bash
# shortcut.sh: create the "Impossible OS Lane 10 Mechanics (Neon)" desktop shortcut (Windows Terminal -> WSL ->
# mechanics.sh start). Same shape as the watcher's (scripts/watcher/shortcut.sh); its icon is the Impossible OS
# logo with the Antigravity badge and a "10" pill (operator, 2026-12-12; Neon since that evening). The old Claude
# shortcut is removed.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT=$(cd "$HERE" && git rev-parse --path-format=absolute --git-common-dir); ROOT=${ROOT%/.git}
command -v powershell.exe >/dev/null 2>&1 || { echo "powershell.exe not found: run this from WSL on Windows" >&2; exit 1; }
distro="${WSL_DISTRO_NAME:-Ubuntu}"
# shellcheck disable=SC2016  # PowerShell source
wt="$(powershell.exe -NoProfile -Command '$a = Join-Path $env:LOCALAPPDATA "Microsoft\WindowsApps\wt.exe"; if (Test-Path $a) { $a }' | tr -d '\r')"
desktop="$(powershell.exe -NoProfile -Command '[Environment]::GetFolderPath("Desktop")' | tr -d '\r')"
appdata="$(powershell.exe -NoProfile -Command '[Environment]::GetFolderPath("LocalApplicationData")' | tr -d '\r')"
[ -n "$wt" ] && [ -n "$desktop" ] && [ -n "$appdata" ] || { echo "Windows Terminal, Desktop or AppData not found" >&2; exit 1; }
icodir="$(wslpath -u "$appdata\\ImpossibleOS")"; icon='%SystemRoot%\System32\wsl.exe,0'
svg="$ROOT/resources/brand/logo.svg"; tmp=$(mktemp -d); ci="$HERE/../campaign-icon.py"
if command -v rsvg-convert >/dev/null && mkdir -p "$icodir" && rsvg-convert -w 512 -h 512 "$svg" -o "$tmp/logo.png" \
   && python3 "$ci" frames "$tmp/logo.png" "$tmp/logo.png" "$tmp/base.ico" \
   && python3 "$ci" badge "$tmp/base.ico" agy "$tmp/agy.ico" \
   && python3 "$ci" number "$tmp/agy.ico" agy "$(python3 "$HERE/../lane_registry.py" number mechanics)" "$tmp/lane10.ico"; then
  # Windows caches a shortcut's icon by its path, so the icon is named for its content: a changed one shows.
  ico="impossible-os-lane-10-mechanics-$(sha256sum "$tmp/lane10.ico" | cut -c1-8).ico"
  rm -f "$icodir"/impossible-os-lane-10-mechanics*.ico && mv "$tmp/lane10.ico" "$icodir/$ico"
  icon="$appdata\\ImpossibleOS\\$ico,0"
else
  echo "icon could not be made (needs rsvg-convert): using the WSL icon" >&2
fi
rm -rf "$tmp"
name="Impossible OS Lane 10 Mechanics (Neon)"
rm -f "$(wslpath -u "$desktop")/Impossible OS Lane 10 Mechanics (Claude).lnk"
# The launcher is run from lane 10's own worktree, moved to origin/main first when it is clean: the primary tree's copy
# is only as new as the run's last rebase, so a launcher change would otherwise wait on the run (2026-12-12, the move
# to Neon). No semicolon or double quote in it: Windows Terminal splits its command line at a semicolon.
wtdir=$(cd "$ROOT/.." && pwd -P)/impossible-os-mechanics
[ -d "$wtdir" ] || git -C "$ROOT" worktree add -q --detach "$wtdir" origin/main || { echo "no worktree at $wtdir" >&2; exit 1; }
# shellcheck disable=SC2016  # bash source for the shortcut, expanded when it runs
start='(git fetch -q origin main && (git status --porcelain | grep -q . || git checkout -q --detach origin/main) || true) && exec bash scripts/mechanics/mechanics.sh start'
# shellcheck disable=SC2016  # PowerShell source: its $env: names are PowerShell's
SC_PATH="$desktop\\$name.lnk" SC_TARGET="$wt" SC_ICON="$icon" \
SC_TIP="Start or attach lane 10, the mechanics lane (builds the integrator and lane machinery; detach: Ctrl-b d)" \
SC_ARGS="--title \"$name\" wsl.exe -d $distro --cd $wtdir -- bash -lc '$start'" \
WSLENV="SC_PATH/w:SC_TARGET/w:SC_ARGS/w:SC_TIP/w:SC_ICON/w" \
  powershell.exe -NoProfile -Command '
    $s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:SC_PATH)
    $s.TargetPath = $env:SC_TARGET
    $s.Arguments = $env:SC_ARGS
    $s.Description = $env:SC_TIP
    $s.IconLocation = $env:SC_ICON
    $s.Save()' || { echo "could not create: $name" >&2; exit 1; }
echo "created: $desktop\\$name.lnk"
